
/*
 * Copyright (C) FreeUnit contributors.
 */

/*
 * A port whose socket is in blocking mode: the processes that hold a socket
 * share O_NONBLOCK, and libunit clears it.
 *
 *   - a message for a full socket waits on the port, the send does not;
 *   - nxt_port_socket_flush() waits for the peer and sends the message, in
 *     order and once;
 *   - nxt_port_socket_flush() ends with an error if the peer is gone;
 *   - a forked child does not send what waits in its parent, and what it
 *     sends itself leaves when the peer reads.
 *
 * Each case runs in a child with a time limit, which ends a send that waits.
 */

#include <nxt_main.h>
#include <nxt_port.h>
#include <nxt_runtime.h>
#include <nxt_event_engine.h>
#include "nxt_tests.h"


#define NXT_PORT_BLOCKING_TEST_LIMIT  10  /* seconds */


static void
nxt_port_blocking_test_run(nxt_event_engine_t *engine)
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


/* Fills the socket until a message waits.  Its stream goes to "last". */

static nxt_port_t *
nxt_port_blocking_test_full(void *data, nxt_fd_t *peer, uint32_t *last)
{
    uint32_t            n;
    nxt_task_t          *task;
    nxt_port_t          *port;
    nxt_thread_t        *thr;
    nxt_event_engine_t  *engine;

    (void) signal(SIGPIPE, SIG_IGN);
    (void) alarm(NXT_PORT_BLOCKING_TEST_LIMIT);

    thr = nxt_thread();
    task = thr->task;
    task->thread = thr;
    thr->runtime = data;

    engine = nxt_event_engine_create(task, &nxt_poll_engine, NULL, 0, 0);
    if (engine == NULL) {
        return NULL;
    }

    thr->engine = engine;

    port = nxt_port_new(task, 1, nxt_pid + 55, NXT_PROCESS_PROTOTYPE);
    if (port == NULL || nxt_port_socket_init(task, port, 0) != NXT_OK) {
        return NULL;
    }

    nxt_port_write_enable(task, port);

    *peer = port->pair[0];
    port->pair[0] = -1;

    /* As nxt_unit_init() does. */

    if (nxt_fd_blocking(task, port->pair[1]) != NXT_OK) {
        return NULL;
    }

    for (n = 1; n < 100000; n++) {
        if (nxt_port_socket_write(task, port, NXT_PORT_MSG_PROCESS_CREATED,
                                  -1, n, 0, NULL)
            != NXT_OK)
        {
            return NULL;
        }

        if (!nxt_queue_is_empty(&port->messages)) {
            *last = n;
            return port;
        }
    }

    return NULL;
}


static int
nxt_port_blocking_test_send(void *data)
{
    uint32_t  last;
    nxt_fd_t  peer;

    return (nxt_port_blocking_test_full(data, &peer, &last) != NULL) ? 0 : 2;
}


/* The peer: it is busy first, and then it reads all messages. */

static int
nxt_port_blocking_test_read(nxt_task_t *task, nxt_fd_t peer, uint32_t last)
{
    ssize_t         n;
    uint32_t        stream;
    nxt_port_msg_t  msg;

    (void) alarm(NXT_PORT_BLOCKING_TEST_LIMIT);

    if (nxt_fd_blocking(task, peer) != NXT_OK) {
        return 1;
    }

    nxt_nanosleep(100 * 1000000);

    for (stream = 1; stream <= last; stream++) {
        n = recv(peer, &msg, sizeof(nxt_port_msg_t), 0);

        if (n != (ssize_t) sizeof(nxt_port_msg_t) || msg.stream != stream) {
            return 1;
        }
    }

    return (recv(peer, &msg, sizeof(nxt_port_msg_t), MSG_DONTWAIT) > 0);
}


static int
nxt_port_blocking_test_flush(void *data)
{
    int         status;
    pid_t       pid;
    uint32_t    last;
    nxt_fd_t    peer;
    nxt_task_t  *task;
    nxt_port_t  *port;

    port = nxt_port_blocking_test_full(data, &peer, &last);
    if (port == NULL) {
        return 2;
    }

    task = (nxt_thread())->task;

    pid = fork();

    if (pid == 0) {
        _exit(nxt_port_blocking_test_read(task, peer, last));
    }

    if (pid == -1) {
        return 3;
    }

    if (nxt_port_socket_flush(task, port) != NXT_OK) {
        return 4;
    }

    if (!nxt_queue_is_empty(&port->messages)) {
        return 5;
    }

    if (waitpid(pid, &status, 0) != pid || status != 0) {
        return 6;
    }

    /* Nothing waits: it returns at once. */

    return (nxt_port_socket_flush(task, port) == NXT_OK) ? 0 : 7;
}


static int
nxt_port_blocking_test_gone(void *data)
{
    uint32_t    last;
    nxt_fd_t    peer;
    nxt_port_t  *port;

    port = nxt_port_blocking_test_full(data, &peer, &last);
    if (port == NULL) {
        return 2;
    }

    nxt_fd_close(peer);

    return (nxt_port_socket_flush((nxt_thread())->task, port) == NXT_ERROR)
           ? 0 : 3;
}


