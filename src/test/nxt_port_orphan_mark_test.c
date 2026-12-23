/*
 * Copyright (C) FreeUnit Community
 */

/*
 * A READ_SOCKET marker whose datagram does not come (issue #1058).
 *
 * All processes of an application write to the port of a router engine.  A
 * message for the socket puts a 1-byte READ_SOCKET marker into the shared
 * queue first, and then goes to the socket.  For each marker,
 * nxt_port_queue_read_handler() reads one datagram, and it takes nothing
 * more from the queue until that datagram has come.
 *
 * The datagram does not come if its sender was killed between the two
 * steps.  The reader then took the datagram of the next marker for this
 * one.  From then on every queue message of the port waited for one more
 * datagram, from any process, and the last message of a quiet port was
 * never read.
 *
 * The test drives the real handler through port->socket.read_handler, as
 * nxt_port_ctrunc_test does.  It plays the senders by hand: a marker, a
 * datagram (the acknowledgement of a request, as libunit sends it), a queue
 * message (the response) and the READ_QUEUE wake-up that a sender sends
 * after it put a message into an empty queue.  The engine of the fixture
 * has no poll: the test calls the handler where the socket reports an
 * event, and nxt_port_queue_peer_gone() where the router learns that a
 * process is gone (nxt_router_app_process_remove_pid()), and it moves the
 * engine clock by hand.
 *
 * Each check compares the messages that the handlers got since the check
 * before it.  A case goes on after a check that failed, so that one run
 * shows all the differences.
 *
 * The cases:
 *   - a marker of a process that is gone stops the queue for
 *     NXT_PORT_MARK_TIMEOUT and no longer, and the port is not one datagram
 *     behind after it;
 *   - two such markers;
 *   - such a marker while requests go on: the port is one datagram behind
 *     for NXT_PORT_MARK_TIMEOUT and no longer;
 *   - a message that a process put into an empty queue before it was
 *     killed, with no wake-up;
 *   - a message that a process put into the queue before it was killed,
 *     and did not count: the next message into the empty queue still asks
 *     for a wake-up;
 *   - the marker of a slow process is skipped, and its datagram comes
 *     late: it is handled at once and the next messages keep their order;
 *   - a marker whose datagram comes in time is not skipped, also when a
 *     timer that started before it runs out while it waits, and a marker
 *     waits with no limit while no process is gone;
 *   - a datagram that the reader refuses takes its marker with it;
 *   - REMOVE_PID, through the handler of the router, tells the port of
 *     each engine that a process is gone;
 *   - a port that is closed, or whose engine is gone, while the timer is
 *     set.
 */

#include <nxt_main.h>
#include <nxt_port.h>
#include <nxt_port_queue.h>
#include <nxt_port_rpc.h>
#include <nxt_runtime.h>
#include <nxt_router.h>
#include <nxt_main_process.h>
#include <nxt_socket_msg.h>
#include "nxt_tests.h"

#include <fcntl.h>


typedef struct {
    nxt_thread_t        *thr;
    nxt_task_t          *task;
    nxt_mp_t            *mp;
    nxt_port_t          *port;
    nxt_port_queue_t    *queue;
    nxt_runtime_t       *rt, *saved_rt;
    nxt_event_engine_t  *engine, *saved_engine;
    nxt_bool_t          failed;
} nxt_port_orphan_mark_test_t;


/* The messages that the handlers got since the last check: "A1 R1 ". */

static char    nxt_port_orphan_mark_test_trace[128];
static size_t  nxt_port_orphan_mark_test_len;


static void
nxt_port_orphan_mark_test_record(u_char kind, nxt_port_recv_msg_t *msg)
{
    char    *p;
    size_t  len;

    len = nxt_port_orphan_mark_test_len;

    if (len + 4 <= sizeof(nxt_port_orphan_mark_test_trace)) {
        p = &nxt_port_orphan_mark_test_trace[len];

        p[0] = kind;
        p[1] = '0' + msg->port_msg.stream % 10;
        p[2] = ' ';
        p[3] = '\0';

        nxt_port_orphan_mark_test_len = len + 3;
    }
}


static void
nxt_port_orphan_mark_test_ack_handler(nxt_task_t *task,
    nxt_port_recv_msg_t *msg)
{
    nxt_port_orphan_mark_test_record('A', msg);
}


static void
nxt_port_orphan_mark_test_data_handler(nxt_task_t *task,
    nxt_port_recv_msg_t *msg)
{
    nxt_port_orphan_mark_test_record('R', msg);
}


static const nxt_port_handlers_t  nxt_port_orphan_mark_test_handlers = {
    .req_headers_ack = nxt_port_orphan_mark_test_ack_handler,
    .data            = nxt_port_orphan_mark_test_data_handler,
};


static void
nxt_port_orphan_mark_test_enable_read(nxt_event_engine_t *engine,
    nxt_fd_event_t *ev)
{
    ev->read = NXT_EVENT_ACTIVE;
}


/* The queued work of one engine pass. */

static void
nxt_port_orphan_mark_test_drain(nxt_port_orphan_mark_test_t *t)
{
    void                *obj, *data;
    nxt_task_t          *task;
    nxt_work_handler_t  handler;

    while (t->engine->fast_work_queue.head != NULL) {
        handler = nxt_work_queue_pop(&t->engine->fast_work_queue, &task, &obj,
                                     &data);
        handler(task, obj, data);
    }
}


/* The socket reports an event, or the router reads the port by itself. */

