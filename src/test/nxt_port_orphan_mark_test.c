/*
 * Copyright (C) FreeUnit Community
 */

/*
 * A READ_SOCKET marker whose datagram comes late or never (issue #1058).
 *
 * All processes of an application write to the port of a router engine.  A
 * message for the socket puts a 1-byte READ_SOCKET marker into the shared
 * queue first, and then goes to the socket.  The datagram does not come if
 * the sender was killed between the two steps, and it comes late if the
 * sender was stopped there.  A marker does not tell who sent it.
 *
 * nxt_port_queue_read_handler() must not stop the queue for such a marker,
 * and it must handle each datagram before the messages that its sender put
 * into the queue later.
 *
 * The test drives the real handler through port->socket.read_handler, as
 * nxt_port_ctrunc_test does.  It plays the senders by hand: a marker, a
 * datagram (the acknowledgement of a request, as libunit sends it), a queue
 * message (the response) and the READ_QUEUE wake-up that a sender sends
 * after it put a message into an empty queue.  The engine of the fixture
 * has no poll: the test calls the handler where the socket reports an
 * event.  Where a process is gone, the test passes REMOVE_PID to the
 * handler of the router, which reads the port of each engine.  The test
 * moves the engine clock by hand, and no result may depend on it: a limit
 * on the time that a marker waits either loses the messages of a slow
 * process or stops the port for that time.
 *
 * Each check compares the messages that the handlers got since the check
 * before it.  A case goes on after a check that failed, so that one run
 * shows all the differences.
 *
 * The cases:
 *   - a marker of a process that is gone, with one client;
 *   - eight such markers;
 *   - such a marker while requests go on and nobody knows yet that the
 *     process is gone;
 *   - such a marker while other processes are gone every 300 ms;
 *   - the datagram of a slow process comes 900 ms after its marker, while
 *     another process is gone, and the last message of that request is
 *     already in the queue;
 *   - a message that a process put into an empty queue before it was
 *     killed, with no wake-up;
 *   - a message that a process put into the queue before it was killed,
 *     and did not count: the next message into the empty queue still asks
 *     for a wake-up;
 *   - a datagram that the reader refuses takes its marker with it;
 *   - a process is gone after the port was closed;
 *   - random order of the steps of six senders, with kills and delays.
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
    nxt_port_t          *main_port;
    nxt_port_queue_t    *queue;
    nxt_runtime_t       *rt, *saved_rt;
    nxt_event_engine_t  *engine, *saved_engine;
    nxt_router_t        router, *saved_router;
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


/*
 * The router learns that a process is gone: REMOVE_PID from the main
 * process, through the handler table of the router, as the port dispatcher
 * calls it.  nxt_router_remove_pid_handler() passes it on to the port of
 * each engine.  The engine of the test is the only one, and it is the engine
 * of this thread, so the call is direct.  No process with this pid is known:
 * the message tells the pid only.
 */

