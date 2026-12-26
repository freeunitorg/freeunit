
/*
 * Copyright (C) Igor Sysoev
 * Copyright (C) NGINX, Inc.
 */

#include <nxt_main.h>
#include <nxt_runtime.h>
#include <nxt_port.h>
#include <nxt_router.h>
#include <nxt_app_queue.h>
#include <nxt_port_queue.h>
#include <nxt_span.h>


static void nxt_port_release_work_handler(nxt_task_t *task, void *obj,
    void *data);
static void nxt_port_handler(nxt_task_t *task, nxt_port_recv_msg_t *msg);
static void nxt_port_queue_unmap(nxt_port_t *port);
#if (NXT_USE_CMSG_PID)
static nxt_bool_t nxt_port_router_exited(nxt_runtime_t *rt);
static void nxt_port_kill_unstarted(nxt_task_t *task, nxt_process_t *process);
static void nxt_port_replace_handler(nxt_task_t *task, nxt_port_t *router_port,
    void *data);
#endif

static nxt_atomic_uint_t nxt_port_last_id = 1;


/*
 * Map a queue a peer sent over a port.
 *
 * mmap() succeeds when the descriptor refers to an object shorter than the
 * mapping, and the first access past the object's last page raises SIGBUS
 * in this process -- main, the prototype or the router, depending on which
 * handler took the message.  That is cheaper for a hostile peer than
 * exhausting the descriptor table, so the size has to be validated before
 * the mapping is made.
 *
 * Only a short object is refused.  Both senders do size the queue with
 * ftruncate() to exactly the size the receiver maps -- nxt_shm_open() in
 * the runtime and nxt_unit_shm_open() in libunit -- but fstat() does not
 * have to report that size back: a shm object is rounded up to a page on
 * some systems, and the queue is not a whole number of pages, so requiring
 * the exact size would refuse every legitimate queue there.  A larger
 * object is harmless -- only the first size bytes are mapped, and every
 * access uses fixed offsets derived from the same type.
 *
 * The check does not make a hostile peer harmless: the sender keeps the
 * descriptor and can shrink the object after the check, and neither
 * MAP_POPULATE nor a probe read would close that window -- both only touch
 * the pages before the shrink.  Sealing the object is not available to the
 * receiver, and is Linux-only.  What the check does close is the whole
 * class of short objects a peer can simply hand over, which is what the
 * receiver can decide on its own.
 */

void *
nxt_port_queue_mmap(nxt_task_t *task, nxt_fd_t fd, size_t size)
{
    void         *mem;
    struct stat  queue_stat;

    if (nxt_slow_path(fstat(fd, &queue_stat) == -1)) {
        nxt_log(task, NXT_LOG_WARN, "fstat(%FD) failed %E", fd, nxt_errno);

        return NULL;
    }

    /*
     * Only a short object is refused, not a differing one: the producers
     * size the queue exactly, but fstat() does not have to report that.
     * A shm object is rounded up to a page on some systems, and the queue
     * is not a whole number of pages, so requiring equality would refuse
     * every legitimate queue there.
     */
    if (nxt_slow_path(queue_stat.st_size < (off_t) size)) {
        nxt_log(task, NXT_LOG_WARN, "port queue on descriptor %FD is %O "
                "bytes, less than the %uz it must hold", fd,
                queue_stat.st_size, size);

        return NULL;
    }

    mem = nxt_mem_mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);

    if (nxt_slow_path(mem == MAP_FAILED)) {
        nxt_log(task, NXT_LOG_WARN, "mmap(%FD) failed %E", fd, nxt_errno);

        return NULL;
    }

    return mem;
}


static void
nxt_port_mp_cleanup(nxt_task_t *task, void *obj, void *data)
{
    nxt_mp_t    *mp;
    nxt_port_t  *port;

    port = obj;
    mp = data;

    nxt_assert(port->pair[0] == -1);
    nxt_assert(port->pair[1] == -1);

    nxt_assert(port->use_count == 0);
    nxt_assert(port->app_link.next == NULL);
    nxt_assert(port->idle_link.next == NULL);

    nxt_assert(nxt_queue_is_empty(&port->messages));
    nxt_assert(nxt_lvlhsh_is_empty(&port->rpc_streams));
    nxt_assert(nxt_lvlhsh_is_empty(&port->rpc_peers));

    nxt_thread_mutex_destroy(&port->write_mutex);

    nxt_mp_free(mp, port);
}


nxt_port_t *
nxt_port_new(nxt_task_t *task, nxt_port_id_t id, nxt_pid_t pid,
    nxt_process_type_t type)
{
    nxt_mp_t    *mp;
    nxt_port_t  *port;

    mp = nxt_mp_create(1024, 128, 256, 32);

    if (nxt_slow_path(mp == NULL)) {
        return NULL;
    }

    port = nxt_mp_zalloc(mp, sizeof(nxt_port_t));

    if (nxt_fast_path(port != NULL)) {
        port->id = id;
        port->pid = pid;
        port->type = type;
        port->mem_pool = mp;
        port->use_count = 1;

        nxt_mp_cleanup(mp, nxt_port_mp_cleanup, task, port, mp);

        nxt_queue_init(&port->messages);
        nxt_queue_init(&port->frag_queue);
        nxt_thread_mutex_create(&port->write_mutex);

        port->queue_fd = -1;

    } else {
        nxt_mp_destroy(mp);
    }

    nxt_thread_log_debug("port %p %d:%d new, type %d", port, pid, id, type);

    return port;
}


#if (NXT_TESTS)
/* The next calls of nxt_port_post() to another engine fail. */
nxt_uint_t  nxt_port_test_post_failures;
#endif


/* nxt_port_post() holds the port until its engine has come to this. */

static void
nxt_port_close_post_handler(nxt_task_t *task, nxt_port_t *port, void *data)
{
    /*
     * On the port's own engine now: no write pass of this port is in
     * flight, so its static messages can be given back.  From the
     * closing engine this raced nxt_port_write_msgs(), which peeks the
     * head message and unlocks before it sends.
     */
    nxt_port_release_reserved_msgs(task, port);
}


/*
 * The only way a descriptor of a port is closed here.  The event leaves the
 * set first, while the number is still the port's.  Returns 1 if the set has
 * nothing of the port left, so no event comes for what waits to be sent.
 */

static nxt_bool_t
nxt_port_fd_close(nxt_task_t *task, nxt_port_t *port, nxt_fd_t *fd)
{
    nxt_bool_t  gone;

    gone = 0;

    if (port->engine != NULL && port->engine == task->thread->engine
        && port->socket.fd == *fd)
    {
        gone = nxt_fd_event_forget(port->engine, &port->socket);
    }

    nxt_fd_close(*fd);
    *fd = -1;

    return gone;
}


void
nxt_port_close(nxt_task_t *task, nxt_port_t *port)
{
    nxt_bool_t  queued, gone;

    nxt_debug(task, "port %p %d:%d close, type %d", port, port->pid,
              port->id, port->type);

    if (port->queue_fd != -1) {
        nxt_fd_close(port->queue_fd);
        port->queue_fd = -1;
    }

    if (port->main_app_port != NULL) {
        /*
         * A port of an application process in the router.  A request on
         * another engine holds a reference to the port and can be inside
         * nxt_port_socket_write2() now, with no lock.  So the queue stays
         * mapped, and the descriptor stays open and its number cannot be
         * reused, until nxt_port_release() drops them.  The port is closed
         * for everybody else: pair[1] is -1.  The router never has the read
         * end of such a port, so pair[0] keeps the descriptor.
         */

        if (port->pair[1] != -1) {
            nxt_port_close_app(task, port);

            if (port->app != NULL) {
                nxt_router_app_port_close(task, port);
            }
        }

        return;
    }

    /*
     * The engines count the write and error handlers they queue, and
     * the handlers count themselves back down: the event state alone
     * does not tell (eventport makes it inactive as soon as it queues
     * the handler, and nxt_port_fd_disable_write() can clear it under
     * a handler already queued on the other engines).  It is read
     * before the descriptors are closed, which removes the event.  From
     * another engine the counter and the event state are not read at all --
     * they belong to the port's engine -- and the close is always
     * handed to that engine, which also gives the static messages
     * back there (see nxt_port_close_post_handler()).
     */
    if (port->engine != NULL && port->engine != task->thread->engine) {
        queued = 1;

    } else {
        queued = (port->socket.handler_queued != 0
                  || nxt_fd_event_is_active(port->socket.write));
    }

    gone = 0;

    if (port->pair[0] != -1) {
        nxt_port_rpc_close(task, port);

        gone |= nxt_port_fd_close(task, port, &port->pair[0]);
    }

    if (port->pair[1] != -1) {
        gone |= nxt_port_fd_close(task, port, &port->pair[1]);

        if (port->app != NULL) {
            nxt_router_app_port_close(task, port);
        }
    }

    /*
     * The write event can have come together with the reason of this close, a
     * SIGCHLD.  Its handler is in the work queue then and has no reference, so
     * the port has to stay until that handler has run.  nxt_port_write_close()
     * can have closed the descriptor before.  nxt_port_release() has no
     * reference to give.  Another engine gets the work in its locked queue,
     * and without memory for it the port is left in place.
     */

    if (port->engine != NULL && nxt_atomic_load(&port->use_count) != 0
        && queued)
    {
        if (port->engine == task->thread->engine) {
            nxt_port_inc_use(port);

            nxt_work_queue_add(&port->engine->fast_work_queue,
                               nxt_port_release_work_handler,
                               &port->engine->task, port, NULL);

        } else {
            /*
             * The static messages are for the port's engine to give back,
             * also when the work cannot be posted: that engine can be
             * sending one of them now.
             */
            if (nxt_port_post(task, port, nxt_port_close_post_handler, NULL)
                != NXT_OK)
            {
                nxt_port_inc_use(port);
            }

            nxt_port_queue_unmap(port);
            return;
        }
    }

    /*
     * Nothing sends what waits here: not the removed event, and not a retry
     * timer.  A forked child does not drop them here.
     */

    if (gone) {
        nxt_port_drop_waiting(task, port);
    }

    /* The port can be released with its last static message. */

    nxt_port_queue_unmap(port);

    nxt_port_release_reserved_msgs(task, port);
}