static void
nxt_port_orphan_mark_test_read(nxt_port_orphan_mark_test_t *t,
    nxt_bool_t event)
{
    if (event) {
        t->port->socket.read_ready = 1;
    }

    t->port->socket.read_handler(t->task, &t->port->socket, NULL);

    nxt_port_orphan_mark_test_drain(t);
}


/* The router learns that a process that writes to the port is gone. */

static void
nxt_port_orphan_mark_test_gone(nxt_port_orphan_mark_test_t *t)
{
    nxt_port_queue_peer_gone(t->task, t->port);

    nxt_port_orphan_mark_test_drain(t);
}


/* The engine clock moves, and the timers that are due run. */

static void
nxt_port_orphan_mark_test_sleep(nxt_port_orphan_mark_test_t *t,
    nxt_msec_t msec)
{
    (void) nxt_timer_find(t->engine);

    nxt_timer_expire(t->engine, t->engine->timers.now + msec);

    nxt_port_orphan_mark_test_drain(t);
}


/* A READ_SOCKET marker, as nxt_unit_port_send_impl() puts it. */

static nxt_int_t
nxt_port_orphan_mark_test_marker(nxt_port_orphan_mark_test_t *t)
{
    int      notify;
    uint8_t  qmsg;

    qmsg = _NXT_PORT_MSG_READ_SOCKET;

    if (nxt_port_queue_send(t->queue, &qmsg, 1, &notify) != NXT_OK) {
        nxt_log_alert(t->thr->log, "port orphan mark test: failed to queue "
                      "a marker");
        return NXT_ERROR;
    }

    return NXT_OK;
}


/* A message in the queue.  "notify" tells whether its sender must wake. */

static nxt_int_t
nxt_port_orphan_mark_test_queue(nxt_port_orphan_mark_test_t *t,
    uint32_t stream, int *notify)
{
    nxt_port_msg_t  pm;

    nxt_memzero(&pm, sizeof(nxt_port_msg_t));

    pm.stream = stream;
    pm.pid = nxt_pid;
    pm.type = _NXT_PORT_MSG_DATA;
    pm.last = 1;

    if (nxt_port_queue_send(t->queue, &pm, sizeof(nxt_port_msg_t), notify)
        != NXT_OK)
    {
        nxt_log_alert(t->thr->log, "port orphan mark test: failed to queue "
                      "a message");
        return NXT_ERROR;
    }

    return NXT_OK;
}


/*
 * A datagram: a request acknowledgement, or a READ_QUEUE wake-up.  With
 * "refuse" it holds a descriptor and no credentials, and the reader of this
 * socket pair refuses it; see nxt_port_ctrunc_test_send_bad().
 */

static nxt_int_t
nxt_port_orphan_mark_test_send(nxt_port_orphan_mark_test_t *t,
    nxt_uint_t type, uint32_t stream, nxt_bool_t refuse)
{
    int             fds[2];
    ssize_t         n;
    struct iovec    iov[1];
    nxt_port_msg_t  pm;
    nxt_send_oob_t  oob;

    nxt_memzero(&pm, sizeof(nxt_port_msg_t));

    pm.stream = stream;
    pm.pid = nxt_pid;
    pm.type = type;

    iov[0].iov_base = &pm;
    iov[0].iov_len = sizeof(nxt_port_msg_t);

    if (refuse) {
        fds[0] = open("/dev/null", O_RDONLY);
        fds[1] = -1;

        if (fds[0] == -1) {
            return NXT_ERROR;
        }

        nxt_socket_msg_oob_init(&oob, fds);

        n = nxt_sendmsg(t->port->pair[1], iov, 1, &oob, 0);

        (void) close(fds[0]);

    } else {
        n = nxt_sendmsg(t->port->pair[1], iov, 1, NULL, 0);
    }

    if (n != (ssize_t) sizeof(nxt_port_msg_t)) {
        nxt_log_alert(t->thr->log, "port orphan mark test: sendmsg failed %E",
                      nxt_errno);
        return NXT_ERROR;
    }

    return NXT_OK;
}


#define nxt_port_orphan_mark_test_ack(t, stream)                              \
    nxt_port_orphan_mark_test_send(t, _NXT_PORT_MSG_REQ_HEADERS_ACK, stream, 0)

#define nxt_port_orphan_mark_test_wake(t)                                     \
    nxt_port_orphan_mark_test_send(t, _NXT_PORT_MSG_READ_QUEUE, 0, 0)


/*
 * Compares the messages handled since the last check with "expected".
 * "what" tells what a difference means.
 */

static void
nxt_port_orphan_mark_test_expect(nxt_port_orphan_mark_test_t *t,
    const char *expected, const char *what)
{
    if (strcmp(nxt_port_orphan_mark_test_trace, expected) != 0) {
        nxt_log_alert(t->thr->log, "port orphan mark test: %s: the reader "
                      "handled \"%s\", expected \"%s\" (from_socket %d)",
                      what, nxt_port_orphan_mark_test_trace, expected,
                      (int) t->port->from_socket);

        t->failed = 1;
    }

    nxt_port_orphan_mark_test_trace[0] = '\0';
    nxt_port_orphan_mark_test_len = 0;
}


/* The messages handled since the last check are not compared. */

static void
nxt_port_orphan_mark_test_forget(void)
{
    nxt_port_orphan_mark_test_trace[0] = '\0';
    nxt_port_orphan_mark_test_len = 0;
}


/* No marker waits and no datagram is counted twice. */

