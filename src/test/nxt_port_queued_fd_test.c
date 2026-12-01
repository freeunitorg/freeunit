/*
 * Copyright (C) F5, Inc.
 */

/*
 * Regression test for descriptor ownership of a queued port message
 * (nxt_port_msg_alloc() in src/nxt_port_socket.c, #388).
 *
 * nxt_port_send_port() (src/nxt_port.c) hands another port's pair[1] and
 * queue_fd to nxt_port_socket_write2() as bare numbers, without
 * NXT_PORT_MSG_CLOSE_FD: the message borrows them.  When the socket is not
 * writable the message is copied to the heap and queued, and the sendmsg()
 * that puts the descriptors into SCM_RIGHTS runs later.  If the owner closes
 * them first, the deferred send names a closed number -- or, once the kernel
 * has reused it, an unrelated descriptor of this process.
 *
 * Two legs.  The first inspects the queued copy: it must own duplicates,
 * not the caller's numbers, and dropping it through the error handler must
 * close exactly those duplicates.  The second drives the race the issue
 * describes end to end over a real socketpair: queue, close the originals,
 * reopen something else at the same number, then let the write handler
 * send.  The peer must receive the descriptor that was queued, not the
 * one that took its number.
 *
 * A third leg covers the bound that ownership made necessary
 * (NXT_PORT_MAX_FD_MSGS, freeunitorg/freeunit#394).  A peer that stops
 * reading holds two of this process's descriptors per queued message, so
 * the number of descriptor-carrying entries is capped.  The leg fills a
 * port to the cap, checks that the next descriptor-carrying send is
 * refused with nothing consumed, that a send with no descriptor is still
 * accepted, and that nothing is leaked either way.
 *
 * The last four legs are for a port with a shared queue.  There a message
 * with a descriptor goes to the socket, and a one-byte READ_SOCKET mark in
 * the queue tells the peer to read it from there.  The peer takes nothing
 * more from the queue until that datagram comes.  The mark used to be
 * published before the message was accepted, so a message refused at the
 * bound, or for want of memory, left a mark with no datagram, and every
 * later queue message waited behind it.  The legs refuse a message each of
 * these ways, then read the port the way the peer does: a message that was
 * refused must leave no mark, and the queue message sent after it must
 * come out in its place.  They also send inline, where the copy made ahead
 * of the mark is released again, and check that neither a place under the
 * bound nor a descriptor is lost on that path.
 *
 * One more leg fills the shared queue, so that the mark itself cannot be
 * published.  The copy made ahead of the mark is then released before the
 * caller is told: no place under the bound and no descriptor is lost, and
 * the caller keeps its own descriptors.
 */

#include <nxt_main.h>
#include <nxt_port.h>
#include <nxt_port_queue.h>
#include <nxt_socket_msg.h>
#include "nxt_tests.h"

#include <fcntl.h>
#include <sys/stat.h>
#include <sys/socket.h>
#include <sys/resource.h>


/* What the peer of a port with a shared queue reads next. */

#define NXT_PORT_QUEUED_FD_TEST_EMPTY   0
#define NXT_PORT_QUEUED_FD_TEST_QUEUE   1
#define NXT_PORT_QUEUED_FD_TEST_SOCKET  2
#define NXT_PORT_QUEUED_FD_TEST_STUCK   3

/* The stream of the queue message sent after a refused one. */

#define NXT_PORT_QUEUED_FD_TEST_NEXT    1000


typedef struct {
    nxt_mp_t               *mp;
    nxt_port_t             *port;
    nxt_port_queue_t       *queue;
    nxt_fd_t               pair[2];
    nxt_event_engine_t     engine;
    nxt_event_engine_t     *saved_engine;
} nxt_port_queued_fd_test_fixture_t;


static nxt_int_t nxt_port_queued_fd_test_owned(nxt_thread_t *thr);
static nxt_int_t nxt_port_queued_fd_test_reused(nxt_thread_t *thr);
static nxt_int_t nxt_port_queued_fd_test_bounded(nxt_thread_t *thr);
static nxt_int_t nxt_port_queued_fd_test_mark_bound(nxt_thread_t *thr);
static nxt_int_t nxt_port_queued_fd_test_mark_alloc(nxt_thread_t *thr);
static nxt_int_t nxt_port_queued_fd_test_mark_again(nxt_thread_t *thr);
static nxt_int_t nxt_port_queued_fd_test_mark_inline(nxt_thread_t *thr);
static nxt_int_t nxt_port_queued_fd_test_mark_dup(nxt_thread_t *thr);
static nxt_int_t nxt_port_queued_fd_test_mark_full(nxt_thread_t *thr);
static nxt_int_t nxt_port_queued_fd_test_fixture(nxt_thread_t *thr,
    nxt_port_queued_fd_test_fixture_t *fx);
static void nxt_port_queued_fd_test_fixture_close(nxt_thread_t *thr,
    nxt_port_queued_fd_test_fixture_t *fx);
static nxt_uint_t nxt_port_queued_fd_test_peer_next(nxt_task_t *task,
    nxt_port_queued_fd_test_fixture_t *fx, nxt_port_msg_t *pm, nxt_fd_t *fd);
static nxt_bool_t nxt_port_queued_fd_test_recv(nxt_fd_t sock,
    nxt_port_msg_t *pm, nxt_fd_t *fd);
static nxt_port_t *nxt_port_queued_fd_test_port(nxt_task_t *task,
    nxt_event_engine_t *engine);
static void nxt_port_queued_fd_test_stub(nxt_event_engine_t *engine,
    nxt_fd_event_t *ev);
static void nxt_port_queued_fd_test_completion(nxt_task_t *task, void *obj,
    void *data);
static void nxt_port_queued_fd_test_drain_wq(nxt_work_queue_t *wq);
static nxt_bool_t nxt_port_queued_fd_test_same_file(nxt_fd_t a,
    const struct stat *b);
static nxt_fd_t nxt_port_queued_fd_test_recv_fd(nxt_fd_t sock);
static nxt_uint_t nxt_port_queued_fd_test_open_fds(void);
static nxt_uint_t nxt_port_queued_fd_test_queued(nxt_port_t *port);
static void nxt_cdecl nxt_port_queued_fd_test_log(nxt_uint_t level,
    nxt_log_t *log, const char *fmt, ...);


static nxt_uint_t  nxt_port_queued_fd_test_completions;
static nxt_uint_t  nxt_port_queued_fd_test_alerts;
static nxt_log_t   *nxt_port_queued_fd_test_saved_log;


nxt_int_t
nxt_port_queued_fd_test(nxt_thread_t *thr)
{
    nxt_thread_time_update(thr);
    nxt_log_error(NXT_LOG_NOTICE, thr->log, "port queued fd test started");

    if (nxt_port_queued_fd_test_owned(thr) != NXT_OK) {
        return NXT_ERROR;
    }

    if (nxt_port_queued_fd_test_reused(thr) != NXT_OK) {
        return NXT_ERROR;
    }

    if (nxt_port_queued_fd_test_bounded(thr) != NXT_OK) {
        return NXT_ERROR;
    }

    if (nxt_port_queued_fd_test_mark_bound(thr) != NXT_OK) {
        return NXT_ERROR;
    }

    if (nxt_port_queued_fd_test_mark_alloc(thr) != NXT_OK) {
        return NXT_ERROR;
    }

    if (nxt_port_queued_fd_test_mark_again(thr) != NXT_OK) {
        return NXT_ERROR;
    }

    if (nxt_port_queued_fd_test_mark_inline(thr) != NXT_OK) {
        return NXT_ERROR;
    }

    if (nxt_port_queued_fd_test_mark_dup(thr) != NXT_OK) {
        return NXT_ERROR;
    }

    if (nxt_port_queued_fd_test_mark_full(thr) != NXT_OK) {
        return NXT_ERROR;
    }

    nxt_thread_time_update(thr);
    nxt_log_error(NXT_LOG_NOTICE, thr->log, "port queued fd test passed");

    return NXT_OK;
}


static void
nxt_port_queued_fd_test_stub(nxt_event_engine_t *engine, nxt_fd_event_t *ev)
{
    /* The fixture engine polls nothing. */
}


/*
 * A port on the caller's engine with a stub event interface, so that the
 * write path's re-arm and block calls land on nothing.  socket.write_ready
 * is left clear: nxt_port_msg_chk_insert() then queues every message.
 */

static nxt_port_t *
nxt_port_queued_fd_test_port(nxt_task_t *task, nxt_event_engine_t *engine)
{
    nxt_port_t  *port;

    port = nxt_port_new(task, 1, nxt_pid, NXT_PROCESS_MAIN);
    if (nxt_slow_path(port == NULL)) {
        return NULL;
    }

    port->pair[0] = -1;
    port->pair[1] = -1;
    port->socket.fd = -1;
    port->socket.task = task;
    port->socket.log = task->log;
    port->socket.write_ready = 0;
    port->socket.write = NXT_EVENT_INACTIVE;
    port->engine = engine;
    port->max_size = 1024;
    port->max_share = 1024;

    port->socket.write_work_queue = &engine->fast_work_queue;

    return port;
}


