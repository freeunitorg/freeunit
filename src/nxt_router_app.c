
/*
 * Copyright (C) Igor Sysoev
 * Copyright (C) Valentin V. Bartenev
 * Copyright (C) NGINX, Inc.
 */

#include <nxt_router_int.h>
#include <nxt_http.h>
#include <nxt_port_memory_int.h>
#include <nxt_app_queue.h>
#include <nxt_port_queue.h>

/* How often a replaced worker gets its successor at once, in ms. */
#define NXT_ROUTER_REPLACE_INTERVAL  10000


typedef struct nxt_router_start_timer_s  nxt_router_start_timer_t;


typedef struct {
    nxt_app_t                 *app;
    nxt_router_temp_conf_t    *temp_conf;
    nxt_router_start_timer_t  *start_timer;
    uint8_t                   proto;  /* 1 bit */
} nxt_app_rpc_t;


typedef struct {
    nxt_app_joint_t           *app_joint;
    nxt_router_start_timer_t  *start_timer;
    uint32_t                  generation;
    nxt_pid_t                 peer;   /* START_PROCESS was sent to it. */
    uint8_t                   proto;  /* 1 bit */
    /*
     * Not a start attempt at all any more: the registration was put back on
     * the stream by nxt_router_app_start_expired() to reap the process the
     * expired attempt left behind, and it owns an unaccounted_processes slot
     * rather than a pending_processes one.
     */
    uint8_t                   expired;  /* 1 bit */
} nxt_app_joint_rpc_t;


/*
 * Deadline for one START_PROCESS RPC.
 *
 * The only thing that can answer a start is the new worker itself, through
 * nxt_unit_init() -> PROCESS_READY.  A process that is forked successfully but
 * never gets there -- a "type": "external" binary that blocks before exec'ing
 * anything of ours, a runtime stuck in its own init -- answers nothing and
 * dies of nothing, so the RPC stays armed for the life of the router.  With
 * the default "processes" that RPC is the sole continuation of
 * nxt_router_conf_apply(), so the configuration PUT never returns and the
 * controller queues every later request behind it, GET /status included.
 *
 * On expiry the RPC is failed through nxt_port_rpc_error(), which runs the
 * handler that a real failure would have run.  Nothing here duplicates that
 * recovery: the pending_processes and proto_port_requests accounting stays in
 * nxt_router_app_port_error() / nxt_router_app_prefork_error() and runs once,
 * driven by the RPC layer.
 *
 * The struct owns nothing but a copy of the application name, deliberately:
 * holding an nxt_app_t or an nxt_app_joint_t reference would let a deadline
 * extend the lifetime of the very object whose start it is giving up on.  Both
 * ports are referenced, because the stream is only meaningful against the
 * router port and the send queue is only reachable through the destination.
 *
 * Expiry cannot simply fail the RPC, because the START_PROCESS it is giving up
 * on may not have left the router yet.  nxt_port_socket_write2() reports NXT_OK
 * once the message is in dport->messages, and what it queued there is a shallow
 * copy: the payload pointer, which on the config-apply path lives in
 * tmcf->mem_pool, and the application's shared-port descriptor numbers, which
 * it borrows.  Failing the RPC runs nxt_router_conf_error(), which unlinks the
 * application (closing that shared port) and releases that pool -- and the
 * queued copy would still be there, to be dereferenced and sent with
 * SCM_RIGHTS when the destination finally drains.
 *
 * So the deadline is still armed at the write, and expiry resolves against the
 * send queue first:
 *
 *   not yet started    nxt_port_socket_cancel() takes the message back and
 *                      completes its buffer, and the failure is driven from
 *                      that completion.
 *   partially sent     left queued -- a fragment and the descriptors are
 *                      already with the peer -- and the failure waits for the
 *                      completion of the last fragment.  See the note on
 *                      ->expired below.
 *   fully sent         the message is gone from the queue but its completion
 *                      can still be pending: nxt_port_write_handler() removes
 *                      it and only then queues the buffer completion, which
 *                      can land behind a timer handler already queued ahead of
 *                      it.  Absence from the queue is not a lifetime boundary,
 *                      so the failure again waits for the completion.
 *   completed          ->send_done: nothing references the payload any more,
 *                      so the RPC is failed inline.
 *
 * Everything but the last case therefore funnels through
 * nxt_router_start_buf_completion(), which is the single point where the
 * payload is known to be unreachable from the port layer.
 *
 * References: one for the RPC that holds it, one for the engine while the
 * timer node is live, and one for a buffer completion that has yet to run.
 */

struct nxt_router_start_timer_s {
    nxt_timer_t             timer;
    /* The port the RPC is registered on, and the one it was written to. */
    nxt_port_t              *port;
    nxt_port_t              *dport;
    /* The queued message's identity, for nxt_port_socket_cancel(). */
    nxt_buf_t               *buf;
    nxt_port_id_t           reply_port;
    uint32_t                stream;
    nxt_msec_t              timeout;
    int32_t                 refs;
    /* The timer node is live in the engine. */
    uint8_t                 armed;      /* 1 bit */
    /* The deadline fired; the RPC must be failed once the payload is free. */
    uint8_t                 expired;    /* 1 bit */
    /* The buffer completion has run: the port layer is done with the msg. */
    uint8_t                 send_done;  /* 1 bit */
    /* The RPC has retired, so nothing may fail it again. */
    uint8_t                 retired;    /* 1 bit */
    /*
     * The START_PROCESS was taken back out of the send queue before the
     * destination ever saw it, so no process was forked for it and there is
     * nothing to account for.  See nxt_router_app_port_error().
     */
    uint8_t                 recalled;   /* 1 bit */
    /*
     * The payload's completion found bytes of it still unsent, so the
     * destination never saw the whole message and forked nothing for it.
     * The same conclusion as ->recalled, reached at the other end of a send
     * the deadline could not take back.  See nxt_router_app_port_error().
     */
    uint8_t                 dropped;    /* 1 bit */
    nxt_str_t               app_name;
};


static void nxt_router_app_prefork_ready(nxt_task_t *task,
    nxt_port_recv_msg_t *msg, void *data);
static void nxt_router_app_prefork_error(nxt_task_t *task,
    nxt_port_recv_msg_t *msg, void *data);
static nxt_router_start_timer_t *nxt_router_start_timer_create(nxt_task_t *task,
    nxt_app_t *app, nxt_port_t *port, nxt_port_t *dport, nxt_buf_t *b);
static void nxt_router_start_timer_arm(nxt_task_t *task,
    nxt_router_start_timer_t *st, uint32_t stream);
static void nxt_router_start_timer_cancel(nxt_task_t *task,
    nxt_router_start_timer_t *st);
static void nxt_router_start_timer_use(nxt_task_t *task,
    nxt_router_start_timer_t *st, int32_t delta);
static void nxt_router_start_timeout(nxt_task_t *task, void *obj, void *data);
static void nxt_router_start_timer_release(nxt_task_t *task, void *obj,
    void *data);
static void nxt_router_start_buf_completion(nxt_task_t *task,
    nxt_router_start_timer_t *st, nxt_bool_t dropped);
static void nxt_router_start_conf_buf_completion(nxt_task_t *task, void *obj,
    void *data);
static void nxt_router_start_app_buf_completion(nxt_task_t *task, void *obj,
    void *data);
static void nxt_router_app_port_ready(nxt_task_t *task,
    nxt_port_recv_msg_t *msg, void *data);
static void nxt_router_app_port_error(nxt_task_t *task,
    nxt_port_recv_msg_t *msg, void *data);
static void nxt_router_app_start_again(nxt_task_t *task, nxt_app_t *app,
    uint32_t count);
static void nxt_router_app_start_expired(nxt_task_t *task, nxt_app_t *app,
    nxt_port_recv_msg_t *msg, nxt_app_joint_t *app_joint, uint32_t generation,
    nxt_pid_t peer, nxt_bool_t proto);
static void nxt_router_app_unaccounted_release(nxt_task_t *task,
    nxt_app_t *app);
static void nxt_router_app_release_posted(nxt_task_t *task, nxt_app_t *app);
static nxt_bool_t nxt_router_app_use_unless_zero(nxt_app_t *app);
static void nxt_router_app_joint_release_handler(nxt_task_t *task, void *obj,
    void *data);
static void nxt_router_app_old_port_handler(nxt_task_t *task, void *obj,
    void *data);
static void nxt_router_app_joint_use(nxt_task_t *task,
    nxt_app_joint_t *app_joint, int i);
static nxt_bool_t nxt_router_app_port_busy(nxt_task_t *task, nxt_app_t *app,
    nxt_port_t *port, const char *reason);
static nxt_bool_t nxt_router_app_port_idle(nxt_task_t *task, nxt_app_t *app,
    nxt_port_t *port);


#if (NXT_DEBUG && !NXT_TESTS)

/*
 * The counters of nxt_app_t say again what the ports of the application say.
 * Two of them also count processes that have left app->port_hash, so there
 * only a bound can be checked: a process whose slot was given back can exit
 * before its requests are released, and a worker can be marked as detached
 * after its port was closed.
 */

void
nxt_router_app_check(nxt_app_t *app)
{
    nxt_uint_t         processes, lingering, detached, idle, readers, requests;
    nxt_port_t         *port;
    nxt_lvlhsh_each_t  lhe;

    processes = 0;
    lingering = 0;
    detached = 0;
    idle = 0;
    readers = 0;
    requests = 0;

    nxt_memzero(&lhe, sizeof(nxt_lvlhsh_each_t));

    while ((port = nxt_port_hash_each(&app->port_hash, &lhe)) != NULL) {

        if (!nxt_router_port_slot_free(port)) {
            readers++;
        }

        if (port->main_app_port != port) {
            continue;
        }

        requests += port->active_requests;

        if (nxt_router_port_slot_free(port)) {
            lingering++;
            readers += port->active_requests;

        } else {
            processes++;
        }

        if (port->detached) {
            detached++;
        }

        nxt_assert(port->detached
                   == (port->detached_app != 0 || port->detached_router != 0));

        if (port->idle_link.next != NULL) {
            idle++;

            nxt_assert(port->active_requests == 0);
            nxt_assert(port->active_websockets == 0);
            nxt_assert(port->detached == 0);
            nxt_assert(nxt_atomic_load(&port->quit_sent) == 0);
        }
    }

    nxt_assert(nxt_atomic_load(&app->processes) == processes);
    nxt_assert(nxt_atomic_load(&app->lingering_processes) == lingering);
    nxt_assert(nxt_atomic_load(&app->idle_processes) == idle);
    nxt_assert(nxt_atomic_load(&app->detached_processes) >= detached);
    nxt_assert(nxt_atomic_load(&app->port_hash_count) >= readers);
    nxt_assert(nxt_atomic_load(&app->active_requests) >= requests);

    /* The start that the requests of a dead process wait for is reserved. */
    nxt_assert(nxt_atomic_load(&app->requeue_pending) == 0
               || nxt_atomic_load(&app->pending_processes) != 0);
}

#endif


void
nxt_router_start_app_process_handler(nxt_task_t *task, nxt_port_t *port,
    void *data)
{
    size_t                    size;
    uint32_t                  stream;
    nxt_fd_t                  port_fd, queue_fd;
    nxt_err_t                 err;
    nxt_int_t                 ret;
    nxt_app_t                 *app;
    nxt_buf_t                 *b;
    nxt_bool_t                proto_gone;
    nxt_port_t                *dport;
    nxt_runtime_t             *rt;
    nxt_app_joint_rpc_t       *app_joint_rpc;
    nxt_router_start_timer_t  *st;

    app = data;

    st = NULL;
    proto_gone = 0;

    nxt_thread_mutex_lock(&app->mutex);

    dport = app->proto_port;

    nxt_thread_mutex_unlock(&app->mutex);

    if (dport != NULL) {
        nxt_debug(task, "app '%V' %p start process", &app->name, app);

        b = NULL;
        port_fd = -1;
        queue_fd = -1;

    } else {
        if (app->proto_port_requests > 0) {
            nxt_debug(task, "app '%V' %p wait for prototype process",
                      &app->name, app);

            app->proto_port_requests++;

            goto skip;
        }

        nxt_debug(task, "app '%V' %p start prototype process", &app->name, app);

        rt = task->thread->runtime;
        dport = rt->port_by_type[NXT_PROCESS_MAIN];

        size = app->name.length + 1 + app->conf.length;

        b = nxt_buf_mem_alloc(task->thread->engine->mem_pool, size, 0);
        if (nxt_slow_path(b == NULL)) {
            goto failed;
        }

        nxt_buf_cpystr(b, &app->name);
        *b->mem.free++ = '\0';
        nxt_buf_cpystr(b, &app->conf);

        port_fd = app->shared_port->pair[0];
        queue_fd = app->shared_port->queue_fd;
    }

    app_joint_rpc = nxt_port_rpc_register_handler_ex(task, port,
                                                     nxt_router_app_port_ready,
                                                     nxt_router_app_port_error,
                                                   sizeof(nxt_app_joint_rpc_t));
    if (nxt_slow_path(app_joint_rpc == NULL)) {
        goto failed;
    }

    stream = nxt_port_rpc_ex_stream(app_joint_rpc);

    /*
     * Before the write: the deadline resolves through the payload's completion
     * handler, which nxt_port_socket_write2() may run before it returns.
     */

    st = nxt_router_start_timer_create(task, app, port, dport, b);

    if (st != NULL && b != NULL) {
        b->completion_handler = nxt_router_start_app_buf_completion;
    }

    ret = nxt_port_socket_write2(task, dport, NXT_PORT_MSG_START_PROCESS,
                                 port_fd, queue_fd, stream, port->id, b);
    if (nxt_slow_path(ret != NXT_OK)) {
        nxt_port_rpc_cancel(task, port, stream);

        /*
         * A worker start goes to the prototype.  The prototype can exit
         * without a request from the router.  On shutdown main sends QUIT
         * to every process directly.  The prototype reports the exit of its
         * workers to the router (REMOVE_PID) and then exits.  The router
         * can handle such a REMOVE_PID before its own QUIT.  It then starts
         * a replacement worker in nxt_router_app_port_close(), and the
         * socket of the prototype is already closed.  A prototype that
         * crashes gives the same result.  The router cannot know this in
         * advance: it clears ->proto_port only when the REMOVE_PID of the
         * prototype arrives, or when it sends the QUIT itself.
         *
         * Nothing was sent, so nothing was forked.  The slot goes back
         * below in the usual way.  Only the log level is different.  A
         * prototype start goes to main.  Main is never expected to be gone,
         * so that start keeps the alert.
         */

        err = dport->socket.error;

        proto_gone = (b == NULL
                      && (err == NXT_EPIPE || err == NXT_ECONNRESET
                          || err == NXT_ECONNREFUSED));

        goto failed;
    }

    app_joint_rpc->app_joint = app->joint;
    app_joint_rpc->generation = app->generation;
    app_joint_rpc->peer = dport->pid;
    app_joint_rpc->proto = (b != NULL);
    app_joint_rpc->start_timer = st;

    if (st != NULL) {
        nxt_router_start_timer_arm(task, st, stream);
    }

    /*
     * Key the registration by the process the START_PROCESS was sent to, so
     * that its death retires the RPC.  Without a peer the registration is
     * only ever retired by a reply on its own stream: when the prototype
     * dies between forking the worker and that worker's PROCESS_READY, the
     * REMOVE_PID the router gets for the prototype carries no stream (it
     * had already reached READY itself, see nxt_main_process.c) and
     * nxt_port_rpc_remove_peer() finds nothing to fail, so the attempt's
     * pending_processes slot is never given back.
     *
     * For a prototype start the peer is the main process, which is
     * harmless: its death is fatal anyway, and a prototype dying before
     * READY is already reported by the stream-bearing REMOVE_PID.
     *
     * The setter cannot report a failed insert: it logs and leaves ->peer
     * at -1 (src/nxt_port_rpc.c:301), so a pool allocation failure here
     * restores the peerless registration -- as at every other call site.
     */
    nxt_port_rpc_ex_set_peer(task, port, app_joint_rpc, dport->pid);

    if (b != NULL) {
        app->proto_port_requests++;

        b = NULL;
    }

    nxt_router_app_joint_use(task, app->joint, 1);

    goto skip;

failed:

    /*
     * The attempt is over and no handler remains armed for it -- the two
     * earlier sites never armed one, and the third cancels its registration
     * with nxt_port_rpc_cancel() -- so nothing will ever report it back.
     * Release the pending_processes slot the initiator took, exactly as
     * nxt_router_app_port_error() does for the attempts that do get that far.
     */

    if (proto_gone) {
        nxt_debug(task, "app '%V' start attempt cancelled: prototype %PI "
                  "is gone", &app->name, dport->pid);

    } else {
        nxt_alert(task, "app '%V' failed to start a process", &app->name);
    }

    if (st != NULL) {
        /*
         * Never armed, and the buffer below is freed without its completion
         * handler ever running, so both references are dropped here.
         */

        if (b != NULL) {
            nxt_router_start_timer_use(task, st, -1);
        }

        nxt_router_start_timer_use(task, st, -1);
    }

    if (b != NULL) {
        nxt_mp_free(b->data, b);
    }

    nxt_router_app_start_failed(task, app, 1, 0);

skip:

    nxt_router_app_use(task, app, -1);
}