static void
nxt_port_orphan_mark_test_level(nxt_port_orphan_mark_test_t *t,
    const char *what)
{
    if (t->port->from_socket != 0) {
        nxt_log_alert(t->thr->log, "port orphan mark test: %s: from_socket "
                      "is %d, expected 0", what, (int) t->port->from_socket);

        t->failed = 1;
    }
}


static nxt_int_t
nxt_port_orphan_mark_test_open(nxt_port_orphan_mark_test_t *t,
    nxt_thread_t *thr)
{
    nxt_task_t  *task;

    nxt_memzero(t, sizeof(nxt_port_orphan_mark_test_t));

    task = thr->task;
    task->thread = thr;

    t->thr = thr;
    t->task = task;
    t->queue = MAP_FAILED;
    t->saved_rt = thr->runtime;
    t->saved_engine = thr->engine;

    nxt_port_orphan_mark_test_trace[0] = '\0';
    nxt_port_orphan_mark_test_len = 0;

    t->mp = nxt_mp_create(1024, 128, 256, 32);
    if (nxt_slow_path(t->mp == NULL)) {
        return NXT_ERROR;
    }

    t->rt = nxt_mp_zalloc(t->mp, sizeof(nxt_runtime_t));
    t->engine = nxt_mp_zalloc(t->mp, sizeof(nxt_event_engine_t));

    if (nxt_slow_path(t->rt == NULL || t->engine == NULL)) {
        nxt_mp_destroy(t->mp);
        t->mp = NULL;
        return NXT_ERROR;
    }

    t->rt->mem_pool = t->mp;

    if (nxt_slow_path(nxt_thread_mutex_create(&t->rt->processes_mutex)
                      != NXT_OK))
    {
        nxt_mp_destroy(t->mp);
        t->mp = NULL;
        return NXT_ERROR;
    }

    /* Only the members that the reached code touches are set. */

    nxt_work_queue_cache_create(&t->engine->work_queue_cache, 64);
    t->engine->fast_work_queue.cache = &t->engine->work_queue_cache;
    nxt_work_queue_name(&t->engine->fast_work_queue, "fast");

    t->engine->task.thread = thr;
    t->engine->task.log = thr->log;
    t->engine->event.enable_read = nxt_port_orphan_mark_test_enable_read;

    if (nxt_slow_path(nxt_timers_init(&t->engine->timers, 4) != NXT_OK)) {
        return NXT_ERROR;
    }

    t->engine->timers.now = 1000;

    thr->runtime = t->rt;
    thr->engine = t->engine;

    t->port = nxt_port_new(task, 0, nxt_pid, NXT_PROCESS_ROUTER);
    if (nxt_slow_path(t->port == NULL)) {
        return NXT_ERROR;
    }

    /*
     * A plain socketpair(), as in nxt_port_ctrunc_test_queue(): with no
     * SO_PASSCRED the reader refuses a message that holds a descriptor.
     */
    if (nxt_slow_path(socketpair(AF_UNIX, SOCK_DGRAM, 0, t->port->pair) != 0)) {
        nxt_log_alert(thr->log, "port orphan mark test: socketpair failed %E",
                      nxt_errno);
        return NXT_ERROR;
    }

    if (nxt_slow_path(nxt_socket_nonblocking(task, t->port->pair[0]) != NXT_OK
                      || nxt_socket_nonblocking(task, t->port->pair[1])
                         != NXT_OK))
    {
        return NXT_ERROR;
    }

    t->port->max_size = 1024;
    t->port->socket.task = task;

    t->queue = mmap(NULL, sizeof(nxt_port_queue_t), PROT_READ | PROT_WRITE,
                    MAP_SHARED | MAP_ANON, -1, 0);

    if (nxt_slow_path(t->queue == MAP_FAILED)) {
        nxt_log_alert(thr->log, "port orphan mark test: failed to map a "
                      "queue");
        return NXT_ERROR;
    }

    nxt_port_queue_init(t->queue);

    t->port->queue = t->queue;

    nxt_port_enable(task, t->port, &nxt_port_orphan_mark_test_handlers);
    nxt_port_read_enable(task, t->port);

    return NXT_OK;
}


/*
 * Closes the port first and lets the timers run after it: a marker timer
 * that is still set then finds a closed port and only drops its reference.
 * With "engine_gone", the timers never run, as after the thread of a router
 * engine has exited.
 */

static nxt_int_t
nxt_port_orphan_mark_test_close(nxt_port_orphan_mark_test_t *t,
    nxt_bool_t engine_gone)
{
    nxt_int_t         ret;
    nxt_atomic_int_t  use;

    ret = NXT_OK;

    if (t->mp == NULL) {
        return NXT_OK;
    }

    if (t->port != NULL) {
        t->port->queue = NULL;

        nxt_port_close(t->task, t->port);

        if (engine_gone) {
            nxt_port_mark_timer_cancel(t->task, t->port);

        } else {
            nxt_port_orphan_mark_test_sleep(t, 10 * NXT_PORT_MARK_TIMEOUT);
        }

        use = nxt_atomic_load(&t->port->use_count);

        if (use != 1) {
            nxt_log_alert(t->thr->log, "port orphan mark test: the closed "
                          "port has %d references, expected 1", (int) use);
            ret = NXT_ERROR;
        }

        nxt_port_use(t->task, t->port, -1);
    }

    if (t->queue != MAP_FAILED) {
        (void) munmap(t->queue, sizeof(nxt_port_queue_t));
    }

    t->thr->runtime = t->saved_rt;
    t->thr->engine = t->saved_engine;

    nxt_free(t->engine->timers.changes);
    nxt_work_queue_cache_destroy(&t->engine->work_queue_cache);

    nxt_thread_mutex_destroy(&t->rt->processes_mutex);
    nxt_mp_destroy(t->mp);

    return t->failed ? NXT_ERROR : ret;
}


