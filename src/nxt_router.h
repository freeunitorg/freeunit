
/*
 * Copyright (C) Igor Sysoev
 * Copyright (C) NGINX, Inc.
 */

#ifndef _NXT_ROUTER_H_INCLUDED_
#define _NXT_ROUTER_H_INCLUDED_


#include <nxt_main.h>
#include <nxt_runtime.h>
#include <nxt_main_process.h>

typedef struct nxt_http_request_s  nxt_http_request_t;
#include <nxt_application.h>
#include <nxt_router_request.h>


typedef struct nxt_http_action_s               nxt_http_action_t;
typedef struct nxt_http_routes_s               nxt_http_routes_t;
typedef struct nxt_http_forward_s              nxt_http_forward_t;
typedef struct nxt_upstream_s                  nxt_upstream_t;
typedef struct nxt_upstreams_s                 nxt_upstreams_t;
typedef struct nxt_router_access_log_s         nxt_router_access_log_t;
typedef struct nxt_router_access_log_format_s  nxt_router_access_log_format_t;
typedef struct nxt_http_comp_conf_s            nxt_http_comp_conf_t;
typedef struct nxt_http_comp_ctx_s             nxt_http_comp_ctx_t;


#define NXT_HTTP_ACTION_ERROR  ((nxt_http_action_t *) -1)

/*
 * The id of an application's shared port: the one whose queue every worker of
 * the application reads, as opposed to a single worker's own port.  A request
 * message still sitting in that queue can be retracted; one sent to a worker
 * port cannot.
 */
#define NXT_SHARED_PORT_ID  0xFFFFu


typedef struct {
    nxt_thread_spinlock_t    lock;
    nxt_queue_t              engines;

    nxt_queue_t              sockets;  /* of nxt_socket_conf_t */
    nxt_queue_t              apps;     /* of nxt_app_t */

    nxt_router_access_log_t  *access_log;
    /* The live logs of all configurations; under the lock. */
    nxt_queue_t              access_logs;
} nxt_router_t;


typedef struct {
    uint32_t                        count;
    uint32_t                        threads;

    nxt_mp_t                        *mem_pool;
    nxt_tstr_state_t                *tstr_state;

    nxt_router_t                    *router;
    nxt_http_routes_t               *routes;
    nxt_upstreams_t                 *upstreams;

    nxt_lvlhsh_t                    mtypes_hash;
    nxt_lvlhsh_t                    apps_hash;

    nxt_tstr_cond_t                 log_cond;
    nxt_router_access_log_t         *access_log;
    nxt_router_access_log_format_t  *log_format;

    /*
     * Compression state, allocated from mem_pool above and reachable from a
     * request as r->conf->socket_conf->router_conf->compression.  NULL when
     * this configuration has no "compression" block.  Per-configuration
     * rather than process-global so that reconfiguring compression away
     * cannot leave a pointer into a freed pool behind (#167).
     */
    nxt_http_comp_conf_t            *compression;
} nxt_router_conf_t;


typedef struct {
    nxt_event_engine_t     *engine;
    nxt_work_t             *jobs;

    enum {
        NXT_ROUTER_ENGINE_KEEP = 0,
        NXT_ROUTER_ENGINE_ADD,
        NXT_ROUTER_ENGINE_DELETE,
    }                      action;
} nxt_router_engine_conf_t;


typedef struct {
#if (NXT_TLS)
    nxt_queue_t            tls;        /* of nxt_router_tlssock_t */
#endif

#if (NXT_HAVE_NJS)
    nxt_queue_t            js_modules;
#endif

    nxt_queue_t            apps;       /* of nxt_app_t */
    nxt_queue_t            previous;   /* of nxt_app_t */

    uint32_t               new_threads;
    uint32_t               stream;
    uint32_t               count;

    nxt_event_engine_t     *engine;
    nxt_port_t             *port;
    nxt_array_t            *engines;
    nxt_router_conf_t      *router_conf;
    nxt_mp_t               *mem_pool;
} nxt_router_temp_conf_t;


