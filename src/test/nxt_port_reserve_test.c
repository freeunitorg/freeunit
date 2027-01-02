
/*
 * Copyright (C) FreeUnit contributors.
 */

/*
 * An RPC answer is queued even if there is no memory for the message
 * (nxt_port_msg_reserve() in src/nxt_port_socket.c).  Only an answer without
 * a buffer and a descriptor is, and the number of such messages is limited.
 */

#include <nxt_main.h>
#include <nxt_port.h>
#include <nxt_event_engine.h>
#include <nxt_router.h>
#include <nxt_runtime.h>
#include "nxt_tests.h"


/* More than NXT_PORT_RESERVED_MSGS. */
#define NXT_PORT_RESERVE_TEST_MAX  100

/* NXT_PORT_RESERVED_MSGS in src/nxt_port_socket.c. */
#define NXT_PORT_RESERVE_TEST_MSGS  16


static nxt_int_t
nxt_port_reserve_test_write(nxt_task_t *task, nxt_port_t *port,
    nxt_uint_t type, uint32_t stream, nxt_fd_t fd, nxt_buf_t *b)
{
    nxt_int_t  ret;

    nxt_port_test_msg_alloc_failures(1);

    ret = nxt_port_socket_write(task, port, type, fd, stream, 0, b);

    nxt_port_test_msg_alloc_failures(0);

    return ret;
}


static nxt_port_id_t  nxt_port_reserve_test_reply_port;


static void
nxt_port_reserve_test_signal(nxt_event_engine_t *engine, nxt_uint_t signo)
{
}


static void
nxt_port_reserve_test_marker(nxt_task_t *task, void *obj, void *data)
{
}


static void
nxt_port_reserve_test_rpc_error(nxt_task_t *task, nxt_port_recv_msg_t *msg,
    void *data)
{
    nxt_port_reserve_test_reply_port = msg->port_msg.reply_port;
}


/* Queues errors until one is refused, and returns their number. */

static nxt_uint_t
nxt_port_reserve_test_fill(nxt_task_t *task, nxt_port_t *port)
{
    nxt_uint_t           n;
    nxt_queue_link_t     *link;
    nxt_port_send_msg_t  *msg;

    for (n = 0; n < NXT_PORT_RESERVE_TEST_MAX; n++) {
        if (nxt_port_reserve_test_write(task, port, NXT_PORT_MSG_RPC_ERROR,
                                        n + 1, -1, NULL)
            != NXT_OK)
        {
            break;
        }

        link = nxt_queue_last(&port->messages);
        msg = nxt_queue_link_data(link, nxt_port_send_msg_t, link);

        if (msg->port_msg.type != _NXT_PORT_MSG_RPC_ERROR
            || msg->port_msg.stream != n + 1
            || port->use_count != n + 2)
        {
            return 0;
        }
    }

    return n;
}


static void
nxt_port_reserve_test_drain(nxt_event_engine_t *engine)
{
    void                *obj, *data;
    nxt_task_t          *task;
    nxt_work_handler_t  handler;

    while (engine->fast_work_queue.head != NULL) {
        handler = nxt_work_queue_pop(&engine->fast_work_queue, &task, &obj,
                                     &data);
        handler(task, obj, data);
    }
}


/*
 * A port can be closed by a thread of another engine.  The port must stay
 * until its own engine has come to the work that close gives it.
 */

static nxt_int_t
nxt_port_reserve_test_foreign(nxt_task_t *task, nxt_port_t *port,
    nxt_event_engine_t *engine)
{
    nxt_int_t           ret;
    nxt_thread_t        *thr;
    nxt_event_engine_t  other;

    thr = task->thread;

    nxt_memzero(&other, sizeof(nxt_event_engine_t));
    nxt_work_queue_cache_create(&other.work_queue_cache, 1024);
    other.fast_work_queue.cache = &other.work_queue_cache;
    nxt_work_queue_name(&other.fast_work_queue, "fast");
    other.task.thread = thr;
    other.task.log = task->log;
    other.event.signal = nxt_port_reserve_test_signal;

    port->engine = &other;
    port->socket.write = NXT_EVENT_LEVEL;

    nxt_port_close(task, port);

    port->socket.write = NXT_EVENT_INACTIVE;

    nxt_locked_work_queue_move(thr, &other.locked_work_queue,
                               &other.fast_work_queue);

    ret = (port->use_count == 2 && other.fast_work_queue.head != NULL)
          ? NXT_OK : NXT_ERROR;

    thr->engine = &other;
    nxt_port_reserve_test_drain(&other);
    thr->engine = engine;

    port->engine = engine;

    nxt_work_queue_cache_destroy(&other.work_queue_cache);

    return (port->use_count == 1) ? ret : NXT_ERROR;
}


