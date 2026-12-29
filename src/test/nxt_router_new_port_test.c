/*
 * Copyright (C) F5, Inc.
 */

/*
 * Regression test for descriptor ownership in
 * nxt_router_new_port_handler() (src/nxt_router_port.c).
 *
 * An application NEW_PORT carries the worker's socket in fd[0] and the
 * queue it wants the router to map in fd[1].  The router maps the queue
 * and closes fd[1] afterwards -- but the failure branch of that mapping
 * used to return before the close, leaking the descriptor.
 *
 * That branch used to need the router to be out of address space, which is
 * why it went unnoticed.  Since the queue object is validated for size, a
 * peer decides when it is taken: it hands over a short object and the
 * router refuses it.  The dispatcher reclaims nothing once a handler has
 * returned (see nxt_port_recv_msg_close_fds()), so each refusal cost the
 * router a descriptor, which is the exhaustion the validation exists to
 * prevent.
 *
 * The port keeps fd[0]: it is the port's socket, and the port outlives the
 * message.  Only fd[1] is the message's to lose.
 *
 * The refusal itself is checked here too: the port must come back without a
 * queue.  A descriptor accounted for proves nothing about the mapping, and
 * the size check is what keeps a short object off the port -- mmap()
 * succeeds on one, and the router faults on the first access past its last
 * page.
 */

#include <nxt_main.h>
#include <nxt_port.h>
#include <nxt_port_queue.h>
#include <nxt_runtime.h>
#include <nxt_router.h>
#include <nxt_event_engine.h>
#include "nxt_tests.h"

#include <fcntl.h>
#include <sys/mman.h>

#if (NXT_HAVE_MEMFD_CREATE && NXT_HAVE_LINUX_MEMFD_H)
#include <linux/memfd.h>
#endif
#if (NXT_HAVE_MEMFD_CREATE)
#include <sys/syscall.h>
#endif


#if (NXT_HAVE_MEMFD_CREATE)

static void
nxt_router_new_port_test_rpc_handler(nxt_task_t *task,
    nxt_port_recv_msg_t *msg, void *data)
{
    nxt_uint_t  *calls = data;

    (*calls)++;
}

#endif