typedef struct {
    nxt_task_t              task;
    nxt_work_t              work;
    nxt_router_temp_conf_t  *tmcf;
} nxt_joint_job_t;


/*
 * Default "limits": {"start_timeout"}, in milliseconds: how long a worker may
 * take to reach nxt_unit_init() before its start request is failed.  Zero
 * disables the bound, and that is the default deliberately.
 *
 * The window this measures is the whole of the application's own startup, not
 * just Unit's part of it: every module runs user code before nxt_unit_init()
 * -- nxt_python_start() imports the application module
 * (src/python/nxt_python.c:303, via nxt_python_set_target()) before
 * nxt_unit_init() (:365), nxt_java_start() deploys the webapp
 * (src/nxt_java.c:417) before :441, the Node module loads the script before
 * src/nodejs/unit-http/unit.cpp:279, and Go and "external" run main() first.
 * A default bound would
 * therefore fail a Django or ML import, or a JVM webapp deployment, that
 * works today -- and a start failed while the worker is merely slow leaves
 * that worker alive and orphaned, because the router cannot kill a process it
 * has no pid for.  So the bound is opt-in, and choosing a value is the
 * operator's judgement about their own application's startup.
 */
#define NXT_APP_START_TIMEOUT  0


/*
 * The deadline for a request that a worker has taken from the shared port
 * queue but not acknowledged, when "limits": {"timeout"} is 0 (#665).
 *
 * The acknowledgement follows the claim within microseconds, so a request
 * that stays claimed and unacknowledged for this long belongs to a worker
 * that died or stalled in that window.  Nothing else ever answers such a
 * request, and the application reference it holds keeps the prototype from
 * being told to quit.  A request that is still in the queue, waiting for
 * capacity, is not bounded by this: "timeout": 0 keeps that wait unbounded.
 */
#define NXT_APP_ACK_TIMEOUT    5000


/*
 * The restart back-off (#596).  A process that exits before the router saw
 * any answer from it is a failure.  An answer is the last buffer of a
 * response, an upgrade, or an RPC_ERROR from the process, so a process that
 * crashes in the middle of its first response is a failure too.  While
 * failures are counted, every new start of the application waits: 100 ms
 * after the first round, twice as long after each further one, and never
 * more than 5 s.  Any answer from the application and a /restart end the
 * back-off, and the starts that wait then run at once.  The bound: after
 * one failure, the back-off lasts until a process answers, and no start
 * waits more than NXT_APP_BACKOFF_MAX.  Processes that run keep serving.
 * With one process, nothing else can answer, so each failure can delay the
 * requests by up to 5 s plus the start time.  No option changes this.
 *
 * A changed configuration makes a new nxt_app_t, which starts without a
 * back-off.  The removed one runs the starts that wait at once if requests
 * wait for them, and gives them back otherwise (nxt_router_app_unlink()).
 */
#define NXT_APP_BACKOFF_FIRST  100
#define NXT_APP_BACKOFF_MAX    5000
#define NXT_APP_BACKOFF_ROUNDS 7


typedef struct {
    uint32_t               use_count;
    nxt_app_t              *app;
    nxt_timer_t            idle_timer;
    nxt_work_t             free_app_work;
} nxt_app_joint_t;


struct nxt_app_s {
    nxt_thread_mutex_t     mutex;       /* Protects ports queue. */
    nxt_queue_t            ports;       /* of nxt_port_t.app_link */
    nxt_lvlhsh_t           port_hash;   /* of nxt_port_t */

    nxt_queue_t            spare_ports; /* of nxt_port_t.idle_link */
    nxt_queue_t            idle_ports;  /* of nxt_port_t.idle_link */
    nxt_work_t             adjust_idle_work;
    nxt_event_engine_t     *engine;

    nxt_str_t              name;