static nxt_int_t
nxt_port_queued_fd_test_owned(nxt_thread_t *thr)
{
    nxt_mp_t               *mp;
    nxt_fd_t               fd0, fd1;
    nxt_buf_t              *buf;
    nxt_int_t              ret;
    nxt_task_t             *task;
    nxt_port_t             *port;
    struct stat            st0, st1;
    nxt_event_engine_t     engine, *saved_engine;
    nxt_port_send_msg_t    *msg;
    nxt_event_interface_t  stub;

    task = thr->task;
    task->thread = thr;

    ret = NXT_ERROR;
    fd0 = -1;
    fd1 = -1;

    nxt_memzero(&engine, sizeof(engine));
    nxt_memzero(&stub, sizeof(stub));

    nxt_work_queue_cache_create(&engine.work_queue_cache, 1024);
    engine.fast_work_queue.cache = &engine.work_queue_cache;
    nxt_work_queue_name(&engine.fast_work_queue, "fast");

    stub.enable_write = nxt_port_queued_fd_test_stub;
    stub.block_write = nxt_port_queued_fd_test_stub;
    engine.event = stub;

    saved_engine = thr->engine;
    thr->engine = &engine;

    mp = nxt_mp_create(1024, 128, 256, 32);
    if (nxt_slow_path(mp == NULL)) {
        thr->engine = saved_engine;
        return NXT_ERROR;
    }

    port = nxt_port_queued_fd_test_port(task, &engine);
    if (nxt_slow_path(port == NULL)) {
        nxt_mp_destroy(mp);
        thr->engine = saved_engine;
        return NXT_ERROR;
    }

    fd0 = open("/dev/null", O_RDONLY);
    fd1 = open("/dev/zero", O_RDONLY);

    if (fd0 == -1 || fd1 == -1 || fstat(fd0, &st0) != 0
        || fstat(fd1, &st1) != 0)
    {
        nxt_log_error(NXT_LOG_NOTICE, thr->log,
                      "port queued fd test: failed to open /dev/null");
        goto done;
    }

    buf = nxt_buf_mem_alloc(mp, 1, 0);
    if (nxt_slow_path(buf == NULL)) {
        goto done;
    }

    buf->completion_handler = nxt_port_queued_fd_test_completion;
    nxt_port_queued_fd_test_completions = 0;

    /* The shape of nxt_port_send_port(): two borrowed descriptors. */

    if (nxt_port_socket_write2(task, port, NXT_PORT_MSG_NEW_PORT, fd0, fd1,
                               0, 0, buf)
        != NXT_OK)
    {
        nxt_log_error(NXT_LOG_NOTICE, thr->log,
                      "port queued fd test: write was not queued");
        goto done;
    }

    if (nxt_queue_is_empty(&port->messages)) {
        nxt_log_error(NXT_LOG_NOTICE, thr->log,
                      "port queued fd test: nothing queued");
        goto done;
    }

    msg = nxt_queue_link_data(nxt_queue_first(&port->messages),
                              nxt_port_send_msg_t, link);

    if (!msg->close_fd) {
        nxt_log_error(NXT_LOG_NOTICE, thr->log,
                      "port queued fd test: the queued message does not own "
                      "its descriptors");
        goto done;
    }

    if (msg->fd[0] == fd0 || msg->fd[1] == fd1) {
        nxt_log_error(NXT_LOG_NOTICE, thr->log,
                      "port queued fd test: the queued message names the "
                      "caller's descriptors %FD %FD", msg->fd[0], msg->fd[1]);
        goto done;
    }

    if (!nxt_port_queued_fd_test_same_file(msg->fd[0], &st0)
        || !nxt_port_queued_fd_test_same_file(msg->fd[1], &st1))
    {
        nxt_log_error(NXT_LOG_NOTICE, thr->log,
                      "port queued fd test: the queued duplicates name "
                      "other files");
        goto done;
    }

    /* The owner closes; the queued copy must be unaffected. */

    nxt_fd_close(fd0);
    nxt_fd_close(fd1);

    if (!nxt_test_fd_is_open(msg->fd[0]) || !nxt_test_fd_is_open(msg->fd[1])) {
        nxt_log_error(NXT_LOG_NOTICE, thr->log,
                      "port queued fd test: closing the originals closed "
                      "the queued copy");
        fd0 = -1;
        fd1 = -1;
        goto done;
    }

    fd0 = msg->fd[0];
    fd1 = msg->fd[1];

    /* Drop the queue: the duplicates go with it, and nothing else does. */

    nxt_port_test_run_error_handler(task, port);

    nxt_port_queued_fd_test_drain_wq(&engine.fast_work_queue);

    if (nxt_test_fd_is_open(fd0) || nxt_test_fd_is_open(fd1)) {
        nxt_log_error(NXT_LOG_NOTICE, thr->log,
                      "port queued fd test: dropping the queue leaked the "
                      "duplicates");
        goto done;
    }

    fd0 = -1;
    fd1 = -1;

    if (nxt_port_queued_fd_test_completions != 1) {
        nxt_log_error(NXT_LOG_NOTICE, thr->log,
                      "port queued fd test: %ui completions, expected 1",
                      nxt_port_queued_fd_test_completions);
        goto done;
    }

    ret = NXT_OK;

done:

    if (fd0 != -1 && nxt_test_fd_is_open(fd0)) {
        nxt_fd_close(fd0);
    }

    if (fd1 != -1 && nxt_test_fd_is_open(fd1)) {
        nxt_fd_close(fd1);
    }

    if (!nxt_queue_is_empty(&port->messages)) {
        nxt_port_test_run_error_handler(task, port);
        nxt_port_queued_fd_test_drain_wq(&engine.fast_work_queue);
    }

    nxt_port_use(task, port, -1);
    nxt_mp_destroy(mp);

    nxt_work_queue_cache_destroy(&engine.work_queue_cache);
    thr->engine = saved_engine;

    return ret;
}


/*
 * The race itself: the owner closes after the message was queued, the
 * number is taken by something else, then the send goes out.
 */

static nxt_int_t
nxt_port_queued_fd_test_reused(nxt_thread_t *thr)
{
    nxt_mp_t               *mp;
    nxt_fd_t               fd, decoy, got, pair[2];
    nxt_buf_t              *buf;
    nxt_int_t              ret;
    nxt_task_t             *task;
    nxt_port_t             *port;
    struct stat            st, dst;
    nxt_event_engine_t     engine, *saved_engine;
    nxt_event_interface_t  stub;

    task = thr->task;
    task->thread = thr;

    ret = NXT_ERROR;
    fd = -1;
    got = -1;
    decoy = -1;
    pair[0] = -1;
    pair[1] = -1;

    nxt_memzero(&engine, sizeof(engine));
    nxt_memzero(&stub, sizeof(stub));

    nxt_work_queue_cache_create(&engine.work_queue_cache, 1024);
    engine.fast_work_queue.cache = &engine.work_queue_cache;
    nxt_work_queue_name(&engine.fast_work_queue, "fast");

    stub.enable_write = nxt_port_queued_fd_test_stub;
    stub.block_write = nxt_port_queued_fd_test_stub;
    engine.event = stub;

    saved_engine = thr->engine;
    thr->engine = &engine;

    mp = nxt_mp_create(1024, 128, 256, 32);
    if (nxt_slow_path(mp == NULL)) {
        thr->engine = saved_engine;
        return NXT_ERROR;
    }

    port = nxt_port_queued_fd_test_port(task, &engine);
    if (nxt_slow_path(port == NULL)) {
        nxt_mp_destroy(mp);
        thr->engine = saved_engine;
        return NXT_ERROR;
    }

    /* SOCK_DGRAM: the type src/nxt_socketpair.c selects. */

    if (nxt_slow_path(socketpair(AF_UNIX, SOCK_DGRAM, 0, pair) != 0)) {
        nxt_log_error(NXT_LOG_NOTICE, thr->log,
                      "port queued fd test: socketpair failed");
        goto done;
    }

    if (nxt_slow_path(fcntl(pair[1], F_SETFL, O_NONBLOCK) == -1)) {
        goto done;
    }

    port->pair[0] = pair[0];
    port->pair[1] = pair[1];

    /* Installs the real write and error handlers; then not writable yet. */

    nxt_port_write_enable(task, port);

    port->socket.write_ready = 0;
    port->socket.write = NXT_EVENT_INACTIVE;

    fd = open("/dev/null", O_RDONLY);
    if (fd == -1 || fstat(fd, &st) != 0) {
        nxt_log_error(NXT_LOG_NOTICE, thr->log,
                      "port queued fd test: failed to open /dev/null");
        goto done;
    }

    buf = nxt_buf_mem_alloc(mp, 1, 0);
    if (nxt_slow_path(buf == NULL)) {
        goto done;
    }

    buf->completion_handler = nxt_port_queued_fd_test_completion;
    nxt_port_queued_fd_test_completions = 0;

    /* write_ready is clear: queued, not sent. */

    if (nxt_port_socket_write2(task, port, NXT_PORT_MSG_NEW_PORT, fd, -1,
                               0, 0, buf)
        != NXT_OK
        || nxt_queue_is_empty(&port->messages))
    {
        nxt_log_error(NXT_LOG_NOTICE, thr->log,
                      "port queued fd test: write was not queued");
        goto done;
    }

    /*
     * The owner goes away, and the lowest free number -- the one just
     * closed -- is taken by an unrelated file before the queue drains.
     */

    nxt_fd_close(fd);

    decoy = open("/dev/zero", O_RDONLY);
    if (decoy == -1 || fstat(decoy, &dst) != 0) {
        fd = -1;
        goto done;
    }

    if (decoy != fd) {
        nxt_log_error(NXT_LOG_NOTICE, thr->log,
                      "port queued fd test: the closed number %FD was not "
                      "reused (%FD), cannot stage the race", fd, decoy);
        fd = -1;
        goto done;
    }

    fd = -1;

    /* Now the socket is writable and the queue drains. */

    port->socket.write_ready = 1;

    port->socket.write_handler(task, &port->socket, NULL);

    nxt_port_queued_fd_test_drain_wq(&engine.fast_work_queue);

    got = nxt_port_queued_fd_test_recv_fd(pair[0]);
    if (got == -1) {
        nxt_log_error(NXT_LOG_NOTICE, thr->log,
                      "port queued fd test: the peer received no descriptor");
        goto done;
    }

    if (nxt_port_queued_fd_test_same_file(got, &dst)) {
        nxt_log_error(NXT_LOG_NOTICE, thr->log,
                      "port queued fd test: the peer received the descriptor "
                      "that reused the number, not the one that was queued");
        goto done;
    }

    if (!nxt_port_queued_fd_test_same_file(got, &st)) {
        nxt_log_error(NXT_LOG_NOTICE, thr->log,
                      "port queued fd test: the peer received an unexpected "
                      "descriptor");
        goto done;
    }

    if (!nxt_queue_is_empty(&port->messages)) {
        nxt_log_error(NXT_LOG_NOTICE, thr->log,
                      "port queued fd test: the message was sent but stayed "
                      "queued");
        goto done;
    }

    if (nxt_port_queued_fd_test_completions != 1) {
        nxt_log_error(NXT_LOG_NOTICE, thr->log,
                      "port queued fd test: %ui completions, expected 1",
                      nxt_port_queued_fd_test_completions);
        goto done;
    }

    ret = NXT_OK;

done:

    if (fd != -1) {
        nxt_fd_close(fd);
    }

    if (got != -1) {
        nxt_fd_close(got);
    }

    if (decoy != -1) {
        nxt_fd_close(decoy);
    }

    if (!nxt_queue_is_empty(&port->messages)) {
        nxt_port_test_run_error_handler(task, port);
        nxt_port_queued_fd_test_drain_wq(&engine.fast_work_queue);
    }

    port->pair[0] = -1;
    port->pair[1] = -1;
    port->socket.fd = -1;

    if (pair[0] != -1) {
        nxt_fd_close(pair[0]);
    }

    if (pair[1] != -1) {
        nxt_fd_close(pair[1]);
    }

    nxt_port_use(task, port, -1);
    nxt_mp_destroy(mp);

    nxt_work_queue_cache_destroy(&engine.work_queue_cache);
    thr->engine = saved_engine;

    return ret;
}


