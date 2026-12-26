/*
 * Copyright (C) FreeUnit contributors.
 */

/*
 * The select() event engine, driven without the server loop.
 *
 * The test covers the enable, disable, block and oneshot calls on the read
 * and write side of a descriptor, the work queue that a ready descriptor is
 * put in, the error path for a descriptor outside the fd_set, poll() with a
 * timeout and with ready events, and the update of the highest descriptor
 * when that descriptor is removed.
 *
 * The engine loop does not run here.  The test calls the engine's poll()
 * directly over socketpairs and pipes, then runs the work queues itself.
 * Each event points at a hits counter, and each handler counts itself in it,
 * so a check learns which handler ran from which queue.
 */

#include <nxt_main.h>
#include <nxt_event_engine.h>
#include "nxt_tests.h"


typedef struct {
    nxt_uint_t  read;
    nxt_uint_t  write;
    nxt_uint_t  error;
} nxt_select_engine_test_hits_t;


static nxt_uint_t nxt_select_engine_test_check(nxt_log_t *log, nxt_bool_t cond,
    const char *what);
static void nxt_select_engine_test_event(nxt_thread_t *thr,
    nxt_event_engine_t *engine, nxt_fd_event_t *ev, nxt_fd_t fd,
    nxt_select_engine_test_hits_t *hits);
static nxt_uint_t nxt_select_engine_test_run(nxt_task_t *task,
    nxt_work_queue_t *wq);
static nxt_uint_t nxt_select_engine_test_step(nxt_thread_t *thr,
    nxt_event_engine_t *engine, nxt_select_engine_test_hits_t *hits,
    nxt_uint_t read, nxt_uint_t write, const char *what);
static void nxt_select_engine_test_read_handler(nxt_task_t *task, void *obj,
    void *data);
static void nxt_select_engine_test_write_handler(nxt_task_t *task, void *obj,
    void *data);
static void nxt_select_engine_test_error_handler(nxt_task_t *task, void *obj,
    void *data);

static nxt_int_t nxt_select_engine_test_timeout(nxt_thread_t *thr,
    nxt_event_engine_t *engine);
static nxt_int_t nxt_select_engine_test_routing(nxt_thread_t *thr,
    nxt_event_engine_t *engine);
static nxt_int_t nxt_select_engine_test_disable(nxt_thread_t *thr,
    nxt_event_engine_t *engine);
static nxt_int_t nxt_select_engine_test_oneshot(nxt_thread_t *thr,
    nxt_event_engine_t *engine);
static nxt_int_t nxt_select_engine_test_error(nxt_thread_t *thr,
    nxt_event_engine_t *engine);
static nxt_int_t nxt_select_engine_test_close(nxt_thread_t *thr,
    nxt_event_engine_t *engine);
static nxt_int_t nxt_select_engine_test_high_fd(nxt_thread_t *thr,
    nxt_event_engine_t *engine);
static nxt_int_t nxt_select_engine_test_bad_fd(nxt_thread_t *thr,
    nxt_event_engine_t *engine);


nxt_int_t
nxt_select_engine_test(nxt_thread_t *thr)
{
    nxt_uint_t          ok;
    nxt_task_t          *task;
    nxt_event_engine_t  *engine, *saved_engine;

    nxt_thread_time_update(thr);
    nxt_log_error(NXT_LOG_NOTICE, thr->log, "select engine test started");

    task = thr->task;
    task->thread = thr;

    engine = nxt_event_engine_create(task, &nxt_select_engine, NULL, 0, 0);
    if (nxt_slow_path(engine == NULL)) {
        nxt_log_alert(thr->log, "select engine test: no select engine");
        return NXT_ERROR;
    }

    ok = 1;

    ok &= nxt_select_engine_test_check(thr->log,
                                       strcmp(engine->event.name, "select")
                                       == 0,
                                       "the engine name is not select");

    ok &= nxt_select_engine_test_check(thr->log,
                                       engine->u.select.events != NULL,
                                       "create left no events array");

    saved_engine = thr->engine;
    thr->engine = engine;

    /* The timeout test runs first, while no descriptor is registered. */

    if (nxt_select_engine_test_timeout(thr, engine) != NXT_OK) {
        ok = 0;
    }

    if (nxt_select_engine_test_routing(thr, engine) != NXT_OK) {
        ok = 0;
    }

    if (nxt_select_engine_test_disable(thr, engine) != NXT_OK) {
        ok = 0;
    }

    if (nxt_select_engine_test_oneshot(thr, engine) != NXT_OK) {
        ok = 0;
    }

    if (nxt_select_engine_test_error(thr, engine) != NXT_OK) {
        ok = 0;
    }

    if (nxt_select_engine_test_close(thr, engine) != NXT_OK) {
        ok = 0;
    }

    if (nxt_select_engine_test_high_fd(thr, engine) != NXT_OK) {
        ok = 0;
    }

    if (nxt_select_engine_test_bad_fd(thr, engine) != NXT_OK) {
        ok = 0;
    }

    thr->engine = saved_engine;

    /* The engine free calls the select free, which drops the array. */

    nxt_event_engine_free(engine);

    if (!ok) {
        return NXT_ERROR;
    }

    nxt_log_error(NXT_LOG_NOTICE, thr->log, "select engine test passed");

    return NXT_OK;
}