/*
 * Create the deadline for a START_PROCESS RPC, before the write.
 *
 * Before, because the payload buffer has to carry a completion handler that
 * knows about this struct: the deadline resolves through that completion, and
 * nxt_port_socket_write2() can run it before it returns.
 *
 * The timer runs on the engine of the port the RPC is registered on -- always
 * the router's own port, for both the config-apply prefork path
 * (nxt_router_app_rpc_create()) and the on-demand path
 * (nxt_router_start_app_process_handler(), reached by nxt_port_post() to that
 * same port) -- so the expiry handler, the reply handlers it races and the
 * buffer completion cannot run concurrently.
 *
 * A NULL return means no deadline, which is the configured behaviour for
 * "start_timeout": 0 and the fallback if the allocation fails; the start is
 * then exactly as unbounded as it was before this existed, which is worse than
 * the alternative but not worse than failing a start over a small malloc.
 */

static nxt_router_start_timer_t *
nxt_router_start_timer_create(nxt_task_t *task, nxt_app_t *app,
    nxt_port_t *port, nxt_port_t *dport, nxt_buf_t *b)
{
    nxt_msec_t                timeout;
    nxt_router_start_timer_t  *st;

    /* Immutable once the application is configured, so read unlocked. */
    timeout = app->start_timeout;

    if (timeout == 0) {
        return NULL;
    }

    st = nxt_malloc(sizeof(nxt_router_start_timer_t) + app->name.length);
    if (nxt_slow_path(st == NULL)) {
        nxt_alert(task, "app \"%V\" start deadline not armed: out of memory",
                  &app->name);

        return NULL;
    }

    nxt_memzero(st, sizeof(nxt_router_start_timer_t));

    st->app_name.start = nxt_pointer_to(st, sizeof(nxt_router_start_timer_t));
    st->app_name.length = app->name.length;
    nxt_memcpy(st->app_name.start, app->name.start, app->name.length);

    st->timeout = timeout;
    st->port = port;
    st->dport = dport;
    st->reply_port = port->id;
    st->buf = b;

    nxt_port_inc_use(port);
    nxt_port_inc_use(dport);

    /* The reference of the caller, which hands it to the RPC. */
    st->refs = 1;

    if (b == NULL) {
        /*
         * Nothing to wait for: a message with no payload and no descriptors
         * (the worker-start leg, where the prototype is already up) leaves
         * nothing of ours reachable from the send queue, so expiry can fail
         * the RPC directly.
         */
        st->send_done = 1;

    } else {
        /* The reference of the pending buffer completion. */
        st->refs++;

        b->parent = st;
    }

    return st;
}


/*
 * Arm it.  Separate from creation because the stream is only known once the
 * RPC is registered, and because a write that fails must be able to drop the
 * struct without ever having put a node in the engine's timer tree.
 */

static void
nxt_router_start_timer_arm(nxt_task_t *task, nxt_router_start_timer_t *st,
    uint32_t stream)
{
    nxt_event_engine_t  *engine;

    st->stream = stream;

    engine = task->thread->engine;

    st->timer.bias = NXT_TIMER_DEFAULT_BIAS;
    st->timer.work_queue = &engine->fast_work_queue;
    st->timer.handler = nxt_router_start_timeout;
    st->timer.task = &engine->task;
    st->timer.log = st->timer.task->log;

    /* The reference of the engine, while the timer node is live. */
    st->refs++;
    st->armed = 1;

    nxt_timer_add(engine, &st->timer, st->timeout);

    nxt_debug(task, "app \"%V\" stream #%uD start deadline %M ms",
              &st->app_name, stream, st->timeout);
}


static void
nxt_router_start_timer_use(nxt_task_t *task, nxt_router_start_timer_t *st,
    int32_t delta)
{
    st->refs += delta;

    nxt_assert(st->refs >= 0);

    if (st->refs > 0) {
        return;
    }

    nxt_port_use(task, st->port, -1);
    nxt_port_use(task, st->dport, -1);

    nxt_free(st);
}


/*
 * The start answered, or its write failed: drop the RPC's reference and, with
 * it, the deadline.
 *
 * nxt_timer_disable() is not enough -- it clears the enabled bit but leaves
 * the node in the engine's rbtree, which would dangle the moment this struct
 * is freed.  nxt_timer_delete() removes it, but its removal can itself be a
 * queued change referencing the timer, so a non-zero return means the struct
 * is still reachable from the engine: the engine's reference is then handed to
 * a release handler instead of being dropped here.  Re-arming at zero is the
 * same trick nxt_router_free_app() uses for app_joint->idle_timer.
 *
 * When the expiry handler is the caller's own caller, ->armed is already
 * clear: the node has fired, so it owns the engine's reference and drops it
 * itself.
 */

static void
nxt_router_start_timer_cancel(nxt_task_t *task, nxt_router_start_timer_t *st)
{
    nxt_event_engine_t  *engine;

    st->retired = 1;

    if (st->armed) {
        engine = task->thread->engine;

        st->armed = 0;

        if (nxt_timer_delete(engine, &st->timer)) {
            st->timer.handler = nxt_router_start_timer_release;
            nxt_timer_add(engine, &st->timer, 0);

        } else {
            nxt_router_start_timer_use(task, st, -1);
        }
    }

    nxt_router_start_timer_use(task, st, -1);
}


static void
nxt_router_start_timer_release(nxt_task_t *task, void *obj, void *data)
{
    nxt_timer_t  *timer;

    timer = obj;

    nxt_router_start_timer_use(task,
                    nxt_timer_data(timer, nxt_router_start_timer_t, timer), -1);
}


/*
 * The deadline fired.  What it may do depends on where the START_PROCESS it is
 * giving up on has got to; see the comment on nxt_router_start_timer_s.
 */

static void
nxt_router_start_timeout(nxt_task_t *task, void *obj, void *data)
{
    nxt_timer_t               *timer;
    nxt_port_msg_cancel_t     cancelled;
    nxt_router_start_timer_t  *st;

    timer = obj;
    st = nxt_timer_data(timer, nxt_router_start_timer_t, timer);

    /*
     * "unless a reply lands first" is not hedging.  The failure is driven
     * from the payload's completion, which for a partly sent message waits
     * for the rest of it to leave (see below), and a PROCESS_READY that
     * arrives in that window retires the stream before the deadline can.
     */

    nxt_alert(task, "app \"%V\" process did not become ready in time; the "
                    "deadline expired, and the start request (stream #%uD) "
                    "will be failed unless a reply lands first.  The process, "
                    "if it is still running, never called nxt_unit_init() -- "
                    "raise \"limits\": {\"start_timeout\"} if the application "
                    "simply needs longer to start",
              &st->app_name, st->stream);

    /*
     * The node has fired, so it is out of the engine's tree: clearing ->armed
     * both records that and keeps the error handler reached below from trying
     * to delete it again through nxt_router_start_timer_cancel().  The
     * engine's reference is this frame's now, and is dropped at the end.
     */

    st->armed = 0;
    st->expired = 1;

    /*
     * Take the message back if there is still anything to take back.  Both
     * shapes of START_PROCESS go through this, for different reasons.
     *
     * The one that carries a payload (a prototype start) must be recalled
     * before its RPC can be failed at all: failing it releases the pool the
     * payload lives in and the descriptors it borrows.
     *
     * The header-only one (a worker start, sent to a prototype that is already
     * up) carries no router memory and no descriptors, so nothing about it is
     * a lifetime hazard.  Recalling it is still worth doing: delivered after
     * the stream is retired, it starts a worker whose PROCESS_READY answers
     * nobody -- nxt_port_rpc_handler() drops an unknown stream -- leaving a
     * process and a port the router is not tracking.  That is the same orphan
     * the deadline already leaves when a worker is merely slow, since the
     * router never learns its pid and so cannot kill it either, and reaping in
     * the prototype is what will collect both; but there is no reason to
     * create one while the message has not left yet.
     *
     * A destination whose port has a shared-memory queue is the case this
     * cannot reach: nxt_port_socket_write2() puts the message straight into
     * the ring, where it is already delivered, and only a READ_QUEUE
     * notification can be left in port->messages.  Matching on the message
     * type is what keeps this from recalling that notification and stranding a
     * message that is genuinely on its way.
     */

    cancelled = nxt_port_socket_cancel(task, st->dport,
                                       NXT_PORT_MSG_START_PROCESS,
                                       st->stream, st->reply_port, st->buf);

    /*
     * Recalled before the destination saw it: no worker was forked for this
     * start, so there is no process to account for and the slot goes back the
     * ordinary way.  Accounting it would move a slot to unaccounted_processes
     * that nothing can ever drain -- no PROCESS_READY and no REMOVE_PID are
     * coming for a process that was never created -- which would turn the
     * bound into a ratchet.  See nxt_router_app_port_error().
     */

    st->recalled = (cancelled == NXT_PORT_MSG_CANCELLED);

    if (st->send_done) {
        /*
         * Nothing of ours is in the port layer's hands -- either the payload's
         * completion has already run, or there was never a payload -- so the
         * RPC is failed here.  There is nothing left to drive it otherwise: a
         * header-only message has no buffers for the recall to complete.  The
         * stream may meanwhile have been retired by a reply that landed in the
         * same turn of the event loop; nxt_port_rpc_error() drops an unknown
         * stream, so the race costs a debug line.
         */

        nxt_port_rpc_error(task, st->port, st->stream);

    } else {
        /*
         * A payload still in flight: whichever of the three states it is in,
         * the RPC is failed from nxt_router_start_buf_completion().
         * NXT_PORT_MSG_CANCELLED has just queued that completion, and the
         * other two mean the message is still being sent, so the completion is
         * still to come.  Waiting is what keeps nxt_router_conf_error() from
         * releasing a payload the send queue still points at.
         *
         * NXT_PORT_MSG_STARTED is the limitation of a protocol without
         * cancellation: a destination that took one fragment and then stopped
         * draining holds the failure off for as long as it stays stuck, and it
         * is worth saying so, because from the outside that looks like a
         * deadline that did not fire.  The wedge this deadline exists for -- a
         * destination that is draining fine and a worker that never announces
         * itself -- is unaffected, because there the message goes out whole.
         */

        if (cancelled == NXT_PORT_MSG_STARTED) {
            nxt_alert(task, "app \"%V\" stream #%uD start request is partly "
                            "sent; failing it has to wait for the rest of it "
                            "to leave, and a reply that lands meanwhile wins",
                      &st->app_name, st->stream);
        }
    }

    /* The engine's reference: the timer node is gone. */

    nxt_router_start_timer_use(task, st, -1);
}


/*
 * Which way it left: the port layer advances the payload as it sends it, so
 * bytes still unconsumed at its completion mean the destination never saw the
 * whole message.  It was taken back by nxt_port_socket_cancel(), or dropped by
 * nxt_port_msg_drop() because the destination died or the port layer could not
 * requeue it -- and nothing was forked for a start that never arrived.
 *
 * One shape does not reach here.  An inline first fragment that hits EAGAIN
 * and cannot be held for a later attempt is refused outright, with
 * NXT_ERROR and the payload untouched, so the caller fails the start itself.
 *
 * ->recalled cannot answer this on its own: a message the deadline finds
 * partly sent stays queued, and only its completion knows whether the rest of
 * it ever left.  See nxt_router_app_port_error().
 */

nxt_inline nxt_bool_t
nxt_router_start_buf_dropped(nxt_buf_t *b)
{
    return nxt_buf_mem_used_size(&b->mem) != 0;
}


/*
 * The payload has left the port layer, one way or another: written in full,
 * dropped by nxt_port_socket_cancel(), or released by nxt_port_error_handler()
 * when the destination died.  This is the only point at which nothing in
 * dport->messages can reach the buffer or the borrowed descriptors any more,
 * so it is where an expired start is failed.
 */

static void
nxt_router_start_buf_completion(nxt_task_t *task, nxt_router_start_timer_t *st,
    nxt_bool_t dropped)
{
    nxt_bool_t  fail;

    st->send_done = 1;
    st->buf = NULL;
    st->dropped = dropped;

    fail = (st->expired && !st->retired);

    if (fail) {
        /*
         * Nothing may touch b after this: failing the RPC reaches
         * nxt_router_conf_error(), which releases the pool the buffer was
         * allocated from.
         */

        nxt_port_rpc_error(task, st->port, st->stream);
    }

    nxt_router_start_timer_use(task, st, -1);
}


/*
 * The config-apply payload is allocated from tmcf->mem_pool and freed with it,
 * so this replaces nxt_buf_dummy_completion() and frees nothing.
 */

static void
nxt_router_start_conf_buf_completion(nxt_task_t *task, void *obj, void *data)
{
    nxt_router_start_buf_completion(task, data,
                                    nxt_router_start_buf_dropped(obj));
}


/*
 * The on-demand payload is allocated from the engine's pool and owns itself,
 * so this replaces nxt_buf_completion(): it returns the buffer to that pool
 * first, because failing the RPC below may not return at all cheaply.  The
 * buffer never has a parent, so none of nxt_buf_parent_completion()'s work
 * applies -- which is also why the context travels in b->parent and this
 * handler is not nxt_buf_completion().
 */

static void
nxt_router_start_app_buf_completion(nxt_task_t *task, void *obj, void *data)
{
    nxt_buf_t                 *b;
    nxt_bool_t                dropped;
    nxt_router_start_timer_t  *st;

    b = obj;
    st = data;

    nxt_assert(b->next == NULL);
    nxt_assert(b->parent == st);

    /* Read before the free: the answer is in the buffer's own pointers. */

    dropped = nxt_router_start_buf_dropped(b);

    nxt_mp_free(b->data, b);

    nxt_router_start_buf_completion(task, st, dropped);
}



static void
nxt_router_app_joint_use(nxt_task_t *task, nxt_app_joint_t *app_joint, int i)
{
    app_joint->use_count += i;

    if (app_joint->use_count == 0) {
        nxt_assert(app_joint->app == NULL);

        nxt_free(app_joint);
    }
}


#if (NXT_TESTS)

/*
 * src/test/nxt_router_app_timeout_test.c holds every process start: it has
 * no main process to post the start to.
 */

nxt_bool_t  nxt_router_test_app_start_hold;
nxt_uint_t  nxt_router_test_app_starts;

/*
 * For the same test: runs in nxt_router_app_port_ready() after the handler
 * takes its reference, where a worker engine can drop one of its own.
 */

static void  (*nxt_router_test_app_port_ready_hook)(nxt_task_t *task,
    nxt_app_t *app);

#endif


nxt_int_t
nxt_router_start_app_process(nxt_task_t *task, nxt_app_t *app)
{
    nxt_int_t      res;
    nxt_port_t     *router_port;
    nxt_runtime_t  *rt;

    nxt_debug(task, "app '%V' start process", &app->name);

#if (NXT_TESTS)
    /* The start counts as in flight: pending_processes keeps its slot. */
    if (nxt_router_test_app_start_hold) {
        nxt_router_test_app_starts++;
        return NXT_OK;
    }
#endif

    rt = task->thread->runtime;
    router_port = rt->port_by_type[NXT_PROCESS_ROUTER];

    nxt_router_app_use(task, app, 1);

    res = nxt_port_post(task, router_port, nxt_router_start_app_process_handler,
                        app);

    if (res == NXT_OK) {
        return res;
    }

    nxt_thread_mutex_lock(&app->mutex);

    nxt_atomic_fetch_add(&app->pending_processes, -1);

    nxt_thread_mutex_unlock(&app->mutex);

    nxt_router_app_use(task, app, -1);

    return NXT_ERROR;
}


void
nxt_router_app_rpc_create(nxt_task_t *task,
    nxt_router_temp_conf_t *tmcf, nxt_app_t *app)
{
    size_t                    size;
    uint32_t                  stream;
    nxt_fd_t                  port_fd, queue_fd;
    nxt_int_t                 ret;
    nxt_buf_t                 *b;
    nxt_port_t                *router_port, *dport;
    nxt_runtime_t             *rt;
    nxt_app_rpc_t             *rpc;
    nxt_router_start_timer_t  *st;

    rt = task->thread->runtime;

    st = NULL;

    dport = app->proto_port;

    if (dport == NULL) {
        nxt_debug(task, "app '%V' prototype prefork", &app->name);

        size = app->name.length + 1 + app->conf.length;

        b = nxt_buf_mem_alloc(tmcf->mem_pool, size, 0);
        if (nxt_slow_path(b == NULL)) {
            goto fail;
        }

        b->completion_handler = nxt_buf_dummy_completion;

        nxt_buf_cpystr(b, &app->name);
        *b->mem.free++ = '\0';
        nxt_buf_cpystr(b, &app->conf);

        dport = rt->port_by_type[NXT_PROCESS_MAIN];

        port_fd = app->shared_port->pair[0];
        queue_fd = app->shared_port->queue_fd;

    } else {
        nxt_debug(task, "app '%V' prefork", &app->name);

        b = NULL;
        port_fd = -1;
        queue_fd = -1;
    }

    router_port = rt->port_by_type[NXT_PROCESS_ROUTER];

    rpc = nxt_port_rpc_register_handler_ex(task, router_port,
                                           nxt_router_app_prefork_ready,
                                           nxt_router_app_prefork_error,
                                           sizeof(nxt_app_rpc_t));
    if (nxt_slow_path(rpc == NULL)) {
        goto fail;
    }

    rpc->app = app;
    rpc->temp_conf = tmcf;
    rpc->proto = (b != NULL);

    stream = nxt_port_rpc_ex_stream(rpc);

    /*
     * Before the write: the deadline resolves through the payload's completion
     * handler, which nxt_port_socket_write2() may run before it returns.
     */

    st = nxt_router_start_timer_create(task, app, router_port, dport, b);

    if (st != NULL && b != NULL) {
        b->completion_handler = nxt_router_start_conf_buf_completion;
    }

    ret = nxt_port_socket_write2(task, dport, NXT_PORT_MSG_START_PROCESS,
                                 port_fd, queue_fd, stream, router_port->id, b);
    if (nxt_slow_path(ret != NXT_OK)) {
        nxt_port_rpc_cancel(task, router_port, stream);
        goto fail;
    }

    if (b == NULL) {
        nxt_port_rpc_ex_set_peer(task, router_port, rpc, dport->pid);

        nxt_atomic_fetch_add(&app->pending_processes, 1);
    }

    rpc->start_timer = st;

    if (st != NULL) {
        nxt_router_start_timer_arm(task, st, stream);
    }

    return;

fail:

    if (st != NULL) {
        /*
         * Never armed, and the payload dies with tmcf->mem_pool below without
         * its completion handler ever running, so both references go here.
         */

        if (b != NULL) {
            nxt_router_start_timer_use(task, st, -1);
        }

        nxt_router_start_timer_use(task, st, -1);
    }

    nxt_router_conf_error(task, tmcf);
}


