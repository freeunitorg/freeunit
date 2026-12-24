/*
 * Copyright (C) FreeUnit contributors.
 */

#include <nxt_main.h>
#include <nxt_event_engine.h>
#include "nxt_tests.h"


/*
 * The fd event operations of the epoll and poll engines that no other test
 * reaches: enable and disable of one side, block, oneshot, a close with a
 * change pending, and the error and hangup branches of the readiness
 * dispatch.
 *
 * The same scenarios run on each engine: the level and edge epoll engines
 * and the poll engine.  A step polls once with a zero timeout and then runs
 * the work queued by that poll, so the counts of a step are the handlers
 * queued for the event in it.  Each handler kind has its own work queue:
 * reads go to read_work_queue, writes to write_work_queue, and errors to
 * fast_work_queue.  A read or write handler found in another queue is
 * counted as misplaced.
 *
 * Where an engine differs by design, the scenario tells the engines apart.
 * A hangup without any input goes to the error handler in the epoll engines,
 * whose dispatch enqueues only the error handler, and to the read handler in
 * the poll engine, which hands an error to an active read handler.  A closed
 * descriptor is an error on every engine: poll() reports POLLNVAL, and epoll
 * fails its EPOLL_CTL_ADD.
 */


#define NXT_EVENT_ONESHOT_TEST_LEVEL  0
#define NXT_EVENT_ONESHOT_TEST_EDGE   1
#define NXT_EVENT_ONESHOT_TEST_POLL   2


typedef struct {
    const char                   *name;
    const nxt_event_interface_t  *interface;
    nxt_uint_t                   kind;

} nxt_event_oneshot_test_engine_t;


typedef struct nxt_event_oneshot_test_s  nxt_event_oneshot_test_t;

typedef nxt_int_t (*nxt_event_oneshot_test_case_fn_t)
    (nxt_event_oneshot_test_t *t);

typedef struct {
    const char                       *name;
    nxt_event_oneshot_test_case_fn_t fn;

} nxt_event_oneshot_test_case_t;


struct nxt_event_oneshot_test_s {
    nxt_thread_t                     *thr;
    nxt_event_engine_t               *engine;
    nxt_fd_event_t                   ev;
    nxt_socket_t                     fds[2];
    nxt_uint_t                       kind;

    /* The engine name and the scenario name, for the alerts. */
    const char                       *engine_name;
    const char                       *case_name;

    /* The counts of the last step. */
    nxt_uint_t                       reads;
    nxt_uint_t                       writes;
    nxt_uint_t                       errors;
    nxt_uint_t                       misplaced;
};


static nxt_uint_t  nxt_event_oneshot_test_reads;
static nxt_uint_t  nxt_event_oneshot_test_writes;
static nxt_uint_t  nxt_event_oneshot_test_errors;
static nxt_uint_t  nxt_event_oneshot_test_misplaced;

static void nxt_event_oneshot_test_read_handler(nxt_task_t *task, void *obj,
    void *data);
static void nxt_event_oneshot_test_write_handler(nxt_task_t *task, void *obj,
    void *data);
static void nxt_event_oneshot_test_error_handler(nxt_task_t *task, void *obj,
    void *data);

static nxt_int_t nxt_event_oneshot_test_run(nxt_event_oneshot_test_t *t,
    nxt_work_queue_t *wq, nxt_work_handler_t expected);
static void nxt_event_oneshot_test_step(nxt_event_oneshot_test_t *t);
static nxt_bool_t nxt_event_oneshot_test_expect(nxt_event_oneshot_test_t *t,
    nxt_uint_t reads, nxt_uint_t writes, nxt_uint_t errors,
    const char *what);
static nxt_bool_t nxt_event_oneshot_test_blocked(nxt_event_oneshot_test_t *t,
    nxt_fd_event_state_t state);
static nxt_fd_event_state_t nxt_event_oneshot_test_fired(
    nxt_event_oneshot_test_t *t);
static nxt_int_t nxt_event_oneshot_test_socketpair(nxt_event_oneshot_test_t *t);
static nxt_int_t nxt_event_oneshot_test_pipe(nxt_event_oneshot_test_t *t);
static void nxt_event_oneshot_test_init_ev(nxt_event_oneshot_test_t *t,
    nxt_socket_t fd);
static nxt_int_t nxt_event_oneshot_test_write_byte(nxt_event_oneshot_test_t *t,
    nxt_socket_t fd);
static nxt_int_t nxt_event_oneshot_test_run_case(nxt_thread_t *thr,
    const nxt_event_oneshot_test_engine_t *eng,
    const nxt_event_oneshot_test_case_t *test_case);

static nxt_int_t nxt_event_oneshot_test_read_ready(nxt_event_oneshot_test_t *t);
static nxt_int_t nxt_event_oneshot_test_write_ready(
    nxt_event_oneshot_test_t *t);
static nxt_int_t nxt_event_oneshot_test_both_sides(nxt_event_oneshot_test_t *t);
static nxt_int_t nxt_event_oneshot_test_enable_twice(
    nxt_event_oneshot_test_t *t);
static nxt_int_t nxt_event_oneshot_test_enable_both(
    nxt_event_oneshot_test_t *t);
static nxt_int_t nxt_event_oneshot_test_read_after_write(
    nxt_event_oneshot_test_t *t);
static nxt_int_t nxt_event_oneshot_test_write_after_read(
    nxt_event_oneshot_test_t *t);
static nxt_int_t nxt_event_oneshot_test_reenable_read(
    nxt_event_oneshot_test_t *t);
static nxt_int_t nxt_event_oneshot_test_reenable_write(
    nxt_event_oneshot_test_t *t);
static nxt_int_t nxt_event_oneshot_test_disabled_read(
    nxt_event_oneshot_test_t *t);
static nxt_int_t nxt_event_oneshot_test_disable_read_keeps_write(
    nxt_event_oneshot_test_t *t);
static nxt_int_t nxt_event_oneshot_test_disable_write_keeps_read(
    nxt_event_oneshot_test_t *t);
static nxt_int_t nxt_event_oneshot_test_full_disable(
    nxt_event_oneshot_test_t *t);