#define NXT_PORT_ORPHAN_MARK_TEST_STEP(expr)                                  \
    do {                                                                      \
        if (nxt_slow_path((expr) != NXT_OK)) {                                \
            goto fail;                                                        \
        }                                                                     \
    } while (0)


/*
 * One marker with no datagram: process X was killed before its sendmsg().
 * One client that sends request 2 only after it got response 1.
 */

static nxt_int_t
nxt_port_orphan_mark_test_one(nxt_thread_t *thr)
{
    int                          notify;
    nxt_port_orphan_mark_test_t  t;

    NXT_PORT_ORPHAN_MARK_TEST_STEP(nxt_port_orphan_mark_test_open(&t, thr));

    /* Process X: the marker, and then nothing. */

    NXT_PORT_ORPHAN_MARK_TEST_STEP(nxt_port_orphan_mark_test_marker(&t));

    /*
     * Process Y: the last message of response 1, into the queue.  The queue
     * is not empty, so Y sends no wake-up.
     */

    NXT_PORT_ORPHAN_MARK_TEST_STEP(
        nxt_port_orphan_mark_test_queue(&t, 1, &notify));

    if (notify != 0) {
        nxt_log_alert(thr->log, "port orphan mark test: a message queued "
                      "behind a marker asked for a wake-up");
        t.failed = 1;
    }

    /*
     * The router learns that X is gone, and it reads the port once more
     * for any other reason.  The marker gets its time.
     */

    nxt_port_orphan_mark_test_gone(&t);
    nxt_port_orphan_mark_test_read(&t, 0);
    nxt_port_orphan_mark_test_sleep(&t, NXT_PORT_MARK_TIMEOUT - 1);

    nxt_port_orphan_mark_test_expect(&t, "", "a marker was skipped before "
                                     "its time");

    /* The time is over, and no datagram came at all. */

    nxt_port_orphan_mark_test_sleep(&t, 1);

    nxt_port_orphan_mark_test_expect(&t, "R1 ", "STALL: the response behind "
                                     "the marker of a process that is gone "
                                     "was not read");

    /*
     * Request 2: Y sends the acknowledgement to the socket, with its
     * marker.  A reader that still waits at the marker of X takes this
     * datagram for it, and only that lets response 1 through.
     */

    NXT_PORT_ORPHAN_MARK_TEST_STEP(nxt_port_orphan_mark_test_marker(&t));
    NXT_PORT_ORPHAN_MARK_TEST_STEP(nxt_port_orphan_mark_test_ack(&t, 2));

    nxt_port_orphan_mark_test_read(&t, 1);

    nxt_port_orphan_mark_test_expect(&t, "A2 ", "the acknowledgement of the "
                                     "next request (a response before it "
                                     "was let through by this datagram "
                                     "only)");

    /*
     * Response 2 goes into the queue.  If the queue is empty, Y sends a
     * wake-up.  A port that is one datagram behind does not read the
     * response: it waits at the marker of request 2.
     */

    NXT_PORT_ORPHAN_MARK_TEST_STEP(
        nxt_port_orphan_mark_test_queue(&t, 2, &notify));

    if (notify != 0) {
        NXT_PORT_ORPHAN_MARK_TEST_STEP(nxt_port_orphan_mark_test_wake(&t));
    }

    nxt_port_orphan_mark_test_read(&t, 1);

    nxt_port_orphan_mark_test_expect(&t, "R2 ", "LAG: the port is one "
                                     "datagram behind, each response waits "
                                     "for the datagram of a later request");

    nxt_port_orphan_mark_test_level(&t, "after the marker of a process "
                                    "that is gone");

    return nxt_port_orphan_mark_test_close(&t, 0);

fail:

    (void) nxt_port_orphan_mark_test_close(&t, 0);

    return NXT_ERROR;
}


/*
 * Two markers with no datagram, of two threads of the process that was
 * killed: each one takes its own time.
 */

static nxt_int_t
nxt_port_orphan_mark_test_two(nxt_thread_t *thr)
{
    int                          notify;
    nxt_port_orphan_mark_test_t  t;

    NXT_PORT_ORPHAN_MARK_TEST_STEP(nxt_port_orphan_mark_test_open(&t, thr));

    NXT_PORT_ORPHAN_MARK_TEST_STEP(nxt_port_orphan_mark_test_marker(&t));
    NXT_PORT_ORPHAN_MARK_TEST_STEP(nxt_port_orphan_mark_test_marker(&t));
    NXT_PORT_ORPHAN_MARK_TEST_STEP(
        nxt_port_orphan_mark_test_queue(&t, 1, &notify));

    nxt_port_orphan_mark_test_gone(&t);
    nxt_port_orphan_mark_test_sleep(&t, NXT_PORT_MARK_TIMEOUT);

    nxt_port_orphan_mark_test_expect(&t, "", "the second marker did not get "
                                     "its own time");

    nxt_port_orphan_mark_test_sleep(&t, NXT_PORT_MARK_TIMEOUT);

    nxt_port_orphan_mark_test_expect(&t, "R1 ", "STALL: the response behind "
                                     "two markers of a process that is gone "
                                     "was not read");

    nxt_port_orphan_mark_test_level(&t, "after two markers of a process "
                                    "that is gone");

    return nxt_port_orphan_mark_test_close(&t, 0);

fail:

    (void) nxt_port_orphan_mark_test_close(&t, 0);

    return NXT_ERROR;
}


