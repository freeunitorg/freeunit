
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
void nxt_router_app_restart_handler(nxt_task_t *task,
    nxt_port_recv_msg_t *msg);
void nxt_router_status_handler(nxt_task_t *task, nxt_port_recv_msg_t *msg);

/* nxt_router.c: the applications. */

nxt_int_t nxt_router_port_queue_map(nxt_task_t *task, nxt_port_t *port,
    nxt_fd_t fd);
void nxt_router_detached_apply(nxt_task_t *task, nxt_pid_t pid, uint8_t state);


#endif  /* _NXT_ROUTER_INT_H_INCLUDED_ */
