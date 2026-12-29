
/*
 * Copyright (C) Igor Sysoev
 * Copyright (C) Valentin V. Bartenev
 * Copyright (C) NGINX, Inc.
 */

#ifndef _NXT_ROUTER_TLS_H_INCLUDED_
#define _NXT_ROUTER_TLS_H_INCLUDED_


/*
 * The router side of TLS: the "tls" object of a listener, its certificates
 * and the life of the TLS contexts.  Built only with NXT_TLS.  The library
 * itself is behind the table in nxt_tls.h.
 */

#include <nxt_router.h>


nxt_int_t nxt_router_tls_start(nxt_task_t *task, nxt_runtime_t *rt);

#if (NXT_HAVE_TLS_MODULE)
/* NXT_DECLINED: the listener has "tls" and must not be opened. */
nxt_int_t nxt_router_tls_listener(nxt_task_t *task,
    nxt_router_temp_conf_t *tmcf, nxt_conf_value_t *listener, nxt_str_t *name);
#endif

nxt_int_t nxt_router_tls_conf(nxt_task_t *task, nxt_router_temp_conf_t *tmcf,
    nxt_str_t *name, nxt_conf_value_t *listener, nxt_socket_conf_t *skcf);

/*
 * Asks for the next certificate of the configuration.  Returns 1 when one is
 * asked for: the answer continues nxt_router_conf_apply().
 */
nxt_bool_t nxt_router_tls_cert_next(nxt_task_t *task,
    nxt_router_temp_conf_t *tmcf);

/* The configuration is in use and can no longer be rejected. */
void nxt_router_tls_conf_applied(void);

/* Frees the contexts of the socket confs of a failed configuration. */
void nxt_router_tls_conf_abort(nxt_task_t *task, nxt_queue_t *sockets);

void nxt_router_tls_release(nxt_task_t *task, nxt_socket_conf_t *skcf);


#endif /* _NXT_ROUTER_TLS_H_INCLUDED_ */