/*
 * A marker with no datagram while requests go on, one each 100 ms.  Each
 * marker gets a datagram in less than the time, but it is the datagram of
 * the next request: the port is one datagram behind, and each response
 * waits for the next request.  The reader waits at a marker each time it
 * leaves, and that tells it that it is behind.
 */

static nxt_int_t
nxt_port_orphan_mark_test_steady(nxt_thread_t *thr)
{
    int                          notify;
    char                         expected[8];
    uint32_t                     n;
    nxt_port_orphan_mark_test_t  t;

    NXT_PORT_ORPHAN_MARK_TEST_STEP(nxt_port_orphan_mark_test_open(&t, thr));

    NXT_PORT_ORPHAN_MARK_TEST_STEP(nxt_port_orphan_mark_test_marker(&t));

    nxt_port_orphan_mark_test_gone(&t);

    for (n = 1; n <= 9; n++) {
        /* Request n: the acknowledgement, and then the response. */

        NXT_PORT_ORPHAN_MARK_TEST_STEP(nxt_port_orphan_mark_test_marker(&t));
        NXT_PORT_ORPHAN_MARK_TEST_STEP(nxt_port_orphan_mark_test_ack(&t, n));

        nxt_port_orphan_mark_test_read(&t, 1);

        NXT_PORT_ORPHAN_MARK_TEST_STEP(
            nxt_port_orphan_mark_test_queue(&t, n, &notify));

        if (notify != 0) {
            NXT_PORT_ORPHAN_MARK_TEST_STEP(nxt_port_orphan_mark_test_wake(&t));
        }

        nxt_port_orphan_mark_test_read(&t, 1);

        if (n >= 7) {
            /* NXT_PORT_MARK_TIMEOUT is over: the response does not wait. */

            expected[0] = 'A';
            expected[1] = '0' + n;
            expected[2] = ' ';
            expected[3] = 'R';
            expected[4] = '0' + n;
            expected[5] = ' ';
            expected[6] = '\0';

            nxt_port_orphan_mark_test_expect(&t, expected, "LAG: the port "
                                             "is one datagram behind while "
                                             "requests go on, each response "
                                             "waits for the next request");

        } else {
            nxt_port_orphan_mark_test_forget();
        }

        nxt_port_orphan_mark_test_sleep(&t, 100);
    }

    nxt_port_orphan_mark_test_level(&t, "after a marker with no datagram "
                                    "while requests go on");

    return nxt_port_orphan_mark_test_close(&t, 0);

fail:

    (void) nxt_port_orphan_mark_test_close(&t, 0);

    return NXT_ERROR;
}


/*
 * A message with no wake-up: process X put a message into the empty queue
 * and was killed before it sent the READ_QUEUE datagram.  The queue is not
 * empty for the next sender, so it sends no wake-up.
 */

static nxt_int_t
nxt_port_orphan_mark_test_no_wake(nxt_thread_t *thr)
{
    int                          notify;
    nxt_port_orphan_mark_test_t  t;

    NXT_PORT_ORPHAN_MARK_TEST_STEP(nxt_port_orphan_mark_test_open(&t, thr));

    NXT_PORT_ORPHAN_MARK_TEST_STEP(
        nxt_port_orphan_mark_test_queue(&t, 1, &notify));

    if (notify != 1) {
        nxt_log_alert(thr->log, "port orphan mark test: a message put into "
                      "an empty queue asked for no wake-up");
        t.failed = 1;
    }

    NXT_PORT_ORPHAN_MARK_TEST_STEP(
        nxt_port_orphan_mark_test_queue(&t, 2, &notify));

    if (notify != 0) {
        nxt_log_alert(thr->log, "port orphan mark test: a message put into "
                      "a queue that is not empty asked for a wake-up");
        t.failed = 1;
    }

    nxt_port_orphan_mark_test_gone(&t);

    nxt_port_orphan_mark_test_expect(&t, "R1 R2 ", "STALL: the messages "
                                     "behind a message with no wake-up "
                                     "were not read when its sender was "
                                     "gone");

    nxt_port_orphan_mark_test_level(&t, "after a message with no wake-up");

    return nxt_port_orphan_mark_test_close(&t, 0);

fail:

    (void) nxt_port_orphan_mark_test_close(&t, 0);

    return NXT_ERROR;
}


/*
 * A message that is not counted: process X put a message into the queue
 * and was killed before it incremented queue->nitems, see
 * nxt_port_queue_send_pos().  The reader takes the message and counts it
 * down, so the count is one short from then on.  The next message that
 * goes into the empty queue must still ask for a wake-up.
 */