/*
 * An error of main about a listening socket.  Without a message the router
 * asks main to remove the file of the socket, except if the reply port says
 * that there is none.
 */

static nxt_int_t
nxt_port_reserve_test_listener(nxt_task_t *task, nxt_port_t *main_port,
    nxt_event_engine_t *engine)
{
    nxt_int_t            ret;
    nxt_mp_t             *mp;
    nxt_port_id_t        reply_port;
    nxt_runtime_t        rt, *saved_rt;
    nxt_sockaddr_t       *sa;
    nxt_port_recv_msg_t  msg;

    static const char  path[] = "/tmp/nxt_port_reserve_test.sock";

    mp = nxt_mp_create(1024, 128, 256, 32);
    if (nxt_slow_path(mp == NULL)) {
        return NXT_ERROR;
    }

    ret = NXT_ERROR;

    sa = nxt_sockaddr_alloc(mp, sizeof(struct sockaddr_un), 0);
    if (nxt_slow_path(sa == NULL)) {
        nxt_mp_destroy(mp);
        return NXT_ERROR;
    }

    sa->u.sockaddr_un.sun_family = AF_UNIX;
    nxt_memcpy(sa->u.sockaddr_un.sun_path, path, sizeof(path));

    nxt_memzero(&rt, sizeof(nxt_runtime_t));
    rt.port_by_type[NXT_PROCESS_MAIN] = main_port;

    saved_rt = task->thread->runtime;
    task->thread->runtime = &rt;
    engine->mem_pool = mp;

    for (reply_port = 0; reply_port < 2; reply_port++) {
        nxt_memzero(&msg, sizeof(nxt_port_recv_msg_t));
        msg.port_msg.reply_port = reply_port;

        nxt_router_test_listen_socket_lost(task, &msg, sa);

        if (nxt_queue_is_empty(&main_port->messages) != (reply_port == 1)) {
            goto done;
        }

        nxt_port_test_run_error_handler(task, main_port);
    }

    /* With a message there is no socket, whatever the reply port is. */

    nxt_memzero(&msg, sizeof(nxt_port_recv_msg_t));
    msg.size = 1;

    nxt_router_test_listen_socket_lost(task, &msg, sa);

    if (!nxt_queue_is_empty(&main_port->messages)) {
        goto done;
    }

    ret = NXT_OK;

done:

    nxt_port_test_run_error_handler(task, main_port);

    nxt_port_reserve_test_drain(engine);
    task->thread->runtime = saved_rt;
    engine->mem_pool = NULL;

    nxt_mp_destroy(mp);

    return ret;
}