/*
 * The bound on descriptor-carrying entries.
 *
 * The port is not writable, so every send queues, and each queued copy dups
 * what it was given: the open descriptor count rises by one per message and
 * is the measurement the leg makes.  Nothing here reaches inside the port to
 * read a counter -- the bound is observed the way a caller observes it, from
 * the answer to a send and from what the process still holds open.
 */

static nxt_int_t
nxt_port_queued_fd_test_bounded(nxt_thread_t *thr)
{
    nxt_mp_t               *mp;
    nxt_uint_t             i, base, filled;
    nxt_fd_t               fd, got, pair[2];
    nxt_buf_t              *buf;
    nxt_int_t              ret;
    nxt_log_t              log, *saved_log;
    struct stat            st;
    struct rlimit          rlmt;
    nxt_task_t             *task;
    nxt_port_t             *port;
    nxt_event_engine_t     engine, *saved_engine;
    nxt_event_interface_t  stub;

    task = thr->task;
    task->thread = thr;

    /*
     * The fill holds NXT_PORT_MAX_FD_MSGS duplicates open at once, and the
     * leg needs a few more of its own.  Under a lower RLIMIT_NOFILE a dup
     * fails before the bound is reached, which says nothing about the
     * bound, so the leg is skipped rather than failed.
     */

    if (getrlimit(RLIMIT_NOFILE, &rlmt) == 0
        && rlmt.rlim_cur != RLIM_INFINITY
        && rlmt.rlim_cur < nxt_port_queued_fd_test_open_fds()
                           + NXT_PORT_MAX_FD_MSGS + 16)
    {
        nxt_log_error(NXT_LOG_NOTICE, thr->log,
                      "port queued fd test: bound leg skipped, "
                      "RLIMIT_NOFILE %d is too low for %d queued "
                      "descriptors", (int) rlmt.rlim_cur,
                      NXT_PORT_MAX_FD_MSGS);
        return NXT_OK;
    }

    saved_log = task->log;

    ret = NXT_ERROR;
    fd = -1;
    got = -1;
    pair[0] = -1;
    pair[1] = -1;

    nxt_memzero(&engine, sizeof(engine));
    nxt_memzero(&stub, sizeof(stub));

    nxt_work_queue_cache_create(&engine.work_queue_cache, 1024);
    engine.fast_work_queue.cache = &engine.work_queue_cache;
    nxt_work_queue_name(&engine.fast_work_queue, "fast");

    stub.enable_write = nxt_port_queued_fd_test_stub;
    stub.block_write = nxt_port_queued_fd_test_stub;
    engine.event = stub;

    saved_engine = thr->engine;
    thr->engine = &engine;

    mp = nxt_mp_create(1024, 128, 256, 32);
    if (nxt_slow_path(mp == NULL)) {
        thr->engine = saved_engine;
        return NXT_ERROR;
    }

    port = nxt_port_queued_fd_test_port(task, &engine);
    if (nxt_slow_path(port == NULL)) {
        nxt_mp_destroy(mp);
        thr->engine = saved_engine;
        return NXT_ERROR;
    }

    if (nxt_slow_path(socketpair(AF_UNIX, SOCK_DGRAM, 0, pair) != 0)) {
        nxt_log_error(NXT_LOG_NOTICE, thr->log,
                      "port queued fd test: socketpair failed");
        goto done;
    }

    if (nxt_slow_path(fcntl(pair[1], F_SETFL, O_NONBLOCK) == -1)) {
        goto done;
    }

#if (NXT_MACOSX)
    {
        int  size;

        /*
         * On macOS a full datagram socket answers ENOBUFS, which arms the
         * retry timer.  This fixture has no timers, so give the peer room
         * for every message.
         */

        size = 256 * 1024;

        if (nxt_slow_path(setsockopt(pair[0], SOL_SOCKET, SO_RCVBUF, &size,
                                     sizeof(size))
                          == -1))
        {
            nxt_log_error(NXT_LOG_NOTICE, thr->log,
                          "port queued fd test: SO_RCVBUF failed %E",
                          nxt_errno);
            goto done;
        }
    }
#endif

    port->pair[0] = pair[0];
    port->pair[1] = pair[1];

    nxt_port_write_enable(task, port);

    port->socket.write_ready = 0;
    port->socket.write = NXT_EVENT_INACTIVE;

    fd = open("/dev/null", O_RDONLY);
    if (fd == -1 || fstat(fd, &st) != 0) {
        nxt_log_error(NXT_LOG_NOTICE, thr->log,
                      "port queued fd test: failed to open /dev/null");
        goto done;
    }

    nxt_port_queued_fd_test_completions = 0;

    base = nxt_port_queued_fd_test_open_fds();

    /* Fill the queue to the bound.  Every one of these must be taken. */

    for (i = 0; i < NXT_PORT_MAX_FD_MSGS; i++) {
        if (nxt_port_socket_write2(task, port, NXT_PORT_MSG_NEW_PORT, fd, -1,
                                   i, 0, NULL)
            != NXT_OK)
        {
            nxt_log_error(NXT_LOG_NOTICE, thr->log,
                          "port queued fd test: message %ui of %d was "
                          "refused below the bound", i, NXT_PORT_MAX_FD_MSGS);
            goto done;
        }
    }

    filled = nxt_port_queued_fd_test_queued(port);

    if (filled != NXT_PORT_MAX_FD_MSGS) {
        nxt_log_error(NXT_LOG_NOTICE, thr->log,
                      "port queued fd test: %ui messages queued, expected %d",
                      filled, NXT_PORT_MAX_FD_MSGS);
        goto done;
    }

    if (nxt_port_queued_fd_test_open_fds() != base + NXT_PORT_MAX_FD_MSGS) {
        nxt_log_error(NXT_LOG_NOTICE, thr->log,
                      "port queued fd test: %ui descriptors open after the "
                      "fill, expected %ui",
                      nxt_port_queued_fd_test_open_fds(),
                      base + NXT_PORT_MAX_FD_MSGS);
        goto done;
    }

    /*
     * One more, with a payload.  It must be refused, and refused whole: the
     * descriptor is still the caller's and open, the buffer is still the
     * caller's and uncompleted, and the queue is as it was.
     */

    buf = nxt_buf_mem_alloc(mp, 1, 0);
    if (nxt_slow_path(buf == NULL)) {
        goto done;
    }

    buf->completion_handler = nxt_port_queued_fd_test_completion;

    /*
     * The refusals below are counted by the alerts they log: a stalled peer
     * keeps the port at the bound, so only the first one may log.
     */

    log = *saved_log;
    log.handler = nxt_port_queued_fd_test_log;

    nxt_port_queued_fd_test_saved_log = saved_log;
    nxt_port_queued_fd_test_alerts = 0;

    task->log = &log;

    if (nxt_port_socket_write2(task, port, NXT_PORT_MSG_NEW_PORT, fd, -1,
                               NXT_PORT_MAX_FD_MSGS, 0, buf)
        != NXT_ERROR)
    {
        nxt_log_error(NXT_LOG_NOTICE, thr->log,
                      "port queued fd test: a message past the bound of %d "
                      "was accepted", NXT_PORT_MAX_FD_MSGS);
        goto done;
    }

    if (nxt_port_socket_write2(task, port, NXT_PORT_MSG_NEW_PORT, fd, -1,
                               NXT_PORT_MAX_FD_MSGS, 0, NULL)
        != NXT_ERROR)
    {
        nxt_log_error(NXT_LOG_NOTICE, thr->log,
                      "port queued fd test: a second message past the bound "
                      "was accepted");
        goto done;
    }

    if (nxt_port_queued_fd_test_alerts != 1) {
        nxt_log_error(NXT_LOG_NOTICE, thr->log,
                      "port queued fd test: two refusals in a row logged %ui "
                      "alerts, expected 1", nxt_port_queued_fd_test_alerts);
        goto done;
    }

    nxt_port_queued_fd_test_drain_wq(&engine.fast_work_queue);

    if (nxt_port_queued_fd_test_completions != 0) {
        nxt_log_error(NXT_LOG_NOTICE, thr->log,
                      "port queued fd test: the refused message completed "
                      "%ui buffers, expected 0",
                      nxt_port_queued_fd_test_completions);
        goto done;
    }

    if (!nxt_test_fd_is_open(fd)) {
        nxt_log_error(NXT_LOG_NOTICE, thr->log,
                      "port queued fd test: the refused message closed the "
                      "caller's descriptor");
        fd = -1;
        goto done;
    }

    if (nxt_port_queued_fd_test_queued(port) != NXT_PORT_MAX_FD_MSGS
        || nxt_port_queued_fd_test_open_fds() != base + NXT_PORT_MAX_FD_MSGS)
    {
        nxt_log_error(NXT_LOG_NOTICE, thr->log,
                      "port queued fd test: the refused message changed the "
                      "queue");
        goto done;
    }

    /*
     * A message with no descriptor is not what the bound is about, and is
     * still taken on the same full port.
     */

    if (nxt_port_socket_write2(task, port, NXT_PORT_MSG_DATA, -1, -1,
                               NXT_PORT_MAX_FD_MSGS + 1, 0, buf)
        != NXT_OK)
    {
        nxt_log_error(NXT_LOG_NOTICE, thr->log,
                      "port queued fd test: a message with no descriptor was "
                      "refused on a port at the bound");
        goto done;
    }

    if (nxt_port_queued_fd_test_queued(port) != NXT_PORT_MAX_FD_MSGS + 1) {
        nxt_log_error(NXT_LOG_NOTICE, thr->log,
                      "port queued fd test: the message with no descriptor "
                      "was not queued");
        goto done;
    }

    /*
     * Cancelling a queued message releases its place under the bound as
     * well: the port takes one more descriptor, and refusing the one after
     * that is a new stall, so it logs again.
     */

    if (nxt_port_socket_cancel(task, port, NXT_PORT_MSG_NEW_PORT, 0, 0, NULL)
        != NXT_PORT_MSG_CANCELLED)
    {
        nxt_log_error(NXT_LOG_NOTICE, thr->log,
                      "port queued fd test: the first queued message could "
                      "not be cancelled");
        goto done;
    }

    nxt_port_queued_fd_test_drain_wq(&engine.fast_work_queue);

    if (nxt_port_queued_fd_test_open_fds() != base + NXT_PORT_MAX_FD_MSGS - 1)
    {
        nxt_log_error(NXT_LOG_NOTICE, thr->log,
                      "port queued fd test: %ui descriptors open after the "
                      "cancel, expected %ui",
                      nxt_port_queued_fd_test_open_fds(),
                      base + NXT_PORT_MAX_FD_MSGS - 1);
        goto done;
    }

    if (nxt_port_socket_write2(task, port, NXT_PORT_MSG_NEW_PORT, fd, -1,
                               NXT_PORT_MAX_FD_MSGS + 2, 0, NULL)
        != NXT_OK)
    {
        nxt_log_error(NXT_LOG_NOTICE, thr->log,
                      "port queued fd test: a cancelled message did not "
                      "release its place under the bound");
        goto done;
    }

    if (nxt_port_socket_write2(task, port, NXT_PORT_MSG_NEW_PORT, fd, -1,
                               NXT_PORT_MAX_FD_MSGS + 3, 0, NULL)
        != NXT_ERROR
        || nxt_port_queued_fd_test_alerts != 2)
    {
        nxt_log_error(NXT_LOG_NOTICE, thr->log,
                      "port queued fd test: the port at the bound again did "
                      "not refuse and log once more (%ui alerts)",
                      nxt_port_queued_fd_test_alerts);
        goto done;
    }

    task->log = saved_log;

    /*
     * Draining is what releases the bound.  The peer gets what was queued
     * below it, and the duplicates go with the messages: the descriptor
     * count comes back to where it started.
     */

    port->socket.write_ready = 1;

    port->socket.write_handler(task, &port->socket, NULL);

    nxt_port_queued_fd_test_drain_wq(&engine.fast_work_queue);

    got = nxt_port_queued_fd_test_recv_fd(pair[0]);

    if (got == -1 || !nxt_port_queued_fd_test_same_file(got, &st)) {
        nxt_log_error(NXT_LOG_NOTICE, thr->log,
                      "port queued fd test: the peer did not receive the "
                      "first message queued below the bound");
        goto done;
    }

    nxt_fd_close(got);
    got = -1;

    /* Whatever the socket would not take is dropped the ordinary way. */

    if (!nxt_queue_is_empty(&port->messages)) {
        nxt_port_test_run_error_handler(task, port);
        nxt_port_queued_fd_test_drain_wq(&engine.fast_work_queue);
    }

    while ((got = nxt_port_queued_fd_test_recv_fd(pair[0])) != -1) {
        nxt_fd_close(got);
    }

    if (nxt_port_queued_fd_test_open_fds() != base) {
        nxt_log_error(NXT_LOG_NOTICE, thr->log,
                      "port queued fd test: %ui descriptors open after the "
                      "queue drained, expected the %ui it started with",
                      nxt_port_queued_fd_test_open_fds(), base);
        goto done;
    }

    /* And the port takes descriptor-carrying messages again. */

    if (nxt_port_socket_write2(task, port, NXT_PORT_MSG_NEW_PORT, fd, -1,
                               0, 0, NULL)
        != NXT_OK)
    {
        nxt_log_error(NXT_LOG_NOTICE, thr->log,
                      "port queued fd test: the drained port still refuses a "
                      "descriptor");
        goto done;
    }

    ret = NXT_OK;

done:

    task->log = saved_log;

    if (fd != -1 && nxt_test_fd_is_open(fd)) {
        nxt_fd_close(fd);
    }

    if (got != -1) {
        nxt_fd_close(got);
    }

    if (!nxt_queue_is_empty(&port->messages)) {
        nxt_port_test_run_error_handler(task, port);
        nxt_port_queued_fd_test_drain_wq(&engine.fast_work_queue);
    }

    port->pair[0] = -1;
    port->pair[1] = -1;
    port->socket.fd = -1;

    if (pair[0] != -1) {
        nxt_fd_close(pair[0]);
    }

    if (pair[1] != -1) {
        nxt_fd_close(pair[1]);
    }

    nxt_port_use(task, port, -1);
    nxt_mp_destroy(mp);

    nxt_work_queue_cache_destroy(&engine.work_queue_cache);
    thr->engine = saved_engine;

    return ret;
}


