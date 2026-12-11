
/*
 * Copyright (C) Igor Sysoev
 * Copyright (C) NGINX, Inc.
 */

#include <nxt_router.h>
#include <nxt_http.h>
#include <nxt_usdt.h>
#include <nxt_upstream.h>
#include <nxt_h1proto.h>
#include <nxt_websocket.h>
#include <nxt_websocket_header.h>
#include <nxt_checked.h>


/*
 * nxt_http_conn_ and nxt_h1p_conn_ prefixes are used for connection handlers.
 * nxt_h1p_idle_ prefix is used for idle connection handlers.
 * nxt_h1p_request_ prefix is used for HTTP/1 protocol request methods.
 */

#if (NXT_TLS)
static ssize_t nxt_http_idle_io_read_handler(nxt_task_t *task, nxt_conn_t *c);
static void nxt_http_conn_test(nxt_task_t *task, void *obj, void *data);
static void nxt_http_conn_tls_conf_release(nxt_task_t *task, void *obj,
    void *data);
#endif
static ssize_t nxt_h1p_idle_io_read_handler(nxt_task_t *task, nxt_conn_t *c);
static void nxt_h1p_conn_proto_init(nxt_task_t *task, void *obj, void *data);
static void nxt_h1p_conn_request_init(nxt_task_t *task, void *obj, void *data);
static void nxt_h1p_conn_request_header_parse(nxt_task_t *task, void *obj,
    void *data);
static nxt_int_t nxt_h1p_header_process(nxt_task_t *task, nxt_h1proto_t *h1p,
    nxt_http_request_t *r);
static nxt_int_t nxt_h1p_header_buffer_test(nxt_task_t *task,
    nxt_h1proto_t *h1p, nxt_conn_t *c, nxt_socket_conf_t *skcf);
static nxt_int_t nxt_h1p_connection(void *ctx, nxt_http_field_t *field,
    uintptr_t data);
static nxt_int_t nxt_h1p_upgrade(void *ctx, nxt_http_field_t *field,
    uintptr_t data);
static nxt_int_t nxt_h1p_websocket_key(void *ctx, nxt_http_field_t *field,
    uintptr_t data);
static nxt_int_t nxt_h1p_websocket_version(void *ctx, nxt_http_field_t *field,
    uintptr_t data);
static nxt_int_t nxt_h1p_transfer_encoding(void *ctx, nxt_http_field_t *field,
    uintptr_t data);
static nxt_int_t nxt_h1p_expect(void *ctx, nxt_http_field_t *field,
    uintptr_t data);
static void nxt_h1p_request_body_read(nxt_task_t *task, nxt_http_request_t *r);
static nxt_int_t nxt_h1p_request_continue(nxt_task_t *task,
    nxt_h1proto_t *h1p);
static void nxt_h1p_conn_continue_sent(nxt_task_t *task, void *obj,
    void *data);
static void nxt_h1p_conn_request_body_read(nxt_task_t *task, void *obj,
    void *data);
static void nxt_h1p_request_local_addr(nxt_task_t *task, nxt_http_request_t *r);
static void nxt_h1p_request_header_send(nxt_task_t *task,
    nxt_http_request_t *r, nxt_work_handler_t body_handler, void *data);
static void nxt_h1p_request_send(nxt_task_t *task, nxt_http_request_t *r,
    nxt_buf_t *out);
static nxt_buf_t *nxt_h1p_chunk_create(nxt_task_t *task, nxt_http_request_t *r,
    nxt_buf_t *out);
static nxt_off_t nxt_h1p_request_body_bytes_sent(nxt_task_t *task,
    nxt_http_proto_t proto);
static void nxt_h1p_request_discard(nxt_task_t *task, nxt_http_request_t *r,
    nxt_buf_t *last);
static void nxt_h1p_conn_request_error(nxt_task_t *task, void *obj, void *data);
static nxt_bool_t nxt_h1p_rate_too_low(uint64_t bytes, uint64_t msec,
    nxt_msec_t grace, int32_t rate);
static void nxt_h1p_send_rate_start(nxt_task_t *task, nxt_h1proto_t *h1p,
    nxt_http_request_t *r);
static nxt_bool_t nxt_h1p_send_rate_check(nxt_task_t *task, nxt_conn_t *c);
static void nxt_h1p_request_timedout(nxt_task_t *task, nxt_conn_t *c);
static void nxt_h1p_conn_request_timeout(nxt_task_t *task, void *obj,
    void *data);
static void nxt_h1p_conn_request_send_timeout(nxt_task_t *task, void *obj,
    void *data);
nxt_inline void nxt_h1p_request_error(nxt_task_t *task, nxt_h1proto_t *h1p,
    nxt_http_request_t *r);
static void nxt_h1p_request_close(nxt_task_t *task, nxt_http_proto_t proto,
    nxt_socket_conf_joint_t *joint);
static void nxt_h1p_request_unsent(nxt_task_t *task, nxt_conn_t *c);
static void nxt_h1p_conn_sent(nxt_task_t *task, void *obj, void *data);
static void nxt_h1p_conn_close(nxt_task_t *task, void *obj, void *data);
static void nxt_h1p_conn_error(nxt_task_t *task, void *obj, void *data);
static nxt_msec_t nxt_h1p_conn_timer_value(nxt_conn_t *c, uintptr_t data);
static void nxt_h1p_keepalive(nxt_task_t *task, nxt_h1proto_t *h1p,
    nxt_conn_t *c);
static void nxt_h1p_idle_close(nxt_task_t *task, void *obj, void *data);
static void nxt_h1p_idle_timeout(nxt_task_t *task, void *obj, void *data);
static void nxt_h1p_idle_response(nxt_task_t *task, nxt_conn_t *c);
static void nxt_h1p_idle_response_sent(nxt_task_t *task, void *obj, void *data);
static void nxt_h1p_idle_response_error(nxt_task_t *task, void *obj,
    void *data);
static void nxt_h1p_idle_response_timeout(nxt_task_t *task, void *obj,
    void *data);
static nxt_msec_t nxt_h1p_idle_response_timer_value(nxt_conn_t *c,
    uintptr_t data);
void nxt_h1p_shutdown(nxt_task_t *task, nxt_conn_t *c);
static void nxt_h1p_closing(nxt_task_t *task, nxt_conn_t *c);
static void nxt_h1p_conn_ws_shutdown(nxt_task_t *task, void *obj, void *data);
static void nxt_h1p_conn_closing(nxt_task_t *task, void *obj, void *data);
static void nxt_h1p_conn_free(nxt_task_t *task, void *obj, void *data);


#if (NXT_TLS)
static const nxt_conn_state_t  nxt_http_idle_state;
static const nxt_conn_state_t  nxt_h1p_shutdown_state;
#endif
static const nxt_conn_state_t  nxt_h1p_idle_state;
static const nxt_conn_state_t  nxt_h1p_header_parse_state;
static const nxt_conn_state_t  nxt_h1p_continue_state;
static const nxt_conn_state_t  nxt_h1p_read_body_state;
static const nxt_conn_state_t  nxt_h1p_request_send_state;
static const nxt_conn_state_t  nxt_h1p_timeout_response_state;
static const nxt_conn_state_t  nxt_h1p_keepalive_state;
static const nxt_conn_state_t  nxt_h1p_close_state;


const nxt_http_proto_table_t  nxt_http_proto[3] = {
    /* NXT_HTTP_PROTO_H1 */
    {
        .body_read        = nxt_h1p_request_body_read,
        .local_addr       = nxt_h1p_request_local_addr,
        .header_send      = nxt_h1p_request_header_send,
        .send             = nxt_h1p_request_send,
        .body_bytes_sent  = nxt_h1p_request_body_bytes_sent,
        .discard          = nxt_h1p_request_discard,
        .close            = nxt_h1p_request_close,

        .peer_connect     = nxt_h1p_peer_connect,
        .peer_header_send = nxt_h1p_peer_header_send,
        .peer_header_read = nxt_h1p_peer_header_read,
        .peer_read        = nxt_h1p_peer_read,
        .peer_close       = nxt_h1p_peer_close,

        .ws_frame_start   = nxt_h1p_websocket_frame_start,
    },
    /* NXT_HTTP_PROTO_H2      */
    /* NXT_HTTP_PROTO_DEVNULL */
};


static nxt_lvlhsh_t                    nxt_h1p_fields_hash;

static nxt_http_field_proc_t           nxt_h1p_fields[] = {
    { nxt_string("Connection"),        &nxt_h1p_connection, 0 },
    { nxt_string("Upgrade"),           &nxt_h1p_upgrade, 0 },
    { nxt_string("Sec-WebSocket-Key"), &nxt_h1p_websocket_key, 0 },
    { nxt_string("Sec-WebSocket-Version"),
                                       &nxt_h1p_websocket_version, 0 },
    { nxt_string("Transfer-Encoding"), &nxt_h1p_transfer_encoding, 0 },
    { nxt_string("Expect"),            &nxt_h1p_expect, 0 },

    { nxt_string("Host"),              &nxt_http_request_host, 0 },
    { nxt_string("Cookie"),            &nxt_http_request_field,
        offsetof(nxt_http_request_t, cookie) },
    { nxt_string("Referer"),           &nxt_http_request_field,
        offsetof(nxt_http_request_t, referer) },
    { nxt_string("User-Agent"),        &nxt_http_request_field,
        offsetof(nxt_http_request_t, user_agent) },
    { nxt_string("Content-Type"),      &nxt_http_request_field,
        offsetof(nxt_http_request_t, content_type) },
    { nxt_string("Content-Length"),    &nxt_http_request_content_length, 0 },
    { nxt_string("Authorization"),     &nxt_http_request_field,
        offsetof(nxt_http_request_t, authorization) },
#if (NXT_HAVE_OTEL)
    { nxt_string("Traceparent"),       &nxt_otel_parse_traceparent, 0 },
    { nxt_string("Tracestate"),        &nxt_otel_parse_tracestate,  0 },
#endif
};


nxt_int_t
nxt_h1p_init(nxt_task_t *task)
{
    nxt_int_t  ret;

    ret = nxt_http_fields_hash(&nxt_h1p_fields_hash,
                               nxt_h1p_fields, nxt_nitems(nxt_h1p_fields));

    if (nxt_fast_path(ret == NXT_OK)) {
        ret = nxt_h1p_peer_init(task);
    }

    return ret;
}


void
nxt_http_conn_init(nxt_task_t *task, void *obj, void *data)
{
    nxt_conn_t               *c;
    nxt_event_engine_t       *engine;
#if (NXT_TLS)
    nxt_listen_event_t       *lev;
    nxt_socket_conf_joint_t  *joint;
#endif

    c = obj;

    nxt_debug(task, "http conn init");

    engine = task->thread->engine;
    c->read_work_queue = &engine->fast_work_queue;
    c->write_work_queue = &engine->fast_work_queue;

    c->read_state = &nxt_h1p_idle_state;

#if (NXT_TLS)
    lev = data;
    joint = lev->socket.data;

    if (joint->socket_conf->tls != NULL) {
        c->read_state = &nxt_http_idle_state;
    }
#endif

    nxt_conn_read(engine, c);
}


#if (NXT_TLS)

static const nxt_conn_state_t  nxt_http_idle_state
    nxt_aligned(64) =
{
    .ready_handler = nxt_http_conn_test,
    .close_handler = nxt_h1p_conn_close,
    .error_handler = nxt_h1p_conn_error,

    .io_read_handler = nxt_http_idle_io_read_handler,

    .timer_handler = nxt_h1p_idle_timeout,
    .timer_value = nxt_h1p_conn_timer_value,
    .timer_data = offsetof(nxt_socket_conf_t, idle_timeout),
};


