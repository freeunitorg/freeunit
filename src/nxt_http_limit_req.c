
/*
 * Copyright (C) FreeUnit Community
 */

#include <nxt_router.h>
#include <nxt_http.h>
#include <nxt_http_limit_req.h>


typedef struct {
    nxt_str_t                   zone;
    nxt_str_t                   key;
    int64_t                     rate;
    int64_t                     burst;
    nxt_str_t                   stage;
    uint8_t                     dry_run;
} nxt_http_limit_req_conf_t;


static nxt_int_t nxt_http_limit_req_conf_init(nxt_task_t *task,
    nxt_router_temp_conf_t *tmcf, nxt_http_action_t *action,
    nxt_conf_value_t *cv);
static void nxt_http_limit_req_conf_apply(nxt_task_t *task,
    nxt_router_conf_t *rtcf);
static void nxt_http_limit_req_conf_release(nxt_task_t *task,
    nxt_thread_spinlock_t *lock, nxt_router_conf_t *rtcf);
static nxt_int_t nxt_http_limit_req_headers(nxt_task_t *task,
    nxt_http_request_t *r);
static nxt_int_t nxt_http_limit_req_check(nxt_task_t *task,
    nxt_http_request_t *r, nxt_http_limit_req_t *limit);
static nxt_http_limit_zone_t *nxt_http_limit_zone_get(nxt_task_t *task,
    nxt_router_t *router, nxt_str_t *name, nxt_str_t *key,
    nxt_http_limit_zone_conf_t *zcf);
static void nxt_http_limit_zone_release(nxt_task_t *task,
    nxt_thread_spinlock_t *lock, nxt_http_limit_zone_t *zone);
static nxt_http_limit_zone_conf_t *nxt_http_limit_zone_find(
    nxt_router_conf_t *rtcf, nxt_str_t *name);
static nxt_int_t nxt_http_limit_req_request_key(nxt_task_t *task,
    nxt_http_request_t *r, nxt_http_limit_req_t *limit, u_char *key,
    size_t *len);
static uint64_t nxt_http_limit_req_now(nxt_task_t *task);
static nxt_int_t nxt_http_limit_req_reject(nxt_task_t *task,
    nxt_http_request_t *r, nxt_http_limit_req_t *limit, uint64_t wait_us);


static const uint32_t  nxt_http_limit_req_compat[] =
    NXT_HTTP_LIMIT_REQ_LIB_COMPAT;


const nxt_http_limit_req_lib_t  nxt_http_limit_req_lib = {
    .version = NXT_HTTP_LIMIT_REQ_LIB_VERSION,
    .compat_length = sizeof(nxt_http_limit_req_compat),
    .compat = nxt_http_limit_req_compat,

    .conf_init = nxt_http_limit_req_conf_init,
    .zones_apply = nxt_http_limit_req_conf_apply,
    .zones_release = nxt_http_limit_req_conf_release,
    .headers = nxt_http_limit_req_headers,
    .check = nxt_http_limit_req_check,
};


static nxt_conf_map_t  nxt_http_limit_req_conf[] = {
    {
        nxt_string("zone"),
        NXT_CONF_MAP_STR,
        offsetof(nxt_http_limit_req_conf_t, zone),
    },

    {
        nxt_string("key"),
        NXT_CONF_MAP_STR,
        offsetof(nxt_http_limit_req_conf_t, key),
    },

    {
        nxt_string("rate"),
        NXT_CONF_MAP_INT64,
        offsetof(nxt_http_limit_req_conf_t, rate),
    },

    {
        nxt_string("burst"),
        NXT_CONF_MAP_INT64,
        offsetof(nxt_http_limit_req_conf_t, burst),
    },

    {
        nxt_string("stage"),
        NXT_CONF_MAP_STR,
        offsetof(nxt_http_limit_req_conf_t, stage),
    },

    {
        nxt_string("dry_run"),
        NXT_CONF_MAP_INT8,
        offsetof(nxt_http_limit_req_conf_t, dry_run),
    },
};