static nxt_uint_t
nxt_select_engine_test_check(nxt_log_t *log, nxt_bool_t cond, const char *what)
{
    if (!cond) {
        nxt_log_alert(log, "select engine test: %s", what);
    }

    return cond ? 1 : 0;
}


static void
nxt_select_engine_test_event(nxt_thread_t *thr, nxt_event_engine_t *engine,
    nxt_fd_event_t *ev, nxt_fd_t fd, nxt_select_engine_test_hits_t *hits)
{
    nxt_memzero(ev, sizeof(nxt_fd_event_t));

    ev->fd = fd;
    ev->data = hits;
    ev->task = thr->task;
    ev->log = thr->log;
    ev->read_work_queue = &engine->read_work_queue;
    ev->write_work_queue = &engine->write_work_queue;
    ev->read_handler = nxt_select_engine_test_read_handler;
    ev->write_handler = nxt_select_engine_test_write_handler;
    ev->error_handler = nxt_select_engine_test_error_handler;
}


/* Runs every item of a work queue and returns how many items it ran. */

static nxt_uint_t
nxt_select_engine_test_run(nxt_task_t *task, nxt_work_queue_t *wq)
{
    void                *obj, *data;
    nxt_uint_t          n;
    nxt_task_t          *wq_task;
    nxt_work_handler_t  handler;

    n = 0;

    /* nxt_work_queue_pop() dereferences the head unconditionally. */

    while (wq->head != NULL) {
        handler = nxt_work_queue_pop(wq, &wq_task, &obj, &data);

        if (handler != NULL) {
            handler(wq_task != NULL ? wq_task : task, obj, data);
        }

        n++;
    }

    return n;
}


/*
 * One poll() with no timeout, then the read queue and the write queue are
 * run one at a time.  The hits must show exactly the wanted read and write
 * handlers, each in its own queue, and the error queue must stay empty.
 */

static nxt_uint_t
nxt_select_engine_test_step(nxt_thread_t *thr, nxt_event_engine_t *engine,
    nxt_select_engine_test_hits_t *hits, nxt_uint_t read, nxt_uint_t write,
    const char *what)
{
    nxt_uint_t  ok, rd_in_rd, wr_in_rd, rd_in_wr, wr_in_wr, fast;

    engine->event.poll(engine, 0);

    nxt_memzero(hits, sizeof(nxt_select_engine_test_hits_t));
    nxt_select_engine_test_run(thr->task, &engine->read_work_queue);
    rd_in_rd = hits->read;
    wr_in_rd = hits->write;

    nxt_memzero(hits, sizeof(nxt_select_engine_test_hits_t));
    nxt_select_engine_test_run(thr->task, &engine->write_work_queue);
    rd_in_wr = hits->read;
    wr_in_wr = hits->write;

    fast = nxt_select_engine_test_run(thr->task, &engine->fast_work_queue);

    ok = (rd_in_rd == read && wr_in_rd == 0
          && wr_in_wr == write && rd_in_wr == 0 && fast == 0);

    if (!ok) {
        nxt_log_alert(thr->log,
                      "select engine test: %s: read queue ran %ui read and "
                      "%ui write handlers, write queue ran %ui read and %ui "
                      "write, expected %ui read and %ui write",
                      what, rd_in_rd, wr_in_rd, rd_in_wr, wr_in_wr,
                      read, write);
    }

    return ok;
}


static void
nxt_select_engine_test_read_handler(nxt_task_t *task, void *obj, void *data)
{
    nxt_select_engine_test_hits_t  *hits;

    hits = data;
    hits->read++;
}


static void
nxt_select_engine_test_write_handler(nxt_task_t *task, void *obj, void *data)
{
    nxt_select_engine_test_hits_t  *hits;

    hits = data;
    hits->write++;
}