static nxt_int_t nxt_event_oneshot_test_disable_write_only(
    nxt_event_oneshot_test_t *t);
static nxt_int_t nxt_event_oneshot_test_close_pending(
    nxt_event_oneshot_test_t *t);
static nxt_int_t nxt_event_oneshot_test_blocked_read(
    nxt_event_oneshot_test_t *t);
static nxt_int_t nxt_event_oneshot_test_blocked_write(
    nxt_event_oneshot_test_t *t);
static nxt_int_t nxt_event_oneshot_test_block_inactive(
    nxt_event_oneshot_test_t *t);
static nxt_int_t nxt_event_oneshot_test_oneshot_read(
    nxt_event_oneshot_test_t *t);
static nxt_int_t nxt_event_oneshot_test_oneshot_write(
    nxt_event_oneshot_test_t *t);
static nxt_int_t nxt_event_oneshot_test_peer_closed(
    nxt_event_oneshot_test_t *t);
static nxt_int_t nxt_event_oneshot_test_pipe_hangup(
    nxt_event_oneshot_test_t *t);
static nxt_int_t nxt_event_oneshot_test_closed_fd(
    nxt_event_oneshot_test_t *t);


static const nxt_event_oneshot_test_engine_t
    nxt_event_oneshot_test_engines[] = {

#if (NXT_HAVE_EPOLL)
    { "epoll level", &nxt_epoll_level_engine, NXT_EVENT_ONESHOT_TEST_LEVEL },
#endif

#if (NXT_HAVE_EPOLL_EDGE)
    { "epoll edge", &nxt_epoll_edge_engine, NXT_EVENT_ONESHOT_TEST_EDGE },
#endif

    { "poll", &nxt_poll_engine, NXT_EVENT_ONESHOT_TEST_POLL },
};


static const nxt_event_oneshot_test_case_t  nxt_event_oneshot_test_cases[] = {
    { "read ready", nxt_event_oneshot_test_read_ready },
    { "write ready", nxt_event_oneshot_test_write_ready },
    { "both sides ready", nxt_event_oneshot_test_both_sides },
    { "enable twice, one event", nxt_event_oneshot_test_enable_twice },
    { "enable both sides", nxt_event_oneshot_test_enable_both },
    { "enable read after write", nxt_event_oneshot_test_read_after_write },
    { "enable write after read", nxt_event_oneshot_test_write_after_read },
    { "disabled read silent", nxt_event_oneshot_test_disabled_read },
    { "disable read keeps write",
      nxt_event_oneshot_test_disable_read_keeps_write },
    { "disable write keeps read",
      nxt_event_oneshot_test_disable_write_keeps_read },
    { "full disable silent", nxt_event_oneshot_test_full_disable },
    { "disable with write only active",
      nxt_event_oneshot_test_disable_write_only },
    { "re-enable read after disable", nxt_event_oneshot_test_reenable_read },
    { "re-enable write after disable", nxt_event_oneshot_test_reenable_write },
    { "close with a change pending", nxt_event_oneshot_test_close_pending },
    { "blocked read silent", nxt_event_oneshot_test_blocked_read },
    { "blocked write silent", nxt_event_oneshot_test_blocked_write },
    { "block of an inactive side", nxt_event_oneshot_test_block_inactive },
    { "oneshot read fires once", nxt_event_oneshot_test_oneshot_read },
    { "oneshot write fires once", nxt_event_oneshot_test_oneshot_write },
    { "closed peer reaches read handler", nxt_event_oneshot_test_peer_closed },
    { "pipe hangup", nxt_event_oneshot_test_pipe_hangup },
    { "closed descriptor reaches error handler",
      nxt_event_oneshot_test_closed_fd },
};


nxt_int_t
nxt_event_oneshot_test(nxt_thread_t *thr)
{
    nxt_int_t                          ret;
    nxt_uint_t                         i, j, nengines, ncases, failed;
    const nxt_event_oneshot_test_engine_t  *eng;

    nxt_thread_time_update(thr);
    nxt_log_error(NXT_LOG_NOTICE, thr->log, "event oneshot test started");

    thr->task->thread = thr;

    nengines = sizeof(nxt_event_oneshot_test_engines)
               / sizeof(nxt_event_oneshot_test_engine_t);
    ncases = sizeof(nxt_event_oneshot_test_cases)
             / sizeof(nxt_event_oneshot_test_case_t);

    failed = 0;

    for (i = 0; i < nengines; i++) {
        eng = &nxt_event_oneshot_test_engines[i];

        for (j = 0; j < ncases; j++) {

            ret = nxt_event_oneshot_test_run_case(thr, eng,
                                       &nxt_event_oneshot_test_cases[j]);
            if (ret != NXT_OK) {
                failed++;
            }
        }
    }

    if (failed != 0) {
        nxt_log_error(NXT_LOG_NOTICE, thr->log,
                      "event oneshot test: %ui of %ui runs failed",
                      failed, nengines * ncases);
        return NXT_ERROR;
    }

    nxt_thread_time_update(thr);
    nxt_log_error(NXT_LOG_NOTICE, thr->log, "event oneshot test passed");

    return NXT_OK;
}


/*
 * One scenario on one engine: a fresh engine, a fresh event, the scenario,
 * then the cleanup.  The cleanup disables the event before its descriptors
 * are closed.
 */

static nxt_int_t
nxt_event_oneshot_test_run_case(nxt_thread_t *thr,
    const nxt_event_oneshot_test_engine_t *eng,
    const nxt_event_oneshot_test_case_t *test_case)
{
    nxt_int_t                   ret;
    nxt_task_t                  *task;
    nxt_event_engine_t          *engine, *saved_engine;
    nxt_event_oneshot_test_t    t;

    task = thr->task;

    engine = nxt_event_engine_create(task, eng->interface, NULL, 0, 0);
    if (nxt_slow_path(engine == NULL)) {
        nxt_log_alert(thr->log, "event oneshot test: %s: no engine",
                      eng->name);
        return NXT_ERROR;
    }

    saved_engine = thr->engine;
    thr->engine = engine;

    nxt_memzero(&t, sizeof(nxt_event_oneshot_test_t));

    t.thr = thr;
    t.engine = engine;
    t.kind = eng->kind;
    t.engine_name = eng->name;
    t.case_name = test_case->name;
    t.fds[0] = -1;
    t.fds[1] = -1;

    /* Commit the engine's own changes, so the scenario counts its own. */
    nxt_event_oneshot_test_step(&t);

    ret = test_case->fn(&t);

    /* Cleanup: the event is disabled before its descriptor is closed. */

    nxt_fd_event_disable(engine, &t.ev);
    nxt_event_oneshot_test_step(&t);

    if (t.fds[0] != -1) {
        nxt_socket_close(task, t.fds[0]);
    }

    if (t.fds[1] != -1) {
        nxt_socket_close(task, t.fds[1]);
    }

    thr->engine = saved_engine;

    nxt_event_engine_free(engine);

    return ret;
}