nxt_int_t
nxt_port_reserve_test(nxt_thread_t *thr)
{
    void                 *obj, *data;
    nxt_buf_t            buf;
    nxt_int_t            ret;
    nxt_uint_t           n;
    nxt_port_t           *port;
    nxt_task_t           *task, *work_task;
    nxt_work_handler_t   handler;
    nxt_event_engine_t   engine, *saved_engine;
    nxt_port_send_msg_t  *msg;

    nxt_thread_time_update(thr);
    nxt_log_error(NXT_LOG_NOTICE, thr->log, "port reserve test started");

    task = thr->task;
    task->thread = thr;

    nxt_memzero(&engine, sizeof(nxt_event_engine_t));
    nxt_work_queue_cache_create(&engine.work_queue_cache, 1024);
    engine.fast_work_queue.cache = &engine.work_queue_cache;
    nxt_work_queue_name(&engine.fast_work_queue, "fast");
    engine.task.thread = thr;
    engine.task.log = task->log;

    saved_engine = thr->engine;
    thr->engine = &engine;

    ret = NXT_ERROR;

    port = nxt_port_new(task, 0, nxt_pid, NXT_PROCESS_ROUTER);
    if (nxt_slow_path(port == NULL)) {
        goto done;
    }

    /*
     * The socket is not ready, so every message is queued and the descriptor
     * is not written to.  A port without one is closed.
     */

    port->pair[0] = -1;
    port->pair[1] = dup(0);
    port->socket.fd = -1;

    if (port->pair[1] == -1) {
        goto done;
    }

    nxt_memzero(&buf, sizeof(nxt_buf_t));

    if (nxt_port_reserve_test_write(task, port, NXT_PORT_MSG_REMOVE_PID, 1,
                                    -1, NULL) != NXT_ERROR
        || nxt_port_reserve_test_write(task, port, NXT_PORT_MSG_RPC_ERROR,
                                       1, -1, &buf) != NXT_ERROR
        || nxt_port_reserve_test_write(task, port, NXT_PORT_MSG_RPC_ERROR,
                                       1, 0, NULL) != NXT_ERROR
        || !nxt_queue_is_empty(&port->messages))
    {
        nxt_log_alert(thr->log, "port reserve test: a message that is not a "
                      "bare answer was queued without memory");
        goto done;
    }

    if (nxt_port_reserve_test_write(task, port, NXT_PORT_MSG_RPC_READY_LAST,
                                    1, -1, NULL) != NXT_OK)
    {
        nxt_log_alert(thr->log, "port reserve test: an answer was not queued "
                      "without memory");
        goto done;
    }

    msg = nxt_queue_link_data(nxt_queue_first(&port->messages),
                              nxt_port_send_msg_t, link);

    if (msg->port_msg.type != _NXT_PORT_MSG_RPC_READY
        || msg->port_msg.stream != 1 || msg->port_msg.last != 1)
    {
        nxt_log_alert(thr->log, "port reserve test: a wrong answer was queued");
        goto done;
    }

    nxt_port_test_run_error_handler(task, port);

    n = nxt_port_reserve_test_fill(task, port);

    if (n != NXT_PORT_RESERVE_TEST_MSGS) {
        nxt_log_alert(thr->log, "port reserve test: %ui errors were queued "
                      "without memory", n);
        goto done;
    }

    /* The messages are released, and all can be used again. */

    nxt_port_test_run_error_handler(task, port);

    if (!nxt_queue_is_empty(&port->messages) || port->use_count != 1
        || nxt_port_reserve_test_fill(task, port) != n)
    {
        nxt_log_alert(thr->log, "port reserve test: the errors were not "
                      "released");
        goto done;
    }

    /* The same when the port is closed. */

    nxt_port_close(task, port);

    if (!nxt_queue_is_empty(&port->messages) || port->use_count != 1) {
        nxt_log_alert(thr->log, "port reserve test: a closed port kept the "
                      "errors");
        goto done;
    }

    /* A closed port takes no static message: it would keep it. */

    if (nxt_port_reserve_test_fill(task, port) != 0) {
        nxt_log_alert(thr->log, "port reserve test: a closed port took a "
                      "static message");
        goto done;
    }

    port->pair[1] = dup(0);

    if (port->pair[1] == -1 || nxt_port_reserve_test_fill(task, port) != n) {
        nxt_log_alert(thr->log, "port reserve test: a closed port did not "
                      "give the static messages back");
        goto done;
    }

    nxt_port_test_run_error_handler(task, port);

    /*
     * The write handler can already be in the work queue when a port is
     * closed.  The port must not be released before it has run.
     */

    port->engine = &engine;
    port->socket.write = NXT_EVENT_LEVEL;

    /* Stands for the write handler, which the engine has queued. */

    nxt_work_queue_add(&engine.fast_work_queue, nxt_port_reserve_test_marker,
                       &engine.task, NULL, NULL);

    nxt_port_close(task, port);

    port->socket.write = NXT_EVENT_INACTIVE;

    if (port->use_count != 2 || engine.fast_work_queue.head == NULL) {
        nxt_log_alert(thr->log, "port reserve test: a closed port does not "
                      "wait for its write handler");
        goto done;
    }

    handler = nxt_work_queue_pop(&engine.fast_work_queue, &work_task, &obj,
                                 &data);
    if (handler != nxt_port_reserve_test_marker
        || engine.fast_work_queue.head == NULL)
    {
        nxt_log_alert(thr->log, "port reserve test: a port is released before "
                      "its write handler has run");
        goto done;
    }

    handler = nxt_work_queue_pop(&engine.fast_work_queue, &work_task, &obj,
                                 &data);
    handler(work_task, obj, data);

    if (port->use_count != 1) {
        nxt_log_alert(thr->log, "port reserve test: a closed port was not "
                      "released");
        goto done;
    }

    /* The same when the descriptor was closed before. */

    port->socket.write = NXT_EVENT_LEVEL;

    nxt_port_close(task, port);

    port->socket.write = NXT_EVENT_INACTIVE;

    if (port->use_count != 2 || engine.fast_work_queue.head == NULL) {
        nxt_log_alert(thr->log, "port reserve test: a port without a "
                      "descriptor does not wait for its write handler");
        goto done;
    }

    handler = nxt_work_queue_pop(&engine.fast_work_queue, &work_task, &obj,
                                 &data);
    handler(work_task, obj, data);

    if (nxt_port_reserve_test_foreign(task, port, &engine) != NXT_OK) {
        nxt_log_alert(thr->log, "port reserve test: a port closed from another "
                      "engine does not wait for its own");
        goto done;
    }

    /*
     * A handler that nxt_port_rpc_close() calls gets no message from a
     * process.  It must not read what is left on the stack.
     */

    /* A port that reads answers has its read end. */

    port->pair[0] = dup(0);

    if (port->pair[0] == -1) {
        goto done;
    }

    if (nxt_port_rpc_register_handler(task, port, NULL,
                                      nxt_port_reserve_test_rpc_error,
                                      nxt_pid, NULL)
        == 0)
    {
        goto done;
    }

    nxt_port_reserve_test_reply_port = 1;

    nxt_port_rpc_close(task, port);

    nxt_fd_close(port->pair[0]);
    port->pair[0] = -1;

    if (nxt_port_reserve_test_reply_port != 0) {
        nxt_log_alert(thr->log, "port reserve test: a closed port gave a "
                      "reply port");
        goto done;
    }

    if (nxt_port_reserve_test_listener(task, port, &engine) != NXT_OK) {
        nxt_log_alert(thr->log, "port reserve test: a wrong decision about "
                      "the file of a listening socket");
        goto done;
    }

    /*
     * The static messages can hold the last references to a closed port.  The
     * port is released with them, so close must not read it after that.
     */

    port->engine = NULL;
    port->pair[1] = dup(0);

    if (port->pair[1] == -1
        || nxt_port_reserve_test_write(task, port, NXT_PORT_MSG_RPC_ERROR, 1,
                                       -1, NULL) != NXT_OK)
    {
        nxt_log_alert(thr->log, "port reserve test: an answer was not queued "
                      "without memory");
        goto done;
    }

    nxt_port_use(task, port, -1);
    nxt_port_close(task, port);
    port = NULL;

    nxt_log_error(NXT_LOG_NOTICE, thr->log, "port reserve test passed");

    ret = NXT_OK;

done:

    if (port != NULL) {
        nxt_port_reserve_test_drain(&engine);

        /* No work queue runs any more, so close must not give it one. */
        port->engine = NULL;

        nxt_port_test_run_error_handler(task, port);
        nxt_port_close(task, port);
        nxt_port_use(task, port, -1);
    }

    thr->engine = saved_engine;

    nxt_work_queue_cache_destroy(&engine.work_queue_cache);

    return ret;
}