    /*
     * The accounting counters are atomics.  The config-apply prefork path
     * updates some of them without the application lock, so a plain uint32_t
     * was a C-level data race; the atomic type makes those updates defined.
     * Every read that can run on another thread is a nxt_atomic_load(), and
     * the readers that also run under app->mutex keep it, because the lock
     * still serializes the port set and the queue transitions the counters
     * describe.
     */
    nxt_atomic_t           port_hash_count;

    nxt_atomic_t           active_requests;
    nxt_atomic_t           pending_processes;
    nxt_atomic_t           processes;
    nxt_atomic_t           idle_processes;
    uint32_t               threads;

    /*
     * Workers that answered a request and kept running.  Counted in
     * ->processes like any live worker -- a subset of it, not a separate
     * population -- but never in ->idle_processes, because the reaper walks
     * idle_ports and asserts that queue is non-empty while idle_processes
     * exceeds spare_processes.
     */
    nxt_atomic_t           detached_processes;

    /*
     * Application processes the router asked for, that were forked, and that
     * it has neither a port nor a pid for: the ones a "limits":
     * {"start_timeout"} deadline gave up on.  Such a worker is not in
     * ->processes, because only PROCESS_READY puts one there, and it is no
     * longer in ->pending_processes, because its start attempt is over --
     * so without a third counter "processes": {"max"} would bound nothing,
     * and every expired start would fork another OS child.
     *
     * A slot leaves again when the process it stands for is finally
     * accounted for: it announces itself late, or it dies and the router is
     * told.  See nxt_router_app_start_expired() in src/nxt_router.c.
     */
    nxt_atomic_t           unaccounted_processes;

    /*
     * Processes that were told to quit, have not exited, and have given their
     * slot back: see nxt_router_app_quit_slot_free().  They are not in
     * ->processes, so only this counter tells that "processes": {"max"} is
     * passed.
     */
    nxt_atomic_t           lingering_processes;

    /* Set once the warning is logged, until ->lingering_processes is zero. */
    nxt_atomic_t           max_warned;

    uint32_t               max_processes;
    uint32_t               spare_processes;
    uint32_t               max_pending_processes;

    uint32_t               generation;
    uint32_t               proto_port_requests;

    /* When a replaced worker last got its successor at once. */
    nxt_msec_t             replace_time;
    uint8_t                replace_timed;  /* 1 bit */

    nxt_msec_t             timeout;
    nxt_msec_t             idle_timeout;

    /*
     * Bound on a START_PROCESS RPC: a worker that is forked but never calls
     * nxt_unit_init() sends no PROCESS_READY, so without this nothing ever
     * retires the RPC.  Zero disables the bound.  See
     * nxt_router_start_timer_t in nxt_router.c.
     */
    nxt_msec_t             start_timeout;

    nxt_str_t              *targets;
    nxt_uint_t             targets_count;

    nxt_app_type_t         type:8;

    nxt_mp_t               *mem_pool;
    nxt_queue_link_t       link;

    nxt_str_t              conf;

    nxt_atomic_t           use_count;
    nxt_queue_t            ack_waiting_req; /* of nxt_http_request_t.app_link */

    /*
     * Requests taken out of ack_waiting_req when the last process died,
     * whose engines have not yet decided between a resend and an answer
     * (nxt_router_app_requeue_handler()).  The last one starts the
     * replacement process.  While it is nonzero no other start is
     * admitted: see nxt_router_app_can_start().
     */
    nxt_atomic_t           requeue_pending;

    /*
     * Requests those engines retracted from the shared queue, parked here
     * until a replacement process registers and they are sent again
     * (nxt_router_app_resend()).  Linked by nxt_http_request_t.app_link,
     * with ->app_linked set, as in ack_waiting_req.
     */
    nxt_queue_t            requeue_req;

    /*
     * Requests between app->requeue_req and ack_waiting_req: posted to their
     * engines by nxt_router_app_resend_post(), or waiting there for a retry
     * because the shared queue was full.  Such a request is in neither list,
     * so the idle timer reads this counter as well before it stops a
     * process.  See nxt_router_adjust_idle_timer().  Each request is counted
     * once, through nxt_http_request_t.resend_app.
     */
    nxt_atomic_t           resend_pending;