#if (NXT_TESTS)

void
nxt_router_test_app_rpc_create(nxt_task_t *task, nxt_router_temp_conf_t *tmcf,
    nxt_app_t *app)
{
    nxt_router_app_rpc_create(task, tmcf, app);
}


/*
 * The death of an application port and the end of a failed start, for
 * src/test/nxt_router_app_timeout_test.c.
 */

void
nxt_router_test_app_port_close(nxt_task_t *task, nxt_port_t *port)
{
    nxt_router_app_port_close(task, port);
}


void
nxt_router_test_app_start_failed(nxt_task_t *task, nxt_app_t *app,
    uint32_t count)
{
    nxt_router_app_start_failed(task, app, count, 0);
}


/*
 * The reply to a process start, for the same test: "port" announced itself
 * for a start of "generation".  The registration and its reference to the
 * joint are made here, as nxt_router_start_app_process_handler() makes
 * them, and the handler drops that reference.
 */

void
nxt_router_test_app_port_ready(nxt_task_t *task, nxt_app_t *app,
    nxt_port_t *port, uint32_t generation)
{
    nxt_app_joint_rpc_t  app_joint_rpc;
    nxt_port_recv_msg_t  msg;

    nxt_memzero(&app_joint_rpc, sizeof(nxt_app_joint_rpc_t));

    app_joint_rpc.app_joint = app->joint;
    app_joint_rpc.generation = generation;
    app_joint_rpc.proto = (port->type == NXT_PROCESS_PROTOTYPE);

    nxt_memzero(&msg, sizeof(nxt_port_recv_msg_t));

    msg.u.new_port = port;

    nxt_router_app_joint_use(task, app->joint, 1);

    nxt_router_app_port_ready(task, &msg, &app_joint_rpc);
}

#endif


/*
 * "processes": {"max"} is a soft limit for processes that do not exit after a
 * QUIT: say so when it is passed, once until the last of them has exited.
 * Called after a new process is counted.  The counters are atomic and the
 * caller need not hold app->mutex.
 */

static void
nxt_router_app_check_max(nxt_task_t *task, nxt_app_t *app)
{
    uint32_t  processes, lingering;

    processes = nxt_atomic_load(&app->processes);
    lingering = nxt_atomic_load(&app->lingering_processes);

    if (nxt_slow_path(lingering != 0
                      && processes + lingering > app->max_processes
                      && nxt_atomic_cmp_set(&app->max_warned, 0, 1)))
    {
        nxt_log(task, NXT_LOG_WARN, "app '%V' runs %uD processes, more than "
                "\"processes\": {\"max\": %uD}: %uD of them have not exited "
                "after a QUIT. A later version will keep to the limit",
                &app->name, processes + lingering, app->max_processes,
                lingering);
    }
}


#if (NXT_TESTS)

/* For src/test/nxt_router_idle_quit_test.c. */

void
nxt_router_test_app_check_max(nxt_task_t *task, nxt_app_t *app)
{
    nxt_router_app_check_max(task, app);
}

#endif


static void
nxt_router_app_prefork_ready(nxt_task_t *task, nxt_port_recv_msg_t *msg,
    void *data)
{
    nxt_app_t           *app;
    nxt_port_t          *port;
    nxt_app_rpc_t       *rpc;
    nxt_event_engine_t  *engine;

    rpc = data;
    app = rpc->app;

    if (rpc->start_timer != NULL) {
        nxt_router_start_timer_cancel(task, rpc->start_timer);

        rpc->start_timer = NULL;
    }

    port = msg->u.new_port;

    nxt_assert(port != NULL);
    nxt_assert(port->id == 0);

    if (rpc->proto) {
        nxt_assert(app->proto_port == NULL);
        nxt_assert(port->type == NXT_PROCESS_PROTOTYPE);

        nxt_port_inc_use(port);

        app->proto_port = port;
        port->app = app;

        nxt_router_app_rpc_create(task, rpc->temp_conf, app);

        return;
    }

    nxt_assert(port->type == NXT_PROCESS_APP);

    port->app = app;
    port->main_app_port = port;

    nxt_atomic_fetch_add(&app->pending_processes, -1);
    nxt_atomic_fetch_add(&app->processes, 1);
    nxt_atomic_fetch_add(&app->idle_processes, 1);

    nxt_router_app_check_max(task, app);

    engine = task->thread->engine;

    nxt_queue_insert_tail(&app->ports, &port->app_link);
    nxt_queue_insert_tail(&app->spare_ports, &port->idle_link);

    nxt_debug(task, "app '%V' move new port %PI:%d to spare_ports",
              &app->name, port->pid, port->id);

    nxt_port_hash_add(&app->port_hash, port);
    nxt_atomic_fetch_add(&app->port_hash_count, 1);

    port->idle_start = 0;

    nxt_port_inc_use(port);

    nxt_port_socket_write(task, port, NXT_PORT_MSG_PORT_ACK, -1, 0, 0, NULL);

    nxt_work_queue_add(&engine->fast_work_queue,
                       nxt_router_conf_apply, task, rpc->temp_conf, NULL);
}


static void
nxt_router_app_prefork_error(nxt_task_t *task, nxt_port_recv_msg_t *msg,
    void *data)
{
    nxt_app_t               *app;
    nxt_app_rpc_t           *rpc;
    nxt_router_temp_conf_t  *tmcf;

    rpc = data;
    app = rpc->app;
    tmcf = rpc->temp_conf;

    if (rpc->start_timer != NULL) {
        nxt_router_start_timer_cancel(task, rpc->start_timer);

        rpc->start_timer = NULL;
    }

    if (rpc->proto) {
        nxt_log(task, NXT_LOG_WARN, "failed to start prototype \"%V\"",
                &app->name);

    } else {
        nxt_log(task, NXT_LOG_WARN, "failed to start application \"%V\"",
                &app->name);

        nxt_atomic_fetch_add(&app->pending_processes, -1);
    }

    nxt_router_conf_error(task, tmcf);
}


static void
nxt_router_app_port_ready(nxt_task_t *task, nxt_port_recv_msg_t *msg,
    void *data)
{
    uint32_t             n;
    nxt_app_t            *app;
    nxt_bool_t           start_process, restarted, superseded;
    nxt_port_t           *port;
    nxt_app_joint_t      *app_joint;
    nxt_app_joint_rpc_t  *app_joint_rpc;

    nxt_assert(data != NULL);

    app_joint_rpc = data;
    app_joint = app_joint_rpc->app_joint;
    port = msg->u.new_port;

    if (app_joint_rpc->start_timer != NULL) {
        nxt_router_start_timer_cancel(task, app_joint_rpc->start_timer);

        app_joint_rpc->start_timer = NULL;
    }

    nxt_assert(app_joint != NULL);
    nxt_assert(port != NULL);
    nxt_assert(port->id == 0);

    app = app_joint->app;

    nxt_router_app_joint_use(task, app_joint, -1);

    if (nxt_slow_path(app == NULL)) {
        nxt_debug(task, "new port ready for released app, send QUIT");

        nxt_port_socket_write(task, port, NXT_PORT_MSG_QUIT, -1, 0, 0, NULL);

        return;
    }

    /*
     * The start holds a reference to the joint, not to the application, so
     * the count can already be zero here.  The new process is told to quit
     * unless this reference is taken; see nxt_router_app_use_unless_zero().
     * It is held to the end: the prototype replay, the replacement start and
     * the idle timer post below depend on it.
     */

    if (nxt_slow_path(!nxt_router_app_use_unless_zero(app))) {
        nxt_debug(task, "new port ready for app '%V' being freed, send QUIT",
                  &app->name);

        nxt_port_socket_write(task, port, NXT_PORT_MSG_QUIT, -1, 0, 0, NULL);

        return;
    }

#if (NXT_TESTS)
    if (nxt_router_test_app_port_ready_hook != NULL) {
        nxt_router_test_app_port_ready_hook(task, app);
    }
#endif

    nxt_thread_mutex_lock(&app->mutex);

    restarted = (app->generation != app_joint_rpc->generation);

    if (app_joint_rpc->proto) {
        nxt_assert(port->type == NXT_PROCESS_PROTOTYPE);

        if (app_joint_rpc->expired) {
            /*
             * Not a start attempt any more: the reaper armed by
             * nxt_router_app_start_expired() for the prototype the deadline
             * gave up on, which has announced itself after all.  The cohort
             * it owned was released when the attempt was failed, so there is
             * nothing to replay here, and the slot it holds is an
             * unaccounted one.  Guarded rather than asserted for the reason
             * given below, where a worker takes the same step.
             */

            nxt_assert(nxt_atomic_load(&app->unaccounted_processes) != 0);

            if (nxt_fast_path(nxt_atomic_load(&app->unaccounted_processes)
                              != 0))
            {
                nxt_atomic_fetch_add(&app->unaccounted_processes, -1);
            }

            n = 0;

        } else {
            n = app->proto_port_requests;
            app->proto_port_requests = 0;
        }

        /*
         * A prototype that only just missed its deadline is adopted, exactly
         * as a late worker is below -- unless the application has acquired a
         * prototype meanwhile.  It can: failing the attempt clears
         * proto_port_requests, so the next request starts a second prototype
         * and two of them can be up at once, of which only one may ever be
         * app->proto_port.  The other is QUIT here, which is also how the
         * router disposes of one that belongs to a superseded generation.
         */

        superseded = restarted || app->proto_port != NULL;

        if (nxt_slow_path(superseded)) {
            nxt_router_app_check(app);
            nxt_thread_mutex_unlock(&app->mutex);

            nxt_debug(task, "proto port ready for an app that has no use for "
                            "it, send QUIT");

            nxt_port_socket_write(task, port, NXT_PORT_MSG_QUIT, -1, 0, 0,
                                  NULL);

        } else {
            port->app = app;
            app->proto_port = port;

            nxt_router_app_check(app);
            nxt_thread_mutex_unlock(&app->mutex);

            nxt_port_use(task, port, 1);
        }

        port = task->thread->runtime->port_by_type[NXT_PROCESS_ROUTER];

        while (n > 0) {
            nxt_router_app_use(task, app, 1);

            nxt_router_start_app_process_handler(task, port, app);

            n--;
        }

        goto done;
    }

    nxt_assert(port->type == NXT_PROCESS_APP);

    if (app_joint_rpc->expired) {
        /*
         * The worker beat the reaper: "limits": {"start_timeout"} gave up on
         * its start and moved the slot to unaccounted_processes, and the
         * process the router had no pid for has now announced itself.  Move
         * the slot back and adopt the worker exactly as an in-time start is
         * adopted below -- the sum nxt_router_app_can_start() is taken over
         * does not change, and this is the only drain that recovers a slot
         * without the process having to die.  The request that waited for it
         * was answered when the deadline fired; the worker serves the next
         * one.
         */

        /*
         * Guarded rather than asserted, for the reason given in
         * nxt_router_app_start_failed(): nxt_assert() is nothing in a release
         * build, and of the two ways to be wrong here, decrementing a counter
         * that is already zero is much the worse.  It wraps to UINT32_MAX and
         * pins nxt_router_app_can_start() false for the application's
         * lifetime, where failing to decrement merely leaks the slot.
         * nxt_router_app_unaccounted_release() takes the same care.
         */

        nxt_assert(nxt_atomic_load(&app->unaccounted_processes) != 0);

        if (nxt_fast_path(nxt_atomic_load(&app->unaccounted_processes) != 0))
        {
            nxt_atomic_fetch_add(&app->unaccounted_processes, -1);
        }

    } else {
        nxt_assert(nxt_atomic_load(&app->pending_processes) != 0);

        nxt_atomic_fetch_add(&app->pending_processes, -1);
    }

    if (nxt_slow_path(restarted)) {
        nxt_debug(task, "new port ready for restarted app, send QUIT");

        start_process = !task->thread->engine->shutdown
                        && nxt_router_app_can_start(app)
                        && nxt_router_app_need_start(app);

        if (start_process) {
            nxt_atomic_fetch_add(&app->pending_processes, 1);
        }

        nxt_router_app_check(app);
        nxt_thread_mutex_unlock(&app->mutex);

        nxt_port_socket_write(task, port, NXT_PORT_MSG_QUIT, -1, 0, 0, NULL);

        if (start_process) {
            nxt_router_start_app_process(task, app);
        }

        goto done;
    }

    port->app = app;
    port->main_app_port = port;

    nxt_atomic_fetch_add(&app->processes, 1);
    nxt_port_hash_add(&app->port_hash, port);
    nxt_atomic_fetch_add(&app->port_hash_count, 1);

    nxt_router_app_check_max(task, app);

    nxt_router_app_check(app);
    nxt_thread_mutex_unlock(&app->mutex);

    /*
     * Requests retracted when the last process died wait for this one: its
     * first dequeues drop their cancelled entries and free the slots.
     */
    nxt_router_app_resend_post(task, app);

    nxt_debug(task, "app '%V' new port ready, pid %PI, %uA/%uA",
              &app->name, port->pid,
              nxt_atomic_load(&app->processes),
              nxt_atomic_load(&app->pending_processes));

    nxt_port_socket_write(task, port, NXT_PORT_MSG_PORT_ACK, -1, 0, 0, NULL);

    nxt_router_app_port_release(task, app, port, NXT_APR_NEW_PORT);

done:

    nxt_router_app_release_posted(task, app);
}