/*
 * The default key: the client address without its port, IPv4 as /32 and IPv6 as
 * /64.  The lengths differ, so the families cannot collide.  An IPv4
 * address mapped into IPv6 (::ffff:a.b.c.d, from a dual-stack socket or
 * from "client_ip") is the IPv4 client: it takes the IPv4 key, else all
 * the mapped clients share the /64 ::ffff:0:0.  A UNIX socket has no
 * client address: all its clients share one bucket.
 */

size_t
nxt_http_limit_req_key(const nxt_sockaddr_t *sa, u_char *key)
{
    switch (sa->u.sockaddr.sa_family) {

    case AF_INET:
        nxt_memcpy(key, &sa->u.sockaddr_in.sin_addr, 4);
        return 4;

#if (NXT_INET6)
    case AF_INET6:
        if (IN6_IS_ADDR_V4MAPPED(&sa->u.sockaddr_in6.sin6_addr)) {
            nxt_memcpy(key, &sa->u.sockaddr_in6.sin6_addr.s6_addr[12], 4);
            return 4;
        }

        nxt_memcpy(key, &sa->u.sockaddr_in6.sin6_addr, 8);
        return 8;
#endif

    default:
        key[0] = 0;
        return 1;
    }
}


/* The router configuration. */

/*
 * A zone stays alive while an old configuration has requests, so the reuse
 * looks at all live zones, as the access log does.  The match is on the
 * name, the size and the key: a zone of the same name with another size or
 * another key is a new object, because its buckets are of other clients.  A
 * new zone is not in /status until its configuration is applied.  Only the
 * router main thread adds a zone.
 */

static nxt_http_limit_zone_t *
nxt_http_limit_zone_get(nxt_task_t *task, nxt_router_t *router,
    nxt_str_t *name, nxt_str_t *key, nxt_http_limit_zone_conf_t *zcf)
{
    nxt_mp_t               *mp;
    nxt_queue_link_t       *lnk;
    nxt_http_limit_zone_t  *zone;

    nxt_thread_spin_lock(&router->lock);

    for (lnk = nxt_queue_first(&router->limit_zones);
         lnk != nxt_queue_tail(&router->limit_zones);
         lnk = nxt_queue_next(lnk))
    {
        zone = nxt_queue_link_data(lnk, nxt_http_limit_zone_t, link);

        if (nxt_strstr_eq(name, &zone->name)
            && nxt_strstr_eq(key, &zone->key)
            && zone->zone->keys_max == zcf->keys_max)
        {
            zone->count++;

            nxt_thread_spin_unlock(&router->lock);

            return zone;
        }
    }

    nxt_thread_spin_unlock(&router->lock);

    /* The pool is used by this thread only, to create and to destroy. */

    mp = nxt_mp_create(32768, 128, 4096, 64);
    if (nxt_slow_path(mp == NULL)) {
        return NULL;
    }

    zone = nxt_mp_zget(mp, sizeof(nxt_http_limit_zone_t) + name->length
                           + key->length);
    if (nxt_slow_path(zone == NULL)) {
        goto fail;
    }

    zone->zone = nxt_limit_zone_create(mp, zcf->keys_max, zcf->rate,
                                       zcf->burst);
    if (nxt_slow_path(zone->zone == NULL)) {
        goto fail;
    }

    zone->mp = mp;
    zone->count = 1;

    zone->name.length = name->length;
    zone->name.start = nxt_pointer_to(zone, sizeof(nxt_http_limit_zone_t));

    zone->key.length = key->length;
    zone->key.start = nxt_pointer_to(zone->name.start, name->length);

    nxt_memcpy(zone->name.start, name->start, name->length);

    if (key->length != 0) {
        nxt_memcpy(zone->key.start, key->start, key->length);
    }

    nxt_thread_spin_lock(&router->lock);

    nxt_queue_insert_tail(&router->limit_zones, &zone->link);

    nxt_thread_spin_unlock(&router->lock);

    return zone;

fail:

    nxt_alert(task, "failed to allocate the limit_req zone \"%V\" of %uD "
              "keys", name, zcf->keys_max);

    nxt_mp_destroy(mp);

    return NULL;
}


