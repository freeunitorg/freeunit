
/*
 * Copyright (C) Igor Sysoev
 * Copyright (C) Valentin V. Bartenev
 * Copyright (C) NGINX, Inc.
 */

#include <nxt_router.h>
#include <nxt_conf.h>
#include <nxt_cert.h>
#include <nxt_router_tls.h>


typedef struct {
    nxt_str_t               name;
    nxt_socket_conf_t       *socket_conf;
    nxt_router_temp_conf_t  *temp_conf;
    nxt_tls_init_t          *tls_init;
    nxt_bool_t              last;

    nxt_queue_link_t        link;  /* for nxt_socket_conf_t.tls */
} nxt_router_tlssock_t;


static nxt_int_t nxt_router_conf_tls_insert(nxt_router_temp_conf_t *tmcf,
    nxt_conf_value_t *value, nxt_socket_conf_t *skcf, nxt_tls_init_t *tls_init,
    nxt_bool_t last);
static void nxt_router_tls_rpc_handler(nxt_task_t *task,
    nxt_port_recv_msg_t *msg, void *data);


/* See nxt_tls_init_t.conf_seq. */
static uint64_t  nxt_router_tls_conf_seq = 1;


nxt_int_t
nxt_router_tls_start(nxt_task_t *task, nxt_runtime_t *rt)
{
    nxt_int_t  ret;

    /* Without a TLS module the router runs on and refuses "tls". */
    rt->tls = nxt_tls_lib_load(task);

    if (rt->tls != NULL) {
        ret = rt->tls->library_init(task);
        if (nxt_slow_path(ret != NXT_OK)) {
            return ret;
        }
    }

    return NXT_OK;
}


#if (NXT_HAVE_TLS_MODULE)

nxt_int_t
nxt_router_tls_listener(nxt_task_t *task, nxt_router_temp_conf_t *tmcf,
    nxt_conf_value_t *listener, nxt_str_t *name)
{
    static const nxt_str_t  tls_path = nxt_string("/tls");

    /*
     * The controller refuses "tls" without a TLS module, but not in
     * a stored configuration.  Such a listener is not opened: it
     * must not answer without TLS, and it must not stop the others.
     *
     * This holds for a configuration that the controller restores
     * after its own start or a start of the router.  A change from a
     * client is refused: the controller loads the module on its own,
     * so it can have one when a router that started later has none.
     * It must not report success for a listener that is not open.
     */
    if (nxt_slow_path(task->thread->runtime->tls == NULL
                      && nxt_conf_get_path(listener, &tls_path) != NULL))
    {
        if (!tmcf->restored) {
            nxt_alert(task, "listener \"%V\" has \"tls\", but the "
                      "TLS module is not loaded", name);
            return NXT_ERROR;
        }

        nxt_alert(task, "listener \"%V\" has \"tls\", but the TLS "
                  "module is not loaded: the listener is not opened", name);
        return NXT_DECLINED;
    }

    return NXT_OK;
}

#endif


nxt_int_t
nxt_router_tls_conf(nxt_task_t *task, nxt_router_temp_conf_t *tmcf,
    nxt_str_t *name, nxt_conf_value_t *listener, nxt_socket_conf_t *skcf)
{
    double            timeout;
    nxt_int_t         ret;
    nxt_uint_t        n, i;
    nxt_tls_init_t    *tls_init;
    nxt_conf_value_t  *certificate, *value;

    static const nxt_str_t  certificate_path = nxt_string("/tls/certificate");
    static const nxt_str_t  conf_commands_path =
                                nxt_string("/tls/conf_commands");
    static const nxt_str_t  conf_cache_path =
                                nxt_string("/tls/session/cache_size");
    static const nxt_str_t  conf_timeout_path =
                                nxt_string("/tls/session/timeout");
    static const nxt_str_t  conf_tickets = nxt_string("/tls/session/tickets");
    static const nxt_str_t  conf_ticket_lifetime_path =
                                nxt_string("/tls/session/ticket_lifetime");

    certificate = nxt_conf_get_path(listener, &certificate_path);

    if (certificate == NULL) {
        return NXT_OK;
    }

    tls_init = nxt_mp_zget(tmcf->mem_pool, sizeof(nxt_tls_init_t));
    if (nxt_slow_path(tls_init == NULL)) {
        return NXT_ERROR;
    }

    tls_init->cache_size = 0;
    tls_init->timeout = 300;
    tls_init->sid_ctx_certificate = 1;

    value = nxt_conf_get_path(listener, &conf_cache_path);
    if (value != NULL) {
        tls_init->cache_size = nxt_conf_get_number(value);
    }

    value = nxt_conf_get_path(listener, &conf_timeout_path);
    if (value != NULL) {
        timeout = nxt_conf_get_number(value);

        /* It must fit in "long" and in a TLS 1.2 ticket. */
        if (timeout > NXT_INT32_T_MAX) {
            nxt_log(task, NXT_LOG_WARN, "listener \"%V\": the TLS "
                    "session \"timeout\" is too large, %d is used",
                    name, NXT_INT32_T_MAX);

            timeout = NXT_INT32_T_MAX;
        }

        tls_init->timeout = timeout;
    }

    tls_init->conf_cmds = nxt_conf_get_path(listener, &conf_commands_path);

    tls_init->tickets_conf = nxt_conf_get_path(listener, &conf_tickets);

    tls_init->ticket_lifetime = 0;
    tls_init->listener = *name;
    tls_init->conf_seq = nxt_router_tls_conf_seq;

    value = nxt_conf_get_path(listener, &conf_ticket_lifetime_path);
    if (value != NULL) {
        tls_init->ticket_lifetime = nxt_conf_get_number(value);
    }

    n = nxt_conf_array_elements_count_or_1(certificate);

    for (i = 0; i < n; i++) {
        value = nxt_conf_get_array_element_or_itself(certificate, i);
        nxt_assert(value != NULL);

        ret = nxt_router_conf_tls_insert(tmcf, value, skcf, tls_init, i == 0);
        if (nxt_slow_path(ret != NXT_OK)) {
            return ret;
        }
    }

    return NXT_OK;
}