static void
nxt_event_oneshot_test_read_handler(nxt_task_t *task, void *obj, void *data)
{
    nxt_event_oneshot_test_reads++;
}


static void
nxt_event_oneshot_test_write_handler(nxt_task_t *task, void *obj, void *data)
{
    nxt_event_oneshot_test_writes++;
}


static void
nxt_event_oneshot_test_error_handler(nxt_task_t *task, void *obj, void *data)
{
    nxt_event_oneshot_test_errors++;
}


/*
 * Run the work queued in one queue.  The expected handler of a read or write
 * queue is the event's own; the fast queue carries the error handler, and
 * epoll wraps it in its own handler first, so any handler is accepted there.
 */

static nxt_int_t
nxt_event_oneshot_test_run(nxt_event_oneshot_test_t *t, nxt_work_queue_t *wq,
    nxt_work_handler_t expected)
{
    void                *obj, *data;
    nxt_task_t          *wq_task;
    nxt_work_handler_t  handler;

    /* nxt_work_queue_pop() dereferences the head unconditionally. */

    while (wq->head != NULL) {
        handler = nxt_work_queue_pop(wq, &wq_task, &obj, &data);

        if (obj == (void *) &t->ev && expected != NULL && handler != expected)
        {
            nxt_event_oneshot_test_misplaced++;
        }

        if (handler != NULL) {
            handler(wq_task != NULL ? wq_task : t->thr->task, obj, data);
        }
    }

    return NXT_OK;
}


/* Poll once with no timeout, then run what the poll queued. */

static void
nxt_event_oneshot_test_step(nxt_event_oneshot_test_t *t)
{
    nxt_event_oneshot_test_reads = 0;
    nxt_event_oneshot_test_writes = 0;
    nxt_event_oneshot_test_errors = 0;
    nxt_event_oneshot_test_misplaced = 0;

    t->engine->event.poll(t->engine, 0);

    (void) nxt_event_oneshot_test_run(t, &t->engine->read_work_queue,
                                      nxt_event_oneshot_test_read_handler);
    (void) nxt_event_oneshot_test_run(t, &t->engine->write_work_queue,
                                      nxt_event_oneshot_test_write_handler);
    (void) nxt_event_oneshot_test_run(t, &t->engine->fast_work_queue, NULL);

    t->reads = nxt_event_oneshot_test_reads;
    t->writes = nxt_event_oneshot_test_writes;
    t->errors = nxt_event_oneshot_test_errors;
    t->misplaced = nxt_event_oneshot_test_misplaced;
}


static nxt_bool_t
nxt_event_oneshot_test_expect(nxt_event_oneshot_test_t *t, nxt_uint_t reads,
    nxt_uint_t writes, nxt_uint_t errors, const char *what)
{
    if (t->reads == reads && t->writes == writes && t->errors == errors
        && t->misplaced == 0)
    {
        return 1;
    }

    nxt_log_alert(t->thr->log,
                  "event oneshot test: %s, %s: %s: read %ui write %ui "
                  "error %ui misplaced %ui, expected %ui %ui %ui 0",
                  t->engine_name, t->case_name, what, t->reads, t->writes,
                  t->errors, t->misplaced, reads, writes, errors);

    return 0;
}


static nxt_int_t
nxt_event_oneshot_test_socketpair(nxt_event_oneshot_test_t *t)
{
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, t->fds) != 0) {
        nxt_log_alert(t->thr->log, "event oneshot test: socketpair failed");
        return NXT_ERROR;
    }

    return NXT_OK;
}


static nxt_int_t
nxt_event_oneshot_test_pipe(nxt_event_oneshot_test_t *t)
{
    if (pipe(t->fds) != 0) {
        nxt_log_alert(t->thr->log, "event oneshot test: pipe failed");
        return NXT_ERROR;
    }

    return NXT_OK;
}


static void
nxt_event_oneshot_test_init_ev(nxt_event_oneshot_test_t *t, nxt_socket_t fd)
{
    t->ev.fd = fd;
    t->ev.task = t->thr->task;
    t->ev.log = t->thr->log;
    t->ev.read_work_queue = &t->engine->read_work_queue;
    t->ev.write_work_queue = &t->engine->write_work_queue;
    t->ev.read_handler = nxt_event_oneshot_test_read_handler;
    t->ev.write_handler = nxt_event_oneshot_test_write_handler;
    t->ev.error_handler = nxt_event_oneshot_test_error_handler;
}


static nxt_int_t
nxt_event_oneshot_test_write_byte(nxt_event_oneshot_test_t *t,
    nxt_socket_t fd)
{
    if (write(fd, "x", 1) != 1) {
        nxt_log_alert(t->thr->log, "event oneshot test: write failed");
        return NXT_ERROR;
    }

    return NXT_OK;
}


/*
 * Fresh socket pair, event on the first end, enabled for reading.  Nothing
 * is ready yet, so the first step is silent.  Then one byte from the peer
 * makes the event readable.
 */

static nxt_int_t
nxt_event_oneshot_test_read_ready(nxt_event_oneshot_test_t *t)
{
    if (nxt_event_oneshot_test_socketpair(t) != NXT_OK) {
        return NXT_ERROR;
    }

    nxt_event_oneshot_test_init_ev(t, t->fds[0]);

    nxt_fd_event_enable_read(t->engine, &t->ev);

    nxt_event_oneshot_test_step(t);

    if (!nxt_event_oneshot_test_expect(t, 0, 0, 0,
                                       "enabled, nothing to read"))
    {
        return NXT_ERROR;
    }

    if (nxt_event_oneshot_test_write_byte(t, t->fds[1]) != NXT_OK) {
        return NXT_ERROR;
    }

    nxt_event_oneshot_test_step(t);

    if (!nxt_event_oneshot_test_expect(t, 1, 0, 0, "one byte to read")) {
        return NXT_ERROR;
    }

    return NXT_OK;
}