nxt_int_t
nxt_router_new_port_test(nxt_thread_t *thr)
{
#if !(NXT_HAVE_MEMFD_CREATE)

    nxt_thread_time_update(thr);
    nxt_log_error(NXT_LOG_NOTICE, thr->log,
                  "router new port test skipped: no memfd_create()");
    return NXT_OK;

#else

    nxt_mp_t                 *mp;
    nxt_fd_t                 sock, queue;
    nxt_buf_t                buf;
    nxt_task_t               *task;
    nxt_int_t                ret;
    nxt_uint_t               calls;
    nxt_port_t               *port, *port2, *reply_port;
#if (NXT_USE_CMSG_PID)
    nxt_port_t               *main_port;
#endif
    nxt_runtime_t            *rt, *saved_rt;
    nxt_event_engine_t       engine;
    nxt_port_recv_msg_t      msg;
    nxt_port_msg_new_port_t  new_port;

    nxt_thread_time_update(thr);
    nxt_log_error(NXT_LOG_NOTICE, thr->log, "router new port test started");

    ret = NXT_ERROR;
    sock = -1;
    queue = -1;
    port = NULL;
    port2 = NULL;
    reply_port = NULL;

    task = thr->task;
    task->thread = thr;

    mp = nxt_mp_create(1024, 128, 256, 32);
    if (nxt_slow_path(mp == NULL)) {
        return NXT_ERROR;
    }

    rt = nxt_mp_zalloc(mp, sizeof(nxt_runtime_t));
    if (nxt_slow_path(rt == NULL)) {
        nxt_mp_destroy(mp);
        return NXT_ERROR;
    }

    rt->mem_pool = mp;

    if (nxt_slow_path(nxt_thread_mutex_create(&rt->processes_mutex) != NXT_OK))
    {
        nxt_mp_destroy(mp);
        return NXT_ERROR;
    }

    /*
     * The minimal engine nxt_port_write_enable() needs, as
     * nxt_port_fail_test.c injects one: only fast_work_queue is set up, so
     * a path that reaches another member would read garbage.  The handler
     * under test does not get that far.
     */
    nxt_memzero(&engine, sizeof(engine));
    nxt_work_queue_cache_create(&engine.work_queue_cache, 1024);
    engine.fast_work_queue.cache = &engine.work_queue_cache;
    nxt_work_queue_name(&engine.fast_work_queue, "fast");

    saved_rt = thr->runtime;
    thr->runtime = rt;
    thr->engine = &engine;

    /*
     * Releasing the port's last reference reaches nxt_runtime_process_release(),
     * which frees inline when task->thread->engine is rt->main_engine and
     * otherwise posts the free to that engine -- NULL here, and a posted work
     * item would outlive this stack frame anyway.  Pointing it at the fixture's
     * own engine keeps the teardown synchronous.
     */
    rt->main_engine = &engine;

    /*
     * The port the message arrived on.  An application NEW_PORT that answers
     * a pending start carries a stream, and the handler refuses its port with
     * nxt_port_refuse_new_port().  The message has no known sender here, so
     * the refusal finds no port to write to and does nothing.
     *
     * The stream is what keeps the path under test short.  With stream 0 a
     * handler that took the queue would run on into the main app port lookup
     * -- an assertion the fixture cannot satisfy -- and then into a PORT_ACK
     * written through the queue it just took, faulting on the short mapping.
     * Either would kill the binary instead of failing the checks below.
     */
    reply_port = nxt_runtime_process_port_create(task, rt, nxt_pid, 0,
                                                 NXT_PROCESS_ROUTER);
    if (nxt_slow_path(reply_port == NULL)) {
        goto done;
    }

    /*
     * nxt_port_new() zeroes the port, and 0 is a descriptor teardown must
     * not close.
     */
    reply_port->pair[0] = -1;
    reply_port->pair[1] = -1;
    reply_port->socket.fd = -1;

    /*
     * A short queue: mmap() of the whole object over it would succeed and
     * fault later, so the size check has to refuse it here.
     */
    queue = syscall(SYS_memfd_create, "nxt_router_new_port_test", MFD_CLOEXEC);
    sock = open("/dev/null", O_RDONLY);

    if (queue == -1 || sock == -1) {
        nxt_log_alert(thr->log, "router new port test failed to open the "
                      "descriptors");
        goto done;
    }

    if (ftruncate(queue, nxt_pagesize) == -1) {
        nxt_log_alert(thr->log, "router new port test failed to size the "
                      "queue");
        goto done;
    }

    nxt_memzero(&new_port, sizeof(nxt_port_msg_new_port_t));

    new_port.pid = nxt_pid + 1;
    new_port.id = 1;
    new_port.type = NXT_PROCESS_APP;
    new_port.max_size = 1024;
    new_port.max_share = 1024;

    nxt_memzero(&buf, sizeof(nxt_buf_t));

    buf.mem.pos = (u_char *) &new_port;
    buf.mem.free = buf.mem.pos + sizeof(nxt_port_msg_new_port_t);

    nxt_memzero(&msg, sizeof(nxt_port_recv_msg_t));

    msg.buf = &buf;
    msg.fd[0] = sock;
    msg.fd[1] = queue;

    msg.port = reply_port;
    msg.port_msg.pid = new_port.pid;

#if (NXT_USE_CMSG_PID)
    /* Not main and not a prototype: a refusal must not end the start. */
    msg.cmsg_pid = reply_port->pid;
#endif

    calls = 0;

    /* An RPC needs a port that can be read.  Nothing reads this one. */
    reply_port->pair[0] = 0;

    msg.port_msg.stream = nxt_port_rpc_register_handler(task, reply_port,
                                          nxt_router_new_port_test_rpc_handler,
                                          nxt_router_new_port_test_rpc_handler,
                                          -1, &calls);

    reply_port->pair[0] = -1;

    if (msg.port_msg.stream == 0) {
        goto done;
    }

    nxt_router_new_port_handler(task, &msg);

    nxt_port_rpc_cancel(task, reply_port, msg.port_msg.stream);

    if (calls != 0) {
        nxt_log_alert(thr->log, "router new port test: a queue of an unknown "
                      "sender ended a start");
        goto done;
    }

    if (msg.fd[1] != -1 || nxt_test_fd_is_open(queue)) {
        nxt_log_alert(thr->log, "router new port test: a refused queue "
                      "leaked its descriptor");
        goto done;
    }

    queue = -1;

    if (msg.fd[0] != -1) {
        nxt_log_alert(thr->log, "router new port test: the port did not take "
                      "the socket");
        goto done;
    }

    /*
     * The port owns the socket now, so the test must not close it directly
     * -- but the port itself is the fixture's to release: it is registered
     * in rt->ports and holds both the descriptor and its own pool, and
     * destroying only the runtime pool below would leak them for the rest
     * of the test binary.
     */
    sock = -1;
    port = msg.u.new_port;

    /*
     * The point of the refusal: the short object must not be on the port.
     * The descriptor checks above say only that nothing leaked, and would
     * hold just as well for a handler that mapped the object and kept it.
     */
    if (port->queue != NULL) {
        nxt_log_alert(thr->log, "router new port test: a refused queue was "
                      "installed on the port");
        goto done;
    }

#if (NXT_USE_CMSG_PID)
    /*
     * The same port again, now from main.  The port of main is closed here,
     * so the refusal cannot be sent, and it ends the start with an error.
     */
    main_port = nxt_runtime_process_port_create(task, rt, nxt_pid + 4, 0,
                                                NXT_PROCESS_MAIN);
    if (nxt_slow_path(main_port == NULL)) {
        goto done;
    }

    main_port->pair[0] = -1;
    main_port->pair[1] = -1;
    main_port->socket.fd = -1;

    queue = syscall(SYS_memfd_create, "nxt_router_new_port_test", MFD_CLOEXEC);

    if (queue != -1 && ftruncate(queue, nxt_pagesize) == 0) {
        buf.mem.pos = (u_char *) &new_port;
        buf.mem.free = buf.mem.pos + sizeof(nxt_port_msg_new_port_t);

        msg.fd[0] = -1;
        msg.fd[1] = queue;
        msg.cmsg_pid = main_port->pid;

        reply_port->pair[0] = 0;

        msg.port_msg.stream = nxt_port_rpc_register_handler(task, reply_port,
                                          nxt_router_new_port_test_rpc_handler,
                                          nxt_router_new_port_test_rpc_handler,
                                          -1, &calls);

        reply_port->pair[0] = -1;

        nxt_router_new_port_handler(task, &msg);

        nxt_port_rpc_cancel(task, reply_port, msg.port_msg.stream);

        /* The handler closes it. */
        queue = msg.fd[1];
    }

    nxt_port_close(task, main_port);
    nxt_runtime_port_remove(task, main_port);

    if (calls != 1) {
        nxt_log_alert(thr->log, "router new port test: a refused queue of "
                      "main did not end the start");
        goto done;
    }
#endif

    /*
     * An application's main port (id 0) announced with no start stream.  The
     * handler has to tell the two ways that can happen apart, so both are
     * exercised here.
     *
     * First the duplicate: register (pid + 2, 0) with a stream, then send
     * that exact port again with none, as a worker that called
     * nxt_unit_ready() twice does once its prototype has retired the start
     * stream.  The port must survive unchanged -- falling through would
     * re-add it to the application hash and ack it a second time.
     */

    nxt_memzero(&new_port, sizeof(nxt_port_msg_new_port_t));

    new_port.pid = nxt_pid + 2;
    new_port.id = 0;
    new_port.type = NXT_PROCESS_APP;
    new_port.max_size = 1024;
    new_port.max_share = 1024;

    nxt_memzero(&buf, sizeof(nxt_buf_t));

    buf.mem.pos = (u_char *) &new_port;
    buf.mem.free = buf.mem.pos + sizeof(nxt_port_msg_new_port_t);

    nxt_memzero(&msg, sizeof(nxt_port_recv_msg_t));

    msg.buf = &buf;
    msg.fd[0] = -1;
    msg.fd[1] = -1;
    msg.port = reply_port;
    msg.port_msg.stream = 5;
    msg.port_msg.pid = new_port.pid;

    nxt_router_new_port_handler(task, &msg);

    port2 = msg.u.new_port;

    if (port2 == NULL || !msg.new_port_created) {
        nxt_log_alert(thr->log, "router new port test: the first main port "
                      "announcement did not create a port");
        goto done;
    }

    buf.mem.pos = (u_char *) &new_port;
    buf.mem.free = buf.mem.pos + sizeof(nxt_port_msg_new_port_t);

    nxt_memzero(&msg, sizeof(nxt_port_recv_msg_t));

    msg.buf = &buf;
    msg.fd[0] = -1;
    msg.fd[1] = -1;
    msg.port = reply_port;
    msg.port_msg.stream = 0;
    msg.port_msg.pid = new_port.pid;

    nxt_router_new_port_handler(task, &msg);

    if (msg.u.new_port != port2 || msg.new_port_created) {
        nxt_log_alert(thr->log, "router new port test: the repeated "
                      "announcement did not resolve to the registered port");
        goto done;
    }

    if (nxt_runtime_port_find(rt, new_port.pid, 0) != port2) {
        nxt_log_alert(thr->log, "router new port test: the repeated "
                      "announcement disturbed the registered port");
        goto done;
    }

    if (port2->app != NULL) {
        nxt_log_alert(thr->log, "router new port test: the repeated "
                      "announcement enrolled the port in an application");
        goto done;
    }

    /*
     * Then the other case: a main port the router has never seen, announced
     * with no stream.  No start is waiting on it and nothing else will
     * complete it, so the handler must undo the registration this message
     * caused rather than leave an orphan in the runtime.
     *
     * What this pins, honestly: with the check removed both cases reach
     * nxt_assert(port->id != 0) -- an abort in a debug build, compiled out in
     * a release one, where the orphan check below is what reports it.  So the
     * case has teeth either way.  What it does not cover is the other half of
     * the duplicate: ->port_hash_count being incremented past a declined
     * nxt_port_hash_add(), which needs an nxt_app_t the fixture does not
     * build.
     */

    new_port.pid = nxt_pid + 3;

    buf.mem.pos = (u_char *) &new_port;
    buf.mem.free = buf.mem.pos + sizeof(nxt_port_msg_new_port_t);

    nxt_memzero(&msg, sizeof(nxt_port_recv_msg_t));

    msg.buf = &buf;
    msg.fd[0] = -1;
    msg.fd[1] = -1;
    msg.port = reply_port;
    msg.port_msg.stream = 0;
    msg.port_msg.pid = new_port.pid;

    nxt_router_new_port_handler(task, &msg);

    if (nxt_runtime_port_find(rt, new_port.pid, 0) != NULL) {
        nxt_log_alert(thr->log, "router new port test: a streamless first "
                      "announcement was left registered");
        goto done;
    }

    ret = NXT_OK;

    nxt_log_error(NXT_LOG_NOTICE, thr->log, "router new port test passed");

done:

    if (queue != -1) {
        (void) close(queue);
    }

    if (sock != -1) {
        (void) close(sock);
    }

    if (port != NULL) {
        /*
         * Through the ownership path, not by destroying the pool directly:
         * nxt_port_mp_cleanup() asserts that the descriptors are gone and
         * the use count is zero, so a direct nxt_mp_destroy() aborts a debug
         * build even though it looks clean in a release one.  close() clears
         * pair[1]; remove() drops the rt->ports reference, which is the last
         * one, and the port is freed there.
         */
        nxt_port_close(task, port);
        nxt_runtime_port_remove(task, port);
    }

    if (port2 != NULL) {
        nxt_port_close(task, port2);
        nxt_runtime_port_remove(task, port2);
    }

    if (reply_port != NULL) {
        nxt_port_close(task, reply_port);
        nxt_runtime_port_remove(task, reply_port);
    }

    thr->runtime = saved_rt;
    thr->engine = NULL;

    nxt_work_queue_cache_destroy(&engine.work_queue_cache);
    nxt_thread_mutex_destroy(&rt->processes_mutex);
    nxt_mp_destroy(mp);

    return ret;

#endif
}
