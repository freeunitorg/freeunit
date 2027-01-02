
/*
 * Copyright (C) Max Romanov
 * Copyright (C) NGINX, Inc.
 */

#include <nxt_main.h>
#include <nxt_port_rpc.h>


#define NXT_PORT_RPC_STREAM_BATCH  256


static volatile uint32_t  *nxt_stream_ident;

typedef struct nxt_port_rpc_reg_s nxt_port_rpc_reg_t;

struct nxt_port_rpc_reg_s {
    uint32_t                stream;

    nxt_pid_t               peer;
    nxt_queue_link_t        link;
    nxt_bool_t              link_first;

    nxt_port_rpc_handler_t  ready_handler;
    nxt_port_rpc_handler_t  error_handler;
    void                    *data;
};


static void *nxt_port_rpc_reg_add(nxt_task_t *task, nxt_port_t *port,
    nxt_port_rpc_handler_t ready_handler, nxt_port_rpc_handler_t error_handler,
    uint32_t stream, size_t ex_size);
static void
nxt_port_rpc_remove_from_peers(nxt_task_t *task, nxt_port_t *port,
    nxt_port_rpc_reg_t *reg);

#if (NXT_TESTS)
static nxt_uint_t  nxt_port_rpc_test_alloc_failure_count;
static nxt_uint_t  nxt_port_rpc_test_insert_failure_count;


void
nxt_port_rpc_test_alloc_failures(nxt_uint_t failures)
{
    nxt_port_rpc_test_alloc_failure_count = failures;
}


void
nxt_port_rpc_test_insert_failures(nxt_uint_t failures)
{
    nxt_port_rpc_test_insert_failure_count = failures;
}


/*
 * Set the next stream identifier and return the previous one.  A test uses
 * it to reach the 32-bit wrap and to restore the counter afterwards.  It is
 * a plain store: the tests are single-threaded.
 */

uint32_t
nxt_port_rpc_test_set_stream_ident(uint32_t stream)
{
    uint32_t      old;
    nxt_thread_t  *thr;

    old = *nxt_stream_ident;
    *nxt_stream_ident = stream;

    thr = nxt_thread();
    thr->rpc_stream_next = 0;
    thr->rpc_stream_rem = 0;

    return old;
}


/*
 * The current stream identifier.  The unshare test uses it to see whether a
 * write from a forked child reaches this process.
 */

uint32_t
nxt_port_rpc_test_stream_ident(void)
{
    return *nxt_stream_ident;
}


static nxt_bool_t
nxt_port_rpc_test_should_fail(nxt_uint_t *failures)
{
    if (*failures == 0) {
        return 0;
    }

    (*failures)--;

    return 1;
}

#endif


nxt_int_t
nxt_port_rpc_init(void)
{
    void  *p;

    if (nxt_stream_ident != NULL) {
        return NXT_OK;
    }

    p = nxt_mem_mmap(NULL, sizeof(*nxt_stream_ident), PROT_READ | PROT_WRITE,
                     MAP_ANON | MAP_SHARED, -1, 0);

    if (nxt_slow_path(p == MAP_FAILED)) {
        return NXT_ERROR;
    }

    nxt_stream_ident = p;
    *nxt_stream_ident = 1;

    return NXT_OK;
}


/*
 * Give this process and its children a private copy of the stream counter.
 * The shared one numbers the requests of the router.  A prototype and its
 * workers need numbers that are unique only on their own ports.
 */

nxt_int_t
nxt_port_rpc_unshare(void)
{
    void      *p;
    uint32_t  stream;

    stream = *nxt_stream_ident;

    /* MAP_FIXED replaces the shared page with the private one. */

    p = nxt_mem_mmap((void *) nxt_stream_ident, sizeof(*nxt_stream_ident),
                     PROT_READ | PROT_WRITE,
                     MAP_ANON | MAP_PRIVATE | MAP_FIXED, -1, 0);

    if (nxt_slow_path(p == MAP_FAILED)) {
        return NXT_ERROR;
    }

    *nxt_stream_ident = stream;

    return NXT_OK;
}


static nxt_int_t
nxt_rpc_reg_test(nxt_lvlhsh_query_t *lhq, void *data)
{
    return NXT_OK;
}


static const nxt_lvlhsh_proto_t  lvlhsh_rpc_reg_proto  nxt_aligned(64) = {
    NXT_LVLHSH_DEFAULT,
    nxt_rpc_reg_test,
    nxt_lvlhsh_alloc,
    nxt_lvlhsh_free,
};


