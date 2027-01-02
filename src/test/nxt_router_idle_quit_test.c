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
 *   5. A second process gets the QUIT and does not exit.  While it still
 *      runs a request, it keeps its slot past the wait, and the wait
 *      starts again when the request ends.  NXT_ROUTER_IDLE_QUIT_WAIT ms
 *      after that the timer must give its slot and both its readers back
 *      once, and start a process for a waiting request.  When the process
 *      exits at last, nothing is given back a second time.
 *   6. A request waits, and the idle process does not take it.  After
 *      NXT_ROUTER_IDLE_REQ_WAIT ms the timer must stop the process, give
 *      the slot back at once and start a process.
 *   7. A stopped process still runs a request, and another one waits.  After
 *      NXT_ROUTER_IDLE_REQ_WAIT ms the timer must give the slot back.  The
 *      process then counts as one reader, for its request only.  When it
 *      has no work left, both its ports must get a QUIT with no parameter,
 *      but only NXT_ROUTER_IDLE_QUIT_WAIT ms after it read its messages.  A
 *      waiting request, or one that the router gave up on, must not stop
 *      this QUIT.
 *   8. A message that the stopped process never reads must delay this QUIT
 *      only for a limited time.  When the queue is full, the QUIT must be
 *      sent again later.
 *   9. The millisecond clock wraps, as it does every 49 days.  All waits
 *      must be as long as usual (#1220): "idle_timeout", the wait for a
 *      request that needs the idle process, and the waits after the QUIT.
 *      A process that gets idle at the time 0 must not count as a spare one.
 */

#include <nxt_main.h>
#include <nxt_port.h>
#include <nxt_port_queue.h>
#include <nxt_runtime.h>
#include <nxt_router.h>
#include <nxt_event_engine.h>
#include "nxt_tests.h"


static nxt_uint_t  nxt_router_idle_quit_test_warnings;


static void nxt_cdecl nxt_router_idle_quit_test_log_handler(nxt_uint_t level,
    nxt_log_t *log, const char *fmt, ...);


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


/* Register an idle process with two contexts. */

static nxt_process_t *
nxt_router_idle_quit_test_process(nxt_task_t *task, nxt_runtime_t *rt,
    nxt_app_t *app, nxt_pid_t pid, nxt_port_t **ports)
{
    nxt_uint_t     i;
    nxt_process_t  *process;

    process = nxt_process_new(rt);
    if (nxt_slow_path(process == NULL)) {
        return NULL;
    }

    process->pid = pid;

    for (i = 0; i < 2; i++) {
        ports[i] = nxt_router_idle_quit_test_port(task, rt, process, i);
        if (nxt_slow_path(ports[i] == NULL)) {
            return NULL;
        }

        ports[i]->app = app;
        ports[i]->main_app_port = ports[0];
        nxt_port_hash_add(&app->port_hash, ports[i]);
    }

    nxt_port_inc_use(ports[0]);

    app->processes = 1;
    app->port_hash_count = 2;
    app->pending_processes = 0;
    nxt_router_test_app_starts = 0;

    nxt_router_test_app_port_release(task, app, ports[0], NXT_APR_NEW_PORT);

    return process;
}


/*
 * Count the warning that a new process passes "processes": {"max"}.  Pass
 * every line on to the main log, so that the test output stays readable.
 */

static void nxt_cdecl
nxt_router_idle_quit_test_log_handler(nxt_uint_t level, nxt_log_t *log,
    const char *fmt, ...)
{
    u_char   *p;
    va_list  args;
    u_char   msg[NXT_MAX_ERROR_STR];

    va_start(args, fmt);
    p = nxt_vsprintf(msg, msg + NXT_MAX_ERROR_STR - 1, fmt, args);
    va_end(args);

    *p = '\0';

    if (level == NXT_LOG_WARN
        && nxt_memstrn(msg, p, "have not exited after a QUIT",
                       nxt_length("have not exited after a QUIT"))
           != NULL)
    {
        nxt_router_idle_quit_test_warnings++;
    }

    nxt_log_error(level, &nxt_main_log, "%s", msg);
}


/*
 * The warning must be logged only when lingering processes make the
 * application pass "processes": {"max"}.  At the limit, or without lingering
 * processes, there is nothing to warn about.
 */

static int
nxt_router_idle_quit_test_max(nxt_task_t *task)
{
    int        failed;
    nxt_app_t  app;
    nxt_log_t  log = {
        NXT_LOG_WARN,
        0,
        nxt_router_idle_quit_test_log_handler,
        NULL,
        NULL
    };
    nxt_log_t  *saved_log;

    failed = 0;

    nxt_memzero(&app, sizeof(nxt_app_t));
    nxt_str_set(&app.name, "idle-quit-test");
    app.max_processes = 2;

    saved_log = task->log;
    task->log = &log;

    /* One running and one lingering process: at the limit, no warning. */

    app.processes = 1;
    app.lingering_processes = 1;
    nxt_router_idle_quit_test_warnings = 0;
    nxt_router_test_app_check_max(task, &app);

    if (nxt_router_idle_quit_test_warnings != 0) {
        nxt_log_alert(task->log, "router idle quit test: warning at the "
                      "limit (%ui); expected 0",
                      nxt_router_idle_quit_test_warnings);
        failed = 1;
    }

    /* Three running processes and no lingering one: not this warning. */

    app.processes = 3;
    app.lingering_processes = 0;
    nxt_router_idle_quit_test_warnings = 0;
    nxt_router_test_app_check_max(task, &app);

    if (nxt_router_idle_quit_test_warnings != 0) {
        nxt_log_alert(task->log, "router idle quit test: warning without a "
                      "lingering process (%ui); expected 0",
                      nxt_router_idle_quit_test_warnings);
        failed = 1;
    }

    /* Two running and one lingering: the limit is passed. */

    app.processes = 2;
    app.lingering_processes = 1;
    nxt_router_idle_quit_test_warnings = 0;
    nxt_router_test_app_check_max(task, &app);

    if (nxt_router_idle_quit_test_warnings != 1) {
        nxt_log_alert(task->log, "router idle quit test: warning when the "
                      "limit is passed (%ui); expected 1",
                      nxt_router_idle_quit_test_warnings);
        failed = 1;
    }

    /* The next start says nothing new. */

    app.processes = 3;
    nxt_router_idle_quit_test_warnings = 0;
    nxt_router_test_app_check_max(task, &app);

    if (nxt_router_idle_quit_test_warnings != 0) {
        nxt_log_alert(task->log, "router idle quit test: the warning was "
                      "repeated (%ui); expected 0",
                      nxt_router_idle_quit_test_warnings);
        failed = 1;
    }

    task->log = saved_log;

    return failed;
}


/* Check the counters of the application and the QUITs of the port, if any. */

static int
nxt_router_idle_quit_test_check(nxt_task_t *task, nxt_app_t *app,
    nxt_port_t *port, const char *step, nxt_uint_t processes,
    nxt_uint_t lingering, nxt_uint_t readers, nxt_uint_t starts,
    nxt_uint_t quits)
{
    nxt_uint_t  n;
    nxt_bool_t  graceful;

    n = (port != NULL) ? nxt_router_idle_quit_test_quits(port, &graceful) : 0;

    if (app->processes == processes
        && app->lingering_processes == lingering
        && app->port_hash_count == readers
        && nxt_router_test_app_starts == starts
        && n == quits)
    {
        return 0;
    }

    nxt_alert(task, "router idle quit test: step %s: processes %uA, "
              "lingering %uA, readers %uA, starts %ui, QUIT messages %ui; "
              "expected %ui, %ui, %ui, %ui, %ui", step, app->processes,
              app->lingering_processes, app->port_hash_count,
              nxt_router_test_app_starts, n, processes, lingering, readers,
              starts, quits);

    return 1;
}


/* Steps 6 and 7. */

static int
nxt_router_idle_quit_test_slot(nxt_task_t *task, nxt_runtime_t *rt,
    nxt_app_t *app, nxt_timers_t *timers)
{
    int                      failed;
    int                      notify;
    nxt_uint_t               i;
    nxt_bool_t               graceful;
    nxt_atomic_uint_t        nitems, quit_sent;
    nxt_port_t               *ports[2];
    nxt_process_t            *process;
    nxt_queue_link_t         waiting;
    static nxt_port_queue_t  queue;

    /* 6. */

    process = nxt_router_idle_quit_test_process(task, rt, app, nxt_pid + 3,
                                                ports);
    if (nxt_slow_path(process == NULL)) {
        return 1;
    }

    nxt_queue_insert_tail(&app->ack_waiting_req, &waiting);
    app->active_requests = 1;

    nxt_router_test_adjust_idle_timer(task, app);

    failed = nxt_router_idle_quit_test_check(task, app, ports[0],
                                             "6, at once", 1, 0, 2, 0, 0);

    timers->now += NXT_ROUTER_IDLE_REQ_WAIT;

    nxt_router_test_adjust_idle_timer(task, app);

    failed |= nxt_router_idle_quit_test_check(task, app, ports[0],
                                              "6, after the wait",
                                              0, 1, 0, 1, 1);

    nxt_process_close_ports(task, process);

    failed |= nxt_router_idle_quit_test_check(task, app, NULL,
                                              "6, after REMOVE_PID",
                                              0, 0, 0, 1, 0);

    /* 7. */

    nxt_queue_remove(&waiting);
    app->active_requests = 0;

    process = nxt_router_idle_quit_test_process(task, rt, app, nxt_pid + 4,
                                                ports);
    if (nxt_slow_path(process == NULL)) {
        return 1;
    }

    nxt_router_test_adjust_idle_timer(task, app);

    /* One request that the process took before the QUIT, one that waits. */

    ports[0]->active_requests = 1;
    app->active_requests = 2;
    nxt_queue_insert_tail(&app->ack_waiting_req, &waiting);

    timers->now += NXT_ROUTER_IDLE_REQ_WAIT / 2;

    nxt_router_test_adjust_idle_timer(task, app);

    failed |= nxt_router_idle_quit_test_check(task, app, ports[0],
                                              "7, too early", 1, 0, 2, 0, 1);

    timers->now += NXT_ROUTER_IDLE_REQ_WAIT;

    nxt_router_test_adjust_idle_timer(task, app);

    failed |= nxt_router_idle_quit_test_check(task, app, ports[0],
                                              "7, after the wait",
                                              0, 1, 1, 1, 1);

    nxt_port_inc_use(ports[1]);

    nxt_router_test_app_port_release(task, app, ports[1],
                                     NXT_APR_GOT_RESPONSE);

    failed |= nxt_router_idle_quit_test_check(task, app, ports[0],
                                              "7, after the response",
                                              0, 1, 0, 1, 1);

    /* As nxt_router_app_abandon() marks it. */
    ports[0]->detached = 1;
    ports[0]->detached_router = 1;

    queue.nitems = 1;
    ports[0]->queue = &queue;

    timers->now += NXT_ROUTER_IDLE_QUIT_WAIT;

    nxt_router_test_adjust_idle_timer(task, app);

    ports[0]->queue = NULL;

    nxt_router_test_adjust_idle_timer(task, app);

    failed |= nxt_router_idle_quit_test_check(task, app, ports[0],
                                              "7, unread message",
                                              0, 1, 0, 1, 1);

    timers->now += NXT_ROUTER_IDLE_QUIT_WAIT;

    nxt_router_test_adjust_idle_timer(task, app);
    nxt_router_test_adjust_idle_timer(task, app);

    failed |= nxt_router_idle_quit_test_check(task, app, ports[0],
                                              "7, main port", 0, 1, 0, 1, 2);
    failed |= nxt_router_idle_quit_test_check(task, app, ports[1],
                                              "7, other port",
                                              0, 1, 0, 1, 1);

    (void) nxt_router_idle_quit_test_quits(ports[1], &graceful);

    if (graceful) {
        nxt_alert(task, "router idle quit test: step 7: the second QUIT is "
                  "graceful");
        failed = 1;
    }

    nxt_queue_remove(&waiting);
    app->active_requests = 0;
    ports[0]->detached = 0;
    ports[0]->detached_router = 0;

    nxt_process_close_ports(task, process);

    failed |= nxt_router_idle_quit_test_check(task, app, NULL,
                                              "7, after REMOVE_PID",
                                              0, 0, 0, 1, 0);

    /* 8. */

    process = nxt_router_idle_quit_test_process(task, rt, app, nxt_pid + 5,
                                                ports);
    if (nxt_slow_path(process == NULL)) {
        return 1;
    }

    nxt_router_test_adjust_idle_timer(task, app);

    (void) nxt_router_idle_quit_test_quits(ports[0], &graceful);

    timers->now += NXT_ROUTER_IDLE_QUIT_WAIT;

    nxt_router_test_adjust_idle_timer(task, app);

    nxt_port_queue_init(&queue);
    (void) nxt_port_queue_send(&queue, "x", 1, &notify);
    ports[0]->queue = &queue;

    for (i = NXT_PORT_QUIT_SLOT_FREE; i < NXT_PORT_QUIT_LAST_WAIT; i++) {
        timers->now += NXT_ROUTER_IDLE_QUIT_LOOK;
        nxt_router_test_adjust_idle_timer(task, app);
    }

    timers->now += NXT_ROUTER_IDLE_QUIT_WAIT / 2;
    nxt_router_test_adjust_idle_timer(task, app);

    nitems = queue.nitems;

    /* The queue refuses the QUIT. */

    while (nxt_port_queue_send(&queue, "x", 1, &notify) == NXT_OK) {
        /* void */
    }

    timers->now += NXT_ROUTER_IDLE_QUIT_WAIT / 2;
    nxt_router_test_adjust_idle_timer(task, app);

    quit_sent = ports[0]->quit_sent;

    nxt_port_queue_init(&queue);
    (void) nxt_port_queue_send(&queue, "x", 1, &notify);

    timers->now += NXT_ROUTER_IDLE_QUIT_WAIT;
    nxt_router_test_adjust_idle_timer(task, app);

    if (nitems != 1 || quit_sent != NXT_PORT_QUIT_LAST_WAIT
        || queue.nitems != 2
        || ports[0]->quit_sent != NXT_PORT_QUIT_NORMAL_SENT)
    {
        nxt_alert(task, "router idle quit test: step 8: queue items %uA, "
                  "then %uA, quit_sent %uA, then %uA; expected 1, 2, %d, %d",
                  nitems, (nxt_atomic_uint_t) queue.nitems, quit_sent,
                  (nxt_atomic_uint_t) ports[0]->quit_sent,
                  NXT_PORT_QUIT_LAST_WAIT, NXT_PORT_QUIT_NORMAL_SENT);
        failed = 1;
    }

    ports[0]->queue = NULL;

    nxt_process_close_ports(task, process);

    return failed;
}


/* Check when the idle timer looks again. */

static int
nxt_router_idle_quit_test_delay(nxt_task_t *task, nxt_event_engine_t *engine,
    const char *step, nxt_msec_t expected)
{
    nxt_msec_t  delay;

    delay = nxt_timer_find(engine);

    if (delay == expected) {
        return 0;
    }

    nxt_alert(task, "router idle quit test: step %s: the timer looks again "
              "in %M ms; expected %M", step, delay, expected);

    return 1;
}


/* Step 9. */

static int
nxt_router_idle_quit_test_wrap(nxt_task_t *task, nxt_runtime_t *rt,
    nxt_app_t *app, nxt_event_engine_t *engine)
{
    int               failed;
    nxt_port_t        *ports[2], *idle_ports[2];
    nxt_timers_t      *timers;
    nxt_process_t     *process, *idle;
    nxt_queue_link_t  waiting;

    timers = &engine->timers;

    /* "idle_timeout" is over 10 seconds after the wrap. */

    app->idle_timeout = 15000;
    timers->now = (nxt_msec_t) -5000;

    process = nxt_router_idle_quit_test_process(task, rt, app, nxt_pid + 6,
                                                ports);
    if (nxt_slow_path(process == NULL)) {
        return 1;
    }

    nxt_router_test_adjust_idle_timer(task, app);

    failed = nxt_router_idle_quit_test_check(task, app, ports[0],
                                             "9, before wrap", 1, 0, 2, 0, 0);
    failed |= nxt_router_idle_quit_test_delay(task, engine, "9, before wrap",
                                              15000);

    timers->now += 14999;

    nxt_router_test_adjust_idle_timer(task, app);

    failed |= nxt_router_idle_quit_test_check(task, app, ports[0],
                                              "9, after the wrap",
                                              1, 0, 2, 0, 0);
    failed |= nxt_router_idle_quit_test_delay(task, engine, "9, after the wrap",
                                              1);

    timers->now += 1;

    nxt_router_test_adjust_idle_timer(task, app);

    failed |= nxt_router_idle_quit_test_check(task, app, ports[0],
                                              "9, idle_timeout",
                                              1, 0, 2, 0, 1);
    failed |= nxt_router_idle_quit_test_delay(task, engine, "9, idle_timeout",
                                              100);

    nxt_process_close_ports(task, process);

    /* The largest "idle_timeout", and a clock of another engine ahead. */

    app->idle_timeout = NXT_ROUTER_IDLE_TIMEOUT_MAX;

    process = nxt_router_idle_quit_test_process(task, rt, app, nxt_pid + 9,
                                                ports);
    if (nxt_slow_path(process == NULL)) {
        return 1;
    }

    ports[0]->idle_start = timers->now + 1000;

    nxt_router_test_adjust_idle_timer(task, app);

    failed |= nxt_router_idle_quit_test_check(task, app, ports[0],
                                              "9, the largest",
                                              1, 0, 2, 0, 0);
    failed |= nxt_router_idle_quit_test_delay(task, engine, "9, the largest",
                                              app->idle_timeout);

    /* A request waits when the timeout ends, and nobody takes it. */

    timers->now = ports[0]->idle_start + app->idle_timeout;
    nxt_queue_insert_tail(&app->ack_waiting_req, &waiting);

    nxt_router_test_adjust_idle_timer(task, app);

    failed |= nxt_router_idle_quit_test_check(task, app, ports[0],
                                              "9, its end", 1, 0, 2, 0, 0);

    timers->now += NXT_ROUTER_IDLE_REQ_WAIT;

    nxt_router_test_adjust_idle_timer(task, app);

    nxt_queue_remove(&waiting);

    failed |= nxt_router_idle_quit_test_check(task, app, ports[0],
                                              "9, after its end",
                                              0, 1, 0, 0, 1);

    nxt_process_close_ports(task, process);

    /* A request waits, and the process has not taken it yet. */

    app->idle_timeout = 0;
    timers->now = (nxt_msec_t) -1000;

    process = nxt_router_idle_quit_test_process(task, rt, app, nxt_pid + 7,
                                                ports);
    if (nxt_slow_path(process == NULL)) {
        return 1;
    }

    nxt_queue_insert_tail(&app->ack_waiting_req, &waiting);

    nxt_router_test_adjust_idle_timer(task, app);

    nxt_queue_remove(&waiting);

    failed |= nxt_router_idle_quit_test_check(task, app, ports[0],
                                              "9, request waits",
                                              1, 0, 2, 0, 0);
    failed |= nxt_router_idle_quit_test_delay(task, engine, "9, request waits",
                                              100);

    /* The QUIT is sent, and the process exits after the wrap. */

    nxt_router_test_adjust_idle_timer(task, app);

    timers->now += NXT_ROUTER_IDLE_QUIT_WAIT - 1;

    nxt_router_test_adjust_idle_timer(task, app);

    failed |= nxt_router_idle_quit_test_check(task, app, ports[0],
                                              "9, after the QUIT",
                                              1, 0, 2, 0, 1);
    failed |= nxt_router_idle_quit_test_delay(task, engine, "9, after the QUIT",
                                              100);

    timers->now += 1;

    nxt_router_test_adjust_idle_timer(task, app);

    failed |= nxt_router_idle_quit_test_check(task, app, ports[0],
                                              "9, the slot", 0, 1, 0, 0, 1);
    failed |= nxt_router_idle_quit_test_delay(task, engine, "9, the slot",
                                              NXT_ROUTER_IDLE_QUIT_LOOK);

    /* With an idle process beside it, the timer takes the sooner time. */

    ports[0]->idle_start = timers->now;
    app->idle_timeout = 15000;

    idle = nxt_router_idle_quit_test_process(task, rt, app, nxt_pid + 10,
                                             idle_ports);
    if (nxt_slow_path(idle == NULL)) {
        return 1;
    }

    nxt_router_test_adjust_idle_timer(task, app);

    failed |= nxt_router_idle_quit_test_delay(task, engine, "9, two processes",
                                              NXT_ROUTER_IDLE_QUIT_LOOK);

    app->idle_timeout = 500;

    nxt_router_test_adjust_idle_timer(task, app);

    failed |= nxt_router_idle_quit_test_delay(task, engine, "9, idle first",
                                              500);

    app->idle_timeout = 0;
    nxt_router_test_adjust_idle_timer(task, app);

    nxt_process_close_ports(task, idle);

    nxt_process_close_ports(task, process);

    /* The time 0. */

    timers->now = 0;

    process = nxt_router_idle_quit_test_process(task, rt, app, nxt_pid + 8,
                                                ports);
    if (nxt_slow_path(process == NULL)) {
        return 1;
    }

    if (nxt_queue_is_empty(&app->idle_ports) || ports[0]->idle_start == 0) {
        nxt_alert(task, "router idle quit test: step 9: an idle process "
                  "counts as a spare one at the time 0");
        failed = 1;
    }

    nxt_router_test_adjust_idle_timer(task, app);

    nxt_process_close_ports(task, process);

    return failed;
}


static int
nxt_router_idle_quit_test_run(void *data)
{
    int                 failed, step;
    nxt_mp_t            *mp;
    nxt_app_t           *app;
    nxt_bool_t          graceful;
    nxt_uint_t          quits, readers;
    nxt_task_t          *task;
    nxt_port_t          *main_port, *ctx_port;
    nxt_thread_t        *thr;
    nxt_runtime_t       *rt;
    nxt_process_t       *process;
    nxt_app_joint_t     *joint;
    nxt_queue_link_t    waiting;
    nxt_event_engine_t  engine;

    nxt_atomic_t             main_use;
    nxt_buf_t                new_port_buf;
    nxt_port_recv_msg_t      new_port_msg;
    nxt_port_msg_new_port_t  new_port;

    thr = data;
    failed = 0;

    task = thr->task;
    task->thread = thr;

    failed = nxt_router_idle_quit_test_max(task);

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

    app->processes = 1;
    app->port_hash_count = 1;

    /*
     * The NEW_PORT of the other context, through the handler itself: the
     * port is in the runtime already, so nxt_port_new_port_handler() takes
     * it as it is.  The handler must take a reference to the main port,
     * which nxt_port_release() of the context port drops.
     */

    nxt_memzero(&new_port, sizeof(nxt_port_msg_new_port_t));

    new_port.pid = process->pid;
    new_port.id = ctx_port->id;
    new_port.type = NXT_PROCESS_APP;
    new_port.max_size = 1024;
    new_port.max_share = 1024;

    nxt_memzero(&new_port_buf, sizeof(nxt_buf_t));

    new_port_buf.mem.pos = (u_char *) &new_port;
    new_port_buf.mem.free = new_port_buf.mem.pos
                            + sizeof(nxt_port_msg_new_port_t);

    nxt_memzero(&new_port_msg, sizeof(nxt_port_recv_msg_t));

    new_port_msg.buf = &new_port_buf;
    new_port_msg.fd[0] = -1;
    new_port_msg.fd[1] = -1;
    new_port_msg.port = main_port;
    new_port_msg.port_msg.pid = process->pid;

    main_use = main_port->use_count;

    nxt_router_new_port_handler(task, &new_port_msg);

    if (ctx_port->app != app
        || ctx_port->main_app_port != main_port
        || main_port->use_count != main_use + 1
        || app->port_hash_count != 2)
    {
        nxt_log_alert(thr->log, "router idle quit test: the context port "
                      "was not registered (app %p, main port %p, main port "
                      "use %d, expected %d, readers %uA); expected %p, %p, 2",
                      ctx_port->app, ctx_port->main_app_port,
                      (int) main_port->use_count, (int) main_use + 1,
                      app->port_hash_count, app, main_port);
        return 1;
    }

    /* The PORT_ACK is not sent.  Free it and its reference to the port. */

    nxt_port_test_run_error_handler(task, ctx_port);
    nxt_router_idle_quit_test_drain(task, &engine);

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
     * ack_waiting_req, one retracted into requeue_req, and with sweep
     * handlers still pending (requeue_pending): every term of
     * nxt_router_app_requests_wait().
     */

    for (step = 0; step < 4; step++) {
        nxt_thread_mutex_lock(&app->mutex);

        switch (step) {

        case 0:
            /* As nxt_router_app_resend_post() counts it. */
            app->resend_pending = 1;
            break;

        case 1:
            nxt_queue_insert_tail(&app->ack_waiting_req, &waiting);
            break;

        case 2:
            /* Retracted for a new process, as the #665 sweep parks it. */
            nxt_queue_insert_tail(&app->requeue_req, &waiting);
            break;

        default:
            /* The sweep handlers have not all run yet. */
            app->requeue_pending = 1;
            break;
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

        switch (step) {

        case 0:
            app->resend_pending = 0;
            break;

        case 3:
            app->requeue_pending = 0;
            break;

        default:
            nxt_queue_remove(&waiting);
            break;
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
     * read the QUIT.  The acknowledgement counts the request on the main
     * port and holds the port of the context; the response releases both.
     */

    app->active_requests = 1;
    nxt_router_test_app_port_take(task, app, ctx_port);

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
        || app->lingering_processes != 0
        || app->port_hash_count != 0
        || app->pending_processes != 1
        || nxt_router_test_app_starts != 1
        || !nxt_queue_is_empty(&app->ports)
        || !nxt_queue_is_empty(&app->idle_ports)
        || !nxt_queue_is_empty(&process->ports))
    {
        nxt_log_alert(thr->log, "router idle quit test: after REMOVE_PID: "
                      "processes %uA, lingering %uA, readers %uA, "
                      "pending %uA, starts %ui, app ports empty %d, process "
                      "ports empty %d; expected 0, 0, 0, 1, 1, 1, 1",
                      app->processes, app->lingering_processes,
                      app->port_hash_count,
                      app->pending_processes, nxt_router_test_app_starts,
                      nxt_queue_is_empty(&app->ports),
                      nxt_queue_is_empty(&process->ports));
        failed = 1;
    }

    /* 5. A process that does not exit after the QUIT. */

    app->active_requests = 0;
    app->pending_processes = 0;
    nxt_router_test_app_starts = 0;

    process = nxt_process_new(rt);
    if (nxt_slow_path(process == NULL)) {
        return 1;
    }

    process->pid = nxt_pid + 2;

    main_port = nxt_router_idle_quit_test_port(task, rt, process, 0);
    ctx_port = nxt_router_idle_quit_test_port(task, rt, process, 1);
    if (nxt_slow_path(main_port == NULL || ctx_port == NULL)) {
        return 1;
    }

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

    nxt_router_test_adjust_idle_timer(task, app);

    quits = nxt_router_idle_quit_test_quits(main_port, &graceful);

    if (quits != 1 || app->processes != 1
        || !joint->idle_timer.enabled)
    {
        nxt_log_alert(thr->log, "router idle quit test: step 5: QUIT "
                      "messages %ui, processes %uA, timer armed %d; expected "
                      "1, 1, 1", quits, app->processes,
                      (int) joint->idle_timer.enabled);
        failed = 1;
    }

    /* Not yet. */

    engine.timers.now += NXT_ROUTER_IDLE_QUIT_WAIT / 2;

    nxt_router_test_adjust_idle_timer(task, app);

    if (app->processes != 1 || app->port_hash_count != 2) {
        nxt_log_alert(thr->log, "router idle quit test: step 5: the slot "
                      "was given back before the wait (processes %uA, "
                      "readers %uA); expected 1, 2", app->processes,
                      app->port_hash_count);
        failed = 1;
    }

    /*
     * A request that the process took before the QUIT still runs when the
     * wait is over: the process keeps its slot.
     */

    app->active_requests = 1;
    nxt_router_test_app_port_take(task, app, ctx_port);

    engine.timers.now += NXT_ROUTER_IDLE_QUIT_WAIT;

    nxt_router_test_adjust_idle_timer(task, app);

    if (app->processes != 1
        || app->port_hash_count != 2
        || main_port->quit_sent != 1
        || !joint->idle_timer.enabled)
    {
        nxt_log_alert(thr->log, "router idle quit test: step 5: the slot of "
                      "a working process was given back (processes %uA, "
                      "readers %uA, quit_sent %uA, timer armed %d); "
                      "expected 1, 2, 1, 1", app->processes,
                      app->port_hash_count, main_port->quit_sent,
                      (int) joint->idle_timer.enabled);
        failed = 1;
    }

    /*
     * The request ends, after the deadline of the QUIT.  The wait starts
     * again from now.
     */

    nxt_router_test_app_port_release(task, app, ctx_port,
                                     NXT_APR_GOT_RESPONSE);

    engine.timers.now += NXT_ROUTER_IDLE_QUIT_WAIT / 2;

    nxt_router_test_adjust_idle_timer(task, app);

    if (main_port->active_requests != 0
        || app->processes != 1
        || app->port_hash_count != 2
        || main_port->quit_sent != 1)
    {
        nxt_log_alert(thr->log, "router idle quit test: step 5: the wait "
                      "did not start again at the end of the work (active "
                      "%uD, processes %uA, readers %uA, quit_sent %uA); "
                      "expected 0, 1, 2, 1", main_port->active_requests,
                      app->processes, app->port_hash_count,
                      main_port->quit_sent);
        failed = 1;
    }

    /* The wait is over, and a request waits. */

    engine.timers.now += NXT_ROUTER_IDLE_QUIT_WAIT;
    app->active_requests = 1;

    nxt_router_test_adjust_idle_timer(task, app);

    if (app->processes != 0
        || app->lingering_processes != 1
        || app->port_hash_count != 0
        || main_port->quit_sent != NXT_PORT_QUIT_SLOT_FREE
        || nxt_port_hash_find(&app->port_hash, process->pid, 0) != main_port
        || app->pending_processes != 1
        || nxt_router_test_app_starts != 1)
    {
        nxt_log_alert(thr->log, "router idle quit test: step 5: after the "
                      "wait: processes %uA, lingering %uA, readers %uA, "
                      "quit_sent %uA, main port in hash %d, pending %uA, "
                      "starts %ui; expected 0, 1, 0, 2, 1, 1, 1",
                      app->processes, app->lingering_processes,
                      app->port_hash_count,
                      main_port->quit_sent,
                      nxt_port_hash_find(&app->port_hash, process->pid, 0)
                      == main_port,
                      app->pending_processes, nxt_router_test_app_starts);
        failed = 1;
    }

    /*
     * The process takes that request after all.  Its ports do not count as
     * readers any more, so the request does until its response.
     */

    nxt_router_test_app_port_take(task, app, ctx_port);
    readers = app->port_hash_count;

    nxt_router_test_app_port_release(task, app, ctx_port,
                                     NXT_APR_GOT_RESPONSE);

    if (readers != 1 || app->port_hash_count != 0) {
        nxt_log_alert(thr->log, "router idle quit test: step 5: a request of "
                      "a process without a slot: readers %ui, after the "
                      "response %uA; expected 1, 0", readers,
                      app->port_hash_count);
        failed = 1;
    }

    nxt_port_test_run_error_handler(task, main_port);
    nxt_router_idle_quit_test_drain(task, &engine);

    /* The process exits at last. */

    nxt_process_close_ports(task, process);

    if (app->processes != 0
        || app->lingering_processes != 0
        || app->port_hash_count != 0
        || nxt_router_test_app_starts != 1
        || !nxt_queue_is_empty(&app->ports))
    {
        nxt_log_alert(thr->log, "router idle quit test: step 5: after "
                      "REMOVE_PID: processes %uA, lingering %uA, readers "
                      "%uA, starts %ui, app ports empty %d; expected "
                      "0, 0, 0, 1, 1", app->processes,
                      app->lingering_processes, app->port_hash_count,
                      nxt_router_test_app_starts,
                      nxt_queue_is_empty(&app->ports));
        failed = 1;
    }

    failed |= nxt_router_idle_quit_test_slot(task, rt, app, &engine.timers);
    failed |= nxt_router_idle_quit_test_wrap(task, rt, app, &engine);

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
