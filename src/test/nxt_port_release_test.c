
/*
 * Copyright (C) FreeUnit contributors.
 */

/*
 * The port/process pairing (#425).  Through nxt_process_port_add(), the only
 * public path, a linked port always has ->process and one reference on it,
 * a second add changes nothing, and nxt_port_release() takes all of it
 * back.  A port linked into a process's list by hand, with no ->process and
 * no reference, used to abort a debug build and dereference NULL in a
 * release build: it must be unlinked, and no reference it does not hold
 * may be dropped.  Runs in a child, so a crash is a failure.
 *
 * nxt_router_free_app(): the ports of the additional contexts of a process
 * leave rt->ports, and the exit of the process does not release them again.
 *
 * nxt_port_close() of an application port in the router: no message is queued
 * after it, and the messages that wait for a full socket stay.
 * nxt_port_close_exited() drops them with their references, disables an armed
 * write event first, and the last user of the port closes the descriptor.
 * The write event is also off after a close and an exit, and after the last
 * waiting message of a closed port is sent, and the port is released after
 * the retry timer.
 *
 * nxt_port_post_cancel(): works posted to an engine whose thread has ended
 * release the port, and their handler does not run.  The cancel handler runs
 * for each work of the handler that it is for, and for no other work.
 */

#include <nxt_main.h>
#include <nxt_port.h>
#include <nxt_runtime.h>
#include <nxt_conf.h>
#include <nxt_router.h>
#include <nxt_port_hash.h>
#include <nxt_port_queue.h>
#include <nxt_port_rpc.h>
#include <nxt_event_engine.h>
#include "nxt_tests.h"


static int
nxt_port_release_test_child(void *data)
{
    nxt_task_t     *task;
    nxt_port_t     *port, *paired;
    nxt_thread_t   *thr;
    nxt_runtime_t  *rt;
    nxt_process_t  *process;

    rt = data;
    thr = nxt_thread();
    thr->runtime = rt;
    thr->engine = NULL;
    task = thr->task;

    process = nxt_mp_zalloc(rt->mem_pool, sizeof(nxt_process_t));
    if (process == NULL) {
        return 2;
    }

    process->pid = nxt_pid + 53;
    process->use_count = 1;
    nxt_queue_init(&process->ports);

    nxt_runtime_process_add(task, process);

    /* A correctly paired port first: its release drops its reference. */

    paired = nxt_port_new(task, 1, process->pid, NXT_PROCESS_APP);
    if (paired == NULL) {
        return 2;
    }

    paired->pair[0] = -1;
    paired->pair[1] = -1;
    paired->socket.fd = -1;

    nxt_process_port_add(task, process, paired);

    if (paired->process != process
        || nxt_queue_first(&process->ports) != &paired->link
        || process->use_count != 2)
    {
        return 3;
    }

#if !(NXT_DEBUG)

    /* Already paired: refused in a release build; a debug build asserts. */

    nxt_process_port_add(task, process, paired);

    if (paired->process != process
        || nxt_queue_next(&paired->link) != nxt_queue_tail(&process->ports)
        || nxt_queue_prev(&paired->link) != nxt_queue_head(&process->ports)
        || process->use_count != 2)
    {
        return 7;
    }

#endif

    nxt_port_use(task, paired, -1);

    if (process->use_count != 1 || !nxt_queue_is_empty(&process->ports)) {
        return 4;
    }

    /* Linked by hand: no port->process, no reference. */

    port = nxt_port_new(task, 2, process->pid, NXT_PROCESS_APP);
    if (port == NULL) {
        return 2;
    }

    port->pair[0] = -1;
    port->pair[1] = -1;
    port->socket.fd = -1;

    nxt_queue_insert_tail(&process->ports, &port->link);

    nxt_port_use(task, port, -1);

    /* A port still on the list would point into the freed pool. */
    return !nxt_queue_is_empty(&process->ports) ? 5
           : process->use_count != 1 ? 6 : 0;
}


/*
 * An application process with a main port, 0, and two context ports.  The
 * test holds a reference to each context port, so that it can read the ports
 * after the application has dropped them.
 */

static int
nxt_port_release_test_free_app(void *data)
{
    nxt_mp_t         *mp;
    nxt_pid_t        pid;
    nxt_app_t        *app;
    nxt_uint_t       i;
    nxt_task_t       *task;
    nxt_port_t       *port[3];
    nxt_thread_t     *thr;
    nxt_runtime_t    *rt;
    nxt_process_t    *process;
    nxt_app_joint_t  *joint;

    static nxt_event_engine_t  engine;

    rt = data;
    thr = nxt_thread();
    task = thr->task;
    pid = nxt_pid + 54;

    thr->runtime = rt;
    thr->engine = &engine;
    rt->main_engine = &engine;

    mp = nxt_mp_create(1024, 128, 256, 32);
    joint = nxt_zalloc(sizeof(nxt_app_joint_t));

    if (mp == NULL || joint == NULL
        || nxt_timers_init(&engine.timers, 4) != NXT_OK)
    {
        return 2;
    }

    app = nxt_mp_zalloc(mp, sizeof(nxt_app_t));

    if (app == NULL
        || nxt_thread_mutex_create(&app->mutex) != NXT_OK
        || nxt_thread_mutex_create(&app->outgoing.mutex) != NXT_OK)
    {
        return 2;
    }

    nxt_queue_init(&app->ports);
    nxt_queue_init(&app->spare_ports);
    nxt_queue_init(&app->idle_ports);

    app->mem_pool = mp;
    app->processes = 1;
    app->port_hash_count = 3;
    app->joint = joint;

    joint->app = app;
    joint->use_count = 1;
    joint->idle_timer.task = task;
    app->backoff_timer.task = task;

    for (i = 0; i < 3; i++) {
        port[i] = nxt_runtime_process_port_create(task, rt, pid, i,
                                                  NXT_PROCESS_APP);
        if (port[i] == NULL) {
            return 2;
        }

        port[i]->pair[0] = -1;
        port[i]->pair[1] = -1;
        port[i]->app = app;
        port[i]->main_app_port = port[0];

        if (nxt_port_hash_add(&app->port_hash, port[i]) != NXT_OK) {
            return 2;
        }

        nxt_port_inc_use(port[i]);
    }

    /* The reference of app->ports, and the two of the context ports. */

    nxt_queue_insert_tail(&app->ports, &port[0]->app_link);
    nxt_port_use(task, port[0], 2);

    /* As nxt_router_app_unlink() leaves it; the free asserts on it. */
    app->unlinked = 1;

    nxt_router_test_free_app(task, joint);

    for (i = 1; i < 3; i++) {
        if (nxt_runtime_port_find(rt, pid, i) != NULL
            || port[i]->use_count != 1)
        {
            return 3;
        }
    }

    if (nxt_runtime_port_find(rt, pid, 0) != port[0]
        || port[0]->use_count != 3
        || rt->port_by_type[NXT_PROCESS_APP] != NULL)
    {
        return 4;
    }

    /* The process exits, as in nxt_port_remove_pid(). */

    process = nxt_runtime_process_ref(rt, pid);
    nxt_process_close_ports(task, process);
    nxt_process_use(task, process, -1);

    if (port[1]->use_count != 1 || port[2]->use_count != 1
        || port[0]->use_count != 2)
    {
        return 5;
    }

    nxt_port_use(task, port[1], -1);
    nxt_port_use(task, port[2], -1);

    return (nxt_runtime_process_find(rt, pid) != NULL) ? 6 : 0;
}