static nxt_int_t
nxt_port_orphan_mark_test_uncounted(nxt_thread_t *thr)
{
    int                          notify;
    nxt_port_msg_t               pm;
    nxt_nncq_atomic_t            i;
    nxt_port_orphan_mark_test_t  t;

    NXT_PORT_ORPHAN_MARK_TEST_STEP(nxt_port_orphan_mark_test_open(&t, thr));

    /* X: the first half of nxt_port_queue_send_pos(). */

    nxt_memzero(&pm, sizeof(nxt_port_msg_t));

    pm.stream = 1;
    pm.pid = nxt_pid;
    pm.type = _NXT_PORT_MSG_DATA;
    pm.last = 1;

    i = nxt_nncq_dequeue(&t.queue->free_items);

    t.queue->items[i].size = sizeof(nxt_port_msg_t);
    nxt_memcpy(t.queue->items[i].data, &pm, sizeof(nxt_port_msg_t));

    (void) nxt_nncq_enqueue(&t.queue->queue, i);

    /* The router reads the port: a datagram came, or X is gone. */

    nxt_port_orphan_mark_test_read(&t, 0);

    nxt_port_orphan_mark_test_expect(&t, "R1 ", "the message that was not "
                                     "counted");

    /* Y: a response into the empty queue.  The router is asleep. */

    NXT_PORT_ORPHAN_MARK_TEST_STEP(
        nxt_port_orphan_mark_test_queue(&t, 2, &notify));

    if (notify != 0) {
        NXT_PORT_ORPHAN_MARK_TEST_STEP(nxt_port_orphan_mark_test_wake(&t));

        nxt_port_orphan_mark_test_read(&t, 1);
    }

    nxt_port_orphan_mark_test_expect(&t, "R2 ", "STALL: a message that "
                                     "went into the empty queue sent no "
                                     "wake-up after a message that was not "
                                     "counted");

    return nxt_port_orphan_mark_test_close(&t, 0);

fail:

    (void) nxt_port_orphan_mark_test_close(&t, 0);

    return NXT_ERROR;
}


/*
 * A marker of a slow process is skipped: process X is gone, and process Y
 * waits between its marker and its sendmsg() for longer than the time.  The
 * datagram of Y comes late, with no marker to wait for.  It must not wait
 * for the marker of a later message, and the later messages must keep
 * their order.
 */

static nxt_int_t
nxt_port_orphan_mark_test_late(nxt_thread_t *thr)
{
    int                          notify;
    nxt_port_orphan_mark_test_t  t;

    NXT_PORT_ORPHAN_MARK_TEST_STEP(nxt_port_orphan_mark_test_open(&t, thr));

    /* Y: the marker.  Z: a response into the queue.  X is gone. */

    NXT_PORT_ORPHAN_MARK_TEST_STEP(nxt_port_orphan_mark_test_marker(&t));
    NXT_PORT_ORPHAN_MARK_TEST_STEP(
        nxt_port_orphan_mark_test_queue(&t, 1, &notify));

    nxt_port_orphan_mark_test_gone(&t);
    nxt_port_orphan_mark_test_sleep(&t, NXT_PORT_MARK_TIMEOUT);

    nxt_port_orphan_mark_test_expect(&t, "R1 ", "STALL: the response behind "
                                     "a marker with no datagram was not "
                                     "read");

    /* The late datagram of Y. */

    NXT_PORT_ORPHAN_MARK_TEST_STEP(nxt_port_orphan_mark_test_ack(&t, 9));

    nxt_port_orphan_mark_test_read(&t, 1);

    nxt_port_orphan_mark_test_expect(&t, "A9 ", "the late datagram of a "
                                     "skipped marker");

    /*
     * Request 3 of another process, all of it sent before the router
     * reads: the acknowledgement is handled before the response.
     */

    NXT_PORT_ORPHAN_MARK_TEST_STEP(nxt_port_orphan_mark_test_marker(&t));
    NXT_PORT_ORPHAN_MARK_TEST_STEP(nxt_port_orphan_mark_test_ack(&t, 3));
    NXT_PORT_ORPHAN_MARK_TEST_STEP(
        nxt_port_orphan_mark_test_queue(&t, 3, &notify));

    nxt_port_orphan_mark_test_read(&t, 1);

    nxt_port_orphan_mark_test_expect(&t, "A3 R3 ", "the order of the "
                                     "request after a late datagram");

    /* A queue message, then a marker with its datagram, then a message. */

    NXT_PORT_ORPHAN_MARK_TEST_STEP(
        nxt_port_orphan_mark_test_queue(&t, 4, &notify));
    NXT_PORT_ORPHAN_MARK_TEST_STEP(nxt_port_orphan_mark_test_marker(&t));
    NXT_PORT_ORPHAN_MARK_TEST_STEP(nxt_port_orphan_mark_test_ack(&t, 5));
    NXT_PORT_ORPHAN_MARK_TEST_STEP(
        nxt_port_orphan_mark_test_queue(&t, 5, &notify));

    nxt_port_orphan_mark_test_read(&t, 1);

    nxt_port_orphan_mark_test_expect(&t, "R4 A5 R5 ", "the order of the "
                                     "messages around a marker");

    nxt_port_orphan_mark_test_level(&t, "after a late datagram");

    return nxt_port_orphan_mark_test_close(&t, 0);

fail:

    (void) nxt_port_orphan_mark_test_close(&t, 0);

    return NXT_ERROR;
}


/*
 * A marker whose datagram comes in time is not skipped.  The timer that
 * started with marker 1 is still set when one more process is gone and
 * marker 2 starts to wait, and it runs out when marker 2 has waited for a
 * part of the time only.  A marker that waits while no process is gone is
 * not skipped at all.
 */

