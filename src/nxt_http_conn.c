/*
 * Copyright (C) Igor Sysoev
 * Copyright (C) NGINX, Inc.
 */

#include <nxt_router.h>
#include <nxt_http.h>


static void nxt_http_conn_tls_start(nxt_task_t *task, nxt_conn_t *c);
static void nxt_http_conn_start(nxt_task_t *task, nxt_conn_t *c);
#if (NXT_TLS)
static ssize_t nxt_http_idle_io_read_handler(nxt_task_t *task, nxt_conn_t *c);
static void nxt_http_conn_test(nxt_task_t *task, void *obj, void *data);
static void nxt_http_conn_tls_conf_release(nxt_task_t *task, void *obj,
    void *data);
static void nxt_http_conn_handshake_done(nxt_task_t *task, void *obj,
    void *data);
static void nxt_http_conn_close(nxt_task_t *task, void *obj, void *data);
static void nxt_http_conn_error(nxt_task_t *task, void *obj, void *data);
static void nxt_http_conn_idle_close(nxt_task_t *task, void *obj, void *data);
static void nxt_http_conn_idle_timeout(nxt_task_t *task, void *obj,
    void *data);
#endif
static void nxt_http_conn_close_start(nxt_task_t *task, void *obj, void *data);
static void nxt_http_conn_free(nxt_task_t *task, void *obj, void *data);

#if (NXT_TLS)
static const nxt_conn_state_t  nxt_http_idle_state;
static const nxt_conn_state_t  nxt_http_conn_handshake_state;
static const nxt_conn_state_t  nxt_http_conn_idle_close_state;
static const nxt_conn_state_t  nxt_http_conn_shutdown_state;
#endif
static const nxt_conn_state_t  nxt_http_conn_close_state;


/*
 * The connection preface: the steps between the accept of a connection and
 * its application protocol.  Each step ends with a call of the next one:
 *
 *   nxt_http_conn_init()       the connection is accepted;
 *   nxt_http_conn_tls_start()  TLS or plain, by the first byte, and the
 *                              handshake, on a listener with TLS;
 *   nxt_http_conn_start()      the choice of the protocol.
 *
 * The connection has no protocol object until the last step.
 */

void
nxt_http_conn_init(nxt_task_t *task, void *obj, void *data)
{
    nxt_conn_t          *c;
    nxt_event_engine_t  *engine;

    c = obj;

    nxt_debug(task, "http conn init");

    engine = task->thread->engine;
    c->read_work_queue = &engine->fast_work_queue;
    c->write_work_queue = &engine->fast_work_queue;

    nxt_http_conn_tls_start(task, c);
}


static void
nxt_http_conn_tls_start(nxt_task_t *task, nxt_conn_t *c)
{
#if (NXT_TLS)
    nxt_socket_conf_joint_t  *joint;

    joint = c->listen->socket.data;

    if (joint->socket_conf->tls != NULL) {
        c->read_state = &nxt_http_idle_state;

        nxt_conn_read(task->thread->engine, c);
        return;
    }
#endif

    nxt_http_conn_start(task, c);
}


/*
 * The choice of the protocol for a connection: the result of ALPN.  Without
 * TLS, without ALPN, and before the handshake it is HTTP/1.
 */

nxt_inline nxt_http_protocol_t
nxt_http_conn_protocol(nxt_conn_t *c)
{
#if (NXT_TLS)
    nxt_str_t            name;
    nxt_uint_t           i;
    const nxt_tls_lib_t  *lib;

    if (c->u.tls != NULL) {
        lib = c->socket.task->thread->runtime->tls;

        if (lib->conn_alpn(c, &name)) {
            for (i = 0; i < NXT_HTTP_PROTO_MAX; i++) {
                if (nxt_http_proto[i] != NULL
                    && nxt_strstr_eq(&name, &nxt_http_proto[i]->alpn))
                {
                    return i;
                }
            }
        }
    }
#endif

    return NXT_HTTP_PROTO_H1;
}


/*
 * The protocol starts without a wait for the first byte, so a listener
 * without TLS has no read before the first read of the protocol.
 */

static void
nxt_http_conn_start(nxt_task_t *task, nxt_conn_t *c)
{
    nxt_http_proto[nxt_http_conn_protocol(c)]->conn_start(task, c);
}


#if (NXT_TLS)

static const nxt_conn_state_t  nxt_http_idle_state
    nxt_aligned(64) =
{
    .ready_handler = nxt_http_conn_test,
    .close_handler = nxt_http_conn_close,
    .error_handler = nxt_http_conn_error,

    .io_read_handler = nxt_http_idle_io_read_handler,

    .timer_handler = nxt_http_conn_idle_timeout,
    .timer_value = nxt_http_conn_timer_value,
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
        c->read_state = &nxt_http_conn_idle_close_state;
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

    nxt_debug(task, "http conn tls test");

    engine = task->thread->engine;
    b = c->read;
    p = b->mem.pos;

    if (p[0] != 0x16) {
        /* The byte is still in the socket: the protocol reads it. */
        b->mem.free = b->mem.pos;

        nxt_http_conn_start(task, c);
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

    c->read_state = &nxt_http_conn_handshake_state;

    joint = c->listen->socket.data;

    if (nxt_slow_path(joint == NULL || c->listen->draining)) {
        /*
         * Listening socket had been closed or is draining while
         * connection is still idle.
         */
        nxt_http_conn_closing(task, c);
        return;
    }

    tls = joint->socket_conf->tls;

    if (nxt_slow_path(tls == NULL)) {
        /*
         * A reconfiguration removed "tls" from the listener while the
         * connection was idle.  nxt_http_conn_init() chose this handler
         * from the configuration of that time, and the listener has no
         * TLS configuration to start a handshake with now.
         */
        nxt_http_conn_closing(task, c);
        return;
    }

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
        nxt_http_conn_closing(task, c);
        return;
    }

    joint->count++;

    tls->lib->conn_init(task, tls, c);
}