static void
nxt_port_release_test_signal(nxt_event_engine_t *engine, nxt_uint_t signo)
{
}


static void
nxt_port_release_test_posted(nxt_task_t *task, nxt_port_t *port, void *data)
{
    *(nxt_uint_t *) data += 1;
}


static void
nxt_port_release_test_counted(nxt_task_t *task, nxt_port_t *port, void *data)
{
    *(nxt_uint_t *) data += 10;
}


static void
nxt_port_release_test_canceled(nxt_task_t *task, nxt_port_t *port, void *data)
{
    *(nxt_uint_t *) data += 100;
}


static int
nxt_port_release_test_post_cancel(void *data)
{
    nxt_uint_t    i, runs;
    nxt_task_t    *task;
    nxt_port_t    *port;
    nxt_thread_t  *thr;

    static nxt_event_engine_t  engine, ended;

    thr = nxt_thread();
    task = thr->task;

    thr->runtime = data;
    thr->engine = &engine;

    ended.task = *task;
    ended.event.signal = nxt_port_release_test_signal;
    nxt_work_queue_cache_create(&ended.work_queue_cache, 16);
    ended.fast_work_queue.cache = &ended.work_queue_cache;

    port = nxt_port_new(task, 0, nxt_pid, NXT_PROCESS_ROUTER);
    if (port == NULL) {
        return 2;
    }

    port->pair[0] = -1;
    port->pair[1] = -1;
    port->engine = &ended;
    runs = 0;

    /*
     * The thread has moved the first two works, but not the other two.  One
     * work of each pair is counted.
     */

    for (i = 0; i < 2; i++) {
        if (nxt_port_post(task, port, nxt_port_release_test_posted, &runs)
            != NXT_OK
            || nxt_port_post(task, port, nxt_port_release_test_counted, &runs)
               != NXT_OK)
        {
            return 2;
        }

        if (i == 0) {
            nxt_locked_work_queue_move(thr, &ended.locked_work_queue,
                                       &ended.fast_work_queue);
        }
    }

    if (port->use_count != 5 || ended.fast_work_queue.head == NULL) {
        return 3;
    }

#if (NXT_DEBUG)
    /* The queue of another thread of this process. */
    ended.fast_work_queue.pid = nxt_pid;
    ended.fast_work_queue.tid = nxt_thread_tid(thr) + 1;
#endif

    port->engine = &engine;

    nxt_port_post_cancel(task, &ended, nxt_port_release_test_counted,
                         nxt_port_release_test_canceled);

    if (port->use_count != 1 || runs != 200) {
        return 4;
    }

    nxt_port_use(task, port, -1);

    return 0;
}


static void
nxt_port_release_test_run(nxt_event_engine_t *engine)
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


/* One turn of the engine, with the clock moved ms forward for the timers. */

static void
nxt_port_release_test_step(nxt_task_t *task, nxt_event_engine_t *engine,
    nxt_msec_t ms)
{
    (void) nxt_timer_find(engine);

    engine->event.poll(engine, 0);

    nxt_timer_expire(engine, engine->timers.now + ms);

    nxt_locked_work_queue_move(task->thread, &engine->locked_work_queue,
                               &engine->fast_work_queue);

    nxt_port_release_test_run(engine);
}


/* Runs the engine until only the test holds the port. */

static nxt_bool_t
nxt_port_release_test_settled(nxt_task_t *task, nxt_event_engine_t *engine,
    nxt_port_t *port)
{
    nxt_uint_t  i;

    for (i = 0; i < 20 && port->use_count != 1; i++) {
        nxt_port_release_test_step(task, engine, 1000 * (i + 1));
    }

    return nxt_queue_is_empty(&port->messages) && port->use_count == 1;
}


/* A new engine for the thread of a child, with the runtime of the test. */

static nxt_event_engine_t *
nxt_port_release_test_engine(void *data,
    const nxt_event_interface_t *interface)
{
    nxt_task_t    *task;
    nxt_thread_t  *thr;

    thr = nxt_thread();
    task = thr->task;
    task->thread = thr;
    thr->runtime = data;

    thr->engine = nxt_event_engine_create(task, interface, NULL, 0, 0);

    return thr->engine;
}


