/*
 * Copyright (C) F5, Inc.
 */

/*
 * Test of nxt_port_read_pending() (src/nxt_port_socket.c).
 *
 * The router calls it on each worker engine before it removes an exited
 * application process (nxt_router_remove_pid_handler()).  The function
 * handles the messages that the port already holds, and it does not wait for
 * the socket event.
 *
 * The cases:
 *
 *   - a message in the queue is handled;
 *   - a message in the socket, announced by a READ_SOCKET mark, is handled
 *     although the engine has not reported the socket event (read_ready is
 *     0);
 *   - a port that does not read is left alone;
 *   - a READ_SOCKET mark with no message in the socket stops the read.  The
 *     queue messages behind the mark stay in the queue until the socket
 *     message comes.  This is the limit of the function: it cannot read past
 *     the mark of another, live sender.
 */

#include <nxt_main.h>
#include <nxt_port.h>
#include <nxt_port_queue.h>
#include <nxt_runtime.h>
#include <nxt_socket_msg.h>
#include "nxt_tests.h"


static nxt_uint_t  nxt_port_read_pending_test_delivered;


static void
nxt_port_read_pending_test_quit_handler(nxt_task_t *task,
    nxt_port_recv_msg_t *msg)
{
    nxt_port_read_pending_test_delivered++;
}


static const nxt_port_handlers_t  nxt_port_read_pending_test_handlers = {
    .quit = nxt_port_read_pending_test_quit_handler,
};


static void
nxt_port_read_pending_test_enable_read_stub(nxt_event_engine_t *engine,
    nxt_fd_event_t *ev)
{
    /* The fixture engine polls nothing. */

    ev->read = NXT_EVENT_ACTIVE;
}


static nxt_int_t
nxt_port_read_pending_test_mark(nxt_thread_t *thr, nxt_port_queue_t *queue)
{
    int      notify;
    uint8_t  qmsg;

    qmsg = _NXT_PORT_MSG_READ_SOCKET;

    if (nxt_port_queue_send(queue, &qmsg, 1, &notify) != NXT_OK) {
        nxt_log_alert(thr->log, "port read pending test failed to queue a "
                      "read_socket mark");
        return NXT_ERROR;
    }

    return NXT_OK;
}


static nxt_int_t
nxt_port_read_pending_test_enqueue(nxt_thread_t *thr, nxt_port_queue_t *queue,
    nxt_port_msg_t *port_msg)
{
    int  notify;

    if (nxt_port_queue_send(queue, port_msg, sizeof(nxt_port_msg_t), &notify)
        != NXT_OK)
    {
        nxt_log_alert(thr->log, "port read pending test failed to enqueue a "
                      "queue message");
        return NXT_ERROR;
    }

    return NXT_OK;
}


static nxt_int_t
nxt_port_read_pending_test_send(nxt_thread_t *thr, nxt_socket_t fd,
    nxt_port_msg_t *port_msg)
{
    ssize_t       n;
    struct iovec  iov[1];

    iov[0].iov_base = port_msg;
    iov[0].iov_len = sizeof(nxt_port_msg_t);

    n = nxt_sendmsg(fd, iov, 1, NULL, 0);

    if (n != (ssize_t) sizeof(nxt_port_msg_t)) {
        nxt_log_alert(thr->log, "port read pending test sendmsg failed %E",
                      nxt_errno);
        return NXT_ERROR;
    }

    return NXT_OK;
}


/* A mark of libunit: the type and the pid of the sender. */

static nxt_int_t
nxt_port_read_pending_test_pid_mark(nxt_thread_t *thr, nxt_port_queue_t *queue,
    nxt_pid_t pid)
{
    int      notify;
    uint8_t  qmsg[1 + sizeof(nxt_pid_t)];

    qmsg[0] = _NXT_PORT_MSG_READ_SOCKET;
    nxt_memcpy(qmsg + 1, &pid, sizeof(nxt_pid_t));

    if (nxt_port_queue_send(queue, qmsg, sizeof(qmsg), &notify) != NXT_OK) {
        nxt_log_alert(thr->log, "port read pending test failed to queue a "
                      "mark with a pid");
        return NXT_ERROR;
    }

    return NXT_OK;
}