static nxt_int_t
nxt_port_orphan_mark_test_in_time(nxt_thread_t *thr)
{
    int                          notify;
    nxt_port_orphan_mark_test_t  t;

    NXT_PORT_ORPHAN_MARK_TEST_STEP(nxt_port_orphan_mark_test_open(&t, thr));

    /*
     * A process is gone while marker 1 of another process waits.  Its
     * datagram comes 100 ms later.
     */

    NXT_PORT_ORPHAN_MARK_TEST_STEP(nxt_port_orphan_mark_test_marker(&t));

    nxt_port_orphan_mark_test_gone(&t);
    nxt_port_orphan_mark_test_sleep(&t, 100);

    NXT_PORT_ORPHAN_MARK_TEST_STEP(nxt_port_orphan_mark_test_ack(&t, 1));

    nxt_port_orphan_mark_test_read(&t, 1);

    nxt_port_orphan_mark_test_expect(&t, "A1 ", "a datagram that came in "
                                     "time");

    /*
     * One more process is gone, 50 ms before the timer of marker 1 ends,
     * while marker 2 waits.
     */

    nxt_port_orphan_mark_test_sleep(&t, NXT_PORT_MARK_TIMEOUT - 150);

    NXT_PORT_ORPHAN_MARK_TEST_STEP(nxt_port_orphan_mark_test_marker(&t));
    NXT_PORT_ORPHAN_MARK_TEST_STEP(
        nxt_port_orphan_mark_test_queue(&t, 2, &notify));

    nxt_port_orphan_mark_test_gone(&t);
    nxt_port_orphan_mark_test_sleep(&t, 100);

    nxt_port_orphan_mark_test_expect(&t, "", "a marker was skipped by a "
                                     "timer that started before it");

    /* Its datagram comes: the acknowledgement, then the response. */

    NXT_PORT_ORPHAN_MARK_TEST_STEP(nxt_port_orphan_mark_test_ack(&t, 2));

    nxt_port_orphan_mark_test_read(&t, 1);

    nxt_port_orphan_mark_test_expect(&t, "A2 R2 ", "the order after a "
                                     "datagram that came in time");

    /*
     * No process is gone now: marker 3 waits for its datagram with no
     * limit, as it did before.  Its sender can be a stopped process.
     */

    NXT_PORT_ORPHAN_MARK_TEST_STEP(nxt_port_orphan_mark_test_marker(&t));
    NXT_PORT_ORPHAN_MARK_TEST_STEP(
        nxt_port_orphan_mark_test_queue(&t, 3, &notify));

    nxt_port_orphan_mark_test_read(&t, 0);
    nxt_port_orphan_mark_test_sleep(&t, 4 * NXT_PORT_MARK_TIMEOUT);

    nxt_port_orphan_mark_test_expect(&t, "", "a marker was skipped while no "
                                     "process was gone");

    NXT_PORT_ORPHAN_MARK_TEST_STEP(nxt_port_orphan_mark_test_ack(&t, 3));

    nxt_port_orphan_mark_test_read(&t, 1);

    nxt_port_orphan_mark_test_expect(&t, "A3 R3 ", "the order after a "
                                     "datagram that came after a long "
                                     "time");

    nxt_port_orphan_mark_test_level(&t, "after all datagrams came");

    return nxt_port_orphan_mark_test_close(&t, 0);

fail:

    (void) nxt_port_orphan_mark_test_close(&t, 0);

    return NXT_ERROR;
}


#if (NXT_HAVE_UCRED)

/*
 * A datagram that the reader refuses (control data that is cut or not
 * usable) takes its marker with it: the queue message behind the marker is
 * read at once.  See the note on NXT_HAVE_UCRED in nxt_port_ctrunc_test.c.
 */

static nxt_int_t
nxt_port_orphan_mark_test_refused(nxt_thread_t *thr)
{
    int                          notify;
    nxt_port_orphan_mark_test_t  t;

    NXT_PORT_ORPHAN_MARK_TEST_STEP(nxt_port_orphan_mark_test_open(&t, thr));

    NXT_PORT_ORPHAN_MARK_TEST_STEP(nxt_port_orphan_mark_test_marker(&t));
    NXT_PORT_ORPHAN_MARK_TEST_STEP(
        nxt_port_orphan_mark_test_send(&t, _NXT_PORT_MSG_REQ_HEADERS_ACK, 1,
                                       1));
    NXT_PORT_ORPHAN_MARK_TEST_STEP(
        nxt_port_orphan_mark_test_queue(&t, 1, &notify));

    nxt_port_orphan_mark_test_read(&t, 1);

    nxt_port_orphan_mark_test_expect(&t, "R1 ", "the response behind a "
                                     "refused datagram");

    nxt_port_orphan_mark_test_level(&t, "after a refused datagram");

    return nxt_port_orphan_mark_test_close(&t, 0);

fail:

    (void) nxt_port_orphan_mark_test_close(&t, 0);

    return NXT_ERROR;
}

#endif


/*
 * The way the router learns that a process is gone: REMOVE_PID from the
 * main process, through the handler table of the router, as the port
 * dispatcher calls it.  nxt_router_remove_pid_handler() passes it on to the
 * port of each engine.  The engine of the test is the only one, and it is
 * the engine of this thread, so the call is direct.
 */