static int
nxt_port_release_test_closed_app(void *data)
{
    nxt_fd_t      fd;
    nxt_uint_t    i;
    nxt_task_t    *task;
    nxt_port_t    *port;
    nxt_thread_t  *thr;

    static nxt_event_engine_t  engine;

    thr = nxt_thread();
    task = thr->task;

    thr->runtime = data;
    thr->engine = &engine;

    engine.task = *task;
    nxt_work_queue_cache_create(&engine.work_queue_cache, 16);
    engine.fast_work_queue.cache = &engine.work_queue_cache;

    port = nxt_port_new(task, 0, nxt_pid + 55, NXT_PROCESS_APP);

    if (port == NULL || nxt_port_socket_init(task, port, 0) != NXT_OK) {
        return 2;
    }

    port->main_app_port = port;
    nxt_port_write_enable(task, port);
    fd = port->pair[1];

    /* The router never has the read end. */
    nxt_fd_close(port->pair[0]);
    port->pair[0] = -1;

    /* A request on another engine holds the port. */
    nxt_port_inc_use(port);

    /* The socket was full, as after a failed send.  Both messages wait. */
    port->socket.write_ready = 0;

    for (i = 0; i < 2; i++) {
        if (nxt_port_socket_write(task, port, NXT_PORT_MSG_READ_QUEUE,
                                  (i == 0) ? -1 : fd, 0, 0, NULL)
            != NXT_OK)
        {
            return 2;
        }
    }

    if (port->use_count != 4) {
        return 3;
    }

    /* A close alone keeps what waits, the process can be alive. */

    nxt_port_close(task, port);
    nxt_port_release_test_run(&engine);

    if (port->fd_messages != 1 || port->use_count != 4) {
        return 10;
    }

    /* The process has exited, as in nxt_process_close_ports(). */

    /*
     * This engine has no timers, and eventport would arm the retry timer here,
     * so mark it as armed already.
     */
    port->retry_timer.enabled = 1;

    nxt_port_close_exited(task, port);
    nxt_port_use(task, port, -1);

    nxt_port_release_test_run(&engine);

    if (!nxt_queue_is_empty(&port->messages) || port->fd_messages != 0
        || port->use_count != 1)
    {
        return 4;
    }

    /* The request sends again: to a full socket, then in the inline send. */

    if (nxt_port_socket_write(task, port, NXT_PORT_MSG_READ_QUEUE, -1, 0, 0,
                              NULL)
        != NXT_ERROR)
    {
        return 5;
    }

    port->socket.write_ready = 1;
    nxt_socketpair_test_send_fail(NXT_ENOBUFS, 1);

    if (nxt_port_socket_write(task, port, NXT_PORT_MSG_READ_QUEUE, -1, 0, 0,
                              NULL)
        != NXT_ERROR)
    {
        return 6;
    }

    nxt_port_release_test_run(&engine);

    if (!nxt_queue_is_empty(&port->messages) || port->use_count != 1) {
        return 7;
    }

    /* The descriptor is open until the request releases the port. */

    if (fcntl(fd, F_GETFD) == -1) {
        return 8;
    }

    nxt_port_use(task, port, -1);

    return (fcntl(fd, F_GETFD) != -1) ? 9 : 0;
}


#if (NXT_HAVE_EPOLL_EDGE)

static nxt_port_t *
nxt_port_release_test_open(nxt_task_t *task, nxt_bool_t app, nxt_fd_t *peer)
{
    nxt_port_t  *port;

    port = nxt_port_new(task, 1, nxt_pid + 55, NXT_PROCESS_APP);

    if (port == NULL || nxt_port_socket_init(task, port, 0) != NXT_OK) {
        return NULL;
    }

    if (app) {
        port->main_app_port = port;
    }

    nxt_port_write_enable(task, port);

    /* The writer never has the read end. */
    *peer = port->pair[0];
    port->pair[0] = -1;

    if (nxt_fd_nonblocking(task, *peer) != NXT_OK) {
        return NULL;
    }

    return port;
}


static nxt_port_t *
nxt_port_release_test_full(nxt_task_t *task, nxt_fd_t *peer)
{
    nxt_uint_t  i;
    nxt_port_t  *port;

    port = nxt_port_release_test_open(task, 1, peer);
    if (port == NULL) {
        return NULL;
    }

    /* Nobody reads, so the socket fills and the write event is armed. */

    for (i = 0; i < 100000 && nxt_queue_is_empty(&port->messages); i++) {
        (void) nxt_port_socket_write(task, port, NXT_PORT_MSG_READ_QUEUE, -1,
                                     0, 0, NULL);
    }

    return nxt_fd_event_is_active(port->socket.write) ? port : NULL;
}


/*
 * Runs the engine until the port closes its descriptor, which it does when it
 * is released.  Returns 0 if it did.
 */

static int
nxt_port_release_test_released(nxt_event_engine_t *engine, nxt_fd_t fd)
{
    nxt_uint_t  i;

    for (i = 0; i < 20 && nxt_test_fd_is_open(fd); i++) {
        nxt_port_release_test_step(&engine->task, engine, 1000 * (i + 1));
    }

    return nxt_test_fd_is_open(fd);
}


#if (NXT_HAVE_AF_UNIX_SOCK_SEQPACKET)

static nxt_work_handler_t  nxt_port_release_test_error_handler;
static nxt_uint_t          nxt_port_release_test_errors;
static nxt_uint_t          nxt_port_release_test_alerts;


static void
nxt_port_release_test_noop(nxt_task_t *task, void *obj, void *data)
{
}


static void
nxt_port_release_test_count_error(nxt_task_t *task, void *obj, void *data)
{
    nxt_port_release_test_errors++;

    nxt_port_release_test_error_handler(task, obj, data);
}


/*
 * Removes the descriptor from the event set.  Returns 0, or the error, which
 * is ENOENT if the descriptor is not in the set.
 */

static int
nxt_port_release_test_epoll_del(nxt_event_engine_t *engine, nxt_fd_t fd)
{
    struct epoll_event  event;

    return (epoll_ctl(engine->u.epoll.fd, EPOLL_CTL_DEL, fd, &event) == 0)
           ? 0 : errno;
}


/* As nxt_port_release_test_full(), with another descriptor of its socket. */

static nxt_port_t *
nxt_port_release_test_shared(nxt_task_t *task, nxt_bool_t app, nxt_fd_t *peer,
    nxt_fd_t *fd, nxt_fd_t *other)
{
    nxt_port_t  *port;

    port = nxt_port_release_test_full(task, peer);
    if (port == NULL) {
        return NULL;
    }

    if (!app) {
        port->main_app_port = NULL;
    }

    *fd = port->pair[1];
    *other = dup(*fd);

    return (*other != -1) ? port : NULL;
}


static void nxt_cdecl
nxt_port_release_test_log(nxt_uint_t level, nxt_log_t *log, const char *fmt,
    ...)
{
    if (level == NXT_LOG_ALERT) {
        nxt_port_release_test_alerts++;
    }
}