/* A new socket is writable at once, so the first enabled step queues it. */

static nxt_int_t
nxt_event_oneshot_test_write_ready(nxt_event_oneshot_test_t *t)
{
    if (nxt_event_oneshot_test_socketpair(t) != NXT_OK) {
        return NXT_ERROR;
    }

    nxt_event_oneshot_test_init_ev(t, t->fds[0]);

    nxt_fd_event_enable_write(t->engine, &t->ev);

    nxt_event_oneshot_test_step(t);

    if (!nxt_event_oneshot_test_expect(t, 0, 1, 0, "writable")) {
        return NXT_ERROR;
    }

    return NXT_OK;
}


/* Both sides enabled: the read and the write each go to their own queue. */

static nxt_int_t
nxt_event_oneshot_test_both_sides(nxt_event_oneshot_test_t *t)
{
    if (nxt_event_oneshot_test_socketpair(t) != NXT_OK) {
        return NXT_ERROR;
    }

    nxt_event_oneshot_test_init_ev(t, t->fds[0]);

    nxt_fd_event_enable_read(t->engine, &t->ev);
    nxt_fd_event_enable_write(t->engine, &t->ev);

    if (nxt_event_oneshot_test_write_byte(t, t->fds[1]) != NXT_OK) {
        return NXT_ERROR;
    }

    nxt_event_oneshot_test_step(t);

    if (!nxt_event_oneshot_test_expect(t, 1, 1, 0, "both sides ready")) {
        return NXT_ERROR;
    }

    return NXT_OK;
}


/*
 * A second enable of a side that is active must not add a second event:
 * one byte gives one read handler.
 */

static nxt_int_t
nxt_event_oneshot_test_enable_twice(nxt_event_oneshot_test_t *t)
{
    if (nxt_event_oneshot_test_socketpair(t) != NXT_OK) {
        return NXT_ERROR;
    }

    nxt_event_oneshot_test_init_ev(t, t->fds[0]);

    nxt_fd_event_enable_read(t->engine, &t->ev);
    nxt_fd_event_enable_read(t->engine, &t->ev);

    if (nxt_event_oneshot_test_write_byte(t, t->fds[1]) != NXT_OK) {
        return NXT_ERROR;
    }

    nxt_event_oneshot_test_step(t);

    if (!nxt_event_oneshot_test_expect(t, 1, 0, 0, "read enabled twice")) {
        return NXT_ERROR;
    }

    return NXT_OK;
}


/*
 * The engine's enable entry point, which sets both sides at once: one byte
 * and the empty socket give one read and one write.
 */

static nxt_int_t
nxt_event_oneshot_test_enable_both(nxt_event_oneshot_test_t *t)
{
    if (nxt_event_oneshot_test_socketpair(t) != NXT_OK) {
        return NXT_ERROR;
    }

    nxt_event_oneshot_test_init_ev(t, t->fds[0]);

    t->engine->event.enable(t->engine, &t->ev);

    if (t->ev.read != NXT_EVENT_ACTIVE || t->ev.write != NXT_EVENT_ACTIVE) {
        nxt_log_alert(t->thr->log,
                      "event oneshot test: %s, %s: states read %d write %d "
                      "after enable", t->engine_name, t->case_name,
                      (int) t->ev.read, (int) t->ev.write);
        return NXT_ERROR;
    }

    if (nxt_event_oneshot_test_write_byte(t, t->fds[1]) != NXT_OK) {
        return NXT_ERROR;
    }

    nxt_event_oneshot_test_step(t);

    if (!nxt_event_oneshot_test_expect(t, 1, 1, 0, "both sides enabled")) {
        return NXT_ERROR;
    }

    return NXT_OK;
}


/* A read disabled with the byte waiting: the read handler is not queued. */

static nxt_int_t
nxt_event_oneshot_test_disabled_read(nxt_event_oneshot_test_t *t)
{
    if (nxt_event_oneshot_test_socketpair(t) != NXT_OK) {
        return NXT_ERROR;
    }

    nxt_event_oneshot_test_init_ev(t, t->fds[0]);

    nxt_fd_event_enable_read(t->engine, &t->ev);

    nxt_event_oneshot_test_step(t);

    nxt_fd_event_disable_read(t->engine, &t->ev);

    if (t->ev.read != NXT_EVENT_INACTIVE) {
        nxt_log_alert(t->thr->log,
                      "event oneshot test: %s, %s: read state %d after a "
                      "disable", t->engine_name, t->case_name,
                      (int) t->ev.read);
        return NXT_ERROR;
    }

    if (nxt_event_oneshot_test_write_byte(t, t->fds[1]) != NXT_OK) {
        return NXT_ERROR;
    }

    nxt_event_oneshot_test_step(t);

    if (!nxt_event_oneshot_test_expect(t, 0, 0, 0, "read disabled")) {
        return NXT_ERROR;
    }

    return NXT_OK;
}


/*
 * Disabling the read leaves the write armed.  The socket is writable, so the
 * second step still queues the write, and the byte waiting for the read does
 * not.
 */

