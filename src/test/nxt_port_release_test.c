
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

    rc = nxt_test_in_child(thr, "port post cancel test",
                           nxt_port_release_test_post_cancel, rt);

    nxt_mp_destroy(mp);

    NXT_TEST_CHECK(thr->log, rc == 0, "port post cancel test failed at "
                   "step %d", rc);

    nxt_log_error(NXT_LOG_NOTICE, thr->log, "port release test passed");

    return NXT_OK;
}