/*
 * The descriptor of a port is closed by others, as libunit does in a worker
 * which could not start, and another descriptor keeps its entry in the set.
 * One alert tells of it: the one of the close, or of a hangup.  The port does
 * not keep the number.
 */

static int
nxt_port_release_test_stale(nxt_task_t *task, nxt_event_engine_t *engine)
{
    nxt_fd_t           fd, peer, other;
    nxt_uint_t         i, alerts;
    nxt_port_t         *port;
    nxt_log_handler_t  handler;

    for (i = 0; i < 2; i++) {
        port = nxt_port_release_test_shared(task, 0, &peer, &fd, &other);
        if (port == NULL) {
            return 80;
        }

        engine->event.poll(engine, 0);
        nxt_port_release_test_run(engine);

        nxt_fd_close(fd);

        handler = task->log->handler;
        task->log->handler = nxt_port_release_test_log;
        nxt_port_release_test_alerts = 0;

        if (i == 1) {
            (void) shutdown(peer, SHUT_RDWR);

            engine->event.poll(engine, 100);
            nxt_port_release_test_run(engine);
        }

        alerts = nxt_port_release_test_alerts;

        port->socket.write_ready = 1;
        nxt_port_close(task, port);

        task->log->handler = handler;

        if (alerts != i || nxt_port_release_test_alerts != i + 1) {
            return 81;
        }

        if (port->socket.fd != -1 || port->socket.write_ready) {
            return 82;
        }

        /* The entry is known by the number and by the file. */

        if (dup2(other, fd) != fd
            || nxt_port_release_test_epoll_del(engine, fd) != 0)
        {
            return 83;
        }

        nxt_port_drop_waiting(task, port);
        nxt_port_release_test_run(engine);

        if (!nxt_port_release_test_settled(task, engine, port)) {
            return 84;
        }

        nxt_port_use(task, port, -1);
        nxt_port_release_test_run(engine);

        nxt_fd_close(fd);
        nxt_fd_close(other);
        nxt_fd_close(peer);
    }

    return 0;
}


/*
 * A descriptor leaves the event set when it is closed, or when a hangup comes,
 * also while another descriptor keeps the socket open.
 */

static int
nxt_port_release_test_hangup(nxt_task_t *task, nxt_event_engine_t *engine)
{
    char                buf[256];
    nxt_fd_t            fd, peer, other;
    nxt_uint_t          i;
    nxt_port_t          *port;
    nxt_fd_event_t      lev;
    struct sockaddr_in  sin;

    /*
     * The reading end stops while another descriptor keeps the socket open.
     * The port's descriptor leaves the event set, both after a close and
     * after the exit of the process.
     */

    for (i = 0; i < 2; i++) {
        port = nxt_port_release_test_shared(task, 1, &peer, &fd, &other);
        if (port == NULL) {
            return 14;
        }

        if (i == 0) {
            nxt_port_close(task, port);
        }

        /* A shutdown reports the hangup and leaves the socket full. */

        if (shutdown(peer, SHUT_RDWR) != 0) {
            return 14;
        }

        engine->event.poll(engine, 100);
        nxt_port_release_test_run(engine);

        if (i == 1) {
            nxt_port_close_exited(task, port);
        }

        if (nxt_port_release_test_epoll_del(engine, fd) != ENOENT) {
            return 15;
        }

        nxt_port_use(task, port, -1);
        nxt_port_release_test_run(engine);

        if (nxt_port_release_test_released(engine, fd) != 0) {
            return 16;
        }

        /* Nothing of the port is left in the event set. */

        nxt_fd_close(peer);

        engine->event.poll(engine, 0);
        nxt_port_release_test_run(engine);

        nxt_fd_close(other);
    }

    /*
     * A port which is closed while its hangup handler waits: the handler runs
     * once.
     */

    port = nxt_port_release_test_shared(task, 0, &peer, &fd, &other);
    if (port == NULL) {
        return 17;
    }

    nxt_port_release_test_error_handler = port->socket.error_handler;
    port->socket.error_handler = nxt_port_release_test_count_error;
    nxt_port_release_test_errors = 0;

    if (shutdown(peer, SHUT_RDWR) != 0) {
        return 17;
    }

    engine->event.poll(engine, 100);

    nxt_port_close(task, port);
    nxt_port_release_test_run(engine);

    engine->event.poll(engine, 0);
    nxt_port_release_test_run(engine);

    if (nxt_port_release_test_errors != 1
        || !nxt_queue_is_empty(&port->messages) || port->use_count != 1)
    {
        return 18;
    }

    /* The entry is known by the number and by the file. */

    if (dup2(other, fd) != fd
        || nxt_port_release_test_epoll_del(engine, fd) != ENOENT)
    {
        return 29;
    }

    nxt_port_use(task, port, -1);
    nxt_port_release_test_run(engine);

    nxt_fd_close(fd);
    nxt_fd_close(other);
    nxt_fd_close(peer);

    /*
     * A port which is not an application's one is closed with an armed event
     * while another descriptor keeps the socket open.  A forked child leaves
     * the set of its parent as it is.
     */

    for (i = 0; i < 2; i++) {
        port = nxt_port_release_test_shared(task, 0, &peer, &fd, &other);
        if (port == NULL) {
            return 19;
        }

        /* The socket is full: the poll only puts the event into the set. */

        engine->event.poll(engine, 0);
        nxt_port_release_test_run(engine);

        /* A change which the next poll would apply. */
        nxt_fd_event_enable_read(engine, &port->socket);

        engine->inherited = i;
        nxt_port_close(task, port);
        engine->inherited = 0;

        nxt_port_release_test_run(engine);

        /* Neither side keeps the number for a handler to use later. */

        if (port->socket.fd != -1
            || nxt_fd_event_is_active(port->socket.write)
            || port->socket.changing)
        {
            return 38;
        }

        /* The entry is known by the number and by the file. */

        if (dup2(other, fd) != fd) {
            return 19;
        }

        if (i == 0) {
            if (nxt_port_release_test_epoll_del(engine, fd) != ENOENT) {
                return 20;
            }

            if (!nxt_queue_is_empty(&port->messages) || port->use_count != 1) {
                return 21;
            }

            nxt_port_use(task, port, -1);
            nxt_port_release_test_run(engine);

        } else if (nxt_port_release_test_epoll_del(engine, fd) != 0) {
            return 22;
        }

        /* The close of a child has dropped what waited. */

        if (i == 1) {
            if (!nxt_queue_is_empty(&port->messages) || port->use_count != 1) {
                return 30;
            }

            nxt_port_use(task, port, -1);
            nxt_port_release_test_run(engine);
        }

        nxt_fd_close(fd);
        nxt_fd_close(other);
        nxt_fd_close(peer);
    }

    /*
     * A port is closed while a paced retry waits.  The retry holds the port
     * with its own reference until the timer expires.
     */

    port = nxt_port_new(task, 1, nxt_pid + 55, NXT_PROCESS_APP);

    if (port == NULL || nxt_port_socket_init(task, port, 0) != NXT_OK) {
        return 31;
    }

    nxt_port_write_enable(task, port);

    nxt_socketpair_test_send_fail(NXT_ENOBUFS, 1000);

    (void) nxt_port_socket_write(task, port, NXT_PORT_MSG_READ_QUEUE, -1, 0, 0,
                                 NULL);

    for (i = 0; i < 100 && !port->retry_timer.enabled; i++) {
        engine->event.poll(engine, 10);
        nxt_port_release_test_run(engine);
    }

    nxt_socketpair_test_send_fail(0, 0);

    if (!port->retry_timer.enabled || nxt_queue_is_empty(&port->messages)) {
        return 32;
    }

    nxt_port_close(task, port);
    nxt_port_release_test_run(engine);

    if (!nxt_queue_is_empty(&port->messages) || port->use_count != 2) {
        return 33;
    }

    if (!nxt_port_release_test_settled(task, engine, port)) {
        return 34;
    }

    nxt_port_use(task, port, -1);
    nxt_port_release_test_run(engine);

    /* A port is closed while its write handler is queued. */

    port = nxt_port_release_test_shared(task, 0, &peer, &fd, &other);
    if (port == NULL) {
        return 25;
    }

    engine->event.poll(engine, 0);
    nxt_port_release_test_run(engine);

    while (recv(peer, buf, sizeof(buf), 0) > 0) { /* void */ }

    engine->event.poll(engine, 100);

    if (engine->fast_work_queue.head == NULL) {
        return 26;
    }

    nxt_port_close(task, port);

    /* The number of the closed descriptor is taken again. */

    if (dup2(other, fd) != fd) {
        return 25;
    }

    nxt_port_release_test_run(engine);

    if (recv(peer, buf, sizeof(buf), 0) > 0) {
        return 27;
    }

    /* A retry timer can hold the port until it expires. */

    if (!nxt_port_release_test_settled(task, engine, port)) {
        return 28;
    }

    nxt_port_use(task, port, -1);
    nxt_port_release_test_run(engine);

    nxt_fd_close(fd);
    nxt_fd_close(other);
    nxt_fd_close(peer);

    /* A hangup removes a descriptor which reads: here a listen socket. */

    fd = socket(AF_INET, SOCK_STREAM, 0);

    nxt_memzero(&sin, sizeof(struct sockaddr_in));
    sin.sin_family = AF_INET;
    sin.sin_addr.s_addr = htonl(INADDR_LOOPBACK);

    if (fd == -1
        || bind(fd, (struct sockaddr *) &sin, sizeof(struct sockaddr_in)) != 0
        || listen(fd, 1) != 0)
    {
        return 23;
    }

    nxt_memzero(&lev, sizeof(nxt_fd_event_t));

    lev.fd = fd;
    lev.read_work_queue = &engine->fast_work_queue;
    lev.read_handler = nxt_port_release_test_noop;
    lev.error_handler = nxt_port_release_test_noop;
    lev.task = task;
    lev.log = task->log;

    nxt_fd_event_enable_read(engine, &lev);
    engine->event.poll(engine, 0);

    if (shutdown(fd, SHUT_RDWR) != 0) {
        return 23;
    }

    engine->event.poll(engine, 100);
    nxt_port_release_test_run(engine);

    if (nxt_port_release_test_epoll_del(engine, fd) != ENOENT) {
        return 24;
    }

    nxt_fd_close(fd);

    return 0;
}