static void
nxt_select_engine_test_error_handler(nxt_task_t *task, void *obj, void *data)
{
    nxt_select_engine_test_hits_t  *hits;

    hits = data;
    hits->error++;
}


/*
 * With nothing registered poll() waits for the whole timeout.  A ready
 * descriptor ends the wait at once, also when the timeout is long, and an
 * infinite timeout returns on a ready descriptor too.
 */

static nxt_int_t
nxt_select_engine_test_timeout(nxt_thread_t *thr, nxt_event_engine_t *engine)
{
    nxt_uint_t                     ok;
    nxt_nsec_t                     ns;
    nxt_socket_t                   s[2];
    nxt_fd_event_t                 ev;
    nxt_monotonic_time_t           t0, t1;
    nxt_select_engine_test_hits_t  hits;

    ok = 1;

    nxt_monotonic_time(&t0);
    engine->event.poll(engine, 100);
    nxt_monotonic_time(&t1);

    ns = t1.monotonic - t0.monotonic;

    /* 100 ms, with a wide margin for a busy machine. */

    ok &= nxt_select_engine_test_check(thr->log,
                                       ns >= 80000000 && ns < 900000000,
                                       "poll with 100 ms and no event did "
                                       "not wait about 100 ms");

    nxt_monotonic_time(&t0);
    engine->event.poll(engine, 0);
    nxt_monotonic_time(&t1);

    ns = t1.monotonic - t0.monotonic;

    ok &= nxt_select_engine_test_check(thr->log, ns < 2000000000,
                                       "poll with 0 ms waited");

    if (socketpair(AF_UNIX, SOCK_STREAM, 0, s) != 0) {
        nxt_log_alert(thr->log, "select engine test: socketpair failed");
        return NXT_ERROR;
    }

    /* A readable descriptor and a long timeout: the wait ends at once. */

    nxt_select_engine_test_event(thr, engine, &ev, s[0], &hits);
    nxt_memzero(&hits, sizeof(hits));

    if (write(s[1], "x", 1) != 1) {
        nxt_log_alert(thr->log, "select engine test: write failed");
        ok = 0;
    }

    nxt_fd_event_enable_read(engine, &ev);

    nxt_monotonic_time(&t0);
    engine->event.poll(engine, 5000);
    nxt_monotonic_time(&t1);

    ns = t1.monotonic - t0.monotonic;

    ok &= nxt_select_engine_test_check(thr->log, ns < 2000000000,
                                       "a ready descriptor did not end a "
                                       "poll with a 5000 ms timeout");

    ok &= nxt_select_engine_test_check(thr->log,
                                       nxt_select_engine_test_run(thr->task,
                                       &engine->read_work_queue) == 1
                                       && hits.read == 1 && hits.write == 0,
                                       "a readable descriptor did not queue "
                                       "its read handler once");

    nxt_fd_event_disable(engine, &ev);

    /* A writable descriptor and an infinite timeout. */

    nxt_memzero(&hits, sizeof(hits));
    nxt_fd_event_enable_write(engine, &ev);

    engine->event.poll(engine, NXT_INFINITE_MSEC);

    ok &= nxt_select_engine_test_check(thr->log,
                                       nxt_select_engine_test_run(thr->task,
                                       &engine->write_work_queue) == 1
                                       && hits.write == 1 && hits.read == 0,
                                       "an infinite poll did not return on a "
                                       "writable descriptor");

    ok &= nxt_select_engine_test_check(thr->log,
                                       nxt_select_engine_test_run(thr->task,
                                       &engine->read_work_queue) == 0,
                                       "an infinite poll queued a read");

    nxt_fd_event_disable(engine, &ev);

    nxt_socket_close(thr->task, s[0]);
    nxt_socket_close(thr->task, s[1]);

    return ok ? NXT_OK : NXT_ERROR;
}


/*
 * A ready descriptor is queued in the work queue of its own side: a read
 * event in the read queue with the read handler, a write event in the write
 * queue with the write handler.  Nothing crosses over.
 */