nxt_inline void
nxt_port_rpc_lhq_stream(nxt_lvlhsh_query_t *lhq, uint32_t *stream)
{
    lhq->key_hash = nxt_murmur_hash2(stream, sizeof(*stream));
    lhq->key.length = sizeof(*stream);
    lhq->key.start = (u_char *) stream;
    lhq->proto = &lvlhsh_rpc_reg_proto;
}


nxt_inline void
nxt_port_rpc_lhq_peer(nxt_lvlhsh_query_t *lhq, nxt_pid_t *peer)
{
    lhq->key_hash = nxt_murmur_hash2(peer, sizeof(*peer));
    lhq->key.length = sizeof(*peer);
    lhq->key.start = (u_char *) peer;
    lhq->proto = &lvlhsh_rpc_reg_proto;
}


uint32_t
nxt_port_rpc_register_handler(nxt_task_t *task, nxt_port_t *port,
    nxt_port_rpc_handler_t ready_handler, nxt_port_rpc_handler_t error_handler,
    nxt_pid_t peer, void *data)
{
    void                *ex;
    nxt_port_rpc_reg_t  *reg;

    ex = nxt_port_rpc_register_handler_ex(task, port, ready_handler,
                                          error_handler, 0);

    if (ex == NULL) {
        return 0;
    }

    if (peer != -1) {
        nxt_port_rpc_ex_set_peer(task, port, ex, peer);
    }

    reg = nxt_pointer_to(ex, -sizeof(nxt_port_rpc_reg_t));

    nxt_assert(reg->data == ex);

    reg->data = data;

    return reg->stream;
}


static uint32_t
nxt_port_rpc_next_stream(nxt_task_t *task)
{
    uint32_t      stream;
    nxt_thread_t  *thr;

    thr = (task->thread != NULL) ? task->thread : nxt_thread();

    /* Stream 0 means "no handler" to the callers: skip it after a wrap. */

    do {
        if (nxt_slow_path(thr->rpc_stream_rem == 0)) {
            thr->rpc_stream_next = nxt_atomic_fetch_add(nxt_stream_ident,
                                                  NXT_PORT_RPC_STREAM_BATCH);
            thr->rpc_stream_rem = NXT_PORT_RPC_STREAM_BATCH;
        }

        stream = thr->rpc_stream_next++;
        thr->rpc_stream_rem--;
    } while (nxt_slow_path(stream == 0));

    return stream;
}


void *
nxt_port_rpc_register_handler_ex(nxt_task_t *task, nxt_port_t *port,
    nxt_port_rpc_handler_t ready_handler, nxt_port_rpc_handler_t error_handler,
    size_t ex_size)
{
    uint32_t  stream;

    stream = nxt_port_rpc_next_stream(task);

    return nxt_port_rpc_reg_add(task, port, ready_handler, error_handler,
                                stream, ex_size);
}


/*
 * Register a handler on a stream the caller names rather than on a fresh one.
 *
 * The one caller is a router that has just been told, by its own deadline,
 * that a start it asked for will not be answered, and that wants to keep
 * watching the stream for the reply that may still come: the worker's late
 * PROCESS_READY, or the REMOVE_PID for it that the process's death produces.
 * See nxt_router_app_start_expired() in src/nxt_router.c.
 *
 * Only safe from inside that stream's own handler, because
 * nxt_port_rpc_handler() deletes the registration before it runs the handler
 * and does not delete again afterwards -- so the key is free at that point,
 * and nothing removes what this puts back.  Anywhere else the insert would
 * either collide with a live registration or be undone by the caller's own
 * cleanup, and the stream identifier itself is only unique until
 * nxt_stream_ident wraps.
 */

void *
nxt_port_rpc_register_handler_at(nxt_task_t *task, nxt_port_t *port,
    nxt_port_rpc_handler_t ready_handler, nxt_port_rpc_handler_t error_handler,
    uint32_t stream, size_t ex_size)
{
    return nxt_port_rpc_reg_add(task, port, ready_handler, error_handler,
                                stream, ex_size);
}