static void
nxt_http_limit_zone_release(nxt_task_t *task, nxt_thread_spinlock_t *lock,
    nxt_http_limit_zone_t *zone)
{
    nxt_thread_spin_lock(lock);

    if (--zone->count != 0) {
        zone = NULL;

    } else {
        nxt_queue_remove(&zone->link);
    }

    nxt_thread_spin_unlock(lock);

    if (zone != NULL) {
        /*
         * The last configuration that used the zone may end on a router
         * worker thread, as nxt_router_conf_release() does; the pool was
         * created by the main thread.
         */
        nxt_mp_thread_adopt(zone->mp);
        nxt_mp_destroy(zone->mp);
    }
}


static nxt_http_limit_zone_conf_t *
nxt_http_limit_zone_find(nxt_router_conf_t *rtcf, nxt_str_t *name)
{
    nxt_http_limit_zone_conf_t  *zcf, *end;

    if (rtcf->limit_zones == NULL) {
        return NULL;
    }

    zcf = rtcf->limit_zones->elts;
    end = zcf + rtcf->limit_zones->nelts;

    for ( ; zcf < end; zcf++) {
        if (nxt_strstr_eq(&zcf->zone->name, name)) {
            return zcf;
        }
    }

    return NULL;
}


static nxt_int_t
nxt_http_limit_req_conf_init(nxt_task_t *task, nxt_router_temp_conf_t *tmcf,
    nxt_http_action_t *action, nxt_conf_value_t *cv)
{
    uint32_t                    keys_max;
    nxt_str_t                   name;
    nxt_int_t                   ret;
    nxt_router_conf_t           *rtcf;
    nxt_http_limit_req_t        *limit;
    nxt_http_limit_req_conf_t   lrcf;
    nxt_http_limit_zone_conf_t  *zcf;

    nxt_memzero(&lrcf, sizeof(nxt_http_limit_req_conf_t));

    lrcf.rate = 1;
    lrcf.burst = 1;

    ret = nxt_conf_map_object(tmcf->mem_pool, cv, nxt_http_limit_req_conf,
                              nxt_nitems(nxt_http_limit_req_conf), &lrcf);
    if (nxt_slow_path(ret != NXT_OK)) {
        nxt_alert(task, "limit_req map error");
        return NXT_ERROR;
    }

    ret = nxt_http_limit_req_zone_parse(&lrcf.zone, &name, &keys_max);
    if (nxt_slow_path(ret != NXT_OK)) {
        nxt_alert(task, "limit_req zone \"%V\" is invalid", &lrcf.zone);
        return NXT_ERROR;
    }

    /*
     * The validator refuses these; a restored configuration may hold
     * them, so they are clamped rather than trusted.
     */

    lrcf.rate = nxt_max(lrcf.rate, 1);
    lrcf.rate = nxt_min(lrcf.rate, NXT_LIMIT_RATE_MAX);
    lrcf.burst = nxt_max(lrcf.burst, 1);
    lrcf.burst = nxt_min(lrcf.burst, NXT_LIMIT_BURST_MAX);

    rtcf = tmcf->router_conf;

    zcf = nxt_http_limit_zone_find(rtcf, &name);

    if (zcf != NULL) {
        /* One zone, one set of parameters; the validator says so first. */

        if (zcf->keys_max != keys_max || zcf->rate != lrcf.rate
            || zcf->burst != lrcf.burst || zcf->dry_run != lrcf.dry_run
            || !nxt_strstr_eq(&zcf->zone->key, &lrcf.key))
        {
            nxt_alert(task, "limit_req zone \"%V\" is used with other "
                      "parameters elsewhere", &name);
            return NXT_ERROR;
        }

    } else {
        if (rtcf->limit_zones == NULL) {
            rtcf->limit_zones = nxt_array_create(rtcf->mem_pool, 2,
                                        sizeof(nxt_http_limit_zone_conf_t));
            if (nxt_slow_path(rtcf->limit_zones == NULL)) {
                return NXT_ERROR;
            }
        }

        zcf = nxt_array_zero_add(rtcf->limit_zones);
        if (nxt_slow_path(zcf == NULL)) {
            return NXT_ERROR;
        }

        zcf->keys_max = keys_max;
        zcf->rate = lrcf.rate;
        zcf->burst = lrcf.burst;
        zcf->dry_run = lrcf.dry_run;

        zcf->zone = nxt_http_limit_zone_get(task, rtcf->router, &name,
                                            &lrcf.key, zcf);
        if (nxt_slow_path(zcf->zone == NULL)) {
            /* The slot stays: the release skips it. */
            return NXT_ERROR;
        }
    }

    limit = nxt_mp_zalloc(rtcf->mem_pool, sizeof(nxt_http_limit_req_t));
    if (nxt_slow_path(limit == NULL)) {
        return NXT_ERROR;
    }

    if (lrcf.key.length != 0) {
        limit->key = nxt_tstr_compile(rtcf->tstr_state, &lrcf.key, 0);
        if (nxt_slow_path(limit->key == NULL)) {
            return NXT_ERROR;
        }
    }

    limit->zone = zcf->zone;
    limit->dry_run = lrcf.dry_run;
    limit->index = zcf
                   - (nxt_http_limit_zone_conf_t *) rtcf->limit_zones->elts;
    limit->stage = nxt_str_eq(&lrcf.stage, "body", 4)
                   ? NXT_HTTP_LIMIT_REQ_BODY : NXT_HTTP_LIMIT_REQ_HEADERS;

    action->limit_req = limit;

    return NXT_OK;
}