static nxt_int_t
nxt_select_engine_test_routing(nxt_thread_t *thr, nxt_event_engine_t *engine)
{
    nxt_uint_t                     ok;
    nxt_socket_t                   s[2];
    nxt_fd_event_t                 ev;
    nxt_select_engine_test_hits_t  hits;

    if (socketpair(AF_UNIX, SOCK_STREAM, 0, s) != 0) {
        nxt_log_alert(thr->log, "select engine test: socketpair failed");
        return NXT_ERROR;
    }

    ok = 1;

    nxt_select_engine_test_event(thr, engine, &ev, s[0], &hits);

    /* An empty socket is writable and not readable. */

    nxt_fd_event_enable_write(engine, &ev);

    ok &= nxt_select_engine_test_step(thr, engine, &hits, 0, 1,
                                      "write enable on an empty socket");

    ok &= nxt_select_engine_test_check(thr->log,
                                       ev.write_ready == 1
                                       && ev.read_ready == 0,
                                       "a ready write did not set write_ready");

    /* Readable from the peer's data, with the write side off. */

    nxt_fd_event_disable_write(engine, &ev);

    if (write(s[1], "x", 1) != 1) {
        nxt_log_alert(thr->log, "select engine test: write failed");
        ok = 0;
    }

    nxt_fd_event_enable_read(engine, &ev);

    ok &= nxt_select_engine_test_step(thr, engine, &hits, 1, 0,
                                      "read enable with data pending");

    ok &= nxt_select_engine_test_check(thr->log, ev.read_ready == 1,
                                       "a ready read did not set read_ready");

    /* Both sides: each handler goes to its own queue. */

    nxt_fd_event_enable_write(engine, &ev);

    ok &= nxt_select_engine_test_step(thr, engine, &hits, 1, 1,
                                      "read and write enabled");

    nxt_fd_event_disable(engine, &ev);

    ok &= nxt_select_engine_test_step(thr, engine, &hits, 0, 0,
                                      "after a full disable");

    nxt_socket_close(thr->task, s[0]);
    nxt_socket_close(thr->task, s[1]);

    return ok ? NXT_OK : NXT_ERROR;
}


/*
 * A disabled or blocked side gets no notification, and the other side of
 * the same descriptor keeps its own.  cancel_changes() does not drop an
 * active registration, because select() applies each change at once.
 */

static nxt_int_t
nxt_select_engine_test_disable(nxt_thread_t *thr, nxt_event_engine_t *engine)
{
    nxt_uint_t                     ok;
    nxt_socket_t                   s[2];
    nxt_fd_event_t                 ev;
    nxt_select_engine_test_hits_t  hits;

    if (socketpair(AF_UNIX, SOCK_STREAM, 0, s) != 0) {
        nxt_log_alert(thr->log, "select engine test: socketpair failed");
        return NXT_ERROR;
    }

    ok = 1;

    nxt_select_engine_test_event(thr, engine, &ev, s[0], &hits);

    if (write(s[1], "x", 1) != 1) {
        nxt_log_alert(thr->log, "select engine test: write failed");
        ok = 0;
    }

    /* Both sides ready: one read and one write. */

    engine->event.enable(engine, &ev);

    ok &= nxt_select_engine_test_step(thr, engine, &hits, 1, 1,
                                      "enable both sides");

    /* A full disable with data still pending: nothing is reported. */

    nxt_fd_event_disable(engine, &ev);

    ok &= nxt_select_engine_test_check(thr->log,
                                       ev.read == NXT_EVENT_INACTIVE
                                       && ev.write == NXT_EVENT_INACTIVE,
                                       "a full disable left a side active");

    ok &= nxt_select_engine_test_step(thr, engine, &hits, 0, 0,
                                      "disabled with data pending");

    /* A blocked read: the write side still fires. */

    engine->event.enable(engine, &ev);
    nxt_fd_event_block_read(engine, &ev);

    ok &= nxt_select_engine_test_check(thr->log,
                                       ev.read == NXT_EVENT_INACTIVE
                                       && ev.write == NXT_EVENT_ACTIVE,
                                       "a blocked read changed the write side");

    ok &= nxt_select_engine_test_step(thr, engine, &hits, 0, 1,
                                      "blocked read");

    /* A blocked write as well: nothing is reported. */

    nxt_fd_event_block_write(engine, &ev);

    ok &= nxt_select_engine_test_step(thr, engine, &hits, 0, 0,
                                      "blocked read and write");

    /* Disable each side on its own. */

    engine->event.enable(engine, &ev);
    nxt_fd_event_disable_read(engine, &ev);

    ok &= nxt_select_engine_test_step(thr, engine, &hits, 0, 1,
                                      "disable_read with write active");

    nxt_fd_event_disable_write(engine, &ev);

    ok &= nxt_select_engine_test_step(thr, engine, &hits, 0, 0,
                                      "disable_write after disable_read");

    /* Changes are applied at once, so a cancel keeps the registration. */

    nxt_fd_event_enable_read(engine, &ev);
    nxt_fd_event_cancel_changes(engine, &ev);

    ok &= nxt_select_engine_test_step(thr, engine, &hits, 1, 0,
                                      "read enable after cancel_changes");

    nxt_fd_event_disable(engine, &ev);

    nxt_socket_close(thr->task, s[0]);
    nxt_socket_close(thr->task, s[1]);

    return ok ? NXT_OK : NXT_ERROR;
}