#endif


#if (NXT_HAVE_AF_UNIX_SOCK_SEQPACKET)

/*
 * The state of the event does not tell whether the descriptor is in the event
 * set: nxt_epoll_error_handler() makes the event inactive after a failed
 * change and removes nothing.  A close and a release ask the kernel.
 * Returns 50 plus a bit for the plain port and a bit for the application port.
 */

static int
nxt_port_release_test_untold(nxt_task_t *task, nxt_event_engine_t *engine)
{
    int         failed;
    nxt_fd_t    fd, peer, other;
    nxt_uint_t  i;
    nxt_port_t  *port;

    failed = 0;

    for (i = 0; i < 2; i++) {
        port = nxt_port_release_test_shared(task, i, &peer, &fd, &other);
        if (port == NULL) {
            return 40;
        }

        /* The poll applies the change which arms the write event. */

        engine->event.poll(engine, 0);
        nxt_port_release_test_run(engine);

        if (!nxt_fd_event_is_active(port->socket.write)
            || port->socket.changing)
        {
            return 41;
        }

        /* What nxt_epoll_error_handler() leaves. */

        port->socket.read = NXT_EVENT_INACTIVE;
        port->socket.write = NXT_EVENT_INACTIVE;

        nxt_port_close_exited(task, port);
        nxt_port_release_test_run(engine);

        nxt_port_use(task, port, -1);
        nxt_port_release_test_run(engine);

        if (nxt_port_release_test_released(engine, fd) != 0) {
            return 42;
        }

        /* The entry is known by the number and by the file. */

        if (dup2(other, fd) != fd) {
            return 43;
        }

        if (nxt_port_release_test_epoll_del(engine, fd) != ENOENT) {
            failed |= 1 << i;
        }

        nxt_fd_close(fd);
        nxt_fd_close(other);
        nxt_fd_close(peer);
    }

    return (failed != 0) ? 50 + failed : 0;
}

#endif


/*
 * poll and select keep an entry until it is removed, so a close removes it.
 * The write event here comes from the facility itself.
 */