static void
nxt_port_queue_unmap(nxt_port_t *port)
{
    size_t  size;

    if (port->queue != NULL) {
        size = (port->id == NXT_SHARED_PORT_ID) ? sizeof(nxt_app_queue_t)
                                                : sizeof(nxt_port_queue_t);
        nxt_mem_munmap(port->queue, size);

        port->queue = NULL;
    }
}


/*
 * Take a reference, unless the port has already dropped its last one.
 *
 * This is the counterpart of a lookup in process->ports: a reference derived
 * from a pointer that was found rather than from one the caller already
 * holds cannot use nxt_port_use(), because the port may be in teardown by
 * the time the increment lands.  Callers must hold rt->processes_mutex,
 * which nxt_port_release() also holds while it unlinks the port, so that
 * {find, ref} and {last drop, unlink} are mutually exclusive: a port still
 * reachable through process->ports either still has a reference, or has
 * already had its count latched at zero and fails here.
 *
 * Returns 1 when a reference was taken -- the caller then owns it and must
 * drop it with nxt_port_use(task, port, -1), outside the mutex.
 */

nxt_bool_t
nxt_port_use_unless_zero(nxt_port_t *port)
{
    nxt_atomic_int_t  c;

    for ( ;; ) {
        c = nxt_atomic_load(&port->use_count);

        if (c <= 0) {
            return 0;
        }

        if (nxt_atomic_cmp_set(&port->use_count, c, c + 1)) {
            return 1;
        }
    }
}


static void
nxt_port_release(nxt_task_t *task, nxt_port_t *port)
{
    nxt_runtime_t  *rt;

    nxt_debug(task, "port %p %d:%d release, type %d", port, port->pid,
              port->id, port->type);

    port->app = NULL;

    /* Still open if nxt_router_app_restart_handler() replaced it. */

    if (port->id == NXT_SHARED_PORT_ID && port->pair[1] != -1) {
        nxt_port_close(task, port);
    }

    /* Left by nxt_port_close() for the engines that held the port. */

    if (port->main_app_port != NULL) {

        if (port->pair[0] != -1) {
            (void) nxt_port_fd_close(task, port, &port->pair[0]);
        }

        nxt_port_queue_unmap(port);
    }

    /*
     * port->socket is embedded in the port, so it dies with the memory pool
     * released at the end of this function.  A change queued for it is held
     * by pointer in the engine's change batch and is dereferenced when that
     * batch is committed, which happens at the top of the next poll at the
     * latest -- after this release.  nxt_port_rearm_now() queues exactly such
     * a change, and nxt_port_write_msgs() calls it immediately before the
     * nxt_port_use() that can bring the count to zero and reach here.
     *
     * Unlike a connection, a port has no close handler to defer its own
     * teardown behind the next poll (nxt_conn_close_handler() does that with
     * a zero timer).  nxt_port_fd_close() removes the event at once or drops
     * its pending changes.  What is left pending is dropped here.
     *
     * A port with an engine is released on that engine's thread: the only
     * other path through nxt_port_use() carries the last drop across with a
     * work item.  A port that never reached nxt_port_read_enable() or
     * nxt_port_write_enable() has no engine and has queued nothing.
     *
     * ->socket.changing is the engines' own "a change may be buffered" bit.
     * On kqueue it is only ever a maybe -- set when a change is queued and
     * cleared only by the cancel, never by a flush -- so the test here can
     * ask for a scan that finds nothing, but it never skips a cancel that
     * was needed.
     *
     * port->engine is read as the engine the change was queued on, which it
     * is everywhere but one path: nxt_router_thread_exit_handler() points a
     * departed worker's port at the router's own engine before it drops the
     * last reference.  A change left in the departed engine's batch is not
     * found by the scan below, and is not committed either -- that engine is
     * never polled again and nxt_event_engine_free() releases it, batch and
     * all, a few lines further on.
     */

    if (port->engine != NULL && port->socket.changing) {
        nxt_fd_event_cancel_changes(port->engine, &port->socket);
    }

    if (port->link.next != NULL) {
        rt = task->thread->runtime;

        /*
         * The unlink happens under rt->processes_mutex so that it cannot
         * race a lookup in process->ports on another engine -- see
         * nxt_port_use_unless_zero().  use_count is zero here and stays
         * zero, so every reader that reaches the port through the queue
         * before the unlink takes the mutex and fails the try-ref, and every
         * reader after it cannot reach the port at all.
         *
         * rt->processes_mutex must stay a leaf (see nxt_process_use()), so
         * the process reference is dropped after the unlock:
         * nxt_process_use() takes the same mutex itself.
         */

        nxt_thread_mutex_lock(&rt->processes_mutex);

        nxt_process_port_remove(port);

        nxt_thread_mutex_unlock(&rt->processes_mutex);

        /*
         * nxt_process_port_add() is the only production path that links a
         * port, and it sets ->process and takes the reference with it.  A
         * port linked any other way (#425) has no reference to drop: this
         * used to be an nxt_assert(), which release builds compile out, and
         * nxt_process_use() then dereferenced NULL.  The unlink above still
         * has to happen -- the list would otherwise point into the pool
         * freed below.
         */
        if (nxt_fast_path(port->process != NULL)) {
            nxt_process_use(task, port->process, -1);

        } else {
            nxt_alert(task, "port %p %d:%d was linked to a process without "
                      "a process reference", port, port->pid, port->id);
        }
    }

    /* See nxt_router_new_port_handler(). */

    if (port->main_app_port != NULL && port->main_app_port != port) {
        nxt_port_use(task, port->main_app_port, -1);
    }

    nxt_mp_release(port->mem_pool);
}


nxt_port_id_t
nxt_port_get_next_id(void)
{
    return nxt_atomic_fetch_add(&nxt_port_last_id, 1);
}


void
nxt_port_reset_next_id(void)
{
    nxt_port_last_id = 1;
}


void
nxt_port_enable(nxt_task_t *task, nxt_port_t *port,
    const nxt_port_handlers_t *handlers)
{
    /*
     * The engine's port already carries this pid: it is created with it on
     * the main thread and published to rt->ports before the engine starts,
     * and the main thread can be looking it up while this thread runs.  A
     * redundant store would race that lookup's read, so store a pid only
     * when it is not there yet.
     */
    if (port->pid != nxt_pid) {
        port->pid = nxt_pid;
    }

    port->handler = nxt_port_handler;
    port->data = (nxt_port_handler_t *) (handlers);

    nxt_port_read_enable(task, port);
}


/*
 * TODO(audit-V5-medium): sender-type ACL for privileged port messages.
 *
 * The audit recommends rejecting application workers / prototypes
 * that forge cert/script/socket/access-log/etc. messages to the
 * main process.  A first draft was reverted because the
 * kernel-validated sender PID was not available on the existing
 * socketpair setup.  That blocker is gone: nxt_socketpair_create()
 * sets SO_PASSCRED on both ends (and libunit does the same on its
 * own sockets), NXT_HAVE_MSGHDR_CMSGCRED platforms get an SCM_CREDS
 * control message attached to every send by
 * nxt_socket_msg_oob_init(), and both receive paths in
 * nxt_port_socket.c fill msg->cmsg_pid.  Individual handlers are
 * being gated on nxt_recv_msg_cmsg_pid() one at a time --
 * nxt_main_process_created_handler(), nxt_main_start_process_handler(),
 * nxt_port_process_ready_handler(), nxt_proto_process_created_handler(),
 * nxt_proto_start_process_handler() and the cert/script/socket/
 * access-log handlers already are.  NEW_PORT and REMOVE_PID on the main
 * port go through nxt_main_gate_handler(), as the router main port goes
 * through nxt_router_gates[].
 *
 * What is left is the table-driven part: a per-message-type sender
 * ACL applied here, in the dispatcher, so that a handler which
 * forgets its own gate is still covered.  That still needs the
 * process-registration ordering sorted out -- dispatch can run
 * before the prototype has finished registering a child, so the ACL
 * cannot simply require an already registered sender.  Platforms
 * with neither SCM_CREDENTIALS nor SCM_CREDS (macOS, NetBSD,
 * OpenBSD, illumos) stay unauthenticated either way.
 * See https://github.com/andypost/unit/pull/14 review thread.
 */