static ssize_t
nxt_http_idle_io_read_handler(nxt_task_t *task, nxt_conn_t *c)
{
    size_t                   size;
    ssize_t                  n;
    nxt_buf_t                *b;
    nxt_socket_conf_joint_t  *joint;

    joint = c->listen->socket.data;

    if (nxt_slow_path(joint == NULL || c->listen->draining)) {
        /*
         * Listening socket had been closed or is draining while
         * connection is still idle.
         */
        c->read_state = &nxt_h1p_idle_close_state;
        return 0;
    }

    size = joint->socket_conf->header_buffer_size;

    b = nxt_event_engine_buf_mem_alloc(task->thread->engine, size);
    if (nxt_slow_path(b == NULL)) {
        c->socket.error = NXT_ENOMEM;
        return NXT_ERROR;
    }

    /*
     * 1 byte is enough to distinguish between SSLv3/TLS and plain HTTP.
     * 11 bytes are enough to log supported SSLv3/TLS version.
     * 16 bytes are just for more optimized kernel copy-out operation.
     */
    n = c->io->recv(c, b->mem.pos, 16, MSG_PEEK);

    if (n > 0) {
        c->read = b;

    } else {
        c->read = NULL;
        nxt_event_engine_buf_mem_free(task->thread->engine, b);
    }

    return n;
}


static void
nxt_http_conn_test(nxt_task_t *task, void *obj, void *data)
{
    u_char                   *p;
    nxt_buf_t                *b;
    nxt_conn_t               *c;
    nxt_tls_conf_t           *tls;
    nxt_event_engine_t       *engine;
    nxt_socket_conf_joint_t  *joint;

    c = obj;

    nxt_debug(task, "h1p conn https test");

    engine = task->thread->engine;
    b = c->read;
    p = b->mem.pos;

    c->read_state = &nxt_h1p_idle_state;

    if (p[0] != 0x16) {
        b->mem.free = b->mem.pos;

        nxt_conn_read(engine, c);
        return;
    }

    /* SSLv3/TLS ClientHello message. */

#if (NXT_DEBUG)
    if (nxt_buf_mem_used_size(&b->mem) >= 11) {
        u_char      major, minor;
        const char  *protocol;

        major = p[9];
        minor = p[10];

        if (major == 3) {
            if (minor == 0) {
                protocol = "SSLv";

            } else {
                protocol = "TLSv";
                major -= 2;
                minor -= 1;
            }

            nxt_debug(task, "SSL/TLS: %s%ud.%ud", protocol, major, minor);
        }
    }
#endif

    c->read = NULL;
    nxt_event_engine_buf_mem_free(engine, b);

    joint = c->listen->socket.data;

    if (nxt_slow_path(joint == NULL || c->listen->draining)) {
        /*
         * Listening socket had been closed or is draining while
         * connection is still idle.
         */
        nxt_h1p_closing(task, c);
        return;
    }

    tls = joint->socket_conf->tls;

    /*
     * The connection holds the listener configuration until it is freed.
     * The TLS connection reads its nxt_tls_conf_t, which lives in the memory
     * pool of the router configuration, in the handshake callbacks and in
     * the TLS shutdown.  Only a request references the configuration, so
     * without this reference a reconfiguration would destroy it under a
     * connection in the handshake, and under a keep-alive connection that
     * is closed after its last request has released its own reference.
     * The cleanup runs in nxt_conn_free(), after the TLS shutdown.
     */
    if (nxt_slow_path(nxt_mp_cleanup(c->mem_pool,
                                     nxt_http_conn_tls_conf_release,
                                     &engine->task, joint, NULL)
                      != NXT_OK))
    {
        nxt_h1p_closing(task, c);
        return;
    }

    joint->count++;

    tls->conn_init(task, tls, c);
}


static void
nxt_http_conn_tls_conf_release(nxt_task_t *task, void *obj, void *data)
{
    nxt_socket_conf_joint_t  *joint;

    joint = obj;

    nxt_debug(task, "http conn tls conf release");

    nxt_router_conf_release(task, joint);
}

#endif


static const nxt_conn_state_t  nxt_h1p_idle_state
    nxt_aligned(64) =
{
    .ready_handler = nxt_h1p_conn_proto_init,
    .close_handler = nxt_h1p_conn_close,
    .error_handler = nxt_h1p_conn_error,

    .io_read_handler = nxt_h1p_idle_io_read_handler,

    .timer_handler = nxt_h1p_idle_timeout,
    .timer_value = nxt_h1p_conn_timer_value,
    .timer_data = offsetof(nxt_socket_conf_t, idle_timeout),
    .timer_autoreset = 1,
};


static ssize_t
nxt_h1p_idle_io_read_handler(nxt_task_t *task, nxt_conn_t *c)
{
    size_t                   size;
    ssize_t                  n;
    nxt_buf_t                *b;
    nxt_socket_conf_joint_t  *joint;

    joint = c->listen->socket.data;

    if (nxt_slow_path(joint == NULL || c->listen->draining)) {
        /*
         * Listening socket had been closed or is draining while
         * connection is still idle.
         */
        c->read_state = &nxt_h1p_idle_close_state;
        return 0;
    }

    b = c->read;

    if (b == NULL) {
        size = joint->socket_conf->header_buffer_size;

        b = nxt_event_engine_buf_mem_alloc(task->thread->engine, size);
        if (nxt_slow_path(b == NULL)) {
            c->socket.error = NXT_ENOMEM;
            return NXT_ERROR;
        }
    }

    n = c->io->recvbuf(c, b);

    if (n > 0) {
        c->read = b;

    } else {
        if (n == 0) {
            nxt_debug(task, "h1p idle: client closed connection (FIN)");
        }

        c->read = NULL;
        nxt_event_engine_buf_mem_free(task->thread->engine, b);
    }

    return n;
}


static void
nxt_h1p_conn_proto_init(nxt_task_t *task, void *obj, void *data)
{
    nxt_conn_t      *c;
    nxt_h1p_slot_t  *slot;
    nxt_h1proto_t   *h1p;

    c = obj;

    nxt_debug(task, "h1p conn proto init");

    slot = nxt_mp_zget(c->mem_pool, sizeof(*slot));
    if (nxt_slow_path(slot == NULL)) {
        nxt_h1p_closing(task, c);
        return;
    }

    h1p = &slot->h1p;
    slot->owner = c;
    c->socket.data = slot;
    h1p->conn = c;

    nxt_h1p_conn_request_init(task, c, h1p);
}


static void
nxt_h1p_conn_request_init(nxt_task_t *task, void *obj, void *data)
{
    nxt_int_t                ret;
    nxt_conn_t               *c;
    nxt_h1proto_t            *h1p;
    nxt_socket_conf_t        *skcf;
    nxt_http_request_t       *r;
    nxt_socket_conf_joint_t  *joint;

    c = obj;
    h1p = nxt_h1p_from_conn(c);

    if (nxt_slow_path(h1p == NULL)) {
        nxt_h1p_shutdown(task, c);
        return;
    }

    nxt_debug(task, "h1p conn request init");

    nxt_conn_active(task->thread->engine, c);

    r = nxt_http_request_create(task);

    if (nxt_fast_path(r != NULL)) {
        h1p->request = r;
        r->proto.h1 = h1p;

        /* r->protocol = NXT_HTTP_PROTO_H1 is done by zeroing. */
        r->remote = c->remote;

#if (NXT_TLS)
        r->tls = (c->u.tls != NULL);
#endif

        r->task = c->task;
        task = &r->task;

        nxt_assert(c->socket.task == &c->task);
        nxt_assert(c->read_timer.task == &c->task);
        nxt_assert(c->write_timer.task == &c->task);

        /*
         * The request task is embedded in nxt_http_request_t and thus lives in
         * the request memory pool, which is released
         * (nxt_http_request_close_handler -> nxt_mp_release) as soon as the
         * request completes.  The connection's socket and timer tasks, however,
         * are captured by value into deferred work items (nxt_conn_write /
         * nxt_conn_read) and into expiring timer work (nxt_timer_expire), any of
         * which can still be queued on the engine when the pool is freed -- a
         * keep-alive / mid-stream-abort straddle (e.g. send_timeout firing while
         * a write item is pending).  Such a stale item would then dereference the
         * freed task, notably nxt_conn_io_write()'s leading nxt_debug(task, ...):
         * a use-after-free.  So the connection's socket and timer tasks are left
         * pointed at the connection-scoped &c->task (as set by nxt_conn_create);
         * only the request state machine below uses the request-scoped task.
         * Both tasks log through &c->log with the same ident, so request log
         * correlation is unchanged.
         */

        ret = nxt_http_parse_request_init(&h1p->parser, r->mem_pool);

        if (nxt_fast_path(ret == NXT_OK)) {
            /* From here every exit is nxt_http_request_close_handler(). */
            NXT_USDT(request__start, (uintptr_t) r);

            joint = c->listen->socket.data;
            joint->count++;

            r->conf = joint;
            skcf = joint->socket_conf;
            r->log_route = skcf->log_route;

            /*
             * The address is memory of the configuration.  Take it from
             * the joint of this request.  A connection keeps no joint of
             * a finished request, so the address of an earlier request
             * can be freed by now.  For a wildcard listener the
             * address is NULL; then c->local is from getsockname() in the
             * connection pool and stays valid.
             */
            if (skcf->sockaddr != NULL) {
                c->local = skcf->sockaddr;
            }

            h1p->parser.discard_unsafe_fields = skcf->discard_unsafe_fields;

            nxt_h1p_conn_request_header_parse(task, c, h1p);
            return;
        }

        /*
         * The request is very incomplete here,
         * so "internal server error" useless here.
         */
        nxt_mp_release(r->mem_pool);
    }

    nxt_h1p_closing(task, c);
}


static const nxt_conn_state_t  nxt_h1p_header_parse_state
    nxt_aligned(64) =
{
    .ready_handler = nxt_h1p_conn_request_header_parse,
    .close_handler = nxt_h1p_conn_request_error,
    .error_handler = nxt_h1p_conn_request_error,

    .timer_handler = nxt_h1p_conn_request_timeout,
    .timer_value = nxt_h1p_conn_request_timer_value,
    .timer_data = offsetof(nxt_socket_conf_t, header_read_timeout),
};


static void
nxt_h1p_conn_request_header_parse(nxt_task_t *task, void *obj, void *data)
{
    nxt_int_t           ret;
    nxt_conn_t          *c;
    nxt_h1proto_t       *h1p;
    nxt_http_status_t   status;
    nxt_http_request_t  *r;

    c = obj;
    h1p = nxt_h1p_from_conn(c);

    if (nxt_slow_path(h1p == NULL)) {
        nxt_h1p_shutdown(task, c);
        return;
    }

    nxt_debug(task, "h1p conn header parse");

    ret = nxt_http_parse_request(&h1p->parser, &c->read->mem);

    ret = nxt_expect(NXT_DONE, ret);

    if (ret != NXT_AGAIN) {
        nxt_timer_disable(task->thread->engine, &c->read_timer);
    }

    r = h1p->request;

    switch (ret) {

    case NXT_DONE:
        /*
         * By default the keepalive mode is disabled in HTTP/1.0 and
         * enabled in HTTP/1.1.  The mode can be overridden later by
         * the "Connection" field processed in nxt_h1p_connection().
         */
        h1p->keepalive = (h1p->parser.version.s.minor != '0');

        r->request_line.start = h1p->parser.method.start;
        r->request_line.length = h1p->parser.request_line_end
                                 - r->request_line.start;

        if (nxt_slow_path(r->log_route)) {
            nxt_log(task, NXT_LOG_NOTICE, "http request line \"%V\"",
                    &r->request_line);
        }

        ret = nxt_h1p_header_process(task, h1p, r);

        if (nxt_fast_path(ret == NXT_OK)) {

#if (NXT_TLS)
            if (c->u.tls == NULL && r->conf->socket_conf->tls != NULL) {
                status = NXT_HTTP_TO_HTTPS;
                goto error;
            }
#endif

            r->state->ready_handler(task, r, NULL);
            return;
        }

        status = ret;
        goto error;

    case NXT_AGAIN:
        status = nxt_h1p_header_buffer_test(task, h1p, c, r->conf->socket_conf);

        if (nxt_fast_path(status == NXT_OK)) {
            c->read_state = &nxt_h1p_header_parse_state;

            nxt_conn_read(task->thread->engine, c);
            return;
        }

        break;

    case NXT_HTTP_PARSE_INVALID:
        status = NXT_HTTP_BAD_REQUEST;
        break;

    case NXT_HTTP_PARSE_UNSUPPORTED_VERSION:
        status = NXT_HTTP_VERSION_NOT_SUPPORTED;
        break;

    case NXT_HTTP_PARSE_TOO_LARGE_FIELD:
        status = NXT_HTTP_REQUEST_HEADER_FIELDS_TOO_LARGE;
        break;

    default:
    case NXT_ERROR:
        status = NXT_HTTP_INTERNAL_SERVER_ERROR;
        break;
    }

    (void) nxt_h1p_header_process(task, h1p, r);

error:

    h1p->keepalive = 0;

    nxt_http_request_error(task, r, status);
}


