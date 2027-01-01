
/*
 * Copyright (C) Igor Sysoev
 * Copyright (C) NGINX, Inc.
 */

#ifndef _NXT_HTTP_H_INCLUDED_
#define _NXT_HTTP_H_INCLUDED_

#include <nxt_regex.h>
#include <nxt_otel.h>


typedef enum {
    NXT_HTTP_UNSET = -1,
    NXT_HTTP_INVALID = 0,

    NXT_HTTP_CONTINUE = 100,
    NXT_HTTP_SWITCHING_PROTOCOLS = 101,

    NXT_HTTP_OK = 200,
    NXT_HTTP_PARTIAL_CONTENT = 206,
    NXT_HTTP_NO_CONTENT = 204,

    NXT_HTTP_MULTIPLE_CHOICES = 300,
    NXT_HTTP_MOVED_PERMANENTLY = 301,
    NXT_HTTP_FOUND = 302,
    NXT_HTTP_SEE_OTHER = 303,
    NXT_HTTP_NOT_MODIFIED = 304,
    NXT_HTTP_TEMPORARY_REDIRECT = 307,
    NXT_HTTP_PERMANENT_REDIRECT = 308,

    NXT_HTTP_BAD_REQUEST = 400,
    NXT_HTTP_FORBIDDEN = 403,
    NXT_HTTP_NOT_FOUND = 404,
    NXT_HTTP_METHOD_NOT_ALLOWED = 405,
    NXT_HTTP_NOT_ACCEPTABLE = 406,
    NXT_HTTP_REQUEST_TIMEOUT = 408,
    NXT_HTTP_LENGTH_REQUIRED = 411,
    NXT_HTTP_PRECONDITION_FAILED = 412,
    NXT_HTTP_PAYLOAD_TOO_LARGE = 413,
    NXT_HTTP_URI_TOO_LONG = 414,
    NXT_HTTP_RANGE_NOT_SATISFIABLE = 416,
    NXT_HTTP_UPGRADE_REQUIRED = 426,
    NXT_HTTP_TOO_MANY_REQUESTS = 429,
    NXT_HTTP_REQUEST_HEADER_FIELDS_TOO_LARGE = 431,

    NXT_HTTP_TO_HTTPS = 497,

    NXT_HTTP_INTERNAL_SERVER_ERROR = 500,
    NXT_HTTP_NOT_IMPLEMENTED = 501,
    NXT_HTTP_BAD_GATEWAY = 502,
    NXT_HTTP_SERVICE_UNAVAILABLE = 503,
    NXT_HTTP_GATEWAY_TIMEOUT = 504,
    NXT_HTTP_VERSION_NOT_SUPPORTED = 505,
    NXT_HTTP_SERVER_ERROR_MAX = 599,

    NXT_HTTP_STATUS_MAX = 999,
} nxt_http_status_t;


typedef enum {
    NXT_HTTP_TE_NONE = 0,
    NXT_HTTP_TE_CHUNKED = 1,
    NXT_HTTP_TE_UNSUPPORTED = 2,
} nxt_http_te_t;


/* What "response_headers" will do to one response field. */
typedef enum {
    NXT_HTTP_SET_HEADER_NONE = 0,
    NXT_HTTP_SET_HEADER_REPLACE,
    NXT_HTTP_SET_HEADER_REMOVE,
    NXT_HTTP_SET_HEADER_ERROR,
} nxt_http_set_header_op_t;


typedef struct nxt_http_set_headers_ctx_s  nxt_http_set_headers_ctx_t;


typedef enum {
    NXT_HTTP_PROTO_H1 = 0,
    NXT_HTTP_PROTO_H2,
    NXT_HTTP_PROTO_H3,
    NXT_HTTP_PROTO_DEVNULL,
    NXT_HTTP_PROTO_MAX,
} nxt_http_protocol_t;


typedef struct {
    nxt_work_handler_t              ready_handler;
    nxt_work_handler_t              error_handler;
} nxt_http_request_state_t;


typedef struct nxt_h1proto_s        nxt_h1proto_t;
struct nxt_http_stream_s;

typedef union {
    void                            *any;
    nxt_h1proto_t                   *h1;
    /* The protocols with many requests in a connection. */
    struct nxt_http_stream_s        *stream;
} nxt_http_proto_t;


#define nxt_http_field_name_set(_field, _name)                                \
    do {                                                                      \
        (_field)->name_length = nxt_length(_name);                            \
        (_field)->name = (u_char *) _name;                                    \
    } while (0)


#define nxt_http_field_set(_field, _name, _value)                             \
    do {                                                                      \
        (_field)->name_length = nxt_length(_name);                            \
        (_field)->value_length = nxt_length(_value);                          \
        (_field)->name = (u_char *) _name;                                    \
        (_field)->value = (u_char *) _value;                                  \
    } while (0)


