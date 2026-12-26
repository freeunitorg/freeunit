/*
 * Copyright (C) F5, Inc.
 */

/*
 * Regression test for the request deadline answering a request a worker is
 * already running.
 *
 * nxt_router_app_timeout() serves two deadlines.  After an acknowledgement a
 * worker holds the request and 503 is the answer.  Before one the request is
 * still in the application's shared port queue, and whether it can be taken
 * back is decided by a single CAS: nxt_app_queue_cancel() and the worker's
 * nxt_unit_app_queue_recv() run the same compare-and-swap on the queue item's
 * tracking word, so exactly one of them wins.  The handler used to answer 503
 * and unlink regardless of who won, which failed a request that was executing
 * -- and ran it a second time if the client retried.
 *
 * Nothing about that window can be reached by racing a real application: it is
 * one CAS wide.  So the CAS is driven here instead.  The "worker" is this test
 * calling nxt_app_queue_recv() and nxt_app_queue_cancel() exactly as
 * nxt_unit_app_queue_recv() (src/nxt_unit.c) does, before or after the
 * deadline fires, and the handler runs through the engine's real timer
 * machinery.
 *
 * Four things are pinned down:
 *
 *   - a claimed request is not answered at its first expiry and its message
 *     is left intact, since the tail of that chain is the body the
 *     acknowledgement still has to send;
 *   - that expiry logs one alert and re-arms the deadline.  A worker that
 *     claims a request and never acknowledges it is reported by nothing
 *     else;
 *   - the second expiry answers 503, as for a request a worker acknowledged
 *     and runs too long.  It cancels the RPC, so nothing is left registered
 *     when the worker never answers, and a late acknowledgement and a late
 *     response are dropped.  It leaves the shared memory of the headers to
 *     the worker, which can still read it;
 *   - a request nobody claimed is still answered at once, and its retraction
 *     really takes the message out of the queue.
 *
 * Later legs cover the death of the last process.  The last one has the
 * application already being freed: its count is zero and the free is posted,
 * so no replacement may start.  The new process of a start that ends then is
 * told to quit, and the application takes nothing from it.
 *
 * The request is a hand-built nxt_http_request_t with no protocol.  The
 * unclaimed request has ->header_sent set: nxt_http_request_error() then
 * stops at its own guard and reduces to nxt_http_request_error_handler(),
 * which sets ->error and nothing else.  That makes ->error the mark of "this
 * expiry answered the request" without dragging a connection into the
 * fixture.  The claimed request has a zeroed socket configuration instead,
 * so nxt_http_request_error() builds the response and sets ->status, and
 * only the send to the protocol is skipped.  Its RPC is registered with the
 * router's own handlers on the engine port, and the late messages go
 * through nxt_port_rpc_handler().
 */

#include <nxt_main.h>
#include <nxt_port.h>
#include <nxt_port_rpc.h>
#include <nxt_runtime.h>
#include <nxt_router.h>
#include <nxt_http.h>
#include <nxt_port_memory_int.h>
#include <nxt_router_request.h>
#include <nxt_unit_response.h>
#include <nxt_app_queue.h>
#include <nxt_event_engine.h>
#include "nxt_tests.h"


/* File scope: the deadline hands the application to the router's
   reference-counting helpers, so its storage must outlive the frame. */
static nxt_app_t  nxt_router_app_timeout_test_app;

static nxt_uint_t  nxt_router_app_timeout_test_completions;
static nxt_uint_t  nxt_router_app_timeout_test_alerts;
static nxt_uint_t  nxt_router_app_timeout_test_frees;


typedef struct {
    nxt_http_request_t      *r;
    nxt_request_rpc_data_t  *req_rpc_data;
    nxt_buf_t               *header;
    nxt_buf_t               *body;
    uint32_t                stream;
} nxt_router_app_timeout_test_req_t;


static void
nxt_router_app_timeout_test_completion(nxt_task_t *task, void *obj, void *data)
{
    nxt_router_app_timeout_test_completions++;
}


/*
 * The free of the application, as posted to app->engine.  It only counts:
 * the application of this test is not allocated.
 */

static void
nxt_router_app_timeout_test_free(nxt_task_t *task, void *obj, void *data)
{
    nxt_router_app_timeout_test_frees++;
}


/*
 * A worker engine drops its reference to the application while
 * nxt_router_app_port_close() or nxt_router_app_port_ready() runs on the
 * main engine.
 */

static void
nxt_router_app_timeout_test_worker_drop(nxt_task_t *task, nxt_app_t *app)
{
    nxt_atomic_fetch_add(&app->use_count, -1);
}


/*
 * The log of the engine task, which the deadline runs on.  It counts the
 * alerts and prints nothing.
 */

static void nxt_cdecl
nxt_router_app_timeout_test_log(nxt_uint_t level, nxt_log_t *log,
    const char *fmt, ...)
{
    if (level == NXT_LOG_ALERT) {
        nxt_router_app_timeout_test_alerts++;
    }
}


/*
 * Commit the pending timer changes and run what is due, the way
 * nxt_event_engine_start() does.  nxt_timer_find() folds the change list into
 * the rbtree, nxt_timer_expire() queues the handlers that are due, and the
 * drain runs them -- including a handler that re-arms its own timer, which is
 * what the claimed request does.
 */

static void
nxt_router_app_timeout_test_tick(nxt_task_t *task, nxt_event_engine_t *engine,
    nxt_msec_t advance)
{
    nxt_task_t          *wq_task;
    nxt_work_handler_t  handler;
    void                *obj, *data;

    (void) nxt_timer_find(engine);

    nxt_timer_expire(engine, engine->timers.now + advance);

    /* nxt_work_queue_pop() dereferences the head unconditionally. */

    while (engine->fast_work_queue.head != NULL) {
        handler = nxt_work_queue_pop(&engine->fast_work_queue, &wq_task, &obj,
                                     &data);

        if (handler == NULL) {
            continue;
        }

        handler(wq_task != NULL ? wq_task : task, obj, data);
    }
}


/*
 * A shared memory segment as the header buffer of a request sent again
 * points to it: nxt_router_app_queue_send() reads only the segment id from
 * the header and the chunk number from the buffer's position.
 */

static u_char                   nxt_router_app_timeout_test_segment[
                                    PORT_MMAP_HEADER_SIZE]
                                    nxt_aligned(64);
static nxt_port_mmap_handler_t  nxt_router_app_timeout_test_mmap = {
    .hdr = (nxt_port_mmap_header_t *) nxt_router_app_timeout_test_segment,
};


/*
 * nxt_event_engine_post() wakes the engine with a signal; this engine has
 * no event set, so nothing is signalled, and the test moves the posted work
 * to the fast queue itself.
 */

static void
nxt_router_app_timeout_test_signal(nxt_event_engine_t *engine,
    nxt_uint_t signo)
{
}


static void
nxt_router_app_timeout_test_run_posted(nxt_task_t *task,
    nxt_event_engine_t *engine)
{
    nxt_locked_work_queue_move(task->thread, &engine->locked_work_queue,
                               &engine->fast_work_queue);

    nxt_router_app_timeout_test_tick(task, engine, 0);
}


/*
 * Whether "r" is linked in "queue".
 */

static nxt_bool_t
nxt_router_app_timeout_test_linked(nxt_queue_t *queue, nxt_http_request_t *r)
{
    nxt_queue_link_t  *link;

    for (link = nxt_queue_first(queue);
         link != nxt_queue_tail(queue);
         link = nxt_queue_next(link))
    {
        if (link == &r->app_link) {
            return 1;
        }
    }

    return 0;
}


/*
 * What a worker does with a queue item, from nxt_unit_app_queue_recv():
 * dequeue it and claim it with the same CAS the router's retraction uses,
 * before its slot goes back to the free list.  Answers whether this side
 * won.
 */

static nxt_bool_t
nxt_router_app_timeout_test_claim(nxt_app_queue_t *queue)
{
    uint32_t    cookie;
    ssize_t     size;
    nxt_bool_t  claimed;
    uint8_t     rbuf[NXT_APP_QUEUE_MSG_SIZE];

    size = nxt_app_queue_recv_claim(queue, rbuf, &cookie, &claimed);

    if (size < (ssize_t) sizeof(nxt_port_msg_t)) {
        return 0;
    }

    return claimed;
}


/*
 * A request in the state nxt_router_app_port_get() leaves behind: its message
 * in the shared port queue, itself parked in ack_waiting_req with no worker,
 * and the deadline armed.  Each leg gets its own request, because the unlink
 * that ends one leaves that request's timer armed for the pool release.
 *
 * With "rpc_port", the RPC is registered there the way
 * nxt_router_process_http_request() does it, and the stream comes from the
 * registration.  Without it, nothing is registered for "stream".
 */