/*
 * The configuration is accepted: a new "rate" or "burst" applies in place
 * to the live buckets of a zone it shares with an older configuration,
 * and its zones, and only its zones, are in the status report.  A zone of
 * the same name that an older configuration keeps with another size, or
 * a zone that it alone has, leaves the report at once.
 */

static void
nxt_http_limit_req_conf_apply(nxt_task_t *task, nxt_router_conf_t *rtcf)
{
    nxt_router_t                *router;
    nxt_queue_link_t            *lnk;
    nxt_http_limit_zone_t       *zone;
    nxt_http_limit_zone_conf_t  *zcf, *end;

    router = rtcf->router;

    if (rtcf->limit_zones != NULL) {
        zcf = rtcf->limit_zones->elts;
        end = zcf + rtcf->limit_zones->nelts;

    } else {
        zcf = NULL;
        end = NULL;
    }

    for ( ; zcf < end; zcf++) {
        zone = zcf->zone;

        nxt_thread_spin_lock(&zone->zone->lock);

        zone->zone->rate = zcf->rate;
        zone->zone->burst = zcf->burst;

        nxt_thread_spin_unlock(&zone->zone->lock);
    }

    nxt_thread_spin_lock(&router->lock);

    for (lnk = nxt_queue_first(&router->limit_zones);
         lnk != nxt_queue_tail(&router->limit_zones);
         lnk = nxt_queue_next(lnk))
    {
        zone = nxt_queue_link_data(lnk, nxt_http_limit_zone_t, link);
        zone->current = 0;
    }

    if (rtcf->limit_zones != NULL) {
        zcf = rtcf->limit_zones->elts;

        for ( ; zcf < end; zcf++) {
            zcf->zone->current = 1;
        }
    }

    nxt_thread_spin_unlock(&router->lock);
}


static void
nxt_http_limit_req_conf_release(nxt_task_t *task,
    nxt_thread_spinlock_t *lock, nxt_router_conf_t *rtcf)
{
    nxt_http_limit_zone_conf_t  *zcf, *end;

    zcf = rtcf->limit_zones->elts;
    end = zcf + rtcf->limit_zones->nelts;

    for ( ; zcf < end; zcf++) {
        if (zcf->zone != NULL) {
            nxt_http_limit_zone_release(task, lock, zcf->zone);
        }
    }

    rtcf->limit_zones = NULL;
}


/* The request path. */

/*
 * "key" is evaluated at the stage of the limit.  A text goes into the zone
 * as a hash; its length is not the length of an address key, but the keys
 * of one zone are of one kind anyway.  *len is 0 for an empty text.
 */