typedef struct {
    nxt_http_field_t                inline_fields[16];
    nxt_list_t                      *fields;
    nxt_http_field_t                *date;
    nxt_http_field_t                *content_type;
    nxt_http_field_t                *content_length;
    nxt_off_t                       content_length_n;
    const nxt_str_t                 *mime_type;

    /*
     * The response was chosen by negotiation on Accept-Encoding, so its Vary
     * must name that header.  Kept on the response because "response_headers"
     * is applied after the header is generated and may replace or remove it;
     * nxt_http_request_header_send() re-asserts it once that has run.
     */
    uint8_t                         vary_accept_encoding;  /* 1 bit */

    /*
     * After the pointers, not in front of "fields": a byte there leaves
     * seven bytes of padding.
     */
    uint8_t                         num_inline_fields;
} nxt_http_response_t;


nxt_inline nxt_http_field_t *
nxt_http_resp_field_add(nxt_http_response_t *resp, nxt_mp_t *mp)
{
    if (resp->num_inline_fields < 16) {
        return &resp->inline_fields[resp->num_inline_fields++];
    }

    if (resp->fields == NULL) {
        resp->fields = nxt_list_create(mp, 8, sizeof(nxt_http_field_t));
        if (nxt_slow_path(resp->fields == NULL)) {
            return NULL;
        }
    }

    return nxt_list_add(resp->fields);
}


nxt_inline nxt_http_field_t *
nxt_http_resp_field_zero_add(nxt_http_response_t *resp, nxt_mp_t *mp)
{
    nxt_http_field_t  *field;

    field = nxt_http_resp_field_add(resp, mp);
    if (nxt_fast_path(field != NULL)) {
        nxt_memzero(field, sizeof(nxt_http_field_t));
    }

    return field;
}


typedef struct nxt_upstream_server_s  nxt_upstream_server_t;

typedef struct {
    nxt_http_proto_t                proto;
    nxt_http_request_t              *request;
    nxt_upstream_server_t           *server;
    nxt_http_field_t                inline_fields[16];
    nxt_list_t                      *fields;
    nxt_buf_t                       *body;

    nxt_http_status_t               status:16;
    nxt_http_protocol_t             protocol:8;       /* 2 bits */
    uint8_t                         header_received;  /* 1 bit  */
    uint8_t                         closed;           /* 1 bit  */
    /* number of 1xx responses dropped */
    uint8_t                         num_interim;

    /*
     * After the pointers, not in front of "fields": a byte there leaves
     * seven bytes of padding.
     */
    uint8_t                         num_inline_fields;
    /* A read of the upstream runs, or its result is not handled yet. */
    uint8_t                         reading;          /* 1 bit  */
    /* body buffers read from the upstream and not sent yet */
    uint32_t                        num_buffers;
} nxt_http_peer_t;


typedef struct {
    nxt_http_action_t           *action;
    nxt_str_t                   share;
#if (NXT_HAVE_OPENAT2)
    nxt_str_t                   chroot;
#endif
    uint32_t                    share_idx;
    uint8_t                     need_body;  /* 1 bit */
    nxt_http_status_t           status:16;
} nxt_http_static_ctx_t;


struct nxt_http_request_s {
    nxt_http_proto_t                proto;
    nxt_socket_conf_joint_t         *conf;

    nxt_mp_t                        *mem_pool;

    nxt_buf_t                       *body;
    nxt_buf_t                       *ws_frame;
    nxt_buf_t                       *out;
    const nxt_http_request_state_t  *state;

    /* Bytes still to come of the application's current websocket frame. */
    size_t                          ws_app_rest;

    nxt_nsec_t                      start_time;

    nxt_str_t                       host;
    nxt_str_t                       server_name;
    nxt_str_t                       request_line;
    nxt_str_t                       target;
    nxt_str_t                       version;
    nxt_str_t                       *method;
    nxt_str_t                       *path;
    nxt_str_t                       *args;

    nxt_str_t                       args_decoded;
    nxt_array_t                     *arguments;  /* of nxt_http_name_value_t */
    nxt_array_t                     *cookies;    /* of nxt_http_name_value_t */
    nxt_http_field_t                inline_fields[16];
    nxt_list_t                      *fields;
    nxt_http_field_t                *content_type;
    nxt_http_field_t                *content_length;
    nxt_http_field_t                *chunked_field;
    nxt_http_field_t                *cookie;
    nxt_http_field_t                *referer;
    nxt_http_field_t                *user_agent;
    nxt_http_field_t                *authorization;
    nxt_off_t                       content_length_n;

    nxt_sockaddr_t                  *remote;
    nxt_sockaddr_t                  *local;
    nxt_task_t                      task;

    nxt_timer_t                     timer;
    void                            *timer_data;

