
/*
 * Copyright (C) NGINX, Inc.
 */

#ifndef _NXT_ROUTER_INT_H_INCLUDED_
#define _NXT_ROUTER_INT_H_INCLUDED_


/*
 * What the files of the router, src/nxt_router*.c, share with each other and
 * with nobody else.  The rest of the server uses nxt_router.h.
 */

#include <nxt_router.h>


/* nxt_router_port.c: the messages of the main port of the router. */

extern const nxt_port_handlers_t  nxt_router_process_port_handlers;

void nxt_router_greet_controller(nxt_task_t *task,
    nxt_port_t *controller_port);

/* A worker engine read its port, or ended, before a process is removed. */
void nxt_router_remove_pid_read(nxt_task_t *task, nxt_port_t *port,
    void *data);
void nxt_router_remove_pid_cancel(nxt_task_t *task, nxt_port_t *port,
    void *data);

/* Also a handler of the ports of the worker engines. */
void nxt_router_oosm_handler(nxt_task_t *task, nxt_port_recv_msg_t *msg);


/* nxt_router.c: the handlers that nxt_router_gates[] calls. */

void nxt_router_conf_data_handler(nxt_task_t *task, nxt_port_recv_msg_t *msg);
void nxt_router_status_handler(nxt_task_t *task, nxt_port_recv_msg_t *msg);

/* An application of the running configuration, by its name. */
nxt_app_t *nxt_router_app_find(nxt_queue_t *queue, nxt_str_t *name);


/* nxt_router_request.c: the path of a request to an application and back. */

/* The target of "pass": the configuration finds it, each request uses it. */
typedef struct {
    nxt_app_t  *app;
    nxt_int_t  target;
} nxt_http_app_conf_t;

/*
 * It owns the requests of an application, in nxt_app_t: ->active_requests,
 * ->ack_waiting_req and ->requeue_req change under app->mutex, while
 * ->requeue_pending and ->resend_pending go up under it and down in an atomic
 * operation without it.  nxt_router_app.c uncounts a request in
 * ->active_requests when it releases the port of the request.  When a process
 * dies or a start fails, it takes requests out of the two queues, or counts
 * them in ->requeue_pending, and calls the functions below.
 */
void nxt_router_app_requeue_handler(nxt_task_t *task, void *obj, void *data);
void nxt_router_app_resend_post(nxt_task_t *task, nxt_app_t *app);


/*
 * nxt_router_app.c: the life of application processes, that is start,
 * readiness, idle, quit and exit, and the counters of nxt_app_t for it.
 */

/*
 * nxt_router_app.c owns the state of the processes: the counters and queues
 * of nxt_app_t for them, and in nxt_port_t ->active_requests,
 * ->active_websockets, ->detached*, ->quit_sent, ->idle_start and
 * ->idle_link.  It changes under app->mutex, with two exceptions.  While the
 * configuration starts the first processes of a new application, only the
 * main thread of the router knows that application, so this code takes no
 * mutex.  And ->quit_sent goes from 0 to 1 without the mutex, in one atomic
 * operation, when a QUIT is sent.
 *
 * The functions for running processes call nxt_router_app_check() before they
 * release the mutex: a debug build counts the ports again there and stops at
 * the first wrong counter.  The C tests make applications with only some of
 * this state, so they go without.
 */

#if (NXT_DEBUG && !NXT_TESTS)
void nxt_router_app_check(nxt_app_t *app);
#else
#define nxt_router_app_check(app)
#endif

/* The configuration makes, prepares and drops an application. */

void nxt_router_app_rpc_create(nxt_task_t *task, nxt_router_temp_conf_t *tmcf,
    nxt_app_t *app);
void nxt_router_app_unlink(nxt_task_t *task, nxt_app_t *app);
void nxt_router_adjust_idle_timer(nxt_task_t *task, void *obj, void *data);
void nxt_router_app_idle_timeout(nxt_task_t *task, void *obj, void *data);
void nxt_router_free_app(nxt_task_t *task, void *obj, void *data);
nxt_int_t nxt_router_app_queue_init(nxt_task_t *task, nxt_port_t *port);

/* The controller asks to restart an application. */

void nxt_router_app_restart_handler(nxt_task_t *task,
    nxt_port_recv_msg_t *msg);

/* A request needs a process, takes one and leaves it. */

void nxt_router_app_use(nxt_task_t *task, nxt_app_t *app, int i);
nxt_bool_t nxt_router_app_start_reserve(nxt_app_t *app,
    nxt_bool_t *unanswerable);
nxt_int_t nxt_router_start_app_process(nxt_task_t *task, nxt_app_t *app);
void nxt_router_app_start_failed(nxt_task_t *task, nxt_app_t *app,
    uint32_t count, nxt_bool_t unaccounted);
uint32_t nxt_router_app_busy_readers(nxt_app_t *app);
nxt_bool_t nxt_router_app_port_take(nxt_task_t *task, nxt_app_t *app,
    nxt_port_t *app_port);
void nxt_router_app_port_release(nxt_task_t *task, nxt_app_t *app,
    nxt_port_t *port, nxt_apr_action_t action);
void nxt_router_app_abandon(nxt_task_t *task, nxt_app_t *app,
    nxt_request_rpc_data_t *req_rpc_data, nxt_port_t *app_port);
void nxt_router_app_abandoned_settle(nxt_task_t *task,
    nxt_request_rpc_data_t *req_rpc_data);

/* A running process announces the port of one more context. */

void nxt_router_app_context_port_add(nxt_app_t *app, nxt_port_t *main_app_port,
    nxt_port_t *port);

/* A process works on after its response, or has ended such work. */

void nxt_router_detached_apply(nxt_task_t *task, nxt_pid_t pid, uint8_t state);


nxt_inline nxt_bool_t
nxt_queue_chk_remove(nxt_queue_link_t *lnk)
{
    if (lnk->next != NULL) {
        nxt_queue_remove(lnk);

        lnk->next = NULL;

        return 1;
    }

    return 0;
}


/*
 * More requests than queue readers to take them, or too few spare processes.
 * A busy reader of a detached process stands for one more request while there
 * are requests.  A process with an event loop may go on serving; then one
 * more process starts than is needed, up to "max".
 */

nxt_inline nxt_bool_t
nxt_router_app_need_start(nxt_app_t *app)
{
    nxt_atomic_uint_t  requests;

    requests = nxt_atomic_load(&app->active_requests);

    if (requests != 0) {
        requests += nxt_router_app_busy_readers(app);
    }

    return (requests > nxt_atomic_load(&app->port_hash_count)
                       + nxt_atomic_load(&app->pending_processes))
           || (app->spare_processes
                > nxt_atomic_load(&app->idle_processes)
                  + nxt_atomic_load(&app->pending_processes));
}


#endif  /* _NXT_ROUTER_INT_H_INCLUDED_ */
