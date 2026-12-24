
/*
 * Copyright (C) FreeUnit Community
 */

#ifndef _NXT_HTTP_LIMIT_REQ_H_INCLUDED_
#define _NXT_HTTP_LIMIT_REQ_H_INCLUDED_


#include <nxt_limit_zone.h>


/*
 * "limit_req" of a route action: a request rate limit on the zone object
 * of nxt_limit_zone.c, keyed by the client address or by "key".  HTTP routing runs in
 * one process, the router, so the zone is in its heap under a spin lock;
 * every router thread takes the same lock and the same bucket.
 *
 * A zone is named by the actions that use it and is kept across a
 * reconfiguration by a count, as the access log is: with the same name,
 * the same size and the same "key" the buckets and the counters stay; a new
 * size or a new "key" is a new zone.
 */

/* "zone": "name" without a size. */
#define NXT_HTTP_LIMIT_REQ_KEYS_DEFAULT  4096

/*
 * The zones of one configuration: at most this many, with this many keys
 * in all.  A zone takes its memory when the configuration is applied: 52
 * bytes per key and a pool of 32 KiB, so the zones take about 84 MiB at
 * most.
 */
#define NXT_HTTP_LIMIT_REQ_ZONES_MAX     1024
#define NXT_HTTP_LIMIT_REQ_KEYS_TOTAL    NXT_LIMIT_KEYS_MAX


typedef enum {
    NXT_HTTP_LIMIT_REQ_HEADERS = 0,
    NXT_HTTP_LIMIT_REQ_BODY,
} nxt_http_limit_req_stage_t;


typedef struct {
    nxt_limit_zone_t            *zone;
    /* The zone, its arena and this object live here. */
    nxt_mp_t                    *mp;

    /* The link in the router's live zones and the count; under its lock. */
    nxt_queue_link_t            link;
    uint32_t                    count;
    /*
     * The applied configuration has the zone, so /status shows it; under
     * the router lock.  A zone of a configuration that is not applied yet,
     * or of an older one that a request still holds, is not shown.
     */
    uint8_t                     current;  /* 1 bit */

    nxt_str_t                   name;
    /* The template of "key"; empty: the client address. */
    nxt_str_t                   key;
} nxt_http_limit_zone_t;


/* A reference of a configuration to a zone, with the parameters it asks. */

typedef struct {
    nxt_http_limit_zone_t       *zone;
    uint32_t                    keys_max;
    uint32_t                    rate;
    uint32_t                    burst;
    uint8_t                     dry_run;  /* 1 bit */
} nxt_http_limit_zone_conf_t;


struct nxt_http_limit_req_s {
    nxt_http_limit_zone_t       *zone;
    /* The zone in rtcf->limit_zones, and its bit in the request. */
    uint32_t                    index;
    /* NULL: the key is the client address. */
    nxt_tstr_t                  *key;
    uint8_t                     stage;  /* nxt_http_limit_req_stage_t */
    /* The requests above the limit are counted and logged, and pass. */
    uint8_t                     dry_run;  /* 1 bit */
};


/*
 * The limiter is in unitd, or in the file "limit_req*.filter.so" of the
 * modules directory (--limit-req-module).  The table is all that unitd calls
 * in it.  It starts with nxt_core_module_head_t.
 */

#define NXT_HTTP_LIMIT_REQ_LIB_VERSION  1

typedef struct {
    uint32_t        version;        /* Must stay the first member. */
    uint32_t        compat_length;  /* In bytes. */
    const uint32_t  *compat;

    /* The configuration, on the main thread of the router. */
    nxt_int_t       (*conf_init)(nxt_task_t *task,
                                 nxt_router_temp_conf_t *tmcf,
                                 nxt_http_action_t *action,
                                 nxt_conf_value_t *cv);
    void            (*zones_apply)(nxt_task_t *task, nxt_router_conf_t *rtcf);
    /* On any thread; only when the configuration has zones. */
    void            (*zones_release)(nxt_task_t *task,
                                     nxt_thread_spinlock_t *lock,
                                     nxt_router_conf_t *rtcf);

    /*
     * A request.  Not NXT_OK: the response is sent, and the caller leaves
     * the request alone.
     */
    nxt_int_t       (*headers)(nxt_task_t *task, nxt_http_request_t *r);
    nxt_int_t       (*check)(nxt_task_t *task, nxt_http_request_t *r,
                             nxt_http_limit_req_t *limit);
} nxt_http_limit_req_lib_t;