static void
nxt_port_handler(nxt_task_t *task, nxt_port_recv_msg_t *msg)
{
    nxt_port_handler_t  handler, *handlers;

    if (nxt_fast_path(msg->port_msg.type < NXT_PORT_MSG_MAX)) {

        handlers = msg->port->data;
        handler = handlers[msg->port_msg.type];

        /*
         * The tables are designated initializers over a struct of named
         * slots, and most of them set only a few: an in-range type whose
         * slot the receiving process never filled is NULL, not a handler.
         */
        if (nxt_fast_path(handler != NULL)) {
            nxt_debug(task, "port %d: message type:%uD fds:%d,%d",
                      msg->port->socket.fd, msg->port_msg.type,
                      msg->fd[0], msg->fd[1]);

            handler(task, msg);

            return;
        }
    }

    nxt_alert(task, "port %d: unknown message type:%uD",
              msg->port->socket.fd, msg->port_msg.type);

    /*
     * The type is a byte off the wire, so any peer can name one that has
     * no handler.  Nothing runs to take the descriptors it attached.
     */
    nxt_port_recv_msg_close_fds(msg);
}


/*
 * Announce a port to every peer the send matrix pairs it with, carrying
 * "stream" so that the announcement doubles as the reply to the start RPC
 * the initiator armed.
 *
 * Returns NXT_OK when the announcement that answers that RPC was accepted
 * for delivery, so that the caller can read it as "the start has been
 * answered".
 *
 * That is the announcement addressed to the router, and only that one.  The
 * router owns the registration for every start: it registers the RPC on its
 * own port and then sends START_PROCESS elsewhere -- to main when a
 * prototype has to be forked and to the prototype when a worker has, but the
 * handler is armed on the router port in both cases
 * (nxt_router_start_app_process_handler() registers on the router port it
 * was called with, src/nxt_router.c:5069 and :459;
 * nxt_router_app_prefork() on rt->port_by_type[NXT_PROCESS_ROUTER],
 * src/nxt_router.c:3365).  Main forks the prototype but never owns the RPC
 * for it.  nxt_router_new_port_handler() then feeds a stream-bearing
 * NEW_PORT to nxt_port_rpc_handler() (src/nxt_router.c:788-791), which is
 * what retires the registration.  NXT_OK here means the announcement was
 * queued for the router, not that the router acted on it: a router that has
 * no free descriptor or cannot map the queue of the port refuses the port,
 * see nxt_port_new_port_refused_handler().
 *
 * Aggregating every peer instead would be wrong in the direction that costs
 * correctness: when the prototype announces a worker it writes to main as
 * well as to the router, and a failure to main with the router's write
 * accepted would keep a stream the router has already retired -- exactly the
 * wrapped-counter hazard the caller clears it to avoid.  A failed write to
 * any other peer is logged and does not change the answer; it is a delivery
 * problem for that peer, not evidence about the start.
 *
 * With no router peer at all there is nothing to report on and NXT_OK is the
 * honest answer: an initiator that is not in this runtime has no
 * registration here to keep alive for.  That is the boot-time shape, where
 * main announces the core processes with stream 0 and clearing is a no-op.
 */

/* TODO join with process_ready and move to nxt_main_process.c */
nxt_inline nxt_int_t
nxt_port_send_new_port(nxt_task_t *task, nxt_runtime_t *rt,
    nxt_port_t *new_port, uint32_t stream)
{
    nxt_int_t      ret;
    nxt_port_t     *port;
    nxt_process_t  *process;

#if (NXT_TESTS)
    nxt_port_test_broadcasts++;
#endif

    nxt_debug(task, "new port %d for process %PI",
              new_port->pair[1], new_port->pid);

    ret = NXT_OK;

    nxt_runtime_process_each(rt, process) {

        if (process->pid == new_port->pid || process->pid == nxt_pid
            || nxt_queue_is_empty(&process->ports))
        {
            continue;
        }

        port = nxt_process_port_first(process);

        /*
         * The process has exited, but its record can stay with a message that
         * was not sent.  An exited router must not decide about a start: a
         * new one can be here too.
         */
        if (port->pair[1] == -1) {
            continue;
        }

        if (nxt_proc_send_matrix[port->type][new_port->type]) {
            if (nxt_slow_path(nxt_port_send_port(task, port, new_port, stream)
                              != NXT_OK))
            {
                if (port->type == NXT_PROCESS_ROUTER) {
                    ret = NXT_ERROR;

                } else {
                    nxt_log(task, NXT_LOG_WARN, "failed to announce the port "
                            "of process %PI to process %PI", new_port->pid,
                            port->pid);
                }
            }
        }

    } nxt_runtime_process_loop;

    return ret;
}


nxt_int_t
nxt_port_send_port(nxt_task_t *task, nxt_port_t *port, nxt_port_t *new_port,
    uint32_t stream)
{
    nxt_int_t                ret;
    nxt_buf_t                *b;
    nxt_port_msg_new_port_t  *msg;

    b = nxt_buf_mem_ts_alloc(task, task->thread->engine->mem_pool,
                             sizeof(nxt_port_data_t));
    if (nxt_slow_path(b == NULL)) {
        return NXT_ERROR;
    }

    nxt_debug(task, "send port %FD to process %PI",
              new_port->pair[1], port->pid);

    b->mem.free += sizeof(nxt_port_msg_new_port_t);
    msg = (nxt_port_msg_new_port_t *) b->mem.pos;

    msg->id = new_port->id;
    msg->pid = new_port->pid;
    msg->max_size = port->max_size;
    msg->max_share = port->max_share;
    msg->type = new_port->type;

    ret = nxt_port_socket_write2(task, port, NXT_PORT_MSG_NEW_PORT,
                                 new_port->pair[1], new_port->queue_fd,
                                 stream, 0, b);

    if (nxt_slow_path(ret != NXT_OK)) {
        /*
         * Still ours, and nobody else can reach it: b never leaves this
         * function, so a caller that sees the failure has nothing to
         * complete.  The descriptors are borrowed from new_port and stay
         * with it, as they do on the success path -- NEW_PORT carries no
         * NXT_PORT_MSG_CLOSE_FD.
         */

        nxt_work_queue_add(&task->thread->engine->fast_work_queue,
                           b->completion_handler, task, b, b->parent);
    }

    return ret;
}


/*
 * The router tells main or a prototype that it could not take the port of a
 * child, see nxt_port_new_port_refused_handler().  If it cannot be told, the
 * start ends with an error here.  Returns NXT_ERROR if "msg" is not a NEW_PORT
 * of main or of a prototype for a start.
 */

nxt_int_t
nxt_port_refuse_new_port(nxt_task_t *task, nxt_port_recv_msg_t *msg)
{
#if (NXT_USE_CMSG_PID)
    nxt_buf_t                *b;
    nxt_port_t               *port;
    nxt_port_msg_new_port_t  new_port_msg;

    if (msg->port->type != NXT_PROCESS_ROUTER
        || msg->port_msg.stream == 0
        || nxt_port_new_port_msg(msg, &new_port_msg) != NXT_OK)
    {
        return NXT_ERROR;
    }

    port = nxt_runtime_port_find(task->thread->runtime,
                                 nxt_recv_msg_cmsg_pid(msg), 0);

    if (nxt_slow_path(port == NULL
                      || (port->type != NXT_PROCESS_MAIN
                          && port->type != NXT_PROCESS_PROTOTYPE)))
    {
        return NXT_ERROR;
    }

    /*
     * The router has closed the port of a prototype that it stops.  The port
     * stays in the runtime until the prototype exits.
     */
    if (nxt_slow_path(port->pair[1] == -1)) {
        goto fail;
    }

    b = nxt_buf_mem_ts_alloc(task, task->thread->engine->mem_pool,
                             sizeof(new_port_msg.pid));
    if (nxt_slow_path(b == NULL)) {
        goto fail;
    }

    b->mem.free = nxt_cpymem(b->mem.free, &new_port_msg.pid,
                             sizeof(new_port_msg.pid));

    if (nxt_fast_path(nxt_port_socket_write(task, port,
                                            NXT_PORT_MSG_NEW_PORT_REFUSED, -1,
                                            msg->port_msg.stream, 0, b)
                      == NXT_OK))
    {
        return NXT_OK;
    }

    nxt_work_queue_add(&task->thread->engine->fast_work_queue,
                       b->completion_handler, task, b, b->parent);

fail:

    /*
     * The child stays, but the start must not wait for ever.  The sender is
     * checked above, so a forged message does not end it.
     */
    nxt_port_rpc_error(task, msg->port, msg->port_msg.stream);

    return NXT_OK;
#else
    return NXT_ERROR;
#endif
}