    nxt_tstr_query_t                *tstr_query;
    nxt_tstr_cache_t                tstr_cache;
    nxt_http_set_headers_ctx_t      *set_headers;

    nxt_http_action_t               *action;
    /*
     * The routes that the "limit_req" headers stage matched before the
     * body; the route handler takes the same steps.  NULL without it.
     */
    nxt_array_t                     *route_peeks;
    /* A bit for each "limit_req" zone that counted the request. */
    u_char                          *limit_req_counted;
    void                            *req_rpc_data;

    nxt_http_peer_t                 *peer;
    nxt_buf_t                       *last;

    nxt_queue_link_t                app_link;   /* nxt_app_t.ack_waiting_req */
    nxt_event_engine_t              *engine;
    nxt_work_t                      err_work;
    nxt_work_t                      requeue_work;
    nxt_timer_t                     requeue_timer;
    /* Set while the request counts in app->resend_pending. */
    struct nxt_app_s                *resend_app;

    nxt_http_response_t             resp;

#if (NXT_HAVE_OTEL)
    nxt_otel_state_t                *otel;
#endif

    nxt_http_static_ctx_t           static_ctx;

    /* Set by nxt_http_comp_check_acceptable(), from mem_pool. */
    nxt_http_comp_ctx_t             *comp_ctx;

    /* When a websocket frame first found the application queue full. */
    nxt_msec_t                      ws_paused_at;

    nxt_http_status_t               status:16;

    uint8_t                         log_route;    /* 1 bit */
    uint8_t                         uri_changed;  /* 1 bit */

    uint8_t                         pass_count;   /* 8 bits */
    uint8_t                         app_target;
    nxt_http_protocol_t             protocol:8;   /* 2 bits */
    uint8_t                         tls;          /* 1 bit  */
    uint8_t                         logged;       /* 1 bit  */
    uint8_t                         header_sent;  /* 1 bit  */
    uint8_t                         inconsistent; /* 1 bit  */
    uint8_t                         ws_paused;    /* 1 bit  */
    /* A CLOSE frame went to the client, the router's or the application's. */
    uint8_t                         ws_closed;    /* 1 bit  */
    uint8_t                         truncated;    /* 1 bit  */
    uint8_t                         error;        /* 1 bit  */
    uint8_t                         websocket_handshake;  /* 1 bit */
    /* The router decided this response is a WebSocket upgrade. */
    uint8_t                         websocket_upgrade;    /* 1 bit */
    uint8_t                         chunked;  /* 1 bit */
    uint8_t                         no_body;  /* 1 bit */

    /*
     * After the byte flags, not in front of "fields": a byte there leaves
     * seven bytes of padding.
     */
    uint8_t                         num_inline_fields;
};


nxt_inline nxt_http_field_t *
nxt_http_req_field_add(nxt_http_request_t *r)
{
    if (r->num_inline_fields < 16) {
        return &r->inline_fields[r->num_inline_fields++];
    }

    if (r->fields == NULL) {
        r->fields = nxt_list_create(r->mem_pool, 8, sizeof(nxt_http_field_t));
        if (nxt_slow_path(r->fields == NULL)) {
            return NULL;
        }
    }

    return nxt_list_add(r->fields);
}


nxt_inline nxt_http_field_t *
nxt_http_req_field_zero_add(nxt_http_request_t *r)
{
    nxt_http_field_t  *field;

    field = nxt_http_req_field_add(r);
    if (nxt_fast_path(field != NULL)) {
        nxt_memzero(field, sizeof(nxt_http_field_t));
    }

    return field;
}


typedef struct {
    uint16_t                        hash;
    uint16_t                        name_length;
    uint32_t                        value_length;
    u_char                          *name;
    u_char                          *value;
} nxt_http_name_value_t;


typedef enum {
    NXT_HTTP_URI_ENCODING_NONE = 0,
    NXT_HTTP_URI_ENCODING,
    NXT_HTTP_URI_ENCODING_PLUS
} nxt_http_uri_encoding_t;


typedef struct nxt_http_route_s            nxt_http_route_t;
typedef struct nxt_http_route_rule_s       nxt_http_route_rule_t;
typedef struct nxt_http_route_addr_rule_s  nxt_http_route_addr_rule_t;
typedef struct nxt_http_limit_req_s        nxt_http_limit_req_t;


typedef struct {
    nxt_conf_value_t                *rewrite;
    nxt_conf_value_t                *set_headers;
    nxt_conf_value_t                *pass;
    nxt_conf_value_t                *ret;
    nxt_conf_value_t                *location;
    nxt_conf_value_t                *proxy;
    nxt_conf_value_t                *share;
    nxt_conf_value_t                *index;
    nxt_str_t                       chroot;
    nxt_conf_value_t                *follow_symlinks;
    nxt_conf_value_t                *traverse_mounts;
    nxt_conf_value_t                *types;
    nxt_conf_value_t                *fallback;
    nxt_conf_value_t                *limit_req;
} nxt_http_action_conf_t;