static void
nxt_http_conn_tls_conf_release(nxt_task_t *task, void *obj, void *data)
{
    nxt_socket_conf_joint_t  *joint;

    joint = obj;

    nxt_debug(task, "http conn tls conf release");

    nxt_router_conf_release(task, joint);
}


/*
 * The TLS backend runs these handlers.  The state has no io_read_handler
 * and c->read is NULL, so after the handshake the backend does not read
 * but calls the ready_handler.
 */

static const nxt_conn_state_t  nxt_http_conn_handshake_state
    nxt_aligned(64) =
{
    .ready_handler = nxt_http_conn_handshake_done,
    .close_handler = nxt_http_conn_close,
    .error_handler = nxt_http_conn_error,
};


static void
nxt_http_conn_handshake_done(nxt_task_t *task, void *obj, void *data)
{
    nxt_conn_t  *c;

    c = obj;

    nxt_debug(task, "http conn handshake done");

    /* The connection can be closed while this handler is in the queue. */

    if (nxt_slow_path(c->socket.error != 0 || c->block_read)) {
        return;
    }

    nxt_http_conn_start(task, c);
}


static void
nxt_http_conn_close(nxt_task_t *task, void *obj, void *data)
{
    nxt_conn_t  *c;

    c = obj;

    nxt_debug(task, "http conn close");

    nxt_conn_active(task->thread->engine, c);

    nxt_http_conn_closing(task, c);
}


static void
nxt_http_conn_error(nxt_task_t *task, void *obj, void *data)
{
    nxt_conn_t  *c;

    c = obj;

    nxt_debug(task, "http conn error");

    nxt_conn_active(task->thread->engine, c);

    nxt_http_conn_closing(task, c);
}


static const nxt_conn_state_t  nxt_http_conn_idle_close_state
    nxt_aligned(64) =
{
    .close_handler = nxt_http_conn_idle_close,
};


/*
 * The client has sent nothing, so its protocol is not known.  It gets the
 * answer that an idle HTTP/1 connection gets.
 */

static void
nxt_http_conn_idle_close(nxt_task_t *task, void *obj, void *data)
{
    nxt_debug(task, "http conn idle close");

    nxt_http_proto[nxt_http_conn_protocol(obj)]->conn_idle_close(task, obj);
}


static void
nxt_http_conn_idle_timeout(nxt_task_t *task, void *obj, void *data)
{
    nxt_conn_t   *c;
    nxt_timer_t  *timer;

    timer = obj;

    nxt_debug(task, "http conn idle timeout");

    c = nxt_read_timer_conn(timer);
    c->block_read = 1;

    nxt_http_proto[nxt_http_conn_protocol(c)]->conn_idle_close(task, c);
}

#endif


nxt_msec_t
nxt_http_conn_timer_value(nxt_conn_t *c, uintptr_t data)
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


void
nxt_http_conn_closing(nxt_task_t *task, nxt_conn_t *c)
{
    nxt_debug(task, "http conn closing");

    c->socket.data = NULL;

#if (NXT_TLS)

    if (c->u.tls != NULL) {
        c->write_state = &nxt_http_conn_shutdown_state;

        /*
         * The TLS shutdown clears c->read_state and can wait for the
         * socket.  A read that is already queued must not run then.
         */
        c->block_read = 1;

        c->io->shutdown(task, c, NULL);
        return;
    }

#endif

    nxt_http_conn_close_start(task, c, NULL);
}


#if (NXT_TLS)

static const nxt_conn_state_t  nxt_http_conn_shutdown_state
    nxt_aligned(64) =
{
    .ready_handler = nxt_http_conn_close_start,
    .close_handler = nxt_http_conn_close_start,
    .error_handler = nxt_http_conn_close_start,
};

#endif


static void
nxt_http_conn_close_start(nxt_task_t *task, void *obj, void *data)
{
    nxt_conn_t  *c;

    c = obj;

    nxt_debug(task, "http conn close start");

    c->write_state = &nxt_http_conn_close_state;

    nxt_conn_close(task->thread->engine, c);
}


static const nxt_conn_state_t  nxt_http_conn_close_state
    nxt_aligned(64) =
{
    .ready_handler = nxt_http_conn_free,
};


static void
nxt_http_conn_free(nxt_task_t *task, void *obj, void *data)
{
    nxt_conn_t          *c;
    nxt_listen_event_t  *lev;
    nxt_event_engine_t  *engine;

    c = obj;

    nxt_debug(task, "http conn free");

    engine = task->thread->engine;

    nxt_sockaddr_cache_free(engine, c);

    lev = c->listen;

    nxt_conn_free(task, c);

    nxt_router_listen_event_release(&engine->task, lev, NULL);
}


void
nxt_http_conns_drain(nxt_task_t *task, nxt_event_engine_t *engine)
{
    nxt_uint_t  i;

    for (i = 0; i < NXT_HTTP_PROTO_MAX; i++) {
        if (nxt_http_proto[i] != NULL
            && nxt_http_proto[i]->conns_drain != NULL)
        {
            nxt_http_proto[i]->conns_drain(task, engine);
        }
    }
}