void
nxt_router_tls_conf_applied(void)
{
    nxt_router_tls_conf_seq++;
}


nxt_bool_t
nxt_router_tls_cert_next(nxt_task_t *task, nxt_router_temp_conf_t *tmcf)
{
    nxt_queue_link_t      *qlk;
    nxt_router_tlssock_t  *tls;

    qlk = nxt_queue_last(&tmcf->tls);

    if (qlk == nxt_queue_head(&tmcf->tls)) {
        return 0;
    }

    nxt_queue_remove(qlk);

    tls = nxt_queue_link_data(qlk, nxt_router_tlssock_t, link);

    nxt_cert_store_get(task, &tls->name, tmcf->mem_pool,
                       nxt_router_tls_rpc_handler, tls);

    return 1;
}


void
nxt_router_tls_conf_abort(nxt_task_t *task, nxt_queue_t *sockets)
{
    nxt_queue_link_t   *qlk;
    nxt_socket_conf_t  *skcf;

    for (qlk = nxt_queue_first(sockets);
         qlk != nxt_queue_tail(sockets);
         qlk = nxt_queue_next(qlk))
    {
        skcf = nxt_queue_link_data(qlk, nxt_socket_conf_t, link);

        /*
         * A conf without a bundle failed before its first context.  A
         * bundle whose server_init() failed has a NULL context, and
         * SSL_CTX_free(NULL) does nothing.
         */
        if (skcf->tls != NULL && skcf->tls->bundle != NULL) {
            skcf->tls->lib->server_free(task, skcf->tls);
        }
    }
}


void
nxt_router_tls_release(nxt_task_t *task, nxt_socket_conf_t *skcf)
{
    /*
     * The TLS configuration is allocated from rtcf->mem_pool.  Free it
     * before the reference to rtcf is dropped: after that another thread
     * may destroy the pool.
     */
    if (skcf->tls != NULL) {
        skcf->tls->lib->server_free(task, skcf->tls);
    }
}


static nxt_int_t
nxt_router_conf_tls_insert(nxt_router_temp_conf_t *tmcf,
    nxt_conf_value_t *value, nxt_socket_conf_t *skcf,
    nxt_tls_init_t *tls_init, nxt_bool_t last)
{
    nxt_router_tlssock_t  *tls;

    tls = nxt_mp_get(tmcf->mem_pool, sizeof(nxt_router_tlssock_t));
    if (nxt_slow_path(tls == NULL)) {
        return NXT_ERROR;
    }

    tls->tls_init = tls_init;
    tls->socket_conf = skcf;
    tls->temp_conf = tmcf;
    tls->last = last;
    nxt_conf_get_string(value, &tls->name);

    nxt_queue_insert_tail(&tmcf->tls, &tls->link);

    return NXT_OK;
}


static void
nxt_router_tls_rpc_handler(nxt_task_t *task, nxt_port_recv_msg_t *msg,
    void *data)
{
    nxt_mp_t                *mp;
    nxt_int_t               ret;
    nxt_tls_conf_t          *tlscf;
    nxt_router_tlssock_t    *tls;
    nxt_tls_bundle_conf_t   *bundle;
    nxt_router_temp_conf_t  *tmcf;

    nxt_debug(task, "tls rpc handler");

    tls = data;
    tmcf = tls->temp_conf;

    if (msg == NULL || msg->port_msg.type == _NXT_PORT_MSG_RPC_ERROR) {
        goto fail;
    }

    mp = tmcf->router_conf->mem_pool;

    if (tls->socket_conf->tls == NULL) {
        tlscf = nxt_mp_zget(mp, sizeof(nxt_tls_conf_t));
        if (nxt_slow_path(tlscf == NULL)) {
            goto fail;
        }

        /*
         * The core selects the TLS backend, so the core links the
         * configuration to its table.  The connection entry point is
         * reached through this table, not through a pointer the backend
         * stores on the configuration.
         */
        tlscf->lib = task->thread->runtime->tls;
        tlscf->no_wait_shutdown = 1;
        tls->socket_conf->tls = tlscf;

    } else {
        tlscf = tls->socket_conf->tls;
    }

    tls->tls_init->conf = tlscf;

    /*
     * The error path frees bundle->ctx of every bundle in the chain, so
     * the bundle must not hold a garbage pointer before server_init()
     * sets it.
     */
    bundle = nxt_mp_zget(mp, sizeof(nxt_tls_bundle_conf_t));
    if (nxt_slow_path(bundle == NULL)) {
        goto fail;
    }

    if (nxt_slow_path(nxt_str_dup(mp, &bundle->name, &tls->name) == NULL)) {
        goto fail;
    }

    /*
     * The bundle owns the descriptor now.  server_init() closes it on
     * every path and sets bundle->chain_file to -1.
     */
    bundle->chain_file = msg->fd[0];
    msg->fd[0] = -1;

    bundle->next = tlscf->bundle;
    tlscf->bundle = bundle;

    ret = task->thread->runtime->tls->server_init(task, mp, tls->tls_init,
                                                  tls->last);
    if (nxt_slow_path(ret != NXT_OK)) {
        goto fail;
    }

    nxt_work_queue_add(&task->thread->engine->fast_work_queue,
                       nxt_router_conf_apply, task, tmcf, NULL);
    return;

fail:

    nxt_router_conf_error(task, tmcf);
}