static nxt_int_t
nxt_router_app_timeout_test_arm(nxt_task_t *task, nxt_event_engine_t *engine,
    nxt_mp_t *mp, nxt_app_t *app, nxt_port_t *rpc_port, uint32_t stream,
    nxt_router_app_timeout_test_req_t *t)
{
    int                      notify;
    nxt_buf_t                *header, *body;
    nxt_http_request_t       *r;
    nxt_socket_conf_t        *skcf;
    nxt_router_conf_t        *rtcf;
    nxt_request_rpc_data_t   *req_rpc_data;
    nxt_socket_conf_joint_t  *joint;

    struct {
        nxt_port_msg_t       pm;
        nxt_port_mmap_msg_t  mm;
    } nxt_packed msg;

    r = nxt_mp_zalloc(mp, sizeof(nxt_http_request_t));
    header = nxt_mp_zalloc(mp, sizeof(nxt_buf_t));
    body = nxt_mp_zalloc(mp, sizeof(nxt_buf_t));
    joint = nxt_mp_zalloc(mp, sizeof(nxt_socket_conf_joint_t));
    skcf = nxt_mp_zalloc(mp, sizeof(nxt_socket_conf_t));
    rtcf = nxt_mp_zalloc(mp, sizeof(nxt_router_conf_t));

    if (rpc_port != NULL) {
        req_rpc_data = nxt_router_test_request_rpc_register(task, rpc_port);

    } else {
        req_rpc_data = nxt_mp_zalloc(mp, sizeof(nxt_request_rpc_data_t));
    }

    if (nxt_slow_path(r == NULL || req_rpc_data == NULL
                      || header == NULL || body == NULL
                      || joint == NULL || skcf == NULL || rtcf == NULL))
    {
        return NXT_ERROR;
    }

    r->mem_pool = mp;
    r->engine = engine;

    /* As nxt_router_process_http_request() sets it. */
    r->err_work.handler = nxt_router_test_http_request_error;
    r->err_work.task = &engine->task;
    r->err_work.obj = r;

    /* See the file comment: keeps the 503 out of the protocol layer. */
    r->proto.any = NULL;

    if (rpc_port != NULL) {
        skcf->router_conf = rtcf;
        joint->socket_conf = skcf;
        r->conf = joint;

        stream = nxt_port_rpc_ex_stream(req_rpc_data);

        /* Known now, so that a failure below can cancel it. */
        t->stream = stream;

    } else {
        r->header_sent = 1;
    }

    r->timer.task = &engine->task;
    r->timer.work_queue = &engine->fast_work_queue;
    r->timer.log = engine->task.log;
    r->timer.bias = NXT_TIMER_DEFAULT_BIAS;
    r->timer_data = req_rpc_data;

    r->req_rpc_data = req_rpc_data;

    req_rpc_data->stream = stream;
    req_rpc_data->queue_number = 1;
    req_rpc_data->app = app;
    req_rpc_data->request = r;
    req_rpc_data->msg_info.body_fd = -1;

    /* The registration is cancelled at the unlink, as in the router. */
    req_rpc_data->rpc_cancel = (rpc_port != NULL);

    /*
     * The message chain nxt_router_app_prepare_request() leaves behind: the
     * header buffer that went through the queue, marked sent, and the body
     * behind it, which nxt_router_req_headers_ack_handler() sends only once a
     * worker acknowledges.
     */

    header->completion_handler = nxt_router_app_timeout_test_completion;
    header->is_port_mmap_sent = 1;
    header->next = body;

    body->completion_handler = nxt_router_app_timeout_test_completion;

    req_rpc_data->msg_info.buf = header;

    nxt_memzero(&msg, sizeof(msg));
    msg.pm.stream = stream;
    msg.pm.type = NXT_PORT_MSG_REQ_HEADERS;
    msg.pm.mmap = 1;

    if (nxt_slow_path(nxt_app_queue_send(app->shared_port->queue, &msg,
                          sizeof(msg), stream, &notify,
                          &req_rpc_data->msg_info.tracking_cookie) != NXT_OK))
    {
        return NXT_ERROR;
    }

    /*
     * The production call parks the request, retains its pool, takes a use
     * of the shared port and arms the deadline: with "timeout": 0 that is
     * NXT_APP_ACK_TIMEOUT.  "max_processes" is 0, so it starts no process.
     */
    nxt_router_test_app_port_get(task, app, req_rpc_data);

    t->r = r;
    t->req_rpc_data = req_rpc_data;
    t->header = header;
    t->body = body;
    t->stream = stream;

    return NXT_OK;
}


/*
 * A message from the worker for "stream", through the RPC dispatch of the
 * engine port.
 */

static void
nxt_router_app_timeout_test_late(nxt_task_t *task, nxt_port_t *port,
    uint32_t stream, nxt_uint_t type, nxt_bool_t last)
{
    nxt_port_recv_msg_t  msg;

    nxt_memzero(&msg, sizeof(nxt_port_recv_msg_t));

    msg.fd[0] = -1;
    msg.fd[1] = -1;
    msg.port = port;

    msg.port_msg.stream = stream;
    msg.port_msg.pid = nxt_pid;
    msg.port_msg.type = type;
    msg.port_msg.last = last;

    nxt_port_rpc_handler(task, &msg);
}


/*
 * The headers of a 101 response from the worker for "stream", through the
 * same dispatch.
 */

static nxt_int_t
nxt_router_app_timeout_test_upgrade(nxt_task_t *task, nxt_mp_t *mp,
    nxt_port_t *port, uint32_t stream, nxt_bool_t last)
{
    nxt_buf_t            *b;
    nxt_unit_response_t  *resp;
    nxt_port_recv_msg_t  msg;

    b = nxt_buf_mem_alloc(mp, sizeof(nxt_unit_response_t), 0);
    if (nxt_slow_path(b == NULL)) {
        return NXT_ERROR;
    }

    b->completion_handler = nxt_router_app_timeout_test_completion;

    resp = (nxt_unit_response_t *) b->mem.free;
    nxt_memzero(resp, sizeof(nxt_unit_response_t));
    resp->status = NXT_HTTP_SWITCHING_PROTOCOLS;
    b->mem.free += sizeof(nxt_unit_response_t);

    nxt_memzero(&msg, sizeof(nxt_port_recv_msg_t));

    msg.fd[0] = -1;
    msg.fd[1] = -1;
    msg.port = port;
    msg.buf = b;
    msg.size = sizeof(nxt_unit_response_t);

    msg.port_msg.stream = stream;
    msg.port_msg.pid = nxt_pid;
    msg.port_msg.type = _NXT_PORT_MSG_DATA;
    msg.port_msg.last = last;

    nxt_port_rpc_handler(task, &msg);

    return NXT_OK;
}


/*
 * The reply to a process start: the process of "port" announces itself for
 * a start of "generation".  Answers the type of the message the router
 * wrote back to it, -1 for none, or -2 when no socket pair could be made.
 * The port writes to the socket pair, as in
 * src/test/nxt_router_start_proto_gone_test.c.
 */

static nxt_int_t
nxt_router_app_timeout_test_ready(nxt_task_t *task, nxt_event_engine_t *engine,
    nxt_app_t *app, nxt_port_t *port, uint32_t generation)
{
    ssize_t  n;
    int      pair[2];
    uint8_t  block[256];

    if (nxt_slow_path(socketpair(AF_UNIX, SOCK_DGRAM, 0, pair) != 0)) {
        return -2;
    }

    port->pair[0] = -1;
    port->pair[1] = -1;
    port->socket.fd = pair[1];
    port->socket.task = task;
    port->socket.log = task->log;
    port->socket.write_ready = 1;
    port->socket.write = NXT_EVENT_INACTIVE;
    port->max_size = 1024;

    nxt_router_test_app_port_ready(task, app, port, generation);
    nxt_router_app_timeout_test_run_posted(task, engine);

    n = recv(pair[0], block, sizeof(block), MSG_DONTWAIT);

    port->socket.fd = -1;

    nxt_fd_close(pair[0]);
    nxt_fd_close(pair[1]);

    if (n < (ssize_t) sizeof(nxt_port_msg_t)) {
        return -1;
    }

    return ((nxt_port_msg_t *) block)->type;
}