static void
nxt_port_orphan_mark_test_gone(nxt_port_orphan_mark_test_t *t)
{
    nxt_buf_t            buf;
    nxt_pid_t            pid;
    nxt_port_recv_msg_t  msg;

    pid = nxt_pid + 1;

    nxt_memzero(&msg, sizeof(nxt_port_recv_msg_t));
    nxt_memzero(&buf, sizeof(nxt_buf_t));

    buf.mem.pos = (u_char *) &pid;
    buf.mem.free = (u_char *) (&pid + 1);

    msg.fd[0] = -1;
    msg.fd[1] = -1;
    msg.buf = &buf;
    msg.port = t->port;

    msg.port_msg.pid = nxt_pid;
    msg.port_msg.type = _NXT_PORT_MSG_REMOVE_PID;
    msg.port_msg.last = 1;

#if (NXT_USE_CMSG_PID)
    msg.cmsg_pid = nxt_pid;
#endif

    nxt_router_process.port_handlers->remove_pid(t->task, &msg);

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


/*
 * The markers whose datagram has not been read, when the port is quiet: one
 * for each marker whose datagram never comes.
 */

static void
nxt_port_orphan_mark_test_level(nxt_port_orphan_mark_test_t *t, int level,
    const char *what)
{
    if (t->port->from_socket != level) {
        nxt_log_alert(t->thr->log, "port orphan mark test: %s: from_socket "
                      "is %d, expected %d", what, (int) t->port->from_socket,
                      level);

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
    t->saved_router = nxt_router;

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

    /* The router accepts REMOVE_PID from the main process only. */

    t->main_port = nxt_port_new(task, 2, nxt_pid, NXT_PROCESS_MAIN);
    if (nxt_slow_path(t->main_port == NULL)) {
        return NXT_ERROR;
    }

    t->main_port->pair[0] = -1;
    t->main_port->pair[1] = -1;
    t->main_port->socket.fd = -1;

    t->rt->port_by_type[NXT_PROCESS_MAIN] = t->main_port;
    t->rt->main_engine = t->engine;

    nxt_queue_init(&t->router.engines);
    nxt_queue_insert_tail(&t->router.engines, &t->engine->link0);
    nxt_queue_init(&t->rt->engines);
    nxt_queue_insert_tail(&t->rt->engines, &t->engine->link);

    t->engine->port = t->port;
    nxt_router = &t->router;

    return NXT_OK;
}


static nxt_int_t
nxt_port_orphan_mark_test_close(nxt_port_orphan_mark_test_t *t)
{
    nxt_int_t         ret;
    nxt_atomic_int_t  use;

    ret = NXT_OK;

    if (t->mp == NULL) {
        return NXT_ERROR;
    }

    nxt_router = t->saved_router;

    if (t->main_port != NULL) {
        t->rt->port_by_type[NXT_PROCESS_MAIN] = NULL;
        nxt_port_use(t->task, t->main_port, -1);
    }

    if (t->port != NULL) {
        t->engine->port = NULL;
        t->port->queue = NULL;

        nxt_port_close(t->task, t->port);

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

    nxt_port_orphan_mark_test_gone(&t);

    nxt_port_orphan_mark_test_expect(&t, "R1 ",
                                     "STALL: the response behind the "
                                     "marker of a process that is gone was "
                                     "not read at once");

    /* Request 2: the acknowledgement, and then the response. */

    NXT_PORT_ORPHAN_MARK_TEST_STEP(nxt_port_orphan_mark_test_marker(&t));
    NXT_PORT_ORPHAN_MARK_TEST_STEP(nxt_port_orphan_mark_test_ack(&t, 2));

    nxt_port_orphan_mark_test_read(&t, 1);

    nxt_port_orphan_mark_test_expect(&t, "A2 ",
                                     "the acknowledgement of the next "
                                     "request");

    NXT_PORT_ORPHAN_MARK_TEST_STEP(
        nxt_port_orphan_mark_test_queue(&t, 2, &notify));

    if (notify != 0) {
        NXT_PORT_ORPHAN_MARK_TEST_STEP(nxt_port_orphan_mark_test_wake(&t));
    }

    nxt_port_orphan_mark_test_read(&t, 1);

    nxt_port_orphan_mark_test_expect(&t, "R2 ",
                                     "LAG: the port is one datagram "
                                     "behind, each response waits for the "
                                     "datagram of a later request");

    nxt_port_orphan_mark_test_level(&t, 1,
                                    "after the marker of a process that is "
                                    "gone");

    return nxt_port_orphan_mark_test_close(&t);

fail:

    (void) nxt_port_orphan_mark_test_close(&t);

    return NXT_ERROR;
}


/*
 * Eight markers with no datagram, of a process with eight threads.
 */

static nxt_int_t
nxt_port_orphan_mark_test_many(nxt_thread_t *thr)
{
    int                          notify;
    nxt_uint_t                   i;
    nxt_port_orphan_mark_test_t  t;

    NXT_PORT_ORPHAN_MARK_TEST_STEP(nxt_port_orphan_mark_test_open(&t, thr));

    for (i = 0; i < 8; i++) {
        NXT_PORT_ORPHAN_MARK_TEST_STEP(nxt_port_orphan_mark_test_marker(&t));
    }

    NXT_PORT_ORPHAN_MARK_TEST_STEP(
        nxt_port_orphan_mark_test_queue(&t, 1, &notify));

    nxt_port_orphan_mark_test_gone(&t);

    nxt_port_orphan_mark_test_expect(&t, "R1 ",
                                     "STALL: the response behind eight "
                                     "markers of a process that is gone "
                                     "was not read at once");

    nxt_port_orphan_mark_test_level(&t, 8,
                                    "after eight markers of a process that "
                                    "is gone");

    return nxt_port_orphan_mark_test_close(&t);

fail:

    (void) nxt_port_orphan_mark_test_close(&t);

    return NXT_ERROR;
}


/*
 * A marker with no datagram while requests go on, one each 100 ms.  The
 * router does not know yet that the process is gone.  No response waits for
 * the next request.
 */

static nxt_int_t
nxt_port_orphan_mark_test_steady(nxt_thread_t *thr)
{
    int                          notify;
    char                         expected[] = "A0 R0 ";
    uint32_t                     n;
    nxt_port_orphan_mark_test_t  t;

    NXT_PORT_ORPHAN_MARK_TEST_STEP(nxt_port_orphan_mark_test_open(&t, thr));

    NXT_PORT_ORPHAN_MARK_TEST_STEP(nxt_port_orphan_mark_test_marker(&t));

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

        expected[1] = '0' + n;
        expected[4] = '0' + n;

        nxt_port_orphan_mark_test_expect(&t, expected,
                                         "LAG: the port is one datagram "
                                         "behind while requests go on, "
                                         "each response waits for the next "
                                         "request");

        nxt_port_orphan_mark_test_sleep(&t, 100);
    }

    nxt_port_orphan_mark_test_level(&t, 1,
                                    "after a marker with no datagram while "
                                    "requests go on");

    return nxt_port_orphan_mark_test_close(&t);

fail:

    (void) nxt_port_orphan_mark_test_close(&t);

    return NXT_ERROR;
}


/*
 * A marker with no datagram, and then a process is gone every 300 ms, as with
 * an application that crashes in a loop.  The port goes on all the time.
 */

static nxt_int_t
nxt_port_orphan_mark_test_deaths(nxt_thread_t *thr)
{
    int                          notify;
    char                         expected[] = "A0 R0 ";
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

        expected[1] = '0' + n;
        expected[4] = '0' + n;

        nxt_port_orphan_mark_test_expect(&t, expected,
                                         "STALL: the port is behind while "
                                         "other processes are gone again "
                                         "and again");

        nxt_port_orphan_mark_test_sleep(&t, 300);
        nxt_port_orphan_mark_test_gone(&t);
    }

    nxt_port_orphan_mark_test_level(&t, 1,
                                    "after many processes were gone");

    return nxt_port_orphan_mark_test_close(&t);

fail:

    (void) nxt_port_orphan_mark_test_close(&t);

    return NXT_ERROR;
}


/*
 * Process Y is alive and slow: 900 ms pass between its marker and its
 * sendmsg(), and process X is gone in that time.  Other messages do not wait
 * for Y.  Then Y sends the datagram and puts the last message of its request
 * into the queue before the router reads.  The datagram is handled first: a
 * message that comes after the last message of its request is lost.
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

    nxt_port_orphan_mark_test_expect(&t, "R1 ",
                                     "STALL: the response behind the "
                                     "marker of a slow process was not "
                                     "read at once");

    nxt_port_orphan_mark_test_sleep(&t, 900);

    nxt_port_orphan_mark_test_expect(&t, "", "nothing was sent");

    /* Y goes on. */

    NXT_PORT_ORPHAN_MARK_TEST_STEP(nxt_port_orphan_mark_test_ack(&t, 9));
    NXT_PORT_ORPHAN_MARK_TEST_STEP(
        nxt_port_orphan_mark_test_queue(&t, 9, &notify));

    if (notify != 0) {
        NXT_PORT_ORPHAN_MARK_TEST_STEP(nxt_port_orphan_mark_test_wake(&t));
    }

    nxt_port_orphan_mark_test_read(&t, 1);

    nxt_port_orphan_mark_test_expect(&t, "A9 R9 ",
                                     "LOST: the late datagram of a process "
                                     "that is alive was handled after the "
                                     "last message of its request");

    /* A queue message, then a marker with its datagram, then a message. */

    NXT_PORT_ORPHAN_MARK_TEST_STEP(
        nxt_port_orphan_mark_test_queue(&t, 4, &notify));
    NXT_PORT_ORPHAN_MARK_TEST_STEP(nxt_port_orphan_mark_test_marker(&t));
    NXT_PORT_ORPHAN_MARK_TEST_STEP(nxt_port_orphan_mark_test_ack(&t, 5));
    NXT_PORT_ORPHAN_MARK_TEST_STEP(
        nxt_port_orphan_mark_test_queue(&t, 5, &notify));

    nxt_port_orphan_mark_test_read(&t, 1);

    nxt_port_orphan_mark_test_expect(&t, "R4 A5 R5 ",
                                     "the order of the messages around a "
                                     "marker");

    nxt_port_orphan_mark_test_level(&t, 0,
                                    "after a late datagram");

    return nxt_port_orphan_mark_test_close(&t);

fail:

    (void) nxt_port_orphan_mark_test_close(&t);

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

    nxt_port_orphan_mark_test_level(&t, 0, "after a message with no wake-up");

    return nxt_port_orphan_mark_test_close(&t);

fail:

    (void) nxt_port_orphan_mark_test_close(&t);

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

    return nxt_port_orphan_mark_test_close(&t);

fail:

    (void) nxt_port_orphan_mark_test_close(&t);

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

    nxt_port_orphan_mark_test_level(&t, 0,
                                    "after a refused datagram");

    /* The same behind a marker whose datagram never comes. */

    NXT_PORT_ORPHAN_MARK_TEST_STEP(nxt_port_orphan_mark_test_marker(&t));
    NXT_PORT_ORPHAN_MARK_TEST_STEP(nxt_port_orphan_mark_test_marker(&t));
    NXT_PORT_ORPHAN_MARK_TEST_STEP(
        nxt_port_orphan_mark_test_send(&t, _NXT_PORT_MSG_REQ_HEADERS_ACK, 2,
                                       1));
    NXT_PORT_ORPHAN_MARK_TEST_STEP(
        nxt_port_orphan_mark_test_queue(&t, 2, &notify));

    nxt_port_orphan_mark_test_read(&t, 1);

    nxt_port_orphan_mark_test_expect(&t, "R2 ",
                                     "the response behind a refused "
                                     "datagram and a marker with no "
                                     "datagram");

    nxt_port_orphan_mark_test_level(&t, 1,
                                    "after a refused datagram and a marker "
                                    "with no datagram");

    return nxt_port_orphan_mark_test_close(&t);

fail:

    (void) nxt_port_orphan_mark_test_close(&t);

    return NXT_ERROR;
}