static nxt_int_t
nxt_event_oneshot_test_disable_read_keeps_write(nxt_event_oneshot_test_t *t)
{
    if (nxt_event_oneshot_test_socketpair(t) != NXT_OK) {
        return NXT_ERROR;
    }

    nxt_event_oneshot_test_init_ev(t, t->fds[0]);

    nxt_fd_event_enable_read(t->engine, &t->ev);
    nxt_fd_event_enable_write(t->engine, &t->ev);

    nxt_event_oneshot_test_step(t);

    if (!nxt_event_oneshot_test_expect(t, 0, 1, 0, "writable before disable")) {
        return NXT_ERROR;
    }

    if (nxt_event_oneshot_test_write_byte(t, t->fds[1]) != NXT_OK) {
        return NXT_ERROR;
    }

    nxt_fd_event_disable_read(t->engine, &t->ev);

    if (t->ev.read != NXT_EVENT_INACTIVE || t->ev.write != NXT_EVENT_ACTIVE) {
        nxt_log_alert(t->thr->log,
                      "event oneshot test: %s, %s: states read %d write %d "
                      "after disable of read", t->engine_name, t->case_name,
                      (int) t->ev.read, (int) t->ev.write);
        return NXT_ERROR;
    }

    nxt_event_oneshot_test_step(t);

    if (!nxt_event_oneshot_test_expect(t, 0, 1, 0, "write kept after read off"))
    {
        return NXT_ERROR;
    }

    return NXT_OK;
}


/* The mirror of the case above: the read stays armed after the write goes. */

static nxt_int_t
nxt_event_oneshot_test_disable_write_keeps_read(nxt_event_oneshot_test_t *t)
{
    if (nxt_event_oneshot_test_socketpair(t) != NXT_OK) {
        return NXT_ERROR;
    }

    nxt_event_oneshot_test_init_ev(t, t->fds[0]);

    nxt_fd_event_enable_read(t->engine, &t->ev);
    nxt_fd_event_enable_write(t->engine, &t->ev);

    nxt_event_oneshot_test_step(t);

    if (!nxt_event_oneshot_test_expect(t, 0, 1, 0, "writable before disable")) {
        return NXT_ERROR;
    }

    if (nxt_event_oneshot_test_write_byte(t, t->fds[1]) != NXT_OK) {
        return NXT_ERROR;
    }

    nxt_fd_event_disable_write(t->engine, &t->ev);

    if (t->ev.write != NXT_EVENT_INACTIVE || t->ev.read != NXT_EVENT_ACTIVE) {
        nxt_log_alert(t->thr->log,
                      "event oneshot test: %s, %s: states read %d write %d "
                      "after disable of write", t->engine_name, t->case_name,
                      (int) t->ev.read, (int) t->ev.write);
        return NXT_ERROR;
    }

    nxt_event_oneshot_test_step(t);

    if (!nxt_event_oneshot_test_expect(t, 1, 0, 0, "read kept after write off"))
    {
        return NXT_ERROR;
    }

    return NXT_OK;
}


/* A full disable of an event with both sides armed: nothing fires after. */

static nxt_int_t
nxt_event_oneshot_test_full_disable(nxt_event_oneshot_test_t *t)
{
    if (nxt_event_oneshot_test_socketpair(t) != NXT_OK) {
        return NXT_ERROR;
    }

    nxt_event_oneshot_test_init_ev(t, t->fds[0]);

    nxt_fd_event_enable_read(t->engine, &t->ev);
    nxt_fd_event_enable_write(t->engine, &t->ev);

    nxt_event_oneshot_test_step(t);

    if (!nxt_event_oneshot_test_expect(t, 0, 1, 0, "writable before disable")) {
        return NXT_ERROR;
    }

    if (nxt_event_oneshot_test_write_byte(t, t->fds[1]) != NXT_OK) {
        return NXT_ERROR;
    }

    nxt_fd_event_disable(t->engine, &t->ev);

    if (t->ev.read != NXT_EVENT_INACTIVE || t->ev.write != NXT_EVENT_INACTIVE) {
        nxt_log_alert(t->thr->log,
                      "event oneshot test: %s, %s: states read %d write %d "
                      "after a full disable", t->engine_name, t->case_name,
                      (int) t->ev.read, (int) t->ev.write);
        return NXT_ERROR;
    }

    nxt_event_oneshot_test_step(t);

    if (!nxt_event_oneshot_test_expect(t, 0, 0, 0, "fully disabled")) {
        return NXT_ERROR;
    }

    return NXT_OK;
}


/*
 * A full disable with only the write side active.  The change must still
 * remove the descriptor: the write is not queued afterwards.
 */

static nxt_int_t
nxt_event_oneshot_test_disable_write_only(nxt_event_oneshot_test_t *t)
{
    if (nxt_event_oneshot_test_socketpair(t) != NXT_OK) {
        return NXT_ERROR;
    }

    nxt_event_oneshot_test_init_ev(t, t->fds[0]);

    nxt_fd_event_enable_write(t->engine, &t->ev);

    nxt_fd_event_disable(t->engine, &t->ev);

    if (t->ev.read != NXT_EVENT_INACTIVE || t->ev.write != NXT_EVENT_INACTIVE) {
        nxt_log_alert(t->thr->log,
                      "event oneshot test: %s, %s: states read %d write %d "
                      "after a disable", t->engine_name, t->case_name,
                      (int) t->ev.read, (int) t->ev.write);
        return NXT_ERROR;
    }

    nxt_event_oneshot_test_step(t);

    if (!nxt_event_oneshot_test_expect(t, 0, 0, 0, "write-only disabled")) {
        return NXT_ERROR;
    }

    return NXT_OK;
}


/*
 * nxt_fd_event_close() reports whether a change is pending, so that the
 * caller defers the close until the change is committed.  An event with
 * nothing registered has no change; one with a write side registered does.
 */

static nxt_int_t
nxt_event_oneshot_test_close_pending(nxt_event_oneshot_test_t *t)
{
    if (nxt_event_oneshot_test_socketpair(t) != NXT_OK) {
        return NXT_ERROR;
    }

    nxt_event_oneshot_test_init_ev(t, t->fds[0]);

    if (nxt_fd_event_close(t->engine, &t->ev) != 0) {
        nxt_log_alert(t->thr->log,
                      "event oneshot test: %s, %s: a close of an event with "
                      "nothing registered reported a change",
                      t->engine_name, t->case_name);
        return NXT_ERROR;
    }

    nxt_fd_event_enable_write(t->engine, &t->ev);

    if (nxt_fd_event_close(t->engine, &t->ev) == 0) {
        nxt_log_alert(t->thr->log,
                      "event oneshot test: %s, %s: a close with the write "
                      "side registered reported no change",
                      t->engine_name, t->case_name);
        return NXT_ERROR;
    }

    if (t->ev.read != NXT_EVENT_INACTIVE || t->ev.write != NXT_EVENT_INACTIVE) {
        nxt_log_alert(t->thr->log,
                      "event oneshot test: %s, %s: states read %d write %d "
                      "after a close", t->engine_name, t->case_name,
                      (int) t->ev.read, (int) t->ev.write);
        return NXT_ERROR;
    }

    nxt_event_oneshot_test_step(t);

    if (!nxt_event_oneshot_test_expect(t, 0, 0, 0, "closed, change committed"))
    {
        return NXT_ERROR;
    }

    return NXT_OK;
}