static void
nxt_router_app_port_error(nxt_task_t *task, nxt_port_recv_msg_t *msg,
    void *data)
{
    uint32_t             n;
    nxt_bool_t           reap, restarted, expired, unsent;
    nxt_app_t            *app;
    nxt_app_joint_t      *app_joint;
    nxt_app_joint_rpc_t  *app_joint_rpc;

    nxt_assert(data != NULL);

    app_joint_rpc = data;
    app_joint = app_joint_rpc->app_joint;

    expired = 0;
    unsent = 0;

    if (app_joint_rpc->start_timer != NULL) {
        /* Read before the cancel, which is what drops the deadline. */
        expired = app_joint_rpc->start_timer->expired;

        /* The two ways the destination never saw the whole message. */
        unsent = app_joint_rpc->start_timer->recalled
                 || app_joint_rpc->start_timer->dropped;

        nxt_router_start_timer_cancel(task, app_joint_rpc->start_timer);

        app_joint_rpc->start_timer = NULL;
    }

    nxt_assert(app_joint != NULL);

    app = app_joint->app;

    /*
     * A start the deadline gave up on keeps its stream watched, and the
     * reaper that watches it inherits this attempt's reference rather than
     * taking one of its own -- so that the joint cannot be released between
     * the two.
     *
     * Both shapes of start are reaped, because both leave a process behind.
     * A worker start leaves the worker the prototype forked for it.  A
     * prototype start leaves the prototype itself: main forks it before it
     * can answer, and one that never reaches PROCESS_READY forks no worker,
     * so exactly one process comes of the attempt whatever the size of the
     * cohort parked on it.  The cohort stands for requests, not for
     * processes; only the reaped slot stands for a process.
     *
     * A start the destination never saw whole is the exception -- recalled
     * out of the send queue, or dropped by the port layer with part of it
     * still unsent.  Nothing was forked for either, so there is nothing to
     * reap and the slot goes back the ordinary way.  Accounting one of those
     * would move a slot to unaccounted_processes that nothing can drain: no
     * PROCESS_READY and no REMOVE_PID are coming for a process that was
     * never created, which would make the bound a ratchet.
     */

    reap = (expired && !unsent && app != NULL);

    if (!reap) {
        nxt_router_app_joint_use(task, app_joint, -1);
    }

    if (nxt_slow_path(app == NULL)) {
        nxt_debug(task, "start error for released app");

        return;
    }

    if (app_joint_rpc->expired) {
        /*
         * Not a start attempt: the reaper armed by
         * nxt_router_app_start_expired() for a process the router had no
         * pid for.  Being here is the whole point -- the process is gone,
         * and its unaccounted_processes slot goes with it.
         */

        nxt_router_app_unaccounted_release(task, app);

        return;
    }

    /*
     * Two ways in are not failures at all, and both are excluded rather
     * than tolerated.
     *
     * A restart: nxt_router_app_restart_handler() bumps app->generation
     * and sends QUIT to the prototype, and a worker that prototype had
     * already forked for an in-flight start goes with it.  The REMOVE_PID
     * for that worker still carries the start's stream -- the prototype
     * set it when it forked (nxt_application.c) and nothing clears it for
     * a process that never became ready -- so the router retypes it into
     * an RPC error and it lands here, reporting a start the operator
     * themselves cancelled.  The RPC peer is not what brings it here: that
     * is the process the START_PROCESS was sent to, and this arrives for
     * the worker.  Generation is how nxt_router_app_port_ready() tells the
     * same two apart before it quietly QUITs a port that arrives for a
     * superseded one.
     *
     * And a shutdown: nxt_port_close() runs nxt_port_rpc_close() over the
     * router port, which turns every registration still on it into an
     * RPC error, so a start that was merely still pending when Unit was
     * asked to stop would report itself as a failure.  Nothing bumps the
     * generation there, so it needs its own test -- engine->shutdown, the
     * same flag this file already consults before deciding to start
     * another process at all.
     *
     * Only the log line is conditional either way: the cleanup below has
     * to run regardless, since the slots and the parked requests belong
     * to an attempt that is over whatever ended it.
     */

    nxt_thread_mutex_lock(&app->mutex);

    restarted = (app->generation != app_joint_rpc->generation);

    nxt_thread_mutex_unlock(&app->mutex);

    /*
     * Otherwise: logged, not nxt_debug()d.  This handler is armed for one
     * start attempt and disarmed the moment the port arrives, so it
     * cannot fire for an ordinary worker exit or an idle timeout: every
     * remaining call means an application process that was asked for will
     * never exist, and the requests parked on it are about to be answered
     * 503.  At debug level that was invisible in a default configuration,
     * which left "the application returns 503" with no corresponding line
     * anywhere in the log.
     *
     * NXT_LOG_ERR rather than nxt_alert(), which the early-failure path
     * in nxt_router_start_app_process_handler() uses.  That one can only
     * be Unit's own fault; this one is usually the application's -- a
     * module that fails to import, a worker that exits during startup --
     * and Unit is working exactly as designed when it reports one.
     * [error] is emitted at the default log level, which is the whole
     * point of the change.  One exception: a write to a prototype that is
     * already gone is logged at debug level there, not as an alert.
     *
     * A different sentence from that alert, deliberately, even though
     * the two describe the same disappointment.  The test suite skips
     * expected alerts by an unanchored regex over the log
     * (Log.check_alerts()), so a test that skipped this [error] line by
     * quoting "failed to start a process" would silently swallow the
     * alert as well, in every test that ran alongside it.  The two are
     * worth telling apart; the level alone is a thin thing to rely on.
     *
     * It cannot say *why*: this is usually a REMOVE_PID that
     * nxt_router_remove_pid_handler() retyped, and its payload is the
     * dead pid and nothing else.  The reason is in whatever the dead
     * process logged before exiting; this line is what tells the operator
     * there is something to go and look for.
     */

    if (nxt_slow_path(restarted || task->thread->engine->shutdown)) {
        nxt_debug(task, "app '%V' start attempt cancelled", &app->name);

    } else if (expired) {
        /*
         * A third way in that is not what the line above describes: the
         * "limits": {"start_timeout"} deadline failed this RPC itself.  The
         * process it was waiting for very probably does exist -- the router
         * never learns its pid, so it cannot say -- it simply never called
         * nxt_unit_init().  "produced no process" would be the wrong thing
         * to send an operator looking through the logs, and the deadline has
         * already said the right one, naming the application and the knob.
         */

        nxt_debug(task, "app '%V' start attempt bounded by \"start_timeout\"",
                  &app->name);

    } else {
        nxt_log(task, NXT_LOG_ERR,
                "app '%V' start attempt produced no process", &app->name);
    }

    if (app_joint_rpc->proto) {
        /*
         * The prototype this RPC was armed for will never arrive, and only
         * nxt_router_app_port_ready() clears proto_port_requests.  Left set,
         * it makes every later nxt_router_start_app_process_handler() call
         * for this application take the "wait for prototype process" branch
         * and park without sending anything -- so no further port_ready or
         * port_error can ever fire to clear it.  Only replacing the
         * nxt_app_t recovers, and a reload does that only when the
         * application's own config text changes.  Clear it here, and take
         * the whole parked cohort: the initiator's slot, plus one for each
         * caller that joined the wait.  This mirrors port_ready(), which
         * takes the same count and replays that many starts on success.
         *
         * Where those slots go is decided below.  All of them go back when
         * the attempt forked nothing; when it did, one of them stays behind
         * with the prototype, which is the process it forked.
         */

        nxt_thread_mutex_lock(&app->mutex);

        n = app->proto_port_requests;
        app->proto_port_requests = 0;

        nxt_thread_mutex_unlock(&app->mutex);

        /*
         * The counter is incremented in the same branch that sets ->proto,
         * so an armed prototype RPC always owns at least its own slot.
         */
        nxt_assert(n != 0);

    } else {
        n = 1;
    }

    if (reap) {
        /*
         * One process was forked for this attempt, and the reaper accounts
         * for it.  The rest of a prototype start's cohort goes back the
         * ordinary way: those slots were taken by requests that joined the
         * wait, and no process was forked for any of them.
         */

        if (n > 1) {
            nxt_router_app_start_failed(task, app, n - 1, 0);
        }

        nxt_router_app_start_expired(task, app, msg, app_joint,
                                     app_joint_rpc->generation,
                                     app_joint_rpc->peer,
                                     app_joint_rpc->proto);

        return;
    }

    if (nxt_slow_path(restarted)) {
        nxt_router_app_start_again(task, app, n);
        return;
    }

    nxt_router_app_start_failed(task, app, n, 0);
}


/*
 * A restart ended "count" starts: the old prototype went away and took the
 * new workers with it.  Such a worker still counted as a pending process
 * when the exits of the old workers were handled, so no replacement was
 * started for it.  Start one now, as nxt_router_app_port_ready() does for a
 * worker that did become ready.  A slot that is not needed is given back.
 */

static void
nxt_router_app_start_again(nxt_task_t *task, nxt_app_t *app, uint32_t count)
{
    nxt_bool_t  start;

    /* The start held no reference to the application. */

    if (nxt_slow_path(!nxt_router_app_use_unless_zero(app))) {
        nxt_router_app_start_failed(task, app, count, 0);
        return;
    }

    for ( /* void */ ; count != 0; count--) {
        start = 0;

        nxt_thread_mutex_lock(&app->mutex);

        if (!task->thread->engine->shutdown) {
            /* The slots without a start do not count as pending. */
            nxt_atomic_fetch_add(&app->pending_processes, -(int) count);

            start = nxt_router_app_can_start(app)
                    && nxt_router_app_need_start(app);

            nxt_atomic_fetch_add(&app->pending_processes, count);
        }

        nxt_thread_mutex_unlock(&app->mutex);

        if (!start) {
            break;
        }

        /* The new start takes over the slot. */
        nxt_router_start_app_process(task, app);
    }

    if (count != 0) {
        nxt_router_app_start_failed(task, app, count, 0);
    }

    nxt_router_app_release_posted(task, app);
}


/*
 * A start attempt that will never yield a port: give back the "count"
 * pending_processes slots it owns and, if the application is left with no way
 * to answer at all, fail the requests waiting for an acknowledgement instead
 * of letting them sit until they time out.
 *
 * "count" is 1 for an ordinary attempt, which owns only its initiator's slot.
 * A failed prototype attempt owns the whole parked cohort: see
 * nxt_router_app_port_error().  Zero is the caller that owns no slot at all
 * and only wants the requests answered: nxt_router_app_port_get(), for a
 * request that arrives when the application can neither serve it nor start
 * anything to serve it.
 *
 * "unaccounted" moves the slots to app->unaccounted_processes instead of
 * giving them back, for the one caller whose attempt very probably did leave
 * an OS process behind: nxt_router_app_start_expired().
 */

/*
 * Takes the first request out of requeue_req, or else out of
 * ack_waiting_req, for nxt_router_app_start_failed().  Called with
 * app->mutex held.
 */

static nxt_queue_link_t *
nxt_router_app_drain_first(nxt_app_t *app)
{
    nxt_queue_t       *queue;
    nxt_queue_link_t  *link;

    queue = !nxt_queue_is_empty(&app->requeue_req) ? &app->requeue_req
                                                   : &app->ack_waiting_req;

    if (nxt_queue_is_empty(queue)) {
        return NULL;
    }

    link = nxt_queue_first(queue);

    nxt_queue_remove(link);
    link->next = NULL;

    return link;
}


void
nxt_router_app_start_failed(nxt_task_t *task, nxt_app_t *app, uint32_t count,
    nxt_bool_t unaccounted)
{
    nxt_queue_link_t    *link;
    nxt_http_request_t  *r;
    nxt_atomic_uint_t   pending;
    uint32_t            release_count;

    link = NULL;

    nxt_thread_mutex_lock(&app->mutex);

    nxt_assert(nxt_atomic_load(&app->pending_processes) >= count);

    /*
     * The accounting above guarantees this, but nxt_assert() is nothing in a
     * release build and the two directions are not equally bad: releasing one
     * slot too few merely leaks it, while releasing one too many wraps the
     * counter and makes nxt_router_app_can_start() false forever -- a worse
     * wedge than the one this path exists to clear.  The counter is an atomic
     * that the gate also reads without this lock, so the clamp and the
     * release are one compare-and-swap and not two steps.  Each retry clamps
     * the same requested count against the value it read, so a transiently
     * low reading cannot shrink the release.  The clamp is a release-build
     * net: src/test/nxt_router_start_fail_test.c drives it, and a debug
     * build asserts before it.
     */
    for ( ;; ) {
        pending = nxt_atomic_load(&app->pending_processes);

        release_count = nxt_min(count, (uint32_t) pending);

        if (nxt_fast_path(nxt_atomic_cmp_set(&app->pending_processes,
                                             pending,
                                             pending - release_count)))
        {
            count = release_count;

            break;
        }
    }

    if (unaccounted) {
        nxt_atomic_fetch_add(&app->unaccounted_processes,
                             (nxt_atomic_uint_t) count);
    }

    /*
     * Requests retracted when the last process died wait in requeue_req
     * for a process to register; with none running and this start gone,
     * they are answered as well.
     */

    if (nxt_atomic_load(&app->processes) == 0) {

        if (nxt_atomic_load(&app->pending_processes) == 0) {
            link = nxt_router_app_drain_first(app);

        } else if (!nxt_queue_is_empty(&app->ack_waiting_req)) {
            /*
             * Another start is still pending: the requests in requeue_req
             * wait for it.  One request in ack_waiting_req is answered, as
             * before requeue_req existed.
             */
            link = nxt_queue_first(&app->ack_waiting_req);

            nxt_queue_remove(link);
            link->next = NULL;
        }
    }

    nxt_thread_mutex_unlock(&app->mutex);

    while (link != NULL) {
        r = nxt_container_of(link, nxt_http_request_t, app_link);

        nxt_event_engine_post(r->engine, &r->err_work);

        link = NULL;

        nxt_thread_mutex_lock(&app->mutex);

        if (nxt_atomic_load(&app->processes) == 0
            && nxt_atomic_load(&app->pending_processes) == 0)
        {
            link = nxt_router_app_drain_first(app);
        }

        nxt_thread_mutex_unlock(&app->mutex);
    }
}


/*
 * A start that "limits": {"start_timeout"} gave up on.
 *
 * The attempt is over -- its requests are answered here, through
 * nxt_router_app_start_failed() -- but unlike every other way an attempt can
 * end, this one very probably leaves a process running.  Something was forked
 * (only a forked process can fail to announce itself), and the router has no
 * pid for it, because a pid is exactly what PROCESS_READY carries.  Giving
 * the pending_processes slot back would therefore mean the next request forks
 * another one, with nothing counting either: "processes": {"max"} would bound
 * only the processes that work.  The slot moves to unaccounted_processes
 * instead, where nxt_router_app_can_start() still sees it.
 *
 * "proto" says what was forked, and only nxt_router_app_port_ready() cares:
 * a worker start leaves the worker its prototype forked, a prototype start
 * leaves the prototype main forked for it.  A stuck prototype forks no worker
 * of its own, so either way the attempt leaves exactly one process, and one
 * slot accounts for it.  That a stuck prototype spends worker slots is
 * deliberate: while it is stuck the application has no way to run a worker
 * anyway, and the alternative -- a counter of its own -- would let prototypes
 * and workers each grow to "max".
 *
 * That is a bound, not a leak, because the stream stays watched.  The reply
 * this start gave up on can still arrive, and both shapes of it retire the
 * slot:
 *
 *   - the process announces itself late, missing only the deadline;
 *     nxt_router_app_port_ready() retires the slot and adopts it -- a worker
 *     into ->processes, a prototype into ->proto_port unless the application
 *     has one by then -- so a merely slow application costs one 503 and
 *     nothing else;
 *
 *   - the process dies and the router is told with the start's own stream
 *     still attached: for a worker by the prototype that forked it and
 *     reaps it, for a prototype by main, which clears process->stream only
 *     for a process that reached READY (see nxt_port_remove_notify_others(),
 *     and nxt_router_remove_pid_handler(), which retypes that REMOVE_PID
 *     into an RPC error) -- and nxt_router_app_port_error() gives the slot
 *     back.
 *
 * If the prototype of a silent worker dies first, nobody can report the
 * worker, so the death of the prototype gives the slot back: the reaper has
 * the prototype as its peer.  The silent worker can outlive it uncounted.
 *
 * Neither is guaranteed: a process wedged forever is exactly the case this
 * exists for, and it holds its slot for as long as it lives.  That is the
 * intended trade.  A configuration reload that replaces the nxt_app_t is the
 * other way back.
 */

static void
nxt_router_app_start_expired(nxt_task_t *task, nxt_app_t *app,
    nxt_port_recv_msg_t *msg, nxt_app_joint_t *app_joint, uint32_t generation,
    nxt_pid_t peer, nxt_bool_t proto)
{
    uint32_t             stream;
    nxt_app_joint_rpc_t  *reaper;

    stream = msg->port_msg.stream;

    nxt_router_app_start_failed(task, app, 1, 1);

    /*
     * Only from inside this stream's own handler is the key free to take
     * again; see nxt_port_rpc_register_handler_at().
     */

    reaper = nxt_port_rpc_register_handler_at(task, msg->port,
                                              nxt_router_app_port_ready,
                                              nxt_router_app_port_error,
                                              stream,
                                              sizeof(nxt_app_joint_rpc_t));

    if (nxt_slow_path(reaper == NULL)) {
        /*
         * The bound holds -- the slot is already counted -- but nothing will
         * hand it back, so say so: from here only a reload recovers it.
         */

        nxt_alert(task, "app \"%V\" cannot watch the process its expired "
                        "start left behind; that \"processes\" slot is held "
                        "until the application is reconfigured", &app->name);

        nxt_router_app_joint_use(task, app_joint, -1);

        return;
    }

    /* The reaper inherits the failed attempt's app_joint reference. */

    reaper->app_joint = app_joint;
    reaper->generation = generation;
    reaper->expired = 1;

    /*
     * Which kind of process the slot stands for: nxt_router_app_port_ready()
     * branches on ->proto before anything else, and a late prototype must
     * not be adopted as though it were a worker.
     */

    reaper->proto = proto;

    /*
     * Only the prototype can report the death of a silent worker.  If the
     * prototype dies first, its own death must give the slot back.
     */

    reaper->peer = peer;

    nxt_port_rpc_ex_set_peer(task, msg->port, reaper, peer);

    nxt_debug(task, "app '%V' stream #%uD kept to account for the process an "
                    "expired start left behind", &app->name, stream);
}


/*
 * The process an expired start left behind is accounted for at last: it died
 * and the router was told.  Only nxt_router_app_start_expired() puts a slot
 * here, and only this and nxt_router_app_port_ready() take one back.
 */

static void
nxt_router_app_unaccounted_release(nxt_task_t *task, nxt_app_t *app)
{
    nxt_thread_mutex_lock(&app->mutex);

    /*
     * One reaper owns exactly one slot, so this cannot underflow; the test
     * is here because a wrapped counter would pin nxt_router_app_can_start()
     * false for the application's lifetime, which is worse than leaking the
     * slot it is meant to release.
     */

    if (nxt_fast_path(nxt_atomic_load(&app->unaccounted_processes) != 0)) {
        nxt_atomic_fetch_add(&app->unaccounted_processes, -1);
    }

    nxt_thread_mutex_unlock(&app->mutex);

    nxt_debug(task, "app '%V' unaccounted process is gone, %uA left",
              &app->name, nxt_atomic_load(&app->unaccounted_processes));
}