/* A child of the process that has the port, as nxt_process_create() does. */

static int
nxt_port_blocking_test_fork_child(nxt_task_t *task, nxt_port_t *port,
    uint32_t stream)
{
    nxt_uint_t          i;
    nxt_event_engine_t  *engine;

    (void) alarm(NXT_PORT_BLOCKING_TEST_LIMIT);

    engine = task->thread->engine;
    engine->inherited = 1;

    /* As in a child that was forked while its parent read the port. */
    port->socket.read_ready = 1;

    nxt_port_child_reset(task, port);

    if (port->socket.read_ready) {
        return 1;
    }

    if (!nxt_queue_is_empty(&port->messages)
        || nxt_event_engine_change(engine, &nxt_poll_engine, 0) != NXT_OK)
    {
        return 1;
    }

    /* The socket is still full, so the message waits for the event. */

    if (nxt_port_socket_write(task, port, NXT_PORT_MSG_PROCESS_CREATED, -1,
                              stream, 0, NULL)
        != NXT_OK
        || nxt_queue_is_empty(&port->messages))
    {
        return 2;
    }

    for (i = 0; i < 1000 && !nxt_queue_is_empty(&port->messages); i++) {
        (void) nxt_timer_find(engine);

        engine->event.poll(engine, 10);

        nxt_thread_time_update(task->thread);
        nxt_timer_expire(engine,
                         nxt_thread_monotonic_time(task->thread) / 1000000);

        nxt_port_blocking_test_run(engine);
    }

    return nxt_queue_is_empty(&port->messages) ? 0 : 3;
}


static int
nxt_port_blocking_test_fork(void *data)
{
    int             status;
    pid_t           pid;
    ssize_t         n;
    uint32_t        last, stream;
    nxt_fd_t        peer;
    nxt_task_t      *task;
    nxt_port_t      *port;
    nxt_port_msg_t  msg;

    port = nxt_port_blocking_test_full(data, &peer, &last);
    if (port == NULL) {
        return 2;
    }

    task = (nxt_thread())->task;

    /* The poll arms the write event in the set of the parent. */

    task->thread->engine->event.poll(task->thread->engine, 0);

    pid = fork();

    if (pid == 0) {
        _exit(nxt_port_blocking_test_fork_child(task, port, last + 1));
    }

    if (pid == -1 || nxt_fd_blocking(task, peer) != NXT_OK) {
        return 3;
    }

    /* If the child ends early, the read ends too. */

    nxt_fd_close(port->pair[1]);

    nxt_nanosleep(100 * 1000000);

    /* The parent does not run, so its last message stays with it. */

    for (stream = 1; stream <= last; stream++) {
        n = recv(peer, &msg, sizeof(nxt_port_msg_t), 0);

        if (n != (ssize_t) sizeof(nxt_port_msg_t)
            || msg.stream != ((stream < last) ? stream : last + 1))
        {
            return 4;
        }
    }

    if (waitpid(pid, &status, 0) != pid || status != 0) {
        return 5;
    }

    n = recv(peer, &msg, sizeof(nxt_port_msg_t), MSG_DONTWAIT);

    return (n > 0) ? 6 : 0;
}


nxt_int_t
nxt_port_blocking_test(nxt_thread_t *thr)
{
    int            rc;
    nxt_mp_t       *mp;
    nxt_runtime_t  *rt;

    thr->task->thread = thr;

    mp = nxt_mp_create(1024, 128, 256, 32);
    if (nxt_slow_path(mp == NULL)) {
        return NXT_ERROR;
    }

    rt = nxt_mp_zalloc(mp, sizeof(nxt_runtime_t));
    if (nxt_slow_path(rt == NULL)) {
        nxt_mp_destroy(mp);
        return NXT_ERROR;
    }

    rt->mem_pool = mp;

    rc = nxt_test_in_child(thr, "port blocking send test",
                           nxt_port_blocking_test_send, rt);

    NXT_TEST_CHECK(thr->log, rc == 0, "port blocking send test failed at "
                   "step %d", rc);

    rc = nxt_test_in_child(thr, "port blocking flush test",
                           nxt_port_blocking_test_flush, rt);

    NXT_TEST_CHECK(thr->log, rc == 0, "port blocking flush test failed at "
                   "step %d", rc);

    rc = nxt_test_in_child(thr, "port blocking gone test",
                           nxt_port_blocking_test_gone, rt);

    NXT_TEST_CHECK(thr->log, rc == 0, "port blocking gone test failed at "
                   "step %d", rc);

    rc = nxt_test_in_child(thr, "port blocking fork test",
                           nxt_port_blocking_test_fork, rt);

    nxt_mp_destroy(mp);

    NXT_TEST_CHECK(thr->log, rc == 0, "port blocking fork test failed at "
                   "step %d", rc);

    nxt_log_error(NXT_LOG_NOTICE, thr->log, "port blocking test passed");

    return NXT_OK;
}