struct nxt_http_action_s {
    nxt_http_action_t               *(*handler)(nxt_task_t *task,
                                        nxt_http_request_t *r,
                                        nxt_http_action_t *action);
    union {
        void                        *conf;
        nxt_http_route_t            *route;
        nxt_upstream_t              *upstream;
        uint32_t                    upstream_number;
        nxt_tstr_t                  *tstr;
        nxt_str_t                   *pass;
    } u;

    nxt_tstr_t                      *rewrite;
    nxt_array_t                     *set_headers;  /* of nxt_http_field_t */
    nxt_http_action_t               *fallback;
    nxt_http_limit_req_t            *limit_req;

    /* Key names in "response_headers", set by nxt_http_set_headers_init(). */
    uint8_t                         set_headers_validators;  /* 1 bit */
    uint8_t                         set_headers_encoding;    /* 1 bit */
};


#include <nxt_http_stream.h>


typedef struct {
    /* The ALPN name. */
    nxt_str_t  alpn;

    /*
     * The connection preface is over.  c->read is NULL or an empty buffer
     * for the first read.  The protocol sets c->read_state and queues its
     * read before it returns: a step of the preface that was limited by the
     * read timer arms the timer again after this call.
     */
    void (*conn_start)(nxt_task_t *task, nxt_conn_t *c);
    /*
     * The wait for the first byte is over: a timeout, or the listener
     * closes.  The protocol can send a last response, and closes.
     */
    void (*conn_idle_close)(nxt_task_t *task, nxt_conn_t *c);
    /*
     * A listener has got a new configuration or closes, or the engine stops.
     * The protocol tells its clients to leave the connections that have to
     * go.  It runs on the thread of the engine.  NULL if the protocol sees
     * the change at its next read.
     */
    void (*conns_drain)(nxt_task_t *task, nxt_event_engine_t *engine);
    /* The client connection that carries the request. */
    nxt_conn_t *(*request_conn)(nxt_http_proto_t proto);

    void (*body_read)(nxt_task_t *task, nxt_http_request_t *r);
    void (*local_addr)(nxt_task_t *task, nxt_http_request_t *r);
    void (*header_send)(nxt_task_t *task, nxt_http_request_t *r,
        nxt_work_handler_t body_handler, void *data);
    void (*send)(nxt_task_t *task, nxt_http_request_t *r, nxt_buf_t *out);
    nxt_off_t (*body_bytes_sent)(nxt_task_t *task, nxt_http_proto_t proto);
    void (*discard)(nxt_task_t *task, nxt_http_request_t *r, nxt_buf_t *last);
    void (*close)(nxt_task_t *task, nxt_http_proto_t proto,
        nxt_socket_conf_joint_t *joint);

    void (*peer_connect)(nxt_task_t *task, nxt_http_peer_t *peer);
    void (*peer_header_send)(nxt_task_t *task, nxt_http_peer_t *peer);
    void (*peer_header_read)(nxt_task_t *task, nxt_http_peer_t *peer);
    void (*peer_read)(nxt_task_t *task, nxt_http_peer_t *peer);
    void (*peer_close)(nxt_task_t *task, nxt_http_peer_t *peer);

    void (*ws_start)(nxt_task_t *task, nxt_http_request_t *r);
    /* A part of a message of the application is in the output chain. */
    void (*ws_app_sent)(nxt_task_t *task, nxt_http_request_t *r);
    void (*ws_frame_start)(nxt_task_t *task, nxt_http_request_t *r,
        nxt_buf_t *ws_frame);

    /*
     * The response fields that the protocol adds, for the variables.
     * resp_connection() returns 0 for "close", 1 for "keep-alive", and
     * -1 if the response has no "Connection" field.
     */
    nxt_int_t (*resp_connection)(nxt_task_t *task, nxt_http_proto_t proto);
    nxt_bool_t (*resp_chunked)(nxt_task_t *task, nxt_http_proto_t proto);
} nxt_http_proto_table_t;


/* Change the version when nxt_http_proto_lib_t or the table changes. */
#define NXT_HTTP_PROTO_LIB_VERSION  2

/*
 * The initializer of a uint32_t array that must be equal in a backend and
 * in the core: the release, the debug build, the configuration options that
 * change a type, and the sizes of the types that both of them access.
 * Include nxt_router.h and nxt_upstream.h before the use.
 */