static void *
nxt_port_rpc_reg_add(nxt_task_t *task, nxt_port_t *port,
    nxt_port_rpc_handler_t ready_handler, nxt_port_rpc_handler_t error_handler,
    uint32_t stream, size_t ex_size)
{
    nxt_port_rpc_reg_t  *reg;
    nxt_lvlhsh_query_t  lhq;

    nxt_assert(port->pair[0] != -1);

#if (NXT_TESTS)
    if (nxt_slow_path(nxt_port_rpc_test_should_fail(
                          &nxt_port_rpc_test_alloc_failure_count)))
    {
        nxt_debug(task, "rpc: stream #%uD failed to allocate reg", stream);

        return NULL;
    }
#endif

    reg = nxt_mp_zalloc(port->mem_pool, sizeof(nxt_port_rpc_reg_t) + ex_size);

    if (nxt_slow_path(reg == NULL)) {
        nxt_debug(task, "rpc: stream #%uD failed to allocate reg", stream);

        return NULL;
    }

    reg->stream = stream;
    reg->peer = -1;
    reg->ready_handler = ready_handler;
    reg->error_handler = error_handler;
    reg->data = reg + 1;

    nxt_port_rpc_lhq_stream(&lhq, &stream);
    lhq.replace = 0;
    lhq.value = reg;
    lhq.pool = port->mem_pool;

#if (NXT_TESTS)
    if (nxt_slow_path(nxt_port_rpc_test_should_fail(
                          &nxt_port_rpc_test_insert_failure_count)))
    {
        nxt_debug(task, "rpc: stream #%uD failed to add reg", stream);

        nxt_mp_free(port->mem_pool, reg);

        return NULL;
    }
#endif

    switch (nxt_lvlhsh_insert(&port->rpc_streams, &lhq)) {

    case NXT_OK:
        break;

    default:
        nxt_log_error(NXT_LOG_ERR, task->log, "rpc: stream #%uD failed to add "
                      "reg ", stream);

        nxt_mp_free(port->mem_pool, reg);

        return NULL;
    }

    nxt_debug(task, "rpc: stream #%uD registered", stream);

    nxt_port_inc_use(port);

    return reg->data;
}


uint32_t
nxt_port_rpc_ex_stream(void *ex)
{
    nxt_port_rpc_reg_t  *reg;

    reg = nxt_pointer_to(ex, -sizeof(nxt_port_rpc_reg_t));

    nxt_assert(reg->data == ex);

    return reg->stream;
}


void
nxt_port_rpc_ex_set_peer(nxt_task_t *task, nxt_port_t *port,
    void *ex, nxt_pid_t peer)
{
    nxt_int_t           ret;
    nxt_queue_link_t    *peer_link;
    nxt_port_rpc_reg_t  *reg;
    nxt_lvlhsh_query_t  lhq;

    reg = nxt_pointer_to(ex, -sizeof(nxt_port_rpc_reg_t));

    nxt_assert(reg->data == ex);

    if (nxt_slow_path(peer == reg->peer)) {
        return;
    }

    if (reg->peer != -1) {
        nxt_port_rpc_remove_from_peers(task, port, reg);

        reg->peer = -1;
    }

    if (peer == -1) {
        return;
    }

    reg->peer = peer;

    nxt_port_rpc_lhq_peer(&lhq, &peer);
    lhq.replace = 0;
    lhq.value = &reg->link;
    lhq.pool = port->mem_pool;

    ret = nxt_lvlhsh_insert(&port->rpc_peers, &lhq);

    switch (ret) {

    case NXT_OK:
        reg->link_first = 1;
        nxt_queue_self(&reg->link);

        nxt_debug(task, "rpc: stream #%uD assigned uniq pid %PI (%p)",
                  reg->stream, reg->peer, reg->link.next);
        break;

    case NXT_DECLINED:
        reg->link_first = 0;
        peer_link = lhq.value;
        nxt_queue_insert_after(peer_link, &reg->link);

        nxt_debug(task, "rpc: stream #%uD assigned duplicate pid %PI (%p)",
                  reg->stream, reg->peer, reg->link.next);
        break;

    default:
        nxt_log_error(NXT_LOG_ERR, task->log, "rpc: failed to add "
                      "peer for stream #%uD (%d)", reg->stream, ret);

        reg->peer = -1;
        break;
    }

}