static nxt_bool_t
nxt_port_release_test_watched(nxt_event_engine_t *engine, nxt_fd_t fd)
{
    nxt_uint_t  i;

    if (engine->event.poll == nxt_select_engine.poll) {
        return FD_ISSET(fd, &engine->u.select.main_write_fd_set) != 0;
    }

    for (i = 0; i < engine->u.poll.nfds; i++) {
        if (engine->u.poll.set[i].fd == fd) {
            return 1;
        }
    }

    return 0;
}


static int
nxt_port_release_test_level(nxt_task_t *task,
    const nxt_event_interface_t *interface, nxt_bool_t app)
{
    u_char              buf[1024];
    nxt_fd_t            fd, peer;
    nxt_port_t          *port;
    nxt_thread_t        *thr;
    nxt_event_engine_t  *engine, *previous;

    thr = task->thread;
    previous = thr->engine;

    engine = nxt_event_engine_create(task, interface, NULL, 0, 0);
    if (engine == NULL) {
        return 35;
    }

    thr->engine = engine;

    port = nxt_port_release_test_full(task, &peer);
    if (port == NULL) {
        return 36;
    }

    if (!app) {
        port->main_app_port = NULL;
    }

    fd = port->pair[1];

    engine->event.poll(engine, 0);
    nxt_port_release_test_run(engine);

    if (!nxt_port_release_test_watched(engine, fd)) {
        return 37;
    }

    /* Room in the socket, so the facility queues the write handler. */

    while (recv(peer, buf, sizeof(buf), 0) > 0) { /* void */ }

    engine->event.poll(engine, 100);

    if (engine->fast_work_queue.head == NULL
        && port->socket.write_work_queue->head == NULL)
    {
        return 39;
    }

    nxt_port_close(task, port);

    /* An application's port keeps its descriptor until the release. */

    if (!app && nxt_port_release_test_watched(engine, fd)) {
        return 44;
    }

    nxt_port_release_test_run(engine);

    if (!nxt_port_release_test_settled(task, engine, port)) {
        return 45;
    }

    nxt_port_use(task, port, -1);
    nxt_port_release_test_run(engine);

    if (nxt_port_release_test_watched(engine, fd)) {
        return 46;
    }

    /* Nothing is left which could reach the freed port. */

    engine->event.poll(engine, 0);
    nxt_port_release_test_run(engine);

    nxt_fd_close(peer);

    thr->engine = previous;
    nxt_event_engine_free(engine);

    return 0;
}


static int
nxt_port_release_test_armed(void *data)
{
    int                 rc;
    char                buf[256];
    nxt_fd_t            fd, peer;
    nxt_uint_t          i;
    nxt_task_t          *task;
    nxt_port_t          *port;
    nxt_event_engine_t  *engine;

    task = (nxt_thread())->task;

    engine = nxt_port_release_test_engine(data, &nxt_epoll_edge_engine);
    if (engine == NULL) {
        return 2;
    }

    /*
     * The process has exited: with an armed event, after an earlier close,
     * after a disable that the poll has not applied yet, and with a write
     * callback that is queued already.
     */

    for (i = 0; i < 4; i++) {
        port = nxt_port_release_test_full(task, &peer);
        if (port == NULL) {
            return 3;
        }

        fd = port->pair[1];

        if (i == 1) {
            nxt_port_close(task, port);

        } else if (i == 2) {
            nxt_fd_event_disable_write(engine, &port->socket);

        } else if (i == 3) {
            while (recv(peer, buf, sizeof(buf), 0) > 0) { /* void */ }

            /* The poll queues the write callback, which does not run yet. */

            engine->event.poll(engine, 100);

            if (engine->fast_work_queue.head == NULL) {
                return 12;
            }
        }

        nxt_port_close_exited(task, port);

        /* The event is off, and the retry timer holds the port. */

        if (nxt_fd_event_is_active(port->socket.write)
            || !port->retry_timer.enabled)
        {
            return 4;
        }

        nxt_port_use(task, port, -1);
        nxt_port_release_test_run(engine);

        if (!nxt_queue_is_empty(&port->messages) || port->use_count != 1) {
            return 5;
        }

        if (nxt_port_release_test_released(engine, fd) != 0) {
            return 9;
        }

        /* Nothing is left to run on the released port. */

        if (engine->fast_work_queue.head != NULL) {
            return 13;
        }

        nxt_fd_close(peer);
    }

    rc = 0;

#if (NXT_HAVE_AF_UNIX_SOCK_SEQPACKET)
    rc = nxt_port_release_test_untold(task, engine);
    if (rc != 0) {
        return rc;
    }

    rc = nxt_port_release_test_stale(task, engine);
    if (rc != 0) {
        return rc;
    }

    rc = nxt_port_release_test_hangup(task, engine);
#endif

    if (rc != 0) {
        return rc;
    }

    /* The process is alive: what waits is sent, then the event goes off. */

    port = nxt_port_release_test_full(task, &peer);
    if (port == NULL) {
        return 6;
    }

    fd = port->pair[1];

    nxt_port_close(task, port);

    for (i = 0; i < 100 && !nxt_queue_is_empty(&port->messages); i++) {
        while (recv(peer, buf, sizeof(buf), 0) > 0) { /* void */ }

        engine->event.poll(engine, 0);
        nxt_port_release_test_run(engine);
    }

    if (!nxt_queue_is_empty(&port->messages)) {
        return 7;
    }

    if (nxt_fd_event_is_active(port->socket.write)) {
        return 8;
    }

    nxt_port_use(task, port, -1);

    if (nxt_port_release_test_released(engine, fd) != 0) {
        return 10;
    }

    rc = nxt_port_release_test_level(task, &nxt_poll_engine, 0);
    if (rc != 0) {
        return rc;
    }

    rc = nxt_port_release_test_level(task, &nxt_poll_engine, 1);
    if (rc != 0) {
        return rc;
    }

    rc = nxt_port_release_test_level(task, &nxt_select_engine, 0);
    if (rc != 0) {
        return rc + 20;
    }

    rc = nxt_port_release_test_level(task, &nxt_select_engine, 1);

    return (rc != 0) ? rc + 20 : 0;
}


/* Reads all which is there, and tells whether the stream was in it. */