/*
 * A port with a shared queue over a real socketpair, on the fixture engine
 * of the legs above.  The queue is plain memory: only this process uses it.
 * The port starts not writable, so a message for the socket is queued.
 */

static nxt_int_t
nxt_port_queued_fd_test_fixture(nxt_thread_t *thr,
    nxt_port_queued_fd_test_fixture_t *fx)
{
    nxt_task_t  *task;

    task = thr->task;
    task->thread = thr;

    nxt_memzero(fx, sizeof(nxt_port_queued_fd_test_fixture_t));

    fx->pair[0] = -1;
    fx->pair[1] = -1;

    nxt_work_queue_cache_create(&fx->engine.work_queue_cache, 1024);
    fx->engine.fast_work_queue.cache = &fx->engine.work_queue_cache;
    nxt_work_queue_name(&fx->engine.fast_work_queue, "fast");

    fx->engine.event.enable_write = nxt_port_queued_fd_test_stub;
    fx->engine.event.block_write = nxt_port_queued_fd_test_stub;
    fx->engine.event.disable_write = nxt_port_queued_fd_test_stub;

    fx->saved_engine = thr->engine;
    thr->engine = &fx->engine;

    fx->mp = nxt_mp_create(1024, 128, 256, 32);
    if (nxt_slow_path(fx->mp == NULL)) {
        goto fail;
    }

    fx->port = nxt_port_queued_fd_test_port(task, &fx->engine);
    if (nxt_slow_path(fx->port == NULL)) {
        goto fail;
    }

    fx->queue = nxt_malloc(sizeof(nxt_port_queue_t));
    if (nxt_slow_path(fx->queue == NULL)) {
        goto fail;
    }

    nxt_port_queue_init(fx->queue);

    if (nxt_slow_path(socketpair(AF_UNIX, SOCK_DGRAM, 0, fx->pair) != 0)) {
        nxt_log_error(NXT_LOG_NOTICE, thr->log,
                      "port queued fd test: socketpair failed");
        goto fail;
    }

    if (nxt_slow_path(fcntl(fx->pair[1], F_SETFL, O_NONBLOCK) == -1)) {
        goto fail;
    }

#if (NXT_MACOSX)
    {
        int  size;

        /* See nxt_port_queued_fd_test_bounded(). */

        size = 256 * 1024;

        if (nxt_slow_path(setsockopt(fx->pair[0], SOL_SOCKET, SO_RCVBUF,
                                     &size, sizeof(size))
                          == -1))
        {
            goto fail;
        }
    }
#endif

    fx->port->pair[0] = fx->pair[0];
    fx->port->pair[1] = fx->pair[1];

    nxt_port_write_enable(task, fx->port);

    fx->port->socket.write_ready = 0;
    fx->port->socket.write = NXT_EVENT_INACTIVE;

    fx->port->queue = fx->queue;

    return NXT_OK;

fail:

    nxt_port_queued_fd_test_fixture_close(thr, fx);

    return NXT_ERROR;
}


static void
nxt_port_queued_fd_test_fixture_close(nxt_thread_t *thr,
    nxt_port_queued_fd_test_fixture_t *fx)
{
    nxt_fd_t        fd;
    nxt_task_t      *task;
    nxt_port_t      *port;
    nxt_port_msg_t  pm;

    task = thr->task;
    port = fx->port;

    if (port != NULL) {
        if (!nxt_queue_is_empty(&port->messages)) {
            nxt_port_test_run_error_handler(task, port);
        }

        nxt_port_queued_fd_test_drain_wq(&fx->engine.fast_work_queue);

        /* The queue is not a mapping: keep nxt_port_close() off it. */

        port->queue = NULL;

        port->pair[0] = -1;
        port->pair[1] = -1;
        port->socket.fd = -1;
    }

    if (fx->pair[0] != -1) {
        while (nxt_port_queued_fd_test_recv(fx->pair[0], &pm, &fd)) {
            if (fd != -1) {
                nxt_fd_close(fd);
            }
        }

        nxt_fd_close(fx->pair[0]);
    }

    if (fx->pair[1] != -1) {
        nxt_fd_close(fx->pair[1]);
    }

    if (port != NULL) {
        nxt_port_use(task, port, -1);
    }

    if (fx->queue != NULL) {
        nxt_free(fx->queue);
    }

    if (fx->mp != NULL) {
        nxt_mp_destroy(fx->mp);
    }

    nxt_work_queue_cache_destroy(&fx->engine.work_queue_cache);
    thr->engine = fx->saved_engine;
}


/*
 * Read the next message the way the peer of the port does
 * (nxt_port_queue_read_handler() in src/nxt_port_socket.c, and
 * nxt_unit_ctx_port_recv() in src/nxt_unit.c): take an item from the shared
 * queue, and if it is a READ_SOCKET mark, read the datagram it stands for.
 * A READ_QUEUE wake-up on the socket is not that datagram, and is skipped.
 *
 * If no datagram is there, the write handler runs once to send what the
 * port still holds.  STUCK means that there is still none: this is the
 * mark with nothing behind it.  A real peer waits on the socket here, and
 * takes no more queue items.
 */

