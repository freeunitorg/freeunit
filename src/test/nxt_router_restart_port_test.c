/*
 * Copyright (C) F5, Inc.
 */

/*
 * The shared port that nxt_router_app_restart_handler() replaces.  Its
 * socket can still have work on the engine, and a request engine can still
 * ring its doorbell.  The test runs a real engine and checks that the port:
 *
 *   - is not released before a write callback that the poll queued runs,
 *     with and without a doorbell that waits for the socket;
 *   - is released when the old process exits and never reads the doorbells,
 *     also when one is sent after the restart.
 *
 * nxt_port_release() closes the port, so its descriptor tells whether the
 * port was released.
 */

#include <nxt_main.h>
#include <nxt_port.h>
#include <nxt_port_hash.h>
#include <nxt_port_rpc.h>
#include <nxt_runtime.h>
#include <nxt_router.h>
#include <nxt_event_engine.h>
#include "nxt_tests.h"


static nxt_uint_t  nxt_router_restart_port_test_alerts;


static void nxt_cdecl
nxt_router_restart_port_test_log(nxt_uint_t level, nxt_log_t *log,
    const char *fmt, ...)
{
    if (level == NXT_LOG_ALERT) {
        nxt_router_restart_port_test_alerts++;
    }
}


static void
nxt_router_restart_port_test_run(nxt_event_engine_t *engine)
{
    void                *obj, *data;
    nxt_task_t          *task;
    nxt_work_handler_t  handler;

    while (engine->fast_work_queue.head != NULL) {
        handler = nxt_work_queue_pop(&engine->fast_work_queue, &task, &obj,
                                     &data);
        handler(task, obj, data);
    }
}


/* Ring the doorbell until the socket is full. */

static void
nxt_router_restart_port_test_fill(nxt_task_t *task, nxt_port_t *port)
{
    while (nxt_port_socket_doorbell(task, port, 1, 0) == NXT_OK
           && port->socket.write_ready)
    {
        /* void */
    }
}


