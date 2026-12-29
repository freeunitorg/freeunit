
/*
 * Copyright (C) Igor Sysoev
 * Copyright (C) Valentin V. Bartenev
 * Copyright (C) NGINX, Inc.
 */

/*
 * The messages of the main port of the router: who may send each of them,
 * and the handlers of the ones that are about ports, processes and shared
 * memory.  The handlers that change an application or the configuration are
 * in nxt_router_app.c and nxt_router.c.
 */

#include <nxt_router_int.h>
#include <nxt_port_memory_int.h>
#include <nxt_port_queue.h>
#include <nxt_span.h>


/* Milliseconds to wait before an answer to an application is sent again. */
#define NXT_ROUTER_REPLY_RETRY_MIN  5
#define NXT_ROUTER_REPLY_RETRY_MAX  1000

/* The answers that can wait for one process; libunit needs far fewer. */
#define NXT_ROUTER_REPLY_MAX        1024


typedef struct nxt_router_reply_s  nxt_router_reply_t;

struct nxt_router_reply_s {
    nxt_uint_t          type;
    nxt_pid_t           pid;
    nxt_port_id_t       reply_port;
    uint32_t            stream;
    nxt_pid_t           port_pid;  /* GET_PORT only. */
    uint32_t            id;        /* Segment or port. */
    nxt_bool_t          refusal;   /* Say so if the port is gone. */
    nxt_router_reply_t  *next;
};


/*
 * A REMOVE_PID of an application process that waits until every worker
 * engine has read its port, see nxt_router_remove_pid_handler().
 */

typedef struct {
    nxt_work_t                work;
    nxt_atomic_t              pending;
    nxt_port_t                *port;
    nxt_event_engine_t        *engine;
    nxt_pid_t                 pid;
} nxt_router_remove_pid_t;


static nxt_int_t nxt_router_port_queue_map(nxt_task_t *task, nxt_port_t *port,
    nxt_fd_t fd);
static nxt_bool_t nxt_router_msg_from(nxt_task_t *task,
    nxt_port_recv_msg_t *msg, nxt_process_type_t type);
static nxt_bool_t nxt_router_pid_is(nxt_task_t *task, nxt_pid_t pid,
    nxt_process_type_t type);
static nxt_bool_t nxt_router_msg_from_self(nxt_task_t *task,
    nxt_port_recv_msg_t *msg);
static nxt_bool_t nxt_router_msg_sender_ok(nxt_task_t *task,
    nxt_port_recv_msg_t *msg);
static void nxt_router_msg_sender_refuse(nxt_task_t *task,
    nxt_port_recv_msg_t *msg, const char *reason);
static const char *nxt_router_new_port_check(nxt_task_t *task,
    nxt_port_recv_msg_t *msg);
static const char *nxt_router_get_port_check(nxt_task_t *task,
    nxt_port_recv_msg_t *msg);
static const char *nxt_router_get_mmap_check(nxt_task_t *task,
    nxt_port_recv_msg_t *msg);
static nxt_int_t nxt_router_send_mmap(nxt_task_t *task, nxt_port_t *port,
    const nxt_router_reply_t *reply);
static void nxt_router_reply(nxt_task_t *task, const nxt_router_reply_t *reply);
static nxt_int_t nxt_router_reply_send(nxt_task_t *task,
    const nxt_router_reply_t *reply);
static void nxt_router_reply_later(nxt_task_t *task,
    const nxt_router_reply_t *reply);
static void nxt_router_reply_retry(nxt_task_t *task, void *obj, void *data);
static void nxt_router_gate_handler(nxt_task_t *task,
    nxt_port_recv_msg_t *msg);
static nxt_int_t nxt_router_remove_pid_msg(nxt_port_recv_msg_t *msg,
    nxt_pid_t *pid);
static void nxt_router_remove_pid_handler(nxt_task_t *task,
    nxt_port_recv_msg_t *msg);
static void nxt_router_remove_pid(nxt_task_t *task, nxt_port_t *port,
    nxt_pid_t pid);
static void nxt_router_remove_pid_release(nxt_task_t *task,
    nxt_router_remove_pid_t *rp);
static void nxt_router_remove_pid_finish(nxt_task_t *task, void *obj,
    void *data);
static void nxt_router_detached_handler(nxt_task_t *task,
    nxt_port_recv_msg_t *msg);
static nxt_int_t nxt_router_get_port_refuse(nxt_task_t *task,
    nxt_port_t *reply_port, const nxt_router_reply_t *reply);
static void nxt_router_get_port_handler(nxt_task_t *task,
    nxt_port_recv_msg_t *msg);
static void nxt_router_get_mmap_handler(nxt_task_t *task,
    nxt_port_recv_msg_t *msg);

/* The answers that wait, see nxt_router_reply_later(). */
static nxt_router_reply_t  *nxt_router_replies;
static nxt_timer_t         nxt_router_reply_timer;
static nxt_msec_t          nxt_router_reply_delay;


/*
 * Each application process has the write end of the main port of the
 * router, and the sender sets the message type.  Thus the router accepts
 * a message on this port only from its normal sender.  This table lists
 * the gated types.  nxt_router_process_port_handlers points each of them
 * to nxt_router_gate_handler().  That handler checks the sender of the
 * row, then runs the check of the row if there is one, and then runs the
 * handler of the row.  To gate one more type, add its row here and point
 * its slot to nxt_router_gate_handler().
 *
 * The main port of the router has no shared memory queue.  Thus each
 * message comes through the socket, and the kernel gives the pid of the
 * sender (SCM_CREDENTIALS).  Without SCM_CREDENTIALS, the pid comes from
 * the message header, which the sender sets.
 *
 * The sender checks read rt->port_by_type[].  NEW_PORT sets that slot, so
 * NEW_PORT is gated too: only main can announce a port that is not an
 * application port.
 *
 * The ports of the router engines are not gated.  Their messages can come
 * through the shared memory queue, which carries no pid.
 */