#define NXT_HTTP_PROTO_LIB_COMPAT                                             \
    {                                                                         \
        NXT_VERNUM,                                                           \
        NXT_DEBUG,                                                            \
        NXT_HTTP_PROTO_LIB_OPTIONS,                                           \
        sizeof(nxt_http_proto_lib_t),                                         \
        sizeof(nxt_http_proto_table_t),                                       \
        sizeof(nxt_http_request_t),                                           \
        sizeof(nxt_http_request_state_t),                                     \
        sizeof(nxt_http_response_t),                                          \
        sizeof(nxt_http_peer_t),                                              \
        sizeof(nxt_http_field_t),                                             \
        sizeof(nxt_http_field_proc_t),                                        \
        sizeof(nxt_http_stream_t),                                            \
        sizeof(nxt_upstream_server_t),                                        \
        sizeof(nxt_socket_conf_t),                                            \
        sizeof(nxt_socket_conf_joint_t),                                      \
        sizeof(nxt_router_conf_t),                                            \
        sizeof(nxt_conn_t),                                                   \
        sizeof(nxt_conn_io_t),                                                \
        sizeof(nxt_conn_state_t),                                             \
        sizeof(nxt_listen_event_t),                                           \
        sizeof(nxt_sockaddr_t),                                               \
        sizeof(nxt_buf_t),                                                    \
        sizeof(nxt_buf_mem_t),                                                \
        sizeof(nxt_list_t),                                                   \
        sizeof(nxt_lvlhsh_proto_t),                                           \
        sizeof(nxt_lvlhsh_query_t),                                           \
        sizeof(nxt_event_engine_t),                                           \
        sizeof(nxt_timer_t),                                                  \
        sizeof(nxt_task_t),                                                   \
        sizeof(nxt_work_queue_t),                                             \
        sizeof(nxt_thread_t),                                                 \
        sizeof(nxt_runtime_t),                                                \
        sizeof(nxt_log_t),                                                    \
        sizeof(nxt_time_string_t),                                            \
        NXT_HTTP_PROTO_LIB_OTEL_SIZE,                                         \
    }

#define NXT_HTTP_PROTO_LIB_OPTIONS                                            \
    (NXT_HTTP_PROTO_LIB_TLS                                                   \
     | NXT_HTTP_PROTO_LIB_OTEL                                                \
     | NXT_HTTP_PROTO_LIB_OPENAT2)

#if (NXT_TLS)
#define NXT_HTTP_PROTO_LIB_TLS      1
#else
#define NXT_HTTP_PROTO_LIB_TLS      0
#endif

#if (NXT_HAVE_OTEL)
#define NXT_HTTP_PROTO_LIB_OTEL     2
#define NXT_HTTP_PROTO_LIB_OTEL_SIZE  sizeof(nxt_otel_state_t)
#else
#define NXT_HTTP_PROTO_LIB_OTEL     0
#define NXT_HTTP_PROTO_LIB_OTEL_SIZE  0
#endif

#if (NXT_HAVE_OPENAT2)
#define NXT_HTTP_PROTO_LIB_OPENAT2  4
#else
#define NXT_HTTP_PROTO_LIB_OPENAT2  0
#endif


/* It starts with nxt_core_module_head_t. */
typedef struct {
    uint32_t                    version;  /* Must stay the first member. */
    uint32_t                    compat_length;  /* In bytes. */
    const uint32_t              *compat;

    nxt_http_protocol_t         protocol;
    nxt_int_t                   (*init)(nxt_task_t *task);

    nxt_http_proto_table_t      table;
} nxt_http_proto_lib_t;


typedef struct {
    nxt_str_t                   *header;
    uint32_t                    header_hash;
} nxt_http_forward_header_t;


struct nxt_http_forward_s {
    nxt_http_forward_header_t   client_ip;
    nxt_http_forward_header_t   protocol;
    nxt_http_route_addr_rule_t  *source;
    uint8_t                     recursive;    /* 1 bit */
};


#define NXT_HTTP_DATE_LEN  nxt_length("Wed, 31 Dec 1986 16:40:00 GMT")

/*
 * An HTTP date has a year of 4 digits, and "%4d" pads a smaller year with
 * spaces.  So nxt_http_date() gives a valid date only from January 1, 1000
 * to December 31, 9999.  nxt_gmtime() is exact in this range.  Outside it,
 * nxt_gmtime() can give a month that is not an index of the name table.
 * A caller with a time that is not the current time, such as
 * a file mtime, checks it with nxt_http_date_valid() first.  A 4-byte
 * nxt_time_t is always in this range.
 */

#define NXT_HTTP_DATE_MIN  (-30610224000LL)  /* Wed, 01 Jan 1000 00:00:00. */
#define NXT_HTTP_DATE_MAX  253402300799LL    /* Fri, 31 Dec 9999 23:59:59. */

nxt_inline nxt_bool_t
nxt_http_date_valid(nxt_time_t t)
{
#if (NXT_TIME_T_SIZE > 4)
    return (t >= NXT_HTTP_DATE_MIN && t <= NXT_HTTP_DATE_MAX);
#else
    return 1;
#endif
}