/* Lets the port timer expire, if it is armed, and runs its handler. */

static void
nxt_port_read_pending_test_expire(nxt_thread_t *thr)
{
    void                *obj, *data;
    nxt_task_t          *task;
    nxt_event_engine_t  *engine;
    nxt_work_handler_t  handler;

    engine = thr->engine;

    (void) nxt_timer_find(engine);

    nxt_timer_expire(engine, engine->timers.now + 20000);

    while (engine->fast_work_queue.head != NULL) {
        handler = nxt_work_queue_pop(&engine->fast_work_queue, &task, &obj,
                                     &data);
        handler(thr->task, obj, data);
    }
}


/*
 * A sender has put its mark in the queue and REMOVE_PID comes for it before
 * its socket message.  The mark is given up only if the process is gone.
 */

static nxt_int_t
nxt_port_read_pending_test_orphan(nxt_thread_t *thr, nxt_task_t *task,
    nxt_port_t *port, nxt_port_queue_t *queue)
{
    int             fds[2], alive[2];
    char            c;
    nxt_pid_t       dying, gone, live;
    nxt_uint_t      i;
    nxt_port_msg_t  port_msg;

    nxt_memzero(&port_msg, sizeof(nxt_port_msg_t));
    port_msg.type = _NXT_PORT_MSG_QUIT;
    port_msg.last = 1;

    if (nxt_slow_path(pipe(alive) != 0)) {
        return NXT_ERROR;
    }

    live = fork();
    if (live == 0) {
        (void) close(alive[1]);
        (void) read(alive[0], &c, 1);
        _exit(0);
    }

    (void) close(alive[0]);

    if (nxt_slow_path(live == -1)) {
        (void) close(alive[1]);
        return NXT_ERROR;
    }

    gone = fork();
    if (gone == 0) {
        _exit(0);
    }

    if (nxt_slow_path(gone == -1 || waitpid(gone, NULL, 0) != gone)) {
        nxt_log_alert(thr->log, "port read pending test: no child %E",
                      nxt_errno);
        return NXT_ERROR;
    }

    /* The sender is alive: its mark stays, and its message pairs with it. */

    nxt_port_read_pending_test_delivered = 0;
    port->socket.read_ready = 0;
    port_msg.pid = live;

    if (nxt_slow_path(nxt_port_read_pending_test_pid_mark(thr, queue, live)
                      != NXT_OK))
    {
        return NXT_ERROR;
    }

    nxt_port_read_orphaned(task, port, live);

    if (nxt_port_read_pending_test_delivered != 0 || port->from_socket != 1) {
        nxt_log_alert(thr->log, "port read pending test: the mark of a live "
                      "process was not kept, from_socket is %d",
                      (int) port->from_socket);
        return NXT_ERROR;
    }

    if (nxt_slow_path(nxt_port_read_pending_test_send(thr, port->pair[1],
                                                      &port_msg)
                      != NXT_OK))
    {
        return NXT_ERROR;
    }

    nxt_port_read_pending(task, port);

    if (nxt_port_read_pending_test_delivered != 1 || port->from_socket != 0) {
        nxt_log_alert(thr->log, "port read pending test: the message of a "
                      "live process: %ui handled, from_socket %d",
                      nxt_port_read_pending_test_delivered,
                      (int) port->from_socket);
        return NXT_ERROR;
    }

    /* The sender is gone: the queue message behind its mark is handled. */

    nxt_port_read_pending_test_delivered = 0;
    port->socket.read_ready = 0;
    port_msg.pid = 0;

    if (nxt_slow_path(nxt_port_read_pending_test_pid_mark(thr, queue, gone)
                      != NXT_OK
                      || nxt_port_read_pending_test_enqueue(thr, queue,
                                                            &port_msg)
                         != NXT_OK))
    {
        return NXT_ERROR;
    }

    nxt_port_read_orphaned(task, port, gone);

    if (nxt_port_read_pending_test_delivered != 1 || port->from_socket != 0
        || nxt_atomic_load(&queue->nitems) != 0)
    {
        nxt_log_alert(thr->log, "port read pending test: the mark of a gone "
                      "process: %ui handled, from_socket %d, nitems %uD",
                      nxt_port_read_pending_test_delivered,
                      (int) port->from_socket,
                      (uint32_t) nxt_atomic_load(&queue->nitems));
        return NXT_ERROR;
    }

    /*
     * REMOVE_PID comes while the process still exists, and it goes later
     * without its message.  nitems is 0, so the next writer wakes the
     * reader, which then gives the mark up.
     */

    if (nxt_slow_path(pipe(fds) != 0)) {
        return NXT_ERROR;
    }

    dying = fork();
    if (dying == 0) {
        (void) close(fds[1]);
        (void) read(fds[0], &c, 1);
        _exit(0);
    }

    (void) close(fds[0]);

    nxt_port_read_pending_test_delivered = 0;
    port->socket.read_ready = 0;

    if (nxt_slow_path(dying == -1
                      || nxt_port_read_pending_test_pid_mark(thr, queue, dying)
                         != NXT_OK
                      || nxt_port_read_pending_test_enqueue(thr, queue,
                                                            &port_msg)
                         != NXT_OK))
    {
        (void) close(fds[1]);
        return NXT_ERROR;
    }

    nxt_port_read_orphaned(task, port, dying);

    (void) close(fds[1]);

    if (nxt_slow_path(waitpid(dying, NULL, 0) != dying)) {
        return NXT_ERROR;
    }

    if (nxt_port_read_pending_test_delivered != 0 || port->from_socket != 1
        || nxt_atomic_load(&queue->nitems) != 0)
    {
        nxt_log_alert(thr->log, "port read pending test: the mark of a dying "
                      "process: %ui handled, from_socket %d, nitems %uD",
                      nxt_port_read_pending_test_delivered,
                      (int) port->from_socket,
                      (uint32_t) nxt_atomic_load(&queue->nitems));
        return NXT_ERROR;
    }

    nxt_port_read_pending_test_expire(thr);

    if (nxt_port_read_pending_test_delivered != 1 || port->from_socket != 0) {
        nxt_log_alert(thr->log, "port read pending test: after the process "
                      "went, %ui handled, from_socket %d",
                      nxt_port_read_pending_test_delivered,
                      (int) port->from_socket);
        return NXT_ERROR;
    }

    /*
     * REMOVE_PID comes for an idle process.  Later it leaves a mark and dies
     * without its message, and nothing wakes the reader but the timer.
     */

    if (nxt_slow_path(pipe(fds) != 0)) {
        return NXT_ERROR;
    }

    dying = fork();
    if (dying == 0) {
        (void) close(fds[1]);
        (void) read(fds[0], &c, 1);
        _exit(0);
    }

    (void) close(fds[0]);

    nxt_port_read_pending_test_delivered = 0;
    port->socket.read_ready = 0;

    nxt_port_read_orphaned(task, port, dying);

    /* It still exists: the timer is armed again. */
    nxt_port_read_pending_test_expire(thr);

    if (nxt_slow_path(dying == -1
                      || nxt_port_read_pending_test_pid_mark(thr, queue, dying)
                         != NXT_OK
                      || nxt_port_read_pending_test_enqueue(thr, queue,
                                                            &port_msg)
                         != NXT_OK))
    {
        (void) close(fds[1]);
        return NXT_ERROR;
    }

    (void) close(fds[1]);

    if (nxt_slow_path(waitpid(dying, NULL, 0) != dying)) {
        return NXT_ERROR;
    }

    nxt_port_read_pending_test_expire(thr);

    if (nxt_port_read_pending_test_delivered != 1 || port->from_socket != 0) {
        nxt_log_alert(thr->log, "port read pending test: the mark left after "
                      "REMOVE_PID: %ui handled, from_socket %d",
                      nxt_port_read_pending_test_delivered,
                      (int) port->from_socket);
        return NXT_ERROR;
    }

    /* Once the processes are gone the timer stops. */

    (void) close(alive[1]);

    if (nxt_slow_path(waitpid(live, NULL, 0) != live)) {
        return NXT_ERROR;
    }

    nxt_port_read_pending_test_expire(thr);
    nxt_port_read_pending_test_expire(thr);

    (void) nxt_timer_find(thr->engine);

    if (!nxt_rbtree_is_empty(&thr->engine->timers.tree)
        || port->use_count != 1)
    {
        nxt_log_alert(thr->log, "port read pending test: the timer did not "
                      "stop, use_count %d", (int) port->use_count);
        return NXT_ERROR;
    }

    /*
     * The engine of the port ends with the timer armed: the port reference
     * of the timer is dropped.
     */

    if (nxt_slow_path(pipe(fds) != 0)) {
        return NXT_ERROR;
    }

    dying = fork();
    if (dying == 0) {
        (void) close(fds[1]);
        (void) read(fds[0], &c, 1);
        _exit(0);
    }

    (void) close(fds[0]);

    nxt_port_read_orphaned(task, port, dying);

    if (nxt_slow_path(dying == -1 || port->use_count != 2)) {
        nxt_log_alert(thr->log, "port read pending test: no timer for a live "
                      "process, use_count %d", (int) port->use_count);
        (void) close(fds[1]);
        return NXT_ERROR;
    }

    nxt_port_mark_unwatch(task, port);

    (void) close(fds[1]);

    if (nxt_slow_path(waitpid(dying, NULL, 0) != dying)) {
        return NXT_ERROR;
    }

    nxt_port_read_pending_test_expire(thr);

    if (port->use_count != 1) {
        nxt_log_alert(thr->log, "port read pending test: the reference of the "
                      "timer: use_count %d", (int) port->use_count);
        return NXT_ERROR;
    }

    /*
     * The table of senders has a limit.  With the table full of other pids,
     * the mark of a gone process is not counted, so it is not given up.
     */

    port_msg.pid = nxt_pid;
    nxt_port_read_pending_test_delivered = 0;
    port->socket.read_ready = 0;

    for (i = 0; i < 4096; i++) {
        if (nxt_slow_path(nxt_port_read_pending_test_pid_mark(thr, queue,
                                                        0x40000000 + i)
                          != NXT_OK))
        {
            return NXT_ERROR;
        }
    }

    if (nxt_slow_path(nxt_port_read_pending_test_pid_mark(thr, queue, gone)
                      != NXT_OK
                      || nxt_port_read_pending_test_enqueue(thr, queue,
                                                            &port_msg)
                         != NXT_OK))
    {
        return NXT_ERROR;
    }

    for (i = 0; i < 4096; i++) {
        if (nxt_slow_path(nxt_port_read_pending_test_send(thr, port->pair[1],
                                                          &port_msg)
                          != NXT_OK))
        {
            return NXT_ERROR;
        }

        nxt_port_read_pending(task, port);
    }

    nxt_port_read_orphaned(task, port, gone);

    if (nxt_port_read_pending_test_delivered != 4096
        || port->from_socket != 1)
    {
        nxt_log_alert(thr->log, "port read pending test: over the limit of "
                      "senders %ui handled, from_socket %d",
                      nxt_port_read_pending_test_delivered,
                      (int) port->from_socket);
        return NXT_ERROR;
    }

    if (nxt_slow_path(nxt_port_read_pending_test_send(thr, port->pair[1],
                                                      &port_msg)
                      != NXT_OK))
    {
        return NXT_ERROR;
    }

    nxt_port_read_pending(task, port);

    if (nxt_port_read_pending_test_delivered != 4098
        || port->from_socket != 0)
    {
        nxt_log_alert(thr->log, "port read pending test: the message of an "
                      "uncounted sender: %ui handled, from_socket %d",
                      nxt_port_read_pending_test_delivered,
                      (int) port->from_socket);
        return NXT_ERROR;
    }

    /* The exited slot left above is gone: its timer expires and stops. */

    nxt_port_read_pending_test_expire(thr);
    nxt_port_read_pending_test_expire(thr);

    if (port->use_count != 1) {
        nxt_log_alert(thr->log, "port read pending test: at the end "
                      "use_count is %d", (int) port->use_count);
        return NXT_ERROR;
    }

    return NXT_OK;
}