#endif


/*
 * A process is gone after the port was closed: nothing is read.
 */

static nxt_int_t
nxt_port_orphan_mark_test_closed(nxt_thread_t *thr)
{
    int                          notify;
    nxt_port_orphan_mark_test_t  t;

    NXT_PORT_ORPHAN_MARK_TEST_STEP(nxt_port_orphan_mark_test_open(&t, thr));

    NXT_PORT_ORPHAN_MARK_TEST_STEP(nxt_port_orphan_mark_test_marker(&t));
    NXT_PORT_ORPHAN_MARK_TEST_STEP(
        nxt_port_orphan_mark_test_queue(&t, 1, &notify));

    nxt_port_close(t.task, t.port);

    nxt_port_orphan_mark_test_gone(&t);

    nxt_port_orphan_mark_test_expect(&t, "",
                                     "a closed port was read");

    return nxt_port_orphan_mark_test_close(&t);

fail:

    (void) nxt_port_orphan_mark_test_close(&t);

    return NXT_ERROR;
}


/*
 * Random order of the steps of six senders and of the reader.  Each request
 * sends these messages, as nxt_unit_req_send() does:
 *
 *   0  a datagram (the acknowledgement);
 *   1  a queue message;
 *   2  a datagram, sent only after the reader has taken message 1, see
 *      nxt_unit_req_queue_drain();
 *   3  a queue message, the last one.
 *
 * A sender can be killed or slow after each marker, and killed after each
 * queue message before its wake-up.  The messages of a request must be
 * handled in this order, and each message that was sent must be handled.
 */