/*
 * The state a one-shot side has after it fired.  The epoll engines keep it as
 * DISABLED, which stays in the kernel set, disarmed.  The poll engine drops
 * the side from its set and leaves it inactive.
 */

static nxt_fd_event_state_t
nxt_event_oneshot_test_fired(nxt_event_oneshot_test_t *t)
{
    if (t->kind == NXT_EVENT_ONESHOT_TEST_POLL) {
        return NXT_EVENT_INACTIVE;
    }

    return NXT_EVENT_DISABLED;
}


/*
 * The state of a blocked side.  The epoll engines keep it as BLOCKED, which
 * is not active.  The poll engine has no blocked state: a block removes the
 * side from its set, as a disable does, so the side is inactive.
 */

static nxt_bool_t
nxt_event_oneshot_test_blocked(nxt_event_oneshot_test_t *t,
    nxt_fd_event_state_t state)
{
    if (nxt_fd_event_is_active(state)) {
        return 0;
    }

    if (t->kind == NXT_EVENT_ONESHOT_TEST_POLL) {
        return state == NXT_EVENT_INACTIVE;
    }

    return state == NXT_EVENT_BLOCKED;
}


/*
 * A blocked read: the byte that arrives while it is blocked is not queued.
 * Enabling the read again then makes the next byte queue the read.  The
 * edge engine does not report the byte that was already consumed, so only
 * the new byte is counted.
 */

static nxt_int_t
nxt_event_oneshot_test_blocked_read(nxt_event_oneshot_test_t *t)
{
    if (nxt_event_oneshot_test_socketpair(t) != NXT_OK) {
        return NXT_ERROR;
    }

    nxt_event_oneshot_test_init_ev(t, t->fds[0]);

    nxt_fd_event_enable_read(t->engine, &t->ev);

    nxt_event_oneshot_test_step(t);

    nxt_fd_event_block_read(t->engine, &t->ev);

    if (!nxt_event_oneshot_test_blocked(t, t->ev.read)) {
        nxt_log_alert(t->thr->log,
                      "event oneshot test: %s, %s: read state %d after a block",
                      t->engine_name, t->case_name, (int) t->ev.read);
        return NXT_ERROR;
    }

    if (nxt_event_oneshot_test_write_byte(t, t->fds[1]) != NXT_OK) {
        return NXT_ERROR;
    }

    nxt_event_oneshot_test_step(t);

    if (!nxt_event_oneshot_test_expect(t, 0, 0, 0, "read blocked")) {
        return NXT_ERROR;
    }

    nxt_fd_event_enable_read(t->engine, &t->ev);

    if (nxt_event_oneshot_test_write_byte(t, t->fds[1]) != NXT_OK) {
        return NXT_ERROR;
    }

    nxt_event_oneshot_test_step(t);

    if (!nxt_event_oneshot_test_expect(t, 1, 0, 0, "read enabled again")) {
        return NXT_ERROR;
    }

    return NXT_OK;
}


/* A blocked write: a writable socket queues nothing while it is blocked. */

static nxt_int_t
nxt_event_oneshot_test_blocked_write(nxt_event_oneshot_test_t *t)
{
    if (nxt_event_oneshot_test_socketpair(t) != NXT_OK) {
        return NXT_ERROR;
    }

    nxt_event_oneshot_test_init_ev(t, t->fds[0]);

    nxt_fd_event_enable_write(t->engine, &t->ev);
    nxt_fd_event_block_write(t->engine, &t->ev);

    if (!nxt_event_oneshot_test_blocked(t, t->ev.write)) {
        nxt_log_alert(t->thr->log,
                      "event oneshot test: %s, %s: write state %d after a "
                      "block", t->engine_name, t->case_name, (int) t->ev.write);
        return NXT_ERROR;
    }

    nxt_event_oneshot_test_step(t);

    if (!nxt_event_oneshot_test_expect(t, 0, 0, 0, "write blocked")) {
        return NXT_ERROR;
    }

    return NXT_OK;
}


/*
 * The engine's block entry points are called directly: the macros check the
 * state first, and the engines must not depend on that.  A block of a side
 * that is inactive changes nothing and queues no change.
 */

static nxt_int_t
nxt_event_oneshot_test_block_inactive(nxt_event_oneshot_test_t *t)
{
    if (nxt_event_oneshot_test_socketpair(t) != NXT_OK) {
        return NXT_ERROR;
    }

    nxt_event_oneshot_test_init_ev(t, t->fds[0]);

    t->engine->event.block_read(t->engine, &t->ev);
    t->engine->event.block_write(t->engine, &t->ev);

    if (t->ev.read != NXT_EVENT_INACTIVE || t->ev.write != NXT_EVENT_INACTIVE) {
        nxt_log_alert(t->thr->log,
                      "event oneshot test: %s, %s: a block of an inactive "
                      "side set read %d write %d", t->engine_name,
                      t->case_name, (int) t->ev.read, (int) t->ev.write);
        return NXT_ERROR;
    }

    nxt_event_oneshot_test_step(t);

    if (!nxt_event_oneshot_test_expect(t, 0, 0, 0, "block of inactive sides"))
    {
        return NXT_ERROR;
    }

    return NXT_OK;
}


/*
 * A one-shot read fires for the first byte and then stays silent, even with
 * data still unread.  A new oneshot arms it again, and the unread data fires
 * it once more.
 */