static nxt_int_t
nxt_http_limit_req_request_key(nxt_task_t *task, nxt_http_request_t *r,
    nxt_http_limit_req_t *limit, u_char *key, size_t *len)
{
    nxt_int_t          ret;
    nxt_str_t          text;
    nxt_router_conf_t  *rtcf;

    if (limit->key == NULL) {
        *len = nxt_http_limit_req_key(r->remote, key);
        return NXT_OK;
    }

    if (nxt_tstr_is_const(limit->key)) {
        nxt_tstr_str(limit->key, &text);

    } else {
        rtcf = r->conf->socket_conf->router_conf;

        ret = nxt_tstr_query_init(&r->tstr_query, rtcf->tstr_state,
                                  &r->tstr_cache, r, r->mem_pool);
        if (nxt_slow_path(ret != NXT_OK)) {
            return NXT_ERROR;
        }

        ret = nxt_tstr_query(task, r->tstr_query, limit->key, &text);
        if (nxt_slow_path(ret != NXT_OK)) {
            return NXT_ERROR;
        }
    }

    if (text.length == 0) {
        *len = 0;
        return NXT_OK;
    }

    nxt_limit_zone_text_key(limit->zone->zone, &text, key);
    *len = NXT_LIMIT_KEY_MAX;

    return NXT_OK;
}


/*
 * The time of the limiter, in microseconds.  The time of the thread comes
 * from CLOCK_MONOTONIC_COARSE on Linux and CLOCK_MONOTONIC_FAST on
 * FreeBSD, which move in steps of a timer tick (1 to 10 ms): a bucket
 * gets new tokens once a step, so it passes "burst" requests per step at
 * most, below a high "rate".  CLOCK_MONOTONIC is read from the vDSO.
 */

static uint64_t
nxt_http_limit_req_now(nxt_task_t *task)
{
#if (NXT_HAVE_CLOCK_MONOTONIC)
    struct timespec  ts;

    if (nxt_fast_path(clock_gettime(CLOCK_MONOTONIC, &ts) == 0)) {
        return (uint64_t) ts.tv_sec * 1000000 + ts.tv_nsec / 1000;
    }
#endif

    return nxt_thread_monotonic_time(task->thread) / 1000;
}


static nxt_int_t
nxt_http_limit_req_reject(nxt_task_t *task, nxt_http_request_t *r,
    nxt_http_limit_req_t *limit, uint64_t wait_us)
{
    uint32_t  retry_after;

    static nxt_log_moderation_t  nxt_http_limit_req_log_moderation = {
        NXT_LOG_INFO, 2, "limit_req rejected requests", NXT_LOG_MODERATION
    };

    static nxt_log_moderation_t  nxt_http_limit_req_dry_run_moderation = {
        NXT_LOG_INFO, 2, "limit_req dry run: requests above the limit",
        NXT_LOG_MODERATION
    };

    /*
     * The value of "key" is not logged: it can be a secret, such as a token
     * in a header.
     */

    if (limit->dry_run) {
        nxt_log_moderate(&nxt_http_limit_req_dry_run_moderation, NXT_LOG_INFO,
                         task->log, "limit_req: zone \"%V\" would reject a "
                         "request from %*s, dry run", &limit->zone->name,
                         (size_t) r->remote->address_length,
                         nxt_sockaddr_address(r->remote));

        return NXT_OK;
    }

    nxt_log_moderate(&nxt_http_limit_req_log_moderation, NXT_LOG_INFO,
                     task->log, "limit_req: zone \"%V\" rejected a request "
                     "from %*s", &limit->zone->name,
                     (size_t) r->remote->address_length,
                     nxt_sockaddr_address(r->remote));

    /*
     * The headers stage answers before the body is read.  A body that is
     * on its way cannot be parsed as the next request, so the connection
     * is closed after the response rather than drained.
     */

    if (r->body == NULL
        && (r->content_length_n > 0 || r->chunked_field != NULL))
    {
        r->inconsistent = 1;
    }

    /*
     * The time until one request fits, in whole seconds, rounded up.  The
     * rate is 1 per second at least, so one request fits within 1 s, and
     * the field is always 1.  It is larger only with a rate below 1 per
     * second, which the configuration cannot give now.  On a reject the
     * wait is 1 us at least, so the field is never 0.
     */

    retry_after = (uint32_t) ((wait_us + 999999) / 1000000);

    nxt_http_request_error_retry_after(task, r, NXT_HTTP_TOO_MANY_REQUESTS,
                                       retry_after);

    return NXT_DECLINED;
}