/*
 * A oneshot event fires once: the poll that reports it disables it, so the
 * next poll reports nothing while the data is still unread.
 */

static nxt_int_t
nxt_select_engine_test_oneshot(nxt_thread_t *thr, nxt_event_engine_t *engine)
{
    nxt_uint_t                     ok;
    nxt_socket_t                   s[2];
    nxt_fd_event_t                 ev;
    nxt_select_engine_test_hits_t  hits;

    if (socketpair(AF_UNIX, SOCK_STREAM, 0, s) != 0) {
        nxt_log_alert(thr->log, "select engine test: socketpair failed");
        return NXT_ERROR;
    }

    ok = 1;

    nxt_select_engine_test_event(thr, engine, &ev, s[0], &hits);

    if (write(s[1], "x", 1) != 1) {
        nxt_log_alert(thr->log, "select engine test: write failed");
        ok = 0;
    }

    nxt_fd_event_oneshot_read(engine, &ev);

    ok &= nxt_select_engine_test_check(thr->log,
                                       ev.read == NXT_EVENT_ONESHOT,
                                       "oneshot read did not arm the event");

    ok &= nxt_select_engine_test_step(thr, engine, &hits, 1, 0,
                                      "oneshot read fires");

    ok &= nxt_select_engine_test_check(thr->log, ev.read_ready == 1,
                                       "a oneshot read did not set read_ready");

    ok &= nxt_select_engine_test_check(thr->log,
                                       ev.read == NXT_EVENT_INACTIVE,
                                       "oneshot read is still armed");

    /* The data is still unread, but the oneshot is spent. */

    ok &= nxt_select_engine_test_step(thr, engine, &hits, 0, 0,
                                      "oneshot read does not fire again");

    /* The same for a write: fires once, then not. */

    nxt_fd_event_oneshot_write(engine, &ev);

    ok &= nxt_select_engine_test_step(thr, engine, &hits, 0, 1,
                                      "oneshot write fires");

    ok &= nxt_select_engine_test_check(thr->log,
                                       ev.write == NXT_EVENT_INACTIVE,
                                       "oneshot write is still armed");

    ok &= nxt_select_engine_test_step(thr, engine, &hits, 0, 0,
                                      "oneshot write does not fire again");

    /* Armed again, it fires again. */

    nxt_fd_event_oneshot_read(engine, &ev);

    ok &= nxt_select_engine_test_step(thr, engine, &hits, 1, 0,
                                      "oneshot read re-armed");

    nxt_fd_event_disable(engine, &ev);

    nxt_socket_close(thr->task, s[0]);
    nxt_socket_close(thr->task, s[1]);

    return ok ? NXT_OK : NXT_ERROR;
}


/*
 * A descriptor outside [0, FD_SETSIZE) cannot go into the fd_set.  The
 * enable does not arm the event; it queues the error handler, and the error
 * handler clears both sides, including one that was active on another
 * descriptor.
 */