/*
 * The router has lost a descriptor that a worker sends only once: a segment of
 * shared memory, or the port of a thread.  The worker does not know it.  Its
 * later responses in the segment would fail, or the thread would get no
 * requests, until the worker exits.  So the worker gets a graceful QUIT: it
 * ends its requests and exits, and the router starts a new one when it needs
 * it, as after "limits": {"requests"}.
 */

void
nxt_port_replace_sender(nxt_task_t *task, nxt_port_recv_msg_t *msg)
{
#if (NXT_USE_CMSG_PID)
    nxt_pid_t   pid;
    nxt_port_t  *router_port;

    if (msg->port->type != NXT_PROCESS_ROUTER) {
        return;
    }

    pid = nxt_recv_msg_cmsg_pid(msg);
    router_port = task->thread->runtime->port_by_type[NXT_PROCESS_ROUTER];

    /* Only the main thread may read rt->ports. */

    if (nxt_slow_path(nxt_port_post(task, router_port,
                                    nxt_port_replace_handler,
                                    (void *) (intptr_t) pid)
                      != NXT_OK))
    {
        nxt_alert(task, "process %PI is not replaced: no memory", pid);
    }
#endif
}


#if (NXT_USE_CMSG_PID)

static void
nxt_port_replace_handler(nxt_task_t *task, nxt_port_t *router_port, void *data)
{
    nxt_pid_t   pid;
    nxt_port_t  *port;

    pid = (nxt_pid_t) (intptr_t) data;

    port = nxt_runtime_port_find(task->thread->runtime, pid, 0);

    if (port == NULL
        || port->type != NXT_PROCESS_APP
        || port->pair[1] == -1
        || port->process->replaced)
    {
        return;
    }

    /*
     * The router asks the worker to quit and gives its capacity slot back
     * through the drain accounting, so a replacement can start while this
     * worker finishes the request it has already taken.
     */
    nxt_router_app_port_replace(task, port);
}

#endif


/*
 * Copies the body of a NEW_PORT message.  The sender sets the size.  A body
 * shorter than nxt_port_msg_new_port_t is an error: the missing bytes would
 * come from an earlier message in the same buffer.  The sender also sets the
 * type, and the receiver uses it as an index of rt->port_by_type[] and of
 * nxt_proc_send_matrix[], so a type out of range is an error too.
 */

nxt_int_t
nxt_port_new_port_msg(const nxt_port_recv_msg_t *msg,
    nxt_port_msg_new_port_t *out)
{
    nxt_span_t  span;

    if (nxt_slow_path(msg->buf == NULL)) {
        return NXT_ERROR;
    }

    nxt_span_init(&span, msg->buf->mem.pos, msg->buf->mem.free);

    if (nxt_slow_path(nxt_span_copy(&span, out, sizeof(*out)) != 0)) {
        return NXT_ERROR;
    }

    if (nxt_slow_path((nxt_uint_t) out->type >= NXT_PROCESS_MAX)) {
        return NXT_ERROR;
    }

    return NXT_OK;
}


void
nxt_port_new_port_handler(nxt_task_t *task, nxt_port_recv_msg_t *msg)
{
    nxt_port_t               *port;
    nxt_runtime_t            *rt;
    nxt_port_msg_new_port_t  new_port_msg;

    rt = task->thread->runtime;

    /*
     * The message arrives on the stack of nxt_port_read_handler() with the
     * union uninitialized, and every caller of this handler reads
     * msg->u.new_port on return, so a path that creates no port has to say
     * so rather than leave the garbage the stack happened to hold.
     */
    msg->u.new_port = NULL;
    msg->new_port_created = 0;

    if (nxt_slow_path(nxt_port_new_port_msg(msg, &new_port_msg) != NXT_OK)) {
        nxt_alert(task, "process %PI sent a short or bad new port message; "
                  "refused", msg->port_msg.pid);

        nxt_port_recv_msg_close_fds(msg);
        return;
    }

    nxt_debug(task, "new port %d received for process %PI:%d",
              msg->fd[0], new_port_msg.pid, new_port_msg.id);

    port = nxt_runtime_port_find(rt, new_port_msg.pid, new_port_msg.id);
    if (port != NULL) {
        nxt_debug(task, "port %PI:%d already exists", new_port_msg.pid,
              new_port_msg.id);

        msg->u.new_port = port;

        /* The socket is refused: the port keeps the pair it was built with. */
        if (msg->fd[0] != -1) {
            nxt_fd_close(msg->fd[0]);
            msg->fd[0] = -1;
        }

        /*
         * The queue descriptor is left to the caller unless the port has a
         * queue already.  An existing port without one is not an anomaly
         * but the normal path in the main process:
         * nxt_main_process_whoami_handler() creates every application port
         * at WHOAMI time, before the NEW_PORT
         * announcing that same port -- and its queue -- arrives, so this
         * branch is the only place main can ever be handed the queue of a
         * worker.  Refusing fd[1] here outright leaves port->queue NULL, and
         * a queueless sender falls back to a plain socket write that libunit
         * parks waiting for a READ_SOCKET marker which never comes, stranding
         * every CHANGE_FILE and QUIT main sends to its workers.
         *
         * A port that already has a queue does refuse the descriptor: mapping
         * it again would re-point a live port's queue at memory this message
         * chose, dropping the mapping the port was built with.  Every caller
         * maps fd[1] only while it is still set, so clearing it here
         * suppresses that without racing them.
         */
        if (port->queue != NULL && msg->fd[1] != -1) {
            nxt_fd_close(msg->fd[1]);
            msg->fd[1] = -1;
        }

        return;
    }

    port = nxt_runtime_process_port_create(task, rt, new_port_msg.pid,
                                           new_port_msg.id,
                                           new_port_msg.type);
    if (nxt_slow_path(port == NULL)) {
        nxt_port_recv_msg_close_fds(msg);
        return;
    }

    nxt_fd_nonblocking(task, msg->fd[0]);

    port->pair[0] = -1;
    port->pair[1] = msg->fd[0];

    /* The port owns the descriptor now. */
    msg->fd[0] = -1;

    port->max_size = new_port_msg.max_size;
    port->max_share = new_port_msg.max_share;

    port->socket.task = task;

    nxt_port_write_enable(task, port);

    msg->u.new_port = port;
    msg->new_port_created = 1;

    /*
     * fd[1] is deliberately left in the message: it is the queue of the
     * port just created, and only the caller knows whether this process
     * maps port queues at all and with which size.  The same applies on
     * the branch above when the port exists but has no queue yet.  Every
     * caller therefore has to close it once it is done -- which is why the
     * refusing paths clear it instead, so that "still set" means "yours".
     */
}