#define NXT_PORT_ORPHAN_MARK_TEST_SENDERS  6
#define NXT_PORT_ORPHAN_MARK_TEST_REQS     256
#define NXT_PORT_ORPHAN_MARK_TEST_RUNS     500


/* The next message of each request that is expected; the stream is the key. */

static uint8_t     nxt_port_orphan_mark_test_next
                       [NXT_PORT_ORPHAN_MARK_TEST_REQS];
static nxt_uint_t  nxt_port_orphan_mark_test_handled;
static nxt_uint_t  nxt_port_orphan_mark_test_misordered;


static void
nxt_port_orphan_mark_test_order_handler(nxt_task_t *task,
    nxt_port_recv_msg_t *msg)
{
    uint8_t  *next;

    next = &nxt_port_orphan_mark_test_next[msg->port_msg.stream
                                           % NXT_PORT_ORPHAN_MARK_TEST_REQS];

    if (msg->port_msg.reply_port != *next) {
        nxt_port_orphan_mark_test_misordered++;
    }

    *next = msg->port_msg.reply_port + 1;

    nxt_port_orphan_mark_test_handled++;
}


static const nxt_port_handlers_t  nxt_port_orphan_mark_test_order_handlers = {
    .req_headers_ack = nxt_port_orphan_mark_test_order_handler,
    .data            = nxt_port_orphan_mark_test_order_handler,
};