static nxt_int_t
nxt_h1p_header_process(nxt_task_t *task, nxt_h1proto_t *h1p,
    nxt_http_request_t *r)
{
    u_char     *m, *p;
    nxt_int_t  ret;

    r->target.start = h1p->parser.target_start;
    r->target.length = h1p->parser.target_end - h1p->parser.target_start;

    /*
     * A raw "#" starts a fragment.  The parser ends the path and the query
     * there, and it marks such a target as complex.  The target also ends
     * there, so a proxy upstream, an application and "$request_uri" do not
     * get the fragment.  "$request_line" keeps the line as received.
     */
    if (h1p->parser.complex_target) {
        p = memchr(r->target.start, '#', r->target.length);

        if (p != NULL) {
            r->target.length = p - r->target.start;
        }
    }

    if (h1p->parser.version.ui64 != 0) {
        r->version.start = h1p->parser.version.str;
        r->version.length = sizeof(h1p->parser.version.str);
    }

    r->method = &h1p->parser.method;
    r->path = &h1p->parser.path;
    r->args = &h1p->parser.args;

    r->num_inline_fields = h1p->parser.num_inline_fields;
    if (r->num_inline_fields > 0) {
        nxt_memcpy(r->inline_fields, h1p->parser.inline_fields,
                   sizeof(nxt_http_field_t) * r->num_inline_fields);
    }
    r->fields = h1p->parser.fields;

    ret = nxt_http_fields_process(r->inline_fields, r->num_inline_fields,
                                  r->fields, &nxt_h1p_fields_hash, r);
    if (nxt_slow_path(ret != NXT_OK)) {
        return ret;
    }

    if (h1p->connection_upgrade && h1p->upgrade_websocket) {
        m = h1p->parser.method.start;

        if (nxt_slow_path(h1p->parser.method.length != 3
                          || m[0] != 'G'
                          || m[1] != 'E'
                          || m[2] != 'T'))
        {
            nxt_log(task, NXT_LOG_INFO, "h1p upgrade: bad method");

            return NXT_HTTP_BAD_REQUEST;
        }

        if (nxt_slow_path(h1p->parser.version.s.minor != '1')) {
            nxt_log(task, NXT_LOG_INFO, "h1p upgrade: bad protocol version");

            return NXT_HTTP_BAD_REQUEST;
        }

        if (nxt_slow_path(h1p->websocket_key == NULL)) {
            nxt_log(task, NXT_LOG_INFO,
                    "h1p upgrade: bad or absent websocket key");

            return NXT_HTTP_BAD_REQUEST;
        }

        if (nxt_slow_path(h1p->websocket_version_ok == 0)) {
            nxt_log(task, NXT_LOG_INFO,
                    "h1p upgrade: bad or absent websocket version");

            return NXT_HTTP_UPGRADE_REQUIRED;
        }

        r->websocket_handshake = 1;
    }

    return ret;
}


static nxt_int_t
nxt_h1p_header_buffer_test(nxt_task_t *task, nxt_h1proto_t *h1p, nxt_conn_t *c,
    nxt_socket_conf_t *skcf)
{
    size_t     size, used;
    nxt_buf_t  *in, *b;

    in = c->read;

    if (nxt_buf_mem_free_size(&in->mem) == 0) {
        size = skcf->large_header_buffer_size;
        used = nxt_buf_mem_used_size(&in->mem);

        if (size <= used || h1p->nbuffers >= skcf->large_header_buffers) {
            return NXT_HTTP_REQUEST_HEADER_FIELDS_TOO_LARGE;
        }

        b = nxt_buf_mem_alloc(c->mem_pool, size, 0);
        if (nxt_slow_path(b == NULL)) {
            return NXT_HTTP_INTERNAL_SERVER_ERROR;
        }

        b->mem.free = nxt_cpymem(b->mem.pos, in->mem.pos, used);

        in->next = h1p->buffers;
        h1p->buffers = in;
        h1p->nbuffers++;

        c->read = b;
    }

    return NXT_OK;
}


/*
 * The value is a comma-separated list of connection options (RFC 9110,
 * 7.6.1).  An option is a token in any letter case.  Spaces and tabs around
 * an element are not part of it, and an empty element is ignored (RFC 9110,
 * 5.6.1).  Only a whole token is an option: "X-Closer" is not "close".
 *
 * "close" closes the connection after the response (RFC 9112, 9.6), also
 * when the request has "keep-alive".  The handler runs once for each field
 * line, so connection_close keeps "close" for the elements and the lines
 * after it.
 */

static nxt_int_t
nxt_h1p_connection(void *ctx, nxt_http_field_t *field, uintptr_t data)
{
    size_t              length;
    u_char              *p, *end, *start, *last;
    nxt_h1proto_t       *h1p;
    nxt_http_request_t  *r;

    r = ctx;
    h1p = r->proto.h1;
    field->hopbyhop = 1;

    p = field->value;
    end = p + field->value_length;

    while (p < end) {
        start = p;

        while (p < end && *p != ',') {
            p++;
        }

        last = p;

        if (p < end) {
            p++;  /* Skip the comma. */
        }

        while (start < last && (*start == ' ' || *start == '\t')) {
            start++;
        }

        while (last > start && (last[-1] == ' ' || last[-1] == '\t')) {
            last--;
        }

        length = last - start;

        switch (length) {

        case nxt_length("close"):
            if (nxt_memcasecmp(start, "close", length) == 0) {
                h1p->connection_close = 1;
                h1p->keepalive = 0;
            }

            break;

        case nxt_length("upgrade"):
            if (nxt_memcasecmp(start, "upgrade", length) == 0) {
                h1p->connection_upgrade = 1;
            }

            break;

        case nxt_length("keep-alive"):
            if (nxt_memcasecmp(start, "keep-alive", length) == 0
                && !h1p->connection_close)
            {
                h1p->keepalive = 1;
            }

            break;

        default:
            break;
        }
    }

    return NXT_OK;
}


static nxt_int_t
nxt_h1p_upgrade(void *ctx, nxt_http_field_t *field, uintptr_t data)
{
    nxt_http_request_t  *r;

    r = ctx;

    if (field->value_length == 9
        && nxt_memcasecmp(field->value, "websocket", 9) == 0)
    {
        r->proto.h1->upgrade_websocket = 1;
    }

    return NXT_OK;
}


static nxt_int_t
nxt_h1p_websocket_key(void *ctx, nxt_http_field_t *field, uintptr_t data)
{
    nxt_http_request_t  *r;

    r = ctx;

    if (field->value_length == 24) {
        r->proto.h1->websocket_key = field;
    }

    return NXT_OK;
}


static nxt_int_t
nxt_h1p_websocket_version(void *ctx, nxt_http_field_t *field, uintptr_t data)
{
    nxt_http_request_t  *r;

    r = ctx;

    if (field->value_length == 2
        && field->value[0] == '1' && field->value[1] == '3')
    {
        r->proto.h1->websocket_version_ok = 1;
    }

    return NXT_OK;
}


/*
 * Transfer coding names are case-insensitive (RFC 9112, 7).  The router
 * decodes only "chunked", so any other value of the field line, a list
 * included, is unsupported: nxt_h1p_request_body_read() answers it with 501.
 */

static nxt_int_t
nxt_h1p_transfer_encoding(void *ctx, nxt_http_field_t *field, uintptr_t data)
{
    nxt_http_te_t       te;
    nxt_http_request_t  *r;

    r = ctx;
    field->skip = 1;
    field->hopbyhop = 1;

    if (field->value_length == 7
        && nxt_memcasecmp(field->value, "chunked", 7) == 0)
    {
        if (r->chunked_field != NULL) {
            return NXT_HTTP_BAD_REQUEST;
        }

        te = NXT_HTTP_TE_CHUNKED;
        r->chunked_field = field;

    } else {
        te = NXT_HTTP_TE_UNSUPPORTED;
    }

    r->proto.h1->transfer_encoding = te;

    return NXT_OK;
}


#if (NXT_TESTS)

/*
 * For src/test/nxt_h1proto_fields_test.c: the "Connection" and the
 * "Transfer-Encoding" field handlers, called as the field dispatch calls
 * them.  r->proto.h1 must point to the h1proto of the request.
 */

nxt_int_t
nxt_h1p_test_connection(nxt_http_request_t *r, nxt_http_field_t *field)
{
    return nxt_h1p_connection(r, field, 0);
}


nxt_int_t
nxt_h1p_test_transfer_encoding(nxt_http_request_t *r, nxt_http_field_t *field)
{
    return nxt_h1p_transfer_encoding(r, field, 0);
}

#endif


/*
 * RFC 9110, 10.1.1.  The router meets "100-continue" itself and ignores any
 * other expectation, as nginx does.  An HTTP/1.0 client gets no 100.  The
 * proxy has the whole body before it connects, so it does not forward the
 * field.  The application still gets it.
 */

static nxt_int_t
nxt_h1p_expect(void *ctx, nxt_http_field_t *field, uintptr_t data)
{
    nxt_http_request_t  *r;

    r = ctx;
    field->hopbyhop = 1;

    if (field->value_length == nxt_length("100-continue")
        && nxt_memcasecmp(field->value, "100-continue",
                          nxt_length("100-continue")) == 0
        && nxt_h1p_is_http11(r->proto.h1))
    {
        r->proto.h1->continue_pending = 1;
    }

    return NXT_OK;
}


/*
 * Write the decoded data slices of one chunked parse to the body file and
 * free each slice.  On the request path the parser does not install
 * nxt_http_chunk_buf_completion() (retain_buffers is set), so no completion
 * runs for a slice, and without this function the request memory pool keeps
 * one buffer per chunk until the request ends.  The chain is consumed here
 * and never queued: a queued slice would be freed a second time by its
 * default completion.  When the function fails the request, the slices that
 * it has not reached stay in the pool until the request ends.
 *
 * The slices are gathered into an iovec of NXT_IOBUF_MAX entries and written
 * with one writev().  Once the iovec is full, each further slice is moved
 * down onto the end of the last entry.  So one parse costs one write call
 * however many chunks it holds, and a large slice is moved only after
 * NXT_IOBUF_MAX others.
 *
 * The move is safe because the parser lists the slices of one read buffer
 * in address order, with the chunk framing that it consumed between them:
 * the end of the last entry never lies above the next slice, and the move
 * never reaches a slice that is not written yet.  The function checks this
 * for every slice and fails the request if it does not hold.  It returns
 * NXT_HTTP_OK, or the HTTP status to fail the request with.
 */