/* TODO move to nxt_main_process.c */
void
nxt_port_process_ready_handler(nxt_task_t *task, nxt_port_recv_msg_t *msg)
{
    void           *mem;
    uint32_t       stream;
    nxt_port_t     *port;
    nxt_process_t  *process;
    nxt_runtime_t  *rt;

    rt = task->thread->runtime;

    /* Unreferenced: main and prototype processes run a single engine. */

    /*
     * The lookup stays on msg->port_msg.pid: it is the key of the runtime
     * hash.  The kernel-validated sender PID cannot replace it, because the
     * prototype installs this handler too, and there SCM_CREDENTIALS
     * carries the namespace-local pid of a pid-isolated worker while the
     * hash is keyed on the global one (see nxt_proto_process_created_handler(),
     * which uses the two as distinct values, and nxt_process_create()
     * refusing to register an isolated pid).  It authenticates the resolved
     * process instead, right below.
     */
    process = nxt_runtime_process_find(rt, msg->port_msg.pid);
    if (nxt_slow_path(process == NULL)) {
        nxt_port_recv_msg_close_fds(msg);
        return;
    }

#if (NXT_USE_CMSG_PID)
    /*
     * Authenticate the sender before anything else is read or written: the
     * port socket of the main or the prototype process is duplicated into
     * every child (nxt_proc_keep_matrix[]), the wire pid in the message is
     * chosen by the sender, and the handler below re-points the named
     * process's port at the queue this message carries.  Without this gate
     * any worker can announce a sibling and hand the receiver a shared
     * memory queue of its own making.
     *
     * The credential is compared against process->isolated_pid, and only
     * against it.  isolated_pid is by construction the pid of the process
     * as the receiver sees it -- the fork() return value in
     * nxt_process_create(), left alone when nxt_proto_process_created_handler()
     * rewrites process->pid to the global pid of a pid-isolated worker.
     * Accepting process->pid as well would be a bypass: inside a pid
     * namespace another task whose namespace-local pid happens to equal the
     * victim's global pid would pass, and a compromised worker can fork
     * towards such a collision.
     *
     * A non-positive isolated_pid means the record was not created by a
     * fork() in this process -- nxt_runtime_process_get() only fills
     * ->pid -- so there is nothing to authenticate against and no
     * legitimate PROCESS_READY to lose: a worker announces itself to its
     * parent prototype, and main's own children are all forked by main.
     * Reject rather than compare, so that a cmsg_pid of 0 or the -1 that
     * the shared-memory queue path leaves in place (see
     * nxt_port_queue_read_handler()) cannot match by accident.
     */
    if (nxt_slow_path(process->isolated_pid <= 0
                      || nxt_recv_msg_cmsg_pid(msg) != process->isolated_pid))
    {
        nxt_alert(task, "process %PI sent PROCESS_READY claiming process %PI",
                  nxt_recv_msg_cmsg_pid(msg), msg->port_msg.pid);
        nxt_port_recv_msg_close_fds(msg);
        return;
    }
#endif

    /*
     * A repeated PROCESS_READY from the authenticated owner is not
     * rejected: on ucred and cmsgcred platforms the gate above has already
     * turned a forged repeat into a rejection, and a genuine one has to
     * keep working -- the process may legitimately re-announce a new queue,
     * and refusing it would strand the process on the mapping it has.  It
     * replaces the mapping instead, as it did before this check existed,
     * and the previous mapping is released below rather than leaked.
     * nxt_assert() is not used because it compiles out in release builds,
     * leaving no diagnostic at all.
     */
    if (nxt_slow_path(process->state == NXT_PROCESS_STATE_READY)) {
        nxt_log(task, NXT_LOG_WARN, "repeated PROCESS_READY claiming "
                "process %PI", msg->port_msg.pid);
    }

    /*
     * Every guard here rejects before the state is set: a message that is
     * not acted upon must leave no trace.  Marking a process ready and only
     * then rejecting it would make the next, legitimate PROCESS_READY trip
     * the guard above -- and, before the start stream was tied to the
     * announcement at the tail of this handler, would have let
     * nxt_main_process_sigchld_handler() clear the start stream of a process
     * that never finished starting, dropping the REMOVE_PID that cancels the
     * pending start RPC.
     */
    if (nxt_slow_path(nxt_queue_is_empty(&process->ports))) {
        nxt_log(task, NXT_LOG_WARN, "PROCESS_READY claiming process %PI, "
                "which has no ports", msg->port_msg.pid);
        nxt_port_recv_msg_close_fds(msg);
        return;
    }

    /*
     * The start already failed and the process was killed for it.  Acting on
     * a retransmission would signal that pid a second time, and once it has
     * been reaped the pid may name an unrelated process.
     */
    if (nxt_slow_path(process->start_failed)) {
        nxt_log(task, NXT_LOG_WARN, "PROCESS_READY claiming process %PI, "
                "whose start has already failed", msg->port_msg.pid);
        nxt_port_recv_msg_close_fds(msg);
        return;
    }

    port = nxt_process_port_first(process);

    if (msg->fd[0] != -1) {
        mem = nxt_port_queue_mmap(task, msg->fd[0], sizeof(nxt_port_queue_t));

        if (nxt_fast_path(mem != NULL)) {
            /*
             * Release what a previous PROCESS_READY installed, so that
             * replacing the queue does not leak the old mapping and its
             * descriptor.  The size follows nxt_port_close() -- an app
             * queue is mapped for the port with the reserved id.
             */
            if (port->queue_fd != -1) {
                nxt_fd_close(port->queue_fd);
                port->queue_fd = -1;
            }

            if (port->queue != NULL) {
                nxt_mem_munmap(port->queue,
                               (port->id == (nxt_port_id_t) -1)
                                   ? sizeof(nxt_app_queue_t)
                                   : sizeof(nxt_port_queue_t));
                port->queue = NULL;
            }

            port->queue_fd = msg->fd[0];
            port->queue = mem;

            /* The port owns the descriptor now. */
            msg->fd[0] = -1;

        } else if (port->queue != NULL) {
            nxt_log(task, NXT_LOG_WARN, "process %PI ready: cannot map "
                    "the replacement queue, keeping the current one",
                    msg->port_msg.pid);
        }
    }

    /*
     * One test for both ways an application worker can end up with no queue:
     * a descriptor that could not be mapped, and no descriptor at all.
     *
     * The second is not hypothetical.  Only libunit attaches a queue to
     * PROCESS_READY, and it always does (nxt_unit.c:1050) -- the processes
     * that legitimately send fd -1 are the core ones, which announce to main
     * and are not NXT_PROCESS_APP.  But at the receiver's RLIMIT_NOFILE the
     * kernel delivers the payload and the credential while discarding
     * SCM_RIGHTS and setting MSG_CTRUNC, which nothing here inspects, so an
     * authenticated READY can arrive with its descriptor silently gone.
     * Treating that as ready would broadcast the same unreachable port that
     * issue #231 is about, by a different road.
     *
     * A queueless APP port is therefore a failed start either way, and the
     * distinction that matters is not how the descriptor was lost but that
     * the worker cannot be reached on it: no fallback to the socket exists,
     * because a libunit process only delivers a socket message after
     * dequeuing the READ_SOCKET marker that nxt_port_socket_write2() emits
     * under port->queue != NULL.  A queueless sender never emits the marker,
     * its messages are suspended undelivered, and the second one fails the
     * worker with "too many port socket messages".
     *
     * A repeated READY whose replacement mapping failed keeps the queue it
     * has and is not a failed start -- it is excluded here by port->queue.
     */

    if (port->queue == NULL && port->type == NXT_PROCESS_APP) {
#if (NXT_USE_CMSG_PID)
        /*
         * The whole arm, not only the kill, is confined to the
         * platforms that authenticate the sender.  Every step of it
         * is destructive -- it refuses the announcement, strands the
         * process at CREATED and signals it -- and none of that is
         * safe to do on a message that cannot be attributed.
         *
         * Acting on an unauthenticated message would also be worse
         * than the bug it fixes: without the kill below there is
         * nothing to reap the worker, so the prototype never sends
         * the REMOVE_PID that fails the start, and the latch refuses
         * every retransmission -- a start pending forever rather
         * than one that fails. Elsewhere the old behaviour stands
         * until NEW_PORT and PROCESS_READY carry provenance
         * everywhere; that is issue #223.
         */

        nxt_alert(task, "process %PI ready: cannot map the queue; "
                  "failing the start", msg->port_msg.pid);

        /*
         * The tail below is not reached, so close what the sender
         * attached here instead: the descriptor that could not be
         * mapped, and fd[1], which this handler never uses.
         */
        nxt_port_recv_msg_close_fds(msg);

        /*
         * A retransmitted PROCESS_READY must not signal again: the
         * pid has been killed and, once reaped, may name an
         * unrelated process.  The state cannot carry this, because
         * the process has to stay at CREATED.
         */
        process->start_failed = 1;

        /*
         * The kill only fails the start if somebody notices the
         * death, and the prototype's SIGCHLD handler notifies the
         * others for any state but CREATING
         * (nxt_application.c:907).
         *
         * The record is normally CREATED by then: the worker sends
         * PROCESS_CREATED first (nxt_process.c:918) and the
         * prototype sets the state when it handles it
         * (nxt_application.c:769).  Both messages travel the same
         * socketpair, so READY cannot overtake CREATED.  It can
         * however be LOST: if that write hits EAGAIN the message is
         * buffered on the port (nxt_port_socket.c:331-359) and the
         * worker then enters init->start and never returns to its
         * loop to flush it, while libunit makes the descriptor
         * blocking and sends READY regardless.  The record is then
         * still CREATING here.
         *
         * Advancing it is what guarantees the REMOVE_PID that
         * carries the start stream; leaving it at CREATING would
         * kill the worker and still leave the start pending, which
         * is the wedge this arm exists to end.
         *
         * CREATED, not READY: it never became usable.  The start
         * stream survives either way -- this arm returns above the
         * announcement at the tail of this handler, which is the
         * only thing that clears it -- so the REMOVE_PID this
         * guarantees still carries it.
         */
        if (process->state == NXT_PROCESS_STATE_CREATING) {
            process->state = NXT_PROCESS_STATE_CREATED;
        }

        /*
         * The process is left at CREATED because nothing about it
         * ever became ready, and that costs the release nothing:
         * an app worker announces itself to the prototype, whose
         * SIGCHLD handler notifies the others whenever the state is
         * anything but CREATING (nxt_application.c:907), so CREATED
         * and READY travel the same path.  The stream that REMOVE_PID
         * carries -- the one the router turns into the start's
         * RPC_ERROR -- was set by the prototype when it forked the
         * worker (nxt_application.c:672) and is untouched here.
         */
        nxt_port_kill_unstarted(task, process);

        return;
#else
        /*
         * See above: with no kernel-validated sender pid the start
         * cannot be failed safely, so the announcement stands and
         * the port stays unreachable.  This is issue #231 as it was.
         */
        nxt_alert(task, "process %PI ready: cannot map the queue; "
                  "the process cannot be reached on this port",
                  msg->port_msg.pid);
#endif
    }

    /*
     * Set below the mapping, not above it: a PROCESS_READY that cannot be
     * acted upon must leave the process at CREATED (see the failure arm).
     * Core processes -- router, controller, prototype -- send fd -1 and skip
     * the block entirely, so they become READY here as they always did.
     */
    process->state = NXT_PROCESS_STATE_READY;

    nxt_debug(task, "process %PI ready", msg->port_msg.pid);

    /*
     * Close whatever the sender attached and the port did not take over:
     * fd[1] is never used here, and fd[0] survives a failed mapping.
     */
    nxt_port_recv_msg_close_fds(msg);

    /*
     * Retire the start stream, but only once the announcement that answers
     * it has actually gone out.
     *
     * ->stream is the RPC the initiator armed for this start.  While it is
     * set, nxt_port_remove_notify_others() puts it into the REMOVE_PID that
     * reports this process's death, and nxt_router_remove_pid_handler()
     * turns a stream-bearing REMOVE_PID into an RPC_ERROR
     * (src/nxt_router.c).  That is the right fallback for a start
     * that never completed, and a liability afterwards: stream identifiers
     * come from one 32-bit counter (nxt_stream_ident, src/nxt_port_rpc.c,
     * bumped in nxt_port_rpc_register_handler_ex()) that every request also
     * draws on (nxt_router_process_http_request()), so once it wraps, an
     * ordinary worker exit would fail whatever live RPC has inherited the
     * number.  The reachable collision set is small -- the retype lands on
     * the router's main port, which holds start, prefork, listen-socket and
     * access-log registrations, while request RPCs live on the worker
     * threads' engine ports -- but it is not empty.
     *
     * Zeroing on the READY state alone is what this deliberately is not.
     * The state is set above and the announcement is sent here, and in
     * between the start RPC has not been retired by anything -- so a
     * PROCESS_READY whose NEW_PORT could not be written would lose both the
     * reply and the REMOVE_PID fallback, and leave the initiator waiting
     * forever.  That is the wedge issue #231 is about, re-entered through a
     * corner.  Keyed on the send instead, the stream survives exactly the
     * cases that still need it.  See issue #271.
     *
     * nxt_main_process_sigchld_handler() used to do this, later and on the
     * state; it no longer needs to, and main gets the same treatment here
     * because it runs the same handler for its own children.
     *
     * The stream announced is process->stream, the value this process itself
     * registered when it forked the child (nxt_main_start_process_handler()
     * and nxt_proto_start_process_handler()), not the one the message
     * carries.  A child echoes the stream it inherited across the fork
     * (nxt_process_send_ready(), src/nxt_process.c:1203), so for a healthy
     * child the two are the same number -- but the wire field is written by
     * the sender, and the sender gate above authenticates who sent the
     * message, not what it says.  A child that named a different stream, or
     * zero, would otherwise have the announcement carry a number no
     * registration is waiting on while this cleared the one that is: the
     * router would never retire the real start, and the REMOVE_PID that is
     * the remaining fallback would carry nothing.  Announcing the registered
     * value and clearing that same value keeps the reply and the fallback
     * describing one start.
     *
     * A mismatch is logged rather than refused.  Refusing would strand the
     * start the receiver knows about, which is the failure this is avoiding;
     * announcing the authoritative stream answers it correctly and leaves a
     * record that a child sent something it should not have.
     */
    stream = process->stream;

    if (nxt_slow_path(msg->port_msg.stream != stream)) {
        nxt_log(task, NXT_LOG_WARN, "process %PI sent PROCESS_READY naming "
                "start stream #%uD, but it was started for stream #%uD; "
                "answering the latter", msg->port_msg.pid,
                msg->port_msg.stream, stream);
    }

    if (nxt_fast_path(nxt_port_send_new_port(task, rt, port, stream)
                      == NXT_OK))
    {
        if (stream != 0) {
            process->announced_stream = stream;
        }

        process->stream = 0;
        return;
    }

#if (NXT_USE_CMSG_PID)
    /*
     * The router does not know this process, so nothing else ends it.  Its
     * death ends the start.  A process without a start stream is not killed:
     * it is a core process, or it has already started.  If the router has
     * exited, no start waits, and the process gets a QUIT.
     */
    if (stream != 0 && !nxt_port_router_exited(rt)) {
        nxt_alert(task, "process %PI ready: cannot send its port to the "
                  "router; failing the start", process->pid);

        process->start_failed = 1;

        nxt_port_kill_unstarted(task, process);
    }
#endif
}