static nxt_bool_t
nxt_port_release_test_got(nxt_fd_t peer, uint32_t stream)
{
    ssize_t         n;
    nxt_bool_t      got;
    nxt_port_msg_t  *msg;
    u_char          buf[1024];

    got = 0;
    msg = (nxt_port_msg_t *) buf;

    while ((n = recv(peer, buf, sizeof(buf), 0)) > 0) {
        if (n >= (ssize_t) sizeof(nxt_port_msg_t) && msg->stream == stream) {
            got = 1;
        }
    }

    return got;
}


/* What a closed port of a live application has accepted is still sent. */

static int
nxt_port_release_test_owed(nxt_task_t *task, nxt_event_engine_t *engine,
    nxt_event_engine_t *other)
{
    u_char        buf[1];
    nxt_fd_t      peer;
    uint32_t      stream;
    nxt_uint_t    i;
    nxt_port_t    *port;
    nxt_thread_t  *thr;

    thr = task->thread;

    /* A paced retry is due when the port is closed. */

    port = nxt_port_release_test_open(task, 1, &peer);
    if (port == NULL) {
        return 60;
    }

    port->socket.write_ready = 0;

    if (nxt_port_socket_write(task, port, NXT_PORT_MSG_READ_QUEUE, -1, 42, 0,
                              NULL)
        != NXT_OK)
    {
        return 61;
    }

    nxt_fd_event_enable_write(engine, &port->socket);
    engine->event.poll(engine, 100);

    nxt_socketpair_test_send_fail(NXT_ENOBUFS, 1);
    nxt_port_release_test_run(engine);

    if (!port->retry_timer.enabled) {
        return 62;
    }

    nxt_port_close(task, port);

    /* The retry meets a shortage again. */
    nxt_socketpair_test_send_fail(NXT_ENOBUFS, 1);

    if (!nxt_port_release_test_settled(task, engine, port)
        || !nxt_port_release_test_got(peer, 42))
    {
        return 63;
    }

    /* Another engine met a full socket, the close comes before its re-arm. */

    port = nxt_port_release_test_open(task, 1, &peer);
    if (port == NULL) {
        return 64;
    }

    thr->engine = other;

    for (i = 0; i < 100000 && nxt_queue_is_empty(&port->messages); i++) {
        if (nxt_port_socket_write(&other->task, port, NXT_PORT_MSG_READ_QUEUE,
                                  -1, 100 + i, 0, NULL)
            != NXT_OK)
        {
            return 65;
        }
    }

    thr->engine = engine;
    stream = 100 + i - 1;

    nxt_port_close(task, port);
    nxt_port_release_test_step(task, engine, 0);

    if (nxt_port_release_test_got(peer, stream)) {
        return 66;
    }

    if (!nxt_port_release_test_settled(task, engine, port)
        || !nxt_port_release_test_got(peer, stream))
    {
        return 67;
    }

    /*
     * The marker of the shared queue is owed: a live application gets it, and
     * for one which has exited nothing is sent or armed.
     */

    for (i = 0; i < 2; i++) {
        port = nxt_port_release_test_open(task, 1, &peer);
        if (port == NULL) {
            return 68;
        }

        port->queue = nxt_mem_mmap(NULL, sizeof(nxt_port_queue_t),
                                   PROT_READ | PROT_WRITE,
                                   MAP_ANONYMOUS | MAP_SHARED, -1, 0);
        if (port->queue == MAP_FAILED) {
            return 69;
        }

        nxt_port_queue_init(port->queue);

        /*
         * The doorbell fails and there is no memory to keep it, so the marker
         * is owed.  The marker fails too, and a retry is due.
         */

        nxt_socketpair_test_send_fail(NXT_ENOBUFS, 2);
        nxt_port_test_msg_alloc_failures(1);

        if (nxt_port_socket_write(task, port, NXT_PORT_MSG_QUIT, -1, 0, 0,
                                  NULL)
            != NXT_OK
            || !port->retry_timer.enabled
            || recv(peer, buf, sizeof(buf), 0) > 0)
        {
            return 70;
        }

        if (i == 0) {
            nxt_port_close(task, port);

            /* The retry meets a shortage again. */
            nxt_socketpair_test_send_fail(NXT_ENOBUFS, 1);

        } else {
            nxt_port_close_exited(task, port);
        }

        if (!nxt_port_release_test_settled(task, engine, port)
            || (recv(peer, buf, sizeof(buf), 0) > 0) != (i == 0)
            || (i == 1 && nxt_fd_event_is_active(port->socket.write))
            || port->announce != 0)
        {
            return 71 + i * 8;
        }
    }

    return 0;
}


/*
 * A closed port which is not an application's one takes no new message, with a
 * full socket and with a free one.
 */

static int
nxt_port_release_test_late(nxt_task_t *task, nxt_event_engine_t *engine)
{
    nxt_fd_t    peer;
    nxt_uint_t  i;
    nxt_port_t  *port;

    for (i = 0; i < 2; i++) {
        port = nxt_port_release_test_open(task, 0, &peer);
        if (port == NULL) {
            return 72;
        }

        port->socket.write_ready = i;

        nxt_port_close(task, port);
        nxt_port_release_test_step(task, engine, 0);

        /* The send does not try the number of the closed descriptor. */

        if (nxt_port_socket_write(task, port, NXT_PORT_MSG_READ_QUEUE, -1, 7,
                                  0, NULL)
            != NXT_ERROR
            || port->socket.error != 0)
        {
            return 73;
        }

        nxt_port_release_test_run(engine);

        if (!nxt_queue_is_empty(&port->messages) || port->use_count != 1) {
            return 74;
        }
    }

    return 0;
}


/* A forked child closes its copy of a descriptor which a message owns. */

static int
nxt_port_release_test_inherited(nxt_task_t *task, nxt_event_engine_t *engine)
{
    int         status;
    pid_t       pid;
    nxt_fd_t    peer, fd;
    nxt_port_t  *port;

    port = nxt_port_release_test_open(task, 0, &peer);
    if (port == NULL) {
        return 75;
    }

    port->socket.write_ready = 0;
    fd = dup(peer);

    if (fd == -1
        || nxt_port_socket_write(task, port,
                               NXT_PORT_MSG_READ_QUEUE | NXT_PORT_MSG_CLOSE_FD,
                               fd, 7, 0, NULL)
           != NXT_OK)
    {
        return 76;
    }

    pid = fork();

    if (pid == 0) {
        nxt_event_engine_thread_adopt(engine);
        engine->inherited = 1;

        nxt_port_close(task, port);
        nxt_port_release_test_run(engine);

        _exit(nxt_test_fd_is_open(fd));
    }

    if (pid == -1 || waitpid(pid, &status, 0) != pid) {
        return 77;
    }

    return (WIFEXITED(status) && WEXITSTATUS(status) == 0) ? 0 : 78;
}