typedef enum {
    NXT_ROUTER_SENDER_NONE = 0,
    NXT_ROUTER_SENDER_MAIN,
    NXT_ROUTER_SENDER_CONTROLLER,
    NXT_ROUTER_SENDER_MAIN_OR_PROTO,
    /* Main, the controller or a registered prototype. */
    NXT_ROUTER_SENDER_NOT_APP,
    /* A registered application process that names itself in the header. */
    NXT_ROUTER_SENDER_SELF,
    /* Any sender.  The check of the row decides. */
    NXT_ROUTER_SENDER_ANY,
} nxt_router_sender_t;


/* Returns NULL to accept the message, or the reason to refuse it. */

typedef const char *(*nxt_router_gate_check_t)(nxt_task_t *task,
    nxt_port_recv_msg_t *msg);


typedef struct {
    nxt_router_sender_t      sender;
    nxt_router_gate_check_t  check;
    nxt_port_handler_t       handler;
} nxt_router_gate_t;


static const nxt_router_gate_t  nxt_router_gates[NXT_PORT_MSG_MAX] = {
    [_NXT_PORT_MSG_QUIT] =
        { NXT_ROUTER_SENDER_MAIN, NULL, nxt_signal_quit_handler },
    [_NXT_PORT_MSG_CHANGE_FILE] =
        { NXT_ROUTER_SENDER_MAIN, NULL, nxt_port_change_log_file_handler },
    [_NXT_PORT_MSG_ACCESS_LOG] =
        { NXT_ROUTER_SENDER_MAIN, NULL, nxt_router_access_log_reopen_handler },
    [_NXT_PORT_MSG_REMOVE_PID] =
        { NXT_ROUTER_SENDER_MAIN_OR_PROTO, NULL,
          nxt_router_remove_pid_handler },
    [_NXT_PORT_MSG_DATA] =
        { NXT_ROUTER_SENDER_CONTROLLER, NULL, nxt_router_conf_data_handler },
    [_NXT_PORT_MSG_APP_RESTART] =
        { NXT_ROUTER_SENDER_CONTROLLER, NULL,
          nxt_router_app_restart_handler },
    [_NXT_PORT_MSG_STATUS] =
        { NXT_ROUTER_SENDER_CONTROLLER, NULL, nxt_router_status_handler },
    [_NXT_PORT_MSG_NEW_PORT] =
        { NXT_ROUTER_SENDER_ANY, nxt_router_new_port_check,
          nxt_router_new_port_handler },
    [_NXT_PORT_MSG_GET_PORT] =
        { NXT_ROUTER_SENDER_SELF, nxt_router_get_port_check,
          nxt_router_get_port_handler },
    [_NXT_PORT_MSG_GET_MMAP] =
        { NXT_ROUTER_SENDER_SELF, nxt_router_get_mmap_check,
          nxt_router_get_mmap_handler },
    [_NXT_PORT_MSG_MMAP] =
        { NXT_ROUTER_SENDER_SELF, NULL, nxt_port_mmap_handler },
    [_NXT_PORT_MSG_OOSM] =
        { NXT_ROUTER_SENDER_SELF, NULL, nxt_router_oosm_handler },
    /*
     * An application sends its RPC replies to its own ports, never here.
     * nxt_port_rpc_handler() does not compare the sender with the peer of
     * the registration, so any process that passes can answer any stream.
     */
    [_NXT_PORT_MSG_RPC_READY] =
        { NXT_ROUTER_SENDER_NOT_APP, NULL, nxt_port_rpc_handler },
    [_NXT_PORT_MSG_RPC_ERROR] =
        { NXT_ROUTER_SENDER_NOT_APP, NULL, nxt_port_rpc_handler },
};


const nxt_port_handlers_t  nxt_router_process_port_handlers = {
    .quit         = nxt_router_gate_handler,
    .new_port     = nxt_router_gate_handler,
    .get_port     = nxt_router_gate_handler,
    .change_file  = nxt_router_gate_handler,
    .mmap         = nxt_router_gate_handler,
    .get_mmap     = nxt_router_gate_handler,
    .data         = nxt_router_gate_handler,
    .app_restart  = nxt_router_gate_handler,
    .status       = nxt_router_gate_handler,
    .remove_pid   = nxt_router_gate_handler,
    .access_log   = nxt_router_gate_handler,
    .rpc_ready    = nxt_router_gate_handler,
    .rpc_error    = nxt_router_gate_handler,
    .oosm         = nxt_router_gate_handler,
    .detached     = nxt_router_detached_handler,
};


void
nxt_router_greet_controller(nxt_task_t *task, nxt_port_t *controller_port)
{
    nxt_port_socket_write(task, controller_port, NXT_PORT_MSG_PROCESS_READY,
                          -1, 0, 0, NULL);
}


static nxt_int_t
nxt_router_port_queue_map(nxt_task_t *task, nxt_port_t *port, nxt_fd_t fd)
{
    void  *mem;

    nxt_assert(fd != -1);

    mem = nxt_port_queue_mmap(task, fd, sizeof(nxt_port_queue_t));
    if (nxt_slow_path(mem == NULL)) {

        return NXT_ERROR;
    }

    port->queue = mem;

    return NXT_OK;
}