nxt_inline u_char *
nxt_http_date(u_char *buf, struct tm *tm)
{
    static const char * const  week[] = { "Sun", "Mon", "Tue", "Wed", "Thu",
                                          "Fri", "Sat" };

    static const char * const  month[] = { "Jan", "Feb", "Mar", "Apr", "May",
                                           "Jun", "Jul", "Aug", "Sep", "Oct",
                                           "Nov", "Dec" };

    return nxt_sprintf(buf, buf + NXT_HTTP_DATE_LEN,
                       "%s, %02d %s %4d %02d:%02d:%02d GMT",
                       week[tm->tm_wday], tm->tm_mday,
                       month[tm->tm_mon], tm->tm_year + 1900,
                       tm->tm_hour, tm->tm_min, tm->tm_sec);
}


/*
 * The request fields that have a meaning for the core in every protocol:
 * the common part of the field table of a protocol.
 */
#define NXT_HTTP_REQUEST_FIELDS                                               \
    { nxt_string("Host"),              &nxt_http_request_host, 0 },           \
    { nxt_string("Cookie"),            &nxt_http_request_field,               \
        offsetof(nxt_http_request_t, cookie) },                               \
    { nxt_string("Referer"),           &nxt_http_request_field,               \
        offsetof(nxt_http_request_t, referer) },                              \
    { nxt_string("User-Agent"),        &nxt_http_request_field,               \
        offsetof(nxt_http_request_t, user_agent) },                           \
    { nxt_string("Content-Type"),      &nxt_http_request_field,               \
        offsetof(nxt_http_request_t, content_type) },                         \
    { nxt_string("Content-Length"),    &nxt_http_request_content_length, 0 }, \
    { nxt_string("Authorization"),     &nxt_http_request_field,               \
        offsetof(nxt_http_request_t, authorization) },                        \
    NXT_HTTP_REQUEST_OTEL_FIELDS

#if (NXT_HAVE_OTEL)
#define NXT_HTTP_REQUEST_OTEL_FIELDS                                          \
    { nxt_string("Traceparent"),       &nxt_otel_parse_traceparent, 0 },      \
    { nxt_string("Tracestate"),        &nxt_otel_parse_tracestate,  0 },
#else
#define NXT_HTTP_REQUEST_OTEL_FIELDS
#endif


nxt_int_t nxt_http_init(nxt_task_t *task);
nxt_int_t nxt_http_response_hash_init(nxt_task_t *task);

void nxt_http_conn_init(nxt_task_t *task, void *obj, void *data);
NXT_HTTP_API void nxt_http_conn_closing(nxt_task_t *task, nxt_conn_t *c);
NXT_HTTP_API nxt_msec_t nxt_http_conn_timer_value(nxt_conn_t *c,
    uintptr_t data);

NXT_HTTP_API nxt_http_request_t *nxt_http_request_create(nxt_task_t *task);
NXT_HTTP_API void nxt_http_request_error(nxt_task_t *task,
    nxt_http_request_t *r, nxt_http_status_t status);
NXT_HTTP_API void nxt_http_request_error_retry_after(nxt_task_t *task,
    nxt_http_request_t *r, nxt_http_status_t status, uint32_t retry_after);
void nxt_http_request_read_body(nxt_task_t *task, nxt_http_request_t *r);
NXT_HTTP_API nxt_int_t nxt_http_request_body_alloc(nxt_task_t *task,
    nxt_http_request_t *r, size_t body_length);
void nxt_http_request_header_send(nxt_task_t *task, nxt_http_request_t *r,
    nxt_work_handler_t body_handler, void *data);
NXT_HTTP_API void nxt_http_request_ws_frame_start(nxt_task_t *task,
    nxt_http_request_t *r, nxt_buf_t *ws_frame);
void nxt_http_websocket_app_frame(nxt_http_request_t *r, nxt_buf_t *b);
NXT_HTTP_API void nxt_http_request_send(nxt_task_t *task, nxt_http_request_t *r,
    nxt_buf_t *out);
NXT_HTTP_API nxt_bool_t nxt_http_request_is_bodyless_final(
    nxt_http_request_t *r, nxt_http_status_t status);
nxt_bool_t nxt_http_status_no_representation(nxt_http_status_t status);
NXT_HTTP_API nxt_buf_t *nxt_http_buf_mem(nxt_task_t *task,
    nxt_http_request_t *r, size_t size);
NXT_HTTP_API nxt_buf_t *nxt_http_buf_last(nxt_http_request_t *r);
NXT_HTTP_API void nxt_http_request_error_handler(nxt_task_t *task, void *obj,
    void *data);
NXT_HTTP_API void nxt_http_request_close_handler(nxt_task_t *task, void *obj,
    void *data);