static nxt_http_status_t
nxt_h1p_body_chunks_write(nxt_buf_t *b, nxt_buf_t *out, size_t max_body_size)
{
    u_char        *p, *prev;
    size_t        size, total;
    ssize_t       n;
    nxt_uint_t    niov;
    nxt_buf_t     *chunk, *next, *parent;
    struct iovec  iov[NXT_IOBUF_MAX];

    if (out == NULL) {
        return NXT_HTTP_OK;
    }

    total = 0;
    niov = 0;
    prev = out->mem.pos;
    parent = out->parent;

    for (chunk = out; chunk != NULL; chunk = next) {
        next = chunk->next;

        if (nxt_slow_path(chunk->parent != parent || chunk->mem.pos < prev)) {
            nxt_thread_log_alert("chunked body slices are not in order");
            return NXT_HTTP_INTERNAL_SERVER_ERROR;
        }

        size = nxt_buf_mem_used_size(&chunk->mem);
        prev = chunk->mem.free;

        if (niov < nxt_nitems(iov)) {
            iov[niov].iov_base = chunk->mem.pos;
            iov[niov].iov_len = size;
            niov++;

        } else {
            p = iov[niov - 1].iov_base;
            p += iov[niov - 1].iov_len;

            nxt_memmove(p, chunk->mem.pos, size);

            iov[niov - 1].iov_len += size;
        }

        /* The slices share one read buffer, so the sum cannot overflow. */
        total += size;

        /* The slice is written now, so free it instead of pooling it. */
        nxt_buf_free(chunk->data, chunk);
    }

    n = writev(b->file->fd, iov, niov);

    if (nxt_slow_path(n < (ssize_t) total)) {
        if (n == -1) {
            nxt_thread_log_alert("writev(%FD, %ui) of %uz failed %E",
                                 b->file->fd, niov, total, nxt_errno);

        } else {
            nxt_thread_log_alert("writev(%FD, %ui) wrote %z of %uz",
                                 b->file->fd, niov, n, total);
        }

        return NXT_HTTP_INTERNAL_SERVER_ERROR;
    }

    b->file_end += total;

    if ((size_t) b->file_end > max_body_size) {
        return NXT_HTTP_PAYLOAD_TOO_LARGE;
    }

    return NXT_HTTP_OK;
}


static void
nxt_h1p_request_body_read(nxt_task_t *task, nxt_http_request_t *r)
{
    size_t             size, body_length, body_rest;
    ssize_t            res;
    nxt_buf_t          *in, *b, *out;
    nxt_int_t          ret;
    nxt_conn_t         *c;
    nxt_h1proto_t      *h1p;
    nxt_socket_conf_t  *skcf;
    nxt_http_status_t  status;

    h1p = r->proto.h1;
    skcf = r->conf->socket_conf;

    nxt_debug(task, "h1p request body read %O te:%d",
              r->content_length_n, h1p->transfer_encoding);

    switch (h1p->transfer_encoding) {

    case NXT_HTTP_TE_CHUNKED:
        if (!skcf->chunked_transform) {
            status = NXT_HTTP_LENGTH_REQUIRED;
            goto error;
        }

        if (r->content_length != NULL || !nxt_h1p_is_http11(h1p)) {
            status = NXT_HTTP_BAD_REQUEST;
            goto error;
        }

        r->chunked = 1;
        h1p->chunked_parse.mem_pool = r->mem_pool;

        /*
         * Every buffer this parser sees on the request path belongs to someone
         * else: the header buffer stays linked in h1p->buffers (parsed fields
         * still point into it) and the body buffer lives in the request memory
         * pool and remains c->read for the rest of the body.  Neither may be
         * handed to its completion handler when a read carries only framing.
         */
        h1p->chunked_parse.retain_buffers = 1;
        break;

    case NXT_HTTP_TE_UNSUPPORTED:
        status = NXT_HTTP_NOT_IMPLEMENTED;
        goto error;

    default:
    case NXT_HTTP_TE_NONE:
        break;
    }

    if (!r->chunked &&
        (r->content_length_n == -1 || r->content_length_n == 0))
    {
        goto ready;
    }

    body_length = (size_t) r->content_length_n;

    ret = nxt_http_request_body_alloc(task, r, body_length);
    if (nxt_slow_path(ret != NXT_OK)) {
        status = NXT_HTTP_INTERNAL_SERVER_ERROR;
        goto error;
    }

    b = r->body;

    body_rest = r->chunked ? 1 : body_length;

    in = h1p->conn->read;

    size = nxt_buf_mem_used_size(&in->mem);

    if (size != 0) {
        if (nxt_buf_is_file(b)) {
            if (r->chunked) {
                out = nxt_http_chunk_parse(task, &h1p->chunked_parse, in);

                if (h1p->chunked_parse.error) {
                    status = NXT_HTTP_INTERNAL_SERVER_ERROR;
                    goto error;
                }

                if (h1p->chunked_parse.chunk_error) {
                    status = NXT_HTTP_BAD_REQUEST;
                    goto error;
                }

                status = nxt_h1p_body_chunks_write(b, out,
                                                   skcf->max_body_size);
                if (nxt_slow_path(status != NXT_HTTP_OK)) {
                    goto error;
                }

                if (h1p->chunked_parse.last) {
                    body_rest = 0;

                } else {
                    in->mem.pos = in->mem.free;
                }

            } else {
                size = nxt_min(size, body_length);
                res = nxt_fd_write(b->file->fd, in->mem.pos, size);
                if (nxt_slow_path(res < (ssize_t) size)) {
                    status = NXT_HTTP_INTERNAL_SERVER_ERROR;
                    goto error;
                }

                b->file_end += size;

                in->mem.pos += size;
                body_rest -= size;
            }

        } else {
            size = nxt_min(size, (size_t) nxt_buf_mem_free_size(&b->mem));
            b->mem.free = nxt_cpymem(b->mem.free, in->mem.pos, size);

            in->mem.pos += size;
            body_rest -= size;
        }
    }

    nxt_debug(task, "h1p body rest: %uz", body_rest);

    if (body_rest != 0) {
        if (nxt_buf_is_file(b) && !r->chunked
            && body_rest < (size_t) nxt_buf_mem_size(&b->mem))
        {
            /* Avoid reading pipelined bytes of the next request into b->mem. */
            b->mem.free = b->mem.end - body_rest;
            b->mem.pos = b->mem.free;
        }

        in->next = h1p->buffers;
        h1p->buffers = in;
        h1p->nbuffers++;

        /*
         * The body_min_rate floor counts each byte that a read returns
         * in the body read state, chunk framing included.  The framing
         * costs the client the same bandwidth, and max_body_size limits
         * the payload.  The header block, and the body bytes that came
         * with it, are not counted, because the first body read comes
         * after this point.  Thus the first window is a little stricter.
         * This is intentional.  The time starts at the start of the body
         * read state.  After a 100 (Continue),
         * nxt_h1p_conn_continue_sent() starts it again.
         */
        h1p->body_rate_on = (skcf->body_min_rate > 0);
        h1p->body_rate_start = task->thread->engine->timers.now;
        h1p->body_rate_bytes = 0;

        c = h1p->conn;
        c->read = b;

        /*
         * The 100 goes out also if a part of the body came with the header,
         * as in nginx.  That part can be only chunk framing, and the client
         * can still wait for the 100.  Nothing is written before the body
         * is read, so the 100 cannot follow a response.  The flag is cleared
         * when the 100 is queued, so a request gets one 100 at most.
         */
        if (h1p->continue_pending) {
            ret = nxt_h1p_request_continue(task, h1p);
            if (nxt_slow_path(ret != NXT_OK)) {
                status = NXT_HTTP_INTERNAL_SERVER_ERROR;
                goto error;
            }

            return;
        }

        c->read_state = &nxt_h1p_read_body_state;

        nxt_conn_read(task->thread->engine, c);
        return;
    }

    if (nxt_buf_is_file(b)) {
        b->mem.start = NULL;
        b->mem.end = NULL;
        b->mem.pos = NULL;
        b->mem.free = NULL;
    }

ready:

    r->state->ready_handler(task, r, NULL);

    return;

error:

    h1p->keepalive = 0;

    nxt_http_request_error(task, r, status);
}


/*
 * Sends "100 Continue" on the normal write path.  The body is read only
 * after the 100 is sent.  A write error or a send timeout closes the
 * request, as for a response.
 */

static nxt_int_t
nxt_h1p_request_continue(nxt_task_t *task, nxt_h1proto_t *h1p)
{
    nxt_buf_t   *b;
    nxt_conn_t  *c;

    static const char  continue_response[] = "HTTP/1.1 100 Continue\r\n\r\n";

    nxt_debug(task, "h1p request continue");

    c = h1p->conn;

    /* The connection pool frees the buffer also if it is never sent. */
    b = nxt_buf_mem_alloc(c->mem_pool, nxt_length(continue_response), 0);
    if (nxt_slow_path(b == NULL)) {
        return NXT_ERROR;
    }

    b->mem.free = nxt_cpymem(b->mem.free, continue_response,
                             nxt_length(continue_response));

    /* $body_bytes_sent does not count the 100. */
    h1p->sent_before_body += nxt_length(continue_response);
    h1p->continue_pending = 0;

    c->write = b;
    c->write_state = &nxt_h1p_continue_state;

    nxt_conn_write(task->thread->engine, c);

    return NXT_OK;
}


static const nxt_conn_state_t  nxt_h1p_continue_state
    nxt_aligned(64) =
{
    .ready_handler = nxt_h1p_conn_continue_sent,
    .error_handler = nxt_h1p_conn_request_error,

    .timer_handler = nxt_h1p_conn_request_send_timeout,
    .timer_value = nxt_h1p_conn_request_timer_value,
    .timer_data = offsetof(nxt_socket_conf_t, send_timeout),
    .timer_autoreset = 1,
};


static void
nxt_h1p_conn_continue_sent(nxt_task_t *task, void *obj, void *data)
{
    nxt_conn_t          *c;
    nxt_h1proto_t       *h1p;
    nxt_event_engine_t  *engine;

    c = obj;

    nxt_debug(task, "h1p conn continue sent");

    engine = task->thread->engine;

    c->write = nxt_sendbuf_completion(task, &engine->fast_work_queue, c->write);

    if (c->write != NULL) {
        nxt_conn_write(engine, c);
        return;
    }

    /*
     * The body read state starts now, and so does the body_read_timeout
     * timer.  Thus the body_min_rate time starts again here.  The time
     * when the 100 waited for space in the send buffer is not counted.
     */
    h1p = nxt_h1p_from_conn(c);

    if (nxt_slow_path(h1p == NULL)) {
        nxt_h1p_shutdown(task, c);
        return;
    }

    h1p->body_rate_start = engine->timers.now;

    c->read_state = &nxt_h1p_read_body_state;

    nxt_conn_read(engine, c);
}


static const nxt_conn_state_t  nxt_h1p_read_body_state
    nxt_aligned(64) =
{
    .ready_handler = nxt_h1p_conn_request_body_read,
    .close_handler = nxt_h1p_conn_request_error,
    .error_handler = nxt_h1p_conn_request_error,

    .timer_handler = nxt_h1p_conn_request_timeout,
    .timer_value = nxt_h1p_conn_request_timer_value,
    .timer_data = offsetof(nxt_socket_conf_t, body_read_timeout),
    .timer_autoreset = 1,
};