static nxt_uint_t
nxt_port_queued_fd_test_peer_next(nxt_task_t *task,
    nxt_port_queued_fd_test_fixture_t *fx, nxt_port_msg_t *pm, nxt_fd_t *fd)
{
    ssize_t     n;
    nxt_uint_t  tries;
    nxt_port_t  *port;
    uint8_t     qmsg[NXT_PORT_QUEUE_MSG_SIZE];

    port = fx->port;

    *fd = -1;

    n = nxt_port_queue_recv(fx->queue, qmsg);

    if (n < 0) {
        return NXT_PORT_QUEUED_FD_TEST_EMPTY;
    }

    if (n != 1 || qmsg[0] != _NXT_PORT_MSG_READ_SOCKET) {
        if (n < (ssize_t) sizeof(nxt_port_msg_t)) {
            return NXT_PORT_QUEUED_FD_TEST_STUCK;
        }

        nxt_memcpy(pm, qmsg, sizeof(nxt_port_msg_t));

        return NXT_PORT_QUEUED_FD_TEST_QUEUE;
    }

    tries = 0;

    for ( ;; ) {
        if (nxt_port_queued_fd_test_recv(fx->pair[0], pm, fd)) {
            if (pm->type != _NXT_PORT_MSG_READ_QUEUE) {
                return NXT_PORT_QUEUED_FD_TEST_SOCKET;
            }

            if (*fd != -1) {
                nxt_fd_close(*fd);
                *fd = -1;
            }

            continue;
        }

        if (tries++ != 0) {
            return NXT_PORT_QUEUED_FD_TEST_STUCK;
        }

        port->socket.write_ready = 1;

        port->socket.write_handler(task, &port->socket, NULL);

        nxt_port_queued_fd_test_drain_wq(&fx->engine.fast_work_queue);
    }
}


/*
 * Refused at the bound.  The port is filled to NXT_PORT_MAX_FD_MSGS, one
 * more message with a descriptor is refused, and a message with no
 * descriptor then goes into the shared queue.  The peer must read the
 * messages below the bound in the order they were sent, and then the queue
 * message.
 */

static nxt_int_t
nxt_port_queued_fd_test_mark_bound(nxt_thread_t *thr)
{
    nxt_fd_t                           fd, got;
    nxt_int_t                          ret;
    nxt_uint_t                         i, base, what;
    nxt_task_t                         *task;
    nxt_port_t                         *port;
    struct stat                        st;
    struct rlimit                      rlmt;
    nxt_port_msg_t                     pm;
    nxt_port_queued_fd_test_fixture_t  fx;

    /* See nxt_port_queued_fd_test_bounded(). */

    if (getrlimit(RLIMIT_NOFILE, &rlmt) == 0
        && rlmt.rlim_cur != RLIM_INFINITY
        && rlmt.rlim_cur < nxt_port_queued_fd_test_open_fds()
                           + NXT_PORT_MAX_FD_MSGS + 16)
    {
        nxt_log_error(NXT_LOG_NOTICE, thr->log,
                      "port queued fd test: mark at the bound leg skipped, "
                      "RLIMIT_NOFILE %d is too low", (int) rlmt.rlim_cur);
        return NXT_OK;
    }

    if (nxt_port_queued_fd_test_fixture(thr, &fx) != NXT_OK) {
        return NXT_ERROR;
    }

    task = thr->task;
    port = fx.port;

    ret = NXT_ERROR;
    got = -1;

    fd = open("/dev/null", O_RDONLY);
    if (fd == -1 || fstat(fd, &st) != 0) {
        nxt_log_error(NXT_LOG_NOTICE, thr->log,
                      "port queued fd test: failed to open /dev/null");
        goto done;
    }

    base = nxt_port_queued_fd_test_open_fds();

    for (i = 0; i < NXT_PORT_MAX_FD_MSGS; i++) {
        if (nxt_port_socket_write2(task, port, NXT_PORT_MSG_NEW_PORT, fd, -1,
                                   i, 0, NULL)
            != NXT_OK)
        {
            nxt_log_error(NXT_LOG_NOTICE, thr->log,
                          "port queued fd test: message %ui of %d was "
                          "refused below the bound on a port with a queue",
                          i, NXT_PORT_MAX_FD_MSGS);
            goto done;
        }
    }

    if (nxt_port_socket_write2(task, port, NXT_PORT_MSG_NEW_PORT, fd, -1,
                               NXT_PORT_MAX_FD_MSGS, 0, NULL)
        != NXT_ERROR)
    {
        nxt_log_error(NXT_LOG_NOTICE, thr->log,
                      "port queued fd test: a message past the bound was "
                      "accepted on a port with a queue");
        goto done;
    }

    if (nxt_port_socket_write2(task, port, NXT_PORT_MSG_DATA, -1, -1,
                               NXT_PORT_QUEUED_FD_TEST_NEXT, 0, NULL)
        != NXT_OK)
    {
        nxt_log_error(NXT_LOG_NOTICE, thr->log,
                      "port queued fd test: a queue message was refused "
                      "on a port at the bound");
        goto done;
    }

    for (i = 0; i < NXT_PORT_MAX_FD_MSGS; i++) {
        what = nxt_port_queued_fd_test_peer_next(task, &fx, &pm, &got);

        if (what != NXT_PORT_QUEUED_FD_TEST_SOCKET
            || pm.type != _NXT_PORT_MSG_NEW_PORT || pm.stream != i
            || !nxt_port_queued_fd_test_same_file(got, &st))
        {
            nxt_log_error(NXT_LOG_NOTICE, thr->log,
                          "port queued fd test: the peer did not read "
                          "message %ui queued below the bound (%ui)",
                          i, what);
            goto done;
        }

        nxt_fd_close(got);
        got = -1;
    }

    what = nxt_port_queued_fd_test_peer_next(task, &fx, &pm, &got);

    if (what == NXT_PORT_QUEUED_FD_TEST_STUCK) {
        nxt_log_error(NXT_LOG_NOTICE, thr->log,
                      "port queued fd test: the message refused at the "
                      "bound left a READ_SOCKET mark with no datagram, the "
                      "peer waits for it and reads nothing more");
        goto done;
    }

    if (what != NXT_PORT_QUEUED_FD_TEST_QUEUE
        || pm.type != _NXT_PORT_MSG_DATA
        || pm.stream != NXT_PORT_QUEUED_FD_TEST_NEXT)
    {
        nxt_log_error(NXT_LOG_NOTICE, thr->log,
                      "port queued fd test: the peer did not read the "
                      "queue message sent after the refused one (%ui)",
                      what);
        goto done;
    }

    if (nxt_port_queued_fd_test_peer_next(task, &fx, &pm, &got)
        != NXT_PORT_QUEUED_FD_TEST_EMPTY)
    {
        nxt_log_error(NXT_LOG_NOTICE, thr->log,
                      "port queued fd test: the queue is not empty after "
                      "the peer read everything that was accepted");
        goto done;
    }

    if (nxt_port_queued_fd_test_open_fds() != base || port->fd_messages != 0)
    {
        nxt_log_error(NXT_LOG_NOTICE, thr->log,
                      "port queued fd test: %ui descriptors open and %uD "
                      "counted after the drain, expected %ui and 0",
                      nxt_port_queued_fd_test_open_fds(), port->fd_messages,
                      base);
        goto done;
    }

    ret = NXT_OK;

done:

    if (got != -1) {
        nxt_fd_close(got);
    }

    nxt_port_queued_fd_test_fixture_close(thr, &fx);

    if (fd != -1) {
        nxt_fd_close(fd);
    }

    return ret;
}


/*
 * Refused for want of memory: once with a descriptor, and once with a
 * payload too large for a queue item and no descriptor.  Both go to the
 * socket, so both need the copy that cannot be allocated.
 */

static nxt_int_t
nxt_port_queued_fd_test_mark_alloc(nxt_thread_t *thr)
{
    nxt_fd_t                           fd, got;
    nxt_buf_t                          *buf;
    nxt_int_t                          ret, res;
    nxt_uint_t                         base, what;
    nxt_task_t                         *task;
    nxt_port_t                         *port;
    nxt_port_msg_t                     pm;
    nxt_port_queued_fd_test_fixture_t  fx;

    if (nxt_port_queued_fd_test_fixture(thr, &fx) != NXT_OK) {
        return NXT_ERROR;
    }

    task = thr->task;
    port = fx.port;

    ret = NXT_ERROR;
    got = -1;

    fd = open("/dev/null", O_RDONLY);
    if (fd == -1) {
        goto done;
    }

    buf = nxt_buf_mem_alloc(fx.mp, 64, 0);
    if (nxt_slow_path(buf == NULL)) {
        goto done;
    }

    nxt_memset(buf->mem.free, 'x', 64);
    buf->mem.free += 64;

    buf->completion_handler = nxt_port_queued_fd_test_completion;
    nxt_port_queued_fd_test_completions = 0;

    base = nxt_port_queued_fd_test_open_fds();

    nxt_port_test_msg_alloc_failures(1);

    res = nxt_port_socket_write2(task, port, NXT_PORT_MSG_NEW_PORT, fd, -1,
                                 1, 0, NULL);

    nxt_port_test_msg_alloc_failures(0);

    if (res != NXT_ERROR) {
        nxt_log_error(NXT_LOG_NOTICE, thr->log,
                      "port queued fd test: a message with a descriptor was "
                      "accepted with no memory to queue it");
        goto done;
    }

    nxt_port_test_msg_alloc_failures(1);

    res = nxt_port_socket_write2(task, port, NXT_PORT_MSG_DATA, -1, -1,
                                 2, 0, buf);

    nxt_port_test_msg_alloc_failures(0);

    if (res != NXT_ERROR) {
        nxt_log_error(NXT_LOG_NOTICE, thr->log,
                      "port queued fd test: a message with a large payload "
                      "was accepted with no memory to queue it");
        goto done;
    }

    nxt_port_queued_fd_test_drain_wq(&fx.engine.fast_work_queue);

    if (nxt_port_queued_fd_test_completions != 0
        || !nxt_queue_is_empty(&port->messages)
        || !nxt_test_fd_is_open(fd)
        || nxt_port_queued_fd_test_open_fds() != base
        || port->fd_messages != 0)
    {
        nxt_log_error(NXT_LOG_NOTICE, thr->log,
                      "port queued fd test: the messages refused for want "
                      "of memory were not refused whole");
        goto done;
    }

    if (nxt_port_socket_write2(task, port, NXT_PORT_MSG_DATA, -1, -1,
                               NXT_PORT_QUEUED_FD_TEST_NEXT, 0, NULL)
        != NXT_OK)
    {
        nxt_log_error(NXT_LOG_NOTICE, thr->log,
                      "port queued fd test: a queue message was refused "
                      "after an allocation failure");
        goto done;
    }

    what = nxt_port_queued_fd_test_peer_next(task, &fx, &pm, &got);

    if (what == NXT_PORT_QUEUED_FD_TEST_STUCK) {
        nxt_log_error(NXT_LOG_NOTICE, thr->log,
                      "port queued fd test: the message refused for want of "
                      "memory left a READ_SOCKET mark with no datagram, the "
                      "peer waits for it and reads nothing more");
        goto done;
    }

    if (what != NXT_PORT_QUEUED_FD_TEST_QUEUE
        || pm.type != _NXT_PORT_MSG_DATA
        || pm.stream != NXT_PORT_QUEUED_FD_TEST_NEXT)
    {
        nxt_log_error(NXT_LOG_NOTICE, thr->log,
                      "port queued fd test: the peer did not read the "
                      "queue message sent after the allocation failure "
                      "(%ui)", what);
        goto done;
    }

    if (nxt_port_queued_fd_test_peer_next(task, &fx, &pm, &got)
        != NXT_PORT_QUEUED_FD_TEST_EMPTY)
    {
        nxt_log_error(NXT_LOG_NOTICE, thr->log,
                      "port queued fd test: the queue holds more than the "
                      "one message that was accepted");
        goto done;
    }

    ret = NXT_OK;

done:

    nxt_port_test_msg_alloc_failures(0);

    if (got != -1) {
        nxt_fd_close(got);
    }

    nxt_port_queued_fd_test_fixture_close(thr, &fx);

    if (fd != -1) {
        nxt_fd_close(fd);
    }

    return ret;
}