static nxt_int_t
nxt_event_oneshot_test_oneshot_read(nxt_event_oneshot_test_t *t)
{
    if (nxt_event_oneshot_test_socketpair(t) != NXT_OK) {
        return NXT_ERROR;
    }

    nxt_event_oneshot_test_init_ev(t, t->fds[0]);

    nxt_fd_event_oneshot_read(t->engine, &t->ev);

    if (t->ev.read != NXT_EVENT_ONESHOT) {
        nxt_log_alert(t->thr->log,
                      "event oneshot test: %s, %s: read state %d after a "
                      "oneshot", t->engine_name, t->case_name,
                      (int) t->ev.read);
        return NXT_ERROR;
    }

    if (nxt_event_oneshot_test_write_byte(t, t->fds[1]) != NXT_OK) {
        return NXT_ERROR;
    }

    nxt_event_oneshot_test_step(t);

    if (!nxt_event_oneshot_test_expect(t, 1, 0, 0, "oneshot fires")) {
        return NXT_ERROR;
    }

    if (t->ev.read != nxt_event_oneshot_test_fired(t)) {
        nxt_log_alert(t->thr->log,
                      "event oneshot test: %s, %s: read state %d after the "
                      "fire", t->engine_name, t->case_name, (int) t->ev.read);
        return NXT_ERROR;
    }

    nxt_event_oneshot_test_step(t);

    if (!nxt_event_oneshot_test_expect(t, 0, 0, 0, "oneshot fired once")) {
        return NXT_ERROR;
    }

    if (nxt_event_oneshot_test_write_byte(t, t->fds[1]) != NXT_OK) {
        return NXT_ERROR;
    }

    nxt_event_oneshot_test_step(t);

    if (!nxt_event_oneshot_test_expect(t, 0, 0, 0, "oneshot not armed")) {
        return NXT_ERROR;
    }

    nxt_fd_event_oneshot_read(t->engine, &t->ev);

    nxt_event_oneshot_test_step(t);

    if (!nxt_event_oneshot_test_expect(t, 1, 0, 0, "oneshot armed again")) {
        return NXT_ERROR;
    }

    nxt_event_oneshot_test_step(t);

    if (!nxt_event_oneshot_test_expect(t, 0, 0, 0,
                                       "second re-arm fired once"))
    {
        return NXT_ERROR;
    }

    return NXT_OK;
}


/* The write side of the case above: the socket is writable at once. */

static nxt_int_t
nxt_event_oneshot_test_oneshot_write(nxt_event_oneshot_test_t *t)
{
    if (nxt_event_oneshot_test_socketpair(t) != NXT_OK) {
        return NXT_ERROR;
    }

    nxt_event_oneshot_test_init_ev(t, t->fds[0]);

    nxt_fd_event_oneshot_write(t->engine, &t->ev);

    if (t->ev.write != NXT_EVENT_ONESHOT) {
        nxt_log_alert(t->thr->log,
                      "event oneshot test: %s, %s: write state %d after a "
                      "oneshot", t->engine_name, t->case_name,
                      (int) t->ev.write);
        return NXT_ERROR;
    }

    nxt_event_oneshot_test_step(t);

    if (!nxt_event_oneshot_test_expect(t, 0, 1, 0, "oneshot fires")) {
        return NXT_ERROR;
    }

    nxt_event_oneshot_test_step(t);

    if (!nxt_event_oneshot_test_expect(t, 0, 0, 0, "oneshot fired once")) {
        return NXT_ERROR;
    }

    nxt_fd_event_oneshot_write(t->engine, &t->ev);

    nxt_event_oneshot_test_step(t);

    if (!nxt_event_oneshot_test_expect(t, 0, 1, 0, "oneshot armed again")) {
        return NXT_ERROR;
    }

    nxt_event_oneshot_test_step(t);

    if (!nxt_event_oneshot_test_expect(t, 0, 0, 0,
                                       "second re-arm fired once"))
    {
        return NXT_ERROR;
    }

    return NXT_OK;
}


/*
 * The peer closes with the read enabled.  The end of the stream is a read:
 * every engine queues the read handler, and none the error handler.  The
 * edge engine also records the peer's shutdown in epoll_eof.
 */

static nxt_int_t
nxt_event_oneshot_test_peer_closed(nxt_event_oneshot_test_t *t)
{
    if (nxt_event_oneshot_test_socketpair(t) != NXT_OK) {
        return NXT_ERROR;
    }

    nxt_event_oneshot_test_init_ev(t, t->fds[0]);

    nxt_fd_event_enable_read(t->engine, &t->ev);

    nxt_event_oneshot_test_step(t);

    if (!nxt_event_oneshot_test_expect(t, 0, 0, 0, "peer open")) {
        return NXT_ERROR;
    }

    nxt_socket_close(t->thr->task, t->fds[1]);
    t->fds[1] = -1;

    nxt_event_oneshot_test_step(t);

    if (!nxt_event_oneshot_test_expect(t, 1, 0, 0, "peer closed")) {
        return NXT_ERROR;
    }

#if (NXT_HAVE_EPOLL_EDGE)

    if (t->kind == NXT_EVENT_ONESHOT_TEST_EDGE && t->ev.epoll_eof != 1) {
        nxt_log_alert(t->thr->log,
                      "event oneshot test: %s, %s: epoll_eof %d after the "
                      "peer closed", t->engine_name, t->case_name,
                      (int) t->ev.epoll_eof);
        return NXT_ERROR;
    }

#endif

    return NXT_OK;
}


/* Write enabled first, then read: the read side is added to a live event. */

static nxt_int_t
nxt_event_oneshot_test_read_after_write(nxt_event_oneshot_test_t *t)
{
    if (nxt_event_oneshot_test_socketpair(t) != NXT_OK) {
        return NXT_ERROR;
    }

    nxt_event_oneshot_test_init_ev(t, t->fds[0]);

    nxt_fd_event_enable_write(t->engine, &t->ev);

    nxt_event_oneshot_test_step(t);

    if (!nxt_event_oneshot_test_expect(t, 0, 1, 0, "writable")) {
        return NXT_ERROR;
    }

    nxt_fd_event_enable_read(t->engine, &t->ev);

    if (nxt_event_oneshot_test_write_byte(t, t->fds[1]) != NXT_OK) {
        return NXT_ERROR;
    }

    nxt_event_oneshot_test_step(t);

    if (!nxt_event_oneshot_test_expect(t, 1, 1, 0, "read added to write")) {
        return NXT_ERROR;
    }

    return NXT_OK;
}