#if (NXT_USE_CMSG_PID)

/*
 * Whether the router has exited.  Either its port has been removed, or the
 * last write to the port has failed for this reason.  A new router has a new
 * port.
 */

static nxt_bool_t
nxt_port_router_exited(nxt_runtime_t *rt)
{
    nxt_port_t  *port;

    port = rt->port_by_type[NXT_PROCESS_ROUTER];

    if (port == NULL) {
        return 1;
    }

    switch (port->socket.error) {

    case NXT_EPIPE:
    case NXT_ECONNRESET:
    case NXT_ECONNREFUSED:
    case NXT_ENOTCONN:
        return 1;

    default:
        return 0;
    }
}


/*
 * Kills a child whose start has failed.  The REMOVE_PID that reports its
 * death carries process->stream, and the router ends the start with an error.
 */

static void
nxt_port_kill_unstarted(nxt_task_t *task, nxt_process_t *process)
{
    /*
     * isolated_pid is the pid as this process sees it.  Inside a pid
     * namespace it differs from the global one.  kill(0) would signal the
     * whole process group of the caller.
     */
    if (nxt_slow_path(process->isolated_pid <= 0)) {
        return;
    }

    if (kill(process->isolated_pid, SIGKILL) == -1) {
        /*
         * ESRCH is ordinary here: the process may already have exited with
         * a SIGCHLD still pending.
         */
        nxt_log(task, (nxt_errno == ESRCH) ? NXT_LOG_INFO : NXT_LOG_ALERT,
                "kill(%PI, SIGKILL) failed for a process whose start "
                "failed %E", process->isolated_pid, nxt_errno);
    }
}


/*
 * The router could not take the port of a child that this process, main or a
 * prototype, started.  The child runs, but no request can reach it.  It is
 * killed, and its death ends the start.  An error alone would end the start,
 * too, but the child would stay, and the router would start one more process
 * for each request.
 */

void
nxt_port_new_port_refused_handler(nxt_task_t *task, nxt_port_recv_msg_t *msg)
{
    nxt_pid_t           pid;
    nxt_port_t          *router_port;
    nxt_process_t       *process;
    nxt_runtime_t       *rt;
    nxt_process_type_t  type;

    nxt_port_recv_msg_close_fds(msg);

    rt = task->thread->runtime;
    router_port = rt->port_by_type[NXT_PROCESS_ROUTER];

    /*
     * The router has the pid 0 for a prototype in a pid namespace, see
     * nxt_proto_start_process_sender_ok().
     */
    if (nxt_slow_path(router_port == NULL
                      || nxt_recv_msg_cmsg_pid(msg)
                         != (rt->is_pid_isolated ? 0 : router_port->pid)
                      || msg->port_msg.stream == 0
                      || nxt_buf_used_size(msg->buf) != sizeof(pid)))
    {
        nxt_alert(task, "process %PI sent a bad new port refusal; ignored",
                  nxt_recv_msg_cmsg_pid(msg));
        return;
    }

    nxt_memcpy(&pid, msg->buf->mem.pos, sizeof(pid));

    process = nxt_runtime_process_find(rt, pid);

    if (process == NULL
        || process->announced_stream != msg->port_msg.stream)
    {
        /*
         * It has exited, and its REMOVE_PID had no stream.  A process that
         * was announced with another stream is a new one with the same pid.
         * Streams are 32-bit and wrap, but a late refusal cannot meet the same
         * number again: the router sends refusals and start requests to this
         * process over one socket, so the refusal is read before any start
         * that the router requested after it.
         */

        (void) nxt_port_socket_write(task, router_port, NXT_PORT_MSG_RPC_ERROR,
                                     -1, msg->port_msg.stream, 0, NULL);
        return;
    }

    type = nxt_process_type(process);

    if (nxt_slow_path(type != NXT_PROCESS_PROTOTYPE
                      && type != NXT_PROCESS_APP))
    {
        nxt_alert(task, "the router refused the port of process %PI, which is "
                  "not an application process; ignored", pid);
        return;
    }

    if (process->start_failed) {
        /* It has been killed, and the log says why. */
        return;
    }

    nxt_alert(task, "the router could not take the port of process %PI; "
              "failing the start", pid);

    /* nxt_port_process_ready_handler() cleared it. */
    process->stream = msg->port_msg.stream;
    process->start_failed = 1;

    nxt_port_kill_unstarted(task, process);
}

#endif