/*
 * Every limit on the path of a request counts it, at its stage, and a zone
 * counts it once: the action chain is entered again by every "pass", the
 * headers stage looks at the chain before the body stage does, and two
 * limits can name one zone.  A zone that counted the request has its bit
 * in r->limit_req_counted.  A request that a limit refuses is not counted
 * by the limits after it, but stays counted by the ones before it.
 *
 * A request with an empty "key" is not counted and not limited, as in nginx
 * and HAProxy.
 */

static nxt_int_t
nxt_http_limit_req_check(nxt_task_t *task, nxt_http_request_t *r,
    nxt_http_limit_req_t *limit)
{
    size_t              len;
    u_char              key[NXT_LIMIT_KEY_MAX], bit, *counted;
    uint64_t            now_us;
    nxt_int_t           ret;
    nxt_bool_t          allow;
    nxt_router_conf_t   *rtcf;
    nxt_limit_result_t  result;

    static nxt_log_moderation_t  nxt_http_limit_req_full_moderation = {
        NXT_LOG_WARN, 2, "limit_req zone is full", NXT_LOG_MODERATION
    };

    if (r->limit_req_counted == NULL) {
        rtcf = r->conf->socket_conf->router_conf;

        r->limit_req_counted = nxt_mp_zget(r->mem_pool,
                                           (rtcf->limit_zones->nelts + 7) / 8);
        if (nxt_slow_path(r->limit_req_counted == NULL)) {
            nxt_http_request_error(task, r, NXT_HTTP_INTERNAL_SERVER_ERROR);
            return NXT_ERROR;
        }
    }

    counted = &r->limit_req_counted[limit->index / 8];
    bit = (u_char) (1 << (limit->index % 8));

    if (*counted & bit) {
        return NXT_OK;
    }

    *counted |= bit;

    ret = nxt_http_limit_req_request_key(task, r, limit, key, &len);
    if (nxt_slow_path(ret != NXT_OK)) {
        nxt_http_request_error(task, r, NXT_HTTP_INTERNAL_SERVER_ERROR);
        return NXT_ERROR;
    }

    if (len == 0) {
        nxt_debug(task, "http limit_req \"%V\": empty key",
                  &limit->zone->name);
        return NXT_OK;
    }

    now_us = nxt_http_limit_req_now(task);

    allow = nxt_limit_zone_check(limit->zone->zone, key, len, now_us,
                                 limit->dry_run, &result);

    nxt_debug(task, "http limit_req \"%V\": %s", &limit->zone->name,
              allow ? "pass" : "reject");

    if (nxt_slow_path(result.overflow)) {
        nxt_log_moderate(&nxt_http_limit_req_full_moderation, NXT_LOG_WARN,
                         task->log, "limit_req: zone \"%V\" is full: its %uD "
                         "keys are in use, the new ones share one bucket",
                         &limit->zone->name, limit->zone->zone->keys_max);
    }

    if (nxt_fast_path(allow)) {
        return NXT_OK;
    }

    return nxt_http_limit_req_reject(task, r, limit, result.wait_us);
}


/*
 * The headers stage.  The routes are matched before the body is read, and
 * every headers stage limit on the path of the request counts it.  The
 * walk follows the routes only: it stops at an action that is not a route,
 * at one that rewrites the URI, because the next route would match the new
 * URI, and at a "pass" with a variable.  A headers stage limit behind such
 * an action takes effect at the body stage, which looks at every action.
 */

static nxt_int_t
nxt_http_limit_req_headers(nxt_task_t *task, nxt_http_request_t *r)
{
    nxt_int_t             ret;
    nxt_uint_t            n;
    nxt_http_action_t     *action;
    nxt_http_limit_req_t  *limit;

    action = r->conf->socket_conf->action;

    for (n = 0; action != NULL && n < 256; n++) {
        limit = action->limit_req;

        if (limit != NULL && limit->stage == NXT_HTTP_LIMIT_REQ_HEADERS) {
            ret = nxt_http_limit_req_check(task, r, limit);
            if (ret != NXT_OK) {
                return ret;
            }
        }

        if (action->rewrite != NULL) {
            break;
        }

        action = nxt_http_route_peek(task, r, action);
    }

    return NXT_OK;
}