static void
nxt_port_rpc_remove_from_peers(nxt_task_t *task, nxt_port_t *port,
    nxt_port_rpc_reg_t *reg)
{
    uint32_t            stream;
    nxt_int_t           ret;
    nxt_lvlhsh_query_t  lhq;
    nxt_port_rpc_reg_t  *r;

    stream = reg->stream;

    if (reg->link_first != 0) {
        nxt_port_rpc_lhq_peer(&lhq, &reg->peer);
        lhq.pool = port->mem_pool;

        if (reg->link.next == &reg->link) {
            nxt_assert(reg->link.prev == &reg->link);

            nxt_debug(task, "rpc: stream #%uD remove first and last pid %PI "
                      "registration (%p)", stream, reg->peer, reg->link.next);

            ret = nxt_lvlhsh_delete(&port->rpc_peers, &lhq);

        } else {
            nxt_debug(task, "rpc: stream #%uD remove first pid %PI "
                      "registration (%p)", stream, reg->peer, reg->link.next);

            lhq.replace = 1;
            lhq.value = reg->link.next;

            r = nxt_queue_link_data(reg->link.next, nxt_port_rpc_reg_t, link);
            r->link_first = 1;

            nxt_queue_remove(&reg->link);

            ret = nxt_lvlhsh_insert(&port->rpc_peers, &lhq);
        }

    } else {
        nxt_debug(task, "rpc: stream #%uD remove pid %PI "
                  "registration (%p)", stream, reg->peer, reg->link.next);

        nxt_queue_remove(&reg->link);
        ret = NXT_OK;
    }

    if (nxt_slow_path(ret != NXT_OK)) {
        nxt_log_error(NXT_LOG_ERR, task->log, "rpc: stream #%uD failed"
                      " to delete peer %PI (%d)", stream, reg->peer, ret);
    }
}


void
nxt_port_rpc_handler(nxt_task_t *task, nxt_port_recv_msg_t *msg)
{
    uint8_t              last;
    uint32_t             stream;
    nxt_int_t            ret;
    nxt_port_t           *port;
    nxt_port_rpc_reg_t   *reg;
    nxt_lvlhsh_query_t   lhq;
    nxt_port_msg_type_t  type;

    stream = msg->port_msg.stream;
    port = msg->port;
    last = msg->port_msg.last;
    type = msg->port_msg.type;

    /*
     * The request goes on after a REQ_HEADERS_ACK, and it uses the data of
     * the registration.  So this message never ends the registration.
     */
    if (type == _NXT_PORT_MSG_REQ_HEADERS_ACK) {
        last = 0;
    }

    nxt_port_rpc_lhq_stream(&lhq, &stream);
    lhq.pool = port->mem_pool;

    if (last != 0) {
        ret = nxt_lvlhsh_delete(&port->rpc_streams, &lhq);

    } else {
        ret = nxt_lvlhsh_find(&port->rpc_streams, &lhq);
    }

    if (ret != NXT_OK) {
        nxt_debug(task, "rpc: stream #%uD no handler found", stream);

        /*
         * No handler ran, so nothing can have taken the descriptors this
         * message arrived with.  The dispatcher would close them anyway;
         * doing it here keeps the reject path self-evidently safe, since
         * the stream number is a value off the wire and any peer can name
         * one that was never registered.
         */
        nxt_port_recv_msg_close_fds(msg);

        return;
    }

    nxt_debug(task, "rpc: stream #%uD %shandler, type %d", stream,
                    (last ? "last " : ""), type);

    reg = lhq.value;

    if (type == _NXT_PORT_MSG_RPC_ERROR) {
        reg->error_handler(task, msg, reg->data);

    } else {
        reg->ready_handler(task, msg, reg->data);
    }

    if (last == 0) {
        return;
    }

    if (reg->peer != -1) {
        nxt_port_rpc_remove_from_peers(task, port, reg);
    }

    nxt_debug(task, "rpc: stream #%uD free registration", stream);

    nxt_mp_free(port->mem_pool, reg);

    nxt_port_use(task, port, -1);
}