/*
 * Refused on the inline path.  The port is writable and holds nothing, so
 * the message is written at once; the socket is full and answers EAGAIN,
 * and the message then has to be queued.  That allocation used to be made
 * after the mark as well.
 *
 * The same send without the failure must then be accepted: the message
 * waits in the port with one mark in the queue, and reaches the peer once
 * the socket has room.
 */

static nxt_int_t
nxt_port_queued_fd_test_mark_again(nxt_thread_t *thr)
{
    nxt_fd_t                           fd, got;
    nxt_int_t                          ret, res;
    nxt_uint_t                         base, what, fill;
    nxt_task_t                         *task;
    nxt_port_t                         *port;
    struct stat                        st;
    nxt_port_msg_t                     pm;
    nxt_port_queued_fd_test_fixture_t  fx;
    uint8_t                            qmsg[NXT_PORT_QUEUE_MSG_SIZE];
    u_char                             filler[sizeof(nxt_port_msg_t)];

    if (nxt_port_queued_fd_test_fixture(thr, &fx) != NXT_OK) {
        return NXT_ERROR;
    }

    task = thr->task;
    port = fx.port;

    ret = NXT_ERROR;
    got = -1;

    fd = open("/dev/null", O_RDONLY);
    if (fd == -1 || fstat(fd, &st) != 0) {
        goto done;
    }

    /* Fill the socket; the peer reads nothing yet. */

    nxt_memzero(filler, sizeof(filler));

    for (fill = 0; fill < 1024 * 1024; fill++) {
        if (send(fx.pair[1], filler, sizeof(filler), 0) == -1) {
            break;
        }
    }

    if (fill == 1024 * 1024 || nxt_errno != NXT_EAGAIN) {
        nxt_log_error(NXT_LOG_NOTICE, thr->log,
                      "port queued fd test: mark after EAGAIN leg skipped, "
                      "the socket did not fill with EAGAIN (%E)", nxt_errno);
        ret = NXT_OK;
        goto done;
    }

    base = nxt_port_queued_fd_test_open_fds();

    port->socket.write_ready = 1;

    nxt_port_test_msg_alloc_failures(1);

    res = nxt_port_socket_write2(task, port, NXT_PORT_MSG_NEW_PORT, fd, -1,
                                 1, 0, NULL);

    nxt_port_test_msg_alloc_failures(0);

    nxt_port_queued_fd_test_drain_wq(&fx.engine.fast_work_queue);

    if (res != NXT_ERROR) {
        nxt_log_error(NXT_LOG_NOTICE, thr->log,
                      "port queued fd test: a message was accepted after "
                      "EAGAIN with no memory to queue it");
        goto done;
    }

    if (nxt_port_queue_recv(fx.queue, qmsg) != -1) {
        nxt_log_error(NXT_LOG_NOTICE, thr->log,
                      "port queued fd test: the message refused after "
                      "EAGAIN left a READ_SOCKET mark with no datagram");
        goto done;
    }

    if (!nxt_test_fd_is_open(fd)
        || nxt_port_queued_fd_test_open_fds() != base
        || port->fd_messages != 0)
    {
        nxt_log_error(NXT_LOG_NOTICE, thr->log,
                      "port queued fd test: the message refused after "
                      "EAGAIN was not refused whole");
        goto done;
    }

    /* The same again with memory: accepted, and queued behind the mark. */

    port->socket.write_ready = 1;

    if (nxt_port_socket_write2(task, port, NXT_PORT_MSG_NEW_PORT, fd, -1,
                               2, 0, NULL)
        != NXT_OK)
    {
        nxt_log_error(NXT_LOG_NOTICE, thr->log,
                      "port queued fd test: a message was refused after "
                      "EAGAIN on a port below the bound");
        goto done;
    }

    nxt_port_queued_fd_test_drain_wq(&fx.engine.fast_work_queue);

    if (nxt_port_queued_fd_test_queued(port) != 1
        || port->fd_messages != 1
        || nxt_port_queued_fd_test_open_fds() != base + 1)
    {
        nxt_log_error(NXT_LOG_NOTICE, thr->log,
                      "port queued fd test: the message was not queued "
                      "after EAGAIN: %ui queued, %uD counted, %ui open",
                      nxt_port_queued_fd_test_queued(port), port->fd_messages,
                      nxt_port_queued_fd_test_open_fds());
        goto done;
    }

    /* The peer reads what filled the socket, then the message. */

    while (fill != 0) {
        if (recv(fx.pair[0], filler, sizeof(filler), MSG_DONTWAIT) == -1) {
            break;
        }

        fill--;
    }

    what = nxt_port_queued_fd_test_peer_next(task, &fx, &pm, &got);

    if (fill != 0
        || what != NXT_PORT_QUEUED_FD_TEST_SOCKET
        || pm.type != _NXT_PORT_MSG_NEW_PORT || pm.stream != 2
        || !nxt_port_queued_fd_test_same_file(got, &st))
    {
        nxt_log_error(NXT_LOG_NOTICE, thr->log,
                      "port queued fd test: the peer did not read the "
                      "message queued after EAGAIN (%ui)", what);
        goto done;
    }

    nxt_fd_close(got);
    got = -1;

    if (nxt_port_queued_fd_test_peer_next(task, &fx, &pm, &got)
        != NXT_PORT_QUEUED_FD_TEST_EMPTY
        || nxt_port_queued_fd_test_open_fds() != base
        || port->fd_messages != 0)
    {
        nxt_log_error(NXT_LOG_NOTICE, thr->log,
                      "port queued fd test: the message queued after EAGAIN "
                      "left something behind");
        goto done;
    }

    ret = NXT_OK;

done:

    nxt_port_test_msg_alloc_failures(0);

    if (got != -1) {
        nxt_fd_close(got);
    }

    nxt_port_queued_fd_test_fixture_close(thr, &fx);

    if (fd != -1) {
        nxt_fd_close(fd);
    }

    return ret;
}


/*
 * Sent inline.  The copy made ahead of the mark is released after the
 * write, with its place under the bound and its duplicates: more messages
 * than the bound must go through, one mark and one datagram each.
 *
 * Then the peer closes.  The send fails outright, which is the one refusal
 * left after the mark.  The caller still owns its descriptors, borrowed or
 * passed with NXT_PORT_MSG_CLOSE_FD, and nothing else stays open.
 */