static void
nxt_h1p_conn_request_body_read(nxt_task_t *task, void *obj, void *data)
{
    size_t              size, body_rest;
    ssize_t             res;
    nxt_buf_t           *b, *out;
    nxt_msec_t          msec;
    nxt_conn_t          *c;
    nxt_h1proto_t       *h1p;
    nxt_http_status_t   status;
    nxt_socket_conf_t   *skcf;
    nxt_http_request_t  *r;
    nxt_event_engine_t  *engine;

    c = obj;
    h1p = nxt_h1p_from_conn(c);

    if (nxt_slow_path(h1p == NULL)) {
        nxt_h1p_shutdown(task, c);
        return;
    }

    nxt_debug(task, "h1p conn request body read");

    r = h1p->request;
    skcf = r->conf->socket_conf;

    engine = task->thread->engine;

    b = c->read;

    if (nxt_buf_is_file(b)) {

        if (r->chunked) {
            body_rest = 1;

            out = nxt_http_chunk_parse(task, &h1p->chunked_parse, b);

            if (h1p->chunked_parse.error) {
                h1p->keepalive = 0;
                nxt_http_request_error(task, r,
                                       NXT_HTTP_INTERNAL_SERVER_ERROR);
                return;
            }

            if (h1p->chunked_parse.chunk_error) {
                h1p->keepalive = 0;
                nxt_http_request_error(task, r, NXT_HTTP_BAD_REQUEST);
                return;
            }

            status = nxt_h1p_body_chunks_write(b, out, skcf->max_body_size);
            if (nxt_slow_path(status != NXT_HTTP_OK)) {
                h1p->keepalive = 0;
                nxt_http_request_error(task, r, status);
                return;
            }

            if (h1p->chunked_parse.last) {
                body_rest = 0;

            } else if (h1p->chunked_parse.chunk_size > 0) {
                /* Mid-chunk: chunk_parse consumed the entire buffer but did not
                 * advance b->mem.pos (CHUNK_MIDDLE path in chunk_buffer).
                 * Reset so nxt_conn_read has space on the next iteration.
                 * A buffer ending mid-trailer lands here too, since chunk_size
                 * doubles as the trailer byte counter; there the parser did
                 * advance pos, but it advanced it to b->mem.free, so this reset
                 * is the same zero-byte compaction the branch below does. */
                b->mem.free = b->mem.start;
                b->mem.pos = b->mem.start;

            } else {
                /* Between chunks: chunk_parse advanced b->mem.pos past all
                 * framing.  Compact any leftover bytes to the front so
                 * nxt_conn_read appends after them. */
                size = (size_t) (b->mem.free - b->mem.pos);
                if (size > 0) {
                    nxt_memmove(b->mem.start, b->mem.pos, size);
                }
                b->mem.free = b->mem.start + size;
                b->mem.pos = b->mem.start;
            }

        } else {
            body_rest = b->file->size - b->file_end;

            size = nxt_buf_mem_used_size(&b->mem);
            size = nxt_min(size, body_rest);

            res = nxt_fd_write(b->file->fd, b->mem.pos, size);
            if (nxt_slow_path(res < (ssize_t) size)) {
                h1p->keepalive = 0;
                nxt_http_request_error(task, r,
                                       NXT_HTTP_INTERNAL_SERVER_ERROR);
                return;
            }

            b->file_end += size;
            body_rest -= res;

            b->mem.pos += size;

            if (b->mem.pos == b->mem.free) {
                if (body_rest >= (size_t) nxt_buf_mem_size(&b->mem)) {
                    b->mem.free = b->mem.start;

                } else {
                    /* This required to avoid reading next request. */
                    b->mem.free = b->mem.end - body_rest;
                }

                b->mem.pos = b->mem.free;
            }
        }

    } else {
        body_rest = nxt_buf_mem_free_size(&c->read->mem);
    }

    nxt_debug(task, "h1p body rest: %uz", body_rest);

    if (body_rest != 0) {

        if (h1p->body_rate_on) {
            /*
             * The bytes are counted only here.  The flag does not change
             * in the body read state, and only a read that continues
             * the body is checked.
             */
            h1p->body_rate_bytes += c->nbytes;

            msec = (nxt_msec_t) (engine->timers.now - h1p->body_rate_start);

            if (nxt_h1p_rate_too_low(h1p->body_rate_bytes, msec,
                                     skcf->body_read_timeout,
                                     skcf->body_min_rate))
            {
                nxt_log(task, NXT_LOG_INFO, "client body rate is less than "
                        "body_min_rate %d: %uL bytes in %M ms",
                        skcf->body_min_rate, h1p->body_rate_bytes, msec);

                nxt_h1p_request_timedout(task, c);
                return;
            }

            if (msec >= skcf->body_read_timeout) {
                /* The window passed: the next window counts from now. */
                h1p->body_rate_start = engine->timers.now;
                h1p->body_rate_bytes = 0;
            }
        }

        nxt_conn_read(engine, c);

    } else {
        if (nxt_buf_is_file(b)) {
            size = nxt_buf_mem_used_size(&b->mem);

            if (size != 0) {
                nxt_buf_t  *rest;

                rest = h1p->buffers;

                if (rest != NULL
                    && size <= (size_t) nxt_buf_mem_free_size(&rest->mem))
                {
                    rest->mem.free = nxt_cpymem(rest->mem.free, b->mem.pos,
                                                size);

                } else {
                    /*
                     * The client chooses "size".  The engine buffer cache
                     * keeps one class for each size and never frees it,
                     * so the buffer comes from the connection pool.  Its
                     * completion handler frees it into that pool.
                     */
                    rest = nxt_buf_mem_alloc(c->mem_pool,
                                       nxt_max(size, skcf->header_buffer_size),
                                       0);
                    if (nxt_slow_path(rest == NULL)) {
                        h1p->keepalive = 0;
                        nxt_http_request_error(task, r,
                                               NXT_HTTP_INTERNAL_SERVER_ERROR);
                        return;
                    }

                    rest->mem.free = nxt_cpymem(rest->mem.pos, b->mem.pos,
                                                size);

                    rest->next = h1p->buffers;
                    h1p->buffers = rest;
                    h1p->nbuffers++;
                }
            }

            b->mem.start = NULL;
            b->mem.end = NULL;
            b->mem.pos = NULL;
            b->mem.free = NULL;
        }

        c->read = NULL;

        r->state->ready_handler(task, r, NULL);
    }
}


static void
nxt_h1p_request_local_addr(nxt_task_t *task, nxt_http_request_t *r)
{
    r->local = nxt_conn_local_addr(task, r->proto.h1->conn);
}


#define NXT_HTTP_LAST_INFORMATIONAL                                           \
    (NXT_HTTP_CONTINUE + nxt_nitems(nxt_http_informational) - 1)

static const nxt_str_t  nxt_http_informational[] = {
    nxt_string("HTTP/1.1 100 Continue\r\n"),
    nxt_string("HTTP/1.1 101 Switching Protocols\r\n"),
};


#define NXT_HTTP_LAST_SUCCESS                                                 \
    (NXT_HTTP_OK + nxt_nitems(nxt_http_success) - 1)

static const nxt_str_t  nxt_http_success[] = {
    nxt_string("HTTP/1.1 200 OK\r\n"),
    nxt_string("HTTP/1.1 201 Created\r\n"),
    nxt_string("HTTP/1.1 202 Accepted\r\n"),
    nxt_string("HTTP/1.1 203 Non-Authoritative Information\r\n"),
    nxt_string("HTTP/1.1 204 No Content\r\n"),
    nxt_string("HTTP/1.1 205 Reset Content\r\n"),
    nxt_string("HTTP/1.1 206 Partial Content\r\n"),
};


#define NXT_HTTP_LAST_REDIRECTION                                             \
    (NXT_HTTP_MULTIPLE_CHOICES + nxt_nitems(nxt_http_redirection) - 1)

static const nxt_str_t  nxt_http_redirection[] = {
    nxt_string("HTTP/1.1 300 Multiple Choices\r\n"),
    nxt_string("HTTP/1.1 301 Moved Permanently\r\n"),
    nxt_string("HTTP/1.1 302 Found\r\n"),
    nxt_string("HTTP/1.1 303 See Other\r\n"),
    nxt_string("HTTP/1.1 304 Not Modified\r\n"),
    nxt_string("HTTP/1.1 307 Temporary Redirect\r\n"),
    nxt_string("HTTP/1.1 308 Permanent Redirect\r\n"),
};


#define NXT_HTTP_LAST_CLIENT_ERROR                                            \
    (NXT_HTTP_BAD_REQUEST + nxt_nitems(nxt_http_client_error) - 1)

static const nxt_str_t  nxt_http_client_error[] = {
    nxt_string("HTTP/1.1 400 Bad Request\r\n"),
    nxt_string("HTTP/1.1 401 Unauthorized\r\n"),
    nxt_string("HTTP/1.1 402 Payment Required\r\n"),
    nxt_string("HTTP/1.1 403 Forbidden\r\n"),
    nxt_string("HTTP/1.1 404 Not Found\r\n"),
    nxt_string("HTTP/1.1 405 Method Not Allowed\r\n"),
    nxt_string("HTTP/1.1 406 Not Acceptable\r\n"),
    nxt_string("HTTP/1.1 407 Proxy Authentication Required\r\n"),
    nxt_string("HTTP/1.1 408 Request Timeout\r\n"),
    nxt_string("HTTP/1.1 409 Conflict\r\n"),
    nxt_string("HTTP/1.1 410 Gone\r\n"),
    nxt_string("HTTP/1.1 411 Length Required\r\n"),
    nxt_string("HTTP/1.1 412 Precondition Failed\r\n"),
    nxt_string("HTTP/1.1 413 Payload Too Large\r\n"),
    nxt_string("HTTP/1.1 414 URI Too Long\r\n"),
    nxt_string("HTTP/1.1 415 Unsupported Media Type\r\n"),
    nxt_string("HTTP/1.1 416 Range Not Satisfiable\r\n"),
    nxt_string("HTTP/1.1 417 Expectation Failed\r\n"),
    nxt_string("HTTP/1.1 418 I'm a teapot\r\n"),
    nxt_string("HTTP/1.1 419 \r\n"),
    nxt_string("HTTP/1.1 420 \r\n"),
    nxt_string("HTTP/1.1 421 Misdirected Request\r\n"),
    nxt_string("HTTP/1.1 422 Unprocessable Entity\r\n"),
    nxt_string("HTTP/1.1 423 Locked\r\n"),
    nxt_string("HTTP/1.1 424 Failed Dependency\r\n"),
    nxt_string("HTTP/1.1 425 \r\n"),
    nxt_string("HTTP/1.1 426 Upgrade Required\r\n"),
    nxt_string("HTTP/1.1 427 \r\n"),
    nxt_string("HTTP/1.1 428 \r\n"),
    nxt_string("HTTP/1.1 429 \r\n"),
    nxt_string("HTTP/1.1 430 \r\n"),
    nxt_string("HTTP/1.1 431 Request Header Fields Too Large\r\n"),
};


#define NXT_HTTP_LAST_NGINX_ERROR                                             \
    (NXT_HTTP_TO_HTTPS + nxt_nitems(nxt_http_nginx_error) - 1)

static const nxt_str_t  nxt_http_nginx_error[] = {
    nxt_string("HTTP/1.1 400 "
               "The plain HTTP request was sent to HTTPS port\r\n"),
};


#define NXT_HTTP_LAST_SERVER_ERROR                                            \
    (NXT_HTTP_INTERNAL_SERVER_ERROR + nxt_nitems(nxt_http_server_error) - 1)

static const nxt_str_t  nxt_http_server_error[] = {
    nxt_string("HTTP/1.1 500 Internal Server Error\r\n"),
    nxt_string("HTTP/1.1 501 Not Implemented\r\n"),
    nxt_string("HTTP/1.1 502 Bad Gateway\r\n"),
    nxt_string("HTTP/1.1 503 Service Unavailable\r\n"),
    nxt_string("HTTP/1.1 504 Gateway Timeout\r\n"),
    nxt_string("HTTP/1.1 505 HTTP Version Not Supported\r\n"),
};


#define UNKNOWN_STATUS_LENGTH  nxt_length("HTTP/1.1 999 \r\n")