void
nxt_port_rpc_remove_peer(nxt_task_t *task, nxt_port_t *port, nxt_pid_t peer)
{
    uint8_t              last;
    uint32_t             stream;
    nxt_int_t            ret;
    nxt_buf_t            buf;
    nxt_queue_link_t     *peer_link, *next_link;
    nxt_port_rpc_reg_t   *reg;
    nxt_lvlhsh_query_t   lhq;
    nxt_port_recv_msg_t  msg;

    nxt_port_rpc_lhq_peer(&lhq, &peer);
    lhq.pool = port->mem_pool;

    ret = nxt_lvlhsh_delete(&port->rpc_peers, &lhq);

    if (nxt_slow_path(ret != NXT_OK)) {
        nxt_debug(task, "rpc: no reg found for peer %PI", peer);

        return;
    }

    nxt_memzero(&msg, sizeof(msg));
    nxt_memzero(&buf, sizeof(buf));

    msg.fd[0] = -1;
    msg.fd[1] = -1;
    msg.buf = &buf;
    msg.port = port;
    msg.u.removed_pid = peer;
    msg.port_msg.pid = nxt_pid;
    msg.port_msg.type = _NXT_PORT_MSG_REMOVE_PID;

    peer_link = lhq.value;
    last = 0;

    while (last == 0) {

        reg = nxt_queue_link_data(peer_link, nxt_port_rpc_reg_t, link);

        nxt_assert(reg->peer == peer);

        stream = reg->stream;

        nxt_debug(task, "rpc: stream #%uD trigger error", stream);

        msg.port_msg.stream = stream;
        msg.port_msg.last = 1;

        if (peer_link == peer_link->next) {
            nxt_assert(peer_link->prev == peer_link);

            last = 1;

        } else {
            nxt_assert(peer_link->next->prev == peer_link);
            nxt_assert(peer_link->prev->next == peer_link);

            next_link = peer_link->next;
            nxt_queue_remove(peer_link);

            peer_link = next_link;
        }

        reg->peer = -1;

        reg->error_handler(task, &msg, reg->data);

        /* Reset 'last' flag to preserve rpc handler. */
        if (msg.port_msg.last == 0) {
            continue;
        }

        nxt_port_rpc_lhq_stream(&lhq, &stream);
        lhq.pool = port->mem_pool;

        ret = nxt_lvlhsh_delete(&port->rpc_streams, &lhq);

        if (nxt_slow_path(ret != NXT_OK)) {
            nxt_log_error(NXT_LOG_ERR, task->log,
                          "rpc: stream #%uD failed to delete handler", stream);

            return;
        }

        nxt_mp_free(port->mem_pool, reg);

        nxt_port_use(task, port, -1);
    }
}


void
nxt_port_rpc_cancel(nxt_task_t *task, nxt_port_t *port, uint32_t stream)
{
    nxt_int_t           ret;
    nxt_port_rpc_reg_t  *reg;
    nxt_lvlhsh_query_t  lhq;

    nxt_port_rpc_lhq_stream(&lhq, &stream);
    lhq.pool = port->mem_pool;

    ret = nxt_lvlhsh_delete(&port->rpc_streams, &lhq);

    if (ret != NXT_OK) {
        nxt_debug(task, "rpc: stream #%uD no handler found", stream);

        return;
    }

    reg = lhq.value;

    if (reg->peer != -1) {
        nxt_port_rpc_remove_from_peers(task, port, reg);
    }

    nxt_debug(task, "rpc: stream #%uD cancel registration", stream);

    nxt_mp_free(port->mem_pool, reg);

    nxt_port_use(task, port, -1);
}

static nxt_buf_t  nxt_port_close_dummy_buf;


static void
nxt_port_rpc_error_msg(nxt_task_t *task, nxt_port_t *port, uint32_t stream)
{
    nxt_port_recv_msg_t  msg;

    /* A handler can read any field: the reply port, too. */
    nxt_memzero(&msg, sizeof(nxt_port_recv_msg_t));

    msg.fd[0] = -1;
    msg.fd[1] = -1;
    msg.buf = &nxt_port_close_dummy_buf;
    msg.port = port;
    msg.port_msg.stream = stream;
    msg.port_msg.pid = nxt_pid;
    msg.port_msg.type = _NXT_PORT_MSG_RPC_ERROR;
    msg.port_msg.last = 1;

    nxt_port_rpc_handler(task, &msg);
}


/*
 * Fail one registered RPC as though the peer had answered RPC_ERROR: the
 * registered error handler runs and the registration is retired, so a caller
 * that has decided the answer will never come reuses that handler's recovery
 * instead of duplicating it.
 *
 * Safe on a stream that is already gone -- nxt_port_rpc_handler() drops an
 * unknown stream with a debug line -- which is what makes it usable from a
 * deadline timer racing a real reply.
 */

void
nxt_port_rpc_error(nxt_task_t *task, nxt_port_t *port, uint32_t stream)
{
    nxt_debug(task, "rpc: stream #%uD fail registration", stream);

    nxt_port_rpc_error_msg(task, port, stream);
}


void
nxt_port_rpc_close(nxt_task_t *task, nxt_port_t *port)
{
    nxt_port_rpc_reg_t  *reg;

    for ( ;; ) {
        reg = nxt_lvlhsh_peek(&port->rpc_streams, &lvlhsh_rpc_reg_proto);
        if (reg == NULL) {
            return;
        }

        nxt_port_rpc_error_msg(task, port, reg->stream);
    }
}
