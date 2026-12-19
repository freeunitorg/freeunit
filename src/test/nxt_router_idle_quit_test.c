/*
 * Copyright (C) FreeUnit contributors.
 */

/*
 * Regression test for the idle timer of an application with two contexts
 * in one process (#1102, #1103).
 *
 * The idle timer used to remove the main port of the process from the
 * application at once: it cleared ->app, took the port out of the hash and
 * decremented app->processes before the process had read the QUIT.  Then:
 *
 *   - an acknowledgement from the process found no port, and the router
 *     answered 500 for a request that the process ran;
 *   - a release from the other context put the main port back in the idle
 *     queue, the timer stopped the process a second time, and
 *     app->processes wrapped to UINT32_MAX;
 *   - app->processes was 0 while the other context still counted as a
 *     reader, so a request was answered 503 at once.
 *
 * The test runs the real timer, release and close code on one application
 * with one process.  The process has a main port and one other context.
 * The ports have no socket and are not writable, so a QUIT stays in the
 * send queue of the port, where the test reads it.  The process starts
 * that the router decides are counted, not posted.
 *
 * The steps:
 *
 *   0. Requests wait: one is on its way to be sent again, then one is in
 *      ack_waiting_req.  The timer must keep the idle process and look
 *      again later.
 *   1. The timer stops the idle process.  The main port must stay in the
 *      hash, the process must keep its slot, and the QUIT must be graceful.
 *   2. The other context answers a request that it took after the QUIT.
 *      Its release must not put the main port back in the idle queue.
 *   3. The timer runs again.  It must not send a second QUIT, and
 *      app->processes must not change.
 *   4. The process exits while the application counts one request.  The
 *      ports close as at REMOVE_PID.  The slot must be given back once,
 *      and the router must decide to start a process.
 */

#include <nxt_main.h>
#include <nxt_port.h>
#include <nxt_runtime.h>
#include <nxt_router.h>
#include <nxt_event_engine.h>
#include "nxt_tests.h"


/* Drain the work queue of the engine. */

static void
nxt_router_idle_quit_test_drain(nxt_task_t *task, nxt_event_engine_t *engine)
{
    nxt_task_t          *wq_task;
    nxt_work_handler_t  handler;
    void                *obj, *data;

    /* nxt_work_queue_pop() dereferences the head unconditionally. */

    while (engine->fast_work_queue.head != NULL) {
        handler = nxt_work_queue_pop(&engine->fast_work_queue, &wq_task, &obj,
                                     &data);

        if (handler != NULL) {
            handler(wq_task != NULL ? wq_task : task, obj, data);
        }
    }
}


/*
 * Count the QUIT messages in the send queue of the port.  "graceful" is
 * set when each one carries NXT_PORT_QUIT_GRACEFUL.
 */

static nxt_uint_t
nxt_router_idle_quit_test_quits(nxt_port_t *port, nxt_bool_t *graceful)
{
    nxt_uint_t           n;
    nxt_buf_t            *b;
    nxt_port_send_msg_t  *msg;

    n = 0;
    *graceful = 1;

    nxt_queue_each(msg, &port->messages, nxt_port_send_msg_t, link) {

        if (msg->port_msg.type != _NXT_PORT_MSG_QUIT) {
            continue;
        }

        n++;

        b = msg->buf;

        if (b == NULL
            || nxt_buf_mem_used_size(&b->mem) != 1
            || *b->mem.pos != NXT_PORT_QUIT_GRACEFUL)
        {
            *graceful = 0;
        }

    } nxt_queue_loop;

    return n;
}


static nxt_port_t *
nxt_router_idle_quit_test_port(nxt_task_t *task, nxt_runtime_t *rt,
    nxt_process_t *process, nxt_port_id_t id)
{
    nxt_port_t  *port;

    port = nxt_port_new(task, id, process->pid, NXT_PROCESS_APP);
    if (nxt_slow_path(port == NULL)) {
        return NULL;
    }

    port->pair[0] = -1;
    port->socket.fd = -1;

    /*
     * nxt_port_close() closes this descriptor and then runs
     * nxt_router_app_port_close(), as at REMOVE_PID.
     */

    port->pair[1] = open("/dev/null", O_WRONLY);

    if (nxt_slow_path(port->pair[1] == -1)
        || nxt_slow_path(nxt_port_hash_add(&rt->ports, port) != NXT_OK))
    {
        if (port->pair[1] != -1) {
            nxt_fd_close(port->pair[1]);
            port->pair[1] = -1;
        }

        nxt_port_use(task, port, -1);
        return NULL;
    }

    /* The reference of nxt_port_new() is the runtime's own. */

    nxt_process_port_add(task, process, port);

    return port;
}