    /*
     * The restart back-off; see NXT_APP_BACKOFF_FIRST.  backoff_rounds
     * counts the rounds of failures, at most NXT_APP_BACKOFF_ROUNDS.
     * backoff_starts counts the starts that wait for backoff_timer, which
     * runs on app->engine and holds one application reference while it is
     * armed.  backoff_counted is set when a round is counted, until a process
     * registers.  backoff_alerted is set once the alert for the current
     * back-off is logged.  backoff_kick is set while backoff_kick_work is
     * posted.  unlinked is set once nxt_router_app_unlink() took the
     * application out of the configuration: no start of it is put off from
     * then on, and the starts that waited run at once if requests wait for a
     * process, or else are given back.  These change under app->mutex.
     * backoff_armed is set while backoff_timer is in use; only app->engine
     * touches it.
     */
    nxt_atomic_t           backoff_rounds;
    uint32_t               backoff_starts;
    uint8_t                backoff_counted;  /* 1 bit */
    uint8_t                backoff_alerted;  /* 1 bit */
    uint8_t                backoff_kick;     /* 1 bit */
    uint8_t                backoff_armed;    /* 1 bit */
    uint8_t                unlinked;         /* 1 bit */
    nxt_timer_t            backoff_timer;
    nxt_work_t             backoff_work;
    nxt_work_t             backoff_kick_work;

    nxt_app_joint_t        *joint;
    nxt_port_t             *shared_port;
    nxt_port_t             *proto_port;

    nxt_port_mmaps_t       outgoing;
};


/*
 * How long a process that the idle timer stopped may take to exit once it
 * has no work left, in ms.  After that the timer gives its slot back, so a
 * process that never exits (a thread that keeps the interpreter alive, for
 * example) cannot keep the application from starting another one.  The
 * port then has ->quit_sent set to NXT_PORT_QUIT_SLOT_FREE, and
 * NXT_PORT_QUIT_NORMAL_SENT once the process got a QUIT with no parameter.
 * The values between them count how often unread messages started the wait
 * again, up to NXT_PORT_QUIT_LAST_WAIT.
 */
#define NXT_ROUTER_IDLE_QUIT_WAIT  5000
#define NXT_PORT_QUIT_SLOT_FREE    2
#define NXT_PORT_QUIT_LAST_WAIT    7
#define NXT_PORT_QUIT_NORMAL_SENT  8

/*
 * How long the idle timer lets requests wait for an idle process that does
 * not take them, or for a stopped one that does not exit, in ms.
 */
#define NXT_ROUTER_IDLE_REQ_WAIT   2000

/*
 * The configuration allows "idle_timeout" up to the limit of nxt_msec_diff(),
 * 24.8 days.  This is 10 seconds less, so that a process idle for a bit longer,
 * as requests wait or the timer is late, does not look like one that has just
 * become idle.
 */
#define NXT_ROUTER_IDLE_TIMEOUT_MAX  (NXT_INT32_T_MAX - 10000)

/* How often the idle timer looks at the processes that it stopped, in ms. */
#define NXT_ROUTER_IDLE_QUIT_LOOK  1000


/*
 * Whether the idle timer has given back the slot of the process of "port":
 * then the process does not count in app->processes, and it counts in
 * app->port_hash_count only for the requests that it still runs, not for
 * its ports.  Nothing may uncount the ports again.
 */

nxt_inline nxt_bool_t
nxt_router_port_slot_free(nxt_port_t *port)
{
    nxt_port_t  *main_port;

    main_port = (port->main_app_port != NULL) ? port->main_app_port : port;

    return nxt_atomic_load(&main_port->quit_sent) >= NXT_PORT_QUIT_SLOT_FREE;
}