void
nxt_router_new_port_handler(nxt_task_t *task, nxt_port_recv_msg_t *msg)
{
    nxt_int_t      res;
    nxt_app_t      *app;
    nxt_port_t     *port, *main_app_port;
    nxt_runtime_t  *rt;

    nxt_port_new_port_handler(task, msg);

    port = msg->u.new_port;

    if (port != NULL && port->type == NXT_PROCESS_CONTROLLER) {
        nxt_router_greet_controller(task, msg->u.new_port);
    }

    /*
     * The router maps a queue for application ports only, so every other
     * branch below has to release the queue descriptor that
     * nxt_port_new_port_handler() left behind.  None of the RPC handlers
     * reachable from here reads msg->fd, so closing before dispatching them
     * takes nothing away.
     */

    if (port != NULL && port->type == NXT_PROCESS_PROTOTYPE)  {
        nxt_port_recv_msg_close_fds(msg);

        nxt_port_rpc_handler(task, msg);

        return;
    }

    if (port == NULL || port->type != NXT_PROCESS_APP) {
        nxt_port_recv_msg_close_fds(msg);

        if (msg->port_msg.stream == 0
            || nxt_port_refuse_new_port(task, msg) == NXT_OK)
        {
            return;
        }

        msg->port_msg.type = _NXT_PORT_MSG_RPC_ERROR;

    } else {
        if (msg->fd[1] != -1) {
            res = nxt_router_port_queue_map(task, port, msg->fd[1]);

            /*
             * Closed whether or not the mapping succeeded: the mapping does
             * not keep the descriptor, and the dispatcher reclaims nothing a
             * handler leaves behind.  The size check above is what makes this
             * matter -- it lets a peer choose to be refused, so the failure
             * return below handed that peer a descriptor of ours per message,
             * which is the exhaustion the check exists to prevent.
             *
             * No request can reach a port without a queue, so its process
             * is ended, and its REMOVE_PID ends the start and removes the
             * port.  Only the process that started it can end it, so a
             * forged NEW_PORT does nothing to a port that works.
             */

            nxt_fd_close(msg->fd[1]);
            msg->fd[1] = -1;

            if (nxt_slow_path(res != NXT_OK)) {
                if (nxt_port_refuse_new_port(task, msg) != NXT_OK
                    && msg->port_msg.stream == 0)
                {
                    nxt_port_replace_sender(task, msg);
                }

                return;
            }
        }
    }

    if (msg->port_msg.stream != 0) {
        nxt_port_rpc_handler(task, msg);
        return;
    }

    nxt_debug(task, "new port id %d (%d)", port->id, port->type);

    /*
     * An application's "main" port has id 0 and is announced carrying the
     * stream of the start it answers, which the dispatch above consumes.
     * Arriving here means id 0 with no stream, and the arm below cannot
     * serve that pair: it looks the announcement up as a *sibling* of an
     * already-known main port, and for id 0 that lookup finds the port
     * itself.  Which of the two cases this is decides the remedy, and only
     * nxt_port_new_port_handler() knows -- hence msg->new_port_created.
     *
     * Already registered: a worker that sent PROCESS_READY a second time.
     * Its start stream was retired by the first announcement
     * (nxt_port_process_ready_handler(), src/nxt_port.c), so the repeat
     * carries none.  The port is live and its queue, if it brought one, was
     * mapped above -- leave it alone.  Falling through would re-add it to
     * the application hash: nxt_port_hash_add() declines the duplicate key,
     * but ->port_hash_count is incremented regardless, and
     * nxt_router_app_need_start() reads that count, so the router would
     * believe it has workers it does not have.  It would also send a second
     * PORT_ACK for one port.
     *
     * Created by this message: an application main port announced with no
     * stream at all, which no start is waiting on and nothing else will
     * complete.  Keeping it would leave a port registered in the runtime
     * that no application owns and no PORT_ACK was ever sent for.  Undo the
     * registration this message caused instead.
     *
     * An assertion is not enough for either: nxt_assert() compiles out in a
     * release build, which is exactly where the miscount and the orphan
     * would do their damage.
     */
    if (nxt_slow_path(port->id == 0)) {

        if (msg->new_port_created) {
            nxt_alert(task, "new port of process %PI has id 0 and no start "
                      "stream; refused", port->pid);

            nxt_port_close(task, port);
            nxt_runtime_port_remove(task, port);

            return;
        }

        nxt_log(task, NXT_LOG_WARN, "process %PI announced its main port "
                "again with no start stream; already registered, ignored",
                port->pid);

        return;
    }

    /* Find 'main' app port and get app reference. */
    rt = task->thread->runtime;

    /*
     * It is safe to access 'runtime->ports' hash because 'NEW_PORT'
     * sent to main port (with id == 0) and processed in main thread.
     */
    main_app_port = nxt_port_hash_find(&rt->ports, port->pid, 0);
    nxt_assert(main_app_port != NULL);

    app = main_app_port->app;

    if (nxt_fast_path(app != NULL)) {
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

    nxt_port_socket_write(task, port, NXT_PORT_MSG_PORT_ACK, -1, 0, 0, NULL);
}


/* The sender pid against the port of the process type; see the gate table. */

static nxt_bool_t
nxt_router_msg_from(nxt_task_t *task, nxt_port_recv_msg_t *msg,
    nxt_process_type_t type)
{
    nxt_port_t  *port;

    /*
     * Read at message time, because a restarted router gets the ports
     * again through NEW_PORT.  A NULL port refuses the message.
     */

    port = task->thread->runtime->port_by_type[type];

    return (port != NULL && nxt_recv_msg_cmsg_pid(msg) == port->pid);
}


/*
 * Whether the pid is a registered process of the type.  A prototype sends
 * REMOVE_PID for a child that it forked (nxt_proto_child_exited()).  The
 * router cannot check that the pid is a child of that prototype: a child
 * that stopped during its start has no record in the router.  Thus any
 * registered prototype passes.
 */

static nxt_bool_t
nxt_router_pid_is(nxt_task_t *task, nxt_pid_t pid, nxt_process_type_t type)
{
    nxt_bool_t     is;
    nxt_process_t  *process;

    process = nxt_runtime_process_ref(task->thread->runtime, pid);
    if (process == NULL) {
        return 0;
    }

    is = (nxt_process_type(process) == type);

    nxt_process_use(task, process, -1);

    return is;
}


/*
 * The handlers of GET_PORT, GET_MMAP, MMAP and OOSM act for the process
 * that the header names.  Only libunit sends them, for its own process.
 */

static nxt_bool_t
nxt_router_msg_from_self(nxt_task_t *task, nxt_port_recv_msg_t *msg)
{
    nxt_pid_t  pid;

    pid = nxt_recv_msg_cmsg_pid(msg);

    return (pid > 0 && pid == msg->port_msg.pid
            && nxt_router_pid_is(task, pid, NXT_PROCESS_APP));
}


static nxt_bool_t
nxt_router_msg_sender_ok(nxt_task_t *task, nxt_port_recv_msg_t *msg)
{
    nxt_bool_t               ok;
    const char               *reason;
    const nxt_router_gate_t  *gate;

    /* nxt_port_handler() dispatches only a type below NXT_PORT_MSG_MAX. */

    gate = &nxt_router_gates[msg->port_msg.type];

    switch (gate->sender) {

    case NXT_ROUTER_SENDER_MAIN:
        ok = nxt_router_msg_from(task, msg, NXT_PROCESS_MAIN);
        break;

    case NXT_ROUTER_SENDER_CONTROLLER:
        ok = nxt_router_msg_from(task, msg, NXT_PROCESS_CONTROLLER);
        break;

    case NXT_ROUTER_SENDER_MAIN_OR_PROTO:
        ok = nxt_router_msg_from(task, msg, NXT_PROCESS_MAIN)
             || nxt_router_pid_is(task, nxt_recv_msg_cmsg_pid(msg),
                                  NXT_PROCESS_PROTOTYPE);
        break;

    case NXT_ROUTER_SENDER_NOT_APP:
        ok = nxt_router_msg_from(task, msg, NXT_PROCESS_MAIN)
             || nxt_router_msg_from(task, msg, NXT_PROCESS_CONTROLLER)
             || nxt_router_pid_is(task, nxt_recv_msg_cmsg_pid(msg),
                                  NXT_PROCESS_PROTOTYPE);
        break;

    case NXT_ROUTER_SENDER_SELF:
        ok = nxt_router_msg_from_self(task, msg);
        break;

    case NXT_ROUTER_SENDER_ANY:
        ok = 1;
        break;

    default:
        /* A type without a row has no sender that passes. */
        ok = 0;
        break;
    }

    reason = "wrong sender";

    if (nxt_fast_path(ok)) {
        reason = (gate->check != NULL) ? gate->check(task, msg) : NULL;

        if (nxt_fast_path(reason == NULL)) {
            return 1;
        }
    }

    nxt_router_msg_sender_refuse(task, msg, reason);

    return 0;
}


/*
 * No reply: the sender selects the reply port and the stream, so a reply
 * would let a false sender make the router write to any stream.
 */

static void
nxt_router_msg_sender_refuse(nxt_task_t *task, nxt_port_recv_msg_t *msg,
    const char *reason)
{
    nxt_alert(task, "process %PI sent message type %uD claiming process %PI; "
              "refused: %s", nxt_recv_msg_cmsg_pid(msg),
              (uint32_t) msg->port_msg.type, msg->port_msg.pid, reason);

    nxt_port_recv_msg_close_fds(msg);

#if (NXT_TESTS)
    nxt_router_test_senders_refused++;
#endif
}


/*
 * Main announces every process.  A prototype announces the main port of
 * each worker it starts (nxt_port_process_ready_handler()), with the stream
 * of the start.  libunit announces the port of each context it adds, for
 * its own process and with no stream (nxt_unit_send_port()).  Thus only
 * main can announce a port that is not an application port.
 */

static const char *
nxt_router_new_port_check(nxt_task_t *task, nxt_port_recv_msg_t *msg)
{
    nxt_port_msg_new_port_t  new_port;

    if (nxt_slow_path(nxt_port_new_port_msg(msg, &new_port) != NXT_OK)) {
        return "short or bad new port message";
    }

    if (nxt_router_msg_from(task, msg, NXT_PROCESS_MAIN)) {
        return NULL;
    }

    if (nxt_slow_path(new_port.type != NXT_PROCESS_APP)) {
        return "not an application port";
    }

    if (nxt_router_pid_is(task, nxt_recv_msg_cmsg_pid(msg),
                          NXT_PROCESS_PROTOTYPE))
    {
        return NULL;
    }

    if (nxt_slow_path(!nxt_router_msg_from_self(task, msg)
                      || new_port.pid != msg->port_msg.pid
                      || msg->port_msg.stream != 0))
    {
        return "not a new port of the sender";
    }

    /* nxt_port_close() takes a port without a descriptor for a closed one. */
    if (nxt_slow_path(msg->fd[0] == -1)) {
        return "new port without a descriptor";
    }

    return NULL;
}


/*
 * libunit asks for the port of a router engine that sent it a request
 * (nxt_unit_get_port()).  The router does not give out other ports.
 */

static const char *
nxt_router_get_port_check(nxt_task_t *task, nxt_port_recv_msg_t *msg)
{
    nxt_port_t               *port;
    nxt_span_t               span;
    nxt_port_msg_get_port_t  get_port;

    if (nxt_slow_path(msg->buf == NULL)) {
        return "short get port message";
    }

    nxt_span_init(&span, msg->buf->mem.pos, msg->buf->mem.free);

    if (nxt_slow_path(nxt_span_copy(&span, &get_port, sizeof(get_port)) != 0))
    {
        return "short get port message";
    }

    if (get_port.pid != nxt_pid) {
        return "not a router port";
    }

    port = nxt_runtime_port_find(task->thread->runtime, get_port.pid,
                                 get_port.id);

    if (port != NULL && port->type != NXT_PROCESS_ROUTER) {
        return "not a router port";
    }

    return NULL;
}


/* The reply goes to a port that the header names. */

static const char *
nxt_router_get_mmap_check(nxt_task_t *task, nxt_port_recv_msg_t *msg)
{
    nxt_port_t  *port;

    port = nxt_runtime_port_find(task->thread->runtime, msg->port_msg.pid,
                                 msg->port_msg.reply_port);

    if (port != NULL && port->type != NXT_PROCESS_APP) {
        return "reply port is not an application port";
    }

    return NULL;
}


static void
nxt_router_gate_handler(nxt_task_t *task, nxt_port_recv_msg_t *msg)
{
    if (nxt_fast_path(nxt_router_msg_sender_ok(task, msg))) {
        nxt_router_gates[msg->port_msg.type].handler(task, msg);
    }
}


#if (NXT_TESTS)

/* For src/test/nxt_router_sender_test.c. */

nxt_uint_t  nxt_router_test_senders_refused;


nxt_bool_t
nxt_router_test_msg_sender_ok(nxt_task_t *task, nxt_port_recv_msg_t *msg)
{
    return nxt_router_msg_sender_ok(task, msg);
}

#endif


static void
nxt_router_app_process_remove_pid(nxt_task_t *task, nxt_port_t *port,
    void *data)
{
    union {
        nxt_pid_t  removed_pid;
        void       *data;
    } u;

    u.data = data;

    nxt_port_rpc_remove_peer(task, port, u.removed_pid);
}


/*
 * The pid of a REMOVE_PID.  The message holds the pid and nothing more, as
 * in nxt_main_gate_remove_pid().  A message whose shared memory record was
 * refused has no buffer.
 */

static nxt_int_t
nxt_router_remove_pid_msg(nxt_port_recv_msg_t *msg, nxt_pid_t *pid)
{
    nxt_span_t  span;

    if (nxt_slow_path(msg->buf == NULL)) {
        return NXT_ERROR;
    }

    nxt_span_init(&span, msg->buf->mem.pos, msg->buf->mem.free);

    if (nxt_slow_path(nxt_span_copy(&span, pid, sizeof(nxt_pid_t)) != 0
                      || nxt_span_len(&span) != 0))
    {
        return NXT_ERROR;
    }

    return NXT_OK;
}


static void
nxt_router_remove_pid_handler(nxt_task_t *task, nxt_port_recv_msg_t *msg)
{
    nxt_pid_t                pid;
    nxt_runtime_t            *rt;
    nxt_event_engine_t       *engine;
    nxt_router_remove_pid_t  *rp;

    if (nxt_slow_path(nxt_router_remove_pid_msg(msg, &pid) != NXT_OK)) {
        nxt_alert(task, "process %PI sent a bad remove pid message; ignored",
                  nxt_recv_msg_cmsg_pid(msg));

        return;
    }

    /*
     * An application process sends its acknowledgements and responses to
     * the ports of the worker engines, and its REMOVE_PID comes here, to the
     * main engine.  Nothing orders the two.  The process wrote everything
     * before it exited, but an engine may not have read it yet.  If the
     * process is removed first, the engine finds no port for the
     * acknowledgement and answers 500, and no shared memory for the
     * response.  So every worker engine first reads what its port already
     * holds, and the process is removed after that.
     *
     * Each posted read runs or is canceled, so the removal always comes.
     * rt->engines has an engine until nxt_router_thread_exit_handler() runs,
     * here on the main engine, and that cancels what the thread has not run.
     * A thread does not end inside a read: only the works that close a
     * connection or a listen socket, or quit the thread, end it.
     *
     * Not covered: the case where the allocation or a post fails.  It keeps
     * the old order.
     * Also not covered: a queue message of the process that is behind the
     * READ_SOCKET mark of another, live process whose socket message has
     * not come yet.  The read stops at that mark, see
     * nxt_port_read_pending().
     *
     * A stream-bearing REMOVE_PID is for a process that never got a request.
     */

    if (msg->port_msg.stream == 0
        && nxt_router_pid_is(task, pid, NXT_PROCESS_APP))
    {
        rp = nxt_zalloc(sizeof(nxt_router_remove_pid_t));

        if (nxt_fast_path(rp != NULL)) {
            nxt_debug(task, "app process %PI exited, the engines read their "
                      "ports before it is removed", pid);

            rt = task->thread->runtime;

            rp->pid = pid;
            rp->port = msg->port;
            rp->engine = task->thread->engine;
            rp->pending = 1;

            nxt_port_use(task, rp->port, 1);

            /* All engines, see nxt_router_remove_pid(). */

            nxt_queue_each(engine, &rt->engines, nxt_event_engine_t, link)
            {
                if (nxt_fast_path(engine->port != NULL)) {
                    nxt_atomic_fetch_add(&rp->pending, 1);

                    if (nxt_slow_path(nxt_port_post(task, engine->port,
                                                    nxt_router_remove_pid_read,
                                                    rp)
                                      != NXT_OK))
                    {
                        nxt_atomic_fetch_add(&rp->pending, -1);
                    }
                }
            }
            nxt_queue_loop;

            nxt_router_remove_pid_release(task, rp);

            return;
        }
    }

    msg->u.removed_pid = pid;

    nxt_router_remove_pid(task, msg->port, pid);

    if (msg->port_msg.stream == 0) {
        return;
    }

    msg->port_msg.type = _NXT_PORT_MSG_RPC_ERROR;

    nxt_port_rpc_handler(task, msg);
}


static void
nxt_router_remove_pid(nxt_task_t *task, nxt_port_t *port, nxt_pid_t pid)
{
    nxt_runtime_t       *rt;
    nxt_event_engine_t  *engine;

    union {
        nxt_pid_t  removed_pid;
        void       *data;
    } u;

    nxt_port_remove_pid(task, port, pid);

    u.data = NULL;
    u.removed_pid = pid;

    rt = task->thread->runtime;

    /*
     * Not nxt_router->engines: a "listen_threads" decrease removes an engine
     * from that queue at once, but its thread still serves the requests that
     * it has.  rt->engines has the engine until its thread has ended.  The
     * main engine is there too, without a port.
     */
    nxt_queue_each(engine, &rt->engines, nxt_event_engine_t, link)
    {
        if (nxt_fast_path(engine->port != NULL)) {
            nxt_port_post(task, engine->port, nxt_router_app_process_remove_pid,
                          u.data);
        }
    }
    nxt_queue_loop;
}


/* Runs on each worker engine. */

void
nxt_router_remove_pid_read(nxt_task_t *task, nxt_port_t *port, void *data)
{
    nxt_router_remove_pid_t  *rp;

    rp = data;

    nxt_port_read_orphaned(task, port, rp->pid);

    nxt_router_remove_pid_release(task, rp);
}


/* Runs on the main engine if the thread of an engine ended before the read. */

void
nxt_router_remove_pid_cancel(nxt_task_t *task, nxt_port_t *port, void *data)
{
    nxt_router_remove_pid_release(task, data);
}


static void
nxt_router_remove_pid_release(nxt_task_t *task, nxt_router_remove_pid_t *rp)
{
    if (nxt_atomic_fetch_add(&rp->pending, -1) != 1) {
        return;
    }

    if (task->thread->engine == rp->engine) {
        nxt_router_remove_pid_finish(task, rp, NULL);
        return;
    }

    rp->work.handler = nxt_router_remove_pid_finish;
    rp->work.task = &rp->engine->task;
    rp->work.obj = rp;
    rp->work.data = NULL;
    rp->work.next = NULL;

    nxt_event_engine_post(rp->engine, &rp->work);
}


/* Runs on the main engine once every worker engine has read its port. */

static void
nxt_router_remove_pid_finish(nxt_task_t *task, void *obj, void *data)
{
    nxt_router_remove_pid_t  *rp;

    rp = obj;

    nxt_router_remove_pid(task, rp->port, rp->pid);

    nxt_port_use(task, rp->port, -1);

    nxt_free(rp);
}


/*
 * The edge arrives on the router's own port, whichever engine answered the
 * request: libunit sends both edges to its router port, the way it sends
 * OOSM.  That port is read on the main thread, which is where everything
 * the edge touches lives -- rt->ports is read without a lock, which is only
 * safe on the thread that adds to and removes from it, and an application
 * is freed on app->engine, the same thread.  One socket per worker also
 * keeps a finish edge behind the start edge that preceded it, which the
 * ports of two engines could not: their reads race, and the flag would be
 * cleared under the next request's work.
 */

static void
nxt_router_detached_handler(nxt_task_t *task, nxt_port_recv_msg_t *msg)
{
    /*
     * The pid in the message is chosen by the sender, and every worker holds
     * a copy of this port.  Accept an edge only for the process that sent it,
     * or a worker could pin another worker as detached or release one.  The
     * router port has no shared memory queue, so the message always comes
     * from the socket and carries the kernel's credentials.
     */
    if (nxt_slow_path(nxt_recv_msg_cmsg_pid(msg) != msg->port_msg.pid)) {
        nxt_alert(task, "process %PI sent a detached edge for process %PI",
                  nxt_recv_msg_cmsg_pid(msg), msg->port_msg.pid);
        return;
    }

    if (nxt_slow_path(msg->buf == NULL
                      || nxt_buf_used_size(msg->buf) < (int) sizeof(uint8_t)))
    {
        nxt_alert(task, "detached_handler: %PI sent no state byte",
                  msg->port_msg.pid);
        return;
    }

    if (*msg->buf->mem.pos != NXT_PORT_DETACHED_START
        && *msg->buf->mem.pos != NXT_PORT_DETACHED_FINISH)
    {
        nxt_alert(task, "detached_handler: invalid state byte %d",
                  (int) *msg->buf->mem.pos);
        return;
    }

    nxt_router_detached_apply(task, msg->port_msg.pid, *msg->buf->mem.pos);
}


#if (NXT_TESTS)

/* For src/test/nxt_router_detached_test.c. */

void
nxt_router_test_detached_handler(nxt_task_t *task, nxt_port_recv_msg_t *msg)
{
    nxt_router_detached_handler(task, msg);
}

#endif


void
nxt_router_oosm_handler(nxt_task_t *task, nxt_port_recv_msg_t *msg)
{
    size_t                   mi;
    uint32_t                 i;
    nxt_bool_t               ack;
    nxt_process_t            *process;
    nxt_free_map_t           free_map, *m;
    nxt_port_mmap_handler_t  *mmap_handler;

    nxt_debug(task, "oosm in %PI", msg->port_msg.pid);

    /*
     * Referenced, not just found: .oosm is in both the router main and the
     * router worker port handler tables, and the reference has to span the
     * incoming.mutex critical section below.  Which engine actually receives
     * a given OOSM depends on the port libunit sends it to, so this is not
     * assumed either way -- what makes the reference necessary is that a
     * worker engine can drop the last reference to the same process while
     * this runs.
     *
     * It has to span the broadcast too, but note what that does and does not
     * buy: it keeps the nxt_process_t allocated, and nothing more.  The ports
     * nxt_process_broadcast_shm_ack() reaches through process->ports are
     * refcounted separately and that queue is walked here without a lock, so
     * this reference does not make the walk itself safe.
     */

    process = nxt_runtime_process_ref(task->thread->runtime,
                                      msg->port_msg.pid);
    if (nxt_slow_path(process == NULL)) {
        return;
    }

    ack = 0;

    /*
     * To mitigate possible racing condition (when OOSM message received
     * after some of the memory was already freed), need to try to find
     * first free segment in shared memory and send ACK if found.
     */

    nxt_thread_mutex_lock(&process->incoming.mutex);

    for (i = 0; i < process->incoming.size; i++) {
        mmap_handler = process->incoming.elts[i].mmap_handler;

        if (nxt_slow_path(mmap_handler == NULL)) {
            continue;
        }

        m = mmap_handler->hdr->free_map;

        for (mi = 0; mi < MAX_FREE_IDX; mi++) {
            free_map = nxt_atomic_load(&m[mi]);

            if (free_map != 0) {
                ack = 1;

                nxt_debug(task, "oosm: already free #%uD %uz = 0x%08xA",
                          i, mi, free_map);

                break;
            }
        }
    }

    nxt_thread_mutex_unlock(&process->incoming.mutex);

    if (ack) {
        nxt_process_broadcast_shm_ack(task, process);
    }

    /*
     * The only release point: the process == NULL return above precedes the
     * reference, and the loop breaks and continues but never returns.
     */

    nxt_process_use(task, process, -1);
}


static void
nxt_router_get_mmap_handler(nxt_task_t *task, nxt_port_recv_msg_t *msg)
{
    nxt_port_t               *port;
    nxt_runtime_t            *rt;
    nxt_router_reply_t       reply;
    nxt_port_msg_get_mmap_t  *get_mmap_msg;

    rt = task->thread->runtime;

    port = nxt_runtime_port_find(rt, msg->port_msg.pid,
                                 msg->port_msg.reply_port);
    if (nxt_slow_path(port == NULL)) {
        nxt_alert(task, "get_mmap_handler: reply_port %PI:%d not found",
                  msg->port_msg.pid, msg->port_msg.reply_port);

        return;
    }

    /*
     * The message has a plain body.  There is no buffer if the body could not
     * be read.
     */
    if (nxt_slow_path(msg->buf == NULL)) {
        nxt_alert(task, "get_mmap_handler: no message buffer");

        return;
    }

    if (nxt_slow_path(nxt_buf_used_size(msg->buf)
                      < (int) sizeof(nxt_port_msg_get_mmap_t)))
    {
        nxt_alert(task, "get_mmap_handler: message buffer too small (%d)",
                  (int) nxt_buf_used_size(msg->buf));

        return;
    }

    get_mmap_msg = (nxt_port_msg_get_mmap_t *) msg->buf->mem.pos;

    /* nxt_router_get_mmap_check() refused a port of another type. */

    if (nxt_slow_path(port->app == NULL)) {
        nxt_alert(task, "get_mmap_handler: app == NULL for reply port %PI:%d",
                  port->pid, port->id);

        /* Best-effort RPC_ERROR; peer-side RPC timeout is the backstop. */
        (void) nxt_port_socket_write(task, port, NXT_PORT_MSG_RPC_ERROR,
                                     -1, msg->port_msg.stream, 0, NULL);

        return;
    }

    nxt_memzero(&reply, sizeof(nxt_router_reply_t));

    reply.type = _NXT_PORT_MSG_GET_MMAP;
    reply.pid = msg->port_msg.pid;
    reply.reply_port = msg->port_msg.reply_port;
    reply.stream = msg->port_msg.stream;
    reply.id = get_mmap_msg->id;

    nxt_router_reply(task, &reply);
}


static nxt_int_t
nxt_router_send_mmap(nxt_task_t *task, nxt_port_t *port,
    const nxt_router_reply_t *reply)
{
    nxt_fd_t                 fd, own_fd;
    nxt_int_t                ret;
    nxt_uint_t               type;
    nxt_port_mmaps_t         *mmaps;
    nxt_port_mmap_handler_t  *mmap_handler;

    mmaps = &port->app->outgoing;
    nxt_thread_mutex_lock(&mmaps->mutex);

    if (nxt_slow_path(reply->id >= mmaps->size)) {
        nxt_thread_mutex_unlock(&mmaps->mutex);

        nxt_alert(task, "get_mmap_handler: mmap id is too big (%d)",
                  (int) reply->id);

        /* Best-effort RPC_ERROR; peer-side RPC timeout is the backstop. */
        (void) nxt_port_socket_write(task, port, NXT_PORT_MSG_RPC_ERROR,
                                     -1, reply->stream, 0, NULL);
        return NXT_ERROR;
    }

    mmap_handler = mmaps->elts[reply->id].mmap_handler;

    fd = mmap_handler->fd;
    own_fd = nxt_port_mmap_fd_dup(task, mmap_handler, port->pid);

    nxt_thread_mutex_unlock(&mmaps->mutex);

    nxt_debug(task, "get mmap %PI:%d found", port->pid, (int) reply->id);

    type = NXT_PORT_MSG_MMAP;

    if (nxt_fast_path(own_fd != -1)) {
        fd = own_fd;
        type |= NXT_PORT_MSG_CLOSE_FD;
    }

    ret = nxt_port_socket_write(task, port, type, fd, 0, 0, NULL);

    if (nxt_slow_path(ret != NXT_OK && own_fd != -1)) {
        nxt_fd_close(own_fd);
    }

    return ret;
}


static void
nxt_router_reply(nxt_task_t *task, const nxt_router_reply_t *reply)
{
    if (nxt_router_reply_send(task, reply) == NXT_AGAIN) {
        nxt_router_reply_later(task, reply);
    }
}


/* Returns NXT_AGAIN if the queue of the application port is full. */

static nxt_int_t
nxt_router_reply_send(nxt_task_t *task, const nxt_router_reply_t *reply)
{
    nxt_int_t      ret;
    nxt_port_t     *reply_port, *port;
    nxt_runtime_t  *rt;

    rt = task->thread->runtime;

    reply_port = nxt_runtime_port_find(rt, reply->pid, reply->reply_port);
    if (reply_port == NULL) {
        return NXT_DECLINED;
    }

    if (reply->type == _NXT_PORT_MSG_GET_MMAP) {
        return (reply_port->app != NULL)
               ? nxt_router_send_mmap(task, reply_port, reply) : NXT_DECLINED;
    }

    port = nxt_runtime_port_find(rt, reply->port_pid, reply->id);

    if (nxt_fast_path(port != NULL)) {
        nxt_debug(task, "get port %PI:%d found", reply->port_pid, reply->id);

        return nxt_port_send_port(task, reply_port, port, reply->stream);
    }

    ret = nxt_router_get_port_refuse(task, reply_port, reply);

    if (ret != NXT_AGAIN) {
        nxt_alert(task, "get_port_handler: port %PI:%d not found",
                  reply->port_pid, reply->id);
    }

    return ret;
}


/*
 * The queue of the application port is full, so it did not take the answer to
 * a GET_MMAP or GET_PORT message.  The application asks only once and keeps
 * the messages that need the answer until it comes, so a lost answer stops
 * the process for good.  Keep the answer and send it again until the queue
 * takes it or the application is gone.
 *
 * The list has each answer once, and at most NXT_ROUTER_REPLY_MAX of them for
 * one process.  All of this runs on the main engine of the router.
 */

static void
nxt_router_reply_later(nxt_task_t *task, const nxt_router_reply_t *reply)
{
    nxt_uint_t          n;
    nxt_bool_t          armed;
    nxt_timer_t         *timer;
    nxt_router_reply_t  *r;

    n = 0;

    for (r = nxt_router_replies; r != NULL; r = r->next) {
        if (r->type == reply->type
            && r->pid == reply->pid
            && r->reply_port == reply->reply_port
            && r->port_pid == reply->port_pid
            && r->id == reply->id)
        {
            return;
        }

        n += (r->pid == reply->pid);
    }

    if (nxt_slow_path(n >= NXT_ROUTER_REPLY_MAX)) {
        nxt_log(task, NXT_LOG_WARN, "%ui answers wait for process %PI already, "
                "one more is dropped", n, reply->pid);
        return;
    }

    r = nxt_malloc(sizeof(nxt_router_reply_t));
    if (nxt_slow_path(r == NULL)) {
        nxt_alert(task, "no memory to send an answer to port %PI:%d later",
                  reply->pid, reply->reply_port);
        return;
    }

    nxt_log(task, NXT_LOG_INFO, "the queue of application port %PI:%d is "
            "full, the answer to its request for %s waits", reply->pid,
            reply->reply_port,
            (reply->type == _NXT_PORT_MSG_GET_MMAP) ? "a memory segment"
                                                    : "a port");

    /* A short wait has started already: do not move it for a new answer. */
    armed = (nxt_router_replies != NULL
             && nxt_router_reply_delay == NXT_ROUTER_REPLY_RETRY_MIN);

    *r = *reply;
    r->next = nxt_router_replies;
    nxt_router_replies = r;

    if (armed) {
        return;
    }

    timer = &nxt_router_reply_timer;

    timer->bias = 0;
    timer->work_queue = &task->thread->engine->fast_work_queue;
    timer->handler = nxt_router_reply_retry;
    timer->task = &task->thread->engine->task;
    timer->log = timer->task->log;

    nxt_router_reply_delay = NXT_ROUTER_REPLY_RETRY_MIN;

    nxt_timer_add(task->thread->engine, timer, nxt_router_reply_delay);
}


static void
nxt_router_reply_retry(nxt_task_t *task, void *obj, void *data)
{
    nxt_router_reply_t  *r, **link;

    link = &nxt_router_replies;

    while (*link != NULL) {
        r = *link;

        if (nxt_router_reply_send(task, r) == NXT_AGAIN) {
            link = &r->next;
            continue;
        }

        *link = r->next;
        nxt_free(r);
    }

    if (nxt_router_replies != NULL) {
        /* A process that never reads again costs one try per second. */
        nxt_router_reply_delay = nxt_min(nxt_router_reply_delay * 2,
                                         NXT_ROUTER_REPLY_RETRY_MAX);

        nxt_timer_add(task->thread->engine, &nxt_router_reply_timer,
                      nxt_router_reply_delay);
    }
}


/*
 * The port that libunit asks for is gone, for instance the engine that
 * sent the request went away with a reconfiguration.  Without an answer,
 * the requests that libunit parked for that port (->awaiting_req) wait for
 * ever, and so does the worker.  RPC_ERROR names the refused port, so
 * libunit can release them (nxt_unit_process_port_refused()).
 *
 * Only a libunit that sets NXT_PORT_GET_PORT_ANSWER_REFUSAL gets the
 * answer.  An older libunit alerts on an RPC_ERROR and returns an error
 * from its receive path, which is worse than no answer.
 */

static nxt_int_t
nxt_router_get_port_refuse(nxt_task_t *task, nxt_port_t *reply_port,
    const nxt_router_reply_t *reply)
{
    nxt_int_t                ret;
    nxt_buf_t                *b;
    nxt_port_msg_get_port_t  *refused;

    if (!reply->refusal) {
        return NXT_DECLINED;
    }

    b = nxt_buf_mem_ts_alloc(task, task->thread->engine->mem_pool,
                             sizeof(nxt_port_msg_get_port_t));
    if (nxt_slow_path(b == NULL)) {
        return NXT_ERROR;
    }

    refused = (nxt_port_msg_get_port_t *) b->mem.pos;
    refused->id = reply->id;
    refused->pid = reply->port_pid;
    b->mem.free += sizeof(nxt_port_msg_get_port_t);

    ret = nxt_port_socket_write(task, reply_port, NXT_PORT_MSG_RPC_ERROR, -1,
                                0, 0, b);

    if (nxt_slow_path(ret != NXT_OK)) {
        nxt_work_queue_add(&task->thread->engine->fast_work_queue,
                           b->completion_handler, task, b, b->parent);
    }

    return ret;
}


static void
nxt_router_get_port_handler(nxt_task_t *task, nxt_port_recv_msg_t *msg)
{
    nxt_port_t                   *reply_port;
    nxt_router_reply_t           reply;
    nxt_port_msg_get_port_t      *get_port_msg;
    nxt_port_msg_get_port_ext_t  ext;

    reply_port = nxt_runtime_port_find(task->thread->runtime, msg->port_msg.pid,
                                       msg->port_msg.reply_port);
    if (nxt_slow_path(reply_port == NULL)) {
        nxt_alert(task, "get_port_handler: reply_port %PI:%d not found",
                  msg->port_msg.pid, msg->port_msg.reply_port);

        return;
    }

    if (nxt_slow_path(nxt_buf_used_size(msg->buf)
                      < (int) sizeof(nxt_port_msg_get_port_t)))
    {
        nxt_alert(task, "get_port_handler: message buffer too small (%d)",
                  (int) nxt_buf_used_size(msg->buf));

        return;
    }

    get_port_msg = (nxt_port_msg_get_port_t *) msg->buf->mem.pos;

    nxt_memzero(&reply, sizeof(nxt_router_reply_t));

    reply.type = _NXT_PORT_MSG_GET_PORT;
    reply.pid = msg->port_msg.pid;
    reply.reply_port = msg->port_msg.reply_port;
    reply.stream = msg->port_msg.stream;
    reply.port_pid = get_port_msg->pid;
    reply.id = get_port_msg->id;

    if (nxt_buf_used_size(msg->buf) >= (int) sizeof(ext)) {
        nxt_memcpy(&ext, msg->buf->mem.pos, sizeof(ext));

        reply.refusal = (ext.flags & NXT_PORT_GET_PORT_ANSWER_REFUSAL) != 0;
    }

    nxt_router_reply(task, &reply);
}