static nxt_int_t
nxt_select_engine_test_error(nxt_thread_t *thr, nxt_event_engine_t *engine)
{
    nxt_uint_t                     ok;
    nxt_socket_t                   s[2];
    nxt_fd_event_t                 ev;
    nxt_select_engine_test_hits_t  hits;

    if (socketpair(AF_UNIX, SOCK_STREAM, 0, s) != 0) {
        nxt_log_alert(thr->log, "select engine test: socketpair failed");
        return NXT_ERROR;
    }

    ok = 1;

    nxt_select_engine_test_event(thr, engine, &ev, s[0], &hits);

    /* The write side is active on a valid descriptor. */

    nxt_fd_event_enable_write(engine, &ev);

    /* Now the event moves to an index equal to FD_SETSIZE. */

    ev.fd = FD_SETSIZE;
    nxt_memzero(&hits, sizeof(hits));

    nxt_fd_event_enable_read(engine, &ev);

    ok &= nxt_select_engine_test_check(thr->log,
                                       ev.read == NXT_EVENT_INACTIVE,
                                       "enable_read on FD_SETSIZE armed the "
                                       "event");

    ok &= nxt_select_engine_test_check(thr->log,
                                       nxt_select_engine_test_run(thr->task,
                                       &engine->fast_work_queue) == 1
                                       && hits.error == 1,
                                       "enable_read on FD_SETSIZE did not "
                                       "queue the error handler once");

    ok &= nxt_select_engine_test_check(thr->log,
                                       ev.read == NXT_EVENT_INACTIVE
                                       && ev.write == NXT_EVENT_INACTIVE,
                                       "the error handler left a side active");

    /* The write side takes the same path at the same boundary. */

    ev.fd = FD_SETSIZE;
    nxt_memzero(&hits, sizeof(hits));

    nxt_fd_event_enable_write(engine, &ev);

    ok &= nxt_select_engine_test_check(thr->log,
                                       nxt_select_engine_test_run(thr->task,
                                       &engine->fast_work_queue) == 1
                                       && hits.error == 1
                                       && ev.write == NXT_EVENT_INACTIVE,
                                       "enable_write on FD_SETSIZE did not "
                                       "queue the error handler once");

    /* A negative descriptor takes the same path. */

    ev.fd = -1;
    nxt_memzero(&hits, sizeof(hits));

    nxt_fd_event_enable_write(engine, &ev);

    ok &= nxt_select_engine_test_check(thr->log,
                                       nxt_select_engine_test_run(thr->task,
                                       &engine->fast_work_queue) == 1
                                       && hits.error == 1,
                                       "enable_write on -1 did not queue the "
                                       "error handler once");

    /* A disable on a descriptor outside the set changes nothing. */

    ev.fd = FD_SETSIZE;
    nxt_memzero(&hits, sizeof(hits));

    nxt_fd_event_disable_read(engine, &ev);
    nxt_fd_event_disable_write(engine, &ev);

    ok &= nxt_select_engine_test_check(thr->log,
                                       ev.read == NXT_EVENT_INACTIVE
                                       && ev.write == NXT_EVENT_INACTIVE
                                       && nxt_select_engine_test_run(
                                              thr->task,
                                              &engine->fast_work_queue) == 0,
                                       "a disable outside the set queued "
                                       "work or changed a side");

    /* Put the valid descriptor back and remove its registration. */

    ev.fd = s[0];
    nxt_fd_event_disable_write(engine, &ev);

    nxt_socket_close(thr->task, s[0]);
    nxt_socket_close(thr->task, s[1]);

    return ok ? NXT_OK : NXT_ERROR;
}


/*
 * A close removes both sides at once and reports 0: select() removes the
 * descriptor from its set at once, so the caller need not defer the close.
 */

static nxt_int_t
nxt_select_engine_test_close(nxt_thread_t *thr, nxt_event_engine_t *engine)
{
    nxt_uint_t                     ok;
    nxt_socket_t                   s[2];
    nxt_fd_event_t                 ev;
    nxt_select_engine_test_hits_t  hits;

    if (socketpair(AF_UNIX, SOCK_STREAM, 0, s) != 0) {
        nxt_log_alert(thr->log, "select engine test: socketpair failed");
        return NXT_ERROR;
    }

    ok = 1;

    nxt_select_engine_test_event(thr, engine, &ev, s[0], &hits);

    if (write(s[1], "x", 1) != 1) {
        nxt_log_alert(thr->log, "select engine test: write failed");
        ok = 0;
    }

    engine->event.enable(engine, &ev);

    ok &= nxt_select_engine_test_check(thr->log,
                                       nxt_fd_event_close(engine, &ev) == 0,
                                       "close did not report 0 removal");

    ok &= nxt_select_engine_test_check(thr->log,
                                       ev.read == NXT_EVENT_INACTIVE
                                       && ev.write == NXT_EVENT_INACTIVE,
                                       "close left a side active");

    ok &= nxt_select_engine_test_step(thr, engine, &hits, 0, 0,
                                      "closed event is not polled");

    nxt_socket_close(thr->task, s[0]);
    nxt_socket_close(thr->task, s[1]);

    return ok ? NXT_OK : NXT_ERROR;
}


/*
 * A select() that fails queues nothing.  The descriptor here is closed while
 * still registered, so select() fails with EBADF, the poll logs it and
 * returns.  Removing the stale registration then works, and the next poll
 * is clean.
 */