nxt_inline nxt_port_t *
nxt_router_app_get_port_for_quit(nxt_task_t *task, nxt_app_t *app)
{
    nxt_port_t  *port;

    port = NULL;

    nxt_thread_mutex_lock(&app->mutex);

    nxt_queue_each(port, &app->ports, nxt_port_t, app_link) {

        /* Caller is responsible to decrease port use count. */
        nxt_queue_chk_remove(&port->app_link);

        if (nxt_queue_chk_remove(&port->idle_link)) {
            nxt_atomic_fetch_add(&app->idle_processes, -1);

            nxt_debug(task, "app '%V' move port %PI:%d out of %s for quit",
                      &app->name, port->pid, port->id,
                      (port->idle_start ? "idle_ports" : "spare_ports"));
        }

        nxt_port_hash_remove(&app->port_hash, port);

        /* The idle timer may have given the slot back already. */

        if (!nxt_router_port_slot_free(port)) {
            nxt_atomic_fetch_add(&app->port_hash_count, -1);
            nxt_atomic_fetch_add(&app->processes, -1);
        }

        port->app = NULL;

        break;

    } nxt_queue_loop;

    nxt_thread_mutex_unlock(&app->mutex);

    return port;
}


void
nxt_router_app_use(nxt_task_t *task, nxt_app_t *app, int i)
{
    int  c;

    c = nxt_atomic_fetch_add(&app->use_count, i);

    if (i < 0 && c == -i) {

        if (task->thread->engine != app->engine) {
            nxt_event_engine_post(app->engine, &app->joint->free_app_work);

        } else {
            nxt_router_free_app(task, app->joint, NULL);
        }
    }
}


/*
 * Release a reference, as nxt_router_app_use(task, app, -1) does, but never
 * free the application inline: the last release always posts the free to
 * app->engine, also on that engine.  nxt_router_app_port_close() runs
 * inside the port loop of nxt_process_close_ports().  An inline
 * nxt_router_free_app() there closes and releases every port that is still
 * in app->port_hash, and the next port of the exiting process can be one
 * of them, so the loop reads a freed port.  A worker engine that drops its
 * reference during the handler makes the handler's release the last one.
 * nxt_router_app_port_ready() releases its reference the same way, so that
 * every release in the two handlers posts the free.
 */

static void
nxt_router_app_release_posted(nxt_task_t *task, nxt_app_t *app)
{
    if (nxt_atomic_fetch_add(&app->use_count, -1) == 1) {
        nxt_event_engine_post(app->engine, &app->joint->free_app_work);
    }
}


/*
 * Take a reference, but only if the application still has one, as
 * nxt_port_use_unless_zero() does for a port.  The count reaching zero is
 * what posts nxt_router_free_app() to app->engine, and the last drop can
 * happen on a worker engine: the old configuration's reference, or a
 * request's.  Until the posted free runs, the application can still be
 * found with no reference: through port->app of one of its ports, or
 * through app_joint->app in the reply to a process start, which holds a
 * reference to the joint only.  A plain increment from zero would bring it
 * back, and the matching release would free it a second time; the posted
 * free then finds app_joint->app already cleared.  A caller that found the
 * application either way takes its reference here; zero means the
 * application is going away.
 *
 * nxt_router_app_port_close() and nxt_router_app_port_ready() take their
 * reference here.  At zero they start, adopt and replay nothing, and a new
 * process is told to quit.  Before, with "processes": 1 and "limits":
 * {"requests"}, a worker that exited just after its application was
 * removed crashed the router.  Both handlers run on app->engine, so the
 * posted free cannot run before they return.
 */

static nxt_bool_t
nxt_router_app_use_unless_zero(nxt_app_t *app)
{
    nxt_atomic_int_t  c;

    for ( ;; ) {
        c = nxt_atomic_load(&app->use_count);

        if (c == 0) {
            return 0;
        }

        if (nxt_atomic_cmp_set(&app->use_count, c, c + 1)) {
            return 1;
        }
    }
}


void
nxt_router_app_unlink(nxt_task_t *task, nxt_app_t *app)
{
    nxt_debug(task, "app '%V' %p unlink", &app->name, app);

    nxt_queue_remove(&app->link);

    nxt_router_app_use(task, app, -1);
}


/*
 * Refill spare_ports from the tail of idle_ports when a port leaves
 * spare_ports.  Called with app->mutex held.
 */
static void
nxt_router_app_spare_rebalance(nxt_task_t *task, nxt_app_t *app,
    nxt_port_t *port)
{
    nxt_port_t        *idle_port;
    nxt_queue_link_t  *idle_lnk;

    /* Check port was in 'spare_ports' using idle_start field. */
    if (port->idle_start == 0
        && nxt_atomic_load(&app->idle_processes) >= app->spare_processes)
    {
        /*
         * If there is a vacant space in spare ports,
         * move the last idle to spare_ports.
         */
        nxt_assert(!nxt_queue_is_empty(&app->idle_ports));

        idle_lnk = nxt_queue_last(&app->idle_ports);
        idle_port = nxt_queue_link_data(idle_lnk, nxt_port_t, idle_link);
        nxt_queue_remove(idle_lnk);

        nxt_queue_insert_tail(&app->spare_ports, idle_lnk);

        idle_port->idle_start = 0;

        nxt_debug(task, "app '%V' move port %PI:%d from idle_ports "
                  "to spare_ports",
                  &app->name, idle_port->pid, idle_port->id);
    }
}


/*
 * The queue readers that a detached process keeps busy: one for each request
 * that the router gave up on and for each piece of work after a response,
 * but no more than the process has.  A process whose slot was given back is
 * not in port_hash_count for them.  Called with app->mutex held.
 *
 * A reader that still answers the request whose work goes on counts twice for
 * a moment, as the edge of that work names no request: then one more process
 * can start than is needed, up to "max".
 */

uint32_t
nxt_router_app_busy_readers(nxt_app_t *app)
{
    uint32_t    busy, readers;
    uint64_t    work;
    nxt_port_t  *port;

    if (nxt_atomic_load(&app->detached_processes) == 0) {
        return 0;
    }

    busy = 0;

    nxt_queue_each(port, &app->ports, nxt_port_t, app_link) {

        if (port->detached == 0 || nxt_router_port_slot_free(port)) {
            continue;
        }

        /* ->detached_app can be UINT32_MAX. */
        work = (uint64_t) port->detached_router + port->detached_app;

        /* A process has at least one reader, so do not count them for one. */
        if (work > 1) {
            readers = nxt_port_hash_count_pid(&app->port_hash, port->pid);
            work = nxt_min(work, readers);
        }

        busy += work;

    } nxt_queue_loop;

    return busy;
}


/*
 * Take a port out of the idle economy.  Called with app->mutex held; answers
 * whether the caller must start a replacement process once it has dropped the
 * lock.  Does nothing to a port that is not in one of the idle queues.
 *
 * Two events reach this transition.  An acknowledgement, where a worker has
 * taken a request the router was still holding for it, and the start of
 * detached work, where a worker the router has already parked as idle says it
 * is in fact still running.  The second is why this is a function rather than
 * a block: setting ->detached without unwinding leaves a port that
 * nxt_router_app_port_idle() will refuse to insert again and that
 * nxt_router_adjust_idle_timer() will still reap, so the flag and the unwind
 * have to happen in one critical section.
 *
 * "reason" is for the debug log only.
 */

static nxt_bool_t
nxt_router_app_port_busy(nxt_task_t *task, nxt_app_t *app, nxt_port_t *port,
    const char *reason)
{
    nxt_bool_t  start_process;

    start_process = 0;

    if (!nxt_queue_chk_remove(&port->idle_link)) {
        return 0;
    }

    nxt_atomic_fetch_add(&app->idle_processes, -1);

    nxt_debug(task, "app '%V' move port %PI:%d out of %s (%s)",
              &app->name, port->pid, port->id,
              (port->idle_start ? "idle_ports" : "spare_ports"), reason);

    nxt_router_app_spare_rebalance(task, app, port);

    /* A busy spare is replaced at once, up to "max". */

    if (nxt_router_app_can_start(app) && nxt_router_app_need_start(app)) {
        nxt_atomic_fetch_add(&app->pending_processes, 1);
        start_process = 1;
    }

    return start_process;
}


/*
 * Hand a port back to the idle economy, if it is really idle.  Called with
 * app->mutex held; answers whether the caller must post app->adjust_idle_work
 * once it has dropped the lock, which is how the reaper's timer gets armed.
 *
 * Extracted from nxt_router_app_port_release() because the end of detached
 * work reaches the same transition from nxt_router_detached_handler(), and a
 * second copy of a block that touches three queues and two counters is how
 * they drift apart.
 */

static nxt_bool_t
nxt_router_app_port_idle(nxt_task_t *task, nxt_app_t *app, nxt_port_t *port)
{
    nxt_bool_t  adjust_idle_timer;

    adjust_idle_timer = 0;

    if (port->pair[1] != -1
        && nxt_atomic_load(&port->quit_sent) == 0
        && port->active_requests == 0
        && port->active_websockets == 0
        && port->detached == 0
        && port->idle_link.next == NULL)
    {
        if (nxt_atomic_load(&app->idle_processes) == app->spare_processes
            && app->adjust_idle_work.data == NULL)
        {
            adjust_idle_timer = 1;
            app->adjust_idle_work.data = app;
            app->adjust_idle_work.next = NULL;
        }

        if (nxt_atomic_load(&app->idle_processes) < app->spare_processes) {
            nxt_queue_insert_tail(&app->spare_ports, &port->idle_link);

            nxt_debug(task, "app '%V' move port %PI:%d to spare_ports",
                      &app->name, port->pid, port->id);

        } else {
            nxt_queue_insert_tail(&app->idle_ports, &port->idle_link);

            port->idle_start = task->thread->engine->timers.now;

            if (nxt_slow_path(port->idle_start == 0)) {
                /* 0 marks a spare port: nxt_router_app_spare_rebalance(). */
                port->idle_start--;
            }

            nxt_debug(task, "app '%V' move port %PI:%d to idle_ports",
                      &app->name, port->pid, port->id);
        }

        nxt_atomic_fetch_add(&app->idle_processes, 1);

    } else if (nxt_atomic_load(&port->quit_sent) != 0
               && port->active_requests == 0
               && port->active_websockets == 0
               && port->detached == 0)
    {
        /*
         * The idle timer has stopped the process, and its last work has
         * just ended: NXT_ROUTER_IDLE_QUIT_WAIT counts from now.  See
         * nxt_router_app_quit_expire().
         */

        port->idle_start = task->thread->engine->timers.now;
    }

    return adjust_idle_timer;
}


/*
 * The router gave up on a request a worker is running.  The 503 is the
 * client's answer, but the worker does not know that and keeps executing, so
 * the port must not go back into the idle economy when the request's
 * accounting is released a moment from now: the reaper would QUIT a worker
 * in the middle of a request, and the port would count as free against
 * "processes": {"max"} while it is not.
 *
 * Enter the state a detached worker already has -- see
 * nxt_router_detached_apply() -- and settle it when the worker answers, when
 * the port closes, or when the application's own FINISH edge says its work is
 * over.  "app_port" is the port the acknowledgement moved the request to:
 * the worker's, never the shared queue.  Called before the unlink that
 * releases the request.
 *
 * The state lands on app_port->main_app_port.  That is the same object the
 * acknowledgement and a release reach through the same field, while a
 * detached edge finds it by pid (nxt_router_detached_apply()); a worker's
 * ports share one main port, so both identities name it.
 */

void
nxt_router_app_abandon(nxt_task_t *task, nxt_app_t *app,
    nxt_request_rpc_data_t *req_rpc_data, nxt_port_t *app_port)
{
    nxt_bool_t  changed, start_process;
    nxt_port_t  *port;

    port = app_port->main_app_port;

    /*
     * Both the detached state and the rpc_data's own pointer outlive this
     * call, and the state is published to another thread: the port close
     * path takes the same mutex and drops the state's reference when it
     * settles.  So both application references and the port reference are
     * taken before the state can be seen, the way
     * nxt_router_detached_apply() takes its own before the mutex; a close
     * that arrived in between would otherwise drop a reference this call has
     * not taken yet.  The request still holds an application reference of
     * its own here, so the increment cannot resurrect a freed one.
     */
    nxt_router_app_use(task, app, 2);

    nxt_thread_mutex_lock(&app->mutex);

    changed = 0;

    if (port->detached == 0) {
        port->detached = 1;
        nxt_atomic_fetch_add(&app->detached_processes, 1);
        changed = 1;
    }

    port->detached_router++;

    nxt_port_inc_use(port);

    /*
     * From now on the reader is busy, so the request must not be counted as
     * one that waits too.  Uncount it here, under the same lock, and leave
     * nxt_request_rpc_data_unlink() only the port to release.
     */
    if (req_rpc_data->apr_action == NXT_APR_REQUEST_FAILED
        || req_rpc_data->apr_action == NXT_APR_GOT_RESPONSE)
    {
        port->active_requests--;
        nxt_atomic_fetch_add(&app->active_requests, -1);

        if (nxt_slow_path(nxt_router_port_slot_free(port))) {
            nxt_atomic_fetch_add(&app->port_hash_count, -1);
        }

        req_rpc_data->apr_action = NXT_APR_CLOSE;
    }

    /*
     * Defensive, and symmetric with the detached START edge: a port with a
     * live request is not in an idle queue, so this normally finds nothing
     * to unwind and starts nothing.  It is here so that the flag and the
     * unwind share this critical section whichever way the port got here.
     */
    start_process = nxt_router_app_port_busy(task, app, port, "abandoned");

    nxt_router_app_check(app);
    nxt_thread_mutex_unlock(&app->mutex);

    if (!changed) {
        /*
         * The application was detached already, so its own edge owns that
         * reference; this call keeps only the rpc_data's.
         */
        nxt_router_app_use(task, app, -1);
    }

    /*
     * Keep the registration.  nxt_router_response_ready_handler() is what
     * drops the answer of a request nobody tracks any more, and that is also
     * where the port is taken back; the unlink that follows would cancel the
     * registration first and the answer would never reach it.
     */
    req_rpc_data->rpc_cancel = 0;

    req_rpc_data->abandoned_app = app;
    req_rpc_data->abandoned_port = port;

    if (start_process) {
        nxt_router_start_app_process(task, app);
    }
}


/*
 * A worker the router gave up on has answered, or is gone.  Its port rejoins
 * the idle economy if the router's own mark is the only thing holding it out
 * -- an application START edge clears that mark and its FINISH edge is what
 * ends the state then -- and the references the abandonment took are dropped
 * either way.
 */

void
nxt_router_app_abandoned_settle(nxt_task_t *task,
    nxt_request_rpc_data_t *req_rpc_data)
{
    nxt_port_t  *port;
    nxt_app_t   *app;
    nxt_bool_t  adjust_idle_timer, ours;

    port = req_rpc_data->abandoned_port;

    if (port == NULL) {
        return;
    }

    app = req_rpc_data->abandoned_app;

    req_rpc_data->abandoned_port = NULL;
    req_rpc_data->abandoned_app = NULL;

    ours = 0;
    adjust_idle_timer = 0;

    nxt_thread_mutex_lock(&app->mutex);

    if (port->detached_router != 0) {
        port->detached_router--;

        /*
         * The port is free only once no reason is left: this was the last
         * request the router gave up on, and the application is not running
         * detached work of its own either.
         */
        if (port->detached_router == 0 && port->detached_app == 0
            && port->detached != 0)
        {
            port->detached = 0;

            nxt_atomic_fetch_add(&app->detached_processes, -1);

            adjust_idle_timer = nxt_router_app_port_idle(task, app, port);

            ours = 1;
        }
    }

    nxt_router_app_check(app);
    nxt_thread_mutex_unlock(&app->mutex);

    if (adjust_idle_timer) {
        nxt_router_app_use(task, app, 1);
        nxt_event_engine_post(app->engine, &app->adjust_idle_work);
    }

    if (ours) {
        nxt_router_app_use(task, app, -1);
    }

    nxt_router_app_use(task, app, -1);
    nxt_port_use(task, port, -1);
}


/*
 * Add the port of one more context of a process whose main port works
 * already.  The main port itself is added by nxt_router_app_port_ready().
 */

void
nxt_router_app_context_port_add(nxt_app_t *app, nxt_port_t *main_app_port,
    nxt_port_t *port)
{
    nxt_thread_mutex_lock(&app->mutex);

    /*
     * A request that this context acknowledged can release the port
     * after REMOVE_PID, and the release updates the main port.  So
     * the port holds a reference to the main port.  nxt_port_release()
     * drops it.  A port that is already in the hash is not counted
     * again, nor is one of a process whose slot the idle timer has
     * given back: nxt_router_app_port_close() does not uncount it.
     */
    if (nxt_port_hash_add(&app->port_hash, port) == NXT_OK) {
        port->app = app;
        port->main_app_port = main_app_port;
        nxt_port_inc_use(main_app_port);

        if (!nxt_router_port_slot_free(port)) {
            nxt_atomic_fetch_add(&app->port_hash_count, 1);
        }
    }

    nxt_router_app_check(app);
    nxt_thread_mutex_unlock(&app->mutex);
}


/*
 * A worker acknowledged a request: count the request on the worker and hold
 * the port of the context that took it.  nxt_router_app_port_release() undoes
 * both.  Called with app->mutex held; answers whether the caller must start a
 * process once it has dropped the lock, see nxt_router_app_port_busy().
 */