/*
 * The gate on every application start.  It lives here rather than in
 * src/nxt_router.c so that the regression tests which turn on it -- the ones
 * for the pending_processes accounting, #214 and #269 -- can call the very
 * predicate the router uses instead of keeping a copy that silently drifts
 * from it.
 *
 * No start is admitted while engines are still deciding about the requests
 * that the last process left unacknowledged (requeue_pending): a new process
 * could take such a request from the shared queue before its engine
 * retracts it, and the request would be answered 503 for the dead process
 * while the new one runs it.  The last of those decisions starts the
 * replacement on the slot nxt_router_app_port_close() reserved, without
 * passing this gate.
 */

nxt_inline nxt_bool_t
nxt_router_app_can_start(nxt_app_t *app)
{
    return nxt_atomic_load(&app->processes)
               + nxt_atomic_load(&app->pending_processes)
               + nxt_atomic_load(&app->unaccounted_processes)
           < app->max_processes
            && nxt_atomic_load(&app->pending_processes)
           < app->max_pending_processes
            && nxt_atomic_load(&app->requeue_pending) == 0;
}


/*
 * The wait before a start after "rounds" rounds of failures.  Zero rounds
 * means no wait.  Here rather than in src/nxt_router.c so that
 * src/test/nxt_tests.c can check the steps.
 */

nxt_inline nxt_msec_t
nxt_router_app_backoff_delay(nxt_uint_t rounds)
{
    if (rounds == 0) {
        return 0;
    }

    if (rounds >= NXT_APP_BACKOFF_ROUNDS) {
        return NXT_APP_BACKOFF_MAX;
    }

    return nxt_min((nxt_msec_t) NXT_APP_BACKOFF_FIRST << (rounds - 1),
                   (nxt_msec_t) NXT_APP_BACKOFF_MAX);
}


/*
 * Park a request in the application-wide list, and take it back out.  They
 * take the link rather than the request so that they can live here, where
 * the request struct is only forward-declared, for the same reason as the
 * gate above: the timeout regression test calls the same code the router
 * calls, so a dropped membership bit or a dropped clear cannot pass the
 * suite.
 */

nxt_inline void
nxt_router_app_request_park(nxt_app_t *app, nxt_queue_link_t *app_link,
    nxt_request_rpc_data_t *req_rpc_data)
{
    nxt_queue_insert_tail(&app->ack_waiting_req, app_link);

    nxt_atomic_xchg(&req_rpc_data->app_linked, 1);
}


/*
 * Take a request out of the application-wide list and clear its membership
 * flag, the removal the acknowledgement runs.  Called with app->mutex held;
 * answers whether the request was linked.  The removal stays spelled out
 * rather than calling the router's nxt_queue_chk_remove(), which is not
 * visible here.
 */

nxt_inline nxt_bool_t
nxt_router_app_request_unpark(nxt_queue_link_t *app_link,
    nxt_request_rpc_data_t *req_rpc_data)
{
    if (app_link->next == NULL) {
        return 0;
    }

    nxt_queue_remove(app_link);
    app_link->next = NULL;

    nxt_atomic_cmp_set(&req_rpc_data->app_linked, 1, 0);

    return 1;
}


/*
 * The idle timer does not stop a process while a request waits for one, for
 * at most NXT_ROUTER_IDLE_REQ_WAIT ms: acknowledged by nobody yet, retracted
 * for a new process, or on its way from the one list to the other.
 * Otherwise, with "idle_timeout": 0, the timer can stop each new process
 * before the waiting request reaches it, and the request is never served
 * (#1102, found by the Promela model of the fix).  Called with app->mutex
 * held.
 */

nxt_inline nxt_bool_t
nxt_router_app_requests_wait(nxt_app_t *app)
{
    return !nxt_queue_is_empty(&app->ack_waiting_req)
           || !nxt_queue_is_empty(&app->requeue_req)
           || nxt_atomic_load(&app->resend_pending) != 0
           || nxt_atomic_load(&app->requeue_pending) != 0;
}


