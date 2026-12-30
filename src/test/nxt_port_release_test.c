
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
#include <nxt_router.h>
#include <nxt_port_hash.h>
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
nxt_port_release_test_full(nxt_task_t *task, nxt_fd_t *peer)
{
    nxt_uint_t  i;
    nxt_port_t  *port;

    port = nxt_port_new(task, 1, nxt_pid + 55, NXT_PROCESS_APP);

    if (port == NULL || nxt_port_socket_init(task, port, 0) != NXT_OK) {
        return NULL;
    }

    port->main_app_port = port;
    nxt_port_write_enable(task, port);

    /* The router never has the read end. */
    *peer = port->pair[0];
    port->pair[0] = -1;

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
    nxt_uint_t    i;
    nxt_thread_t  *thr;

    thr = nxt_thread();

    for (i = 0; i < 100 && fcntl(fd, F_GETFD) != -1; i++) {
        (void) nxt_timer_find(engine);

        engine->event.poll(engine, 10);

        nxt_thread_time_update(thr);
        nxt_timer_expire(engine, nxt_thread_monotonic_time(thr) / 1000000);

        nxt_port_release_test_run(engine);
    }

    return (fcntl(fd, F_GETFD) != -1);
}


static int
nxt_port_release_test_armed(void *data)
{
    char                buf[256];
    nxt_fd_t            fd, peer;
    nxt_uint_t          i;
    nxt_task_t          *task;
    nxt_port_t          *port;
    nxt_thread_t        *thr;
    nxt_event_engine_t  *engine;

    thr = nxt_thread();
    task = thr->task;
    task->thread = thr;
    thr->runtime = data;

    engine = nxt_event_engine_create(task, &nxt_epoll_edge_engine, NULL, 0, 0);
    if (engine == NULL) {
        return 2;
    }

    thr->engine = engine;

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
            if (nxt_fd_nonblocking(task, peer) != NXT_OK) {
                return 11;
            }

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

    /* The process is alive: what waits is sent, then the event goes off. */

    port = nxt_port_release_test_full(task, &peer);
    if (port == NULL || nxt_fd_nonblocking(task, peer) != NXT_OK) {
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

    return 0;
}

#endif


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
#endif

    rc = nxt_test_in_child(thr, "port post cancel test",
                           nxt_port_release_test_post_cancel, rt);

    nxt_mp_destroy(mp);

    NXT_TEST_CHECK(thr->log, rc == 0, "port post cancel test failed at "
                   "step %d", rc);

    nxt_log_error(NXT_LOG_NOTICE, thr->log, "port release test passed");

    return NXT_OK;
}