static nxt_int_t
nxt_select_engine_test_bad_fd(nxt_thread_t *thr, nxt_event_engine_t *engine)
{
    nxt_uint_t                     ok;
    nxt_socket_t                   s[2];
    nxt_fd_event_t                 ev;
    nxt_select_engine_test_hits_t  hits;

    if (socketpair(AF_UNIX, SOCK_STREAM, 0, s) != 0) {
        nxt_log_alert(thr->log, "select engine test: socketpair failed");
        return NXT_ERROR;
    }

    ok = 1;

    nxt_select_engine_test_event(thr, engine, &ev, s[0], &hits);
    nxt_memzero(&hits, sizeof(hits));

    nxt_fd_event_enable_read(engine, &ev);

    nxt_socket_close(thr->task, s[0]);

    engine->event.poll(engine, 0);

    ok &= nxt_select_engine_test_check(thr->log,
                                       nxt_select_engine_test_run(thr->task,
                                       &engine->read_work_queue) == 0
                                       && nxt_select_engine_test_run(
                                              thr->task,
                                              &engine->write_work_queue) == 0
                                       && hits.read == 0 && hits.write == 0,
                                       "a failed select() queued a handler");

    nxt_fd_event_disable(engine, &ev);

    ok &= nxt_select_engine_test_step(thr, engine, &hits, 0, 0,
                                      "after the stale descriptor is removed");

    nxt_socket_close(thr->task, s[1]);

    return ok ? NXT_OK : NXT_ERROR;
}


/*
 * The update of the highest descriptor.  Three descriptors are registered:
 * a low one, one at 600 and one at FD_SETSIZE - 1.  When the highest is
 * removed, poll() must lower nfds to the next one, and that one must still
 * be reported.  The high one must work again when it is re-enabled.
 */