nxt_bool_t
nxt_router_app_port_take(nxt_task_t *task, nxt_app_t *app,
    nxt_port_t *app_port)
{
    nxt_bool_t  start_process;
    nxt_port_t  *main_app_port;

    main_app_port = app_port->main_app_port;

    start_process = nxt_router_app_port_busy(task, app, main_app_port, "ack");

    main_app_port->active_requests++;

    if (nxt_slow_path(nxt_router_port_slot_free(main_app_port))) {
        /* See nxt_router_app_quit_slot_free(). */
        nxt_atomic_fetch_add(&app->port_hash_count, 1);
    }

    nxt_port_inc_use(app_port);

    return start_process;
}


void
nxt_router_app_port_release(nxt_task_t *task, nxt_app_t *app, nxt_port_t *port,
    nxt_apr_action_t action)
{
    int                inc_use;
    uint32_t           got_response, dec_requests;
    uint32_t           inc_websockets, dec_websockets;
    nxt_bool_t         adjust_idle_timer;
    nxt_atomic_int_t   req_dec;
    nxt_port_t         *main_app_port;

    nxt_assert(port != NULL);

    inc_use = 0;
    got_response = 0;
    dec_requests = 0;
    inc_websockets = 0;
    dec_websockets = 0;

    switch (action) {
    case NXT_APR_NEW_PORT:
        break;
    case NXT_APR_REQUEST_FAILED:
        dec_requests = 1;
        inc_use = -1;
        break;
    case NXT_APR_GOT_RESPONSE:
        got_response = 1;
        inc_use = -1;
        break;
    case NXT_APR_UPGRADE:
        got_response = 1;
        inc_websockets = 1;
        break;
    case NXT_APR_CLOSE:
        inc_use = -1;
        break;
    case NXT_APR_WEBSOCKET_CLOSE:
        dec_websockets = 1;
        inc_use = -1;
        break;
    }

    req_dec = -((nxt_atomic_int_t) (got_response + dec_requests));

    nxt_debug(task, "app '%V' release port %PI:%d: %d %d %d", &app->name,
              port->pid, port->id,
              (int) inc_use, (int) got_response, (int) dec_websockets);

    /*
     * A websocket is upgraded from a request a worker has answered, so the
     * port it is released on is that worker's own port, never the shared one.
     */
    nxt_assert(inc_websockets + dec_websockets == 0
               || port->id != NXT_SHARED_PORT_ID);

    if (port->id == NXT_SHARED_PORT_ID) {
        nxt_thread_mutex_lock(&app->mutex);

        nxt_atomic_fetch_add(&app->active_requests, req_dec);

        nxt_router_app_check(app);
        nxt_thread_mutex_unlock(&app->mutex);

        goto adjust_use;
    }

    main_app_port = port->main_app_port;

    nxt_thread_mutex_lock(&app->mutex);

    main_app_port->active_requests -= got_response + dec_requests;
    main_app_port->active_websockets += inc_websockets - dec_websockets;
    nxt_atomic_fetch_add(&app->active_requests, req_dec);

    if (nxt_slow_path(nxt_router_port_slot_free(main_app_port))) {
        /* See nxt_router_app_quit_slot_free(). */
        nxt_atomic_fetch_add(&app->port_hash_count, req_dec);
    }

    if (main_app_port->pair[1] != -1 && main_app_port->app_link.next == NULL) {
        nxt_queue_insert_tail(&app->ports, &main_app_port->app_link);

        nxt_port_inc_use(main_app_port);
    }

    adjust_idle_timer = nxt_router_app_port_idle(task, app, main_app_port);

    nxt_router_app_check(app);
    nxt_thread_mutex_unlock(&app->mutex);

    if (adjust_idle_timer) {
        nxt_router_app_use(task, app, 1);
        nxt_event_engine_post(app->engine, &app->adjust_idle_work);
    }

    if (main_app_port->pair[1] == -1) {
        nxt_debug(task, "app '%V' %p port %p already closed (pid %PI dead?)",
                  &app->name, app, main_app_port, main_app_port->pid);

        goto adjust_use;
    }

    nxt_debug(task, "app '%V' %p requests queue is empty, keep the port",
              &app->name, app);

adjust_use:

    nxt_port_use(task, port, inc_use);
}


#if (NXT_TESTS)

/*
 * For src/test/nxt_router_app_timeout_test.c: runs in
 * nxt_router_app_port_close() after the handler takes its reference, where
 * a worker engine can drop one of its own.
 */

static void  (*nxt_router_test_app_port_close_hook)(nxt_task_t *task,
    nxt_app_t *app);


void
nxt_router_test_app_port_close_hook_set(void (*hook)(nxt_task_t *task,
    nxt_app_t *app))
{
    nxt_router_test_app_port_close_hook = hook;
}


void
nxt_router_test_app_port_ready_hook_set(void (*hook)(nxt_task_t *task,
    nxt_app_t *app))
{
    nxt_router_test_app_port_ready_hook = hook;
}


/*
 * For src/test/nxt_router_websocket_test.c and
 * src/test/nxt_router_idle_quit_test.c.
 */

void
nxt_router_test_app_port_take(nxt_task_t *task, nxt_app_t *app,
    nxt_port_t *port)
{
    nxt_thread_mutex_lock(&app->mutex);

    (void) nxt_router_app_port_take(task, app, port);

    nxt_thread_mutex_unlock(&app->mutex);
}


void
nxt_router_test_app_port_release(nxt_task_t *task, nxt_app_t *app,
    nxt_port_t *port, nxt_apr_action_t action)
{
    nxt_router_app_port_release(task, app, port, action);
}

#endif


void
nxt_router_app_port_close(nxt_task_t *task, nxt_port_t *port)
{
    nxt_app_t           *app;
    nxt_port_t          *shared_port;
    nxt_bool_t          unchain, start_process, detached, rearm, alive;
    nxt_bool_t          slot_free, due;
    nxt_uint_t          requeue;
    nxt_queue_link_t    *link;
    nxt_http_request_t  *r;

    app = port->app;

    nxt_assert(app != NULL);

    nxt_port_mmaps_reclaim(task, &app->outgoing);

    detached = 0;

    nxt_thread_mutex_lock(&app->mutex);

    if (port == app->proto_port) {
        app->proto_port = NULL;
        port->app = NULL;

        nxt_router_app_check(app);
        nxt_thread_mutex_unlock(&app->mutex);

        nxt_debug(task, "app '%V' prototype pid %PI closed", &app->name,
                  port->pid);

        nxt_port_use(task, port, -1);

        return;
    }

    /* The idle timer may have given the slot back already. */

    slot_free = nxt_router_port_slot_free(port);

    nxt_port_hash_remove(&app->port_hash, port);

    if (!slot_free) {
        nxt_atomic_fetch_add(&app->port_hash_count, -1);
    }

    if (port->id != 0) {
        nxt_router_app_check(app);
        nxt_thread_mutex_unlock(&app->mutex);

        nxt_debug(task, "app '%V' port (%PI, %d) closed", &app->name,
                  port->pid, port->id);

        return;
    }

    unchain = nxt_queue_chk_remove(&port->app_link);

    if (nxt_queue_chk_remove(&port->idle_link)) {
        nxt_atomic_fetch_add(&app->idle_processes, -1);

        nxt_debug(task, "app '%V' move port %PI:%d out of %s before close",
                  &app->name, port->pid, port->id,
                  (port->idle_start ? "idle_ports" : "spare_ports"));

        nxt_router_app_spare_rebalance(task, app, port);
    }

    if (slot_free) {
        if (nxt_atomic_fetch_add(&app->lingering_processes, -1) == 1) {
            (void) nxt_atomic_cmp_set(&app->max_warned, 1, 0);
        }

    } else {
        nxt_atomic_fetch_add(&app->processes, -1);
    }

    /*
     * A worker can die in the middle of its detached work -- a fatal error
     * after the response went out, or a kill.  This is the only path that
     * runs for it then, so the count has to be settled here or the
     * application never reaches the zero nxt_router_free_app() asserts on.
     * The process is gone, so every unit of work it was running goes with
     * it, however many the counts hold.  The matching application
     * reference, the one the first reason took, is dropped below, outside
     * the lock.
     */

    detached = port->detached;

    if (detached) {
        port->detached = 0;
        port->detached_app = 0;
        port->detached_router = 0;
        nxt_atomic_fetch_add(&app->detached_processes, -1);
    }

    /*
     * A worker holds no reference to its application (a detached one
     * aside), so the count can already be zero here.  Nothing starts unless
     * this reference is taken; see nxt_router_app_use_unless_zero().
     */

    alive = nxt_router_app_use_unless_zero(app);

#if (NXT_TESTS)
    if (nxt_router_test_app_port_close_hook != NULL) {
        nxt_router_test_app_port_close_hook(task, app);
    }
#endif

    /*
     * A detached process holds a reference to its application, so the count
     * is not zero here, and the release of that reference below is never
     * from zero.
     */
    nxt_assert(alive || !detached);

    /*
     * A replaced worker with no request waiting keeps to the interval of
     * nxt_router_app_port_replace(): while descriptors are short, "spare"
     * would otherwise bring a row of starts.  The next request starts one.
     */

    due = port->process == NULL || !port->process->replaced
          || nxt_atomic_load(&app->active_requests) > 0
          || !app->replace_timed
          || (nxt_msec_t) (task->thread->engine->timers.now
                           - app->replace_time)
             >= NXT_ROUTER_REPLACE_INTERVAL;

    start_process = alive
                    && due
                    && !task->thread->engine->shutdown
                    && nxt_router_app_can_start(app)
                    && nxt_router_app_need_start(app);

    if (start_process) {
        nxt_atomic_fetch_add(&app->pending_processes, 1);
    }

    /*
     * The last process is gone and nothing else is starting, so no live
     * worker can hold or take a request of this application.  A request in
     * ack_waiting_req is then in one of two states, and only its own engine
     * can tell which (#665):
     *
     *   - its message is still in the shared queue, or the dead worker took
     *     it out but died before its claim CAS: the router's retraction
     *     succeeds, the application never saw the request; it is parked in
     *     requeue_req and sent again once the replacement has registered
     *     (nxt_router_app_port_ready());
     *   - the dead worker claimed it: the application may have started on
     *     it, so it is not run again, and it is answered 503 now instead of
     *     at an acknowledgement deadline.
     *
     * The replacement start is held back until every engine has decided:
     * started earlier, the new worker could claim a message that the
     * router is about to retract, and the claim would be taken for the dead
     * worker's.  Meanwhile requeue_pending keeps every other start away:
     * nxt_router_app_can_start() is false while it is nonzero, whatever
     * "spare" and max_pending_processes allow.  The slot reserved in
     * pending_processes above is then the only one, and it is not started
     * until the last handler runs, so no start can fail and drain the
     * requests meanwhile.
     *
     * A process left behind by an expired start (unaccounted_processes)
     * may still register at any moment, and nxt_router_app_port_ready()
     * would let it take messages from the shared queue before the
     * handlers retract them; its takes would then be counted for the dead
     * worker.  So the sweep runs only when no such process exists;
     * otherwise the requests are answered at their acknowledgement
     * deadline, as before.  No new one can appear during the sweep: the
     * only pending slot is not started until the sweep ends.
     */

    requeue = 0;

    if (start_process
        && nxt_atomic_load(&app->processes) == 0
        && nxt_atomic_load(&app->pending_processes) == 1
        && nxt_atomic_load(&app->requeue_pending) == 0
        && nxt_atomic_load(&app->unaccounted_processes) == 0
        && !nxt_queue_is_empty(&app->ack_waiting_req))
    {
        for (link = nxt_queue_first(&app->ack_waiting_req);
             link != nxt_queue_tail(&app->ack_waiting_req);
             link = nxt_queue_next(link))
        {
            requeue++;
        }

        nxt_atomic_fetch_add(&app->requeue_pending, requeue);

        /* One reference for each handler; the last one may start. */
        nxt_router_app_use(task, app, (int) requeue);

        start_process = 0;

        /*
         * The handler owns the link's memory pool reference from here, as
         * the drain in nxt_router_app_start_failed() does.
         */

        while (!nxt_queue_is_empty(&app->ack_waiting_req)) {
            link = nxt_queue_first(&app->ack_waiting_req);

            nxt_queue_remove(link);
            link->next = NULL;

            r = nxt_container_of(link, nxt_http_request_t, app_link);

            r->requeue_work.handler = nxt_router_app_requeue_handler;
            r->requeue_work.task = r->err_work.task;
            r->requeue_work.obj = r;
            r->requeue_work.data = app;
            r->requeue_work.next = NULL;

            nxt_event_engine_post(r->engine, &r->requeue_work);
        }
    }

    rearm = 0;
    shared_port = app->shared_port;
    if (shared_port != NULL) {
        nxt_port_use(task, shared_port, 1);

        if (shared_port->queue != NULL
            && nxt_app_queue_depth(shared_port->queue) > 0)
        {
            rearm = 1;
        }
    }

    nxt_router_app_check(app);
    nxt_thread_mutex_unlock(&app->mutex);

    nxt_debug(task, "app '%V' pid %PI closed", &app->name, port->pid);

    if (!alive) {
        nxt_debug(task, "app '%V' is being freed, no process starts",
                  &app->name);
    }

    if (requeue != 0) {
        nxt_debug(task, "app '%V': %ui unacknowledged requests to check "
                  "before a new process starts", &app->name, requeue);
    }

    if (unchain) {
        nxt_port_use(task, port, -1);
    }

    if (start_process) {
        nxt_router_start_app_process(task, app);
    }

    if (shared_port != NULL) {
        if (rearm) {
            (void) nxt_port_socket_write(task, shared_port,
                                         NXT_PORT_MSG_READ_QUEUE,
                                         -1, 0, 0, NULL);
        }

        nxt_port_use(task, shared_port, -1);
    }

    /*
     * Keep the detached reference until the replacement start has taken its
     * own.  After configuration removal this can be the last reference, so
     * dropping it earlier frees app before nxt_router_start_app_process().
     * Either release can be the last one; see
     * nxt_router_app_release_posted().
     */

    if (detached) {
        nxt_router_app_release_posted(task, app);
    }

    if (alive) {
        nxt_router_app_release_posted(task, app);
    }
}


/* How soon the idle timer looks again while requests wait, in ms. */

#define NXT_ROUTER_IDLE_WAIT_RETRY  100


/*
 * A context of the process can have taken a request from the shared queue
 * before the router has its acknowledgement.  A graceful QUIT lets the
 * process finish that request first.  If no memory is available for the
 * parameter, the QUIT is sent without it, which is a normal QUIT.
 * Returns NXT_OK when the QUIT was sent or queued.
 */

static nxt_int_t
nxt_router_app_idle_quit(nxt_task_t *task, nxt_port_t *port)
{
    nxt_buf_t  *b;
    nxt_int_t  ret;

    b = nxt_buf_mem_alloc(task->thread->engine->mem_pool, 1, 0);
    if (nxt_fast_path(b != NULL)) {
        *b->mem.free++ = NXT_PORT_QUIT_GRACEFUL;
    }

    ret = nxt_port_socket_write(task, port, NXT_PORT_MSG_QUIT, -1, 0, 0, b);

    if (nxt_slow_path(ret != NXT_OK && b != NULL)) {
        nxt_work_queue_add(&task->thread->engine->fast_work_queue,
                           b->completion_handler, task, b, b->parent);
    }

    return ret;
}


/*
 * Give back the slot of a process that the idle timer stopped and that has
 * not exited.  From now on the process counts in app->port_hash_count only
 * for the requests that it runs: the acknowledgement adds one and
 * nxt_router_app_port_release() takes it back.  These requests need no other
 * process, so they must not make nxt_router_app_need_start() true.
 *
 * The ports stay registered, so a late message from the process still finds
 * them, and nxt_router_port_slot_free() tells every place that uncounts a
 * port not to count the slot a second time.  Called with app->mutex held.
 */

static void
nxt_router_app_quit_slot_free(nxt_app_t *app, nxt_port_t *port)
{
    nxt_atomic_int_t  readers;

    readers = nxt_port_hash_count_pid(&app->port_hash, port->pid);

    nxt_atomic_xchg(&port->quit_sent, NXT_PORT_QUIT_SLOT_FREE);

    nxt_atomic_fetch_add(&app->processes, -1);
    nxt_atomic_fetch_add(&app->lingering_processes, 1);
    nxt_atomic_fetch_add(&app->port_hash_count,
                         (nxt_atomic_int_t) port->active_requests - readers);
}


static void
nxt_router_app_replace_quit(nxt_task_t *task, nxt_port_t *port)
{
    if (nxt_slow_path(nxt_router_app_idle_quit(task, port) != NXT_OK)) {
        nxt_alert(task, "process %PI: the QUIT was not sent", port->pid);
    }
}


/*
 * Take a worker out of service because the router could not keep a descriptor
 * it sent.  The worker gets a graceful QUIT, so it finishes the requests it
 * has taken.  Its slot is given back at once, as the idle timer does for a
 * process that has not exited: otherwise a long request or a websocket holds
 * the slot, and with "max: 1" no other process can start.
 *
 * Runs on the router main thread.
 */