/*
 * The items that must be equal in the module and in unitd: the release, the
 * debug build, the options that change a type, and the sizes of the types
 * that both of them access.  /status reads the zones without a call.
 */
#define NXT_HTTP_LIMIT_REQ_LIB_COMPAT                                         \
    {                                                                         \
        NXT_VERNUM,                                                           \
        NXT_DEBUG,                                                            \
        NXT_HTTP_PROTO_LIB_OPTIONS,                                           \
        sizeof(nxt_http_limit_req_lib_t),                                     \
        sizeof(nxt_http_limit_req_t),                                         \
        sizeof(nxt_http_limit_zone_t),                                        \
        sizeof(nxt_http_limit_zone_conf_t),                                   \
        sizeof(nxt_limit_zone_t),                                             \
        sizeof(nxt_http_request_t),                                           \
        sizeof(nxt_http_action_t),                                            \
        sizeof(nxt_socket_conf_t),                                            \
        sizeof(nxt_socket_conf_joint_t),                                      \
        sizeof(nxt_router_t),                                                 \
        sizeof(nxt_router_conf_t),                                            \
        sizeof(nxt_router_temp_conf_t),                                       \
        sizeof(nxt_tstr_cache_t),                                             \
        sizeof(nxt_conf_map_t),                                               \
        sizeof(nxt_array_t),                                                  \
        sizeof(nxt_sockaddr_t),                                               \
        sizeof(nxt_event_engine_t),                                           \
        sizeof(nxt_timer_t),                                                  \
        sizeof(nxt_task_t),                                                   \
        sizeof(nxt_thread_t),                                                 \
        sizeof(nxt_runtime_t),                                                \
        sizeof(nxt_log_t),                                                    \
        sizeof(nxt_log_moderation_t),                                         \
    }


#if (NXT_HTTP_MODULE_BUILD)
/* The loader finds the table by this name. */
#define nxt_http_limit_req_lib  nxt_http_limit_req_module
NXT_EXPORT extern const nxt_http_limit_req_lib_t  nxt_http_limit_req_module;

#else
extern const nxt_http_limit_req_lib_t  nxt_http_limit_req_lib;
#endif


/* The table in use; NULL when the file of the module could not be loaded. */
#if (NXT_HAVE_LIMIT_REQ_MODULE)
extern const nxt_http_limit_req_lib_t  *nxt_http_limit_req;
#else
extern const nxt_http_limit_req_lib_t  *const nxt_http_limit_req;
#endif


void nxt_http_limit_req_load(nxt_task_t *task);
NXT_HTTP_API nxt_int_t nxt_http_limit_req_zone_parse(const nxt_str_t *zone,
    nxt_str_t *name, uint32_t *keys_max);
size_t nxt_http_limit_req_key(const nxt_sockaddr_t *sa, u_char *key);

nxt_int_t nxt_http_limit_req_init(nxt_task_t *task,
    nxt_router_temp_conf_t *tmcf, nxt_http_action_t *action,
    nxt_conf_value_t *cv);
void nxt_http_limit_req_zones_apply(nxt_task_t *task,
    nxt_router_conf_t *rtcf);
void nxt_http_limit_req_zones_release(nxt_task_t *task,
    nxt_thread_spinlock_t *lock, nxt_router_conf_t *rtcf);


#endif /* _NXT_HTTP_LIMIT_REQ_H_INCLUDED_ */
