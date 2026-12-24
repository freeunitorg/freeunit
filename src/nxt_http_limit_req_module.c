
/*
 * Copyright (C) FreeUnit Community
 */

/*
 * The part of "limit_req" that is always in unitd: what the controller needs
 * to validate a configuration, and the way from the router to the limiter,
 * which is either linked into unitd or loaded from a file.
 */

#include <nxt_router.h>
#include <nxt_http.h>
#include <nxt_runtime.h>
#include <nxt_http_limit_req.h>

#if (NXT_HAVE_LIMIT_REQ_MODULE)

#include <nxt_core_module.h>


static const uint32_t  nxt_http_limit_req_module_compat[] =
    NXT_HTTP_LIMIT_REQ_LIB_COMPAT;

static const nxt_core_module_type_t  nxt_http_limit_req_module_type = {
    .kind = "limit_req module",
    .symbol = "nxt_http_limit_req_module",
    .prefix = "limit_req",
    .suffix = ".filter.so",
    .hint = "",
    .version = NXT_HTTP_LIMIT_REQ_LIB_VERSION,
    .compat_length = sizeof(nxt_http_limit_req_module_compat),
    .compat = nxt_http_limit_req_module_compat,
};

nxt_core_module_table_assert(nxt_http_limit_req_lib_t);


const nxt_http_limit_req_lib_t  *nxt_http_limit_req;

#else

const nxt_http_limit_req_lib_t  *const nxt_http_limit_req =
    &nxt_http_limit_req_lib;

#endif


/* Without the module file the router runs on, and does not limit requests. */

void
nxt_http_limit_req_load(nxt_task_t *task)
{
#if (NXT_HAVE_LIMIT_REQ_MODULE)
    nxt_http_limit_req = nxt_core_module_load(task,
                                              &nxt_http_limit_req_module_type,
                                              NULL);

    if (nxt_slow_path(nxt_http_limit_req == NULL)) {
        task->thread->runtime->limit_req_missing = 1;
    }
#endif
}


/*
 * "name" or "name:keys".  NXT_ERROR: the form is wrong.  NXT_DECLINED: the
 * size is not an integer from 1 to NXT_LIMIT_KEYS_MAX.
 */

nxt_int_t
nxt_http_limit_req_zone_parse(const nxt_str_t *zone, nxt_str_t *name,
    uint32_t *keys_max)
{
    u_char     *p;
    size_t     length;
    nxt_int_t  n;

    p = memchr(zone->start, ':', zone->length);

    if (p == NULL) {
        *name = *zone;
        *keys_max = NXT_HTTP_LIMIT_REQ_KEYS_DEFAULT;

    } else {
        name->start = zone->start;
        name->length = p - zone->start;

        p++;
        length = zone->start + zone->length - p;

        n = (length != 0) ? nxt_int_parse(p, length) : -1;

        if (n < 1 || n > NXT_LIMIT_KEYS_MAX) {
            return NXT_DECLINED;
        }

        *keys_max = n;
    }

    if (name->length == 0) {
        return NXT_ERROR;
    }

    return NXT_OK;
}

nxt_int_t
nxt_http_limit_req_init(nxt_task_t *task, nxt_router_temp_conf_t *tmcf,
    nxt_http_action_t *action, nxt_conf_value_t *cv)
{
#if (NXT_HAVE_LIMIT_REQ_MODULE)
    nxt_str_t         zone;
    nxt_conf_value_t  *value;

    static const nxt_str_t  zone_path = nxt_string("/zone");

    /*
     * The controller refuses a change with a "limit_req", because the router
     * tells it that the module is missing.  A change that was accepted
     * before that is refused here.  A restored configuration is kept, so
     * that the server answers, and its requests are not limited.
     */

    if (nxt_slow_path(nxt_http_limit_req == NULL)) {
        nxt_str_null(&zone);

        value = nxt_conf_get_path(cv, &zone_path);
        if (value != NULL) {
            nxt_conf_get_string(value, &zone);
        }

        if (!tmcf->restored) {
            nxt_alert(task, "the limit_req module is not loaded: the zone "
                      "\"%V\" cannot be used", &zone);
            return NXT_ERROR;
        }

        nxt_alert(task, "the limit_req module is not loaded: the requests "
                  "of the zone \"%V\" are not limited", &zone);
        return NXT_OK;
    }
#endif

    return nxt_http_limit_req->conf_init(task, tmcf, action, cv);
}


void
nxt_http_limit_req_zones_apply(nxt_task_t *task, nxt_router_conf_t *rtcf)
{
#if (NXT_HAVE_LIMIT_REQ_MODULE)
    if (nxt_slow_path(nxt_http_limit_req == NULL)) {
        return;
    }
#endif

    nxt_http_limit_req->zones_apply(task, rtcf);
}


void
nxt_http_limit_req_zones_release(nxt_task_t *task,
    nxt_thread_spinlock_t *lock, nxt_router_conf_t *rtcf)
{
    /* There are no zones without the module. */

    if (rtcf->limit_zones != NULL) {
        nxt_http_limit_req->zones_release(task, lock, rtcf);
    }
}