void nxt_http_request_body_cancel(nxt_task_t *task, nxt_http_request_t *r,
    nxt_buf_t *out);

NXT_HTTP_API nxt_int_t nxt_http_request_host(void *ctx, nxt_http_field_t *field,
    uintptr_t data);
nxt_int_t nxt_http_validate_host(nxt_str_t *host, nxt_mp_t *mp);
NXT_HTTP_API nxt_int_t nxt_http_request_field(void *ctx,
    nxt_http_field_t *field, uintptr_t offset);
NXT_HTTP_API nxt_int_t nxt_http_request_content_length(void *ctx,
    nxt_http_field_t *field, uintptr_t data);

nxt_array_t *nxt_http_arguments_parse(nxt_http_request_t *r);
nxt_array_t *nxt_http_cookies_parse(nxt_http_request_t *r);

int64_t nxt_http_field_hash(nxt_mp_t *mp, nxt_str_t *name,
    nxt_bool_t case_sensitive, uint8_t encoding);
int64_t nxt_http_argument_hash(nxt_mp_t *mp, nxt_str_t *name);
int64_t nxt_http_header_hash(nxt_mp_t *mp, nxt_str_t *name);
int64_t nxt_http_cookie_hash(nxt_mp_t *mp, nxt_str_t *name);

nxt_http_routes_t *nxt_http_routes_create(nxt_task_t *task,
    nxt_router_temp_conf_t *tmcf, nxt_conf_value_t *routes_conf);
nxt_http_action_t *nxt_http_action_create(nxt_task_t *task,
    nxt_router_temp_conf_t *tmcf, nxt_str_t *pass);
nxt_int_t nxt_http_routes_resolve(nxt_task_t *task,
    nxt_router_temp_conf_t *tmcf);
NXT_HTTP_API nxt_http_action_t *nxt_http_route_peek(nxt_task_t *task,
    nxt_http_request_t *r, nxt_http_action_t *action);
nxt_int_t nxt_http_pass_segments(nxt_mp_t *mp, nxt_str_t *pass,
    nxt_str_t *segments, nxt_uint_t n);
nxt_http_action_t *nxt_http_pass_application(nxt_task_t *task,
    nxt_router_conf_t *rtcf, nxt_str_t *name);
nxt_http_route_addr_rule_t *nxt_http_route_addr_rule_create(
    nxt_task_t *task, nxt_mp_t *mp, nxt_conf_value_t *cv);
nxt_int_t nxt_http_route_addr_rule(nxt_http_request_t *r,
    nxt_http_route_addr_rule_t *addr_rule, nxt_sockaddr_t *sockaddr);
nxt_http_route_rule_t *nxt_http_route_types_rule_create(nxt_task_t *task,
    nxt_mp_t *mp, nxt_conf_value_t *types);
nxt_int_t nxt_http_route_test_rule(nxt_http_request_t *r,
    nxt_http_route_rule_t *rule, u_char *start, size_t length);

#if (NXT_TESTS && NXT_HAVE_REGEX)
/* The regex match of a route pattern, for the regex route test. */
nxt_int_t nxt_http_route_test_regex(nxt_http_request_t *r, nxt_regex_t *re,
    u_char *start, size_t length);
#endif

#if (NXT_TESTS)
/* For src/test/nxt_http_proxy_send_test.c. */
extern nxt_uint_t  nxt_http_test_buf_mem_failures;

void nxt_http_proxy_test_send_body(nxt_task_t *task, nxt_http_request_t *r);
#endif

nxt_int_t nxt_http_action_init(nxt_task_t *task, nxt_router_temp_conf_t *tmcf,
    nxt_conf_value_t *cv, nxt_http_action_t *action);
void nxt_http_request_action(nxt_task_t *task, nxt_http_request_t *r,
    nxt_http_action_t *action);
void nxt_http_request_action_run(nxt_task_t *task, nxt_http_request_t *r,
    nxt_http_action_t *action);

nxt_int_t nxt_upstreams_create(nxt_task_t *task, nxt_router_temp_conf_t *tmcf,
    nxt_conf_value_t *conf);
nxt_int_t nxt_upstreams_joint_create(nxt_router_temp_conf_t *tmcf,
    nxt_upstream_t ***upstream_joint);

nxt_int_t nxt_http_rewrite_init(nxt_router_conf_t *rtcf,
    nxt_http_action_t *action, nxt_http_action_conf_t *acf);
nxt_int_t nxt_http_rewrite(nxt_task_t *task, nxt_http_request_t *r);

nxt_bool_t nxt_http_set_headers_override_validators(nxt_http_request_t *r);
nxt_http_set_header_op_t nxt_http_set_headers_encoding_op(
    nxt_http_request_t *r);
