
/*
 * Copyright (C) Igor Sysoev
 * Copyright (C) Valentin V. Bartenev
 * Copyright (C) NGINX, Inc.
 */

#ifndef _NXT_ROUTER_APP_H_INCLUDED_
#define _NXT_ROUTER_APP_H_INCLUDED_


/*
 * The life of application processes: start, readiness, idle, quit and exit,
 * and the counters of nxt_app_t that describe it.  Only src/nxt_router.c and
 * src/nxt_router_app.c include this file.
 */

#include <nxt_router.h>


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


nxt_inline nxt_bool_t
nxt_router_app_need_start(nxt_app_t *app)
{
    return (nxt_atomic_load(&app->active_requests)
              > nxt_atomic_load(&app->port_hash_count)
                + nxt_atomic_load(&app->pending_processes))
           || (app->spare_processes
                > nxt_atomic_load(&app->idle_processes)
                  + nxt_atomic_load(&app->pending_processes));
}


/* The configuration makes, prepares and drops an application. */

void nxt_router_app_rpc_create(nxt_task_t *task, nxt_router_temp_conf_t *tmcf,
    nxt_app_t *app);
void nxt_router_app_unlink(nxt_task_t *task, nxt_app_t *app);
void nxt_router_adjust_idle_timer(nxt_task_t *task, void *obj, void *data);
void nxt_router_app_idle_timeout(nxt_task_t *task, void *obj, void *data);
void nxt_router_free_app(nxt_task_t *task, void *obj, void *data);

/* A request needs a process, takes one and leaves it. */

void nxt_router_app_use(nxt_task_t *task, nxt_app_t *app, int i);
nxt_bool_t nxt_router_app_start_reserve(nxt_app_t *app,
    nxt_bool_t *unanswerable);
nxt_int_t nxt_router_start_app_process(nxt_task_t *task, nxt_app_t *app);
void nxt_router_app_start_failed(nxt_task_t *task, nxt_app_t *app,
    uint32_t count, nxt_bool_t unaccounted);
nxt_bool_t nxt_router_app_port_busy(nxt_task_t *task, nxt_app_t *app,
    nxt_port_t *port, const char *reason);
void nxt_router_app_port_release(nxt_task_t *task, nxt_app_t *app,
    nxt_port_t *port, nxt_apr_action_t action);
void nxt_router_app_abandon(nxt_task_t *task, nxt_app_t *app,
    nxt_request_rpc_data_t *req_rpc_data, nxt_port_t *app_port);
void nxt_router_app_abandoned_settle(nxt_task_t *task,
    nxt_request_rpc_data_t *req_rpc_data);

/* The message of a process that works on after its response. */

void nxt_router_detached_handler(nxt_task_t *task, nxt_port_recv_msg_t *msg);

/*
 * In src/nxt_router.c: the requests that wait for a process, called when one
 * has died or has become ready.
 */

void nxt_router_app_requeue_handler(nxt_task_t *task, void *obj, void *data);
void nxt_router_app_resend_post(nxt_task_t *task, nxt_app_t *app);


#endif  /* _NXT_ROUTER_APP_H_INCLUDED_ */