static void
nxt_h1p_request_header_send(nxt_task_t *task, nxt_http_request_t *r,
    nxt_work_handler_t body_handler, void *data)
{
    u_char              *p;
    size_t              size;
    nxt_buf_t           *header;
    nxt_str_t           unknown_status;
    nxt_int_t           conn;
    nxt_uint_t          n;
    nxt_bool_t          http11;
    nxt_conn_t          *c;
    nxt_h1proto_t       *h1p;
    const nxt_str_t     *status;
    nxt_http_field_t    *field;
    u_char              buf[UNKNOWN_STATUS_LENGTH];

    static const char   chunked[] = "Transfer-Encoding: chunked\r\n";
    static const char   websocket_version[] = "Sec-WebSocket-Version: 13\r\n";

    static const nxt_str_t  connection[3] = {
        nxt_string("Connection: close\r\n"),
        nxt_string("Connection: keep-alive\r\n"),
        nxt_string("Upgrade: websocket\r\n"
                   "Connection: Upgrade\r\n"
                   "Sec-WebSocket-Accept: "),
    };

    nxt_debug(task, "h1p request header send");

    NXT_OTEL_TRACE();

    r->header_sent = 1;
    h1p = r->proto.h1;
    n = r->status;

    if (n >= NXT_HTTP_CONTINUE && n <= NXT_HTTP_LAST_INFORMATIONAL) {
        status = &nxt_http_informational[n - NXT_HTTP_CONTINUE];

    } else if (n >= NXT_HTTP_OK && n <= NXT_HTTP_LAST_SUCCESS) {
        status = &nxt_http_success[n - NXT_HTTP_OK];

    } else if (n >= NXT_HTTP_MULTIPLE_CHOICES
               && n <= NXT_HTTP_LAST_REDIRECTION)
    {
        status = &nxt_http_redirection[n - NXT_HTTP_MULTIPLE_CHOICES];

    } else if (n >= NXT_HTTP_BAD_REQUEST && n <= NXT_HTTP_LAST_CLIENT_ERROR) {
        status = &nxt_http_client_error[n - NXT_HTTP_BAD_REQUEST];

    } else if (n >= NXT_HTTP_TO_HTTPS && n <= NXT_HTTP_LAST_NGINX_ERROR) {
        status = &nxt_http_nginx_error[n - NXT_HTTP_TO_HTTPS];

    } else if (n >= NXT_HTTP_INTERNAL_SERVER_ERROR
               && n <= NXT_HTTP_LAST_SERVER_ERROR)
    {
        status = &nxt_http_server_error[n - NXT_HTTP_INTERNAL_SERVER_ERROR];

    } else if (n <= NXT_HTTP_STATUS_MAX) {
        (void) nxt_sprintf(buf, buf + UNKNOWN_STATUS_LENGTH,
                           "HTTP/1.1 %03d \r\n", n);

        unknown_status.length = UNKNOWN_STATUS_LENGTH;
        unknown_status.start = buf;
        status = &unknown_status;

    } else {
        status = &nxt_http_server_error[0];
    }

    size = status->length;
    /* Trailing CRLF at the end of header. */
    size += nxt_length("\r\n");

    conn = -1;

    if (r->websocket_upgrade && n == NXT_HTTP_SWITCHING_PROTOCOLS) {
        h1p->websocket = 1;
        h1p->keepalive = 0;
        conn = 2;
        size += NXT_WEBSOCKET_ACCEPT_SIZE + 2;

    } else {
        http11 = nxt_h1p_is_http11(h1p);

        if (r->resp.content_length == NULL || r->resp.content_length->skip) {

            if (http11) {
                /*
                 * r->no_body already covers 204 and 304, plus 1xx and every
                 * response to HEAD; the two status tests are kept so the
                 * framing rule stays readable at the point it is applied.
                 */
                if (!r->no_body
                    && n != NXT_HTTP_NOT_MODIFIED
                    && n != NXT_HTTP_NO_CONTENT
                    && body_handler != NULL
                    && !h1p->websocket)
                {
                    h1p->chunked = 1;
                    size += nxt_length(chunked);
                }

            } else if (!r->no_body) {
                /*
                 * A pre-HTTP/1.1 client needs the close to delimit a body;
                 * a response that has no body needs no such delimiter, so
                 * keep-alive stays as negotiated.
                 */
                h1p->keepalive = 0;
            }
        }

        if (http11 ^ h1p->keepalive) {
            conn = h1p->keepalive;
        }
    }

    if (conn >= 0) {
        size += connection[conn].length;
    }

    nxt_http_fields_each(field, r->resp.inline_fields, r->resp.num_inline_fields,
                         r->resp.fields)
    {

        if (!field->skip) {
            size += field->name_length + field->value_length;
            size += nxt_length(": \r\n");
        }

    } nxt_http_fields_loop;

    if (nxt_slow_path(n == NXT_HTTP_UPGRADE_REQUIRED)) {
        size += nxt_length(websocket_version);
    }

    header = nxt_http_buf_mem(task, r, size);
    if (nxt_slow_path(header == NULL)) {
        /*
         * The request is closing.  Clear the flag set above, so that
         * nxt_h1p_websocket_start() does not start the frame reader.
         */
        h1p->websocket = 0;
        nxt_h1p_request_error(task, h1p, r);
        return;
    }

    p = nxt_cpymem(header->mem.free, status->start, status->length);

    nxt_http_fields_each(field, r->resp.inline_fields, r->resp.num_inline_fields,
                         r->resp.fields)
    {

        if (!field->skip) {
            p = nxt_cpymem(p, field->name, field->name_length);
            *p++ = ':'; *p++ = ' ';
            p = nxt_cpymem(p, field->value, field->value_length);
            *p++ = '\r'; *p++ = '\n';
        }

    } nxt_http_fields_loop;

    if (conn >= 0) {
        p = nxt_cpymem(p, connection[conn].start, connection[conn].length);
    }

    if (h1p->websocket) {
        nxt_websocket_accept(p, h1p->websocket_key->value);
        p += NXT_WEBSOCKET_ACCEPT_SIZE;

        *p++ = '\r'; *p++ = '\n';
    }

    if (nxt_slow_path(n == NXT_HTTP_UPGRADE_REQUIRED)) {
        p = nxt_cpymem(p, websocket_version, nxt_length(websocket_version));
    }

    if (h1p->chunked) {
        p = nxt_cpymem(p, chunked, nxt_length(chunked));
    }

    /*
     * The header ends here, also for a chunked response.  Thus the client
     * can use the header before the first body bytes come.
     */
    *p++ = '\r'; *p++ = '\n';

    header->mem.free = p;

    /* $body_bytes_sent does not count the header, or a 100 sent before. */
    h1p->sent_before_body += nxt_buf_mem_used_size(&header->mem);

    c = h1p->conn;

    c->write = header;
    h1p->conn_write_tail = &header->next;
    c->write_state = &nxt_h1p_request_send_state;

    nxt_h1p_send_rate_start(task, h1p, r);

    if (body_handler != NULL) {
        /*
         * The body handler will run before c->io->write() handler,
         * because the latter was inqueued by nxt_conn_write()
         * in engine->write_work_queue.
         */
        nxt_work_queue_add(&task->thread->engine->fast_work_queue,
                           body_handler, task, r, data);

    } else {
        header->next = nxt_http_buf_last(r);
    }

    nxt_conn_write(task->thread->engine, c);
}


/*
 * Start reading client WebSocket frames.  The router calls this after it has
 * set r->state to the WebSocket state: the first read can hold bytes the
 * client pipelined with the handshake, and those bytes are dispatched through
 * r->state, so the state has to be final here.
 */
void
nxt_h1p_websocket_start(nxt_task_t *task, nxt_http_request_t *r)
{
    nxt_h1proto_t  *h1p;

    h1p = r->proto.h1;

    if (h1p != NULL && h1p->websocket && h1p->request == r
        && h1p->conn != NULL)
    {
        nxt_h1p_websocket_first_frame_start(task, r, h1p->conn->read);
    }
}


void
nxt_h1p_complete_buffers(nxt_task_t *task, nxt_h1proto_t *h1p, nxt_bool_t all)
{
    size_t            size;
    nxt_buf_t         *b, *in, *next;
    nxt_conn_t        *c;

    nxt_debug(task, "h1p complete buffers");

    c = h1p->conn;

    if (nxt_slow_path(c == NULL)) {
        /*
         * Not a h1proto of a live connection: the socket.data slot can hold
         * a peer object, and a h1proto whose connection is already gone has
         * no buffers left to complete.  Reading c->read here is the crash
         * this guards against -- a read of nxt_conn_t.read (0x50 on LP64)
         * with a valid object pointer and a zero conn.
         */
        return;
    }

    b = h1p->buffers;
    in = c->read;

    if (b != NULL) {
        if (in == NULL) {
            /* A request with large body. */
            in = b;
            c->read = in;

            b = in->next;
            in->next = NULL;
        }

        while (b != NULL) {
            next = b->next;
            b->next = NULL;

            b->completion_handler(task, b, b->parent);

            b = next;
        }

        h1p->buffers = NULL;
        h1p->nbuffers = 0;
    }

    if (in != NULL) {
        size = nxt_buf_mem_used_size(&in->mem);

        if (size == 0 || all) {
            in->completion_handler(task, in, in->parent);

            c->read = NULL;
        }
    }
}


static const nxt_conn_state_t  nxt_h1p_request_send_state
    nxt_aligned(64) =
{
    .ready_handler = nxt_h1p_conn_sent,
    .error_handler = nxt_h1p_conn_request_error,

    .timer_handler = nxt_h1p_conn_request_send_timeout,
    .timer_value = nxt_h1p_conn_request_timer_value,
    .timer_data = offsetof(nxt_socket_conf_t, send_timeout),
    .timer_autoreset = 1,
};


static void
nxt_h1p_request_send(nxt_task_t *task, nxt_http_request_t *r, nxt_buf_t *out)
{
    nxt_conn_t     *c;
    nxt_h1proto_t  *h1p;

    nxt_debug(task, "h1p request send");

    h1p = r->proto.h1;
    c = h1p->conn;

    if (h1p->chunked) {
        out = nxt_h1p_chunk_create(task, r, out);
        if (nxt_slow_path(out == NULL)) {
            nxt_h1p_request_error(task, h1p, r);
            return;
        }
    }

    if (c->write == NULL) {
        c->write = out;
        c->write_state = &nxt_h1p_request_send_state;

        nxt_h1p_send_rate_start(task, h1p, r);

        nxt_conn_write(task->thread->engine, c);

    } else {
        *h1p->conn_write_tail = out;
    }

    while (out->next != NULL) {
        out = out->next;
    }

    h1p->conn_write_tail = &out->next;
}


/*
 * The data of a chunk ends with CRLF.  This CRLF starts the next chunk
 * header or the last chunk.  Before the first chunk there is no data to end:
 * the response header ends with its own CRLF.
 */

static nxt_buf_t *
nxt_h1p_chunk_create(nxt_task_t *task, nxt_http_request_t *r, nxt_buf_t *out)
{
    u_char             *p;
    nxt_off_t          size;
    nxt_buf_t          *b, **prev, *header, *tail;
    nxt_h1proto_t      *h1p;

    const size_t       chunk_size = 2 * nxt_length("\r\n") + NXT_OFF_T_HEXLEN;
    static const char  tail_chunk[] = "\r\n0\r\n\r\n";

    h1p = r->proto.h1;
    size = 0;
    prev = &out;

    for (b = out; b != NULL; b = b->next) {

        if (nxt_buf_is_last(b)) {
            if (r->truncated) {
                /*
                 * The response is truncated -- the upstream closed before the
                 * body framing completed (premature chunked EOF, or a
                 * Content-Length body cut short).  Relay the partial body but
                 * omit the terminal 0\r\n\r\n: keepalive is already disabled,
                 * so the connection closes after this buffer and the client
                 * detects the truncation via the missing terminator, rather
                 * than seeing a falsely complete response.  #72
                 *
                 * Keyed on "truncated" not "inconsistent": a complete body
                 * flagged inconsistent for another reason (e.g. a duplicate
                 * upstream Content-Length) must keep its terminal chunk while
                 * still disabling keepalive.
                 */
                break;
            }

            tail = nxt_http_buf_mem(task, r, sizeof(tail_chunk));
            if (nxt_slow_path(tail == NULL)) {
                return NULL;
            }

            *prev = tail;
            tail->next = b;
            /*
             * The tail_chunk size with trailing zero is 8 bytes, so
             * memcpy may be inlined with just single 8 byte move operation.
             */
            nxt_memcpy(tail->mem.free, tail_chunk, sizeof(tail_chunk));
            tail->mem.free += nxt_length(tail_chunk);

            if (!h1p->chunk_sent && size == 0) {
                /* No chunk data comes before the last chunk. */
                tail->mem.pos += nxt_length("\r\n");
            }

            break;
        }

        size += nxt_buf_used_size(b);
        prev = &b->next;
    }

    if (size == 0) {
        return out;
    }

    header = nxt_http_buf_mem(task, r, chunk_size);
    if (nxt_slow_path(header == NULL)) {
        return NULL;
    }

    header->next = out;
    p = header->mem.free;

    if (h1p->chunk_sent) {
        *p++ = '\r'; *p++ = '\n';
    }

    header->mem.free = nxt_sprintf(p, header->mem.end, "%xO\r\n", size);

    h1p->chunk_sent = 1;

    return header;
}