static nxt_int_t
nxt_select_engine_test_high_fd(nxt_thread_t *thr, nxt_event_engine_t *engine)
{
    nxt_uint_t                     ok;
    nxt_fd_t                       mid_fd, hi_fd;
    nxt_socket_t                   lo[2], mid[2], hi[2];
    nxt_task_t                     *task;
    nxt_fd_event_t                 ev_lo, ev_mid, ev_hi;
    nxt_select_engine_test_hits_t  h_lo, h_mid, h_hi;

    task = thr->task;

    if (socketpair(AF_UNIX, SOCK_STREAM, 0, lo) != 0) {
        nxt_log_alert(thr->log, "select engine test: socketpair failed");
        return NXT_ERROR;
    }

    if (socketpair(AF_UNIX, SOCK_STREAM, 0, mid) != 0) {
        nxt_log_alert(thr->log, "select engine test: socketpair failed");
        nxt_socket_close(task, lo[0]);
        nxt_socket_close(task, lo[1]);
        return NXT_ERROR;
    }

    if (socketpair(AF_UNIX, SOCK_STREAM, 0, hi) != 0) {
        nxt_log_alert(thr->log, "select engine test: socketpair failed");
        nxt_socket_close(task, lo[0]);
        nxt_socket_close(task, lo[1]);
        nxt_socket_close(task, mid[0]);
        nxt_socket_close(task, mid[1]);
        return NXT_ERROR;
    }

    /* Duplicate the ends to the descriptor numbers the test needs. */

    mid_fd = fcntl(mid[0], F_DUPFD, 600);
    hi_fd = fcntl(hi[0], F_DUPFD, FD_SETSIZE - 1);

    ok = 1;

    if (mid_fd < 600 || hi_fd < FD_SETSIZE - 1 || hi_fd >= FD_SETSIZE
        || mid_fd >= hi_fd || lo[0] >= mid_fd)
    {
        nxt_log_alert(thr->log, "select engine test: no descriptors near "
                      "FD_SETSIZE, mid %d hi %d", mid_fd, hi_fd);

        nxt_socket_close(task, lo[0]);
        nxt_socket_close(task, lo[1]);
        nxt_socket_close(task, mid[0]);
        nxt_socket_close(task, mid[1]);
        nxt_socket_close(task, hi[0]);
        nxt_socket_close(task, hi[1]);

        if (mid_fd >= 0) {
            nxt_socket_close(task, mid_fd);
        }

        if (hi_fd >= 0) {
            nxt_socket_close(task, hi_fd);
        }

        return NXT_ERROR;
    }

    nxt_select_engine_test_event(thr, engine, &ev_lo, lo[0], &h_lo);
    nxt_select_engine_test_event(thr, engine, &ev_mid, mid_fd, &h_mid);
    nxt_select_engine_test_event(thr, engine, &ev_hi, hi_fd, &h_hi);

    nxt_memzero(&h_lo, sizeof(h_lo));
    nxt_memzero(&h_mid, sizeof(h_mid));
    nxt_memzero(&h_hi, sizeof(h_hi));

    if (write(lo[1], "x", 1) != 1 || write(mid[1], "x", 1) != 1
        || write(hi[1], "x", 1) != 1)
    {
        nxt_log_alert(thr->log, "select engine test: write failed");
        ok = 0;
        goto done;
    }

    /* All three are ready and the highest one sets nfds. */

    nxt_fd_event_enable_read(engine, &ev_lo);
    nxt_fd_event_enable_read(engine, &ev_mid);
    nxt_fd_event_enable_read(engine, &ev_hi);

    engine->event.poll(engine, 0);

    ok &= nxt_select_engine_test_check(thr->log,
                                       nxt_select_engine_test_run(task,
                                       &engine->read_work_queue) == 3
                                       && h_lo.read == 1 && h_mid.read == 1
                                       && h_hi.read == 1,
                                       "three ready descriptors did not queue "
                                       "one read handler each");

    ok &= nxt_select_engine_test_check(thr->log,
                                       engine->u.select.nfds == (int) hi_fd,
                                       "nfds is not the highest descriptor");

    /* Remove the highest one: nfds drops to the mid one, which still works. */

    nxt_fd_event_disable(engine, &ev_hi);

    nxt_memzero(&h_lo, sizeof(h_lo));
    nxt_memzero(&h_mid, sizeof(h_mid));
    nxt_memzero(&h_hi, sizeof(h_hi));

    engine->event.poll(engine, 0);

    ok &= nxt_select_engine_test_check(thr->log,
                                       nxt_select_engine_test_run(task,
                                       &engine->read_work_queue) == 2
                                       && h_lo.read == 1 && h_mid.read == 1
                                       && h_hi.read == 0,
                                       "after the highest descriptor was "
                                       "removed, the others were not reported "
                                       "once, or the removed one was");

    ok &= nxt_select_engine_test_check(thr->log,
                                       engine->u.select.nfds == (int) mid_fd,
                                       "nfds was not lowered to the next "
                                       "descriptor after the highest one was "
                                       "removed");

    /*
     * A write on the high one, then off, while its read side is inactive:
     * the removal must lower nfds too.
     */

    nxt_fd_event_enable_write(engine, &ev_hi);
    nxt_fd_event_disable_write(engine, &ev_hi);

    engine->event.poll(engine, 0);
    nxt_select_engine_test_run(task, &engine->read_work_queue);
    nxt_select_engine_test_run(task, &engine->write_work_queue);

    ok &= nxt_select_engine_test_check(thr->log,
                                       engine->u.select.nfds == (int) mid_fd,
                                       "removing the write side of the high "
                                       "descriptor did not lower nfds");

    /* Enable the high one again: it is reported and nfds rises again. */

    nxt_fd_event_enable_read(engine, &ev_hi);

    nxt_memzero(&h_lo, sizeof(h_lo));
    nxt_memzero(&h_mid, sizeof(h_mid));
    nxt_memzero(&h_hi, sizeof(h_hi));

    engine->event.poll(engine, 0);

    ok &= nxt_select_engine_test_check(thr->log,
                                       nxt_select_engine_test_run(task,
                                       &engine->read_work_queue) == 3
                                       && h_lo.read == 1 && h_mid.read == 1
                                       && h_hi.read == 1,
                                       "the high descriptor was not reported "
                                       "after it was enabled again");

    ok &= nxt_select_engine_test_check(thr->log,
                                       engine->u.select.nfds == (int) hi_fd,
                                       "nfds did not rise to the high "
                                       "descriptor when it was enabled again");

done:

    nxt_fd_event_disable(engine, &ev_lo);
    nxt_fd_event_disable(engine, &ev_mid);
    nxt_fd_event_disable(engine, &ev_hi);

    engine->event.poll(engine, 0);
    nxt_select_engine_test_run(task, &engine->read_work_queue);
    nxt_select_engine_test_run(task, &engine->write_work_queue);
    nxt_select_engine_test_run(task, &engine->fast_work_queue);

    nxt_socket_close(task, lo[0]);
    nxt_socket_close(task, lo[1]);
    nxt_socket_close(task, mid[0]);
    nxt_socket_close(task, mid[1]);
    nxt_socket_close(task, hi[0]);
    nxt_socket_close(task, hi[1]);

    if (mid_fd >= 0) {
        nxt_socket_close(task, mid_fd);
    }

    if (hi_fd >= 0) {
        nxt_socket_close(task, hi_fd);
    }

    return ok ? NXT_OK : NXT_ERROR;
}