static int
nxt_router_restart_port_test_child(void *arg)
{
    int                          worker;
    u_char                       buf[64];
    nxt_mp_t                     *mp;
    nxt_fd_t                     fd;
    nxt_log_t                    log;
    nxt_app_t                    app;
    nxt_uint_t                   n, i;
    nxt_task_t                   *task;
    nxt_port_t                   *port, *reply_port;
    nxt_array_t                  *services;
    nxt_router_t                 router;
    nxt_thread_t                 *thr;
    nxt_runtime_t                *rt;
    nxt_event_engine_t           *engine;
    nxt_port_recv_msg_t          msg;
    const nxt_event_interface_t  *interface;

    static const char  *name[] = {
        "a doorbell waits", "no doorbell waits", "a late doorbell"
    };

    thr = arg;
    task = thr->task;

    log = *thr->log;
    log.handler = nxt_router_restart_port_test_log;

    mp = nxt_mp_create(1024, 128, 256, 32);
    services = (mp != NULL) ? nxt_services_init(mp) : NULL;
    interface = (services != NULL) ? nxt_service_get(services, "engine", NULL)
                                   : NULL;
    NXT_TEST_CHECK(thr->log, interface != NULL,
                   "router restart port test: no event interface");

    rt = nxt_mp_zalloc(mp, sizeof(nxt_runtime_t));
    engine = nxt_event_engine_create(task, interface, NULL, 0, 0);
    NXT_TEST_CHECK(thr->log, rt != NULL && engine != NULL
                             && nxt_port_rpc_init() == NXT_OK,
                   "router restart port test: no engine");

    rt->mem_pool = mp;
    thr->runtime = rt;
    thr->engine = engine;
    engine->task.log = &log;
    task = &engine->task;

    nxt_memzero(&router, sizeof(nxt_router_t));
    nxt_queue_init(&router.engines);
    nxt_queue_init(&router.apps);
    nxt_router = &router;

    /* It has no socket: the answers stay in its queue. */

    reply_port = nxt_port_new(task, 1, nxt_pid, NXT_PROCESS_CONTROLLER);
    port = nxt_port_new(task, NXT_SHARED_PORT_ID, nxt_pid, NXT_PROCESS_APP);
    NXT_TEST_CHECK(thr->log, reply_port != NULL && port != NULL
                       && nxt_port_hash_add(&rt->ports, reply_port) == NXT_OK
                       && nxt_port_socket_init(task, port, 0) == NXT_OK,
                   "router restart port test: no ports");

    nxt_port_write_enable(task, port);

    nxt_memzero(&app, sizeof(nxt_app_t));
    nxt_str_set(&app.name, "app");
    nxt_queue_init(&app.ports);
    nxt_queue_init(&app.ack_waiting_req);
    nxt_queue_init(&app.requeue_req);
    app.shared_port = port;
    nxt_queue_insert_tail(&router.apps, &app.link);

    nxt_memzero(&msg, sizeof(nxt_port_recv_msg_t));
    msg.port_msg.pid = nxt_pid;
    msg.port_msg.reply_port = 1;
    msg.buf = nxt_buf_mem_alloc(mp, app.name.length, 0);
    NXT_TEST_CHECK(thr->log, msg.buf != NULL
                             && nxt_thread_mutex_create(&app.mutex) == NXT_OK,
                   "router restart port test: no message");
    msg.buf->mem.free = nxt_cpymem(msg.buf->mem.free, app.name.start,
                                   app.name.length);

    for (n = 0; n < 3; n++) {
        port = app.shared_port;
        fd = port->pair[1];

        /* The end that the old process reads. */
        worker = dup(port->pair[0]);
        NXT_TEST_CHECK(thr->log, worker != -1,
                       "router restart port test: dup() failed");

        if (n == 2) {
            /* A request that has not sent its message yet. */
            nxt_port_use(task, port, 1);
            nxt_router_test_app_restart(task, &msg);
            nxt_router_restart_port_test_fill(task, port);

            NXT_TEST_CHECK(thr->log, !nxt_queue_is_empty(&port->messages),
                           "router restart port test: the socket is not full");

            nxt_port_use(task, port, -1);

        } else {
            nxt_port_test_msg_alloc_failures(n);
            nxt_router_restart_port_test_fill(task, port);
            nxt_port_test_msg_alloc_failures(0);

            NXT_TEST_CHECK(thr->log,
                           nxt_queue_is_empty(&port->messages) == (n == 1),
                           "router restart port test: wrong state (%s)",
                           name[n]);

            while (recv(worker, buf, sizeof(buf), MSG_DONTWAIT) > 0) {
                /* The old process reads the doorbells. */
            }

            engine->event.poll(engine, 0);

            /* The callback of the restart is before the one of the port. */
            nxt_router_test_app_restart(task, &msg);

            NXT_TEST_CHECK(thr->log, nxt_test_fd_is_open(fd),
                           "router restart port test: the port was released "
                           "before its write callback (%s)", name[n]);
        }

        nxt_router_restart_port_test_run(engine);

        close(worker);

        for (i = 0; i < 4; i++) {
            engine->event.poll(engine, 0);
            nxt_router_restart_port_test_run(engine);
        }

        NXT_TEST_CHECK(thr->log, !nxt_test_fd_is_open(fd),
                       "router restart port test: the port was not released "
                       "(%s)", name[n]);
    }

    NXT_TEST_CHECK(thr->log, nxt_router_restart_port_test_alerts == 0,
                   "router restart port test: %ui alerts",
                   nxt_router_restart_port_test_alerts);

    return 0;
}


nxt_int_t
nxt_router_restart_port_test(nxt_thread_t *thr)
{
    int  rc;

    nxt_thread_time_update(thr);
    nxt_log_error(NXT_LOG_NOTICE, thr->log,
                  "router restart port test started");

    thr->task->thread = thr;

    rc = nxt_test_in_child(thr, "router restart port test",
                           nxt_router_restart_port_test_child, thr);

    NXT_TEST_CHECK(thr->log, rc == 0,
                   "router restart port test failed, child status %d", rc);

    nxt_log_error(NXT_LOG_NOTICE, thr->log, "router restart port test passed");

    return NXT_OK;
}