void
nxt_port_mmap_handler(nxt_task_t *task, nxt_port_recv_msg_t *msg)
{
    nxt_runtime_t  *rt;
    nxt_process_t  *process;

    rt = task->thread->runtime;

    if (nxt_slow_path(msg->fd[0] == -1)) {
        nxt_log(task, NXT_LOG_WARN, "invalid fd passed with mmap message");

        /*
         * A message can carry two descriptors whichever its type needs, so
         * a missing fd[0] does not mean the message carried nothing.
         */
        nxt_port_recv_msg_close_fds(msg);
        return;
    }

    /*
     * Referenced, not just found: this handler is in the router worker port
     * handler table, so it runs on engines other than the one that can free
     * the process.  nxt_port_incoming_port_mmap() takes and releases
     * process->incoming.mutex without touching the reference count, so the
     * reference has to span the whole call.
     */

    process = nxt_runtime_process_ref(rt, msg->port_msg.pid);
    if (nxt_slow_path(process == NULL)) {
        nxt_log(task, NXT_LOG_WARN, "failed to get process #%PI",
                msg->port_msg.pid);

        goto fail_close;
    }

    if (nxt_slow_path(nxt_port_incoming_port_mmap(task, process, msg->fd[0])
                      == NULL))
    {
        nxt_port_replace_sender(task, msg);
    }

    /*
     * Before fail_close: that label is shared with the process == NULL path,
     * where no reference was taken.
     */

    nxt_process_use(task, process, -1);

fail_close:

    /*
     * nxt_port_incoming_port_mmap() maps the segment rather than keeping the
     * descriptor, so fd[0] is released on the success path too.  fd[1] is
     * never used by this handler and was leaked on every one of them.
     */
    nxt_port_recv_msg_close_fds(msg);
}


void
nxt_port_change_log_file(nxt_task_t *task, nxt_runtime_t *rt, nxt_uint_t slot,
    nxt_fd_t fd)
{
    nxt_port_t     *port;
    nxt_process_t  *process;

    nxt_debug(task, "change log file #%ui fd:%FD", slot, fd);

    nxt_runtime_process_each(rt, process) {

        /* A new main log must not replace the file of an application. */

        if (nxt_pid == process->pid || process->own_stderr) {
            continue;
        }

        port = nxt_process_port_first(process);

        if (port->type == NXT_PROCESS_APP && port->queue == NULL) {
            /*
             * An application process that is starting: the queue of its port
             * comes with its NEW_PORT.  A message written now goes to the
             * bare socket, with no READ_SOCKET mark, and libunit suspends
             * it until it reads the mark of a later message.  It then takes
             * each message on the socket one mark late, so the first request
             * waits for a shared memory segment that has arrived already.
             * nxt_main_new_port_handler() sends the files instead.
             */
            continue;
        }

        nxt_port_send_log_file(task, port, slot, fd);

    } nxt_runtime_process_loop;
}


void
nxt_port_send_log_file(nxt_task_t *task, nxt_port_t *port, nxt_uint_t slot,
    nxt_fd_t fd)
{
    nxt_buf_t  *b;

    b = nxt_buf_mem_alloc(task->thread->engine->mem_pool,
                          sizeof(nxt_uint_t), 0);
    if (nxt_slow_path(b == NULL)) {
        return;
    }

    b->mem.free = nxt_cpymem(b->mem.free, &slot, sizeof(nxt_uint_t));

    if (nxt_slow_path(nxt_port_socket_write(task, port,
                                            NXT_PORT_MSG_CHANGE_FILE,
                                            fd, 0, 0, b) != NXT_OK))
    {
        /* Still ours: the port layer takes the buffer only on NXT_OK. */

        nxt_work_queue_add(&task->thread->engine->fast_work_queue,
                           b->completion_handler, task, b, b->parent);
    }
}


void
nxt_port_change_log_file_handler(nxt_task_t *task, nxt_port_recv_msg_t *msg)
{
    size_t         size;
    nxt_buf_t      *b;
    nxt_int_t      ret;
    nxt_uint_t     slot;
    nxt_file_t     *log_file;
    nxt_runtime_t  *rt;

    rt = task->thread->runtime;

    b = msg->buf;

    /*
     * The payload is whatever the sender chose to write: a message with a
     * short -- or empty -- buffer would have the slot read past its end.
     * The size the sender declared is what nxt_port_read_msg_process()
     * advanced b->mem.free by, so the used size is the only bound here.
     * nxt_assert() is not used because it compiles out in release builds,
     * which is exactly where this message arrives unauthenticated.
     */
    size = 0;

    if (nxt_fast_path(b != NULL)) {
        size = (size_t) nxt_buf_mem_used_size(&b->mem);
    }

    if (nxt_slow_path(size < sizeof(nxt_uint_t))) {
        nxt_log(task, NXT_LOG_WARN, "CHANGE_FILE with a %uz byte payload, "
                "which is too short to name a log file slot", size);

        nxt_port_recv_msg_close_fds(msg);
        return;
    }

    /* The payload is not aligned for a nxt_uint_t load. */
    nxt_memcpy(&slot, b->mem.pos, sizeof(nxt_uint_t));

    /*
     * nxt_list_elt() returns NULL past the end of the list, and every
     * process that installs this handler -- the discovery and prototype
     * processes, the router and the controller -- would then dereference
     * it.
     */
    log_file = nxt_list_elt(rt->log_files, slot);

    if (nxt_slow_path(log_file == NULL)) {
        nxt_log(task, NXT_LOG_WARN, "CHANGE_FILE claiming log file slot "
                "%ui, which does not exist", slot);

        nxt_port_recv_msg_close_fds(msg);
        return;
    }

    if (nxt_slow_path(msg->fd[0] == -1)) {
        nxt_log(task, NXT_LOG_WARN, "CHANGE_FILE claiming log file slot "
                "%ui without a descriptor to redirect it to", slot);

        nxt_port_recv_msg_close_fds(msg);
        return;
    }

    nxt_debug(task, "change log file %FD:%FD", msg->fd[0], log_file->fd);

    /*
     * A second descriptor is never used on this path, but a message can
     * carry one whatever its type: close it before the redirect, so that
     * neither outcome of the redirect leaves it behind.
     */
    if (msg->fd[1] != -1) {
        nxt_fd_close(msg->fd[1]);
        msg->fd[1] = -1;
    }

    /*
     * The old log file descriptor must be closed at the moment when no
     * other threads use it.  dup2() allows to use the old file descriptor
     * for new log file.  This change is performed atomically in the kernel.
     *
     * nxt_file_redirect() consumes the descriptor on every outcome, so drop
     * it from the message rather than letting close_fds() reach a number
     * that has already been reused.
     */
    ret = nxt_file_redirect(log_file, msg->fd[0]);

    msg->fd[0] = -1;

    if (nxt_fast_path(ret == NXT_OK)) {
        if (slot == 0) {
            (void) nxt_file_stderr(log_file);
        }
    }
}


void
nxt_port_data_handler(nxt_task_t *task, nxt_port_recv_msg_t *msg)
{
    size_t     dump_size;
    nxt_buf_t  *b;

    b = msg->buf;
    dump_size = b->mem.free - b->mem.pos;

    if (dump_size > 300) {
        dump_size = 300;
    }

    nxt_debug(task, "data: %*s", dump_size, b->mem.pos);
}


void
nxt_port_remove_notify_others(nxt_task_t *task, nxt_process_t *process)
{
    nxt_pid_t           pid;
    nxt_buf_t           *buf;
    nxt_port_t          *port;
    nxt_runtime_t       *rt;
    nxt_process_t       *p;
    nxt_process_type_t  ptype;

    pid = process->pid;

    /*
     * The process has exited, but its structure can stay while a message to
     * it is queued.  A refusal of its port that comes now has to be answered
     * with an error, see nxt_port_new_port_refused_handler().
     */
    process->announced_stream = 0;

    ptype = nxt_process_type(process);

    rt = task->thread->runtime;

    nxt_runtime_process_each(rt, p) {

        if (p->pid == nxt_pid
            || p->pid == pid
            || nxt_queue_is_empty(&p->ports))
        {
            continue;
        }

        port = nxt_process_port_first(p);

        /* A process that has exited, see nxt_port_send_new_port(). */
        if (port->pair[1] == -1) {
            continue;
        }

        if (nxt_proc_remove_notify_matrix[ptype][port->type] == 0) {
            continue;
        }

        buf = nxt_buf_mem_ts_alloc(task, task->thread->engine->mem_pool,
                                   sizeof(pid));

        if (nxt_slow_path(buf == NULL)) {
            if (process->stream != 0 && port->type == NXT_PROCESS_ROUTER) {
                (void) nxt_port_socket_write(task, port,
                                             NXT_PORT_MSG_RPC_ERROR, -1,
                                             process->stream, 0, NULL);
            }

            continue;
        }

        buf->mem.free = nxt_cpymem(buf->mem.free, &pid, sizeof(pid));

        if (nxt_slow_path(nxt_port_socket_write(task, port,
                                                NXT_PORT_MSG_REMOVE_PID, -1,
                                                process->stream, 0, buf)
                          != NXT_OK))
        {
            /* Still ours: the port layer takes the buffer only on NXT_OK. */

            nxt_work_queue_add(&task->thread->engine->fast_work_queue,
                               buf->completion_handler, task, buf,
                               buf->parent);

            if (process->stream != 0 && port->type == NXT_PROCESS_ROUTER) {
                (void) nxt_port_socket_write(task, port,
                                             NXT_PORT_MSG_RPC_ERROR, -1,
                                             process->stream, 0, NULL);
            }
        }

    } nxt_runtime_process_loop;
}