static nxt_int_t
nxt_port_queued_fd_test_mark_inline(nxt_thread_t *thr)
{
    nxt_fd_t                           fd, fd2, got;
    nxt_int_t                          ret;
    nxt_uint_t                         i, base, what;
    nxt_task_t                         *task;
    nxt_port_t                         *port;
    struct stat                        st;
    nxt_port_msg_t                     pm;
    nxt_port_queued_fd_test_fixture_t  fx;

    if (nxt_port_queued_fd_test_fixture(thr, &fx) != NXT_OK) {
        return NXT_ERROR;
    }

    task = thr->task;
    port = fx.port;

    ret = NXT_ERROR;
    got = -1;
    fd2 = -1;

    fd = open("/dev/null", O_RDONLY);
    if (fd == -1 || fstat(fd, &st) != 0) {
        goto done;
    }

    fd2 = open("/dev/zero", O_RDONLY);
    if (fd2 == -1) {
        goto done;
    }

    base = nxt_port_queued_fd_test_open_fds();

    port->socket.write_ready = 1;

    for (i = 0; i < 2 * NXT_PORT_MAX_FD_MSGS + 2; i++) {
        if (nxt_port_socket_write2(task, port, NXT_PORT_MSG_NEW_PORT, fd, -1,
                                   i, 0, NULL)
            != NXT_OK
            || !nxt_queue_is_empty(&port->messages))
        {
            nxt_log_error(NXT_LOG_NOTICE, thr->log,
                          "port queued fd test: inline message %ui was not "
                          "sent", i);
            goto done;
        }

        what = nxt_port_queued_fd_test_peer_next(task, &fx, &pm, &got);

        if (what != NXT_PORT_QUEUED_FD_TEST_SOCKET
            || pm.type != _NXT_PORT_MSG_NEW_PORT || pm.stream != i
            || !nxt_port_queued_fd_test_same_file(got, &st))
        {
            nxt_log_error(NXT_LOG_NOTICE, thr->log,
                          "port queued fd test: the peer did not read "
                          "inline message %ui (%ui)", i, what);
            goto done;
        }

        nxt_fd_close(got);
        got = -1;
    }

    nxt_port_queued_fd_test_drain_wq(&fx.engine.fast_work_queue);

    if (nxt_port_queued_fd_test_peer_next(task, &fx, &pm, &got)
        != NXT_PORT_QUEUED_FD_TEST_EMPTY
        || nxt_port_queued_fd_test_open_fds() != base
        || port->fd_messages != 0)
    {
        nxt_log_error(NXT_LOG_NOTICE, thr->log,
                      "port queued fd test: the inline messages left "
                      "something behind: %ui open, expected %ui, %uD "
                      "counted", nxt_port_queued_fd_test_open_fds(), base,
                      port->fd_messages);
        goto done;
    }

    /* The peer goes away. */

    nxt_fd_close(fx.pair[0]);
    fx.pair[0] = -1;
    port->pair[0] = -1;

    base--;

    port->socket.write_ready = 1;

    if (nxt_port_socket_write2(task, port, NXT_PORT_MSG_NEW_PORT, fd, -1,
                               1, 0, NULL)
        != NXT_ERROR)
    {
        nxt_log_error(NXT_LOG_NOTICE, thr->log,
                      "port queued fd test: a message to a closed peer was "
                      "accepted");
        goto done;
    }

    port->socket.write_ready = 1;

    if (nxt_port_socket_write2(task, port,
                               NXT_PORT_MSG_NEW_PORT | NXT_PORT_MSG_CLOSE_FD,
                               fd2, -1, 2, 0, NULL)
        != NXT_ERROR)
    {
        nxt_log_error(NXT_LOG_NOTICE, thr->log,
                      "port queued fd test: a message to a closed peer was "
                      "accepted with NXT_PORT_MSG_CLOSE_FD");
        fd2 = -1;
        goto done;
    }

    nxt_port_queued_fd_test_drain_wq(&fx.engine.fast_work_queue);

    if (!nxt_test_fd_is_open(fd) || !nxt_test_fd_is_open(fd2)
        || nxt_port_queued_fd_test_open_fds() != base
        || port->fd_messages != 0)
    {
        nxt_log_error(NXT_LOG_NOTICE, thr->log,
                      "port queued fd test: the messages refused by a "
                      "closed peer were not refused whole: %ui open, "
                      "expected %ui, %uD counted",
                      nxt_port_queued_fd_test_open_fds(), base,
                      port->fd_messages);
        goto done;
    }

    ret = NXT_OK;

done:

    if (got != -1) {
        nxt_fd_close(got);
    }

    nxt_port_queued_fd_test_fixture_close(thr, &fx);

    if (fd != -1 && nxt_test_fd_is_open(fd)) {
        nxt_fd_close(fd);
    }

    if (fd2 != -1 && nxt_test_fd_is_open(fd2)) {
        nxt_fd_close(fd2);
    }

    return ret;
}


/*
 * The shared queue is full, so the mark cannot be published.  The message
 * is refused with NXT_AGAIN before anything of it is consumed.  The copy
 * made ahead of the mark is released each time: more refusals than the
 * bound must leave no place taken and no duplicate open, and a descriptor
 * passed with NXT_PORT_MSG_CLOSE_FD stays open.  Once the peer has read
 * the queue, it holds no mark, and the next message is accepted.
 */

static nxt_int_t
nxt_port_queued_fd_test_mark_full(nxt_thread_t *thr)
{
    int                                notify;
    nxt_fd_t                           fd, fd2, got;
    nxt_int_t                          ret, res;
    nxt_uint_t                         i, base, what, filled;
    nxt_task_t                         *task;
    nxt_port_t                         *port;
    struct stat                        st;
    nxt_port_msg_t                     pm, filler;
    nxt_port_queued_fd_test_fixture_t  fx;

    if (nxt_port_queued_fd_test_fixture(thr, &fx) != NXT_OK) {
        return NXT_ERROR;
    }

    task = thr->task;
    port = fx.port;

    ret = NXT_ERROR;
    got = -1;
    fd2 = -1;

    fd = open("/dev/null", O_RDONLY);
    if (fd == -1 || fstat(fd, &st) != 0) {
        goto done;
    }

    fd2 = open("/dev/zero", O_RDONLY);
    if (fd2 == -1) {
        goto done;
    }

    /* Fill the shared queue with queue messages. */

    nxt_memzero(&filler, sizeof(nxt_port_msg_t));
    filler.type = _NXT_PORT_MSG_DATA;

    for (filled = 0; filled <= NXT_PORT_QUEUE_SIZE; filled++) {
        filler.stream = filled;

        res = nxt_port_queue_send(fx.queue, &filler, sizeof(nxt_port_msg_t),
                                  &notify);
        if (res != NXT_OK) {
            break;
        }
    }

    if (res != NXT_AGAIN || filled == 0) {
        nxt_log_error(NXT_LOG_NOTICE, thr->log,
                      "port queued fd test: the shared queue did not fill "
                      "(%ui items, %d)", filled, (int) res);
        goto done;
    }

    base = nxt_port_queued_fd_test_open_fds();

    for (i = 0; i < NXT_PORT_MAX_FD_MSGS + 1; i++) {
        res = nxt_port_socket_write2(task, port, NXT_PORT_MSG_NEW_PORT, fd, -1,
                                     i, 0, NULL);

        if (res != NXT_AGAIN) {
            nxt_log_error(NXT_LOG_NOTICE, thr->log,
                          "port queued fd test: message %ui to a port with "
                          "a full queue answered %d, expected NXT_AGAIN",
                          i, (int) res);
            goto done;
        }
    }

    res = nxt_port_socket_write2(task, port,
                                 NXT_PORT_MSG_NEW_PORT | NXT_PORT_MSG_CLOSE_FD,
                                 fd2, -1, i, 0, NULL);

    if (res != NXT_AGAIN) {
        nxt_log_error(NXT_LOG_NOTICE, thr->log,
                      "port queued fd test: a message with "
                      "NXT_PORT_MSG_CLOSE_FD to a port with a full queue "
                      "answered %d, expected NXT_AGAIN", (int) res);

        if (res == NXT_OK) {
            fd2 = -1;
        }

        goto done;
    }

    nxt_port_queued_fd_test_drain_wq(&fx.engine.fast_work_queue);

    if (!nxt_test_fd_is_open(fd) || !nxt_test_fd_is_open(fd2)
        || !nxt_queue_is_empty(&port->messages)
        || nxt_port_queued_fd_test_open_fds() != base
        || port->fd_messages != 0)
    {
        nxt_log_error(NXT_LOG_NOTICE, thr->log,
                      "port queued fd test: the messages refused at a full "
                      "queue were not refused whole: %ui open, expected "
                      "%ui, %uD counted",
                      nxt_port_queued_fd_test_open_fds(), base,
                      port->fd_messages);
        goto done;
    }

    /* The peer reads the queue: only what filled it, and no mark. */

    for (i = 0; i < filled; i++) {
        what = nxt_port_queued_fd_test_peer_next(task, &fx, &pm, &got);

        if (what != NXT_PORT_QUEUED_FD_TEST_QUEUE
            || pm.type != _NXT_PORT_MSG_DATA || pm.stream != i)
        {
            nxt_log_error(NXT_LOG_NOTICE, thr->log,
                          "port queued fd test: the peer did not read "
                          "item %ui of the full queue (%ui)", i, what);
            goto done;
        }
    }

    if (nxt_port_queued_fd_test_peer_next(task, &fx, &pm, &got)
        != NXT_PORT_QUEUED_FD_TEST_EMPTY)
    {
        nxt_log_error(NXT_LOG_NOTICE, thr->log,
                      "port queued fd test: a message refused at a full "
                      "queue left something in the queue");
        goto done;
    }

    /* The queue has room again: the same message is accepted. */

    if (nxt_port_socket_write2(task, port, NXT_PORT_MSG_NEW_PORT, fd, -1,
                               NXT_PORT_QUEUED_FD_TEST_NEXT, 0, NULL)
        != NXT_OK)
    {
        nxt_log_error(NXT_LOG_NOTICE, thr->log,
                      "port queued fd test: a message was refused after the "
                      "full queue was read");
        goto done;
    }

    what = nxt_port_queued_fd_test_peer_next(task, &fx, &pm, &got);

    if (what != NXT_PORT_QUEUED_FD_TEST_SOCKET
        || pm.type != _NXT_PORT_MSG_NEW_PORT
        || pm.stream != NXT_PORT_QUEUED_FD_TEST_NEXT
        || !nxt_port_queued_fd_test_same_file(got, &st))
    {
        nxt_log_error(NXT_LOG_NOTICE, thr->log,
                      "port queued fd test: the peer did not read the "
                      "message sent after the full queue was read (%ui)",
                      what);
        goto done;
    }

    nxt_fd_close(got);
    got = -1;

    if (nxt_port_queued_fd_test_open_fds() != base || port->fd_messages != 0)
    {
        nxt_log_error(NXT_LOG_NOTICE, thr->log,
                      "port queued fd test: the message sent after the full "
                      "queue left something behind: %ui open, expected %ui, "
                      "%uD counted", nxt_port_queued_fd_test_open_fds(),
                      base, port->fd_messages);
        goto done;
    }

    ret = NXT_OK;

done:

    if (got != -1) {
        nxt_fd_close(got);
    }

    nxt_port_queued_fd_test_fixture_close(thr, &fx);

    if (fd != -1) {
        nxt_fd_close(fd);
    }

    if (fd2 != -1) {
        nxt_fd_close(fd2);
    }

    return ret;
}


/*
 * Refused because a descriptor cannot be duplicated.  The queued copy has
 * to own duplicates of borrowed descriptors, and F_DUPFD_CLOEXEC fails
 * with EMFILE when the process is at RLIMIT_NOFILE.  The leg lowers the
 * limit to what is open, so the message is refused for that reason, and
 * then checks what the two legs above check: no mark, and the next queue
 * message comes out.
 */