typedef struct {
    uint32_t           stream;
    nxt_uint_t         step;    /* The message to send next. */
    nxt_bool_t         marked;  /* Its marker is in the queue. */
    nxt_nncq_atomic_t  pos;
} nxt_port_orphan_mark_test_sender_t;


static uint32_t
nxt_port_orphan_mark_test_rand(uint32_t *seed, uint32_t limit)
{
    *seed = *seed * 1103515245 + 12345;

    return (*seed >> 16) % limit;
}


/*
 * One step of a sender.  Sets "*event" when a datagram went to the socket.
 * With "calm", nobody is killed or slow.
 */

static nxt_int_t
nxt_port_orphan_mark_test_step(nxt_port_orphan_mark_test_t *t,
    nxt_port_orphan_mark_test_sender_t *s, uint32_t *seed, nxt_bool_t calm,
    nxt_uint_t *sent, nxt_bool_t *event)
{
    int             notify;
    ssize_t         n;
    nxt_bool_t      killed;
    struct iovec    iov[1];
    nxt_port_msg_t  pm;

    killed = !calm && nxt_port_orphan_mark_test_rand(seed, 40) == 0;

    nxt_memzero(&pm, sizeof(nxt_port_msg_t));

    pm.stream = s->stream;
    pm.pid = nxt_pid;
    pm.reply_port = s->step;

    if (s->step == 1 || s->step == 3) {
        pm.type = _NXT_PORT_MSG_DATA;
        pm.last = (s->step == 3);

        if (nxt_port_queue_send_pos(t->queue, &pm, sizeof(nxt_port_msg_t),
                                    &notify, &s->pos)
            != NXT_OK)
        {
            return NXT_ERROR;
        }

        (*sent)++;

        if (killed) {
            goto gone;
        }

        if (notify) {
            if (nxt_port_orphan_mark_test_wake(t) != NXT_OK) {
                return NXT_ERROR;
            }

            *event = 1;
        }

        s->step++;

        return NXT_OK;
    }

    if (!s->marked) {

        if (s->step == 2 && !nxt_port_queue_taken(t->queue, s->pos)) {
            return NXT_OK;
        }

        if (nxt_port_orphan_mark_test_marker(t) != NXT_OK) {
            return NXT_ERROR;
        }

        if (killed) {
            goto gone;
        }

        s->marked = 1;

        return NXT_OK;
    }

    if (!calm && nxt_port_orphan_mark_test_rand(seed, 3) == 0) {
        nxt_port_orphan_mark_test_sleep(t, 150);
        return NXT_OK;
    }

    pm.type = _NXT_PORT_MSG_REQ_HEADERS_ACK;

    iov[0].iov_base = &pm;
    iov[0].iov_len = sizeof(nxt_port_msg_t);

    n = nxt_sendmsg(t->port->pair[1], iov, 1, NULL, 0);

    if (n != (ssize_t) sizeof(nxt_port_msg_t)) {
        nxt_log_alert(t->thr->log, "port orphan mark test: sendmsg failed %E",
                      nxt_errno);
        return NXT_ERROR;
    }

    (*sent)++;
    *event = 1;

    s->marked = 0;
    s->step++;

    return NXT_OK;

gone:

    /* Another process takes the place of this one with a new request. */

    s->marked = 0;
    s->step = 4;

    nxt_port_orphan_mark_test_gone(t);

    return NXT_OK;
}