typedef struct {
    size_t                 max_frame_size;
    nxt_msec_t             read_timeout;
    nxt_msec_t             keepalive_interval;
} nxt_websocket_conf_t;


typedef struct {
    uint32_t               count;
    nxt_queue_link_t       link;
    nxt_router_conf_t      *router_conf;

    nxt_http_action_t      *action;

    /*
     * A listen socket time can be shorter than socket configuration life
     * time, so a copy of the non-wildcard socket sockaddr is stored here
     * to be used as a local sockaddr in connections.
     */
    nxt_sockaddr_t         *sockaddr;

    nxt_listen_socket_t    *listen;

    size_t                 header_buffer_size;
    size_t                 large_header_buffer_size;
    size_t                 large_header_buffers;
    size_t                 body_buffer_size;
    size_t                 max_body_size;
    size_t                 proxy_header_buffer_size;
    size_t                 proxy_buffer_size;
    size_t                 proxy_buffers;

    nxt_msec_t             idle_timeout;
    nxt_msec_t             header_read_timeout;
    nxt_msec_t             body_read_timeout;
    nxt_msec_t             send_timeout;
    nxt_msec_t             proxy_timeout;
    nxt_msec_t             proxy_send_timeout;
    nxt_msec_t             proxy_read_timeout;

    /* Minimum client transfer rates in bytes per second, 0 is off. */
    int32_t                body_min_rate;
    int32_t                send_min_rate;

    nxt_websocket_conf_t   websocket_conf;

    nxt_str_t              body_temp_path;

    uint8_t                log_route;  /* 1 bit */

    uint8_t                discard_unsafe_fields;  /* 1 bit */

    uint8_t                server_version;         /* 1 bit */
    uint8_t                chunked_transform;      /* 1 bit */

    nxt_http_forward_t     *forwarded;
    nxt_http_forward_t     *client_ip;

#if (NXT_TLS)
    nxt_tls_conf_t         *tls;
#endif
} nxt_socket_conf_t;


typedef struct {
    uint32_t               count;
    nxt_queue_link_t       link;
    nxt_event_engine_t     *engine;
    nxt_socket_conf_t      *socket_conf;

    nxt_joint_job_t        *close_job;

    /*
     * The create job of this joint could not allocate the listen event,
     * see nxt_router_listen_socket_release_stale().
     */
    uint8_t                stale;  /* 1 bit */

    nxt_upstream_t         **upstreams;

    /* Modules configuraitons. */
} nxt_socket_conf_joint_t;


struct nxt_router_access_log_s {
    void                   (*handler)(nxt_task_t *task, nxt_http_request_t *r,
                                      nxt_router_access_log_t *access_log,
                                      nxt_router_access_log_format_t *format);
    nxt_fd_t               fd;
    nxt_str_t              path;

    /*
     * One mutex per log.  O_APPEND makes a single write() atomic, not the
     * retry loop, the marker or the repair of a torn record: all of them are
     * one critical section, or two engines interleave and both records are
     * unreadable.  The reopen replaces the descriptor under it too, so a
     * record and its retries go to one file.  It is held across a write(),
     * which blocks.
     */
    nxt_thread_mutex_t     mutex;

    /*
     * The counters are 64-bit also on a 32-bit build, so they are read and
     * changed under a spin lock.  It is held for a few instructions, never
     * across a write(), so the status report does not wait for a stalled
     * log.  It nests inside the mutex.
     */
    nxt_thread_spinlock_t  lock;

    /* Records the writer dropped; under the lock. */
    uint64_t               lost;
    /* Dropped records not yet marked in the log itself; under the lock. */
    uint64_t               pending;

    /* The log ends inside a line; under the mutex. */
    uint8_t                torn;

    /* The link in the router's live logs and the count; under its lock. */
    nxt_queue_link_t       link;
    uint32_t               count;
};


void nxt_router_process_http_request(nxt_task_t *task, nxt_http_request_t *r,
    nxt_http_action_t *action);