static nxt_int_t
nxt_port_orphan_mark_test_router(nxt_thread_t *thr)
{
    int                          notify;
    nxt_int_t                    ret;
    nxt_buf_t                    buf;
    nxt_pid_t                    pid;
    nxt_port_t                   *main_port;
    nxt_router_t                 router, *saved_router;
    nxt_port_recv_msg_t          msg;
    nxt_port_orphan_mark_test_t  t;

    ret = NXT_ERROR;
    main_port = NULL;
    saved_router = nxt_router;

    if (nxt_slow_path(nxt_port_rpc_init() != NXT_OK)) {
        return NXT_ERROR;
    }

    NXT_PORT_ORPHAN_MARK_TEST_STEP(nxt_port_orphan_mark_test_open(&t, thr));

    /* The router accepts REMOVE_PID from the main process only. */

    main_port = nxt_port_new(t.task, 2, nxt_pid, NXT_PROCESS_MAIN);
    if (nxt_slow_path(main_port == NULL)) {
        goto fail;
    }

    main_port->pair[0] = -1;
    main_port->pair[1] = -1;
    main_port->socket.fd = -1;

    t.rt->port_by_type[NXT_PROCESS_MAIN] = main_port;
    t.rt->main_engine = t.engine;

    nxt_memzero(&router, sizeof(nxt_router_t));
    nxt_queue_init(&router.engines);
    nxt_queue_insert_tail(&router.engines, &t.engine->link0);

    t.engine->port = t.port;
    nxt_router = &router;

    /* Process X: the marker.  Process Y: a response behind it. */

    NXT_PORT_ORPHAN_MARK_TEST_STEP(nxt_port_orphan_mark_test_marker(&t));
    NXT_PORT_ORPHAN_MARK_TEST_STEP(
        nxt_port_orphan_mark_test_queue(&t, 1, &notify));

    /* No process with this pid is known: the message tells the pid only. */

    pid = nxt_pid + 1;

    nxt_memzero(&msg, sizeof(nxt_port_recv_msg_t));
    nxt_memzero(&buf, sizeof(nxt_buf_t));

    buf.mem.pos = (u_char *) &pid;
    buf.mem.free = (u_char *) (&pid + 1);

    msg.fd[0] = -1;
    msg.fd[1] = -1;
    msg.buf = &buf;
    msg.port = t.port;

    msg.port_msg.pid = nxt_pid;
    msg.port_msg.type = _NXT_PORT_MSG_REMOVE_PID;
    msg.port_msg.last = 1;

#if (NXT_USE_CMSG_PID)
    msg.cmsg_pid = nxt_pid;
#endif

    nxt_router_process.port_handlers->remove_pid(t.task, &msg);

    nxt_port_orphan_mark_test_drain(&t);
    nxt_port_orphan_mark_test_sleep(&t, NXT_PORT_MARK_TIMEOUT);

    nxt_port_orphan_mark_test_expect(&t, "R1 ", "STALL: REMOVE_PID did not "
                                     "let the response through that is "
                                     "behind the marker of the process");

    nxt_port_orphan_mark_test_level(&t, "after REMOVE_PID");

    ret = NXT_OK;

fail:

    nxt_router = saved_router;

    if (t.mp != NULL) {
        t.engine->port = NULL;
        t.rt->port_by_type[NXT_PROCESS_MAIN] = NULL;
    }

    if (main_port != NULL) {
        nxt_port_use(t.task, main_port, -1);
    }

    if (nxt_port_orphan_mark_test_close(&t, 0) != NXT_OK) {
        ret = NXT_ERROR;
    }

    return ret;
}


/*
 * The port is closed while a marker waits.  In the first pass the timer
 * runs after the close, in the second pass the engine is gone and it never
 * runs.  nxt_port_orphan_mark_test_close() checks the references.
 */

static nxt_int_t
nxt_port_orphan_mark_test_closed(nxt_thread_t *thr, nxt_bool_t engine_gone)
{
    int                          notify;
    nxt_int_t                    ret;
    nxt_port_orphan_mark_test_t  t;

    NXT_PORT_ORPHAN_MARK_TEST_STEP(nxt_port_orphan_mark_test_open(&t, thr));

    NXT_PORT_ORPHAN_MARK_TEST_STEP(nxt_port_orphan_mark_test_marker(&t));
    NXT_PORT_ORPHAN_MARK_TEST_STEP(
        nxt_port_orphan_mark_test_queue(&t, 1, &notify));

    nxt_port_orphan_mark_test_gone(&t);

    ret = nxt_port_orphan_mark_test_close(&t, engine_gone);

    if (nxt_port_orphan_mark_test_trace[0] != '\0') {
        nxt_log_alert(thr->log, "port orphan mark test: a closed port "
                      "handled \"%s\"", nxt_port_orphan_mark_test_trace);
        ret = NXT_ERROR;
    }

    return ret;

fail:

    (void) nxt_port_orphan_mark_test_close(&t, engine_gone);

    return NXT_ERROR;
}


nxt_int_t
nxt_port_orphan_mark_test(nxt_thread_t *thr)
{
    nxt_int_t  ret;

    nxt_thread_time_update(thr);
    nxt_log_error(NXT_LOG_NOTICE, thr->log, "port orphan mark test started");

    /* All cases run, so that one run shows all that is wrong. */

    ret = nxt_port_orphan_mark_test_one(thr);
    ret |= nxt_port_orphan_mark_test_two(thr);
    ret |= nxt_port_orphan_mark_test_steady(thr);
    ret |= nxt_port_orphan_mark_test_no_wake(thr);
    ret |= nxt_port_orphan_mark_test_uncounted(thr);
    ret |= nxt_port_orphan_mark_test_late(thr);
    ret |= nxt_port_orphan_mark_test_in_time(thr);
#if (NXT_HAVE_UCRED)
    ret |= nxt_port_orphan_mark_test_refused(thr);
#endif
    ret |= nxt_port_orphan_mark_test_router(thr);
    ret |= nxt_port_orphan_mark_test_closed(thr, 0);
    ret |= nxt_port_orphan_mark_test_closed(thr, 1);

    if (ret != NXT_OK) {
        return NXT_ERROR;
    }

    nxt_log_error(NXT_LOG_NOTICE, thr->log, "port orphan mark test passed");

    return NXT_OK;
}