nxt_int_t
nxt_port_read_pending_test(nxt_thread_t *thr)
{
    nxt_mp_t            *mp;
    nxt_int_t           ret;
    nxt_port_t          *port;
    nxt_task_t          *task;
    nxt_runtime_t       *rt, *saved_rt;
    nxt_port_msg_t      port_msg;
    nxt_port_queue_t    *queue;
    nxt_event_engine_t  *engine, *saved_engine;

    nxt_thread_time_update(thr);

    task = thr->task;
    task->thread = thr;

    port = NULL;
    queue = MAP_FAILED;
    ret = NXT_ERROR;

    mp = nxt_mp_create(1024, 128, 256, 32);
    if (nxt_slow_path(mp == NULL)) {
        return NXT_ERROR;
    }

    rt = nxt_mp_zalloc(mp, sizeof(nxt_runtime_t));
    engine = nxt_mp_zalloc(mp, sizeof(nxt_event_engine_t));

    if (nxt_slow_path(rt == NULL || engine == NULL)) {
        nxt_mp_destroy(mp);
        return NXT_ERROR;
    }

    rt->mem_pool = mp;

    if (nxt_slow_path(nxt_thread_mutex_create(&rt->processes_mutex) != NXT_OK))
    {
        nxt_mp_destroy(mp);
        return NXT_ERROR;
    }

    saved_rt = thr->runtime;
    saved_engine = thr->engine;

    thr->runtime = rt;
    thr->engine = engine;

    engine->event.enable_read = nxt_port_read_pending_test_enable_read_stub;

    /* The port timer. */

    if (nxt_slow_path(nxt_timers_init(&engine->timers, 4) != NXT_OK)) {
        goto done;
    }

    nxt_work_queue_cache_create(&engine->work_queue_cache, 1024);
    engine->fast_work_queue.cache = &engine->work_queue_cache;
    engine->task.log = thr->log;

    port = nxt_port_new(task, 0, nxt_pid, NXT_PROCESS_APP);
    if (nxt_slow_path(port == NULL)) {
        goto done;
    }

    if (nxt_slow_path(socketpair(AF_UNIX, SOCK_DGRAM, 0, port->pair) != 0)) {
        nxt_log_alert(thr->log, "port read pending test: socketpair failed "
                      "%E", nxt_errno);
        goto done;
    }

    if (nxt_slow_path(nxt_socket_nonblocking(task, port->pair[0]) != NXT_OK
                      || nxt_socket_nonblocking(task, port->pair[1]) != NXT_OK))
    {
        goto done;
    }

    port->max_size = 1024;
    port->socket.task = task;

    queue = mmap(NULL, sizeof(nxt_port_queue_t), PROT_READ | PROT_WRITE,
                 MAP_SHARED | MAP_ANON, -1, 0);

    if (nxt_slow_path(queue == MAP_FAILED)) {
        nxt_log_alert(thr->log, "port read pending test failed to map a "
                      "queue");
        goto done;
    }

    nxt_port_queue_init(queue);

    port->queue = queue;

    nxt_memzero(&port_msg, sizeof(nxt_port_msg_t));
    port_msg.type = _NXT_PORT_MSG_QUIT;
    port_msg.last = 1;

    /* A port that does not read yet is left alone. */

    if (nxt_slow_path(nxt_port_read_pending_test_enqueue(thr, queue, &port_msg)
                      != NXT_OK))
    {
        goto done;
    }

    port->engine = engine;

    nxt_port_read_pending_test_delivered = 0;

    nxt_port_read_pending(task, port);

    if (nxt_port_read_pending_test_delivered != 0) {
        nxt_log_alert(thr->log, "port read pending test: a port that does "
                      "not read handled %ui messages",
                      nxt_port_read_pending_test_delivered);
        goto done;
    }

    /* The same message, once the port reads: no socket event is needed. */

    nxt_port_enable(task, port, &nxt_port_read_pending_test_handlers);

    port->socket.read_ready = 0;

    nxt_port_read_pending(task, port);

    if (nxt_port_read_pending_test_delivered != 1) {
        nxt_log_alert(thr->log, "port read pending test: the queue message "
                      "was handled %ui times, not once",
                      nxt_port_read_pending_test_delivered);
        goto done;
    }

    /*
     * A message in the socket with its mark in the queue.  The engine has
     * not reported the socket event: read_ready is 0.
     */

    if (nxt_slow_path(nxt_port_read_pending_test_mark(thr, queue) != NXT_OK
                      || nxt_port_read_pending_test_send(thr, port->pair[1],
                                                         &port_msg)
                         != NXT_OK))
    {
        goto done;
    }

    nxt_port_read_pending_test_delivered = 0;
    port->socket.read_ready = 0;

    nxt_port_read_pending(task, port);

    if (nxt_port_read_pending_test_delivered != 1) {
        nxt_log_alert(thr->log, "port read pending test: the socket message "
                      "was handled %ui times, not once",
                      nxt_port_read_pending_test_delivered);
        goto done;
    }

    if (port->from_socket != 0 || nxt_atomic_load(&queue->nitems) != 0) {
        nxt_log_alert(thr->log, "port read pending test: the read left "
                      "from_socket at %d and nitems at %uD",
                      (int) port->from_socket,
                      (uint32_t) nxt_atomic_load(&queue->nitems));
        goto done;
    }

    /*
     * The limit.  A live sender has put its mark in the queue and has not
     * sent its message yet.  A queue message of the exited process is
     * behind that mark.  The read stops at the mark, and the queue message
     * stays in the queue.
     */

    if (nxt_slow_path(nxt_port_read_pending_test_mark(thr, queue) != NXT_OK
                      || nxt_port_read_pending_test_enqueue(thr, queue,
                                                            &port_msg)
                         != NXT_OK))
    {
        goto done;
    }

    nxt_port_read_pending_test_delivered = 0;
    port->socket.read_ready = 0;

    nxt_port_read_pending(task, port);

    if (nxt_port_read_pending_test_delivered != 0 || port->from_socket != 1) {
        nxt_log_alert(thr->log, "port read pending test: behind a mark with "
                      "no socket message, %ui messages were handled and "
                      "from_socket is %d",
                      nxt_port_read_pending_test_delivered,
                      (int) port->from_socket);
        goto done;
    }

    /* The socket message comes: both messages are handled. */

    if (nxt_slow_path(nxt_port_read_pending_test_send(thr, port->pair[1],
                                                      &port_msg)
                      != NXT_OK))
    {
        goto done;
    }

    nxt_port_read_pending(task, port);

    if (nxt_port_read_pending_test_delivered != 2 || port->from_socket != 0) {
        nxt_log_alert(thr->log, "port read pending test: after the socket "
                      "message came, %ui messages were handled and "
                      "from_socket is %d",
                      nxt_port_read_pending_test_delivered,
                      (int) port->from_socket);
        goto done;
    }

    if (nxt_slow_path(nxt_port_read_pending_test_orphan(thr, task, port, queue)
                      != NXT_OK))
    {
        goto done;
    }

    /* A port that no longer reads is left alone. */

    if (nxt_slow_path(nxt_port_read_pending_test_enqueue(thr, queue, &port_msg)
                      != NXT_OK))
    {
        goto done;
    }

    port->socket.read = NXT_EVENT_INACTIVE;

    nxt_port_read_pending_test_delivered = 0;

    nxt_port_read_pending(task, port);

    if (nxt_port_read_pending_test_delivered != 0) {
        nxt_log_alert(thr->log, "port read pending test: a port with an "
                      "inactive read event handled %ui messages",
                      nxt_port_read_pending_test_delivered);
        goto done;
    }

    ret = NXT_OK;

done:

    /* See nxt_port_ctrunc_test_queue() for the order. */

    if (port != NULL) {
        port->queue = NULL;

        nxt_port_close(task, port);
        nxt_port_use(task, port, -1);
    }

    if (queue != MAP_FAILED) {
        (void) munmap(queue, sizeof(nxt_port_queue_t));
    }

    thr->runtime = saved_rt;
    thr->engine = saved_engine;

    if (engine->timers.changes != NULL) {
        nxt_free(engine->timers.changes);
        nxt_work_queue_cache_destroy(&engine->work_queue_cache);
    }

    nxt_thread_mutex_destroy(&rt->processes_mutex);
    nxt_mp_destroy(mp);

    if (ret == NXT_OK) {
        nxt_log_error(NXT_LOG_NOTICE, thr->log,
                      "port read pending test passed");
    }

    return ret;
}