void
nxt_router_app_port_replace(nxt_task_t *task, nxt_port_t *port)
{
    nxt_app_t   *app;
    nxt_bool_t  due, start_process, rearm;
    nxt_port_t  *thread_port;

    port->process->replaced = 1;

    app = port->app;
    start_process = 0;
    rearm = 0;

    if (nxt_fast_path(app != NULL)) {
        nxt_thread_mutex_lock(&app->mutex);

        if (port->app_link.next != NULL
            && nxt_atomic_load(&port->quit_sent) == 0)
        {
            if (nxt_queue_chk_remove(&port->idle_link)) {
                nxt_atomic_fetch_add(&app->idle_processes, -1);
                nxt_router_app_spare_rebalance(task, app, port);
            }

            nxt_router_app_quit_slot_free(app, port);
            port->idle_start = task->thread->engine->timers.now;

            /*
             * While descriptors are short, the successor can lose one too.
             * So it is started at once only so often.  Requests that wait
             * with no worker left to take them start it in any case:
             * nothing else would.  Otherwise the next request or the exit
             * of the old worker starts it, as for any exited worker.
             */

            due = !app->replace_timed
                  || (nxt_msec_t) (port->idle_start - app->replace_time)
                     >= NXT_ROUTER_REPLACE_INTERVAL
                  || (nxt_atomic_load(&app->processes) == 0
                      && nxt_atomic_load(&app->pending_processes) == 0
                      && nxt_atomic_load(&app->active_requests) > 0);

            start_process = due
                            && !task->thread->engine->shutdown
                            && nxt_router_app_can_start(app)
                            && nxt_router_app_need_start(app)
                            && nxt_router_app_use_unless_zero(app);

            if (start_process) {
                nxt_atomic_fetch_add(&app->pending_processes, 1);
                app->replace_time = port->idle_start;
                app->replace_timed = 1;
            }

            /* The idle timer ends the drain. */

            if (app->adjust_idle_work.data == NULL
                && nxt_router_app_use_unless_zero(app))
            {
                app->adjust_idle_work.data = app;
                app->adjust_idle_work.next = NULL;
                rearm = 1;
            }
        }

        nxt_router_app_check(app);
        nxt_thread_mutex_unlock(&app->mutex);
    }

    nxt_log(task, NXT_LOG_NOTICE, "process %PI is asked to exit: the router "
            "could not take a descriptor from it", port->pid);

    /*
     * libunit passes a QUIT on to its other threads only when the main thread
     * reads it, and that thread may run a long request.  So each thread is
     * told: an idle one must not take another request.
     */

    if (app == NULL) {
        nxt_router_app_replace_quit(task, port);

    } else {
        nxt_process_port_each(port->process, thread_port) {

            nxt_router_app_replace_quit(task, thread_port);

        } nxt_process_port_loop;
    }

    if (rearm) {
        nxt_event_engine_post(app->engine, &app->adjust_idle_work);
    }

    if (start_process) {
        nxt_router_start_app_process(task, app);
        nxt_router_app_release_posted(task, app);
    }
}


/* Whether every context of the process has read all its messages. */

static nxt_bool_t
nxt_router_app_quit_read(nxt_port_t *main_port)
{
    nxt_port_t        *port;
    nxt_port_queue_t  *queue;

    nxt_process_port_each(main_port->process, port) {

        queue = port->queue;

        if (queue != NULL && nxt_atomic_load(&queue->nitems) != 0) {
            return 0;
        }

    } nxt_process_port_loop;

    return 1;
}


/*
 * A graceful QUIT waits for the requests of the process.  An ASGI
 * application that streams to a client that has gone, and ignores
 * http.disconnect, never ends its request.  A QUIT with no parameter ends it.
 * Each context gets its own, because the main one can have stopped already.
 * A full queue refuses it.  Then all of them are sent again after another
 * NXT_ROUTER_IDLE_QUIT_WAIT ms.
 */

static void
nxt_router_app_normal_quit(nxt_task_t *task, nxt_app_t *app,
    nxt_port_t *main_port)
{
    nxt_int_t   ret;
    nxt_bool_t  failed;
    nxt_port_t  *port;

    failed = 0;

    nxt_debug(task, "send QUIT with no parameter to idle process %PI",
              main_port->pid);

    nxt_process_port_each(main_port->process, port) {

        ret = nxt_port_socket_write(task, port, NXT_PORT_MSG_QUIT,
                                    -1, 0, 0, NULL);
        if (nxt_slow_path(ret != NXT_OK)) {
            failed = 1;
        }

    } nxt_process_port_loop;

    if (nxt_slow_path(failed)) {
        nxt_thread_mutex_lock(&app->mutex);

        main_port->idle_start = task->thread->engine->timers.now;
        nxt_atomic_xchg(&main_port->quit_sent, NXT_PORT_QUIT_LAST_WAIT);

        nxt_thread_mutex_unlock(&app->mutex);
    }
}


/*
 * A process that the idle timer stopped normally exits soon, and
 * nxt_router_app_port_close() gives its slot back at REMOVE_PID.  For one
 * that does not, the slot is given back here:
 *
 *   - NXT_ROUTER_IDLE_QUIT_WAIT ms after the QUIT, or after the end of its
 *     last work if that came later (nxt_router_app_port_idle() moves
 *     idle_start);
 *   - already after NXT_ROUTER_IDLE_REQ_WAIT ms while requests wait, also if
 *     the process still works: it takes no more requests, and a WebSocket
 *     can keep it for hours;
 *   - at once while requests wait, if the process has no work and has read
 *     the QUIT: it takes no request any more and only has to exit, which
 *     can take long.  The timer looks every NXT_ROUTER_IDLE_WAIT_RETRY ms
 *     for that while a process without work keeps its slot, which is at
 *     most NXT_ROUTER_IDLE_QUIT_WAIT ms.
 *
 * Then a process that has no work gets a QUIT with no parameter.  A request
 * that the router gave up on (detached_router) is no work here: it may never
 * end.  A context that has not read the graceful QUIT can still take a
 * request, so unread messages start the wait again.  Thus a request that was
 * taken before the graceful QUIT was read has its acknowledgement by now.
 *
 * But a context that has stopped never reads what is sent to it later: a
 * SHM_ACK for all contexts, or a CHANGE_FILE.  So the wait starts again only
 * NXT_PORT_QUIT_LAST_WAIT - NXT_PORT_QUIT_SLOT_FREE times, at most once in
 * NXT_ROUTER_IDLE_QUIT_LOOK ms.
 *
 * Called with app->mutex held.  Answers in how many ms to look again
 * (0: never), whether a slot was given back, and the process to send the
 * QUIT to.
 */

static nxt_msec_int_t
nxt_router_app_quit_expire(nxt_task_t *task, nxt_app_t *app,
    nxt_msec_t threshold, nxt_bool_t *freed, nxt_port_t **quit_port)
{
    int                wait;
    nxt_bool_t         requests_wait, nowork, expired;
    nxt_port_t         *port;
    nxt_msec_t         now;
    nxt_msec_int_t     next, waited;
    nxt_atomic_uint_t  state;

    next = 0;
    *quit_port = NULL;

    requests_wait = nxt_router_app_requests_wait(app);

    nxt_queue_each(port, &app->ports, nxt_port_t, app_link) {

        state = nxt_atomic_load(&port->quit_sent);

        if (state == 0 || state == NXT_PORT_QUIT_NORMAL_SENT) {
            continue;
        }

        if (next == 0) {
            next = NXT_ROUTER_IDLE_QUIT_LOOK;
        }

        nowork = port->active_requests == 0
                 && port->active_websockets == 0
                 && port->detached_app == 0;

        waited = nxt_msec_diff(threshold, port->idle_start);

        expired = nowork && waited >= NXT_ROUTER_IDLE_QUIT_WAIT;

        if (state >= NXT_PORT_QUIT_SLOT_FREE) {

            if (state < NXT_PORT_QUIT_LAST_WAIT
                && !nxt_router_app_quit_read(port))
            {
                now = task->thread->engine->timers.now;

                if (nxt_msec_diff(now, port->idle_start)
                    >= NXT_ROUTER_IDLE_QUIT_LOOK)
                {
                    port->idle_start = now;
                    nxt_atomic_xchg(&port->quit_sent, state + 1);
                }

            } else if (expired && *quit_port == NULL) {
                nxt_atomic_xchg(&port->quit_sent, NXT_PORT_QUIT_NORMAL_SENT);
                *quit_port = port;
            }

            continue;
        }

        expired = expired && port->detached == 0;

        wait = expired ? NXT_ROUTER_IDLE_QUIT_WAIT : NXT_ROUTER_IDLE_REQ_WAIT;

        if (expired || (requests_wait && waited >= wait)) {
            nxt_log(task, NXT_LOG_WARN, "app '%V' process %PI has not exited "
                    "%d ms after an idle QUIT%s; its slot is given back",
                    &app->name, port->pid, wait,
                    expired ? " and its last work" : ", and requests wait");

            nxt_router_app_quit_slot_free(app, port);
            *freed = 1;

            if (!nxt_router_app_quit_read(port)) {
                port->idle_start = task->thread->engine->timers.now;
            }

        } else if (requests_wait
                   && nowork
                   && port->detached == 0
                   && nxt_router_app_quit_read(port))
        {
            nxt_log(task, NXT_LOG_INFO, "app '%V' process %PI has not exited "
                    "yet after an idle QUIT, and requests wait; its slot is "
                    "given back", &app->name, port->pid);

            nxt_router_app_quit_slot_free(app, port);
            *freed = 1;

        } else if (nowork && port->detached == 0) {
            /* A request that comes while the process exits must not wait. */
            next = NXT_ROUTER_IDLE_WAIT_RETRY;
        }

    } nxt_queue_loop;

    return next;
}


void
nxt_router_adjust_idle_timer(nxt_task_t *task, void *obj, void *data)
{
    nxt_app_t           *app;
    nxt_int_t           ret;
    nxt_bool_t          queued, start_process, requests_wait, freed;
    nxt_port_t          *port, *quit_port;
    nxt_msec_t          threshold;
    nxt_msec_int_t      waited, delay, quit_delay;
    nxt_queue_link_t    *lnk;
    nxt_event_engine_t  *engine;

    app = obj;
    queued = (data == app);

    nxt_debug(task, "nxt_router_adjust_idle_timer: app \"%V\", queued %b",
              &app->name, queued);

    engine = task->thread->engine;

    nxt_assert(app->engine == engine);

    threshold = engine->timers.now + app->joint->idle_timer.bias;
    delay = 0;
    freed = 0;

    nxt_thread_mutex_lock(&app->mutex);

    if (queued) {
        app->adjust_idle_work.data = NULL;
    }

    nxt_debug(task, "app '%V' idle_processes %uA, spare_processes %d",
              &app->name,
              nxt_atomic_load(&app->idle_processes), (int) app->spare_processes);

    while (nxt_atomic_load(&app->idle_processes) > app->spare_processes) {

        nxt_assert(!nxt_queue_is_empty(&app->idle_ports));

        lnk = nxt_queue_first(&app->idle_ports);
        port = nxt_queue_link_data(lnk, nxt_port_t, idle_link);

        /*
         * A worker running detached work must never be reachable from here.
         * nxt_router_app_port_idle() refuses to insert such a port and
         * nxt_router_app_port_busy() takes one that is already here back
         * out, both under this same mutex.
         */

        nxt_assert(port->detached == 0);

        if (nxt_slow_path(port->detached != 0)) {
            /*
             * A release build.  A bare continue selects the same link again
             * and spins with app->mutex held.  Take the port out of the idle
             * queue only: the worker is alive, so it keeps ->app, stays in
             * app->processes and gets no QUIT.  nxt_router_app_port_idle()
             * inserts it again when the detached work ends.
             */

            nxt_queue_remove(lnk);
            lnk->next = NULL;
            nxt_atomic_fetch_add(&app->idle_processes, -1);
            continue;
        }

        /*
         * The times wrap every 49 days: only a difference is compared.  It
         * is negative if ->idle_start is from an engine whose clock is ahead.
         */

        waited = nxt_msec_diff(threshold, port->idle_start);
        delay = app->idle_timeout - nxt_max(waited, 0);

        nxt_debug(task, "app '%V' pid %PI, start %M, threshold %M, delay %d",
                  &app->name, port->pid, port->idle_start, threshold,
                  (int) delay);

        if (delay > 0) {
            break;
        }

        requests_wait = nxt_router_app_requests_wait(app);

        if (requests_wait && delay + NXT_ROUTER_IDLE_REQ_WAIT > 0) {
            /*
             * The process may be the one a waiting request is for.  Keep
             * it, and look again shortly: the requests either reach a
             * process, which takes the port out of the idle queue, or are
             * answered.
             */

            nxt_debug(task, "app '%V' requests wait, keep idle port %PI:%d",
                      &app->name, port->pid, port->id);

            delay = NXT_ROUTER_IDLE_WAIT_RETRY;
            break;
        }

        nxt_queue_remove(lnk);
        lnk->next = NULL;

        nxt_debug(task, "app '%V' move port %PI:%d out of idle_ports (timeout)",
                  &app->name, port->pid, port->id);

        /*
         * The process stays registered until REMOVE_PID: the port stays in
         * app->ports and in app->port_hash, and keeps ->app and its slot in
         * app->processes.  So a late acknowledgement from the process finds
         * its port, and nxt_router_app_port_close() gives the slot back and
         * starts a replacement for requests that are still in the queue.
         *
         * ->quit_sent is set before the mutex is released.  From then on,
         * nxt_router_app_port_idle() does not put the port back in an idle
         * queue.  Thus, a release from another context of the process
         * cannot make the timer stop the process a second time.
         */

        (void) nxt_atomic_cmp_set(&port->quit_sent, 0, 1);

        /* The time of the QUIT now: see nxt_router_app_quit_expire(). */
        port->idle_start = engine->timers.now;

        nxt_atomic_fetch_add(&app->idle_processes, -1);

        nxt_router_app_check(app);
        nxt_thread_mutex_unlock(&app->mutex);

        nxt_debug(task, "app '%V' send QUIT to idle port %PI",
                  &app->name, port->pid);

        ret = nxt_router_app_idle_quit(task, port);

        nxt_thread_mutex_lock(&app->mutex);

        if (nxt_slow_path(ret != NXT_OK)) {
            /*
             * The QUIT was not sent: the queue of the port is full, or no
             * memory is available.  The process continues to read the
             * shared queue.  Clear ->quit_sent and put the port back in an
             * idle queue, if it is still idle.  The idle timeout of the
             * port then starts again, so the next QUIT comes no sooner.
             */

            nxt_alert(task, "app '%V' could not send QUIT to idle process "
                      "%PI", &app->name, port->pid);

            (void) nxt_atomic_cmp_set(&port->quit_sent, 1, 0);

            if (nxt_router_app_port_idle(task, app, port)) {
                app->adjust_idle_work.data = NULL;
            }

            delay = 1000;
            break;
        }

        if (requests_wait) {
            /*
             * The process does not read the shared queue: it still runs a
             * script whose client has gone, for example.  It reads the QUIT
             * only after that, so the requests need another process now.
             */

            nxt_log(task, NXT_LOG_WARN, "app '%V' idle process %PI does not "
                    "take the requests that wait; its slot is given back",
                    &app->name, port->pid);

            nxt_router_app_quit_slot_free(app, port);
            freed = 1;
        }
    }

    quit_delay = nxt_router_app_quit_expire(task, app, threshold, &freed,
                                            &quit_port);

    if (quit_delay != 0 && (delay <= 0 || quit_delay < delay)) {
        delay = quit_delay;
    }

    /*
     * The idle timer holds no reference to the application, and a start
     * takes one: so the start needs one taken here, as in
     * nxt_router_app_port_close().
     */

    start_process = freed
                    && !engine->shutdown
                    && nxt_router_app_can_start(app)
                    && nxt_router_app_need_start(app)
                    && nxt_router_app_use_unless_zero(app);

    if (start_process) {
        nxt_atomic_fetch_add(&app->pending_processes, 1);
    }

    nxt_router_app_check(app);
    nxt_thread_mutex_unlock(&app->mutex);

    if (quit_port != NULL) {
        nxt_router_app_normal_quit(task, app, quit_port);
    }

    if (start_process) {
        nxt_router_start_app_process(task, app);
        nxt_router_app_release_posted(task, app);
    }

    if (delay > 0) {
        nxt_timer_add(engine, &app->joint->idle_timer, delay);

    } else {
        nxt_timer_disable(engine, &app->joint->idle_timer);
    }

    if (queued) {
        nxt_router_app_use(task, app, -1);
    }
}


void
nxt_router_app_idle_timeout(nxt_task_t *task, void *obj, void *data)
{
    nxt_timer_t      *timer;
    nxt_app_joint_t  *app_joint;

    timer = obj;
    app_joint = nxt_container_of(timer, nxt_app_joint_t, idle_timer);

    if (nxt_fast_path(app_joint->app != NULL)) {
        nxt_router_adjust_idle_timer(task, app_joint->app, NULL);
    }
}


#if (NXT_TESTS)

/* For src/test/nxt_router_idle_quit_test.c. */

void
nxt_router_test_adjust_idle_timer(nxt_task_t *task, nxt_app_t *app)
{
    nxt_router_adjust_idle_timer(task, app, NULL);
}

#endif


static void
nxt_router_app_joint_release_handler(nxt_task_t *task, void *obj, void *data)
{
    nxt_timer_t      *timer;
    nxt_app_joint_t  *app_joint;

    timer = obj;
    app_joint = nxt_container_of(timer, nxt_app_joint_t, idle_timer);

    nxt_router_app_joint_use(task, app_joint, -1);
}