void nxt_router_app_port_close(nxt_task_t *task, nxt_port_t *port);
void nxt_router_app_port_replace(nxt_task_t *task, nxt_port_t *port);
nxt_int_t nxt_router_application_init(nxt_router_conf_t *rtcf, nxt_mp_t *mp,
    nxt_str_t *name, nxt_str_t *target, nxt_http_action_t *action);
void nxt_router_listen_event_release(nxt_task_t *task, nxt_listen_event_t *lev,
    nxt_socket_conf_joint_t *joint);

void nxt_router_conf_apply(nxt_task_t *task, void *obj, void *data);
void nxt_router_conf_error(nxt_task_t *task, nxt_router_temp_conf_t *tmcf);
void nxt_router_conf_release(nxt_task_t *task, nxt_socket_conf_joint_t *joint);

nxt_int_t nxt_router_access_log_create(nxt_task_t *task,
    nxt_router_conf_t *rtcf, nxt_conf_value_t *value);
nxt_router_access_log_t *nxt_router_access_log_get(nxt_task_t *task,
    nxt_router_t *router, nxt_str_t *path);
void nxt_router_access_log_open(nxt_task_t *task, nxt_router_temp_conf_t *tmcf);
void nxt_router_access_log_use(nxt_thread_spinlock_t *lock,
    nxt_router_access_log_t *access_log);
void nxt_router_access_log_release(nxt_task_t *task,
    nxt_thread_spinlock_t *lock, nxt_router_access_log_t *access_log);
/* Not static so the descriptor-ownership test can drive it directly. */
void nxt_router_new_port_handler(nxt_task_t *task, nxt_port_recv_msg_t *msg);

/* Not static so the start-failure test can drive it directly. */
void nxt_router_start_app_process_handler(nxt_task_t *task, nxt_port_t *port,
    void *data);

void nxt_router_access_log_reopen_handler(nxt_task_t *task,
    nxt_port_recv_msg_t *msg);

#if (NXT_TESTS)
/* The sender check of the router main port, for the router sender test. */
nxt_bool_t nxt_router_test_msg_sender_ok(nxt_task_t *task,
    nxt_port_recv_msg_t *msg);

extern nxt_uint_t  nxt_router_test_senders_refused;

/* The detached edge handler, for the sender check test. */
void nxt_router_test_detached_handler(nxt_task_t *task,
    nxt_port_recv_msg_t *msg);

/* The port release, for the websocket accounting test. */
void nxt_router_test_app_port_release(nxt_task_t *task, nxt_app_t *app,
    nxt_port_t *port, nxt_apr_action_t action);

/* The restart of an application, for the restart port test. */
void nxt_router_test_app_restart(nxt_task_t *task, nxt_port_recv_msg_t *msg);

/* The idle timer of an application, for the idle QUIT test. */
void nxt_router_test_adjust_idle_timer(nxt_task_t *task, nxt_app_t *app);
void nxt_router_test_free_app(nxt_task_t *task, nxt_app_joint_t *app_joint);

/*
 * The access log record write, the loss of a record that could not be built,
 * the reopen reply and the write faults, for the access log test.
 */
void nxt_router_access_log_test_record(nxt_task_t *task,
    nxt_router_access_log_t *access_log, u_char *start, size_t length);
void nxt_router_access_log_test_lost(nxt_task_t *task,
    nxt_router_access_log_t *access_log);
nxt_int_t nxt_router_access_log_test_reopen_ready(nxt_task_t *task,
    nxt_router_access_log_t *access_log, nxt_fd_t fd);

extern const ssize_t  *nxt_router_access_log_test_fault;
extern nxt_uint_t     nxt_router_access_log_test_faults;
#endif

#if (NXT_TESTS)
/*
 * The config-apply start and the temporary configuration its failure path
 * releases, for the start-deadline test.
 */
nxt_router_temp_conf_t *nxt_router_test_temp_conf(nxt_task_t *task);