nxt_int_t
nxt_router_app_timeout_test(nxt_thread_t *thr)
{
    nxt_mp_t                           *mp, *req_mp;
    nxt_app_t                          *app;
    nxt_buf_t                          *last;
    nxt_int_t                          ret;
    nxt_task_t                         *task;
    nxt_port_t                         *shared_port, *engine_port;
    nxt_atomic_t                       engine_port_use;
    nxt_bool_t                         app_mutex, timers;
    nxt_runtime_t                      *rt, *saved_rt;
    nxt_app_queue_t                    *queue;
    nxt_event_engine_t                 engine, *saved_engine;
    nxt_router_app_timeout_test_req_t  claimed, unclaimed, skipped, untimed;
    nxt_router_app_timeout_test_req_t  acked, upgraded, requeued, taken, lost;
    nxt_router_app_timeout_test_req_t  raced;
    nxt_port_t                         *dead_port, *exit_port, *old_port;
    uint32_t                           cookie;
    uint8_t                            rbuf[NXT_APP_QUEUE_MSG_SIZE];
    nxt_port_t                         *worker_port, *freed_port;
    nxt_port_t                         *ready_port;
    nxt_bool_t                         worker_hashed, settled, waits;
    nxt_atomic_t                       app_use, resend_use, hash_count;
    nxt_uint_t                         n, live;
    nxt_int_t                          reply;
    nxt_log_t                          engine_log;
    nxt_app_joint_t                    joint;
    nxt_process_t                      old_process;

    nxt_thread_time_update(thr);
    nxt_log_error(NXT_LOG_NOTICE, thr->log, "router app timeout test started");

    ret = NXT_ERROR;
    shared_port = NULL;
    engine_port = NULL;
    claimed.stream = 0;
    untimed.stream = 0;
    acked.stream = 0;
    upgraded.stream = 0;
    requeued.stream = 0;
    taken.stream = 0;
    lost.stream = 0;
    dead_port = NULL;
    worker_port = NULL;
    worker_hashed = 0;
    req_mp = NULL;
    app_mutex = 0;
    timers = 0;
    app = &nxt_router_app_timeout_test_app;

    task = thr->task;
    task->thread = thr;

    saved_rt = thr->runtime;
    saved_engine = thr->engine;

    if (nxt_slow_path(nxt_port_rpc_init() != NXT_OK)) {
        return NXT_ERROR;
    }

    mp = nxt_mp_create(1024, 128, 256, 32);
    if (nxt_slow_path(mp == NULL)) {
        return NXT_ERROR;
    }

    rt = nxt_mp_zalloc(mp, sizeof(nxt_runtime_t));
    queue = nxt_mp_zalloc(mp, sizeof(nxt_app_queue_t));
    if (nxt_slow_path(rt == NULL || queue == NULL)) {
        nxt_mp_destroy(mp);
        return NXT_ERROR;
    }

    rt->mem_pool = mp;

    if (nxt_slow_path(nxt_thread_mutex_create(&rt->processes_mutex) != NXT_OK))
    {
        nxt_mp_destroy(mp);
        return NXT_ERROR;
    }

    nxt_memzero(&engine, sizeof(engine));
    nxt_work_queue_cache_create(&engine.work_queue_cache, 1024);
    engine.fast_work_queue.cache = &engine.work_queue_cache;
    nxt_work_queue_name(&engine.fast_work_queue, "fast");
    engine.mem_pool = mp;

    /*
     * The deadline runs on the engine's own task, as it does in the router.
     * Its log counts the alerts.
     */

    engine_log = *thr->log;
    engine_log.handler = nxt_router_app_timeout_test_log;

    engine.task.thread = thr;
    engine.task.log = &engine_log;
    engine.event.signal = nxt_router_app_timeout_test_signal;

    /*
     * Real timer machinery: the re-arm under test is an nxt_timer_add() from
     * inside the timer's own handler, and a memzero'd nxt_timers_t would let a
     * re-arm that never lands look correct.
     */

    if (nxt_slow_path(nxt_timers_init(&engine.timers, 64) != NXT_OK)) {
        goto done;
    }

    timers = 1;

    thr->runtime = rt;
    thr->engine = &engine;
    rt->main_engine = &engine;

    /* The port every worker of the application reads, and its queue. */

    shared_port = nxt_port_new(task, NXT_SHARED_PORT_ID, nxt_pid,
                               NXT_PROCESS_APP);
    if (nxt_slow_path(shared_port == NULL)) {
        goto done;
    }

    shared_port->pair[0] = -1;
    shared_port->pair[1] = -1;
    shared_port->socket.fd = -1;
    shared_port->queue_fd = -1;

    nxt_app_queue_init(queue);
    shared_port->queue = queue;

    /*
     * The engine port, where the router registers the RPC of a request.
     * Nothing reads it.  A registration needs a socket pair, and the release
     * at the end needs the pair closed.
     */

    engine_port = nxt_port_new(task, 1, nxt_pid, NXT_PROCESS_ROUTER);
    if (nxt_slow_path(engine_port == NULL)) {
        goto done;
    }

    engine_port->pair[0] = -1;
    engine_port->pair[1] = -1;
    engine_port->socket.fd = -1;

    if (nxt_slow_path(socketpair(AF_UNIX, SOCK_DGRAM, 0, engine_port->pair)
                      != 0))
    {
        engine_port->pair[0] = -1;
        engine_port->pair[1] = -1;
        goto done;
    }

    engine.port = engine_port;

    nxt_memzero(app, sizeof(nxt_app_t));

    if (nxt_slow_path(nxt_thread_mutex_create(&app->mutex) != NXT_OK)) {
        goto done;
    }

    app_mutex = 1;

    nxt_queue_init(&app->ports);
    nxt_queue_init(&app->spare_ports);
    nxt_queue_init(&app->idle_ports);
    nxt_queue_init(&app->ack_waiting_req);
    nxt_queue_init(&app->requeue_req);

    nxt_str_set(&app->name, "app-timeout-test");

    app->shared_port = shared_port;
    app->timeout = 1000;
    app->processes = 1;

    /* Never reached by the releases below, so the deadline cannot free it. */
    app->use_count = 16;

    /*
     * The pool the requests live in.  Retained beyond what the legs release,
     * so nothing frees a request out from under the assertions that follow:
     * one retain for each of the eleven requests that the legs arm.
     */

    req_mp = nxt_mp_create(1024, 128, 256, 32);
    if (nxt_slow_path(req_mp == NULL)) {
        goto done;
    }

    for (n = 0; n < 11; n++) {
        nxt_mp_retain(req_mp);
    }

    /*
     * Leg 1: a worker claims the slot before the deadline fires.  The
     * retraction inside the handler must lose, and the handler must then leave
     * the request alone.
     */

    if (nxt_slow_path(nxt_router_app_timeout_test_arm(task, &engine, req_mp,
                                                      app, engine_port, 0,
                                                      &claimed)
                      != NXT_OK))
    {
        nxt_log_error(NXT_LOG_NOTICE, thr->log,
                      "router app timeout test: could not arm a request");
        goto done;
    }

    if (nxt_slow_path(!nxt_router_app_timeout_test_claim(queue))) {
        nxt_log_error(NXT_LOG_NOTICE, thr->log,
                      "router app timeout test: the worker could not claim "
                      "the queued message");
        goto done;
    }

    nxt_router_app_timeout_test_completions = 0;
    nxt_router_app_timeout_test_alerts = 0;

    nxt_router_app_timeout_test_tick(task, &engine, app->timeout);

    if (claimed.req_rpc_data->msg_info.cancel != NXT_MSG_CLAIMED) {
        nxt_log_error(NXT_LOG_NOTICE, thr->log,
                      "router app timeout test: the deadline did not see the "
                      "claim (cancel %d)",
                      (int) claimed.req_rpc_data->msg_info.cancel);
        goto done;
    }

    if (claimed.r->claimed_queue != 1) {
        nxt_log_error(NXT_LOG_NOTICE, thr->log,
                      "router app timeout test: the deadline did not tell the "
                      "application which queue the claim is from (%uD)",
                      claimed.r->claimed_queue);
        goto done;
    }

    if (claimed.r->status != 0 || claimed.r->req_rpc_data == NULL) {
        nxt_log_error(NXT_LOG_NOTICE, thr->log,
                      "router app timeout test: a claimed request was "
                      "answered (status %d, rpc data %p)",
                      (int) claimed.r->status, claimed.r->req_rpc_data);
        goto done;
    }

    if (claimed.req_rpc_data->msg_info.buf != claimed.header
        || claimed.header->next != claimed.body
        || nxt_router_app_timeout_test_completions != 0)
    {
        nxt_log_error(NXT_LOG_NOTICE, thr->log,
                      "router app timeout test: the message of a claimed "
                      "request was completed (%ui buffers), so the "
                      "acknowledgement has no body left to send",
                      nxt_router_app_timeout_test_completions);
        goto done;
    }

    if (!claimed.r->timer.enabled || nxt_router_app_timeout_test_alerts != 1)
    {
        nxt_log_error(NXT_LOG_NOTICE, thr->log,
                      "router app timeout test: the first expiry of a claimed "
                      "request with no acknowledgement did not alert once "
                      "and re-arm (enabled %d, %ui alerts)",
                      (int) claimed.r->timer.enabled,
                      nxt_router_app_timeout_test_alerts);
        goto done;
    }

    /*
     * Leg 2: the acknowledgement does not come.  The second expiry answers
     * 503 and unlinks, as for a request that a worker acknowledged and runs
     * too long.
     */

    engine_port_use = engine_port->use_count;

    nxt_router_app_timeout_test_tick(task, &engine, app->timeout);

    if (claimed.r->status != NXT_HTTP_SERVICE_UNAVAILABLE
        || claimed.r->req_rpc_data != NULL)
    {
        nxt_log_error(NXT_LOG_NOTICE, thr->log,
                      "router app timeout test: the second expiry of a "
                      "claimed request with no acknowledgement did not "
                      "answer 503 (status %d, rpc data %p)",
                      (int) claimed.r->status, claimed.r->req_rpc_data);
        goto done;
    }

    /*
     * The retraction lost, so the worker owns the chunk of the headers and
     * can still read it.  The body was never sent, so it is the router's to
     * free.
     */

    if (nxt_router_app_timeout_test_completions != 2
        || claimed.header->is_port_mmap_sent != 1)
    {
        nxt_log_error(NXT_LOG_NOTICE, thr->log,
                      "router app timeout test: the 503 did not leave the "
                      "headers to the worker (%ui buffers, sent %d)",
                      nxt_router_app_timeout_test_completions,
                      (int) claimed.header->is_port_mmap_sent);
        goto done;
    }

    /*
     * The unlink cancelled the RPC, and the registration gave back its
     * reference to the port.  A registration that stays has nothing to free
     * it when the worker never answers.
     */

    if (engine_port->use_count != engine_port_use - 1
        || nxt_router_app_timeout_test_alerts != 1)
    {
        nxt_log_error(NXT_LOG_NOTICE, thr->log,
                      "router app timeout test: the 503 kept the RPC, or "
                      "alerted again (port use %uD, expected %uD, %ui alerts)",
                      (uint32_t) engine_port->use_count,
                      (uint32_t) (engine_port_use - 1),
                      nxt_router_app_timeout_test_alerts);
        goto done;
    }

    /*
     * The worker acknowledges and answers after all.  Both messages find no
     * handler and are dropped: the request is answered already.
     */

    nxt_router_app_timeout_test_late(task, engine_port, claimed.stream,
                                     _NXT_PORT_MSG_REQ_HEADERS_ACK, 0);

    nxt_router_app_timeout_test_late(task, engine_port, claimed.stream,
                                     _NXT_PORT_MSG_DATA, 1);

    if (engine_port->use_count != engine_port_use - 1
        || claimed.r->status != NXT_HTTP_SERVICE_UNAVAILABLE
        || claimed.r->req_rpc_data != NULL
        || nxt_router_app_timeout_test_completions != 2)
    {
        nxt_log_error(NXT_LOG_NOTICE, thr->log,
                      "router app timeout test: a late acknowledgement or "
                      "response was not dropped (port use %uD, expected %uD, "
                      "status %d, %ui buffers)",
                      (uint32_t) engine_port->use_count,
                      (uint32_t) (engine_port_use - 1),
                      (int) claimed.r->status,
                      nxt_router_app_timeout_test_completions);
        goto done;
    }

    claimed.stream = 0;

    nxt_router_app_timeout_test_tick(task, &engine, 2 * app->timeout);

    /*
     * Leg 3: the control.  Nobody claims this one, so the retraction wins and
     * the deadline answers at once -- the behaviour the fix must not change.
     */

    if (nxt_slow_path(nxt_router_app_timeout_test_arm(task, &engine, req_mp,
                                                      app, NULL, 0x4322,
                                                      &unclaimed)
                      != NXT_OK))
    {
        nxt_log_error(NXT_LOG_NOTICE, thr->log,
                      "router app timeout test: could not arm a request");
        goto done;
    }

    nxt_router_app_timeout_test_completions = 0;

    nxt_router_app_timeout_test_tick(task, &engine, app->timeout);

    if (unclaimed.req_rpc_data->msg_info.cancel != NXT_MSG_RETRACTED
        || unclaimed.r->error == 0 || unclaimed.r->req_rpc_data != NULL)
    {
        nxt_log_error(NXT_LOG_NOTICE, thr->log,
                      "router app timeout test: an unclaimed request was not "
                      "answered (cancel %d, error %d)",
                      (int) unclaimed.req_rpc_data->msg_info.cancel,
                      (int) unclaimed.r->error);
        goto done;
    }

    if (nxt_router_app_timeout_test_completions != 2
        || unclaimed.header->is_port_mmap_sent != 0)
    {
        nxt_log_error(NXT_LOG_NOTICE, thr->log,
                      "router app timeout test: a retracted message did not "
                      "give its shared memory back (%ui buffers, sent %d)",
                      nxt_router_app_timeout_test_completions,
                      (int) unclaimed.header->is_port_mmap_sent);
        goto done;
    }

    /*
     * The park's queue membership is tracked by the atomic flag on the rpc
     * data.  The unlink must have removed the request from ack_waiting_req
     * and cleared the flag; a skipped removal leaves the request linked and
     * its pool reference unreleased.
     */

    if (!nxt_queue_is_empty(&app->ack_waiting_req)) {
        nxt_log_error(NXT_LOG_NOTICE, thr->log,
                      "router app timeout test: an unlinked request is still "
                      "in ack_waiting_req");
        goto done;
    }

    if (nxt_atomic_load(&unclaimed.req_rpc_data->app_linked) != 0) {
        nxt_log_error(NXT_LOG_NOTICE, thr->log,
                      "router app timeout test: the unlink left the request "
                      "marked as parked");
        goto done;
    }

    /*
     * The retraction has to be real, not just reported: a worker reaching the
     * item now must find it cancelled and skip it, which is what
     * nxt_unit_app_queue_recv() does with a CAS that answers false.
     */

    if (nxt_router_app_timeout_test_claim(queue)) {
        nxt_log_error(NXT_LOG_NOTICE, thr->log,
                      "router app timeout test: a worker still claimed a "
                      "retracted message");
        goto done;
    }

    /*
     * The unlink's other branch.  The request is armed like the control
     * above, then unparked with the helper the acknowledgement calls, so the
     * deadline meets a flag that is already clear and the unlink takes no
     * lock and releases nothing.  This is the leg that pins the
     * acknowledgement's clear -- nothing above tests the flag's second
     * transition -- and the only exercise of the skip branch, which no
     * assertion can see: both branches leave the same state, by design.
     */

    if (nxt_slow_path(nxt_router_app_timeout_test_arm(task, &engine, req_mp,
                                                      app, NULL, 0x4323,
                                                      &skipped)
                      != NXT_OK))
    {
        nxt_log_error(NXT_LOG_NOTICE, thr->log,
                      "router app timeout test: could not arm a request");
        goto done;
    }

    nxt_thread_mutex_lock(&app->mutex);

    if (!nxt_router_app_request_unpark(&skipped.r->app_link,
                                       skipped.req_rpc_data))
    {
        nxt_thread_mutex_unlock(&app->mutex);

        nxt_log_error(NXT_LOG_NOTICE, thr->log,
                      "router app timeout test: a parked request was not "
                      "linked");
        goto done;
    }

    nxt_thread_mutex_unlock(&app->mutex);

    if (nxt_atomic_load(&skipped.req_rpc_data->app_linked) != 0) {
        nxt_log_error(NXT_LOG_NOTICE, thr->log,
                      "router app timeout test: the acknowledgement left the "
                      "request marked as parked");
        goto done;
    }

    nxt_router_app_timeout_test_completions = 0;

    nxt_router_app_timeout_test_tick(task, &engine, app->timeout);

    if (skipped.req_rpc_data->msg_info.cancel != NXT_MSG_RETRACTED
        || skipped.r->error == 0 || skipped.r->req_rpc_data != NULL)
    {
        nxt_log_error(NXT_LOG_NOTICE, thr->log,
                      "router app timeout test: a request whose flag was "
                      "already clear was not answered (cancel %d, error %d)",
                      (int) skipped.req_rpc_data->msg_info.cancel,
                      (int) skipped.r->error);
        goto done;
    }

    if (nxt_router_app_timeout_test_completions != 2
        || skipped.header->is_port_mmap_sent != 0)
    {
        nxt_log_error(NXT_LOG_NOTICE, thr->log,
                      "router app timeout test: a retracted message did not "
                      "give its shared memory back (%ui buffers, sent %d)",
                      nxt_router_app_timeout_test_completions,
                      (int) skipped.header->is_port_mmap_sent);
        goto done;
    }

    if (!nxt_queue_is_empty(&app->ack_waiting_req)
        || nxt_atomic_load(&skipped.req_rpc_data->app_linked) != 0)
    {
        nxt_log_error(NXT_LOG_NOTICE, thr->log,
                      "router app timeout test: the skip branch disturbed "
                      "the queue or the flag");
        goto done;
    }

    /*
     * Leg 5: "timeout": 0 (#665).  A request still in the queue is left
     * there at every expiry of the acknowledgement deadline.  Once a worker
     * takes it and never acknowledges, it is answered 503 like a claimed
     * request under a timeout: an alert, then the answer, and the unlink
     * gives back the reference to the application that keeps its prototype
     * from being told to quit.
     */

    app->timeout = 0;

    if (nxt_slow_path(nxt_router_app_timeout_test_arm(task, &engine, req_mp,
                                                      app, engine_port, 0,
                                                      &untimed)
                      != NXT_OK))
    {
        nxt_log_error(NXT_LOG_NOTICE, thr->log,
                      "router app timeout test: could not arm a request");
        goto done;
    }

    nxt_router_app_timeout_test_completions = 0;
    nxt_router_app_timeout_test_alerts = 0;
    app_use = app->use_count;

    nxt_router_app_timeout_test_tick(task, &engine, NXT_APP_ACK_TIMEOUT);
    nxt_router_app_timeout_test_tick(task, &engine, NXT_APP_ACK_TIMEOUT);

    if (untimed.req_rpc_data->msg_info.cancel != NXT_MSG_QUEUED
        || untimed.r->status != 0 || untimed.r->req_rpc_data == NULL
        || nxt_router_app_timeout_test_alerts != 0
        || nxt_router_app_timeout_test_completions != 0)
    {
        nxt_log_error(NXT_LOG_NOTICE, thr->log,
                      "router app timeout test: with no timeout, a queued "
                      "request was not left waiting (cancel %d, status %d, "
                      "%ui alerts)",
                      (int) untimed.req_rpc_data->msg_info.cancel,
                      (int) untimed.r->status,
                      nxt_router_app_timeout_test_alerts);
        goto done;
    }

    /* Retracted messages of earlier legs come first; a worker skips them. */

    for (n = 0; n < 8; n++) {
        if (nxt_router_app_timeout_test_claim(queue)) {
            break;
        }
    }

    if (nxt_slow_path(n == 8)) {
        nxt_log_error(NXT_LOG_NOTICE, thr->log,
                      "router app timeout test: the worker could not claim "
                      "the queued message");
        goto done;
    }

    nxt_router_app_timeout_test_tick(task, &engine, NXT_APP_ACK_TIMEOUT);

    if (untimed.req_rpc_data->msg_info.cancel != NXT_MSG_CLAIMED
        || untimed.r->status != 0 || untimed.r->req_rpc_data == NULL
        || nxt_router_app_timeout_test_alerts != 1)
    {
        nxt_log_error(NXT_LOG_NOTICE, thr->log,
                      "router app timeout test: with no timeout, the first "
                      "expiry after a claim did not alert and wait (cancel "
                      "%d, status %d, %ui alerts)",
                      (int) untimed.req_rpc_data->msg_info.cancel,
                      (int) untimed.r->status,
                      nxt_router_app_timeout_test_alerts);
        goto done;
    }

    nxt_router_app_timeout_test_tick(task, &engine, NXT_APP_ACK_TIMEOUT);

    if (untimed.r->status != NXT_HTTP_SERVICE_UNAVAILABLE
        || untimed.r->req_rpc_data != NULL
        || app->use_count != app_use - 1
        || engine_port->use_count != engine_port_use - 1)
    {
        nxt_log_error(NXT_LOG_NOTICE, thr->log,
                      "router app timeout test: with no timeout, a claimed "
                      "request with no acknowledgement was not answered 503 "
                      "or kept the application (status %d, app use %uD, "
                      "expected %uD)",
                      (int) untimed.r->status, (uint32_t) app->use_count,
                      (uint32_t) (app_use - 1));
        goto done;
    }

    untimed.stream = 0;

    nxt_router_app_timeout_test_tick(task, &engine, 2 * NXT_APP_ACK_TIMEOUT);

    /*
     * Leg 6: "timeout": 0, and a worker claims the request and acknowledges
     * it.  The acknowledgement disarms the deadline: after it nothing bounds
     * how long the application takes.  A deadline left armed would find the
     * request on the worker's port, not queued, and answer it 503 while the
     * worker still runs it.
     *
     * The worker port is the one nxt_router_req_headers_ack_handler() finds
     * in app->port_hash by the sender's pid.  It has no socket, so the
     * request carries no body to send after the acknowledgement.
     */

    worker_port = nxt_port_new(task, 0, nxt_pid, NXT_PROCESS_APP);
    if (nxt_slow_path(worker_port == NULL)) {
        goto done;
    }

    worker_port->pair[0] = -1;
    worker_port->pair[1] = -1;
    worker_port->socket.fd = -1;
    worker_port->app = app;
    worker_port->main_app_port = worker_port;

    if (nxt_slow_path(nxt_port_hash_add(&app->port_hash, worker_port)
                      != NXT_OK))
    {
        goto done;
    }

    worker_hashed = 1;

    if (nxt_slow_path(nxt_router_app_timeout_test_arm(task, &engine, req_mp,
                                                      app, engine_port, 0,
                                                      &acked)
                      != NXT_OK))
    {
        nxt_log_error(NXT_LOG_NOTICE, thr->log,
                      "router app timeout test: could not arm a request");
        goto done;
    }

    acked.header->next = NULL;

    for (n = 0; n < 8; n++) {
        if (nxt_router_app_timeout_test_claim(queue)) {
            break;
        }
    }

    if (nxt_slow_path(n == 8)) {
        nxt_log_error(NXT_LOG_NOTICE, thr->log,
                      "router app timeout test: the worker could not claim "
                      "the queued message");
        goto done;
    }

    nxt_router_app_timeout_test_completions = 0;
    nxt_router_app_timeout_test_alerts = 0;

    nxt_router_app_timeout_test_late(task, engine_port, acked.stream,
                                     _NXT_PORT_MSG_REQ_HEADERS_ACK, 0);

    if (acked.req_rpc_data->app_port != worker_port) {
        nxt_log_error(NXT_LOG_NOTICE, thr->log,
                      "router app timeout test: with no timeout, the "
                      "acknowledgement did not reach the worker port");
        goto done;
    }

    app_use = app->use_count;
    engine_port_use = engine_port->use_count;

    nxt_router_app_timeout_test_tick(task, &engine, 2 * NXT_APP_ACK_TIMEOUT);

    if (acked.r->status != 0 || acked.r->req_rpc_data == NULL
        || acked.r->timer.enabled
        || nxt_router_app_timeout_test_alerts != 0
        || nxt_router_app_timeout_test_completions != 0
        || app->use_count != app_use
        || engine_port->use_count != engine_port_use)
    {
        nxt_log_error(NXT_LOG_NOTICE, thr->log,
                      "router app timeout test: with no timeout, an "
                      "acknowledged request was not left to the worker "
                      "(status %d, timer %d, %ui alerts, %ui completions)",
                      (int) acked.r->status, (int) acked.r->timer.enabled,
                      nxt_router_app_timeout_test_alerts,
                      nxt_router_app_timeout_test_completions);
        goto done;
    }

    /* The worker goes away: its error answers the request and unlinks it. */

    nxt_router_app_timeout_test_late(task, engine_port, acked.stream,
                                     _NXT_PORT_MSG_RPC_ERROR, 1);

    if (acked.r->status != NXT_HTTP_SERVICE_UNAVAILABLE
        || acked.r->req_rpc_data != NULL)
    {
        nxt_log_error(NXT_LOG_NOTICE, thr->log,
                      "router app timeout test: the worker's error did not "
                      "answer the acknowledged request (status %d)",
                      (int) acked.r->status);
        goto done;
    }

    acked.stream = 0;

    /*
     * An upgrade that comes before the acknowledgement is not an answer:
     * the session belongs to no worker port yet.  The request gets 503 and
     * no session is counted.  The same holds for an upgrade in the last
     * message, where the request has left its port already.  The error
     * response ends with r->last, so it must be back in place, and not
     * completed yet: the three completions are the two buffers of the
     * request and the one of the response.  The shared port is its own main
     * port here, so that a session counted on it is seen below.
     */

    shared_port->main_app_port = shared_port;

    for (n = 0; n < 2; n++) {
        if (nxt_slow_path(nxt_router_app_timeout_test_arm(task, &engine,
                                                          req_mp, app,
                                                          engine_port, 0,
                                                          &upgraded)
                          != NXT_OK))
        {
            nxt_log_error(NXT_LOG_NOTICE, thr->log,
                          "router app timeout test: could not arm a request");
            goto done;
        }

        if (nxt_slow_path(!nxt_router_app_timeout_test_claim(queue))) {
            nxt_log_error(NXT_LOG_NOTICE, thr->log,
                          "router app timeout test: the worker could not "
                          "claim the queued message");
            goto done;
        }

        last = nxt_buf_sync_alloc(req_mp, NXT_BUF_SYNC_LAST);
        if (nxt_slow_path(last == NULL)) {
            goto done;
        }

        last->completion_handler = nxt_router_app_timeout_test_completion;

        upgraded.r->last = last;
        upgraded.r->websocket_handshake = 1;

        nxt_router_app_timeout_test_completions = 0;
        nxt_router_app_timeout_test_alerts = 0;

        if (nxt_slow_path(nxt_router_app_timeout_test_upgrade(&engine.task,
                                              req_mp, engine_port,
                                              upgraded.stream, n)
                          != NXT_OK))
        {
            goto done;
        }

        if (upgraded.r->status != NXT_HTTP_SERVICE_UNAVAILABLE
            || upgraded.r->req_rpc_data != NULL
            || upgraded.r->websocket_upgrade
            || upgraded.r->last != last
            || upgraded.r->out != NULL
            || shared_port->active_websockets != 0
            || app->active_requests != 0
            || nxt_router_app_timeout_test_completions != 3
            || nxt_router_app_timeout_test_alerts != 1)
        {
            nxt_log_error(NXT_LOG_NOTICE, thr->log,
                          "router app timeout test: an upgrade before the "
                          "acknowledgement was not refused (last %ui, "
                          "status %d, %uD sessions, %uA requests, "
                          "%ui completions, %ui alerts, r->last %p)",
                          n, (int) upgraded.r->status,
                          shared_port->active_websockets,
                          app->active_requests,
                          nxt_router_app_timeout_test_completions,
                          nxt_router_app_timeout_test_alerts,
                          upgraded.r->last);
            goto done;
        }

        upgraded.stream = 0;
    }

    shared_port->main_app_port = NULL;

    /*
     * After the acknowledgement the same response is accepted, and the worker
     * port counts the session until the request ends.
     */

    if (nxt_slow_path(nxt_router_app_timeout_test_arm(task, &engine, req_mp,
                                                      app, engine_port, 0,
                                                      &upgraded)
                      != NXT_OK))
    {
        nxt_log_error(NXT_LOG_NOTICE, thr->log,
                      "router app timeout test: could not arm a request");
        goto done;
    }

    upgraded.header->next = NULL;
    upgraded.r->websocket_handshake = 1;

    if (nxt_slow_path(!nxt_router_app_timeout_test_claim(queue))) {
        nxt_log_error(NXT_LOG_NOTICE, thr->log,
                      "router app timeout test: the worker could not claim "
                      "the queued message");
        goto done;
    }

    nxt_router_app_timeout_test_alerts = 0;

    nxt_router_app_timeout_test_late(task, engine_port, upgraded.stream,
                                     _NXT_PORT_MSG_REQ_HEADERS_ACK, 0);

    if (nxt_slow_path(nxt_router_app_timeout_test_upgrade(&engine.task,
                                              req_mp, engine_port,
                                              upgraded.stream, 0)
                      != NXT_OK))
    {
        goto done;
    }

    if (upgraded.r->status != NXT_HTTP_SWITCHING_PROTOCOLS
        || upgraded.r->req_rpc_data == NULL
        || !upgraded.r->websocket_upgrade
        || worker_port->active_websockets != 1
        || worker_port->active_requests != 0
        || nxt_router_app_timeout_test_alerts != 0)
    {
        nxt_log_error(NXT_LOG_NOTICE, thr->log,
                      "router app timeout test: an upgrade after the "
                      "acknowledgement was not accepted (status %d, "
                      "%uD sessions, %uD requests, %ui alerts)",
                      (int) upgraded.r->status,
                      worker_port->active_websockets,
                      worker_port->active_requests,
                      nxt_router_app_timeout_test_alerts);
        goto done;
    }

    nxt_router_app_timeout_test_late(task, engine_port, upgraded.stream,
                                     _NXT_PORT_MSG_RPC_ERROR, 1);

    if (upgraded.r->req_rpc_data != NULL
        || worker_port->active_websockets != 0)
    {
        nxt_log_error(NXT_LOG_NOTICE, thr->log,
                      "router app timeout test: the end of an upgraded "
                      "request left %uD sessions on the worker port",
                      worker_port->active_websockets);
        goto done;
    }

    upgraded.stream = 0;

    /*
     * Leg 7: "timeout": 0, and the last process died before it claimed the
     * request: the router retracted it, and it waits in app->requeue_req
     * for a new process (nxt_router_app_requeue_handler()).  That is a wait
     * for capacity, so its deadline only re-arms, however long the start
     * takes.  Once the request is no longer marked requeued, the next
     * expiry answers it, as before.
     */

    if (nxt_slow_path(nxt_router_app_timeout_test_arm(task, &engine, req_mp,
                                                      app, engine_port, 0,
                                                      &requeued)
                      != NXT_OK))
    {
        nxt_log_error(NXT_LOG_NOTICE, thr->log,
                      "router app timeout test: could not arm a request");
        goto done;
    }

    if (!nxt_app_queue_cancel(queue,
                              requeued.req_rpc_data->msg_info.tracking_cookie,
                              requeued.stream))
    {
        nxt_log_error(NXT_LOG_NOTICE, thr->log,
                      "router app timeout test: could not retract the "
                      "queued message");
        goto done;
    }

    requeued.req_rpc_data->msg_info.cancel = NXT_MSG_RETRACTED;
    requeued.req_rpc_data->requeued = 1;

    nxt_router_app_timeout_test_completions = 0;
    nxt_router_app_timeout_test_alerts = 0;

    nxt_router_app_timeout_test_tick(task, &engine, NXT_APP_ACK_TIMEOUT);
    nxt_router_app_timeout_test_tick(task, &engine, NXT_APP_ACK_TIMEOUT);
    nxt_router_app_timeout_test_tick(task, &engine, NXT_APP_ACK_TIMEOUT);

    if (requeued.r->status != 0 || requeued.r->req_rpc_data == NULL
        || nxt_router_app_timeout_test_alerts != 0)
    {
        nxt_log_error(NXT_LOG_NOTICE, thr->log,
                      "router app timeout test: with no timeout, a request "
                      "waiting for a new process was answered (status %d, "
                      "%ui alerts)",
                      (int) requeued.r->status,
                      nxt_router_app_timeout_test_alerts);
        goto done;
    }

    requeued.req_rpc_data->requeued = 0;

    nxt_router_app_timeout_test_tick(task, &engine, NXT_APP_ACK_TIMEOUT);

    if (requeued.r->status != NXT_HTTP_SERVICE_UNAVAILABLE
        || requeued.r->req_rpc_data != NULL)
    {
        nxt_log_error(NXT_LOG_NOTICE, thr->log,
                      "router app timeout test: a retracted request that "
                      "no longer waits was not answered (status %d)",
                      (int) requeued.r->status);
        goto done;
    }

    requeued.stream = 0;

    nxt_router_app_timeout_test_tick(task, &engine, 2 * NXT_APP_ACK_TIMEOUT);

    /*
     * Leg 8: "timeout": 0, and the last process dies with two requests it
     * took from the shared queue (nxt_router_app_port_close()).  It claimed
     * one, "taken", so that one may have started: it is answered 503 and
     * never sent again.  It died before its claim of the other, "lost", so
     * the application never saw it: it is retracted and waits in
     * app->requeue_req for the new process, whose start is held back until
     * both are checked.
     *
     * An old process, from before a restart, still lives.  It reads another
     * queue, so "taken" does not wait for it.  A third request, "raced", is
     * acknowledged after the sweep has posted its check and before that runs:
     * it stays with the process that acknowledged it.
     */

    while (nxt_app_queue_recv(queue, rbuf, &cookie) >= 0) {
        /* Retracted messages of earlier legs. */
    }

    for (n = 0; n < 2; n++) {
        if (nxt_slow_path(nxt_router_app_timeout_test_arm(task, &engine,
                                       req_mp, app, engine_port, 0,
                                       (n == 0) ? &taken : &lost)
                          != NXT_OK))
        {
            nxt_log_error(NXT_LOG_NOTICE, thr->log,
                          "router app timeout test: could not arm a request");
            goto done;
        }
    }

    if (nxt_slow_path(nxt_router_app_timeout_test_arm(task, &engine, req_mp,
                                                      app, engine_port, 0,
                                                      &raced)
                      != NXT_OK))
    {
        nxt_log_error(NXT_LOG_NOTICE, thr->log,
                      "router app timeout test: could not arm a request");
        goto done;
    }

    raced.header->next = NULL;

    if (!nxt_router_app_timeout_test_claim(queue)
        || nxt_app_queue_recv(queue, rbuf, &cookie) < 0
        || !nxt_router_app_timeout_test_claim(queue))
    {
        nxt_log_error(NXT_LOG_NOTICE, thr->log,
                      "router app timeout test: the dying worker could not "
                      "take both messages");
        goto done;
    }

    dead_port = nxt_port_new(task, 0, nxt_pid + 1, NXT_PROCESS_APP);
    if (nxt_slow_path(dead_port == NULL)) {
        goto done;
    }

    dead_port->pair[0] = -1;
    dead_port->pair[1] = -1;
    dead_port->socket.fd = -1;
    dead_port->app = app;
    dead_port->main_app_port = dead_port;

    if (nxt_slow_path(nxt_port_hash_add(&app->port_hash, dead_port)
                      != NXT_OK))
    {
        goto done;
    }

    old_port = nxt_port_new(task, 0, nxt_pid + 3, NXT_PROCESS_APP);
    if (nxt_slow_path(old_port == NULL)) {
        goto done;
    }

    nxt_memzero(&old_process, sizeof(nxt_process_t));
    old_process.queue_number = 7;

    old_port->pair[0] = -1;
    old_port->pair[1] = -1;
    old_port->socket.fd = -1;
    old_port->process = &old_process;
    old_port->main_app_port = old_port;
    old_port->quit_sent = NXT_PORT_QUIT_SLOT_FREE;
    nxt_queue_insert_tail(&app->ports, &old_port->app_link);

    app->lingering_processes = 1;
    app->port_hash_count++;
    app->processes = 1;
    app->pending_processes = 0;
    app->max_processes = 2;
    app->max_pending_processes = 1;

    nxt_router_test_app_start_hold = 1;
    nxt_router_test_app_starts = 0;
    nxt_router_app_timeout_test_completions = 0;

    nxt_router_test_app_port_close(task, dead_port);

    if (app->pending_processes != 1 || nxt_router_test_app_starts != 0) {
        nxt_log_error(NXT_LOG_NOTICE, thr->log,
                      "router app timeout test: the death of the last "
                      "process did not hold its replacement back "
                      "(pending %uD, %ui starts)",
                      (uint32_t) app->pending_processes,
                      nxt_router_test_app_starts);
        goto done;
    }

    nxt_router_app_timeout_test_late(task, engine_port, raced.stream,
                                     _NXT_PORT_MSG_REQ_HEADERS_ACK, 0);

    nxt_router_app_timeout_test_run_posted(task, &engine);

    if (taken.r->status != NXT_HTTP_SERVICE_UNAVAILABLE
        || taken.r->req_rpc_data != NULL
        || lost.r->status != 0 || lost.r->req_rpc_data == NULL
        || !lost.req_rpc_data->requeued
        || !nxt_router_app_timeout_test_linked(&app->requeue_req, lost.r)
        || app->pending_processes != 1 || nxt_router_test_app_starts != 1)
    {
        nxt_log_error(NXT_LOG_NOTICE, thr->log,
                      "router app timeout test: after the last process "
                      "died, the claimed request has status %d, the "
                      "unclaimed one status %d, requeued %d, waiting %d; "
                      "pending %uD, %ui starts",
                      (int) taken.r->status, (int) lost.r->status,
                      (int) (lost.r->req_rpc_data != NULL
                             && lost.req_rpc_data->requeued),
                      (int) nxt_router_app_timeout_test_linked(
                                                 &app->requeue_req, lost.r),
                      (uint32_t) app->pending_processes,
                      nxt_router_test_app_starts);
        goto done;
    }

    taken.stream = 0;

    app->lingering_processes = 0;
    app->max_processes = 1;

    if (raced.r->status != 0 || raced.r->req_rpc_data == NULL
        || raced.req_rpc_data->app_port != worker_port
        || raced.r->app_link.next != NULL)
    {
        nxt_log_error(NXT_LOG_NOTICE, thr->log,
                      "router app timeout test: the sweep took a request back "
                      "that was acknowledged meanwhile (status %d, parked %d)",
                      (int) raced.r->status,
                      raced.r->app_link.next != NULL);
        goto done;
    }

    nxt_router_app_timeout_test_late(task, engine_port, raced.stream,
                                     _NXT_PORT_MSG_RPC_ERROR, 1);
    raced.stream = 0;

    /*
     * Another start fails while the replacement is still pending: the
     * request in requeue_req waits for the replacement and is not answered.
     */

    app->pending_processes = 2;

    nxt_router_test_app_start_failed(task, app, 1);
    nxt_router_app_timeout_test_run_posted(task, &engine);

    if (lost.r->status != 0
        || !nxt_router_app_timeout_test_linked(&app->requeue_req, lost.r)
        || app->pending_processes != 1)
    {
        nxt_log_error(NXT_LOG_NOTICE, thr->log,
                      "router app timeout test: a failed start answered a "
                      "request that waits for the pending replacement "
                      "(status %d, pending %uD)",
                      (int) lost.r->status,
                      (uint32_t) app->pending_processes);
        goto done;
    }

    /*
     * The replacement registered, so the request is posted to be sent
     * again; before the send runs, the replacement died and its own
     * replacement failed to start.  The send starts a process, as for a
     * new request, instead of parking the request with nothing to take it.
     */

    lost.header->parent = &nxt_router_app_timeout_test_mmap;
    lost.header->mem.start = nxt_router_app_timeout_test_segment
                             + PORT_MMAP_HEADER_SIZE;
    lost.header->mem.free = lost.header->mem.start;

    /*
     * A message already in the queue: the send then rings no doorbell on
     * the shared port, which has no socket here.
     */

    nxt_memzero(rbuf, sizeof(rbuf));

    if (nxt_app_queue_send(queue, rbuf, sizeof(nxt_port_msg_t), 1, NULL,
                           &cookie)
        != NXT_OK)
    {
        goto done;
    }

    resend_use = app->use_count;

    nxt_router_test_app_resend_post(task, app);

    /*
     * Posted and not yet sent: the request is in neither list, so the idle
     * timer counts it in resend_pending, which holds the application.
     */

    if (app->resend_pending != 1 || lost.r->requeue_work.data != app
        || app->use_count != resend_use + 1)
    {
        nxt_log_error(NXT_LOG_NOTICE, thr->log,
                      "router app timeout test: a posted resend is not "
                      "counted (resend_pending %uD, counted %d, use %uD; "
                      "expected 1, 1, %uD)",
                      (uint32_t) app->resend_pending,
                      lost.r->requeue_work.data == app,
                      (uint32_t) app->use_count, (uint32_t) resend_use + 1);
        goto done;
    }

    app->pending_processes = 0;
    nxt_router_test_app_starts = 0;

    nxt_router_app_timeout_test_run_posted(task, &engine);

    if (app->resend_pending != 0 || lost.r->resend_app != NULL
        || app->use_count != resend_use)
    {
        nxt_log_error(NXT_LOG_NOTICE, thr->log,
                      "router app timeout test: a resend that parked the "
                      "request is still counted (resend_pending %uD, use "
                      "%uD; expected 0, %uD)",
                      (uint32_t) app->resend_pending,
                      (uint32_t) app->use_count, (uint32_t) resend_use);
        goto done;
    }

    if (lost.r->status != 0 || lost.r->req_rpc_data == NULL
        || !nxt_router_app_timeout_test_linked(&app->ack_waiting_req, lost.r)
        || app->pending_processes != 1 || nxt_router_test_app_starts != 1)
    {
        nxt_log_error(NXT_LOG_NOTICE, thr->log,
                      "router app timeout test: a request sent again with "
                      "no process and none starting started none (status "
                      "%d, parked %d, pending %uD, %ui starts)",
                      (int) lost.r->status,
                      (int) nxt_router_app_timeout_test_linked(
                                             &app->ack_waiting_req, lost.r),
                      (uint32_t) app->pending_processes,
                      nxt_router_test_app_starts);
        goto done;
    }

    /*
     * A worker takes the request, then a restart posts it again.  It waits
     * for the acknowledgement and is not sent a second time.
     */

    (void) nxt_router_app_timeout_test_claim(queue);
    (void) nxt_router_app_timeout_test_claim(queue);

    nxt_queue_remove(&lost.r->app_link);
    nxt_queue_insert_tail(&app->requeue_req, &lost.r->app_link);

    nxt_router_test_app_resend_post(task, app);
    nxt_router_app_timeout_test_run_posted(task, &engine);

    if (!nxt_router_app_timeout_test_linked(&app->ack_waiting_req, lost.r)
        || nxt_app_queue_depth(queue) != 0 || app->use_count != resend_use)
    {
        nxt_log_error(NXT_LOG_NOTICE, thr->log,
                      "router app timeout test: a request that a worker took "
                      "was sent again (parked %d, queued %uD)",
                      (int) nxt_router_app_timeout_test_linked(
                                             &app->ack_waiting_req, lost.r),
                      nxt_app_queue_depth(queue));
        goto done;
    }

    /*
     * That start fails as well, and then the last process exits, while a
     * process from before the restart still lives.  It reads the queue that
     * the request was sent to, so it can have taken it: the request waits.
     * If it reads the queue of another restart, it cannot, and the request is
     * answered below.
     */

    exit_port = nxt_port_new(task, 0, nxt_pid + 4, NXT_PROCESS_APP);
    if (nxt_slow_path(exit_port == NULL)) {
        goto done;
    }

    old_process.queue_number = lost.req_rpc_data->queue_number;

    exit_port->pair[0] = -1;
    exit_port->pair[1] = -1;
    exit_port->socket.fd = -1;
    exit_port->app = app;
    exit_port->main_app_port = exit_port;

    if (nxt_slow_path(nxt_port_hash_add(&app->port_hash, exit_port)
                      != NXT_OK))
    {
        goto done;
    }

    app->lingering_processes = 1;
    app->shared_port = exit_port;
    hash_count = app->port_hash_count;

    nxt_router_test_app_start_failed(task, app, 1);
    nxt_router_app_timeout_test_run_posted(task, &engine);

    waits = (lost.r->status == 0
             && nxt_router_app_timeout_test_linked(&app->ack_waiting_req,
                                                   lost.r));

    app->shared_port = NULL;
    app->processes = 1;
    app->max_processes = 2;
    app->port_hash_count = 1;
    nxt_router_test_app_starts = 0;

    nxt_router_test_app_port_close(task, exit_port);
    nxt_router_app_timeout_test_run_posted(task, &engine);

    if (!waits || lost.r->status != 0
        || !nxt_router_app_timeout_test_linked(&app->ack_waiting_req, lost.r)
        || app->requeue_pending != 0 || nxt_router_test_app_starts != 1)
    {
        nxt_log_error(NXT_LOG_NOTICE, thr->log,
                      "router app timeout test: a request that a process from "
                      "before the restart can run does not wait for it "
                      "(after a failed start %d, status %d, sweep %uD, "
                      "%ui starts)", (int) waits, (int) lost.r->status,
                      (uint32_t) app->requeue_pending,
                      nxt_router_test_app_starts);
        goto done;
    }

    app->max_processes = 1;
    app->port_hash_count = hash_count;

    old_process.queue_number++;

    nxt_router_test_app_start_failed(task, app, 1);
    nxt_router_app_timeout_test_run_posted(task, &engine);

    app->shared_port = shared_port;

    nxt_queue_remove(&old_port->app_link);
    old_port->process = NULL;
    nxt_port_use(task, old_port, -1);

    exit_port->app = NULL;
    nxt_port_use(task, exit_port, -1);

    app->lingering_processes = 0;

    if (lost.r->status != NXT_HTTP_SERVICE_UNAVAILABLE
        || lost.r->req_rpc_data != NULL)
    {
        nxt_log_error(NXT_LOG_NOTICE, thr->log,
                      "router app timeout test: a request with no process "
                      "left to run it was not answered (status %d)",
                      (int) lost.r->status);
        goto done;
    }

    lost.stream = 0;

    while (nxt_app_queue_recv(queue, rbuf, &cookie) >= 0) {
        /* The message of the request that was answered. */
    }

    /*
     * The last process exits after the application lost its last reference:
     * the free is posted and has not run yet.  The application keeps a spare
     * process, so it would want a replacement, but the start would take a
     * reference from zero and its release would free the application before
     * the posted free does.  Nothing may start, and the count stays at zero.
     *
     * The second pass is the same exit with a live application (count 2):
     * one replacement starts, and the handler gives back the reference it
     * took, so the count is 2 again.  A return that skips the release fails
     * it with "use 3".
     */

    for (live = 0; live < 2; live++) {
        freed_port = nxt_port_new(task, 0, nxt_pid + 2, NXT_PROCESS_APP);
        if (nxt_slow_path(freed_port == NULL)) {
            goto done;
        }

        freed_port->pair[0] = -1;
        freed_port->pair[1] = -1;
        freed_port->socket.fd = -1;
        freed_port->app = app;
        freed_port->main_app_port = freed_port;

        if (nxt_slow_path(nxt_port_hash_add(&app->port_hash, freed_port)
                          != NXT_OK))
        {
            freed_port->app = NULL;
            nxt_port_use(task, freed_port, -1);
            goto done;
        }

        app->port_hash_count++;
        app->processes = 1;
        app->pending_processes = 0;
        app->spare_processes = 1;

        app_use = app->use_count;
        app->use_count = live ? 2 : 0;

        nxt_router_test_app_starts = 0;

        nxt_router_test_app_port_close(task, freed_port);
        nxt_router_app_timeout_test_run_posted(task, &engine);

        settled = (nxt_router_test_app_starts == live
                   && app->use_count == (live ? 2 : 0)
                   && app->pending_processes == live
                   && app->processes == 0);

        if (!settled) {
            nxt_log_error(NXT_LOG_NOTICE, thr->log,
                          "router app timeout test: the last process of %s "
                          "exited, and %ui processes started (use %uD, "
                          "pending %uD, processes %uD)",
                          live ? "a live application"
                               : "an application being freed",
                          nxt_router_test_app_starts,
                          (uint32_t) app->use_count,
                          (uint32_t) app->pending_processes,
                          (uint32_t) app->processes);
        }

        app->use_count = app_use;
        app->pending_processes = 0;
        app->spare_processes = 0;

        freed_port->app = NULL;
        nxt_port_use(task, freed_port, -1);

        if (!settled) {
            goto done;
        }
    }

    /*
     * The handler's own release is the last one.  It must post the free to
     * app->engine, also on that engine, and not free the application
     * inline: the handler runs inside the port loop of
     * nxt_process_close_ports(), and an inline free releases the ports in
     * app->port_hash, which can include the next port of that loop.
     *
     * n == 0: the application has one reference, a worker engine's, and the
     *         worker drops it while the handler holds its own;
     * n == 1: the exiting process is detached, and its reference is the
     *         last one.
     *
     * Here the posted free only counts.  An inline nxt_router_free_app()
     * destroys this test's application, which is not allocated, so the
     * test crashes.
     */

    nxt_memzero(&joint, sizeof(nxt_app_joint_t));

    joint.use_count = 1;
    joint.app = app;
    joint.free_app_work.handler = nxt_router_app_timeout_test_free;
    joint.free_app_work.task = task;
    joint.free_app_work.obj = &joint;

    app->joint = &joint;
    app->engine = &engine;

    for (n = 0; n < 2; n++) {
        freed_port = nxt_port_new(task, 0, nxt_pid + 2, NXT_PROCESS_APP);
        if (nxt_slow_path(freed_port == NULL)) {
            goto done;
        }

        freed_port->pair[0] = -1;
        freed_port->pair[1] = -1;
        freed_port->socket.fd = -1;
        freed_port->app = app;
        freed_port->main_app_port = freed_port;

        if (nxt_slow_path(nxt_port_hash_add(&app->port_hash, freed_port)
                          != NXT_OK))
        {
            freed_port->app = NULL;
            nxt_port_use(task, freed_port, -1);
            goto done;
        }

        app->port_hash_count++;
        app->processes = 1;
        app->pending_processes = 0;
        app->spare_processes = 0;

        if (n == 1) {
            freed_port->detached = 1;
            freed_port->detached_app = 1;
            app->detached_processes = 1;
        }

        app_use = app->use_count;
        app->use_count = 1;

        nxt_router_test_app_port_close_hook_set(
            (n == 0) ? nxt_router_app_timeout_test_worker_drop : NULL);

        nxt_router_app_timeout_test_frees = 0;
        nxt_router_test_app_starts = 0;

        nxt_router_test_app_port_close(task, freed_port);

        nxt_router_test_app_port_close_hook_set(NULL);

        nxt_router_app_timeout_test_run_posted(task, &engine);

        settled = (nxt_router_app_timeout_test_frees == 1
                   && app->use_count == 0
                   && app->detached_processes == 0
                   && nxt_router_test_app_starts == 0);

        if (!settled) {
            nxt_log_error(NXT_LOG_NOTICE, thr->log,
                          "router app timeout test: the handler released the "
                          "last reference of an application (%s), and the "
                          "posted free ran %ui times (use %uD, detached %uD, "
                          "starts %ui)",
                          (n == 0) ? "a worker dropped its own"
                                   : "a detached process",
                          nxt_router_app_timeout_test_frees,
                          (uint32_t) app->use_count,
                          (uint32_t) app->detached_processes,
                          nxt_router_test_app_starts);
        }

        app->use_count = app_use;
        app->processes = 0;
        app->detached_processes = 0;

        freed_port->app = NULL;
        nxt_port_use(task, freed_port, -1);

        if (!settled) {
            goto done;
        }
    }

    app->engine = NULL;
    app->joint = NULL;

    /*
     * A process announces itself for a start after the application lost its
     * last reference, with the free posted and not run yet.  The start's
     * registration holds the joint, not the application, so the router
     * finds the application with a count of zero.  It must take no
     * reference from zero and nothing from the process: no replacement for
     * a worker of an earlier generation, no adoption of a worker or of a
     * prototype of this one.  The process is told to quit.
     *
     * n == 0: a worker of an earlier generation, whose replacement would
     *         take a reference and release it;
     * n == 1: a worker of this generation, which would be adopted and
     *         put in app->port_hash;
     * n == 2: a prototype of this generation, which would become
     *         app->proto_port;
     * n == 3: the worker of n == 0 while the application still has a
     *         reference and "max" allows two: the replacement starts, the
     *         process quits and counts as lingering, and the reference
     *         taken for the reply is released once;
     * n == 4: the worker of n == 1 with a reference: it is acknowledged
     *         and put in app->port_hash, and the reference taken for the
     *         reply is released once;
     * n == 5: the prototype of n == 2 with a reference: it becomes
     *         app->proto_port and gets no message, and the reference
     *         taken for the reply is released once;
     * n == 6: the prototype of n == 5 with one reference, a worker
     *         engine's, which the worker drops while the handler holds its
     *         own.  The handler's release is the last one and must post
     *         the free to app->engine, as the close handler's does.  Here
     *         the posted free only counts; an inline nxt_router_free_app()
     *         destroys this test's application, which is not allocated,
     *         and the test crashes.
     */

    nxt_memzero(&joint, sizeof(nxt_app_joint_t));

    joint.use_count = 1;
    joint.app = app;
    joint.free_app_work.handler = nxt_router_app_timeout_test_free;
    joint.free_app_work.task = task;
    joint.free_app_work.obj = &joint;

    app->joint = &joint;
    app->generation = 1;
    app->proto_port_requests = 0;

    app_use = app->use_count;

    for (n = 0; n < 7; n++) {
        ready_port = nxt_port_new(task, 0, nxt_pid + 3 + n,
                                  (n == 2 || n >= 5) ? NXT_PROCESS_PROTOTYPE
                                                     : NXT_PROCESS_APP);
        if (nxt_slow_path(ready_port == NULL)) {
            break;
        }

        nxt_memzero(&old_process, sizeof(nxt_process_t));
        ready_port->process = &old_process;

        app->use_count = (n == 6) ? 1 : (n >= 3) ? 2 : 0;
        app->processes = 0;
        app->lingering_processes = 0;
        app->pending_processes = 1;
        app->max_processes = (n == 3) ? 2 : 1;
        app->spare_processes = 1;

        if (n == 6) {
            app->engine = &engine;
            nxt_router_test_app_port_ready_hook_set(
                                      nxt_router_app_timeout_test_worker_drop);
        }

        nxt_router_app_timeout_test_frees = 0;
        nxt_router_test_app_starts = 0;

        reply = nxt_router_app_timeout_test_ready(task, &engine, app,
                                         ready_port,
                                         (n == 0 || n == 3) ? 0 : 1);

        nxt_router_test_app_port_ready_hook_set(NULL);
        app->engine = NULL;

        settled = (nxt_router_test_app_starts == (nxt_uint_t) (n == 3)
                   && app->use_count == ((n == 6) ? 0 : (n >= 3) ? 2 : 0)
                   && nxt_router_app_timeout_test_frees
                      == (nxt_uint_t) (n == 6)
                   && joint.use_count == 1);

        if (n == 4) {
            settled = (settled
                       && reply == _NXT_PORT_MSG_PORT_ACK
                       && ready_port->app == app
                       && app->proto_port == NULL
                       && app->port_hash_count == 1
                       && app->processes == 1);

        } else if (n >= 5) {
            settled = (settled
                       && reply == -1
                       && ready_port->app == app
                       && app->proto_port == ready_port
                       && app->port_hash_count == 0
                       && app->processes == 0);

        } else {
            settled = (settled
                       && reply == _NXT_PORT_MSG_QUIT
                       && ready_port->app == ((n == 3) ? app : NULL)
                       && (ready_port->app_link.next != NULL) == (n == 3)
                       && app->lingering_processes
                          == (nxt_atomic_uint_t) (n == 3)
                       && app->proto_port == NULL
                       && app->port_hash_count == 0
                       && app->processes == 0);
        }

        if (!settled) {
            nxt_log_error(NXT_LOG_NOTICE, thr->log,
                          "router app timeout test: a process announced "
                          "itself (case %ui) for an application with %s "
                          "reference: reply %d, %ui processes started "
                          "(use %uD, joint %uD, frees %ui, adopted %d, "
                          "prototype %d, hashed %uD, processes %uD)",
                          n, (n >= 3) ? "a" : "no", (int) reply,
                          nxt_router_test_app_starts,
                          (uint32_t) app->use_count, joint.use_count,
                          nxt_router_app_timeout_test_frees,
                          (int) (ready_port->app != NULL),
                          (int) (app->proto_port != NULL),
                          (uint32_t) app->port_hash_count,
                          (uint32_t) app->processes);
        }

        /*
         * Undo an adoption: the one that cases 3 to 5 expect, or the one
         * that a router without the check makes.
         */

        if (ready_port->app_link.next != NULL) {
            nxt_queue_remove(&ready_port->app_link);
            ready_port->app_link.next = NULL;
            nxt_port_use(task, ready_port, -1);
        }

        ready_port->process = NULL;

        if (ready_port->app != NULL) {
            if (app->proto_port == ready_port) {
                app->proto_port = NULL;
                nxt_port_use(task, ready_port, -1);

            } else {
                (void) nxt_port_hash_remove(&app->port_hash, ready_port);
                app->port_hash_count = 0;
            }

            ready_port->app = NULL;
        }

        nxt_port_use(task, ready_port, -1);
        ready_port = NULL;

        if (!settled) {
            break;
        }
    }

    app->use_count = app_use;
    app->pending_processes = 0;
    app->spare_processes = 0;
    app->processes = 0;
    app->lingering_processes = 0;
    app->max_processes = 1;
    app->generation = 0;
    app->joint = NULL;

    if (n != 7) {
        goto done;
    }

    nxt_router_app_timeout_test_tick(task, &engine, 2 * NXT_APP_ACK_TIMEOUT);

    nxt_log_error(NXT_LOG_NOTICE, thr->log, "router app timeout test passed");

    ret = NXT_OK;

done:

    nxt_router_test_app_start_hold = 0;

    if (dead_port != NULL) {
        (void) nxt_port_hash_remove(&app->port_hash, dead_port);
        dead_port->app = NULL;
        nxt_port_use(task, dead_port, -1);
    }

    if (worker_port != NULL) {
        if (worker_hashed) {
            (void) nxt_port_hash_remove(&app->port_hash, worker_port);
        }

        worker_port->app = NULL;
        nxt_port_use(task, worker_port, -1);
    }

    if (shared_port != NULL) {
        /* The upgrade leg makes it its own main port, and can fail then. */
        shared_port->main_app_port = NULL;

        nxt_port_use(task, shared_port, -1);
    }

    if (engine_port != NULL) {
        /* A leg that failed can leave the registration behind. */
        if (claimed.stream != 0) {
            nxt_port_rpc_cancel(task, engine_port, claimed.stream);
        }

        if (untimed.stream != 0) {
            nxt_port_rpc_cancel(task, engine_port, untimed.stream);
        }

        if (acked.stream != 0) {
            nxt_port_rpc_cancel(task, engine_port, acked.stream);
        }

        if (upgraded.stream != 0) {
            nxt_port_rpc_cancel(task, engine_port, upgraded.stream);
        }

        if (requeued.stream != 0) {
            nxt_port_rpc_cancel(task, engine_port, requeued.stream);
        }

        if (taken.stream != 0) {
            nxt_port_rpc_cancel(task, engine_port, taken.stream);
        }

        if (lost.stream != 0) {
            nxt_port_rpc_cancel(task, engine_port, lost.stream);
        }

        if (engine_port->pair[0] != -1) {
            nxt_socket_close(task, engine_port->pair[0]);
            nxt_socket_close(task, engine_port->pair[1]);

            engine_port->pair[0] = -1;
            engine_port->pair[1] = -1;
        }

        nxt_port_use(task, engine_port, -1);
    }

    thr->engine = saved_engine;
    thr->runtime = saved_rt;

    if (app_mutex) {
        nxt_thread_mutex_destroy(&app->mutex);
    }

    if (timers) {
        nxt_free(engine.timers.changes);
    }

    nxt_work_queue_cache_destroy(&engine.work_queue_cache);
    nxt_thread_mutex_destroy(&rt->processes_mutex);

    if (req_mp != NULL) {
        nxt_mp_destroy(req_mp);
    }

    nxt_mp_destroy(mp);

    return ret;
}