static nxt_off_t
nxt_h1p_request_body_bytes_sent(nxt_task_t *task, nxt_http_proto_t proto)
{
    nxt_off_t      sent;
    nxt_h1proto_t  *h1p;

    h1p = proto.h1;

    sent = h1p->conn->sent - h1p->sent_before_body;

    return (sent > 0) ? sent : 0;
}


static void
nxt_h1p_request_discard(nxt_task_t *task, nxt_http_request_t *r,
    nxt_buf_t *last)
{
    nxt_buf_t         *b;
    nxt_conn_t        *c;
    nxt_h1proto_t     *h1p;
    nxt_work_queue_t  *wq;

    nxt_debug(task, "h1p request discard");

    h1p = r->proto.h1;
    h1p->keepalive = 0;

    c = h1p->conn;
    b = c->write;
    c->write = NULL;

    wq = &task->thread->engine->fast_work_queue;

    nxt_sendbuf_drain(task, wq, b);
    nxt_sendbuf_drain(task, wq, last);
}


static void
nxt_h1p_conn_request_error(nxt_task_t *task, void *obj, void *data)
{
    nxt_conn_t          *c;
    nxt_h1proto_t       *h1p;
    nxt_http_request_t  *r;

    c = obj;
    h1p = nxt_h1p_from_conn(c);

    if (nxt_slow_path(h1p == NULL)) {
        nxt_h1p_shutdown(task, c);
        return;
    }

    nxt_debug(task, "h1p conn request error");

    r = h1p->request;

    if (nxt_slow_path(r == NULL)) {
        nxt_h1p_shutdown(task, c);
        return;
    }

    if (r->method == NULL) {
        (void) nxt_h1p_header_process(task, h1p, r);
    }

    if (r->status == 0) {
        r->status = NXT_HTTP_BAD_REQUEST;
    }

#if (NXT_HAVE_OTEL)
    /*
     * The request started, but the connection failed while the body was
     * read.  Add the request attributes before the span is ended by the
     * pool cleanup.  A request whose header is not complete has no span.
     */
    if (r->otel != NULL && r->otel->status == NXT_OTEL_HEADER_STATE) {
        NXT_OTEL_TRACE();
    }
#endif

    nxt_h1p_request_error(task, h1p, r);
}


/*
 * The minimum transfer rate floor: body_min_rate and send_min_rate.
 *
 * The body_read_timeout and send_timeout timers are gap timers.  Each
 * read or write of one or more bytes starts the timer again.  Thus the
 * timers stop a client that sends or reads nothing, but they do not stop
 * a client that transfers one byte just before each timeout ("slow POST"
 * and "slow read").  Such a client can keep a connection for ever.
 *
 * The rate floor stops this client.  The floor is added to the gap timers,
 * it does not replace them.  The floor check runs only when a read or
 * a write completes.  A client that stops fully causes no events, and the
 * gap timer stops it.  A client that is slower than the floor still causes
 * events, and the floor check stops it.
 *
 * The check starts after a grace time.  The grace time is equal to the gap
 * timeout (body_read_timeout or send_timeout).  It lets TCP slow start and
 * short network stops occur.  A total time limit is not used, because it
 * also stops honest large transfers on slow links.
 *
 * A timeout of 0 turns the gap timer off: nxt_conn_timer() arms no timer
 * for the value 0.  Then nothing stops a client that stops fully, because
 * the floor check needs a read or a write.  The grace time is 0 too, so
 * a new window starts after each check.  A body read is checked against
 * the time since the previous read, or since the start of the body read
 * state.  A write is checked against the time since the previous write,
 * or since the start of the send period if that is later.  Thus the time
 * between send periods is not counted.  A check in the same millisecond
 * passes.
 *
 * The check is "bytes * 1000 < rate * msec" in 64-bit integers.  The
 * validator keeps the rate at or below 2^31 - 1, and the check limits
 * msec to 2^31 - 1.  Thus the product cannot overflow.
 */

static nxt_bool_t
nxt_h1p_rate_too_low(uint64_t bytes, uint64_t msec, nxt_msec_t grace,
    int32_t rate)
{
    if (rate <= 0 || msec < grace) {
        return 0;
    }

    msec = nxt_min(msec, (uint64_t) NXT_INT32_T_MAX);

    if (bytes >= UINT64_MAX / 1000) {
        return 0;
    }

    return (bytes * 1000 < (uint64_t) rate * msec);
}


/*
 * The send rate is measured only while response data waits for the client.
 * A send period starts when the router gives data to an empty connection
 * write queue.  The period stops when the client accepted all the queued
 * data.  The time between periods is not counted: then the router waits
 * for the application or for the upstream server, not for the client.
 * Thus a slow response source (for example a stream of events) is not
 * stopped by the floor.  The bytes and the time of the periods of one
 * request are added together until a window of at least the grace time
 * passes the check; then the next window starts from zero.  Thus bytes
 * sent early in a response give no credit for a slow read later.
 *
 * The check runs after each write, also after the write that stops
 * a period.  When the last data of the response goes out, the response
 * is complete in the socket buffer.  Then a failed check only closes the
 * connection instead of keeping it alive.
 *
 * WebSocket frames also use the request send state.  The floor is not
 * used for a WebSocket connection.
 */

static void
nxt_h1p_send_rate_start(nxt_task_t *task, nxt_h1proto_t *h1p,
    nxt_http_request_t *r)
{
    if (h1p->send_rate_on
        || h1p->websocket
        || r->conf->socket_conf->send_min_rate <= 0)
    {
        return;
    }

    h1p->send_rate_on = 1;
    h1p->send_rate_start = task->thread->engine->timers.now;
    h1p->send_rate_sent = h1p->conn->sent;
}


static nxt_bool_t
nxt_h1p_send_rate_check(nxt_task_t *task, nxt_conn_t *c)
{
    uint64_t            bytes, msec;
    nxt_h1proto_t       *h1p;
    nxt_socket_conf_t   *skcf;
    nxt_http_request_t  *r;

    h1p = nxt_h1p_from_conn(c);

    if (nxt_slow_path(h1p == NULL || !h1p->send_rate_on)) {
        return 0;
    }

    r = h1p->request;

    if (nxt_slow_path(r == NULL)) {
        return 0;
    }

    skcf = r->conf->socket_conf;

    msec = h1p->send_rate_time
           + (nxt_msec_t) (task->thread->engine->timers.now
                           - h1p->send_rate_start);
    bytes = h1p->send_rate_bytes;

    if (c->sent > h1p->send_rate_sent) {
        bytes += c->sent - h1p->send_rate_sent;
    }

    /*
     * The check also runs when the write empties the queue.  An application
     * or an upstream server that gives one buffer at a time can make each
     * write event empty the queue.  Without the check there, the router
     * never checks the rate of a client that keeps the socket buffer full.
     */

    if (!nxt_h1p_rate_too_low(bytes, msec, skcf->send_timeout,
                              skcf->send_min_rate))
    {
        if (msec >= skcf->send_timeout) {
            /* The window passed: the next window counts from now. */
            msec = 0;
            bytes = 0;

            h1p->send_rate_time = 0;
            h1p->send_rate_bytes = 0;
            h1p->send_rate_start = task->thread->engine->timers.now;
            h1p->send_rate_sent = c->sent;
        }

        if (c->write == NULL) {
            /* The client accepted all the queued data: the period stops. */
            h1p->send_rate_on = 0;
            h1p->send_rate_time = msec;
            h1p->send_rate_bytes = bytes;
        }

        return 0;
    }

    nxt_log(task, NXT_LOG_INFO, "client send rate is less than "
            "send_min_rate %d: %uL bytes in %uL ms",
            skcf->send_min_rate, bytes, msec);

    /* The same steps as nxt_h1p_conn_request_send_timeout(). */

    nxt_timer_disable(task->thread->engine, &c->write_timer);
    c->block_write = 1;

    nxt_h1p_request_error(task, h1p, r);

    return 1;
}


static void
nxt_h1p_conn_request_timeout(nxt_task_t *task, void *obj, void *data)
{
    nxt_timer_t  *timer;

    timer = obj;

    nxt_debug(task, "h1p conn request timeout");

    nxt_h1p_request_timedout(task, nxt_read_timer_conn(timer));
}


/*
 * The steps for a request read timeout: header_read_timeout,
 * body_read_timeout, and the body_min_rate floor.
 */

static void
nxt_h1p_request_timedout(nxt_task_t *task, nxt_conn_t *c)
{
    nxt_h1proto_t       *h1p;
    nxt_http_request_t  *r;

    c->block_read = 1;
    /*
     * Disable SO_LINGER off during socket closing
     * to send "408 Request Timeout" error response.
     */
    c->socket.timedout = 0;

    h1p = nxt_h1p_from_conn(c);

    if (nxt_slow_path(h1p == NULL)) {
        nxt_h1p_shutdown(task, c);
        return;
    }

    h1p->keepalive = 0;
    r = h1p->request;

    if (r->method == NULL) {
        (void) nxt_h1p_header_process(task, h1p, r);
    }

    nxt_http_request_error(task, r, NXT_HTTP_REQUEST_TIMEOUT);
}


static void
nxt_h1p_conn_request_send_timeout(nxt_task_t *task, void *obj, void *data)
{
    nxt_conn_t     *c;
    nxt_timer_t    *timer;
    nxt_h1proto_t  *h1p;

    timer = obj;

    nxt_debug(task, "h1p conn request send timeout");

    c = nxt_write_timer_conn(timer);
    c->block_write = 1;

    h1p = nxt_h1p_from_conn(c);

    if (nxt_slow_path(h1p == NULL)) {
        nxt_h1p_shutdown(task, c);
        return;
    }

    nxt_h1p_request_error(task, h1p, h1p->request);
}


nxt_msec_t
nxt_h1p_conn_request_timer_value(nxt_conn_t *c, uintptr_t data)
{
    nxt_h1proto_t            *h1p;
    nxt_socket_conf_joint_t  *joint;

    h1p = nxt_h1p_from_conn(c);

    if (nxt_slow_path(h1p == NULL)) {
        /*
         * The h1proto is gone, so its request is too.  The value comes from
         * the configuration the connection was accepted under; a zero would
         * make an autoreset timer fire in a loop.
         */
        joint = (c->listen != NULL) ? c->listen->socket.data : NULL;

        if (nxt_slow_path(joint == NULL)) {
            return 1;
        }

        return nxt_value_at(nxt_msec_t, joint->socket_conf, data);
    }

    return nxt_value_at(nxt_msec_t, h1p->request->conf->socket_conf, data);
}


nxt_inline void
nxt_h1p_request_error(nxt_task_t *task, nxt_h1proto_t *h1p,
    nxt_http_request_t *r)
{
    h1p->keepalive = 0;

    r->state->error_handler(task, r, h1p);
}


static void
nxt_h1p_request_close(nxt_task_t *task, nxt_http_proto_t proto,
    nxt_socket_conf_joint_t *joint)
{
    nxt_conn_t     *c;
    nxt_h1proto_t  *h1p;

    nxt_debug(task, "h1p request close");

    h1p = proto.h1;
    h1p->keepalive &= !h1p->request->inconsistent;
    h1p->request = NULL;

    nxt_router_conf_release(task, joint);

    c = h1p->conn;

    nxt_assert(c->socket.task == &c->task);
    nxt_assert(c->read_timer.task == &c->task);
    nxt_assert(c->write_timer.task == &c->task);

    task = &c->task;
    /*
     * The connection's socket and timer tasks were never repointed at the
     * request task (see nxt_h1p_conn_request_init), so they already reference
     * &c->task; only the local task is reset for the keep-alive or shutdown
     * that follows.
     */

    if (h1p->keepalive) {
        nxt_h1p_keepalive(task, h1p, c);

    } else {
        nxt_h1p_request_unsent(task, c);
        nxt_h1p_shutdown(task, c);
    }
}