/* The deferral of an overlapping apply, for the conf overlap test. */
extern nxt_uint_t  nxt_router_test_confs_deferred;
extern nxt_uint_t  nxt_router_test_temp_conf_failures;
void nxt_router_test_conf_data_handler(nxt_task_t *task,
    nxt_port_recv_msg_t *msg);
void nxt_router_test_conf_applying_set(nxt_bool_t applying);
nxt_bool_t nxt_router_test_conf_applying(void);
nxt_bool_t nxt_router_test_conf_deferred(void);
void nxt_router_test_conf_wait(nxt_joint_job_t *job);
void nxt_router_test_app_rpc_create(nxt_task_t *task,
    nxt_router_temp_conf_t *tmcf, nxt_app_t *app);

/* The release of stale listen joints, for the stale joint test. */
void nxt_router_test_listen_socket_release_stale(nxt_task_t *task,
    nxt_event_engine_t *engine, nxt_listen_socket_t *ls,
    nxt_socket_conf_joint_t *keep);

/* The listen socket create and update jobs, for the stale joint test. */
void nxt_router_test_listen_socket_create(nxt_task_t *task,
    nxt_joint_job_t *job, nxt_socket_conf_joint_t *joint);
void nxt_router_test_listen_socket_lost(nxt_task_t *task,
    nxt_port_recv_msg_t *msg, nxt_sockaddr_t *sa);
void nxt_router_test_listen_socket_update(nxt_task_t *task,
    nxt_joint_job_t *job, nxt_socket_conf_joint_t *joint);

/* nxt_router_app_port_get(), for the app-timeout test. */
void nxt_router_test_app_port_get(nxt_task_t *task, nxt_app_t *app,
    nxt_request_rpc_data_t *req_rpc_data);

/*
 * Process deaths, failed starts, resends and the replies to process starts,
 * for the app-timeout test.
 */
void nxt_router_test_app_port_close(nxt_task_t *task, nxt_port_t *port);
void nxt_router_test_app_port_close_hook_set(void (*hook)(nxt_task_t *task,
    nxt_app_t *app));
void nxt_router_test_app_port_ready_hook_set(void (*hook)(nxt_task_t *task,
    nxt_app_t *app));
void nxt_router_test_app_start_failed(nxt_task_t *task, nxt_app_t *app,
    uint32_t count);
void nxt_router_test_app_resend_post(nxt_task_t *task, nxt_app_t *app);
void nxt_router_test_app_port_ready(nxt_task_t *task, nxt_app_t *app,
    nxt_port_t *port, uint32_t generation);
void nxt_router_test_app_check_max(nxt_task_t *task, nxt_app_t *app);
void nxt_router_test_http_request_error(nxt_task_t *task, void *obj,
    void *data);
extern nxt_bool_t  nxt_router_test_app_start_hold;
extern nxt_uint_t  nxt_router_test_app_starts;

/*
 * A request RPC with the router's response handlers, for the app-timeout
 * test.  The result is an nxt_request_rpc_data_t.
 */
void *nxt_router_test_request_rpc_register(nxt_task_t *task,
    nxt_port_t *port);

/* The application response decoder, for the response parse test. */
nxt_int_t nxt_router_test_response_header_parse(nxt_task_t *task,
    nxt_http_request_t *r, nxt_buf_t *b);

/*
 * The app message builder with the prefix of app->type, for the protocol
 * length test.  The status is an nxt_uint_t: nxt_http_status_t is not
 * visible here.
 */
nxt_buf_t *nxt_router_test_prepare_msg(nxt_task_t *task, nxt_http_request_t *r,
    nxt_app_t *app, nxt_uint_t *status);

/* The engine thread start, for the engine port test. */
nxt_int_t nxt_router_test_thread_create(nxt_task_t *task, nxt_runtime_t *rt,
    nxt_event_engine_t *engine);
#endif


extern nxt_router_t  *nxt_router;


#endif  /* _NXT_ROUTER_H_INCLUDED_ */