nxt_int_t nxt_http_comp_merge_vary(nxt_http_request_t *r);
void nxt_http_comp_drop_accept_ranges(nxt_http_request_t *r);
nxt_int_t nxt_http_set_headers_init(nxt_router_conf_t *rtcf,
    nxt_http_action_t *action, nxt_http_action_conf_t *acf);
nxt_int_t nxt_http_set_headers(nxt_http_request_t *r);

nxt_int_t nxt_http_return_init(nxt_router_conf_t *rtcf,
    nxt_http_action_t *action, nxt_http_action_conf_t *acf);

nxt_int_t nxt_http_static_init(nxt_task_t *task, nxt_router_temp_conf_t *tmcf,
    nxt_http_action_t *action, nxt_http_action_conf_t *acf);
nxt_int_t nxt_http_static_mtypes_init(nxt_mp_t *mp, nxt_lvlhsh_t *hash);
nxt_int_t nxt_http_static_mtypes_hash_add(nxt_mp_t *mp, nxt_lvlhsh_t *hash,
    const nxt_str_t *exten, nxt_str_t *type);
nxt_str_t *nxt_http_static_mtype_get(nxt_lvlhsh_t *hash,
    const nxt_str_t *exten);
void nxt_http_static_buf_freelist_drain(void);

nxt_http_action_t *nxt_http_application_handler(nxt_task_t *task,
    nxt_http_request_t *r, nxt_http_action_t *action);
nxt_int_t nxt_upstream_find(nxt_upstreams_t *upstreams, nxt_str_t *name,
    nxt_http_action_t *action);
nxt_http_action_t *nxt_upstream_proxy_handler(nxt_task_t *task,
    nxt_http_request_t *r, nxt_upstream_t *upstream);

nxt_int_t nxt_http_proxy_init(nxt_mp_t *mp, nxt_http_action_t *action,
    nxt_http_action_conf_t *acf);
NXT_HTTP_API nxt_int_t nxt_http_proxy_date(void *ctx, nxt_http_field_t *field,
    uintptr_t data);
NXT_HTTP_API nxt_int_t nxt_http_proxy_content_length(void *ctx,
    nxt_http_field_t *field, uintptr_t data);
NXT_HTTP_API nxt_int_t nxt_http_proxy_skip(void *ctx, nxt_http_field_t *field,
    uintptr_t data);
NXT_HTTP_API nxt_buf_t *nxt_http_proxy_buf_mem_alloc(nxt_task_t *task,
    nxt_http_request_t *r, size_t size);
NXT_HTTP_API nxt_int_t nxt_http_proxy_buf_mem_hold(nxt_task_t *task,
    nxt_http_request_t *r, nxt_buf_t *b);
NXT_HTTP_API void nxt_http_proxy_buf_mem_free(nxt_task_t *task,
    nxt_http_request_t *r, nxt_buf_t *b);

NXT_HTTP_API extern nxt_time_string_t  nxt_http_date_cache;

extern nxt_lvlhsh_t                        nxt_response_fields_hash;

/*
 * Indexed by nxt_http_protocol_t, NULL for a protocol that is not there.
 * Only nxt_http_init() of a build with a protocol in a module file writes to
 * it; without such modules it is read-only while the process runs.
 */
#if (NXT_HAVE_HTTP_MODULE)
#define NXT_HTTP_PROTO_CONST
#else
#define NXT_HTTP_PROTO_CONST  const
#endif

NXT_HTTP_API extern const nxt_http_proto_table_t *NXT_HTTP_PROTO_CONST
    nxt_http_proto[];

void nxt_http_conns_drain(nxt_task_t *task, nxt_event_engine_t *engine);

#if (NXT_HTTP_MODULE_BUILD)
/*
 * One file of a protocol has one table, and the loader finds it by this name.
 */
#define nxt_h1p_lib  nxt_http_proto_module
#define nxt_h2p_lib  nxt_http_proto_module
NXT_EXPORT extern const nxt_http_proto_lib_t  nxt_http_proto_module;

#else
/* The table of a protocol that is linked into unitd. */
extern const nxt_http_proto_lib_t  nxt_h1p_lib;
extern const nxt_http_proto_lib_t  nxt_h2p_lib;
#endif

#if (NXT_HAVE_HTTP_MODULE)
/*
 * Loads the backend of a protocol from the only file "<file>*.proto.so" in
 * the modules directory.  Returns NULL, with an alert that says why, if there
 * is no usable one.  "kind" is for the log, such as "HTTP/1 module".
 */
const nxt_http_proto_lib_t *nxt_http_module_load(nxt_task_t *task,
    const char *file, const char *kind);
#endif

int nxt_http_cond_value(nxt_task_t *task, nxt_http_request_t *r,
    nxt_tstr_cond_t *cond);

#endif  /* _NXT_HTTP_H_INCLUDED_ */