static int
nxt_port_release_test_queued(void *data)
{
    int                 rc;
    nxt_uint_t          i;
    nxt_task_t          *task;
    nxt_event_engine_t  *engine, *other;

    static const nxt_event_interface_t  *interface[] = {
        &nxt_epoll_edge_engine,
        &nxt_poll_engine,
        &nxt_select_engine,
    };

    task = (nxt_thread())->task;

    for (i = 0; i < nxt_nitems(interface); i++) {
        engine = nxt_port_release_test_engine(data, interface[i]);
        other = nxt_event_engine_create(task, interface[i], NULL, 0, 0);

        if (engine == NULL || other == NULL) {
            return 59;
        }

        rc = nxt_port_release_test_owed(task, engine, other);
        if (rc != 0) {
            return rc + i * 40;
        }

        rc = nxt_port_release_test_late(task, engine);
        if (rc != 0) {
            return rc + i * 40;
        }

        rc = nxt_port_release_test_inherited(task, engine);
        if (rc != 0) {
            return rc + i * 40;
        }
    }

    return 0;
}

#endif


/*
 * A configuration which waits for the router can outlive the pool it was
 * made from: nxt_controller_conf_handler() destroys that pool when the router
 * exits, and the port of the router is closed after it.
 */

static int
nxt_port_release_test_conf_pool(void *data)
{
    u_char               json[] = "{}";
    nxt_mp_t             *mp;
    nxt_task_t           *task;
    nxt_port_t           *router, *controller;
    nxt_runtime_t        *rt;
    nxt_conf_value_t     *conf;
    nxt_event_engine_t   *engine;
    nxt_port_send_msg_t  *msg;

    rt = data;
    task = (nxt_thread())->task;

    engine = nxt_port_release_test_engine(data, &nxt_poll_engine);
    if (engine == NULL) {
        return 1;
    }

    engine->mem_pool = nxt_mp_create(1024, 128, 256, 32);
    if (engine->mem_pool == NULL || nxt_port_rpc_init() != NXT_OK) {
        return 1;
    }

    router = nxt_port_new(task, 0, nxt_pid + 55, NXT_PROCESS_ROUTER);
    controller = nxt_port_new(task, 1, nxt_pid, NXT_PROCESS_CONTROLLER);
    mp = nxt_mp_create(1024, 128, 256, 32);

    if (router == NULL || controller == NULL || mp == NULL
        || nxt_port_socket_init(task, router, 0) != NXT_OK)
    {
        return 2;
    }

    nxt_port_write_enable(task, router);

    rt->port_by_type[NXT_PROCESS_ROUTER] = router;
    rt->port_by_type[NXT_PROCESS_CONTROLLER] = controller;

    conf = nxt_conf_json_parse(mp, json, json + 2, NULL);
    if (conf == NULL) {
        return 3;
    }

    nxt_socketpair_test_send_fail(NXT_ENOBUFS, 1000);

    if (nxt_controller_conf_send_test(task, conf) != NXT_OK
        || nxt_queue_is_empty(&router->messages))
    {
        return 4;
    }

    msg = nxt_queue_link_data(nxt_queue_first(&router->messages),
                              nxt_port_send_msg_t, link);

    if (msg->buf == NULL || msg->buf->data != engine->mem_pool) {
        return 5;
    }

    nxt_mp_destroy(mp);

    nxt_port_close(task, router);
    nxt_port_release_test_run(engine);

    if (!nxt_port_release_test_settled(task, engine, router)) {
        return 6;
    }

    nxt_port_use(task, router, -1);
    nxt_port_release_test_run(engine);

    return 0;
}


nxt_int_t
nxt_port_release_test(nxt_thread_t *thr)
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

    if (nxt_slow_path(rt == NULL
                      || nxt_thread_mutex_create(&rt->processes_mutex)
                         != NXT_OK))
    {
        nxt_mp_destroy(mp);
        return NXT_ERROR;
    }

    rt->mem_pool = mp;

    rc = nxt_test_in_child(thr, "port release test",
                           nxt_port_release_test_child, rt);

    NXT_TEST_CHECK(thr->log, rc == 0, "port release test failed at step %d",
                   rc);

    rc = nxt_test_in_child(thr, "port release free app test",
                           nxt_port_release_test_free_app, rt);

    NXT_TEST_CHECK(thr->log, rc == 0, "port release free app test failed at "
                   "step %d", rc);

    rc = nxt_test_in_child(thr, "port release closed app port test",
                           nxt_port_release_test_closed_app, rt);

    NXT_TEST_CHECK(thr->log, rc == 0, "port release closed app port test "
                   "failed at step %d", rc);

#if (NXT_HAVE_EPOLL_EDGE)
    rc = nxt_test_in_child(thr, "port release armed app port test",
                           nxt_port_release_test_armed, rt);

    NXT_TEST_CHECK(thr->log, rc == 0, "port release armed app port test "
                   "failed at step %d", rc);

    rc = nxt_test_in_child(thr, "port release queued test",
                           nxt_port_release_test_queued, rt);

    NXT_TEST_CHECK(thr->log, rc == 0, "port release queued test failed at "
                   "step %d", rc);
#endif

    rc = nxt_test_in_child(thr, "port release conf pool test",
                           nxt_port_release_test_conf_pool, rt);

    NXT_TEST_CHECK(thr->log, rc == 0, "port release conf pool test failed at "
                   "step %d", rc);

    rc = nxt_test_in_child(thr, "port post cancel test",
                           nxt_port_release_test_post_cancel, rt);

    nxt_mp_destroy(mp);

    NXT_TEST_CHECK(thr->log, rc == 0, "port post cancel test failed at "
                   "step %d", rc);

    nxt_log_error(NXT_LOG_NOTICE, thr->log, "port release test passed");

    return NXT_OK;
}