static nxt_int_t
nxt_port_queued_fd_test_mark_dup(nxt_thread_t *thr)
{
    nxt_fd_t                           fd, got, fillers[64];
    nxt_int_t                          ret, res;
    nxt_uint_t                         i, n, what;
    nxt_task_t                         *task;
    nxt_port_t                         *port;
    struct rlimit                      rlmt, low;
    nxt_port_msg_t                     pm;
    nxt_port_queued_fd_test_fixture_t  fx;

    if (nxt_port_queued_fd_test_fixture(thr, &fx) != NXT_OK) {
        return NXT_ERROR;
    }

    task = thr->task;
    port = fx.port;

    ret = NXT_ERROR;
    got = -1;
    n = 0;

    fd = open("/dev/null", O_RDONLY);
    if (fd == -1) {
        goto done;
    }

    if (getrlimit(RLIMIT_NOFILE, &rlmt) != 0) {
        goto done;
    }

    /*
     * No number at or above the limit can be given out.  The numbers
     * below it that are still free are taken by the fillers.
     */

    low = rlmt;
    low.rlim_cur = fd + 1;

    if (setrlimit(RLIMIT_NOFILE, &low) != 0) {
        nxt_log_error(NXT_LOG_NOTICE, thr->log,
                      "port queued fd test: mark after a failed dup leg "
                      "skipped, RLIMIT_NOFILE cannot be lowered (%E)",
                      nxt_errno);
        ret = NXT_OK;
        goto done;
    }

    for ( ;; ) {
        got = open("/dev/null", O_RDONLY);
        if (got == -1) {
            break;
        }

        if (n == nxt_nitems(fillers)) {
            nxt_fd_close(got);
            got = -1;

            (void) setrlimit(RLIMIT_NOFILE, &rlmt);

            nxt_log_error(NXT_LOG_NOTICE, thr->log,
                          "port queued fd test: mark after a failed dup leg "
                          "skipped, too many free descriptor numbers");
            ret = NXT_OK;
            goto done;
        }

        fillers[n++] = got;
    }

    res = nxt_port_socket_write2(task, port, NXT_PORT_MSG_NEW_PORT, fd, -1,
                                 1, 0, NULL);

    (void) setrlimit(RLIMIT_NOFILE, &rlmt);

    if (res != NXT_ERROR) {
        nxt_log_error(NXT_LOG_NOTICE, thr->log,
                      "port queued fd test: a message with a descriptor was "
                      "accepted with no descriptor number left for its "
                      "duplicate");
        goto done;
    }

    nxt_port_queued_fd_test_drain_wq(&fx.engine.fast_work_queue);

    if (!nxt_queue_is_empty(&port->messages)
        || !nxt_test_fd_is_open(fd)
        || port->fd_messages != 0)
    {
        nxt_log_error(NXT_LOG_NOTICE, thr->log,
                      "port queued fd test: the message refused for a "
                      "failed dup was not refused whole: %uD counted",
                      port->fd_messages);
        goto done;
    }

    if (nxt_port_socket_write2(task, port, NXT_PORT_MSG_DATA, -1, -1,
                               NXT_PORT_QUEUED_FD_TEST_NEXT, 0, NULL)
        != NXT_OK)
    {
        nxt_log_error(NXT_LOG_NOTICE, thr->log,
                      "port queued fd test: a queue message was refused "
                      "after a failed dup");
        goto done;
    }

    what = nxt_port_queued_fd_test_peer_next(task, &fx, &pm, &got);

    if (what == NXT_PORT_QUEUED_FD_TEST_STUCK) {
        nxt_log_error(NXT_LOG_NOTICE, thr->log,
                      "port queued fd test: the message refused for a "
                      "failed dup left a READ_SOCKET mark with no datagram, "
                      "the peer waits for it and reads nothing more");
        goto done;
    }

    if (what != NXT_PORT_QUEUED_FD_TEST_QUEUE
        || pm.type != _NXT_PORT_MSG_DATA
        || pm.stream != NXT_PORT_QUEUED_FD_TEST_NEXT)
    {
        nxt_log_error(NXT_LOG_NOTICE, thr->log,
                      "port queued fd test: the peer did not read the "
                      "queue message sent after the failed dup (%ui)", what);
        goto done;
    }

    ret = NXT_OK;

done:

    if (got != -1) {
        nxt_fd_close(got);
    }

    for (i = 0; i < n; i++) {
        nxt_fd_close(fillers[i]);
    }

    nxt_port_queued_fd_test_fixture_close(thr, &fx);

    if (fd != -1) {
        nxt_fd_close(fd);
    }

    return ret;
}


/*
 * How many descriptors this process holds open.  Counted by probing numbers
 * rather than by reading /proc, which is not there on every platform the C
 * suite builds on.
 */

static nxt_uint_t
nxt_port_queued_fd_test_open_fds(void)
{
    nxt_fd_t        fd;
    nxt_uint_t      n, limit;
    struct rlimit   rlmt;

    limit = 4096;

    if (getrlimit(RLIMIT_NOFILE, &rlmt) == 0
        && rlmt.rlim_cur != RLIM_INFINITY
        && rlmt.rlim_cur < limit)
    {
        limit = rlmt.rlim_cur;
    }

    n = 0;

    for (fd = 0; fd < (nxt_fd_t) limit; fd++) {
        if (nxt_test_fd_is_open(fd)) {
            n++;
        }
    }

    return n;
}


/*
 * Counts the alerts and passes every line on to the log the leg replaced,
 * so the refusal still shows in the output.
 */

static void nxt_cdecl
nxt_port_queued_fd_test_log(nxt_uint_t level, nxt_log_t *log,
    const char *fmt, ...)
{
    u_char     *p;
    va_list    args;
    nxt_log_t  *saved;
    u_char     msg[NXT_MAX_ERROR_STR];

    if (level == NXT_LOG_ALERT) {
        nxt_port_queued_fd_test_alerts++;
    }

    va_start(args, fmt);
    p = nxt_vsprintf(msg, msg + NXT_MAX_ERROR_STR - 1, fmt, args);
    va_end(args);

    *p = '\0';

    saved = nxt_port_queued_fd_test_saved_log;

    saved->handler(level, saved, "%s", msg);
}


static nxt_uint_t
nxt_port_queued_fd_test_queued(nxt_port_t *port)
{
    nxt_uint_t        n;
    nxt_queue_link_t  *lnk;

    n = 0;

    for (lnk = nxt_queue_first(&port->messages);
         lnk != nxt_queue_tail(&port->messages);
         lnk = nxt_queue_next(lnk))
    {
        n++;
    }

    return n;
}


static void
nxt_port_queued_fd_test_completion(nxt_task_t *task, void *obj, void *data)
{
    nxt_port_queued_fd_test_completions++;
}


static void
nxt_port_queued_fd_test_drain_wq(nxt_work_queue_t *wq)
{
    void                *obj, *data;
    nxt_task_t          *t;
    nxt_work_handler_t  handler;

    while (wq->head != NULL) {
        handler = nxt_work_queue_pop(wq, &t, &obj, &data);
        handler(t, obj, data);
    }
}


static nxt_bool_t
nxt_port_queued_fd_test_same_file(nxt_fd_t a, const struct stat *b)
{
    struct stat  st;

    if (a == -1 || fstat(a, &st) != 0) {
        return 0;
    }

    return st.st_dev == b->st_dev && st.st_ino == b->st_ino
           && st.st_rdev == b->st_rdev;
}


/* One datagram with its SCM_RIGHTS payload; -1 if none arrived. */

static nxt_fd_t
nxt_port_queued_fd_test_recv_fd(nxt_fd_t sock)
{
    ssize_t          n;
    nxt_fd_t         fd;
    struct iovec     iov;
    struct msghdr    mh;
    struct cmsghdr   *cm;
    u_char           payload[256];
    union {
        struct cmsghdr  align;
        u_char          space[CMSG_SPACE(sizeof(int) * 2)];
    } cbuf;

    iov.iov_base = payload;
    iov.iov_len = sizeof(payload);

    nxt_memzero(&mh, sizeof(mh));
    mh.msg_iov = &iov;
    mh.msg_iovlen = 1;
    mh.msg_control = &cbuf;
    mh.msg_controllen = sizeof(cbuf);

    n = recvmsg(sock, &mh, MSG_DONTWAIT);
    if (n < (ssize_t) sizeof(nxt_port_msg_t)) {
        return -1;
    }

    fd = -1;

    for (cm = CMSG_FIRSTHDR(&mh); cm != NULL; cm = NXT_CMSG_NXTHDR(&mh, cm)) {
        if (cm->cmsg_level == SOL_SOCKET && cm->cmsg_type == SCM_RIGHTS) {
            nxt_memcpy(&fd, CMSG_DATA(cm), sizeof(int));
            break;
        }
    }

    return fd;
}


/*
 * One datagram with its header and the first descriptor it carries, if any.
 * False if none arrived.
 */

static nxt_bool_t
nxt_port_queued_fd_test_recv(nxt_fd_t sock, nxt_port_msg_t *pm, nxt_fd_t *fd)
{
    ssize_t          n;
    struct iovec     iov;
    struct msghdr    mh;
    struct cmsghdr   *cm;
    u_char           payload[256];
    union {
        struct cmsghdr  align;
        u_char          space[CMSG_SPACE(sizeof(int) * 2)];
    } cbuf;

    *fd = -1;

    iov.iov_base = payload;
    iov.iov_len = sizeof(payload);

    nxt_memzero(&mh, sizeof(mh));
    mh.msg_iov = &iov;
    mh.msg_iovlen = 1;
    mh.msg_control = &cbuf;
    mh.msg_controllen = sizeof(cbuf);

    n = recvmsg(sock, &mh, MSG_DONTWAIT);
    if (n < (ssize_t) sizeof(nxt_port_msg_t)) {
        return 0;
    }

    nxt_memcpy(pm, payload, sizeof(nxt_port_msg_t));

    for (cm = CMSG_FIRSTHDR(&mh); cm != NULL; cm = NXT_CMSG_NXTHDR(&mh, cm)) {
        if (cm->cmsg_level == SOL_SOCKET && cm->cmsg_type == SCM_RIGHTS) {
            nxt_memcpy(fd, CMSG_DATA(cm), sizeof(int));
            break;
        }
    }

    return 1;
}