/*
 * The connection closes, so the buffers still in c->write are not sent.
 * Usually there are none.  An upgraded connection can have frames of the
 * application there when the client goes away: its error handler closes
 * the request directly, and nxt_h1p_request_discard() does not run.
 * Complete the buffers now, while the request exists: their handlers give
 * shared memory back to the application and release the request pool.
 * nxt_conn_close() later only drops the pointer.
 *
 * A last buffer is not completed.  Its handler ends the request, and the
 * request ends here already.  Its memory is in the request pool.
 */

static void
nxt_h1p_request_unsent(nxt_task_t *task, nxt_conn_t *c)
{
    nxt_buf_t  *b, *next, *out, **tail;

    b = c->write;

    if (b == NULL) {
        return;
    }

    c->write = NULL;

    out = NULL;
    tail = &out;

    do {
        next = b->next;
        b->next = NULL;

        if (!nxt_buf_is_last(b)) {
            *tail = b;
            tail = &b->next;
        }

        b = next;
    } while (b != NULL);

    nxt_debug(task, "h1p request unsent");

    nxt_sendbuf_drain(task, &task->thread->engine->fast_work_queue, out);
}


static void
nxt_h1p_conn_sent(nxt_task_t *task, void *obj, void *data)
{
    nxt_conn_t          *c;
    nxt_event_engine_t  *engine;

    c = obj;

    nxt_debug(task, "h1p conn sent");

    engine = task->thread->engine;

    c->write = nxt_sendbuf_completion(task, &engine->fast_work_queue, c->write);

    if (c->write_state == &nxt_h1p_request_send_state
        && nxt_slow_path(nxt_h1p_send_rate_check(task, c)))
    {
        return;
    }

    if (c->write != NULL) {
        nxt_conn_write(engine, c);
    }
}


static void
nxt_h1p_conn_close(nxt_task_t *task, void *obj, void *data)
{
    nxt_conn_t  *c;

    c = obj;

    nxt_debug(task, "h1p conn close");

    nxt_conn_active(task->thread->engine, c);

    nxt_h1p_shutdown(task, c);
}


static void
nxt_h1p_conn_error(nxt_task_t *task, void *obj, void *data)
{
    nxt_conn_t  *c;

    c = obj;

    nxt_debug(task, "h1p conn error");

    nxt_conn_active(task->thread->engine, c);

    nxt_h1p_shutdown(task, c);
}


static nxt_msec_t
nxt_h1p_conn_timer_value(nxt_conn_t *c, uintptr_t data)
{
    nxt_socket_conf_joint_t  *joint;

    joint = c->listen->socket.data;

    if (nxt_fast_path(joint != NULL)) {
        return nxt_value_at(nxt_msec_t, joint->socket_conf, data);
    }

    /*
     * Listening socket had been closed while
     * connection was in keep-alive state.
     */
    return 1;
}


static void
nxt_h1p_keepalive(nxt_task_t *task, nxt_h1proto_t *h1p, nxt_conn_t *c)
{
    size_t              size;
    nxt_buf_t           *in;
    nxt_event_engine_t  *engine;

    nxt_debug(task, "h1p keepalive");

    if (!c->tcp_nodelay) {
        nxt_conn_tcp_nodelay_on(task, c);
    }

    nxt_h1p_complete_buffers(task, h1p, 0);

    in = c->read;

    nxt_memzero(h1p, offsetof(nxt_h1proto_t, conn));

    c->sent = 0;

    engine = task->thread->engine;

    nxt_conn_idle(engine, c);

    if (in == NULL) {
        c->read_state = &nxt_h1p_keepalive_state;

        nxt_conn_read(engine, c);

    } else {
        size = nxt_buf_mem_used_size(&in->mem);

        nxt_debug(task, "h1p pipelining");

        nxt_memmove(in->mem.start, in->mem.pos, size);

        in->mem.pos = in->mem.start;
        in->mem.free = in->mem.start + size;

        nxt_h1p_conn_request_init(task, c, c->socket.data);
    }
}


static const nxt_conn_state_t  nxt_h1p_keepalive_state
    nxt_aligned(64) =
{
    .ready_handler = nxt_h1p_conn_request_init,
    .close_handler = nxt_h1p_conn_close,
    .error_handler = nxt_h1p_conn_error,

    .io_read_handler = nxt_h1p_idle_io_read_handler,

    .timer_handler = nxt_h1p_idle_timeout,
    .timer_value = nxt_h1p_conn_timer_value,
    .timer_data = offsetof(nxt_socket_conf_t, idle_timeout),
    .timer_autoreset = 1,
};


const nxt_conn_state_t  nxt_h1p_idle_close_state
    nxt_aligned(64) =
{
    .close_handler = nxt_h1p_idle_close,
};


static void
nxt_h1p_idle_close(nxt_task_t *task, void *obj, void *data)
{
    nxt_conn_t  *c;

    c = obj;

    nxt_debug(task, "h1p idle close");

    nxt_conn_active(task->thread->engine, c);

    nxt_h1p_idle_response(task, c);
}


static void
nxt_h1p_idle_timeout(nxt_task_t *task, void *obj, void *data)
{
    nxt_conn_t   *c;
    nxt_timer_t  *timer;

    timer = obj;

    nxt_debug(task, "h1p idle timeout");

    c = nxt_read_timer_conn(timer);
    c->block_read = 1;

    nxt_conn_active(task->thread->engine, c);

    nxt_h1p_idle_response(task, c);
}


#define NXT_H1P_IDLE_TIMEOUT                                                  \
    "HTTP/1.1 408 Request Timeout\r\n"                                        \
    "Server: " NXT_SERVER "\r\n"                                              \
    "Connection: close\r\n"                                                   \
    "Content-Length: 0\r\n"                                                   \
    "Date: "


static void
nxt_h1p_idle_response(nxt_task_t *task, nxt_conn_t *c)
{
    u_char     *p;
    size_t     size;
    nxt_buf_t  *out, *last;

    size = nxt_length(NXT_H1P_IDLE_TIMEOUT)
           + nxt_http_date_cache.size
           + nxt_length("\r\n\r\n");

    out = nxt_buf_mem_alloc(c->mem_pool, size, 0);
    if (nxt_slow_path(out == NULL)) {
        goto fail;
    }

    p = nxt_cpymem(out->mem.free, NXT_H1P_IDLE_TIMEOUT,
                   nxt_length(NXT_H1P_IDLE_TIMEOUT));

    p = nxt_thread_time_string(task->thread, &nxt_http_date_cache, p);

    out->mem.free = nxt_cpymem(p, "\r\n\r\n", 4);

    last = nxt_mp_zget(c->mem_pool, NXT_BUF_SYNC_SIZE);
    if (nxt_slow_path(last == NULL)) {
        goto fail;
    }

    out->next = last;
    nxt_buf_set_sync(last);
    nxt_buf_set_last(last);

    last->completion_handler = nxt_h1p_idle_response_sent;
    last->parent = c;

    c->write = out;
    c->write_state = &nxt_h1p_timeout_response_state;

    nxt_conn_write(task->thread->engine, c);
    return;

fail:

    nxt_h1p_shutdown(task, c);
}


static const nxt_conn_state_t  nxt_h1p_timeout_response_state
    nxt_aligned(64) =
{
    .ready_handler = nxt_h1p_conn_sent,
    .error_handler = nxt_h1p_idle_response_error,

    .timer_handler = nxt_h1p_idle_response_timeout,
    .timer_value = nxt_h1p_idle_response_timer_value,
};


static void
nxt_h1p_idle_response_sent(nxt_task_t *task, void *obj, void *data)
{
    nxt_conn_t  *c;

    c = data;

    nxt_debug(task, "h1p idle timeout response sent");

    nxt_h1p_shutdown(task, c);
}


static void
nxt_h1p_idle_response_error(nxt_task_t *task, void *obj, void *data)
{
    nxt_conn_t  *c;

    c = obj;

    nxt_debug(task, "h1p response error");

    nxt_h1p_shutdown(task, c);
}


static void
nxt_h1p_idle_response_timeout(nxt_task_t *task, void *obj, void *data)
{
    nxt_conn_t   *c;
    nxt_timer_t  *timer;

    timer = obj;

    nxt_debug(task, "h1p idle timeout response timeout");

    c = nxt_write_timer_conn(timer);
    c->block_write = 1;

    nxt_h1p_shutdown(task, c);
}


static nxt_msec_t
nxt_h1p_idle_response_timer_value(nxt_conn_t *c, uintptr_t data)
{
    return 10 * 1000;
}


void
nxt_h1p_shutdown(nxt_task_t *task, nxt_conn_t *c)
{
    nxt_timer_t    *timer;
    nxt_h1proto_t  *h1p;

    nxt_debug(task, "h1p shutdown");

    h1p = nxt_h1p_from_conn(c);

    if (h1p != NULL) {
        nxt_h1p_complete_buffers(task, h1p, 1);

        if (nxt_slow_path(h1p->websocket_timer != NULL)) {
            timer = &h1p->websocket_timer->timer;

            if (timer->handler != nxt_h1p_conn_ws_shutdown) {
                timer->handler = nxt_h1p_conn_ws_shutdown;
                nxt_timer_add(task->thread->engine, timer, 0);

            } else {
                nxt_debug(task, "h1p already scheduled ws shutdown");
            }

            /*
             * The connection closes when the timer runs.  Until then it
             * has no request, and the read and write handlers and the
             * connection timers expect one.  So read nothing more and
             * stop the connection timers, as nxt_conn_close() and its
             * close handler do.
             */
            c->block_read = 1;
            nxt_timer_disable(task->thread->engine, &c->read_timer);
            nxt_timer_disable(task->thread->engine, &c->write_timer);

            return;
        }
    }

    nxt_h1p_closing(task, c);
}


static void
nxt_h1p_conn_ws_shutdown(nxt_task_t *task, void *obj, void *data)
{
    nxt_timer_t                *timer;
    nxt_h1p_websocket_timer_t  *ws_timer;

    nxt_debug(task, "h1p conn ws shutdown");

    timer = obj;
    ws_timer = nxt_timer_data(timer, nxt_h1p_websocket_timer_t, timer);

    nxt_h1p_closing(task, ws_timer->h1p->conn);
}


static void
nxt_h1p_closing(nxt_task_t *task, nxt_conn_t *c)
{
    nxt_debug(task, "h1p closing");

    c->socket.data = NULL;

#if (NXT_TLS)

    if (c->u.tls != NULL) {
        c->write_state = &nxt_h1p_shutdown_state;

        /*
         * The TLS shutdown clears c->read_state and can wait for the
         * socket.  A read that is already queued must not run then.
         */
        c->block_read = 1;

        c->io->shutdown(task, c, NULL);
        return;
    }

#endif

    nxt_h1p_conn_closing(task, c, NULL);
}


#if (NXT_TLS)

static const nxt_conn_state_t  nxt_h1p_shutdown_state
    nxt_aligned(64) =
{
    .ready_handler = nxt_h1p_conn_closing,
    .close_handler = nxt_h1p_conn_closing,
    .error_handler = nxt_h1p_conn_closing,
};

#endif


static void
nxt_h1p_conn_closing(nxt_task_t *task, void *obj, void *data)
{
    nxt_conn_t  *c;

    c = obj;

    nxt_debug(task, "h1p conn closing");

    c->write_state = &nxt_h1p_close_state;

    nxt_conn_close(task->thread->engine, c);
}


static const nxt_conn_state_t  nxt_h1p_close_state
    nxt_aligned(64) =
{
    .ready_handler = nxt_h1p_conn_free,
};


static void
nxt_h1p_conn_free(nxt_task_t *task, void *obj, void *data)
{
    nxt_conn_t          *c;
    nxt_listen_event_t  *lev;
    nxt_event_engine_t  *engine;

    c = obj;

    nxt_debug(task, "h1p conn free");

    engine = task->thread->engine;

    nxt_sockaddr_cache_free(engine, c);

    lev = c->listen;

    nxt_conn_free(task, c);

    nxt_router_listen_event_release(&engine->task, lev, NULL);
}