void
nxt_router_free_app(nxt_task_t *task, void *obj, void *data)
{
    nxt_app_t        *app;
    nxt_port_t       *port, *proto_port;
    nxt_app_joint_t  *app_joint;

    app_joint = obj;
    app = app_joint->app;

    for ( ;; ) {
        port = nxt_router_app_get_port_for_quit(task, app);
        if (port == NULL) {
            break;
        }

        nxt_port_use(task, port, -1);
    }

    nxt_thread_mutex_lock(&app->mutex);

    for ( ;; ) {
        port = nxt_port_hash_retrieve(&app->port_hash);
        if (port == NULL) {
            break;
        }

        /* The idle timer may have given the slot back already. */

        if (!nxt_router_port_slot_free(port)) {
            nxt_atomic_fetch_add(&app->port_hash_count, -1);
        }

        port->app = NULL;

        nxt_port_close(task, port);

        /*
         * A context port: rt->ports holds its only reference.  The main port
         * is in app->ports, and it stays in rt->ports until REMOVE_PID.
         */

        nxt_runtime_port_remove(task, port);
    }

    proto_port = app->proto_port;

    if (proto_port != NULL) {
        nxt_debug(task, "send QUIT to prototype '%V' pid %PI", &app->name,
                  proto_port->pid);

        app->proto_port = NULL;
        proto_port->app = NULL;
    }

    nxt_thread_mutex_unlock(&app->mutex);

    if (proto_port != NULL) {
        /* Not closed here, as in nxt_router_app_restart_handler(). */
        if (nxt_slow_path(nxt_port_socket_write(task, proto_port,
                                                NXT_PORT_MSG_QUIT,
                                                -1, 0, 0, NULL)
                          != NXT_OK))
        {
            nxt_port_close(task, proto_port);
        }

        nxt_port_use(task, proto_port, -1);
    }

    nxt_assert(app->proto_port == NULL);
    nxt_assert(nxt_atomic_load(&app->processes) == 0);
    nxt_assert(nxt_atomic_load(&app->detached_processes) == 0);
    nxt_assert(nxt_atomic_load(&app->active_requests) == 0);
    nxt_assert(nxt_atomic_load(&app->port_hash_count) == 0);
    nxt_assert(nxt_atomic_load(&app->idle_processes) == 0);
    nxt_assert(nxt_queue_is_empty(&app->ports));
    nxt_assert(nxt_queue_is_empty(&app->spare_ports));
    nxt_assert(nxt_queue_is_empty(&app->idle_ports));

    nxt_port_mmaps_destroy(&app->outgoing, 1);

    nxt_thread_mutex_destroy(&app->outgoing.mutex);

    if (app->shared_port != NULL) {
        app->shared_port->app = NULL;
        nxt_port_close(task, app->shared_port);
        nxt_port_use(task, app->shared_port, -1);

        app->shared_port = NULL;
    }

    nxt_thread_mutex_destroy(&app->mutex);
    nxt_mp_destroy(app->mem_pool);

    app_joint->app = NULL;

    if (nxt_timer_delete(task->thread->engine, &app_joint->idle_timer)) {
        app_joint->idle_timer.handler = nxt_router_app_joint_release_handler;
        nxt_timer_add(task->thread->engine, &app_joint->idle_timer, 0);

    } else {
        nxt_router_app_joint_use(task, app_joint, -1);
    }
}


#if (NXT_TESTS)

/* For src/test/nxt_port_release_test.c. */

void
nxt_router_test_free_app(nxt_task_t *task, nxt_app_joint_t *app_joint)
{
    nxt_router_free_app(task, app_joint, NULL);
}

#endif


/*
 * Called with app->mutex held for a request that waits for a process.
 * Reserves a start in pending_processes when one is needed and tells
 * whether one will be started.
 *
 * "unanswerable" is set when nothing is running, nothing is starting, and
 * nothing may be started: every "processes" slot is held by a process an
 * expired start left behind (nxt_router_app_start_expired()).  Only a start
 * can take a request back out of ack_waiting_req, so a request parked then
 * would stay there until it timed out; the caller answers it at once.
 *
 * Reachable only through unaccounted_processes: with no process and none
 * pending, nxt_router_app_can_start() is otherwise false only for
 * "processes": {"max": 0}, which the configuration rejects.
 */

nxt_bool_t
nxt_router_app_start_reserve(nxt_app_t *app, nxt_bool_t *unanswerable)
{
    nxt_bool_t  start_process;

    start_process = nxt_router_app_can_start(app)
                    && nxt_router_app_need_start(app);

    if (start_process) {
        nxt_atomic_fetch_add(&app->pending_processes, 1);
    }

    *unanswerable = (!start_process
                     && nxt_atomic_load(&app->processes) == 0
                     && nxt_atomic_load(&app->pending_processes) == 0);

    return start_process;
}


/*
 * An application says it answered a request and kept running, or that such
 * work has finished.  PHP's fastcgi_finish_request() is the case this
 * exists for: libunit reports the request done while the script runs on, so
 * without this the router counts the worker idle, hands its slot back to
 * "processes": {"max"}, and reaps a process that is still executing.
 *
 * Runs on the router's main thread, because the message arrives on the
 * router's own port; see nxt_router_detached_handler().  The port is
 * identified by pid alone: the accounting hangs off the application's main
 * port, the one with id 0, and a worker has exactly one however many
 * contexts it runs.  A lookup by pid also ignores a late edge once
 * REMOVE_PID has removed the main port from the runtime.
 *
 * The application's edges are counted, not latched.  Several contexts of one
 * worker can run detached work at once and the edge names none of them, so
 * the port leaves the idle economy on the first start and rejoins it on the
 * last finish, once the router has no abandoned request of its own left
 * either.  app->detached_processes counts processes, so it moves on those two
 * transitions only.  A finish with nothing to match -- a worker whose death
 * has already settled the count, or a forged one -- changes nothing.
 */

void
nxt_router_detached_apply(nxt_task_t *task, nxt_pid_t pid, uint8_t state)
{
    int                drop;
    nxt_app_t          *app;
    nxt_port_t         *port;
    nxt_bool_t         changed, start_process, adjust_idle_timer;
    const char         *alert;
    nxt_runtime_t      *rt;

    rt = task->thread->runtime;

    nxt_assert(task->thread->engine == rt->main_engine);

    port = nxt_runtime_port_find(rt, pid, 0);

    if (nxt_slow_path(port == NULL)) {
        nxt_debug(task, "detached_handler: %PI has no main port", pid);
        return;
    }

    app = port->app;

    if (nxt_slow_path(app == NULL)) {
        nxt_debug(task, "detached_handler: port %PI:%d has no application",
                  pid, port->id);
        return;
    }

    /*
     * A reference, taken only if the application still has one.  The
     * count reaching zero is what posts nxt_router_free_app() to this
     * thread, and the last drop can happen on a worker engine while this
     * edge is already on its way here: the request that held the
     * application is released there, and a reconfiguration has already
     * taken the configuration's reference.  A plain increment would
     * resurrect an application whose free is queued behind this handler,
     * and the start it may post below would then lock a mutex in freed
     * memory.  Zero is treated exactly like no application at all; the
     * free that is coming clears ->app and QUITs the worker.
     */

    if (!nxt_router_app_use_unless_zero(app)) {
        nxt_debug(task, "detached_handler: app '%V' is being freed",
                  &app->name);
        return;
    }

    nxt_debug(task, "app '%V' port %PI:%d detached state %d",
              &app->name, port->pid, port->id, (int) state);

    alert = NULL;
    changed = 0;
    start_process = 0;
    adjust_idle_timer = 0;

    nxt_thread_mutex_lock(&app->mutex);

    if (state == NXT_PORT_DETACHED_START) {

        /*
         * A reason of the application's own, counted beside the router's
         * count of requests it gave up on: neither may settle the other.
         *
         * Saturate rather than wrap.  The count is bounded by the contexts
         * of one worker, so the maximum is out of reach for a sound sender;
         * a wrap would read as "no detached work" and hand a running worker
         * back to the reaper.
         */

        if (nxt_slow_path(port->detached_app == UINT32_MAX)) {
            alert = "sent a detached start at the maximum count";

        } else {
            port->detached_app++;

            if (port->detached == 0) {
                port->detached = 1;
                nxt_atomic_fetch_add(&app->detached_processes, 1);
                changed = 1;

                /*
                 * The worker may already have been parked as idle.  libunit
                 * sends the start edge before the last response message, but
                 * that only orders the two on the wire: the response is
                 * answered by the engine that owns the request, this by the
                 * main thread, and a request that was failed rather than
                 * answered -- a "limits": {"timeout"} expiry, an error --
                 * runs nxt_router_app_port_release() with no start edge in
                 * sight at all, so the port can have been sitting in
                 * idle_ports for as long as the application chose to keep
                 * running.
                 *
                 * Unwind it here, exactly as an acknowledgement does.
                 * Leaving it in place would be worse than not having this
                 * message: the reaper would QUIT a worker that is still
                 * executing.  If the idle timer has already sent QUIT,
                 * the port stays out of both idle queues until it closes.
                 */

                start_process = nxt_router_app_port_busy(task, app, port,
                                                         "detached");
            }

            /*
             * One more reader of this process is busy now, and a request may
             * wait for it.  nxt_router_app_port_busy() looks only when it
             * takes the port out of an idle queue, and nothing else looks
             * again.
             */

            if (!start_process
                && nxt_router_app_can_start(app)
                && nxt_router_app_need_start(app))
            {
                nxt_atomic_fetch_add(&app->pending_processes, 1);
                start_process = 1;
            }
        }

    } else if (nxt_slow_path(port->detached_app == 0)) {

        /*
         * An unmatched finish: a worker whose death has already settled the
         * count, one otherwise out of step with the router, or a forged
         * edge.  Leave the count at zero and touch neither
         * app->detached_processes nor the reference.
         */

        alert = "sent an unmatched detached finish";

    } else if (--port->detached_app == 0) {

        /*
         * The port leaves the detached state only when no reason is left:
         * nothing here while a request the router gave up on is still
         * running, and nothing for that request's answer while the
         * application's own work is.
         */
        if (port->detached_router == 0 && port->detached != 0) {
            port->detached = 0;
            nxt_atomic_fetch_add(&app->detached_processes, -1);
            changed = 1;

            /*
             * Only now may this worker rejoin the idle economy.  Its last
             * response went out long ago, so nothing else will run this
             * transition for it.
             */

            adjust_idle_timer = nxt_router_app_port_idle(task, app, port);
        }
    }

    nxt_router_app_check(app);
    nxt_thread_mutex_unlock(&app->mutex);

    /*
     * The application can send a refused edge in a loop, so it is an alert
     * once per port and debug output after that.
     */

    if (nxt_slow_path(alert != NULL)) {
        if (port->detached_alerted == 0) {
            port->detached_alerted = 1;
            nxt_alert(task, "detached_handler: %PI %s", pid, alert);

        } else {
            nxt_debug(task, "detached_handler: %PI %s", pid, alert);
        }
    }

    if (adjust_idle_timer) {
        nxt_router_app_use(task, app, 1);
        nxt_event_engine_post(app->engine, &app->adjust_idle_work);
    }

    /*
     * Holding the reference taken above: without it this caller, like
     * nxt_router_app_port_close(), would reach nxt_router_start_app_process()
     * with no reference of its own.
     */

    if (start_process) {
        nxt_router_start_app_process(task, app);
    }

    /*
     * A start edge that changed the state keeps the reference taken above:
     * it is what keeps this worker's application alive for as long as the
     * work runs.  A detached worker holds no request, and a request is what
     * otherwise holds the application -- by the time the work starts
     * nxt_request_rpc_data_unlink() has already dropped its reference, so a
     * configuration reload could free the application out from under a
     * process still executing.  The finish edge that changed the state
     * returns it, and an edge that changed nothing returns only its own.
     * One reference per process, then, not per counted edge: the inner
     * starts and finishes take one and give it straight back, and a start
     * that found the router's own mark already set leaves that reference to
     * nxt_router_app_abandoned_settle().
     */

    drop = 1;

    if (changed) {
        drop = (state == NXT_PORT_DETACHED_START) ? 0 : 2;
    }

    if (drop != 0) {
        nxt_router_app_use(task, app, -drop);
    }
}


nxt_int_t
nxt_router_app_queue_init(nxt_task_t *task, nxt_port_t *port)
{
    void       *mem;
    nxt_int_t  fd;

    fd = nxt_shm_open(task, sizeof(nxt_app_queue_t));
    if (nxt_slow_path(fd == -1)) {
        return NXT_ERROR;
    }

    mem = nxt_mem_mmap(NULL, sizeof(nxt_app_queue_t),
                       PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (nxt_slow_path(mem == MAP_FAILED)) {
        nxt_fd_close(fd);

        return NXT_ERROR;
    }

    nxt_app_queue_init(mem);

    port->queue_fd = fd;
    port->queue = mem;

    return NXT_OK;
}


static void
nxt_router_app_old_port_handler(nxt_task_t *task, void *obj, void *data)
{
    nxt_port_use(task, obj, -1);
}


void
nxt_router_app_restart_handler(nxt_task_t *task, nxt_port_recv_msg_t *msg)
{
    nxt_app_t            *app;
    nxt_int_t            ret;
    nxt_str_t            app_name;
    nxt_port_t           *reply_port, *shared_port, *old_shared_port;
    nxt_port_t           *proto_port;
    nxt_port_msg_type_t  reply;

    reply_port = nxt_runtime_port_find(task->thread->runtime,
                                       msg->port_msg.pid,
                                       msg->port_msg.reply_port);
    if (nxt_slow_path(reply_port == NULL)) {
        nxt_alert(task, "app_restart_handler: reply port not found");
        return;
    }

    app_name.length = nxt_buf_mem_used_size(&msg->buf->mem);
    app_name.start = msg->buf->mem.pos;

    nxt_debug(task, "app_restart_handler: %V", &app_name);

    app = nxt_router_app_find(&nxt_router->apps, &app_name);

    if (nxt_fast_path(app != NULL)) {
        shared_port = nxt_port_new(task, NXT_SHARED_PORT_ID, nxt_pid,
                                   NXT_PROCESS_APP);
        if (nxt_slow_path(shared_port == NULL)) {
            goto fail;
        }

        ret = nxt_port_socket_init(task, shared_port, 0);
        if (nxt_slow_path(ret != NXT_OK)) {
            nxt_port_use(task, shared_port, -1);
            goto fail;
        }

        ret = nxt_router_app_queue_init(task, shared_port);
        if (nxt_slow_path(ret != NXT_OK)) {
            nxt_port_write_close(shared_port);
            nxt_port_read_close(shared_port);
            nxt_port_use(task, shared_port, -1);
            goto fail;
        }

        nxt_port_write_enable(task, shared_port);

        nxt_thread_mutex_lock(&app->mutex);

        proto_port = app->proto_port;

        if (proto_port != NULL) {
            nxt_debug(task, "send QUIT to prototype '%V' pid %PI", &app->name,
                      proto_port->pid);

            app->proto_port = NULL;
            proto_port->app = NULL;
        }

        app->generation++;

        shared_port->app = app;

        old_shared_port = app->shared_port;
        old_shared_port->app = NULL;

        app->shared_port = shared_port;

        /* No new process reads the old queue: send its requests again. */

        nxt_queue_add(&app->requeue_req, &app->ack_waiting_req);
        nxt_queue_init(&app->ack_waiting_req);

        nxt_thread_mutex_unlock(&app->mutex);

        nxt_router_app_resend_post(task, app);

        /*
         * Requests use the old port and its queue until they leave it, so
         * nxt_port_release() closes the port.  A doorbell that waits for a
         * full socket also holds the port.  With the read end closed here,
         * the socket fails when the last old process exits, which drops the
         * doorbell.  ->quit_sent makes that failure an info record.
         */

        nxt_fd_close(old_shared_port->pair[0]);
        old_shared_port->pair[0] = -1;

        (void) nxt_atomic_cmp_set(&old_shared_port->quit_sent, 0, 1);

        /* The poll can have queued a write callback of the port already. */

        nxt_work_queue_add(&task->thread->engine->fast_work_queue,
                           nxt_router_app_old_port_handler, task,
                           old_shared_port, NULL);

        if (proto_port != NULL) {
            /*
             * The QUIT can wait on the port, and a close would drop it.  The
             * port is closed when REMOVE_PID of the prototype comes.
             */
            if (nxt_slow_path(nxt_port_socket_write(task, proto_port,
                                                    NXT_PORT_MSG_QUIT,
                                                    -1, 0, 0, NULL)
                              != NXT_OK))
            {
                nxt_port_close(task, proto_port);
            }

            nxt_port_use(task, proto_port, -1);
        }

        reply = NXT_PORT_MSG_RPC_READY_LAST;

    } else {

fail:

        reply = NXT_PORT_MSG_RPC_ERROR;
    }

    nxt_port_socket_write(task, reply_port, reply, -1, msg->port_msg.stream,
                          0, NULL);
}


#if (NXT_TESTS)

void
nxt_router_test_app_restart(nxt_task_t *task, nxt_port_recv_msg_t *msg)
{
    nxt_router_app_restart_handler(task, msg);
}

#endif