/* The mirror of the case above: read enabled first, then the write. */

static nxt_int_t
nxt_event_oneshot_test_write_after_read(nxt_event_oneshot_test_t *t)
{
    if (nxt_event_oneshot_test_socketpair(t) != NXT_OK) {
        return NXT_ERROR;
    }

    nxt_event_oneshot_test_init_ev(t, t->fds[0]);

    nxt_fd_event_enable_read(t->engine, &t->ev);

    nxt_event_oneshot_test_step(t);

    if (!nxt_event_oneshot_test_expect(t, 0, 0, 0, "nothing to read")) {
        return NXT_ERROR;
    }

    nxt_fd_event_enable_write(t->engine, &t->ev);

    if (nxt_event_oneshot_test_write_byte(t, t->fds[1]) != NXT_OK) {
        return NXT_ERROR;
    }

    nxt_event_oneshot_test_step(t);

    if (!nxt_event_oneshot_test_expect(t, 1, 1, 0, "write added to read")) {
        return NXT_ERROR;
    }

    return NXT_OK;
}


/*
 * A side disabled and enabled again, with the other side untouched: the
 * descriptor must come back into the set, and the enable must not fail on
 * a descriptor the engine still holds.
 */

static nxt_int_t
nxt_event_oneshot_test_reenable_read(nxt_event_oneshot_test_t *t)
{
    if (nxt_event_oneshot_test_socketpair(t) != NXT_OK) {
        return NXT_ERROR;
    }

    nxt_event_oneshot_test_init_ev(t, t->fds[0]);

    nxt_fd_event_enable_read(t->engine, &t->ev);

    nxt_event_oneshot_test_step(t);

    nxt_fd_event_disable_read(t->engine, &t->ev);
    nxt_fd_event_enable_read(t->engine, &t->ev);

    if (nxt_event_oneshot_test_write_byte(t, t->fds[1]) != NXT_OK) {
        return NXT_ERROR;
    }

    nxt_event_oneshot_test_step(t);

    if (!nxt_event_oneshot_test_expect(t, 1, 0, 0, "read re-enabled")) {
        return NXT_ERROR;
    }

    return NXT_OK;
}


static nxt_int_t
nxt_event_oneshot_test_reenable_write(nxt_event_oneshot_test_t *t)
{
    if (nxt_event_oneshot_test_socketpair(t) != NXT_OK) {
        return NXT_ERROR;
    }

    nxt_event_oneshot_test_init_ev(t, t->fds[0]);

    nxt_fd_event_enable_write(t->engine, &t->ev);

    nxt_event_oneshot_test_step(t);

    nxt_fd_event_disable_write(t->engine, &t->ev);
    nxt_fd_event_enable_write(t->engine, &t->ev);

    nxt_event_oneshot_test_step(t);

    if (!nxt_event_oneshot_test_expect(t, 0, 1, 0, "write re-enabled")) {
        return NXT_ERROR;
    }

    return NXT_OK;
}


/*
 * A pipe whose write end is closed, with no data left: a hangup with no
 * input.  The epoll engines enqueue only the error handler for it, which
 * then clears both sides.  The poll engine hands the hangup to the active
 * read handler instead, so the read is the one that fires.
 */

static nxt_int_t
nxt_event_oneshot_test_pipe_hangup(nxt_event_oneshot_test_t *t)
{
    if (nxt_event_oneshot_test_pipe(t) != NXT_OK) {
        return NXT_ERROR;
    }

    nxt_event_oneshot_test_init_ev(t, t->fds[0]);

    /*
     * No write handler: only the read handler can take a hangup, so the
     * poll engine must reach it through the read side alone.
     */

    t->ev.write_handler = NULL;

    nxt_fd_event_enable_read(t->engine, &t->ev);

    nxt_event_oneshot_test_step(t);

    if (!nxt_event_oneshot_test_expect(t, 0, 0, 0, "writer open")) {
        return NXT_ERROR;
    }

    nxt_socket_close(t->thr->task, t->fds[1]);
    t->fds[1] = -1;

    nxt_event_oneshot_test_step(t);

    if (t->kind == NXT_EVENT_ONESHOT_TEST_POLL) {
        if (!nxt_event_oneshot_test_expect(t, 1, 0, 0, "hangup to read")) {
            return NXT_ERROR;
        }

        return NXT_OK;
    }

    if (!nxt_event_oneshot_test_expect(t, 0, 0, 1, "hangup to error")) {
        return NXT_ERROR;
    }

    if (t->ev.read != NXT_EVENT_INACTIVE || t->ev.write != NXT_EVENT_INACTIVE) {
        nxt_log_alert(t->thr->log,
                      "event oneshot test: %s, %s: states read %d write %d "
                      "after the error handler", t->engine_name, t->case_name,
                      (int) t->ev.read, (int) t->ev.write);
        return NXT_ERROR;
    }

    return NXT_OK;
}


/*
 * A descriptor closed while enabled, then the engine is asked to enable it.
 * poll() reports POLLNVAL and epoll fails its ADD: both queue the error
 * handler, once.  The poll engine must not report the dead entry again.
 * The cleanup after it is not checked: the poll engine's delete of that
 * descriptor fails, and the cleanup does not look at the outcome.
 */

static nxt_int_t
nxt_event_oneshot_test_closed_fd(nxt_event_oneshot_test_t *t)
{
    if (nxt_event_oneshot_test_socketpair(t) != NXT_OK) {
        return NXT_ERROR;
    }

    nxt_event_oneshot_test_init_ev(t, t->fds[0]);

    nxt_socket_close(t->thr->task, t->fds[0]);
    t->fds[0] = -1;

    nxt_fd_event_enable_read(t->engine, &t->ev);

    nxt_event_oneshot_test_step(t);

    if (!nxt_event_oneshot_test_expect(t, 0, 0, 1, "closed descriptor")) {
        return NXT_ERROR;
    }

    nxt_event_oneshot_test_step(t);

    if (!nxt_event_oneshot_test_expect(t, 0, 0, 0, "error reported once")) {
        return NXT_ERROR;
    }

    return NXT_OK;
}