static nxt_int_t
nxt_port_orphan_mark_test_random(nxt_thread_t *thr)
{
    uint32_t                            seed, stream;
    nxt_bool_t                          calm, event;
    nxt_uint_t                          i, k, run, sent, stalls, orders;
    nxt_port_orphan_mark_test_t         t;
    nxt_port_orphan_mark_test_sender_t  *s;
    nxt_port_orphan_mark_test_sender_t  senders
                                          [NXT_PORT_ORPHAN_MARK_TEST_SENDERS];

    stalls = 0;
    orders = 0;

    for (run = 1; run <= NXT_PORT_ORPHAN_MARK_TEST_RUNS; run++) {

        if (nxt_port_orphan_mark_test_open(&t, thr) != NXT_OK) {
            goto fail;
        }

        nxt_port_enable(t.task, t.port,
                        &nxt_port_orphan_mark_test_order_handlers);

        nxt_memzero(nxt_port_orphan_mark_test_next,
                    sizeof(nxt_port_orphan_mark_test_next));
        nxt_port_orphan_mark_test_handled = 0;
        nxt_port_orphan_mark_test_misordered = 0;

        seed = run;
        stream = 0;
        sent = 0;
        event = 0;

        for (i = 0; i < NXT_PORT_ORPHAN_MARK_TEST_SENDERS; i++) {
            senders[i].step = 0;
            senders[i].marked = 0;
            senders[i].stream = stream++;
        }

        /* In the last steps all requests that are left come to their end. */

        for (k = 0; k < 600; k++) {
            calm = (k >= 400);

            i = calm ? k % (NXT_PORT_ORPHAN_MARK_TEST_SENDERS + 1)
                     : nxt_port_orphan_mark_test_rand(&seed,
                                       NXT_PORT_ORPHAN_MARK_TEST_SENDERS + 2);

            if (i >= NXT_PORT_ORPHAN_MARK_TEST_SENDERS) {

                if (event) {
                    event = 0;
                    nxt_port_orphan_mark_test_read(&t, 1);
                }

                continue;
            }

            s = &senders[i];

            if (s->step == 4) {
                if (calm || stream == NXT_PORT_ORPHAN_MARK_TEST_REQS) {
                    continue;
                }

                s->step = 0;
                s->stream = stream++;
            }

            if (nxt_port_orphan_mark_test_step(&t, s, &seed, calm, &sent,
                                               &event)
                != NXT_OK)
            {
                goto fail;
            }
        }

        for (i = 0; i < NXT_PORT_ORPHAN_MARK_TEST_SENDERS; i++) {
            if (senders[i].step != 4) {
                break;
            }
        }

        if (i != NXT_PORT_ORPHAN_MARK_TEST_SENDERS
            || nxt_port_orphan_mark_test_handled != sent)
        {
            stalls++;
        }

        if (nxt_port_orphan_mark_test_misordered != 0) {
            orders++;
        }

        if (nxt_port_orphan_mark_test_close(&t) != NXT_OK) {
            return NXT_ERROR;
        }
    }

    if (stalls != 0 || orders != 0) {
        nxt_log_alert(thr->log, "port orphan mark test: random order: of %d "
                      "runs, %ui with a message not read, %ui with the "
                      "messages of a request out of order",
                      NXT_PORT_ORPHAN_MARK_TEST_RUNS, stalls, orders);
        return NXT_ERROR;
    }

    return NXT_OK;

fail:

    (void) nxt_port_orphan_mark_test_close(&t);

    return NXT_ERROR;
}


nxt_int_t
nxt_port_orphan_mark_test(nxt_thread_t *thr)
{
    nxt_int_t  ret;

    nxt_thread_time_update(thr);
    nxt_log_error(NXT_LOG_NOTICE, thr->log, "port orphan mark test started");

    if (nxt_slow_path(nxt_port_rpc_init() != NXT_OK)) {
        return NXT_ERROR;
    }

    /* All cases run, so that one run shows all that is wrong. */

    ret = nxt_port_orphan_mark_test_one(thr);
    ret |= nxt_port_orphan_mark_test_many(thr);
    ret |= nxt_port_orphan_mark_test_steady(thr);
    ret |= nxt_port_orphan_mark_test_deaths(thr);
    ret |= nxt_port_orphan_mark_test_late(thr);
    ret |= nxt_port_orphan_mark_test_no_wake(thr);
    ret |= nxt_port_orphan_mark_test_uncounted(thr);
#if (NXT_HAVE_UCRED)
    ret |= nxt_port_orphan_mark_test_refused(thr);
#endif
    ret |= nxt_port_orphan_mark_test_closed(thr);
    ret |= nxt_port_orphan_mark_test_random(thr);

    if (ret != NXT_OK) {
        return NXT_ERROR;
    }

    nxt_log_error(NXT_LOG_NOTICE, thr->log, "port orphan mark test passed");

    return NXT_OK;
}