void
nxt_port_remove_pid_handler(nxt_task_t *task, nxt_port_recv_msg_t *msg)
{
    nxt_pid_t  pid;
    nxt_buf_t  *buf;

    buf = msg->buf;

    nxt_assert(nxt_buf_used_size(buf) == sizeof(pid));

    nxt_memcpy(&pid, buf->mem.pos, sizeof(nxt_pid_t));

    msg->u.removed_pid = pid;

    nxt_port_remove_pid(task, msg->port, pid);
}


/*
 * "port" is the port the REMOVE_PID came in on.  The router calls this
 * directly when it has delayed the message, see
 * nxt_router_remove_pid_handler().
 */

void
nxt_port_remove_pid(nxt_task_t *task, nxt_port_t *port, nxt_pid_t pid)
{
    nxt_runtime_t  *rt;
    nxt_process_t  *process;

    nxt_debug(task, "port remove pid %PI handler", pid);

    rt = task->thread->runtime;

    nxt_port_rpc_remove_peer(task, port, pid);

    /*
     * Referenced even though this only runs on main engines: the constraint
     * that matters here is ownership, not which thread runs.  A router worker
     * can drop the last reference to the process at any point, and
     * nxt_process_close_ports() takes its own reference around the port loop
     * -- on a process already at zero that would be a second drop to zero and
     * so a second teardown, racing the one already posted to this engine.
     */

    process = nxt_runtime_process_ref(rt, pid);

    if (process) {
        nxt_process_close_ports(task, process);

        nxt_process_use(task, process, -1);
    }
}


typedef struct {
    nxt_work_t               work;
    nxt_port_t               *port;
    nxt_port_post_handler_t  handler;
} nxt_port_work_t;


static void
nxt_port_post_handler(nxt_task_t *task, void *obj, void *data)
{
    nxt_port_t               *port;
    nxt_port_work_t          *pw;
    nxt_port_post_handler_t  handler;

    pw = obj;
    port = pw->port;
    handler = pw->handler;

    nxt_free(pw);

    handler(task, port, data);

    nxt_port_use(task, port, -1);
}


nxt_int_t
nxt_port_post(nxt_task_t *task, nxt_port_t *port,
    nxt_port_post_handler_t handler, void *data)
{
    nxt_port_work_t  *pw;

    if (task->thread->engine == port->engine) {
        handler(task, port, data);

        return NXT_OK;
    }

#if (NXT_TESTS)
    if (nxt_port_test_post_failures != 0) {
        nxt_port_test_post_failures--;
        return NXT_ERROR;
    }
#endif

    pw = nxt_zalloc(sizeof(nxt_port_work_t));

    if (nxt_slow_path(pw == NULL)) {
        return NXT_ERROR;
    }

    nxt_atomic_fetch_add(&port->use_count, 1);

    pw->work.handler = nxt_port_post_handler;
    pw->work.task = &port->engine->task;
    pw->work.obj = pw;
    pw->work.data = data;

    pw->port = port;
    pw->handler = handler;

    nxt_event_engine_post(port->engine, &pw->work);

    return NXT_OK;
}


/*
 * Drops the works of nxt_port_post() that an engine has not run.  Its thread
 * must have ended, and its port must belong to the engine of the caller.
 * If the sender counts the works of "handler", "cancel" is called for each of
 * them that is dropped.
 */

void
nxt_port_post_cancel(nxt_task_t *task, nxt_event_engine_t *engine,
    nxt_port_post_handler_t handler, nxt_port_post_handler_t cancel)
{
    void                *obj, *data;
    nxt_bool_t          counted;
    nxt_task_t          *work_task;
    nxt_port_t          *port;
    nxt_port_work_t     *pw;
    nxt_work_handler_t  work_handler;

    /* The queue belongs to the thread that has ended. */
    nxt_work_queue_thread_adopt(&engine->fast_work_queue);

    for ( ;; ) {
        work_handler = nxt_locked_work_queue_pop(&engine->locked_work_queue,
                                                 &work_task, &obj, &data);

        if (work_handler == NULL) {
            /* The thread has moved these from the locked queue. */

            if (engine->fast_work_queue.head == NULL) {
                return;
            }

            work_handler = nxt_work_queue_pop(&engine->fast_work_queue,
                                              &work_task, &obj, &data);
        }

        if (work_handler == nxt_port_post_handler) {
            pw = obj;
            port = pw->port;
            counted = (pw->handler == handler);

            nxt_free(pw);

            if (counted) {
                cancel(task, port, data);
            }

            nxt_port_use(task, port, -1);
        }
    }
}


static void
nxt_port_release_work_handler(nxt_task_t *task, void *obj, void *data)
{
    /*
     * Drop the reference nxt_port_use() handed to this item, rather than
     * releasing outright: this runs on port->engine, so the drop takes the
     * on-engine branch of nxt_port_use() and releases only if nobody else
     * took a reference while the item was in flight.  That re-check is the
     * whole point of holding a reference across the post -- see
     * nxt_port_use().
     */

    nxt_port_use(task, obj, -1);
}


void
nxt_port_use(nxt_task_t *task, nxt_port_t *port, int i)
{
    nxt_atomic_int_t  c;

    if (i >= 0
        || port->engine == NULL
        || task->thread->engine == port->engine)
    {
        c = nxt_atomic_fetch_add(&port->use_count, i);

        if (i < 0 && c == -i) {
            nxt_port_release(task, port);
        }

        return;
    }

    /*
     * A drop on another thread cannot release the port here -- the release
     * frees port->mem_pool, and may drop the port's process reference,
     * neither of which this thread owns -- so the last one is carried to
     * port->engine by a work item.
     *
     * The item is embedded in the port and posted straight to the engine
     * rather than routed through nxt_port_post(), which allocates one with
     * nxt_zalloc() and can return NXT_ERROR.  This call site has nowhere to
     * put that error: the reference it is dropping is the last, so refusing
     * to defer would leak the port, its memory pool and the process
     * reference it holds -- unbounded, under exactly the memory pressure
     * that caused the failure -- while releasing here would free another
     * engine's memory from this thread, which is what the deferral exists
     * to prevent.  A deferral that cannot allocate cannot fail.  This
     * mirrors nxt_runtime_process_release().
     *
     * The reference is handed to the item instead of being given up: the
     * count is left standing at 1 and the posted handler drops it on
     * port->engine.  The port stays reachable through process->ports until
     * then, so another engine can still take a reference in that window --
     * nxt_process_broadcast_shm_ack() walks a process's ports through bare
     * pointers and nxt_port_socket_write() takes a reference on each -- and
     * only a drop re-checked at the far end can tell that apart from a port
     * nobody wants.  Releasing from the handler unconditionally would free
     * a port somebody holds.  Routing through nxt_port_post() used to
     * provide exactly this: it took a reference of its own and ended in
     * nxt_port_use(port, -1).
     *
     * The hand-over is why the loop below is a compare-and-set that stores
     * the item's one reference in place of the last drop, rather than a
     * fetch-and-add to zero followed by a compensating increment.  use_count
     * reaches zero only on port->engine, immediately before
     * nxt_port_release(), so while the item is in flight no other thread can
     * observe a last drop: a reference taken in that window takes the count
     * to 2, and the holder's drop finds the item's own reference still
     * standing, so it is not the last and cannot reach this branch.  At most
     * one post is therefore ever in flight, and the item cannot be posted
     * twice.  That matters because nxt_locked_work_queue_add() links the
     * item onto the queue tail: an item posted while it is already queued
     * becomes its own successor, and the engine draining the queue then
     * spins forever.
     *
     * The item becomes free again only once the handler's drop can run, and
     * that is after nxt_locked_work_queue_move() has taken it off the
     * locked queue and copied it into the engine's own work queue -- which
     * is also why the release may free the pool the item lives in.
     */

    for ( ;; ) {
        c = nxt_atomic_load(&port->use_count);

        if (c != -i) {
            nxt_assert(c > -i);

            if (nxt_atomic_cmp_set(&port->use_count, c, c + i)) {
                return;
            }

            continue;
        }

        /*
         * Exactly one reference is left standing, whatever the size of the
         * batch this drop carries, because the item's handler drops exactly
         * one.
         */

        if (nxt_atomic_cmp_set(&port->use_count, c, 1)) {
            break;
        }
    }

    port->release_work.handler = nxt_port_release_work_handler;
    port->release_work.task = &port->engine->task;
    port->release_work.obj = port;
    port->release_work.data = NULL;
    port->release_work.next = NULL;

    nxt_event_engine_post(port->engine, &port->release_work);
}