static int
nxt_router_idle_quit_test_run(void *data)
{
    int                 failed, step;
    nxt_mp_t            *mp;
    nxt_app_t           *app;
    nxt_bool_t          graceful;
    nxt_uint_t          quits;
    nxt_task_t          *task;
    nxt_port_t          *main_port, *ctx_port;
    nxt_thread_t        *thr;
    nxt_runtime_t       *rt;
    nxt_process_t       *process;
    nxt_app_joint_t     *joint;
    nxt_queue_link_t    waiting;
    nxt_event_engine_t  engine;

    thr = data;
    failed = 0;

    task = thr->task;
    task->thread = thr;

    mp = nxt_mp_create(1024, 128, 256, 32);
    if (nxt_slow_path(mp == NULL)) {
        return 1;
    }

    rt = nxt_mp_zalloc(mp, sizeof(nxt_runtime_t));
    app = nxt_mp_zalloc(mp, sizeof(nxt_app_t));
    joint = nxt_mp_zalloc(mp, sizeof(nxt_app_joint_t));
    if (nxt_slow_path(rt == NULL || app == NULL || joint == NULL)) {
        return 1;
    }

    rt->mem_pool = mp;

    if (nxt_slow_path(nxt_thread_mutex_create(&rt->processes_mutex)
                      != NXT_OK))
    {
        return 1;
    }

    nxt_memzero(&engine, sizeof(nxt_event_engine_t));
    nxt_work_queue_cache_create(&engine.work_queue_cache, 1024);
    engine.fast_work_queue.cache = &engine.work_queue_cache;
    nxt_work_queue_name(&engine.fast_work_queue, "fast");
    engine.mem_pool = mp;
    engine.task.thread = thr;
    engine.task.log = thr->log;

    if (nxt_slow_path(nxt_timers_init(&engine.timers, 64) != NXT_OK)) {
        return 1;
    }

    thr->runtime = rt;
    thr->engine = &engine;
    rt->main_engine = &engine;

    if (nxt_slow_path(nxt_thread_mutex_create(&app->mutex) != NXT_OK)) {
        return 1;
    }

    nxt_queue_init(&app->ports);
    nxt_queue_init(&app->spare_ports);
    nxt_queue_init(&app->idle_ports);
    nxt_queue_init(&app->ack_waiting_req);
    nxt_queue_init(&app->requeue_req);

    nxt_str_set(&app->name, "idle-quit-test");

    /* Not reached by the steps below, so nothing frees the application. */
    app->use_count = 8;

    app->engine = &engine;
    app->max_processes = 1;
    app->max_pending_processes = 1;
    app->spare_processes = 0;
    app->idle_timeout = 0;
    app->threads = 2;

    /*
     * Marked as posted, so that the idle transition does not post the timer
     * work.  The test runs the timer itself.
     */
    app->adjust_idle_work.data = app;

    app->joint = joint;
    joint->app = app;
    joint->use_count = 1;
    joint->idle_timer.task = &engine.task;
    joint->idle_timer.log = thr->log;

    nxt_router_test_app_start_hold = 1;
    nxt_router_test_app_starts = 0;

    process = nxt_process_new(rt);
    if (nxt_slow_path(process == NULL)) {
        return 1;
    }

    process->pid = nxt_pid + 1;

    /* The main port first, as the process announces it first. */

    main_port = nxt_router_idle_quit_test_port(task, rt, process, 0);
    ctx_port = nxt_router_idle_quit_test_port(task, rt, process, 1);
    if (nxt_slow_path(main_port == NULL || ctx_port == NULL)) {
        return 1;
    }

    /*
     * The registration: nxt_router_app_port_ready() for the main port and
     * nxt_router_new_port_handler() for the other context.
     */

    main_port->app = app;
    main_port->main_app_port = main_port;
    nxt_port_hash_add(&app->port_hash, main_port);

    ctx_port->app = app;
    ctx_port->main_app_port = main_port;
    nxt_port_inc_use(main_port);
    nxt_port_hash_add(&app->port_hash, ctx_port);

    app->processes = 1;
    app->port_hash_count = 2;

    nxt_router_test_app_port_release(task, app, main_port, NXT_APR_NEW_PORT);

    if (app->idle_processes != 1 || main_port->idle_link.next == NULL) {
        nxt_log_alert(thr->log, "router idle quit test: the new process is "
                      "not idle (idle %uA)", app->idle_processes);
        return 1;
    }

    /*
     * 0. A request is posted to be sent again to this new process, and the
     * timer runs before the send (the trace of the Promela model with
     * "idle_timeout": 0).  Then the same with a request that waits in
     * ack_waiting_req.
     */

    for (step = 0; step < 2; step++) {
        nxt_thread_mutex_lock(&app->mutex);

        if (step == 0) {
            /* As nxt_router_app_resend_post() counts it. */
            app->resend_pending = 1;

        } else {
            nxt_queue_insert_tail(&app->ack_waiting_req, &waiting);
        }

        nxt_thread_mutex_unlock(&app->mutex);

        nxt_router_test_adjust_idle_timer(task, app);

        quits = nxt_router_idle_quit_test_quits(main_port, &graceful);

        if (quits != 0
            || app->idle_processes != 1
            || main_port->idle_link.next == NULL
            || !joint->idle_timer.enabled)
        {
            nxt_log_alert(thr->log, "router idle quit test: step 0.%d: the "
                          "timer stopped a process that a request waits for "
                          "(QUIT messages %ui, idle %uA, timer armed %d); "
                          "expected 0, 1, 1", step, quits,
                          app->idle_processes,
                          joint->idle_timer.enabled);
            failed = 1;
        }

        nxt_thread_mutex_lock(&app->mutex);

        if (step == 0) {
            app->resend_pending = 0;

        } else {
            nxt_queue_remove(&waiting);
        }

        nxt_thread_mutex_unlock(&app->mutex);
    }

    /* 1. The timer stops the idle process. */

    nxt_router_test_adjust_idle_timer(task, app);

    quits = nxt_router_idle_quit_test_quits(main_port, &graceful);

    if (nxt_port_hash_find(&app->port_hash, process->pid, 0) != main_port
        || main_port->app != app
        || app->processes != 1
        || app->port_hash_count != 2
        || app->idle_processes != 0
        || quits != 1
        || !graceful)
    {
        nxt_log_alert(thr->log, "router idle quit test: after the first "
                      "stop: main port in hash %d, processes %uA, readers "
                      "%uA, idle %uA, QUIT messages %ui, graceful %d; "
                      "expected 1, 1, 2, 0, 1, 1",
                      nxt_port_hash_find(&app->port_hash, process->pid, 0)
                      == main_port,
                      app->processes, app->port_hash_count,
                      app->idle_processes, quits, (int) graceful);
        failed = 1;
    }

    /*
     * 2. The other context took a request from the shared queue before it
     * read the QUIT.  The acknowledgement handler counts the request on the
     * main port and holds the port of the context; the response releases
     * both.
     */

    nxt_port_inc_use(ctx_port);

    nxt_thread_mutex_lock(&app->mutex);
    main_port->active_requests++;
    app->active_requests++;
    nxt_thread_mutex_unlock(&app->mutex);

    nxt_router_test_app_port_release(task, app, ctx_port,
                                     NXT_APR_GOT_RESPONSE);

    if (main_port->idle_link.next != NULL || app->idle_processes != 0) {
        nxt_log_alert(thr->log, "router idle quit test: a release from the "
                      "other context made the stopped process idle again "
                      "(idle %uA); expected 0", app->idle_processes);
        failed = 1;
    }

    /* 3. The timer runs again. */

    nxt_router_test_adjust_idle_timer(task, app);

    quits = nxt_router_idle_quit_test_quits(main_port, &graceful);

    if (app->processes != 1 || quits != 1) {
        nxt_log_alert(thr->log, "router idle quit test: after the second "
                      "timer run: processes %uA, QUIT messages %ui; "
                      "expected 1, 1", app->processes, quits);
        failed = 1;
    }

    /* The QUIT is not sent.  Free it and its reference to the port. */

    nxt_port_test_run_error_handler(task, main_port);
    nxt_router_idle_quit_test_drain(task, &engine);

    /*
     * 4. The application counts one request, and the process exits.  Its
     * ports close in the order of nxt_process_close_ports().  When the
     * main port closes, the other context must no longer count as a
     * reader, so the router decides to start a process.  (A request that
     * waits in ack_waiting_req goes through the #665 sweep in
     * nxt_router_app_port_close() instead, which this test does not set
     * up.)
     */

    app->active_requests = 1;

    nxt_process_close_ports(task, process);

    if (app->processes != 0
        || app->port_hash_count != 0
        || app->pending_processes != 1
        || nxt_router_test_app_starts != 1
        || !nxt_queue_is_empty(&app->ports)
        || !nxt_queue_is_empty(&app->idle_ports)
        || !nxt_queue_is_empty(&process->ports))
    {
        nxt_log_alert(thr->log, "router idle quit test: after REMOVE_PID: "
                      "processes %uA, readers %uA, pending %uA, starts %ui, "
                      "app ports empty %d, process ports empty %d; "
                      "expected 0, 0, 1, 1, 1, 1",
                      app->processes, app->port_hash_count,
                      app->pending_processes, nxt_router_test_app_starts,
                      nxt_queue_is_empty(&app->ports),
                      nxt_queue_is_empty(&process->ports));
        failed = 1;
    }

    nxt_router_test_app_start_hold = 0;

    nxt_thread_mutex_destroy(&app->mutex);
    nxt_free(engine.timers.changes);
    nxt_work_queue_cache_destroy(&engine.work_queue_cache);
    nxt_thread_mutex_destroy(&rt->processes_mutex);
    nxt_mp_destroy(mp);

    return failed;
}


nxt_int_t
nxt_router_idle_quit_test(nxt_thread_t *thr)
{
    int  status;

    nxt_thread_time_update(thr);
    nxt_log_error(NXT_LOG_NOTICE, thr->log, "router idle quit test started");

    /*
     * In a child: on the code before the fix, a step fails with ports and
     * counters in a state that this process cannot clean up.
     */

    status = nxt_test_in_child(thr, "router idle quit test",
                               nxt_router_idle_quit_test_run, thr);

    if (status != 0) {
        nxt_log_alert(thr->log, "router idle quit test failed (%d)", status);
        return NXT_ERROR;
    }

    nxt_log_error(NXT_LOG_NOTICE, thr->log, "router idle quit test passed");

    return NXT_OK;
}
