
/*
 * Copyright (C) Igor Sysoev
 * Copyright (C) Valentin V. Bartenev
 * Copyright (C) NGINX, Inc.
 */

#include <nxt_router_int.h>
#include <nxt_conf.h>
#include <nxt_status.h>
#if (NXT_TLS)
#include <nxt_cert.h>
#endif
#if (NXT_HAVE_NJS)
#include <nxt_script.h>
#endif
#include <nxt_http.h>
#include <nxt_port_memory_int.h>
#include <nxt_router_request.h>
#include <nxt_app_queue.h>
#include <nxt_port_queue.h>
#include <nxt_checked.h>
#include <nxt_http_compression.h>

#if (NXT_HAVE_OTEL)
#define NXT_OTEL_BATCH_DEFAULT     128
#define NXT_OTEL_SAMPLING_DEFAULT  1
#endif


typedef struct {
    nxt_str_t         type;
    uint32_t          processes;
    uint32_t          max_processes;
    uint32_t          spare_processes;
    uint32_t          threads;
    nxt_msec_t        timeout;
    nxt_msec_t        idle_timeout;
    nxt_conf_value_t  *limits_value;
    nxt_conf_value_t  *processes_value;
    nxt_conf_value_t  *targets_value;
    nxt_msec_t        start_timeout;
} nxt_router_app_conf_t;


typedef struct {
    nxt_str_t         pass;
    nxt_str_t         application;
    int               backlog;
} nxt_router_listener_conf_t;


#if (NXT_TLS)

typedef struct {
    nxt_str_t               name;
    nxt_socket_conf_t       *socket_conf;
    nxt_router_temp_conf_t  *temp_conf;
    nxt_tls_init_t          *tls_init;
    nxt_bool_t              last;

    nxt_queue_link_t        link;  /* for nxt_socket_conf_t.tls */
} nxt_router_tlssock_t;

#endif


#if (NXT_HAVE_NJS)

typedef struct {
    nxt_str_t               name;
    nxt_router_temp_conf_t  *temp_conf;
    nxt_queue_link_t        link;
} nxt_router_js_module_t;

#endif


typedef struct {
    nxt_str_t               *name;
    nxt_socket_conf_t       *socket_conf;
    nxt_router_temp_conf_t  *temp_conf;
    nxt_bool_t              last;
} nxt_socket_rpc_t;


static nxt_int_t nxt_router_prefork(nxt_task_t *task, nxt_process_t *process,
    nxt_mp_t *mp);
static nxt_int_t nxt_router_start(nxt_task_t *task, nxt_process_data_t *data);

static void nxt_router_app_old_port_handler(nxt_task_t *task, void *obj,
    void *data);

static nxt_router_temp_conf_t *nxt_router_temp_conf(nxt_task_t *task);
static void nxt_router_conf_start(nxt_task_t *task, nxt_port_t *port,
    uint32_t stream, nxt_fd_t fd, size_t size);
static void nxt_router_conf_end(nxt_task_t *task);
static void nxt_router_conf_deferred_handler(nxt_task_t *task, void *obj,
    void *data);
static void nxt_router_socket_confs_detach(nxt_queue_t *sockets);
static void nxt_router_conf_ready(nxt_task_t *task,
    nxt_router_temp_conf_t *tmcf);
static void nxt_router_conf_send(nxt_task_t *task,
    nxt_router_temp_conf_t *tmcf, nxt_port_msg_type_t type);
#if (NXT_TLS)
static void nxt_router_conf_error_tls(nxt_task_t *task, nxt_queue_t *sockets);
#endif

static nxt_int_t nxt_router_conf_create(nxt_task_t *task,
    nxt_router_temp_conf_t *tmcf, u_char *start, u_char *end);
static nxt_int_t nxt_router_conf_process_static(nxt_task_t *task,
    nxt_router_conf_t *rtcf, nxt_conf_value_t *conf);
static nxt_http_forward_t *nxt_router_conf_forward(nxt_task_t *task,
    nxt_mp_t *mp, nxt_conf_value_t *conf);
static nxt_int_t nxt_router_conf_forward_header(nxt_mp_t *mp,
    nxt_conf_value_t *conf, nxt_http_forward_header_t *fh);

static nxt_app_t *nxt_router_app_find(nxt_queue_t *queue, nxt_str_t *name);
static nxt_int_t nxt_router_apps_hash_test(nxt_lvlhsh_query_t *lhq, void *data);
static nxt_int_t nxt_router_apps_hash_add(nxt_router_conf_t *rtcf,
    nxt_app_t *app);
static nxt_app_t *nxt_router_apps_hash_get(nxt_router_conf_t *rtcf,
    nxt_str_t *name);
static void nxt_router_apps_hash_use(nxt_task_t *task, nxt_router_conf_t *rtcf,
    int i);

static nxt_int_t nxt_router_app_queue_init(nxt_task_t *task,
    nxt_port_t *port);
static nxt_int_t nxt_router_port_queue_init(nxt_task_t *task,
    nxt_port_t *port);
static void nxt_router_listen_socket_rpc_create(nxt_task_t *task,
    nxt_router_temp_conf_t *tmcf, nxt_socket_conf_t *skcf);
static void nxt_router_listen_socket_ready(nxt_task_t *task,
    nxt_port_recv_msg_t *msg, void *data);
static void nxt_router_listen_socket_error(nxt_task_t *task,
    nxt_port_recv_msg_t *msg, void *data);
#if (NXT_TLS)
static void nxt_router_tls_rpc_handler(nxt_task_t *task,
    nxt_port_recv_msg_t *msg, void *data);
static nxt_int_t nxt_router_conf_tls_insert(nxt_router_temp_conf_t *tmcf,
    nxt_conf_value_t *value, nxt_socket_conf_t *skcf, nxt_tls_init_t *tls_init,
    nxt_bool_t last);
#endif
#if (NXT_HAVE_NJS)
static void nxt_router_js_module_rpc_handler(nxt_task_t *task,
    nxt_port_recv_msg_t *msg, void *data);
static nxt_int_t nxt_router_js_module_insert(nxt_router_temp_conf_t *tmcf,
    nxt_conf_value_t *value);
#endif
static nxt_socket_conf_t *nxt_router_socket_conf(nxt_task_t *task,
    nxt_router_temp_conf_t *tmcf, nxt_str_t *name, int backlog);
static nxt_int_t nxt_router_listen_socket_find(nxt_router_temp_conf_t *tmcf,
    nxt_socket_conf_t *nskcf, nxt_sockaddr_t *sa);

static nxt_int_t nxt_router_engines_create(nxt_task_t *task,
    nxt_router_t *router, nxt_router_temp_conf_t *tmcf,
    const nxt_event_interface_t *interface);
static nxt_int_t nxt_router_engine_conf_create(nxt_router_temp_conf_t *tmcf,
    nxt_router_engine_conf_t *recf);
static nxt_int_t nxt_router_engine_conf_update(nxt_router_temp_conf_t *tmcf,
    nxt_router_engine_conf_t *recf);
static nxt_int_t nxt_router_engine_conf_delete(nxt_router_temp_conf_t *tmcf,
    nxt_router_engine_conf_t *recf);
static nxt_int_t nxt_router_engine_joints_create(nxt_router_temp_conf_t *tmcf,
    nxt_router_engine_conf_t *recf, nxt_queue_t *sockets,
    nxt_work_handler_t handler);
static nxt_int_t nxt_router_engine_quit(nxt_router_temp_conf_t *tmcf,
    nxt_router_engine_conf_t *recf);
static nxt_int_t nxt_router_engine_joints_delete(nxt_router_temp_conf_t *tmcf,
    nxt_router_engine_conf_t *recf, nxt_queue_t *sockets);

static nxt_int_t nxt_router_threads_create(nxt_task_t *task, nxt_runtime_t *rt,
    nxt_router_temp_conf_t *tmcf);
static nxt_int_t nxt_router_thread_create(nxt_task_t *task, nxt_runtime_t *rt,
    nxt_event_engine_t *engine);
static void nxt_router_apps_sort(nxt_task_t *task, nxt_router_t *router,
    nxt_router_temp_conf_t *tmcf);

static void nxt_router_engines_post(nxt_router_t *router,
    nxt_router_temp_conf_t *tmcf);
static void nxt_router_engine_post(nxt_event_engine_t *engine,
    nxt_work_t *jobs);

static nxt_port_t *nxt_router_engine_port_create(nxt_task_t *task,
    nxt_runtime_t *rt);
static void nxt_router_thread_start(void *data);
static void nxt_router_listen_socket_create(nxt_task_t *task, void *obj,
    void *data);
static void nxt_router_listen_socket_update(nxt_task_t *task, void *obj,
    void *data);
static void nxt_router_listen_socket_release_stale(nxt_task_t *task,
    nxt_event_engine_t *engine, nxt_listen_socket_t *ls,
    nxt_socket_conf_joint_t *keep);
static void nxt_router_listen_socket_delete(nxt_task_t *task, void *obj,
    void *data);
static void nxt_router_worker_thread_quit(nxt_task_t *task, void *obj,
    void *data);
static void nxt_router_worker_thread_exit(nxt_task_t *task);
static void nxt_router_engines_abort(nxt_task_t *task,
    nxt_router_temp_conf_t *tmcf);
static void nxt_router_engine_thread_abort(nxt_task_t *task,
    nxt_event_engine_t *engine);
static void nxt_router_engine_thread_abort_handler(nxt_task_t *task,
    void *obj, void *data);
static void nxt_router_listen_socket_close(nxt_task_t *task, void *obj,
    void *data);
static void nxt_router_thread_exit_handler(nxt_task_t *task, void *obj,
    void *data);
static void nxt_router_listen_socket_release(nxt_task_t *task,
    nxt_socket_conf_t *skcf);
static void nxt_router_listen_socket_lost(nxt_task_t *task,
    nxt_port_recv_msg_t *msg, nxt_sockaddr_t *sa);
static void nxt_router_listen_socket_unlink(nxt_task_t *task,
    nxt_sockaddr_t *sa);

nxt_router_t  *nxt_router;


const nxt_process_init_t  nxt_router_process = {
    .name           = "router",
    .type           = NXT_PROCESS_ROUTER,
    .prefork        = nxt_router_prefork,
    .restart        = 1,
    .setup          = nxt_process_core_setup,
    .start          = nxt_router_start,
    .port_handlers  = &nxt_router_process_port_handlers,
    .signals        = nxt_process_signals,
};


/* Queues of nxt_socket_conf_t */
nxt_queue_t  creating_sockets;
nxt_queue_t  pending_sockets;
nxt_queue_t  updating_sockets;
nxt_queue_t  keeping_sockets;
nxt_queue_t  deleting_sockets;

/*
 * Set while a configuration apply is in progress, until nxt_router_conf_ready()
 * or nxt_router_conf_error() ends it.  All applies share the socket queues
 * above, and nxt_router_temp_conf() initialises them again.  Two applies
 * would free the same listener twice, so a new configuration waits.
 *
 * An apply must always end with one of those two, or this flag stays set and
 * every later configuration waits for ever.
 */
static nxt_bool_t  nxt_router_conf_applying;

/* The newest configuration that waits for the apply to end. */
static struct {
    nxt_port_t      *port;
    uint32_t        stream;
    nxt_fd_t        fd;
    size_t          size;
} nxt_router_conf_deferred;


static nxt_int_t
nxt_router_prefork(nxt_task_t *task, nxt_process_t *process, nxt_mp_t *mp)
{
    nxt_runtime_stop_app_processes(task, task->thread->runtime);

    return NXT_OK;
}


static nxt_int_t
nxt_router_start(nxt_task_t *task, nxt_process_data_t *data)
{
    nxt_int_t      ret;
    nxt_port_t     *controller_port;
    nxt_router_t   *router;
    nxt_runtime_t  *rt;

    rt = task->thread->runtime;

    nxt_log(task, NXT_LOG_INFO, "router started");

#if (defined(__GLIBC__))
    /*
     * The first pthread_exit() in a process loads this library, and glibc
     * aborts the process if it cannot.  A router thread exits also after a
     * configuration that failed because no descriptor was free, and then the
     * library cannot be opened.  So it is loaded here and stays loaded.
     */
    if (nxt_slow_path(dlopen("libgcc_s.so.1", RTLD_NOW) == NULL)) {
        nxt_log(task, NXT_LOG_WARN, "dlopen(\"libgcc_s.so.1\") failed: "
                "\"%s\"; the router may stop when one of its threads exits",
                dlerror());
    }
#endif

#if (NXT_TLS)
    rt->tls = nxt_service_get(rt->services, "SSL/TLS", "OpenSSL");
    if (nxt_slow_path(rt->tls == NULL)) {
        return NXT_ERROR;
    }

    ret = rt->tls->library_init(task);
    if (nxt_slow_path(ret != NXT_OK)) {
        return ret;
    }
#endif

    ret = nxt_http_init(task);
    if (nxt_slow_path(ret != NXT_OK)) {
        return ret;
    }

    router = nxt_zalloc(sizeof(nxt_router_t));
    if (nxt_slow_path(router == NULL)) {
        return NXT_ERROR;
    }

    nxt_queue_init(&router->engines);
    nxt_queue_init(&router->sockets);
    nxt_queue_init(&router->apps);
    nxt_queue_init(&router->access_logs);

    nxt_router = router;

    controller_port = rt->port_by_type[NXT_PROCESS_CONTROLLER];
    if (controller_port != NULL) {
        nxt_router_greet_controller(task, controller_port);
    }

    return NXT_OK;
}


void
nxt_router_conf_data_handler(nxt_task_t *task, nxt_port_recv_msg_t *msg)
{
    size_t      size;
    nxt_fd_t    fd;
    nxt_port_t  *port;

    port = nxt_runtime_port_find(task->thread->runtime,
                                 msg->port_msg.pid,
                                 msg->port_msg.reply_port);
    if (nxt_slow_path(port == NULL)) {
        nxt_alert(task, "conf_data_handler: reply port not found");
        nxt_port_recv_msg_close_fds(msg);
        return;
    }

    if (nxt_buf_mem_used_size(&msg->buf->mem) != sizeof(size_t)) {
        nxt_alert(task, "conf_data_handler: unexpected buffer size (%d)",
                  (int) nxt_buf_mem_used_size(&msg->buf->mem));

        nxt_port_socket_write(task, port, NXT_PORT_MSG_RPC_ERROR, -1,
                              msg->port_msg.stream, 0, NULL);

        nxt_port_recv_msg_close_fds(msg);
        return;
    }

    nxt_memcpy(&size, msg->buf->mem.pos, sizeof(size_t));

    /* The configuration descriptor is ours from here on. */

    fd = msg->fd[0];
    msg->fd[0] = -1;

    /* Close any other descriptor, so a forged message cannot leak one. */
    nxt_port_recv_msg_close_fds(msg);

    /*
     * A waiting configuration also makes the new one wait.  After an apply
     * ends, the waiting one starts from the work queue, and a configuration
     * that arrives before that must not start first: the older one would
     * then be applied after it.
     */

    if (nxt_slow_path(nxt_router_conf_applying
                      || nxt_router_conf_deferred.port != NULL))
    {
        /*
         * Do not refuse it: the controller takes an error as "the stored
         * configuration is invalid".  Keep only the newest waiting
         * configuration.  Answer an older one with an error, because its
         * sender was replaced.
         */

        if (nxt_router_conf_deferred.port != NULL) {
            nxt_log(task, NXT_LOG_WARN, "conf_data_handler: a newer "
                    "configuration replaces the one waiting for the apply");

            nxt_port_socket_write(task, nxt_router_conf_deferred.port,
                                  NXT_PORT_MSG_RPC_ERROR, -1,
                                  nxt_router_conf_deferred.stream, 0, NULL);

            if (nxt_router_conf_deferred.fd != -1) {
                nxt_fd_close(nxt_router_conf_deferred.fd);
            }

            nxt_port_use(task, nxt_router_conf_deferred.port, -1);

            nxt_router_conf_deferred.port = NULL;
        }

        nxt_debug(task, "conf_data_handler: a configuration is being "
                  "applied, the new one waits");

        nxt_port_use(task, port, 1);

        nxt_router_conf_deferred.port = port;
        nxt_router_conf_deferred.stream = msg->port_msg.stream;
        nxt_router_conf_deferred.fd = fd;
        nxt_router_conf_deferred.size = size;

#if (NXT_TESTS)
        nxt_router_test_confs_deferred++;
#endif

        return;
    }

    nxt_router_conf_start(task, port, msg->port_msg.stream, fd, size);
}


static void
nxt_router_conf_start(nxt_task_t *task, nxt_port_t *port, uint32_t stream,
    nxt_fd_t fd, size_t size)
{
    void                    *p;
    nxt_int_t               ret;
    nxt_router_conf_t       *rtcf;
    nxt_router_temp_conf_t  *tmcf;

    p = MAP_FAILED;

    tmcf = nxt_router_temp_conf(task);
    if (nxt_slow_path(tmcf == NULL)) {
        goto fail;
    }

    if (nxt_slow_path(fd == -1)) {
        nxt_alert(task, "conf_data_handler: invalid shm fd");
        goto fail;
    }

    p = nxt_mem_mmap(NULL, size, PROT_READ, MAP_SHARED, fd, 0);

    nxt_fd_close(fd);
    fd = -1;

    if (nxt_slow_path(p == MAP_FAILED)) {
        goto fail;
    }

    nxt_debug(task, "conf_data_handler(%uz): %*s", size, size, p);

    tmcf->router_conf->router = nxt_router;
    tmcf->stream = stream;
    tmcf->port = port;

    nxt_port_use(task, tmcf->port, 1);

    /* Ended by nxt_router_conf_ready() or nxt_router_conf_error(). */
    nxt_router_conf_applying = 1;

    ret = nxt_router_conf_create(task, tmcf, p, nxt_pointer_to(p, size));

    if (nxt_fast_path(ret == NXT_OK)) {
        nxt_router_conf_apply(task, tmcf, NULL);

    } else {
        nxt_router_conf_error(task, tmcf);
    }

    nxt_mem_munmap(p, size);

    return;

fail:

    nxt_port_socket_write(task, port, NXT_PORT_MSG_RPC_ERROR, -1, stream, 0,
                          NULL);

    if (tmcf != NULL) {
        /* Free what nxt_router_temp_conf() made, including the rtcf pool. */
        rtcf = tmcf->router_conf;

        if (rtcf->tstr_state != NULL) {
            nxt_tstr_state_release(rtcf->tstr_state);
        }

        nxt_mp_destroy(rtcf->mem_pool);
        nxt_mp_release(tmcf->mem_pool);

    } else if (fd != -1) {
        /*
         * nxt_router_temp_conf() already failed, so it did not take the
         * descriptor.  Nothing else owns it, and nxt_port_recv_msg_close_fds()
         * could not close it because msg->fd[0] was cleared above.
         */
        nxt_fd_close(fd);
    }

    if (p != MAP_FAILED) {
        nxt_mem_munmap(p, size);
    }
}


/*
 * Ends an apply.  The waiting configuration starts from the work queue, not
 * from here, because the caller still releases the apply that ended.
 */

static void
nxt_router_conf_end(nxt_task_t *task)
{
    nxt_router_conf_applying = 0;

    if (nxt_router_conf_deferred.port != NULL) {
        nxt_work_queue_add(&task->thread->engine->fast_work_queue,
                           nxt_router_conf_deferred_handler, task, NULL, NULL);
    }
}


static void
nxt_router_conf_deferred_handler(nxt_task_t *task, void *obj, void *data)
{
    size_t      size;
    uint32_t    stream;
    nxt_fd_t    fd;
    nxt_port_t  *port;

    port = nxt_router_conf_deferred.port;

    if (port == NULL || nxt_router_conf_applying) {
        /* Another apply started first; its end posts this again. */
        return;
    }

    stream = nxt_router_conf_deferred.stream;
    fd = nxt_router_conf_deferred.fd;
    size = nxt_router_conf_deferred.size;

    nxt_router_conf_deferred.port = NULL;

    nxt_router_conf_start(task, port, stream, fd, size);

    nxt_port_use(task, port, -1);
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
            (void) nxt_port_socket_write(task, proto_port, NXT_PORT_MSG_QUIT,
                                         -1, 0, 0, NULL);

            nxt_port_close(task, proto_port);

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


void
nxt_router_status_handler(nxt_task_t *task, nxt_port_recv_msg_t *msg)
{
    u_char                   *p;
    size_t                   alloc;
    nxt_app_t                *app;
    nxt_buf_t                *b;
    nxt_uint_t               type;
    nxt_port_t               *port;
    nxt_status_app_t         *app_stat;
    nxt_event_engine_t       *engine;
    nxt_status_report_t      *report;
    nxt_router_access_log_t  *access_log;
    uint64_t                 access_log_lost;

    port = nxt_runtime_port_find(task->thread->runtime,
                                 msg->port_msg.pid,
                                 msg->port_msg.reply_port);
    if (nxt_slow_path(port == NULL)) {
        nxt_alert(task, "nxt_router_status_handler(): reply port not found");
        return;
    }

    access_log = nxt_router->access_log;

    alloc = sizeof(nxt_status_report_t);

    if (access_log != NULL) {
        alloc += access_log->path.length;
    }

    nxt_queue_each(app, &nxt_router->apps, nxt_app_t, link) {

        alloc += sizeof(nxt_status_app_t) + app->name.length;

    } nxt_queue_loop;

    b = nxt_buf_mem_alloc(port->mem_pool, alloc, 0);
    if (nxt_slow_path(b == NULL)) {
        type = NXT_PORT_MSG_RPC_ERROR;
        goto fail;
    }

    report = (nxt_status_report_t *) b->mem.free;
    b->mem.free = b->mem.end;

    nxt_memzero(report, sizeof(nxt_status_report_t));

    nxt_queue_each(engine, &nxt_router->engines, nxt_event_engine_t, link0) {

        report->accepted_conns += nxt_atomic_load(&engine->accepted_conns_cnt);
        report->idle_conns += nxt_atomic_load(&engine->idle_conns_cnt);
        report->closed_conns += nxt_atomic_load(&engine->closed_conns_cnt);
        report->requests += nxt_atomic_load(&engine->requests_cnt);

    } nxt_queue_loop;

#if (NXT_HAVE_OTEL)
    /*
     * Span export health.  The counters live in the Rust exporter wrapper,
     * which runs in this process, so the router is the only place they can be
     * read from.  A build without OTel, or a configuration with no
     * "settings/telemetry", leaves the memzero'd zeros in place and
     * nxt_status_get() then omits the "telemetry" object entirely.
     */
    report->otel_configured = nxt_otel_rs_export_stats(
                                  &report->otel_spans_exported,
                                  &report->otel_spans_failed);
#endif

    report->apps_count = 0;
    app_stat = report->apps;
    p = b->mem.end;

    if (access_log != NULL) {
        p -= access_log->path.length;

        nxt_memcpy(p, access_log->path.start, access_log->path.length);

        /*
         * The lock, not the write mutex: a writer holds the mutex across a
         * write() that blocks on a stalled log, and the status report runs on
         * the main engine of the router.
         */

        nxt_thread_spin_lock(&access_log->lock);
        access_log_lost = access_log->lost;
        nxt_thread_spin_unlock(&access_log->lock);

        report->access_log_configured = 1;
        report->access_log_lost = access_log_lost;
        report->access_log_path.length = access_log->path.length;
        report->access_log_path.start = (u_char *) (p - b->mem.pos);
    }

    nxt_queue_each(app, &nxt_router->apps, nxt_app_t, link) {
        p -= app->name.length;

        nxt_memcpy(p, app->name.start, app->name.length);

        app_stat->name.length = app->name.length;
        app_stat->name.start = (u_char *) (p - b->mem.pos);

        /*
         * The sources are nxt_atomic_t and other threads update them while
         * this report holds no lock -- some of those updates without that
         * lock either -- so each read is an atomic load.  Every counter is
         * also bounded far below 2^32 -- by max_processes, by the port set,
         * or by the in-flight request count -- so the casts to the 32-bit
         * report fields cannot truncate.
         */
        app_stat->active_requests =
            (uint32_t) nxt_atomic_load(&app->active_requests);
        app_stat->pending_processes =
            (uint32_t) nxt_atomic_load(&app->pending_processes);
        app_stat->processes = (uint32_t) nxt_atomic_load(&app->processes);
        app_stat->unaccounted_processes =
            (uint32_t) nxt_atomic_load(&app->unaccounted_processes);
        app_stat->idle_processes =
            (uint32_t) nxt_atomic_load(&app->idle_processes);
        app_stat->detached_processes =
            (uint32_t) nxt_atomic_load(&app->detached_processes);

        report->apps_count++;
        app_stat++;
    } nxt_queue_loop;

    type = NXT_PORT_MSG_RPC_READY_LAST;

fail:

    if (nxt_slow_path(nxt_port_socket_write(task, port, type, -1,
                                            msg->port_msg.stream, 0, b)
                      != NXT_OK)
        && b != NULL)
    {
        /*
         * Still ours: the port layer takes the buffer only on NXT_OK, and
         * this one lives in the reply port's pool, so it would sit there
         * until the controller's port is released.
         */

        nxt_work_queue_add(&task->thread->engine->fast_work_queue,
                           b->completion_handler, task, b, b->parent);

        (void) nxt_port_socket_write(task, port, NXT_PORT_MSG_RPC_ERROR, -1,
                                     msg->port_msg.stream, 0, NULL);
    }
}


static nxt_router_temp_conf_t *
nxt_router_temp_conf(nxt_task_t *task)
{
    nxt_mp_t                *mp, *tmp;
    nxt_router_conf_t       *rtcf;
    nxt_router_temp_conf_t  *tmcf;

#if (NXT_TESTS)
    if (nxt_router_test_temp_conf_failures != 0) {
        nxt_router_test_temp_conf_failures--;
        return NULL;
    }
#endif

    mp = nxt_mp_create(1024, 128, 256, 32);
    if (nxt_slow_path(mp == NULL)) {
        return NULL;
    }

    rtcf = nxt_mp_zget(mp, sizeof(nxt_router_conf_t));
    if (nxt_slow_path(rtcf == NULL)) {
        goto out_free_mp;
    }

    rtcf->mem_pool = mp;

    rtcf->tstr_state = nxt_tstr_state_new(mp, 0);
    if (nxt_slow_path(rtcf->tstr_state == NULL)) {
        goto out_free_mp;
    }

#if (NXT_HAVE_NJS)
    nxt_http_register_js_proto(rtcf->tstr_state->jcf);
#endif

    tmp = nxt_mp_create(1024, 128, 256, 32);
    if (nxt_slow_path(tmp == NULL)) {
        goto out_free_tstr_state;
    }

    tmcf = nxt_mp_zget(tmp, sizeof(nxt_router_temp_conf_t));
    if (nxt_slow_path(tmcf == NULL)) {
        goto out_free;
    }

    tmcf->mem_pool = tmp;
    tmcf->router_conf = rtcf;
    tmcf->count = 1;
    tmcf->engine = task->thread->engine;

    tmcf->engines = nxt_array_create(tmcf->mem_pool, 4,
                                     sizeof(nxt_router_engine_conf_t));
    if (nxt_slow_path(tmcf->engines == NULL)) {
        goto out_free;
    }

    nxt_queue_init(&creating_sockets);
    nxt_queue_init(&pending_sockets);
    nxt_queue_init(&updating_sockets);
    nxt_queue_init(&keeping_sockets);
    nxt_queue_init(&deleting_sockets);

#if (NXT_TLS)
    nxt_queue_init(&tmcf->tls);
#endif

#if (NXT_HAVE_NJS)
    nxt_queue_init(&tmcf->js_modules);
#endif

    nxt_queue_init(&tmcf->apps);
    nxt_queue_init(&tmcf->previous);

    return tmcf;

out_free:

    nxt_mp_destroy(tmp);

out_free_tstr_state:

    if (rtcf->tstr_state != NULL) {
        nxt_tstr_state_release(rtcf->tstr_state);
    }

out_free_mp:

    nxt_mp_destroy(mp);

    return NULL;
}


#if (NXT_TESTS)

/*
 * src/test/nxt_router_start_timeout_test.c drives the config-apply start
 * against a real temporary configuration, because that is the one whose
 * failure path releases the pool the START_PROCESS payload lives in.  Building
 * one by hand would not do: nxt_router_temp_conf() is also what initialises the
 * socket queues nxt_router_conf_error() walks.
 */

nxt_router_temp_conf_t *
nxt_router_test_temp_conf(nxt_task_t *task)
{
    return nxt_router_temp_conf(task);
}


/* For src/test/nxt_router_conf_overlap_test.c. */

/* Each one makes the next nxt_router_temp_conf() fail. */
nxt_uint_t  nxt_router_test_temp_conf_failures;

nxt_uint_t  nxt_router_test_confs_deferred;


void
nxt_router_test_conf_data_handler(nxt_task_t *task, nxt_port_recv_msg_t *msg)
{
    nxt_router_conf_data_handler(task, msg);
}


void
nxt_router_test_conf_applying_set(nxt_bool_t applying)
{
    nxt_router_conf_applying = applying;
}


nxt_bool_t
nxt_router_test_conf_deferred(void)
{
    return (nxt_router_conf_deferred.port != NULL);
}


nxt_bool_t
nxt_router_test_conf_applying(void)
{
    return nxt_router_conf_applying;
}

#endif


void
nxt_router_conf_apply(nxt_task_t *task, void *obj, void *data)
{
    nxt_int_t                    ret;
    nxt_app_t                    *app;
    nxt_router_t                 *router;
    nxt_runtime_t                *rt;
    nxt_queue_link_t             *qlk;
    nxt_socket_conf_t            *skcf;
    nxt_router_conf_t            *rtcf;
    nxt_router_temp_conf_t       *tmcf;
    const nxt_event_interface_t  *interface;
#if (NXT_TLS)
    nxt_router_tlssock_t         *tls;
#endif
#if (NXT_HAVE_NJS)
    nxt_router_js_module_t       *js_module;
#endif

    tmcf = obj;

    qlk = nxt_queue_first(&pending_sockets);

    if (qlk != nxt_queue_tail(&pending_sockets)) {
        nxt_queue_remove(qlk);
        nxt_queue_insert_tail(&creating_sockets, qlk);

        skcf = nxt_queue_link_data(qlk, nxt_socket_conf_t, link);

        nxt_router_listen_socket_rpc_create(task, tmcf, skcf);

        return;
    }

#if (NXT_TLS)
    qlk = nxt_queue_last(&tmcf->tls);

    if (qlk != nxt_queue_head(&tmcf->tls)) {
        nxt_queue_remove(qlk);

        tls = nxt_queue_link_data(qlk, nxt_router_tlssock_t, link);

        nxt_cert_store_get(task, &tls->name, tmcf->mem_pool,
                           nxt_router_tls_rpc_handler, tls);
        return;
    }
#endif

#if (NXT_HAVE_NJS)
    qlk = nxt_queue_last(&tmcf->js_modules);

    if (qlk != nxt_queue_head(&tmcf->js_modules)) {
        nxt_queue_remove(qlk);

        js_module = nxt_queue_link_data(qlk, nxt_router_js_module_t, link);

        nxt_script_store_get(task, &js_module->name, tmcf->mem_pool,
                             nxt_router_js_module_rpc_handler, js_module);
        return;
    }
#endif

    rtcf = tmcf->router_conf;

    ret = nxt_tstr_state_done(rtcf->tstr_state, NULL);
    if (nxt_slow_path(ret != NXT_OK)) {
        goto fail;
    }

    nxt_queue_each(app, &tmcf->apps, nxt_app_t, link) {

        if (nxt_router_app_need_start(app)) {
            nxt_router_app_rpc_create(task, tmcf, app);
            return;
        }

    } nxt_queue_loop;

    if (rtcf->access_log != NULL && rtcf->access_log->fd == -1) {
        nxt_router_access_log_open(task, tmcf);
        return;
    }

    rt = task->thread->runtime;

    interface = nxt_service_get(rt->services, "engine", NULL);

    router = rtcf->router;

    ret = nxt_router_engines_create(task, router, tmcf, interface);
    if (nxt_slow_path(ret != NXT_OK)) {
        goto fail;
    }

    ret = nxt_router_threads_create(task, rt, tmcf);
    if (nxt_slow_path(ret != NXT_OK)) {
        goto fail;
    }

    nxt_router_apps_sort(task, router, tmcf);

    nxt_router_apps_hash_use(task, rtcf, 1);

    /*
     * This must be done before the jobs are posted: until then the listeners
     * hold their joints, so no other thread releases a conf in these queues.
     */
    nxt_router_socket_confs_detach(&keeping_sockets);
    nxt_router_socket_confs_detach(&deleting_sockets);

    nxt_router_engines_post(router, tmcf);

    nxt_queue_add(&router->sockets, &updating_sockets);
    nxt_queue_add(&router->sockets, &creating_sockets);

    if (router->access_log != rtcf->access_log) {
        nxt_router_access_log_use(&router->lock, rtcf->access_log);

        nxt_router_access_log_release(task, &router->lock, router->access_log);

        router->access_log = rtcf->access_log;
    }

    nxt_router_conf_ready(task, tmcf);

    return;

fail:

    nxt_router_conf_error(task, tmcf);

    return;
}


/*
 * The replaced and deleted socket confs live until their last connection is
 * closed.  A worker thread then removes the link in nxt_router_conf_release(),
 * maybe during a later apply.  So the link must not point to the static queue
 * heads: that apply uses them again.
 */

static void
nxt_router_socket_confs_detach(nxt_queue_t *sockets)
{
    nxt_queue_link_t  *qlk;

    while (!nxt_queue_is_empty(sockets)) {
        qlk = nxt_queue_first(sockets);

        nxt_queue_remove(qlk);
        nxt_queue_self(qlk);
    }
}


static void
nxt_router_conf_wait(nxt_task_t *task, void *obj, void *data)
{
    nxt_joint_job_t  *job;

    job = obj;

    /* The task of the job is in tmcf->mem_pool, which is released here. */

    nxt_router_conf_ready(&job->tmcf->engine->task, job->tmcf);
}


#if (NXT_TESTS)

/* For src/test/nxt_router_conf_overlap_test.c. */

void
nxt_router_test_conf_wait(nxt_joint_job_t *job)
{
    nxt_router_conf_wait(&job->task, job, NULL);
}

#endif


/*
 * Hand a joint job's temporary configuration reference back to the
 * configuration thread.  Resetting work.next is not optional: the job was
 * chained on recf->jobs when it was built, and posting a work item that still
 * points at its old neighbour silently splices that neighbour into the target
 * engine's locked queue.  The job must not be touched after the post -- the
 * configuration thread may run nxt_router_conf_wait() and release the pool the
 * job lives in at any point from here on.
 */

nxt_inline void
nxt_router_conf_wait_post(nxt_joint_job_t *job)
{
    job->work.next = NULL;
    job->work.handler = nxt_router_conf_wait;

    nxt_event_engine_post(job->tmcf->engine, &job->work);
}


static void
nxt_router_conf_ready(nxt_task_t *task, nxt_router_temp_conf_t *tmcf)
{
    uint32_t               count;
    nxt_router_conf_t      *rtcf;
    nxt_thread_spinlock_t  *lock;

    nxt_debug(task, "temp conf %p count: %D", tmcf, tmcf->count);

    if (--tmcf->count > 0) {
        return;
    }

    nxt_router_conf_end(task);

    nxt_router_conf_send(task, tmcf, NXT_PORT_MSG_RPC_READY_LAST);

    rtcf = tmcf->router_conf;

    lock = &rtcf->router->lock;

    nxt_thread_spin_lock(lock);

    count = rtcf->count;

    nxt_thread_spin_unlock(lock);

    nxt_debug(task, "rtcf %p: %D", rtcf, count);

    if (count == 0) {
        nxt_router_apps_hash_use(task, rtcf, -1);

        nxt_router_access_log_release(task, lock, rtcf->access_log);

        nxt_tstr_state_release(rtcf->tstr_state);

        nxt_mp_destroy(rtcf->mem_pool);
    }

    nxt_mp_release(tmcf->mem_pool);
}


void
nxt_router_conf_error(nxt_task_t *task, nxt_router_temp_conf_t *tmcf)
{
    nxt_app_t          *app;
    nxt_socket_t       s;
    nxt_router_t       *router;
    nxt_queue_link_t   *qlk;
    nxt_socket_conf_t  *skcf;
    nxt_router_conf_t  *rtcf;

    nxt_alert(task, "failed to apply new conf");

    nxt_router_conf_end(task);

    for (qlk = nxt_queue_first(&creating_sockets);
         qlk != nxt_queue_tail(&creating_sockets);
         qlk = nxt_queue_next(qlk))
    {
        skcf = nxt_queue_link_data(qlk, nxt_socket_conf_t, link);
        s = skcf->listen->socket;

        if (s != -1) {
            nxt_socket_close(task, s);
            nxt_router_listen_socket_unlink(task, skcf->listen->sockaddr);
        }

        nxt_free(skcf->listen);
    }

    /*
     * The listeners that conf_apply did not reach yet: no socket was
     * created for them, but nxt_router_socket_conf() allocated the
     * nxt_listen_socket_t.  It is NULL if that allocation failed.
     */

    for (qlk = nxt_queue_first(&pending_sockets);
         qlk != nxt_queue_tail(&pending_sockets);
         qlk = nxt_queue_next(qlk))
    {
        skcf = nxt_queue_link_data(qlk, nxt_socket_conf_t, link);

        if (skcf->listen != NULL) {
            nxt_free(skcf->listen);
        }
    }

    rtcf = tmcf->router_conf;

    nxt_queue_each(app, &tmcf->apps, nxt_app_t, link) {

        nxt_router_app_unlink(task, app);

    } nxt_queue_loop;

    router = rtcf->router;

    nxt_queue_add(&router->sockets, &keeping_sockets);
    nxt_queue_add(&router->sockets, &deleting_sockets);

    nxt_queue_add(&router->apps, &tmcf->previous);

    nxt_router_engines_abort(task, tmcf);

    nxt_router_access_log_release(task, &router->lock, rtcf->access_log);

#if (NXT_TLS)
    /*
     * The new socket confs go with rtcf->mem_pool, but the TLS contexts
     * built for them so far are OpenSSL allocations.  No connection uses
     * them: the listen joints are posted to the engines only on success.
     * The confs in keeping_sockets are the old ones and stay in use.
     */
    nxt_router_conf_error_tls(task, &creating_sockets);
    nxt_router_conf_error_tls(task, &updating_sockets);
#endif

    /* The njs VM is not in the pool. */
    nxt_tstr_state_release(rtcf->tstr_state);

    nxt_mp_destroy(rtcf->mem_pool);

    nxt_router_conf_send(task, tmcf, NXT_PORT_MSG_RPC_ERROR);

    nxt_mp_release(tmcf->mem_pool);
}


#if (NXT_TLS)

static void
nxt_router_conf_error_tls(nxt_task_t *task, nxt_queue_t *sockets)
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
            task->thread->runtime->tls->server_free(task, skcf->tls);
        }
    }
}

#endif


static void
nxt_router_conf_send(nxt_task_t *task, nxt_router_temp_conf_t *tmcf,
    nxt_port_msg_type_t type)
{
    nxt_port_socket_write(task, tmcf->port, type, -1, tmcf->stream, 0, NULL);

    nxt_port_use(task, tmcf->port, -1);

    tmcf->port = NULL;
}


static nxt_conf_map_t  nxt_router_conf[] = {
    {
        nxt_string("listen_threads"),
        NXT_CONF_MAP_INT32,
        offsetof(nxt_router_conf_t, threads),
    },
};


static nxt_conf_map_t  nxt_router_app_conf[] = {
    {
        nxt_string("type"),
        NXT_CONF_MAP_STR,
        offsetof(nxt_router_app_conf_t, type),
    },

    {
        nxt_string("limits"),
        NXT_CONF_MAP_PTR,
        offsetof(nxt_router_app_conf_t, limits_value),
    },

    {
        nxt_string("processes"),
        NXT_CONF_MAP_INT32,
        offsetof(nxt_router_app_conf_t, processes),
    },

    {
        nxt_string("processes"),
        NXT_CONF_MAP_PTR,
        offsetof(nxt_router_app_conf_t, processes_value),
    },

    {
        nxt_string("threads"),
        NXT_CONF_MAP_INT32,
        offsetof(nxt_router_app_conf_t, threads),
    },

    {
        nxt_string("targets"),
        NXT_CONF_MAP_PTR,
        offsetof(nxt_router_app_conf_t, targets_value),
    },
};


static nxt_conf_map_t  nxt_router_app_limits_conf[] = {
    {
        nxt_string("timeout"),
        NXT_CONF_MAP_MSEC,
        offsetof(nxt_router_app_conf_t, timeout),
    },

    {
        nxt_string("start_timeout"),
        NXT_CONF_MAP_MSEC,
        offsetof(nxt_router_app_conf_t, start_timeout),
    },
};


static nxt_conf_map_t  nxt_router_app_processes_conf[] = {
    {
        nxt_string("spare"),
        NXT_CONF_MAP_INT32,
        offsetof(nxt_router_app_conf_t, spare_processes),
    },

    {
        nxt_string("max"),
        NXT_CONF_MAP_INT32,
        offsetof(nxt_router_app_conf_t, max_processes),
    },

    {
        nxt_string("idle_timeout"),
        NXT_CONF_MAP_MSEC,
        offsetof(nxt_router_app_conf_t, idle_timeout),
    },
};


static nxt_conf_map_t  nxt_router_listener_conf[] = {
    {
        nxt_string("pass"),
        NXT_CONF_MAP_STR_COPY,
        offsetof(nxt_router_listener_conf_t, pass),
    },

    {
        nxt_string("application"),
        NXT_CONF_MAP_STR_COPY,
        offsetof(nxt_router_listener_conf_t, application),
    },

    {
        nxt_string("backlog"),
        NXT_CONF_MAP_INT32,
        offsetof(nxt_router_listener_conf_t, backlog),
    },
};


static nxt_conf_map_t  nxt_router_http_conf[] = {
    {
        nxt_string("header_buffer_size"),
        NXT_CONF_MAP_SIZE,
        offsetof(nxt_socket_conf_t, header_buffer_size),
    },

    {
        nxt_string("large_header_buffer_size"),
        NXT_CONF_MAP_SIZE,
        offsetof(nxt_socket_conf_t, large_header_buffer_size),
    },

    {
        nxt_string("large_header_buffers"),
        NXT_CONF_MAP_SIZE,
        offsetof(nxt_socket_conf_t, large_header_buffers),
    },

    {
        nxt_string("body_buffer_size"),
        NXT_CONF_MAP_SIZE,
        offsetof(nxt_socket_conf_t, body_buffer_size),
    },

    {
        nxt_string("max_body_size"),
        NXT_CONF_MAP_SIZE,
        offsetof(nxt_socket_conf_t, max_body_size),
    },

    {
        nxt_string("idle_timeout"),
        NXT_CONF_MAP_MSEC,
        offsetof(nxt_socket_conf_t, idle_timeout),
    },

    {
        nxt_string("header_read_timeout"),
        NXT_CONF_MAP_MSEC,
        offsetof(nxt_socket_conf_t, header_read_timeout),
    },

    {
        nxt_string("body_read_timeout"),
        NXT_CONF_MAP_MSEC,
        offsetof(nxt_socket_conf_t, body_read_timeout),
    },

    {
        nxt_string("send_timeout"),
        NXT_CONF_MAP_MSEC,
        offsetof(nxt_socket_conf_t, send_timeout),
    },

    {
        nxt_string("body_min_rate"),
        NXT_CONF_MAP_INT32,
        offsetof(nxt_socket_conf_t, body_min_rate),
    },

    {
        nxt_string("send_min_rate"),
        NXT_CONF_MAP_INT32,
        offsetof(nxt_socket_conf_t, send_min_rate),
    },

    {
        nxt_string("body_temp_path"),
        NXT_CONF_MAP_STR_COPY,
        offsetof(nxt_socket_conf_t, body_temp_path),
    },

    {
        nxt_string("discard_unsafe_fields"),
        NXT_CONF_MAP_INT8,
        offsetof(nxt_socket_conf_t, discard_unsafe_fields),
    },

    {
        nxt_string("log_route"),
        NXT_CONF_MAP_INT8,
        offsetof(nxt_socket_conf_t, log_route),
    },

    {
        nxt_string("server_version"),
        NXT_CONF_MAP_INT8,
        offsetof(nxt_socket_conf_t, server_version),
    },

    {
        nxt_string("chunked_transform"),
        NXT_CONF_MAP_INT8,
        offsetof(nxt_socket_conf_t, chunked_transform),
    },
};


static nxt_conf_map_t  nxt_router_websocket_conf[] = {
    {
        nxt_string("max_frame_size"),
        NXT_CONF_MAP_SIZE,
        offsetof(nxt_websocket_conf_t, max_frame_size),
    },

    {
        nxt_string("read_timeout"),
        NXT_CONF_MAP_MSEC,
        offsetof(nxt_websocket_conf_t, read_timeout),
    },

    {
        nxt_string("keepalive_interval"),
        NXT_CONF_MAP_MSEC,
        offsetof(nxt_websocket_conf_t, keepalive_interval),
    },

};


#if (NXT_HAVE_OTEL)

/*
 * The telemetry settings currently applied to the Rust exporter.
 *
 * nxt_otel_rs_init() flushes the live provider and builds a new one, which
 * blocks the router's control thread for as long as the export of the pending
 * batch takes -- up to the exporter's 10s timeout against an unreachable
 * collector -- and drops whatever is in flight across the swap.  Every config
 * apply used to pay that, including applies that do not touch
 * /settings/telemetry at all (adding a route, changing an app).  Caching what
 * was applied lets an unchanged telemetry section be a no-op.
 *
 * Only exact equality is treated as unchanged; anything the comparison cannot
 * establish falls through to the rebuild, which is the old behaviour.
 */
typedef struct {
    nxt_bool_t  configured;
    nxt_str_t   endpoint;
    nxt_str_t   protocol;
    double      sample_fraction;
    double      batch_size;
} nxt_otel_applied_conf_t;


static nxt_otel_applied_conf_t  nxt_otel_applied_conf;


static nxt_bool_t
nxt_router_otel_conf_unchanged(nxt_str_t *endpoint, nxt_str_t *protocol,
    double sample_fraction, double batch_size)
{
    /*
     * The doubles are re-parsed from the same JSON text on every apply, so an
     * unchanged section reproduces them bit for bit; an exact comparison is
     * therefore the right test here, and any inequality only costs a rebuild.
     */
    return nxt_otel_applied_conf.configured
           && nxt_strstr_eq(&nxt_otel_applied_conf.endpoint, endpoint)
           && nxt_strstr_eq(&nxt_otel_applied_conf.protocol, protocol)
           && nxt_otel_applied_conf.sample_fraction == sample_fraction
           && nxt_otel_applied_conf.batch_size == batch_size;
}


static nxt_int_t
nxt_router_otel_conf_store_str(nxt_str_t *dst, const nxt_str_t *src)
{
    u_char  *p;

    p = NULL;

    if (src->length != 0) {
        p = nxt_malloc(src->length);
        if (nxt_slow_path(p == NULL)) {
            return NXT_ERROR;
        }

        memcpy(p, src->start, src->length);
    }

    nxt_free(dst->start);

    dst->start = p;
    dst->length = src->length;

    return NXT_OK;
}


/*
 * Remember what was just handed to nxt_otel_rs_init().  The strings point into
 * the configuration memory pool, which is released once this apply completes,
 * so they have to be copied.  On any failure the cache is invalidated, which
 * only means the next apply rebuilds unconditionally.
 */
static void
nxt_router_otel_conf_remember(nxt_str_t *endpoint, nxt_str_t *protocol,
    double sample_fraction, double batch_size)
{
    if (nxt_slow_path(nxt_router_otel_conf_store_str(
                          &nxt_otel_applied_conf.endpoint, endpoint) != NXT_OK
                      || nxt_router_otel_conf_store_str(
                          &nxt_otel_applied_conf.protocol,
                          protocol) != NXT_OK))
    {
        nxt_otel_applied_conf.configured = 0;
        return;
    }

    nxt_otel_applied_conf.sample_fraction = sample_fraction;
    nxt_otel_applied_conf.batch_size = batch_size;
    nxt_otel_applied_conf.configured = 1;
}

#endif


static nxt_int_t
nxt_router_conf_create(nxt_task_t *task, nxt_router_temp_conf_t *tmcf,
    u_char *start, u_char *end)
{
    u_char                      *p;
    size_t                      size, app_size;
    nxt_mp_t                    *mp, *app_mp;
    uint32_t                    next, next_target;
    nxt_int_t                   ret;
    nxt_str_t                   name, target;
    nxt_app_t                   *app, *prev;
    nxt_str_t                   *t, *s, *targets;
    nxt_uint_t                  n, i;
    nxt_port_t                  *port;
    nxt_router_t                *router;
    nxt_app_joint_t             *app_joint;
#if (NXT_TLS)
    nxt_tls_init_t              *tls_init;
    nxt_conf_value_t            *certificate;
#endif
#if (NXT_HAVE_NJS)
    nxt_conf_value_t            *js_module;
#endif
#if (NXT_HAVE_OTEL)
    double                      telemetry_sample_fraction, telemetry_batching;
    nxt_str_t                   telemetry_endpoint, telemetry_proto;
    nxt_conf_value_t            *otel, *otel_endpoint, *otel_sampling,
                                *otel_batching, *otel_proto;
#endif
    nxt_conf_value_t            *root, *conf, *http, *value, *websocket;
    nxt_conf_value_t            *comp;
    nxt_conf_value_t            *applications, *application, *settings;
    nxt_conf_value_t            *listeners, *listener;
    nxt_socket_conf_t           *skcf;
    nxt_router_conf_t           *rtcf;
    nxt_http_routes_t           *routes;
    nxt_event_engine_t          *engine;
    nxt_app_lang_module_t       *lang;
    nxt_router_app_conf_t       apcf;
    nxt_router_listener_conf_t  lscf;

    static const nxt_str_t  settings_path = nxt_string("/settings");
    static const nxt_str_t  http_path = nxt_string("/settings/http");
    static const nxt_str_t  applications_path = nxt_string("/applications");
    static const nxt_str_t  listeners_path = nxt_string("/listeners");
    static const nxt_str_t  routes_path = nxt_string("/routes");
    static const nxt_str_t  access_log_path = nxt_string("/access_log");
#if (NXT_TLS)
    static const nxt_str_t  certificate_path = nxt_string("/tls/certificate");
    static const nxt_str_t  conf_commands_path =
                                nxt_string("/tls/conf_commands");
    static const nxt_str_t  conf_cache_path =
                                nxt_string("/tls/session/cache_size");
    static const nxt_str_t  conf_timeout_path =
                                nxt_string("/tls/session/timeout");
    static const nxt_str_t  conf_tickets = nxt_string("/tls/session/tickets");
#endif
#if (NXT_HAVE_NJS)
    static const nxt_str_t  js_module_path = nxt_string("/settings/js_module");
#endif
    static const nxt_str_t  static_path = nxt_string("/settings/http/static");
    static const nxt_str_t  websocket_path =
                                nxt_string("/settings/http/websocket");
    static const nxt_str_t  compression_path =
                                nxt_string("/settings/http/compression");
    static const nxt_str_t  forwarded_path = nxt_string("/forwarded");
    static const nxt_str_t  client_ip_path = nxt_string("/client_ip");
#if (NXT_HAVE_OTEL)
    static const nxt_str_t  telemetry_path = nxt_string("/settings/telemetry");
    static const nxt_str_t  telemetry_endpoint_path =
                                nxt_string("/settings/telemetry/endpoint");
    static const nxt_str_t  telemetry_batch_path =
                                nxt_string("/settings/telemetry/batch_size");
    static const nxt_str_t  telemetry_sample_path =
                                nxt_string("/settings/telemetry/sampling_ratio");
    static const nxt_str_t  telemetry_proto_path =
                                nxt_string("/settings/telemetry/protocol");
#endif

    root = nxt_conf_json_parse(tmcf->mem_pool, start, end, NULL);
    if (root == NULL) {
        nxt_alert(task, "configuration parsing error");
        return NXT_ERROR;
    }

    rtcf = tmcf->router_conf;
    mp = rtcf->mem_pool;

    settings = nxt_conf_get_path(root, &settings_path);
    if (settings != NULL) {
        ret = nxt_conf_map_object(mp, settings, nxt_router_conf,
                                  nxt_nitems(nxt_router_conf), rtcf);
        if (ret != NXT_OK) {
            nxt_alert(task, "router_conf map error");
            return NXT_ERROR;
        }
    }

    if (rtcf->threads == 0) {
        rtcf->threads = nxt_ncpu;
    }

    conf = nxt_conf_get_path(root, &static_path);

    ret = nxt_router_conf_process_static(task, rtcf, conf);
    if (nxt_slow_path(ret != NXT_OK)) {
        return NXT_ERROR;
    }

    router = rtcf->router;

    applications = nxt_conf_get_path(root, &applications_path);

    if (applications != NULL) {
        next = 0;

        for ( ;; ) {
            application = nxt_conf_next_object_member(applications,
                                                      &name, &next);
            if (application == NULL) {
                break;
            }

            nxt_debug(task, "application \"%V\"", &name);

            size = nxt_conf_json_length(application, NULL);

            /* The nxt_app_t, the name, and the configuration. */
            if (nxt_slow_path(nxt_size_add(sizeof(nxt_app_t) + name.length,
                                           size, &app_size)
                              != 0))
            {
                goto fail;
            }

            app_mp = nxt_mp_create(4096, 128, 1024, 64);
            if (nxt_slow_path(app_mp == NULL)) {
                goto fail;
            }

            app_joint = NULL;

            app = nxt_mp_get(app_mp, app_size);
            if (app == NULL) {
                goto app_fail;
            }

            nxt_memzero(app, sizeof(nxt_app_t));

            app->mem_pool = app_mp;

            app->name.start = nxt_pointer_to(app, sizeof(nxt_app_t));
            app->conf.start = nxt_pointer_to(app, sizeof(nxt_app_t)
                                                  + name.length);

            p = nxt_conf_json_print(app->conf.start, application, NULL);
            app->conf.length = p - app->conf.start;

            nxt_assert(app->conf.length <= size);

            nxt_debug(task, "application conf \"%V\"", &app->conf);

            prev = nxt_router_app_find(&router->apps, &name);

            if (prev != NULL && nxt_strstr_eq(&app->conf, &prev->conf)) {
                nxt_mp_destroy(app_mp);

                nxt_queue_remove(&prev->link);
                nxt_queue_insert_tail(&tmcf->previous, &prev->link);

                ret = nxt_router_apps_hash_add(rtcf, prev);
                if (nxt_slow_path(ret != NXT_OK)) {
                    goto fail;
                }

                continue;
            }

            apcf.processes = 1;
            apcf.max_processes = 1;
            apcf.spare_processes = 0;
            apcf.threads = 1;
            apcf.timeout = 0;
            apcf.start_timeout = NXT_APP_START_TIMEOUT;
            apcf.idle_timeout = 15000;
            apcf.limits_value = NULL;
            apcf.processes_value = NULL;
            apcf.targets_value = NULL;

            app_joint = nxt_malloc(sizeof(nxt_app_joint_t));
            if (nxt_slow_path(app_joint == NULL)) {
                goto app_fail;
            }

            nxt_memzero(app_joint, sizeof(nxt_app_joint_t));

            ret = nxt_conf_map_object(mp, application, nxt_router_app_conf,
                                      nxt_nitems(nxt_router_app_conf), &apcf);
            if (ret != NXT_OK) {
                nxt_alert(task, "application map error");
                goto app_fail;
            }

            if (apcf.limits_value != NULL) {

                if (nxt_conf_type(apcf.limits_value) != NXT_CONF_OBJECT) {
                    nxt_alert(task, "application limits is not object");
                    goto app_fail;
                }

                ret = nxt_conf_map_object(mp, apcf.limits_value,
                                        nxt_router_app_limits_conf,
                                        nxt_nitems(nxt_router_app_limits_conf),
                                        &apcf);
                if (ret != NXT_OK) {
                    nxt_alert(task, "application limits map error");
                    goto app_fail;
                }
            }

            if (apcf.processes_value != NULL
                && nxt_conf_type(apcf.processes_value) == NXT_CONF_OBJECT)
            {
                ret = nxt_conf_map_object(mp, apcf.processes_value,
                                     nxt_router_app_processes_conf,
                                     nxt_nitems(nxt_router_app_processes_conf),
                                     &apcf);
                if (ret != NXT_OK) {
                    nxt_alert(task, "application processes map error");
                    goto app_fail;
                }

            } else {
                apcf.max_processes = apcf.processes;
                apcf.spare_processes = apcf.processes;
            }

            if (apcf.targets_value != NULL) {
                n = nxt_conf_object_members_count(apcf.targets_value);

                targets = nxt_mp_get(app_mp, sizeof(nxt_str_t) * n);
                if (nxt_slow_path(targets == NULL)) {
                    goto app_fail;
                }

                next_target = 0;

                for (i = 0; i < n; i++) {
                    (void) nxt_conf_next_object_member(apcf.targets_value,
                                                       &target, &next_target);

                    s = nxt_str_dup(app_mp, &targets[i], &target);
                    if (nxt_slow_path(s == NULL)) {
                        goto app_fail;
                    }
                }

            } else {
                targets = NULL;
                n = 0;
            }

            nxt_debug(task, "application type: %V", &apcf.type);
            nxt_debug(task, "application processes: %D", apcf.processes);
            nxt_debug(task, "application request timeout: %M", apcf.timeout);

            lang = nxt_app_lang_module(task->thread->runtime, &apcf.type);

            if (lang == NULL) {
                nxt_alert(task, "unknown application type: \"%V\"", &apcf.type);
                goto app_fail;
            }

            nxt_debug(task, "application language module: \"%s\"", lang->file);

            ret = nxt_thread_mutex_create(&app->mutex);
            if (ret != NXT_OK) {
                goto app_fail;
            }

            nxt_queue_init(&app->ports);
            nxt_queue_init(&app->spare_ports);
            nxt_queue_init(&app->idle_ports);
            nxt_queue_init(&app->ack_waiting_req);
            app->requeue_pending = 0;
            nxt_queue_init(&app->requeue_req);

            app->name.length = name.length;
            nxt_memcpy(app->name.start, name.start, name.length);

            app->type = lang->type;
            app->max_processes = apcf.max_processes;
            app->spare_processes = apcf.spare_processes;
            app->threads = nxt_max(apcf.threads, 1);
            app->max_pending_processes = apcf.spare_processes
                                         ? apcf.spare_processes : 1;
            app->timeout = apcf.timeout;
            app->start_timeout = apcf.start_timeout;
            app->idle_timeout = nxt_min(apcf.idle_timeout,
                                        NXT_ROUTER_IDLE_TIMEOUT_MAX);

            app->targets = targets;
            app->targets_count = n;

            engine = task->thread->engine;

            app->engine = engine;

            app->adjust_idle_work.handler = nxt_router_adjust_idle_timer;
            app->adjust_idle_work.task = &engine->task;
            app->adjust_idle_work.obj = app;

            ret = nxt_router_apps_hash_add(rtcf, app);
            if (nxt_slow_path(ret != NXT_OK)) {
                nxt_thread_mutex_destroy(&app->mutex);
                goto app_fail;
            }

            nxt_thread_mutex_create(&app->outgoing.mutex);

            /*
             * From here on the application is complete enough for
             * nxt_router_free_app(): nxt_router_conf_error() releases
             * everything on tmcf->apps with nxt_router_app_unlink(), which
             * closes the shared port and frees the joint and the pool.
             */

            nxt_router_app_use(task, app, 1);

            app->joint = app_joint;

            app_joint->use_count = 1;
            app_joint->app = app;

            app_joint->idle_timer.bias = NXT_TIMER_DEFAULT_BIAS;
            app_joint->idle_timer.work_queue = &engine->fast_work_queue;
            app_joint->idle_timer.handler = nxt_router_app_idle_timeout;
            app_joint->idle_timer.task = &engine->task;
            app_joint->idle_timer.log = app_joint->idle_timer.task->log;

            app_joint->free_app_work.handler = nxt_router_free_app;
            app_joint->free_app_work.task = &engine->task;
            app_joint->free_app_work.obj = app_joint;

            nxt_queue_insert_tail(&tmcf->apps, &app->link);

            port = nxt_port_new(task, NXT_SHARED_PORT_ID, nxt_pid,
                                NXT_PROCESS_APP);
            if (nxt_slow_path(port == NULL)) {
                goto fail;
            }

            ret = nxt_port_socket_init(task, port, 0);
            if (nxt_slow_path(ret != NXT_OK)) {
                nxt_port_use(task, port, -1);
                goto fail;
            }

            ret = nxt_router_app_queue_init(task, port);
            if (nxt_slow_path(ret != NXT_OK)) {
                nxt_port_write_close(port);
                nxt_port_read_close(port);
                nxt_port_use(task, port, -1);
                goto fail;
            }

            nxt_port_write_enable(task, port);
            port->app = app;

            app->shared_port = port;
        }
    }

    conf = nxt_conf_get_path(root, &routes_path);
    if (nxt_fast_path(conf != NULL)) {
        routes = nxt_http_routes_create(task, tmcf, conf);
        if (nxt_slow_path(routes == NULL)) {
            return NXT_ERROR;
        }

        rtcf->routes = routes;
    }

    ret = nxt_upstreams_create(task, tmcf, root);
    if (nxt_slow_path(ret != NXT_OK)) {
        return ret;
    }

    http = nxt_conf_get_path(root, &http_path);
#if 0
    if (http == NULL) {
        nxt_alert(task, "no \"http\" block");
        return NXT_ERROR;
    }
#endif

    websocket = nxt_conf_get_path(root, &websocket_path);

    /*
     * Compression is configured once for the whole router, not per listener.
     * The return is deliberately not checked: a "compression" block that
     * this cannot build leaves compression off rather than rejecting the
     * configuration.  The control API refuses a block with no "compressors";
     * a stored configuration from an earlier version can still have one, and
     * nxt_conf_vldt_compression_object() keeps it with a warning.
     */
    comp = nxt_conf_get_path(root, &compression_path);
    if (comp != NULL) {
        (void) nxt_http_comp_compression_init(task, rtcf, comp);
    }

    listeners = nxt_conf_get_path(root, &listeners_path);

    if (listeners != NULL) {
        next = 0;

        for ( ;; ) {
            listener = nxt_conf_next_object_member(listeners, &name, &next);
            if (listener == NULL) {
                break;
            }

            nxt_memzero(&lscf, sizeof(lscf));

            lscf.backlog = -1;

            ret = nxt_conf_map_object(mp, listener, nxt_router_listener_conf,
                                      nxt_nitems(nxt_router_listener_conf),
                                      &lscf);
            if (ret != NXT_OK) {
                nxt_alert(task, "listener map error");
                goto fail;
            }

            nxt_debug(task, "application: %V", &lscf.application);

            skcf = nxt_router_socket_conf(task, tmcf, &name, lscf.backlog);
            if (skcf == NULL) {
                goto fail;
            }

            // STUB, default values if http block is not defined.
            skcf->header_buffer_size = 2048;
            skcf->large_header_buffer_size = 8192;
            skcf->large_header_buffers = 4;
            skcf->discard_unsafe_fields = 1;
            skcf->body_buffer_size = 16 * 1024;
            skcf->max_body_size = 8 * 1024 * 1024;
            skcf->proxy_header_buffer_size = 64 * 1024;
            skcf->proxy_buffer_size = 4096;
            skcf->proxy_buffers = 256;
            skcf->idle_timeout = 30 * 1000;
            skcf->header_read_timeout = 30 * 1000;
            skcf->body_read_timeout = 30 * 1000;
            skcf->send_timeout = 30 * 1000;
            skcf->proxy_timeout = 60 * 1000;
            skcf->proxy_send_timeout = 30 * 1000;
            skcf->proxy_read_timeout = 30 * 1000;
            skcf->body_min_rate = 0;
            skcf->send_min_rate = 0;

            skcf->server_version = 1;
            skcf->chunked_transform = 0;

            skcf->websocket_conf.max_frame_size = 1024 * 1024;
            skcf->websocket_conf.read_timeout = 60 * 1000;
            skcf->websocket_conf.keepalive_interval = 30 * 1000;

            nxt_str_null(&skcf->body_temp_path);

            if (http != NULL) {

                ret = nxt_conf_map_object(mp, http, nxt_router_http_conf,
                                          nxt_nitems(nxt_router_http_conf),
                                          skcf);
                if (ret != NXT_OK) {
                    nxt_alert(task, "http map error");
                    goto fail;
                }

            }

            if (websocket != NULL) {
                ret = nxt_conf_map_object(mp, websocket,
                                          nxt_router_websocket_conf,
                                          nxt_nitems(nxt_router_websocket_conf),
                                          &skcf->websocket_conf);
                if (ret != NXT_OK) {
                    nxt_alert(task, "websocket map error");
                    goto fail;
                }
            }

            t = &skcf->body_temp_path;

            if (t->length == 0) {
                t->start = (u_char *) task->thread->runtime->tmp;
                t->length = nxt_strlen(t->start);
            }

            conf = nxt_conf_get_path(listener, &forwarded_path);

            if (conf != NULL) {
                skcf->forwarded = nxt_router_conf_forward(task, mp, conf);
                if (nxt_slow_path(skcf->forwarded == NULL)) {
                    return NXT_ERROR;
                }
            }

            conf = nxt_conf_get_path(listener, &client_ip_path);

            if (conf != NULL) {
                skcf->client_ip = nxt_router_conf_forward(task, mp, conf);
                if (nxt_slow_path(skcf->client_ip == NULL)) {
                    return NXT_ERROR;
                }
            }

#if (NXT_TLS)
            certificate = nxt_conf_get_path(listener, &certificate_path);

            if (certificate != NULL) {
                tls_init = nxt_mp_get(tmcf->mem_pool, sizeof(nxt_tls_init_t));
                if (nxt_slow_path(tls_init == NULL)) {
                    return NXT_ERROR;
                }

                tls_init->cache_size = 0;
                tls_init->timeout = 300;

                value = nxt_conf_get_path(listener, &conf_cache_path);
                if (value != NULL) {
                    tls_init->cache_size = nxt_conf_get_number(value);
                }

                value = nxt_conf_get_path(listener, &conf_timeout_path);
                if (value != NULL) {
                    tls_init->timeout = nxt_conf_get_number(value);
                }

                tls_init->conf_cmds = nxt_conf_get_path(listener,
                                                        &conf_commands_path);

                tls_init->tickets_conf = nxt_conf_get_path(listener,
                                                           &conf_tickets);

                n = nxt_conf_array_elements_count_or_1(certificate);

                for (i = 0; i < n; i++) {
                    value = nxt_conf_get_array_element_or_itself(certificate,
                                                                 i);
                    nxt_assert(value != NULL);

                    ret = nxt_router_conf_tls_insert(tmcf, value, skcf,
                                                     tls_init, i == 0);
                    if (nxt_slow_path(ret != NXT_OK)) {
                        goto fail;
                    }
                }
            }
#endif

            skcf->listen->handler = nxt_http_conn_init;
            skcf->router_conf = rtcf;
            skcf->router_conf->count++;

            if (lscf.pass.length != 0) {
                skcf->action = nxt_http_action_create(task, tmcf, &lscf.pass);

            /* COMPATIBILITY: listener application. */
            } else if (lscf.application.length > 0) {
                skcf->action = nxt_http_pass_application(task, rtcf,
                                                         &lscf.application);

            } else {
                nxt_alert(task, "listener \"%V\": \"pass\" or "
                          "\"application\" is required", &name);
                goto fail;
            }

            if (nxt_slow_path(skcf->action == NULL)) {
                goto fail;
            }
        }
    }

    ret = nxt_http_routes_resolve(task, tmcf);
    if (nxt_slow_path(ret != NXT_OK)) {
        goto fail;
    }

    value = nxt_conf_get_path(root, &access_log_path);

    if (value != NULL) {
        ret = nxt_router_access_log_create(task, rtcf, value);
        if (nxt_slow_path(ret != NXT_OK)) {
            goto fail;
        }
    }

#if (NXT_HAVE_NJS)
    js_module = nxt_conf_get_path(root, &js_module_path);

    if (js_module != NULL) {
        if (nxt_conf_type(js_module) == NXT_CONF_ARRAY) {
            n = nxt_conf_array_elements_count(js_module);

            for (i = 0; i < n; i++) {
                value = nxt_conf_get_array_element(js_module, i);

                ret = nxt_router_js_module_insert(tmcf, value);
                if (nxt_slow_path(ret != NXT_OK)) {
                    goto fail;
                }
            }

        } else {
            /* NXT_CONF_STRING */

            ret = nxt_router_js_module_insert(tmcf, js_module);
            if (nxt_slow_path(ret != NXT_OK)) {
                goto fail;
            }
        }
    }

#endif

#if (NXT_HAVE_OTEL)
    otel = nxt_conf_get_path(root, &telemetry_path);

    if (otel) {
        otel_endpoint = nxt_conf_get_path(root, &telemetry_endpoint_path);
        otel_batching = nxt_conf_get_path(root, &telemetry_batch_path);
        otel_sampling = nxt_conf_get_path(root, &telemetry_sample_path);
        otel_proto    = nxt_conf_get_path(root, &telemetry_proto_path);

        nxt_conf_get_string(otel_endpoint, &telemetry_endpoint);
        nxt_conf_get_string(otel_proto, &telemetry_proto);

        telemetry_batching = otel_batching
            ? nxt_conf_get_number(otel_batching)
            : NXT_OTEL_BATCH_DEFAULT;

        telemetry_sample_fraction = otel_sampling
            ? nxt_conf_get_number(otel_sampling)
            : NXT_OTEL_SAMPLING_DEFAULT;

        /*
         * Rebuild the exporter only when the telemetry settings actually
         * differ.  nxt_otel_rs_is_init() is required as well so that a
         * previous init that failed inside the Rust side (an exporter that
         * could not be built) is retried rather than remembered as applied.
         */
        if (!nxt_router_otel_conf_unchanged(&telemetry_endpoint,
                                            &telemetry_proto,
                                            telemetry_sample_fraction,
                                            telemetry_batching)
            || !nxt_otel_rs_is_init())
        {
            nxt_otel_rs_init(&nxt_otel_log_callback, &telemetry_endpoint,
                             &telemetry_proto, telemetry_sample_fraction,
                             telemetry_batching);

            nxt_router_otel_conf_remember(&telemetry_endpoint, &telemetry_proto,
                                          telemetry_sample_fraction,
                                          telemetry_batching);
        }

    } else if (nxt_otel_applied_conf.configured || nxt_otel_rs_is_init()) {
        nxt_otel_rs_uninit();

        nxt_free(nxt_otel_applied_conf.endpoint.start);
        nxt_free(nxt_otel_applied_conf.protocol.start);
        nxt_memzero(&nxt_otel_applied_conf, sizeof(nxt_otel_applied_conf));
    }
#endif

    nxt_queue_add(&deleting_sockets, &router->sockets);
    nxt_queue_init(&router->sockets);

    return NXT_OK;

app_fail:

    /* The application is not on tmcf->apps yet. */

    if (app_joint != NULL) {
        nxt_free(app_joint);
    }

    nxt_mp_destroy(app_mp);

fail:

    /*
     * The applications on tmcf->apps are released by nxt_router_conf_error(),
     * which the caller runs next.
     */

    return NXT_ERROR;
}


#if (NXT_TLS)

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

#endif


#if (NXT_HAVE_NJS)

static void
nxt_router_js_module_rpc_handler(nxt_task_t *task, nxt_port_recv_msg_t *msg,
    void *data)
{
    nxt_int_t               ret;
    nxt_str_t               text;
    nxt_router_conf_t       *rtcf;
    nxt_router_temp_conf_t  *tmcf;
    nxt_router_js_module_t  *js_module;

    nxt_debug(task, "auto module rpc handler");

    js_module = data;
    tmcf = js_module->temp_conf;

    if (msg == NULL || msg->port_msg.type == _NXT_PORT_MSG_RPC_ERROR) {
        goto fail;
    }

    rtcf = tmcf->router_conf;

    ret = nxt_script_file_read(msg->fd[0], &text);

    nxt_fd_close(msg->fd[0]);
    msg->fd[0] = -1;

    if (nxt_slow_path(ret == NXT_ERROR)) {
        goto fail;
    }

    if (text.length > 0) {
        ret = nxt_js_add_module(rtcf->tstr_state->jcf, &js_module->name, &text);

        nxt_free(text.start);

        if (nxt_slow_path(ret == NXT_ERROR)) {
            goto fail;
        }
    }

    nxt_work_queue_add(&task->thread->engine->fast_work_queue,
                       nxt_router_conf_apply, task, tmcf, NULL);
    return;

fail:

    nxt_router_conf_error(task, tmcf);
}


static nxt_int_t
nxt_router_js_module_insert(nxt_router_temp_conf_t *tmcf,
    nxt_conf_value_t *value)
{
    nxt_router_js_module_t  *js_module;

    js_module = nxt_mp_get(tmcf->mem_pool, sizeof(nxt_router_js_module_t));
    if (nxt_slow_path(js_module == NULL)) {
        return NXT_ERROR;
    }

    js_module->temp_conf = tmcf;
    nxt_conf_get_string(value, &js_module->name);

    nxt_queue_insert_tail(&tmcf->js_modules, &js_module->link);

    return NXT_OK;
}

#endif


static nxt_int_t
nxt_router_conf_process_static(nxt_task_t *task, nxt_router_conf_t *rtcf,
    nxt_conf_value_t *conf)
{
    uint32_t          next, i;
    nxt_mp_t          *mp;
    nxt_str_t         *type, exten, str, *s;
    nxt_int_t         ret;
    nxt_uint_t        exts;
    nxt_conf_value_t  *mtypes_conf, *ext_conf, *value;

    static const nxt_str_t  mtypes_path = nxt_string("/mime_types");

    mp = rtcf->mem_pool;

    ret = nxt_http_static_mtypes_init(mp, &rtcf->mtypes_hash);
    if (nxt_slow_path(ret != NXT_OK)) {
        return NXT_ERROR;
    }

    if (conf == NULL) {
        return NXT_OK;
    }

    mtypes_conf = nxt_conf_get_path(conf, &mtypes_path);

    if (mtypes_conf != NULL) {
        next = 0;

        for ( ;; ) {
            ext_conf = nxt_conf_next_object_member(mtypes_conf, &str, &next);

            if (ext_conf == NULL) {
                break;
            }

            type = nxt_str_dup(mp, NULL, &str);
            if (nxt_slow_path(type == NULL)) {
                return NXT_ERROR;
            }

            if (nxt_conf_type(ext_conf) == NXT_CONF_STRING) {
                s = nxt_conf_get_string_dup(ext_conf, mp, &exten);
                if (nxt_slow_path(s == NULL)) {
                    return NXT_ERROR;
                }

                ret = nxt_http_static_mtypes_hash_add(mp, &rtcf->mtypes_hash,
                                                      &exten, type);
                if (nxt_slow_path(ret != NXT_OK)) {
                    return NXT_ERROR;
                }

                continue;
            }

            exts = nxt_conf_array_elements_count(ext_conf);

            for (i = 0; i < exts; i++) {
                value = nxt_conf_get_array_element(ext_conf, i);

                s = nxt_conf_get_string_dup(value, mp, &exten);
                if (nxt_slow_path(s == NULL)) {
                    return NXT_ERROR;
                }

                ret = nxt_http_static_mtypes_hash_add(mp, &rtcf->mtypes_hash,
                                                      &exten, type);
                if (nxt_slow_path(ret != NXT_OK)) {
                    return NXT_ERROR;
                }
            }
        }
    }

    return NXT_OK;
}


static nxt_http_forward_t *
nxt_router_conf_forward(nxt_task_t *task, nxt_mp_t *mp, nxt_conf_value_t *conf)
{
    nxt_int_t                   ret;
    nxt_conf_value_t            *header_conf, *client_ip_conf, *protocol_conf;
    nxt_conf_value_t            *source_conf, *recursive_conf;
    nxt_http_forward_t          *forward;
    nxt_http_route_addr_rule_t  *source;

    static const nxt_str_t  header_path = nxt_string("/header");
    static const nxt_str_t  client_ip_path = nxt_string("/client_ip");
    static const nxt_str_t  protocol_path = nxt_string("/protocol");
    static const nxt_str_t  source_path = nxt_string("/source");
    static const nxt_str_t  recursive_path = nxt_string("/recursive");

    header_conf = nxt_conf_get_path(conf, &header_path);

    if (header_conf != NULL) {
        client_ip_conf = nxt_conf_get_path(conf, &header_path);
        protocol_conf = NULL;

    } else {
        client_ip_conf = nxt_conf_get_path(conf, &client_ip_path);
        protocol_conf = nxt_conf_get_path(conf, &protocol_path);
    }

    source_conf = nxt_conf_get_path(conf, &source_path);
    recursive_conf = nxt_conf_get_path(conf, &recursive_path);

    if (source_conf == NULL
        || (protocol_conf == NULL && client_ip_conf == NULL))
    {
        return NULL;
    }

    forward = nxt_mp_zget(mp, sizeof(nxt_http_forward_t));
    if (nxt_slow_path(forward == NULL)) {
        return NULL;
    }

    source = nxt_http_route_addr_rule_create(task, mp, source_conf);
    if (nxt_slow_path(source == NULL)) {
        return NULL;
    }

    forward->source = source;

    if (recursive_conf != NULL) {
        forward->recursive = nxt_conf_get_boolean(recursive_conf);
    }

    if (client_ip_conf != NULL) {
        ret = nxt_router_conf_forward_header(mp, client_ip_conf,
                                             &forward->client_ip);
        if (nxt_slow_path(ret != NXT_OK)) {
            return NULL;
        }
    }

    if (protocol_conf != NULL) {
        ret = nxt_router_conf_forward_header(mp, protocol_conf,
                                             &forward->protocol);
        if (nxt_slow_path(ret != NXT_OK)) {
            return NULL;
        }
    }

    return forward;
}


static nxt_int_t
nxt_router_conf_forward_header(nxt_mp_t *mp, nxt_conf_value_t *conf,
    nxt_http_forward_header_t *fh)
{
    char      c;
    size_t    i;
    uint32_t  hash;

    fh->header = nxt_conf_get_string_dup(conf, mp, NULL);
    if (nxt_slow_path(fh->header == NULL)) {
        return NXT_ERROR;
    }

    hash = NXT_HTTP_FIELD_HASH_INIT;

    for (i = 0; i < fh->header->length; i++) {
        c = fh->header->start[i];
        hash = nxt_http_field_hash_char(hash, nxt_lowcase(c));
    }

    hash = nxt_http_field_hash_end(hash) & 0xFFFF;

    fh->header_hash = hash;

    return NXT_OK;
}


static nxt_app_t *
nxt_router_app_find(nxt_queue_t *queue, nxt_str_t *name)
{
    nxt_app_t  *app;

    nxt_queue_each(app, queue, nxt_app_t, link) {

        if (nxt_strstr_eq(name, &app->name)) {
            return app;
        }

    } nxt_queue_loop;

    return NULL;
}


static nxt_int_t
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


static nxt_int_t
nxt_router_port_queue_init(nxt_task_t *task, nxt_port_t *port)
{
    void       *mem;
    nxt_int_t  fd;

    fd = nxt_shm_open(task, sizeof(nxt_port_queue_t));
    if (nxt_slow_path(fd == -1)) {
        return NXT_ERROR;
    }

    mem = nxt_mem_mmap(NULL, sizeof(nxt_port_queue_t),
                       PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (nxt_slow_path(mem == MAP_FAILED)) {
        nxt_fd_close(fd);

        return NXT_ERROR;
    }

    nxt_port_queue_init(mem);

    port->queue_fd = fd;
    port->queue = mem;

    return NXT_OK;
}


nxt_int_t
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


static const nxt_lvlhsh_proto_t  nxt_router_apps_hash_proto  nxt_aligned(64) = {
    NXT_LVLHSH_DEFAULT,
    nxt_router_apps_hash_test,
    nxt_mp_lvlhsh_alloc,
    nxt_mp_lvlhsh_free,
};


static nxt_int_t
nxt_router_apps_hash_test(nxt_lvlhsh_query_t *lhq, void *data)
{
    nxt_app_t  *app;

    app = data;

    return nxt_strstr_eq(&lhq->key, &app->name) ? NXT_OK : NXT_DECLINED;
}


static nxt_int_t
nxt_router_apps_hash_add(nxt_router_conf_t *rtcf, nxt_app_t *app)
{
    nxt_lvlhsh_query_t  lhq;

    lhq.key_hash = nxt_djb_hash(app->name.start, app->name.length);
    lhq.replace = 0;
    lhq.key = app->name;
    lhq.value = app;
    lhq.proto = &nxt_router_apps_hash_proto;
    lhq.pool = rtcf->mem_pool;

    switch (nxt_lvlhsh_insert(&rtcf->apps_hash, &lhq)) {

    case NXT_OK:
        return NXT_OK;

    case NXT_DECLINED:
        nxt_thread_log_alert("router app hash adding failed: "
                             "\"%V\" is already in hash", &lhq.key);
        nxt_fallthrough;
    default:
        return NXT_ERROR;
    }
}


static nxt_app_t *
nxt_router_apps_hash_get(nxt_router_conf_t *rtcf, nxt_str_t *name)
{
    nxt_lvlhsh_query_t  lhq;

    lhq.key_hash = nxt_djb_hash(name->start, name->length);
    lhq.key = *name;
    lhq.proto = &nxt_router_apps_hash_proto;

    if (nxt_lvlhsh_find(&rtcf->apps_hash, &lhq) != NXT_OK) {
        return NULL;
    }

    return lhq.value;
}


static void
nxt_router_apps_hash_use(nxt_task_t *task, nxt_router_conf_t *rtcf, int i)
{
    nxt_app_t          *app;
    nxt_lvlhsh_each_t  lhe;

    nxt_lvlhsh_each_init(&lhe, &nxt_router_apps_hash_proto);

    for ( ;; ) {
        app = nxt_lvlhsh_each(&rtcf->apps_hash, &lhe);

        if (app == NULL) {
            break;
        }

        nxt_router_app_use(task, app, i);
    }
}


nxt_int_t
nxt_router_application_init(nxt_router_conf_t *rtcf, nxt_mp_t *mp,
    nxt_str_t *name, nxt_str_t *target, nxt_http_action_t *action)
{
    nxt_app_t            *app;
    nxt_uint_t           i;
    nxt_http_app_conf_t  *conf;

    app = nxt_router_apps_hash_get(rtcf, name);
    if (app == NULL) {
        return NXT_DECLINED;
    }

    /*
     * Look the target up before anything is allocated or set, so a target
     * that the application does not have leaves the action as it was.
     */

    i = 0;

    if (target != NULL && target->length != 0) {
        while (i < app->targets_count
               && !nxt_strstr_eq(target, &app->targets[i]))
        {
            i++;
        }

        if (i == app->targets_count) {
            return NXT_DECLINED;
        }
    }

    /*
     * The pool lives as long as the action: the configuration pool for a
     * constant "pass", the request pool for a "pass" with variables.  The
     * configuration pool belongs to the thread that loads the configuration,
     * so a request thread must not allocate from it.
     */

    conf = nxt_mp_get(mp, sizeof(nxt_http_app_conf_t));
    if (nxt_slow_path(conf == NULL)) {
        return NXT_ERROR;
    }

    conf->app = app;
    conf->target = i;

    action->handler = nxt_http_application_handler;
    action->u.conf = conf;

    return NXT_OK;
}


static nxt_socket_conf_t *
nxt_router_socket_conf(nxt_task_t *task, nxt_router_temp_conf_t *tmcf,
    nxt_str_t *name, int backlog)
{
    size_t               size;
    nxt_int_t            ret;
    nxt_bool_t           wildcard;
    nxt_sockaddr_t       *sa;
    nxt_socket_conf_t    *skcf;
    nxt_listen_socket_t  *ls;

    sa = nxt_sockaddr_parse(tmcf->mem_pool, name);
    if (nxt_slow_path(sa == NULL)) {
        nxt_alert(task, "invalid listener \"%V\"", name);
        return NULL;
    }

    sa->type = SOCK_STREAM;

    nxt_debug(task, "router listener: \"%*s\"",
              (size_t) sa->length, nxt_sockaddr_start(sa));

    skcf = nxt_mp_zget(tmcf->router_conf->mem_pool, sizeof(nxt_socket_conf_t));
    if (nxt_slow_path(skcf == NULL)) {
        return NULL;
    }

    size = nxt_sockaddr_size(sa);

    ret = nxt_router_listen_socket_find(tmcf, skcf, sa);

    if (ret != NXT_OK) {

        ls = nxt_zalloc(sizeof(nxt_listen_socket_t) + size);
        if (nxt_slow_path(ls == NULL)) {
            return NULL;
        }

        skcf->listen = ls;

        ls->sockaddr = nxt_pointer_to(ls, sizeof(nxt_listen_socket_t));
        nxt_memcpy(ls->sockaddr, sa, size);

        nxt_listen_socket_remote_size(ls);

        ls->socket = -1;
        ls->backlog = backlog > -1 ? backlog : NXT_LISTEN_BACKLOG;
        ls->flags = NXT_NONBLOCK;
        ls->read_after_accept = 1;
    }

    switch (sa->u.sockaddr.sa_family) {
#if (NXT_HAVE_UNIX_DOMAIN)
    case AF_UNIX:
        wildcard = 0;
        break;
#endif
#if (NXT_INET6)
    case AF_INET6:
        wildcard = IN6_IS_ADDR_UNSPECIFIED(&sa->u.sockaddr_in6.sin6_addr);
        break;
#endif
    case AF_INET:
    default:
        wildcard = (sa->u.sockaddr_in.sin_addr.s_addr == INADDR_ANY);
        break;
    }

    if (!wildcard) {
        skcf->sockaddr = nxt_mp_zget(tmcf->router_conf->mem_pool, size);
        if (nxt_slow_path(skcf->sockaddr == NULL)) {
            return NULL;
        }

        nxt_memcpy(skcf->sockaddr, sa, size);
    }

    return skcf;
}


static nxt_int_t
nxt_router_listen_socket_find(nxt_router_temp_conf_t *tmcf,
    nxt_socket_conf_t *nskcf, nxt_sockaddr_t *sa)
{
    nxt_router_t       *router;
    nxt_queue_link_t   *qlk;
    nxt_socket_conf_t  *skcf;

    router = tmcf->router_conf->router;

    for (qlk = nxt_queue_first(&router->sockets);
         qlk != nxt_queue_tail(&router->sockets);
         qlk = nxt_queue_next(qlk))
    {
        skcf = nxt_queue_link_data(qlk, nxt_socket_conf_t, link);

        if (nxt_sockaddr_cmp(skcf->listen->sockaddr, sa)) {
            nskcf->listen = skcf->listen;

            nxt_queue_remove(qlk);
            nxt_queue_insert_tail(&keeping_sockets, qlk);

            nxt_queue_insert_tail(&updating_sockets, &nskcf->link);

            return NXT_OK;
        }
    }

    nxt_queue_insert_tail(&pending_sockets, &nskcf->link);

    return NXT_DECLINED;
}


static void
nxt_router_listen_socket_rpc_create(nxt_task_t *task,
    nxt_router_temp_conf_t *tmcf, nxt_socket_conf_t *skcf)
{
    size_t            size;
    uint32_t          stream;
    nxt_int_t         ret;
    nxt_buf_t         *b;
    nxt_port_t        *main_port, *router_port;
    nxt_runtime_t     *rt;
    nxt_socket_rpc_t  *rpc;

    rpc = nxt_mp_alloc(tmcf->mem_pool, sizeof(nxt_socket_rpc_t));
    if (rpc == NULL) {
        goto fail;
    }

    rpc->socket_conf = skcf;
    rpc->temp_conf = tmcf;

    size = nxt_sockaddr_size(skcf->listen->sockaddr);

    b = nxt_buf_mem_alloc(tmcf->mem_pool, size, 0);
    if (b == NULL) {
        goto fail;
    }

    b->completion_handler = nxt_buf_dummy_completion;

    b->mem.free = nxt_cpymem(b->mem.free, skcf->listen->sockaddr, size);

    rt = task->thread->runtime;
    main_port = rt->port_by_type[NXT_PROCESS_MAIN];
    router_port = rt->port_by_type[NXT_PROCESS_ROUTER];

    stream = nxt_port_rpc_register_handler(task, router_port,
                                           nxt_router_listen_socket_ready,
                                           nxt_router_listen_socket_error,
                                           main_port->pid, rpc);
    if (nxt_slow_path(stream == 0)) {
        goto fail;
    }

    ret = nxt_port_socket_write(task, main_port, NXT_PORT_MSG_SOCKET, -1,
                                stream, router_port->id, b);

    if (nxt_slow_path(ret != NXT_OK)) {
        nxt_port_rpc_cancel(task, router_port, stream);
        goto fail;
    }

    return;

fail:

    nxt_router_conf_error(task, tmcf);
}


static void
nxt_router_listen_socket_ready(nxt_task_t *task, nxt_port_recv_msg_t *msg,
    void *data)
{
    nxt_int_t         ret;
    nxt_socket_t      s;
    nxt_socket_rpc_t  *rpc;

    rpc = data;

    s = msg->fd[0];

    /* The listener owns the descriptor now. */
    msg->fd[0] = -1;

    ret = nxt_socket_nonblocking(task, s);
    if (nxt_slow_path(ret != NXT_OK)) {
        goto fail;
    }

    nxt_socket_defer_accept(task, s, rpc->socket_conf->listen->sockaddr);

    ret = nxt_listen_socket(task, s, rpc->socket_conf->listen->backlog);
    if (nxt_slow_path(ret != NXT_OK)) {
        goto fail;
    }

    rpc->socket_conf->listen->socket = s;

    nxt_work_queue_add(&task->thread->engine->fast_work_queue,
                       nxt_router_conf_apply, task, rpc->temp_conf, NULL);

    return;

fail:

    nxt_socket_close(task, s);
    nxt_router_listen_socket_unlink(task, rpc->socket_conf->listen->sockaddr);

    nxt_router_conf_error(task, rpc->temp_conf);
}


static void
nxt_router_listen_socket_error(nxt_task_t *task, nxt_port_recv_msg_t *msg,
    void *data)
{
    nxt_socket_rpc_t        *rpc;
    nxt_router_temp_conf_t  *tmcf;

    rpc = data;
    tmcf = rpc->temp_conf;

#if 0
    u_char                  *p;
    size_t                  size;
    uint8_t                 error;
    nxt_buf_t               *in, *out;
    nxt_sockaddr_t          *sa;

    static nxt_str_t  socket_errors[] = {
        nxt_string("ListenerSystem"),
        nxt_string("ListenerNoIPv6"),
        nxt_string("ListenerPort"),
        nxt_string("ListenerInUse"),
        nxt_string("ListenerNoAddress"),
        nxt_string("ListenerNoAccess"),
        nxt_string("ListenerPath"),
    };

    sa = rpc->socket_conf->listen->sockaddr;

    in = nxt_buf_chk_make_plain(tmcf->mem_pool, msg->buf, msg->size);

    if (nxt_slow_path(in == NULL)) {
        return;
    }

    p = in->mem.pos;

    error = *p++;

    size = nxt_length("listen socket error: ")
           + nxt_length("{listener: \"\", code:\"\", message: \"\"}")
           + sa->length + socket_errors[error].length + (in->mem.free - p);

    out = nxt_buf_mem_alloc(tmcf->mem_pool, size, 0);
    if (nxt_slow_path(out == NULL)) {
        return;
    }

    out->mem.free = nxt_sprintf(out->mem.free, out->mem.end,
                        "listen socket error: "
                        "{listener: \"%*s\", code:\"%V\", message: \"%*s\"}",
                        (size_t) sa->length, nxt_sockaddr_start(sa),
                        &socket_errors[error], in->mem.free - p, p);

    nxt_debug(task, "%*s", out->mem.free - out->mem.pos, out->mem.pos);
#endif

    nxt_router_listen_socket_lost(task, msg, rpc->socket_conf->listen->sockaddr);

    nxt_router_conf_error(task, tmcf);
}


#if (NXT_TLS)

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

#endif


static nxt_int_t
nxt_router_engines_create(nxt_task_t *task, nxt_router_t *router,
    nxt_router_temp_conf_t *tmcf, const nxt_event_interface_t *interface)
{
    nxt_int_t                 ret;
    nxt_uint_t                n, threads;
    nxt_queue_link_t          *qlk;
    nxt_router_engine_conf_t  *recf;

    threads = tmcf->router_conf->threads;

    tmcf->engines = nxt_array_create(tmcf->mem_pool, threads,
                                     sizeof(nxt_router_engine_conf_t));
    if (nxt_slow_path(tmcf->engines == NULL)) {
        return NXT_ERROR;
    }

    n = 0;

    for (qlk = nxt_queue_first(&router->engines);
         qlk != nxt_queue_tail(&router->engines);
         qlk = nxt_queue_next(qlk))
    {
        recf = nxt_array_zero_add(tmcf->engines);
        if (nxt_slow_path(recf == NULL)) {
            return NXT_ERROR;
        }

        recf->engine = nxt_queue_link_data(qlk, nxt_event_engine_t, link0);

        if (n < threads) {
            recf->action = NXT_ROUTER_ENGINE_KEEP;
            ret = nxt_router_engine_conf_update(tmcf, recf);

        } else {
            recf->action = NXT_ROUTER_ENGINE_DELETE;
            ret = nxt_router_engine_conf_delete(tmcf, recf);
        }

        if (nxt_slow_path(ret != NXT_OK)) {
            return ret;
        }

        n++;
    }

    tmcf->new_threads = n;

    while (n < threads) {
        recf = nxt_array_zero_add(tmcf->engines);
        if (nxt_slow_path(recf == NULL)) {
            return NXT_ERROR;
        }

        recf->action = NXT_ROUTER_ENGINE_ADD;

        recf->engine = nxt_event_engine_create(task, interface, NULL, 0, 0);
        if (nxt_slow_path(recf->engine == NULL)) {
            return NXT_ERROR;
        }

        ret = nxt_router_engine_conf_create(tmcf, recf);
        if (nxt_slow_path(ret != NXT_OK)) {
            return ret;
        }

        n++;
    }

    return NXT_OK;
}


static nxt_int_t
nxt_router_engine_conf_create(nxt_router_temp_conf_t *tmcf,
    nxt_router_engine_conf_t *recf)
{
    nxt_int_t  ret;

    ret = nxt_router_engine_joints_create(tmcf, recf, &creating_sockets,
                                          nxt_router_listen_socket_create);
    if (nxt_slow_path(ret != NXT_OK)) {
        return ret;
    }

    ret = nxt_router_engine_joints_create(tmcf, recf, &updating_sockets,
                                          nxt_router_listen_socket_create);
    if (nxt_slow_path(ret != NXT_OK)) {
        return ret;
    }

    return ret;
}


static nxt_int_t
nxt_router_engine_conf_update(nxt_router_temp_conf_t *tmcf,
    nxt_router_engine_conf_t *recf)
{
    nxt_int_t  ret;

    ret = nxt_router_engine_joints_create(tmcf, recf, &creating_sockets,
                                          nxt_router_listen_socket_create);
    if (nxt_slow_path(ret != NXT_OK)) {
        return ret;
    }

    ret = nxt_router_engine_joints_create(tmcf, recf, &updating_sockets,
                                          nxt_router_listen_socket_update);
    if (nxt_slow_path(ret != NXT_OK)) {
        return ret;
    }

    ret = nxt_router_engine_joints_delete(tmcf, recf, &deleting_sockets);
    if (nxt_slow_path(ret != NXT_OK)) {
        return ret;
    }

    return ret;
}


static nxt_int_t
nxt_router_engine_conf_delete(nxt_router_temp_conf_t *tmcf,
    nxt_router_engine_conf_t *recf)
{
    nxt_int_t  ret;

    ret = nxt_router_engine_quit(tmcf, recf);
    if (nxt_slow_path(ret != NXT_OK)) {
        return ret;
    }

    ret = nxt_router_engine_joints_delete(tmcf, recf, &updating_sockets);
    if (nxt_slow_path(ret != NXT_OK)) {
        return ret;
    }

    return nxt_router_engine_joints_delete(tmcf, recf, &deleting_sockets);
}


static nxt_int_t
nxt_router_engine_joints_create(nxt_router_temp_conf_t *tmcf,
    nxt_router_engine_conf_t *recf, nxt_queue_t *sockets,
    nxt_work_handler_t handler)
{
    nxt_int_t                ret;
    nxt_joint_job_t          *job;
    nxt_queue_link_t         *qlk;
    nxt_socket_conf_t        *skcf;
    nxt_socket_conf_joint_t  *joint;

    for (qlk = nxt_queue_first(sockets);
         qlk != nxt_queue_tail(sockets);
         qlk = nxt_queue_next(qlk))
    {
        job = nxt_mp_get(tmcf->mem_pool, sizeof(nxt_joint_job_t));
        if (nxt_slow_path(job == NULL)) {
            return NXT_ERROR;
        }

        job->work.next = recf->jobs;
        recf->jobs = &job->work;

        job->task = tmcf->engine->task;
        job->work.handler = handler;
        job->work.task = &job->task;
        job->work.obj = job;
        job->tmcf = tmcf;

        tmcf->count++;

        joint = nxt_mp_alloc(tmcf->router_conf->mem_pool,
                             sizeof(nxt_socket_conf_joint_t));
        if (nxt_slow_path(joint == NULL)) {
            return NXT_ERROR;
        }

        job->work.data = joint;

        ret = nxt_upstreams_joint_create(tmcf, &joint->upstreams);
        if (nxt_slow_path(ret != NXT_OK)) {
            return ret;
        }

        joint->count = 1;
        joint->stale = 0;

        skcf = nxt_queue_link_data(qlk, nxt_socket_conf_t, link);
        skcf->count++;
        joint->socket_conf = skcf;

        joint->engine = recf->engine;
    }

    return NXT_OK;
}


static nxt_int_t
nxt_router_engine_quit(nxt_router_temp_conf_t *tmcf,
    nxt_router_engine_conf_t *recf)
{
    nxt_joint_job_t  *job;

    job = nxt_mp_get(tmcf->mem_pool, sizeof(nxt_joint_job_t));
    if (nxt_slow_path(job == NULL)) {
        return NXT_ERROR;
    }

    job->work.next = recf->jobs;
    recf->jobs = &job->work;

    job->task = tmcf->engine->task;
    job->work.handler = nxt_router_worker_thread_quit;
    job->work.task = &job->task;
    job->work.obj = job;
    job->work.data = NULL;
    job->tmcf = tmcf;

    /*
     * The job outlives this call on the target engine's locked queue, so hold
     * the pool it lives in, as the joints create/delete jobs do.
     */
    tmcf->count++;

    return NXT_OK;
}


static nxt_int_t
nxt_router_engine_joints_delete(nxt_router_temp_conf_t *tmcf,
    nxt_router_engine_conf_t *recf, nxt_queue_t *sockets)
{
    nxt_joint_job_t   *job;
    nxt_queue_link_t  *qlk;

    for (qlk = nxt_queue_first(sockets);
         qlk != nxt_queue_tail(sockets);
         qlk = nxt_queue_next(qlk))
    {
        job = nxt_mp_get(tmcf->mem_pool, sizeof(nxt_joint_job_t));
        if (nxt_slow_path(job == NULL)) {
            return NXT_ERROR;
        }

        job->work.next = recf->jobs;
        recf->jobs = &job->work;

        job->task = tmcf->engine->task;
        job->work.handler = nxt_router_listen_socket_delete;
        job->work.task = &job->task;
        job->work.obj = job;
        job->work.data = nxt_queue_link_data(qlk, nxt_socket_conf_t, link);
        job->tmcf = tmcf;

        tmcf->count++;
    }

    return NXT_OK;
}


static nxt_int_t
nxt_router_threads_create(nxt_task_t *task, nxt_runtime_t *rt,
    nxt_router_temp_conf_t *tmcf)
{
    nxt_int_t                 ret;
    nxt_uint_t                i, threads;
    nxt_router_engine_conf_t  *recf;

    recf = tmcf->engines->elts;
    threads = tmcf->router_conf->threads;

    for (i = tmcf->new_threads; i < threads; i++) {
        ret = nxt_router_thread_create(task, rt, recf[i].engine);
        if (nxt_slow_path(ret != NXT_OK)) {
            goto fail;
        }
    }

    return NXT_OK;

fail:

    /*
     * The threads started so far run engines that nothing will use: their
     * joint jobs are posted only on success.  Stop them; each one frees its
     * engine on the way out (nxt_router_thread_exit_handler()).  The engines
     * from i on have no thread and are freed by nxt_router_engines_abort().
     */

    while (i > tmcf->new_threads) {
        i--;

        nxt_router_engine_thread_abort(task, recf[i].engine);
        recf[i].engine = NULL;
    }

    return ret;
}


/*
 * Frees the engines nxt_router_engines_create() made for a configuration
 * that failed.  Before this every failed apply that asked for more
 * "listen_threads" kept the new engines with their epoll and eventfd
 * descriptors, so a few such requests used up the router's descriptors.
 */

static void
nxt_router_engines_abort(nxt_task_t *task, nxt_router_temp_conf_t *tmcf)
{
    nxt_uint_t                i;
    nxt_router_engine_conf_t  *recf;

    if (tmcf->engines == NULL) {
        return;
    }

    recf = tmcf->engines->elts;

    for (i = 0; i < tmcf->engines->nelts; i++) {

        if (recf[i].action == NXT_ROUTER_ENGINE_ADD
            && recf[i].engine != NULL)
        {
            nxt_event_engine_free(recf[i].engine);
            recf[i].engine = NULL;
        }
    }
}


static void
nxt_router_engine_thread_abort(nxt_task_t *task, nxt_event_engine_t *engine)
{
    nxt_work_t  *work;

    work = nxt_zalloc(sizeof(nxt_work_t));
    if (nxt_slow_path(work == NULL)) {
        nxt_alert(task, "cannot stop the thread of an unused engine");
        return;
    }

    work->handler = nxt_router_engine_thread_abort_handler;
    work->task = &engine->task;
    work->obj = work;

    nxt_event_engine_post(engine, work);
}


static void
nxt_router_engine_thread_abort_handler(nxt_task_t *task, void *obj,
    void *data)
{
    nxt_event_engine_t  *engine;

    nxt_debug(task, "router unused engine thread exit");

    nxt_free(obj);

    engine = task->thread->engine;

    engine->shutdown = 1;

    nxt_router_worker_thread_exit(&engine->task);
}


static nxt_int_t
nxt_router_thread_create(nxt_task_t *task, nxt_runtime_t *rt,
    nxt_event_engine_t *engine)
{
    nxt_int_t            ret;
    nxt_port_t           *port;
    nxt_thread_link_t    *link;
    nxt_thread_handle_t  handle;

    link = nxt_zalloc(sizeof(nxt_thread_link_t));

    if (nxt_slow_path(link == NULL)) {
        return NXT_ERROR;
    }

    /*
     * The port of the engine goes into rt->ports here, on the main thread,
     * before the engine thread exists.  The engine sends requests to
     * applications with this port as the reply port, and libunit asks the
     * main thread for it with GET_PORT (nxt_router_get_port_handler()).  If
     * the engine thread published the port itself, it would post the work to
     * the main thread and start to accept connections at once.  A GET_PORT
     * read in the same poll as that post is handled first, finds no port and
     * gets no reply, and the request then waits for ever.
     */
    port = nxt_router_engine_port_create(task, rt);
    if (nxt_slow_path(port == NULL)) {
        nxt_free(link);
        return NXT_ERROR;
    }

    /*
     * The main thread can post to the port before the engine thread starts,
     * see nxt_router_remove_pid_handler().  The work waits in the queue of
     * the engine.  nxt_port_enable() sets the same engine again.
     */
    port->engine = engine;
    engine->port = port;

    link->start = nxt_router_thread_start;
    link->engine = engine;
    link->work.handler = nxt_router_thread_exit_handler;
    link->work.task = task;
    link->work.data = link;

    nxt_queue_insert_tail(&rt->engines, &engine->link);

    ret = nxt_thread_create(&handle, link);

    if (nxt_slow_path(ret != NXT_OK)) {
        nxt_queue_remove(&engine->link);

        engine->port = NULL;

        /* No engine thread runs, so the last release must happen here. */
        port->engine = NULL;

        nxt_port_close(task, port);

        /* This drops the hash reference. */
        nxt_runtime_port_remove(task, port);

        /* This drops the reference from nxt_port_new(). */
        nxt_port_use(task, port, -1);
    }

    return ret;
}


/*
 * Creates the port of a new engine and adds it to rt->ports.  The reference
 * from nxt_port_new() belongs to the engine.  The hash takes one more.
 * nxt_runtime_port_remove() drops the hash reference, and an explicit
 * nxt_port_use(-1) drops the engine reference.
 */

static nxt_port_t *
nxt_router_engine_port_create(nxt_task_t *task, nxt_runtime_t *rt)
{
    nxt_int_t   ret;
    nxt_port_t  *port;

    port = nxt_port_new(task, nxt_port_get_next_id(), nxt_pid,
                        NXT_PROCESS_ROUTER);
    if (nxt_slow_path(port == NULL)) {
        return NULL;
    }

    ret = nxt_port_socket_init(task, port, 0);
    if (nxt_slow_path(ret != NXT_OK)) {
        nxt_port_use(task, port, -1);
        return NULL;
    }

    ret = nxt_router_port_queue_init(task, port);
    if (nxt_slow_path(ret != NXT_OK)) {
        nxt_port_close(task, port);
        nxt_port_use(task, port, -1);
        return NULL;
    }

    ret = nxt_port_hash_add(&rt->ports, port);
    if (nxt_slow_path(ret != NXT_OK)) {
        nxt_port_close(task, port);
        nxt_port_use(task, port, -1);
        return NULL;
    }

    nxt_port_use(task, port, 1);

    return port;
}


#if (NXT_TESTS)

/* For src/test/nxt_router_engine_port_test.c. */

nxt_int_t
nxt_router_test_thread_create(nxt_task_t *task, nxt_runtime_t *rt,
    nxt_event_engine_t *engine)
{
    return nxt_router_thread_create(task, rt, engine);
}

#endif


static void
nxt_router_apps_sort(nxt_task_t *task, nxt_router_t *router,
    nxt_router_temp_conf_t *tmcf)
{
    nxt_app_t  *app;

    nxt_queue_each(app, &router->apps, nxt_app_t, link) {

        nxt_router_app_unlink(task, app);

    } nxt_queue_loop;

    nxt_queue_add(&router->apps, &tmcf->previous);
    nxt_queue_add(&router->apps, &tmcf->apps);
}


static void
nxt_router_engines_post(nxt_router_t *router, nxt_router_temp_conf_t *tmcf)
{
    nxt_uint_t                n;
    nxt_event_engine_t        *engine;
    nxt_router_engine_conf_t  *recf;

    recf = tmcf->engines->elts;

    for (n = tmcf->engines->nelts; n != 0; n--) {
        engine = recf->engine;

        switch (recf->action) {

        case NXT_ROUTER_ENGINE_KEEP:
            break;

        case NXT_ROUTER_ENGINE_ADD:
            nxt_queue_insert_tail(&router->engines, &engine->link0);
            break;

        case NXT_ROUTER_ENGINE_DELETE:
            nxt_queue_remove(&engine->link0);
            break;
        }

        nxt_router_engine_post(engine, recf->jobs);

        recf++;
    }
}


static void
nxt_router_engine_post(nxt_event_engine_t *engine, nxt_work_t *jobs)
{
    nxt_work_t  *work, *next;

    for (work = jobs; work != NULL; work = next) {
        next = work->next;
        work->next = NULL;

        nxt_event_engine_post(engine, work);
    }
}


static nxt_port_handlers_t  nxt_router_app_port_handlers = {
    .rpc_error       = nxt_port_rpc_handler,
    .mmap            = nxt_port_mmap_handler,
    .data            = nxt_port_rpc_handler,
    .oosm            = nxt_router_oosm_handler,
    .req_headers_ack = nxt_port_rpc_handler,
};


static void
nxt_router_thread_start(void *data)
{
    nxt_port_t          *port;
    nxt_task_t          *task;
    nxt_thread_t        *thread;
    nxt_thread_link_t   *link;
    nxt_event_engine_t  *engine;

    link = data;
    engine = link->engine;
    task = &engine->task;

    thread = nxt_thread();

    nxt_event_engine_thread_adopt(engine);

    /* STUB */
    thread->runtime = engine->task.thread->runtime;

    engine->task.thread = thread;
    engine->task.log = thread->log;
    thread->engine = engine;
    thread->task = &engine->task;

    engine->mem_pool = nxt_mp_create(4096, 128, 1024, 64);
    if (nxt_slow_path(engine->mem_pool == NULL)) {
        return;
    }

    /*
     * The main thread created the port and added it to rt->ports in
     * nxt_router_thread_create().  This thread reads it from now on.
     */
    port = engine->port;

    nxt_mp_thread_adopt(port->mem_pool);

    port->socket.task = task;

    nxt_port_enable(task, port, &nxt_router_app_port_handlers);

    nxt_event_engine_start(engine);
}


static void
nxt_router_listen_socket_create(nxt_task_t *task, void *obj, void *data)
{
    nxt_joint_job_t          *job;
    nxt_socket_conf_t        *skcf;
    nxt_listen_event_t       *lev;
    nxt_listen_socket_t      *ls;
    nxt_thread_spinlock_t    *lock;
    nxt_socket_conf_joint_t  *joint;

    job = obj;
    joint = data;

    nxt_queue_insert_tail(&task->thread->engine->joints, &joint->link);

    skcf = joint->socket_conf;
    ls = skcf->listen;

    /*
     * This engine holds one reference on the listen socket, also when the
     * listen event cannot be allocated below.  The last engine that
     * releases its reference closes the socket, see
     * nxt_router_listen_socket_release().
     */
    lock = &skcf->router_conf->router->lock;

    nxt_thread_spin_lock(lock);
    ls->count++;
    nxt_thread_spin_unlock(lock);

    lev = nxt_listen_event(task, ls);
    if (nxt_slow_path(lev == NULL)) {
        /*
         * Only the lev allocation itself can fail here: a missing spare
         * conn keeps the listener and is retried by its own timer
         * (nxt_listen_event()).  Acknowledge the job so the configuration
         * request completes instead of waiting forever.  The joint and
         * the listen socket reference stay: releasing the joint here could
         * drop the last reference to the configuration that is being
         * applied.  A later update or delete of this listener releases
         * both, see nxt_router_listen_socket_release_stale().  The release
         * is deferred, not skipped: until that job, the stale joint keeps
         * this configuration (its memory pool and TLS contexts) and the
         * listen socket, so the address stays bound.
         */
        nxt_alert(task, "engine %p: listen socket %d: no memory for the "
                  "listen event, no connections will be accepted on it",
                  task->thread->engine, ls->socket);

        joint->stale = 1;

        nxt_router_conf_wait_post(job);
        return;
    }

    lev->socket.data = joint;

    nxt_router_conf_wait_post(job);
}


nxt_inline nxt_listen_event_t *
nxt_router_listen_event(nxt_queue_t *listen_connections,
    nxt_socket_conf_t *skcf)
{
    nxt_socket_t        fd;
    nxt_queue_link_t    *qlk;
    nxt_listen_event_t  *lev;

    fd = skcf->listen->socket;

    for (qlk = nxt_queue_first(listen_connections);
         qlk != nxt_queue_tail(listen_connections);
         qlk = nxt_queue_next(qlk))
    {
        lev = nxt_queue_link_data(qlk, nxt_listen_event_t, link);

        if (fd == lev->socket.fd) {
            return lev;
        }
    }

    return NULL;
}


static void
nxt_router_listen_socket_update(nxt_task_t *task, void *obj, void *data)
{
    nxt_joint_job_t          *job;
    nxt_event_engine_t       *engine;
    nxt_listen_event_t       *lev;
    nxt_socket_conf_joint_t  *joint, *old;

    job = obj;
    joint = data;

    engine = task->thread->engine;

    nxt_queue_insert_tail(&engine->joints, &joint->link);

    lev = nxt_router_listen_event(&engine->listen_connections,
                                  joint->socket_conf);

    if (nxt_slow_path(lev == NULL)) {
        /*
         * The previous configuration could not allocate the listen event
         * on this engine (nxt_router_listen_socket_create()), so there is
         * nothing to update: create it now instead.  The create path
         * links the joint itself, so unlink it again first.
         */
        nxt_queue_remove(&joint->link);

        nxt_router_listen_socket_create(task, obj, data);

        /*
         * The job is posted: its task and data can be freed now, so the
         * engine task is used below.  An update keeps the listen socket,
         * so the stale joint of the failed create has the same one.  The
         * create above took a new reference on it, so this release does
         * not close it.
         */
        nxt_router_listen_socket_release_stale(&engine->task, engine,
                                               joint->socket_conf->listen,
                                               joint);
        return;
    }

    old = lev->socket.data;
    lev->socket.data = joint;
    lev->listen = joint->socket_conf->listen;

    nxt_router_conf_wait_post(job);

    /*
     * The task is allocated from configuration temporary
     * memory pool so it can be freed after engine post operation.
     */

    nxt_router_conf_release(&engine->task, old);
}


static void
nxt_router_listen_socket_delete(nxt_task_t *task, void *obj, void *data)
{
    nxt_socket_conf_t        *skcf;
    nxt_listen_event_t       *lev;
    nxt_event_engine_t       *engine;
    nxt_socket_conf_joint_t  *joint;

    skcf = data;

    engine = task->thread->engine;

    lev = nxt_router_listen_event(&engine->listen_connections, skcf);

    if (nxt_slow_path(lev == NULL)) {
        /*
         * The listen event was never allocated on this engine
         * (nxt_router_listen_socket_create()), so there is no listener to
         * close.  Release the stale joint and its listen socket reference
         * first: if this was the last reference, the socket is closed, and
         * the acknowledgement then means that the port is free, as after
         * nxt_router_listen_socket_close_finish().  The listen socket is
         * matched, not skcf: when an engine is removed
         * (nxt_router_engine_conf_delete()), skcf is the socket conf of
         * the new configuration, and the stale joint has the old one.
         */
        nxt_router_listen_socket_release_stale(&engine->task, engine,
                                               skcf->listen, NULL);

        nxt_router_conf_wait_post(obj);

        if (engine->shutdown && nxt_queue_is_empty(&engine->joints)) {
            nxt_router_worker_thread_exit(&engine->task);
        }

        return;
    }

    nxt_fd_event_delete(engine, &lev->socket);

    nxt_debug(task, "engine %p: listen socket delete: %d", engine,
              lev->socket.fd);

    joint = lev->socket.data;
    joint->close_job = obj;

    lev->timer.handler = nxt_router_listen_socket_close;
    lev->timer.work_queue = &engine->fast_work_queue;

    nxt_timer_add(engine, &lev->timer, 0);
}


/*
 * Releases the joints that a failed nxt_router_listen_socket_create() left
 * in engine->joints for the listen socket ls, and the listen socket
 * reference that each of them holds.  Such a joint has the stale flag.
 * Only the flag is trusted, not ls alone: a request can hold the joint of
 * a closed listener in engine->joints, and a new listen socket can have
 * the address of the freed one.  "keep" is the joint of the current job.
 * Each update or delete of ls releases its stale joints, so an engine has
 * at most one of them for ls when this runs; the loop does not depend on
 * that.  The order is the same as in nxt_router_listen_socket_close_finish():
 * first the listen socket, which the last reference closes, then the
 * joint.
 */

static void
nxt_router_listen_socket_release_stale(nxt_task_t *task,
    nxt_event_engine_t *engine, nxt_listen_socket_t *ls,
    nxt_socket_conf_joint_t *keep)
{
    nxt_queue_link_t         *qlk, *next;
    nxt_socket_conf_joint_t  *joint;

    for (qlk = nxt_queue_first(&engine->joints);
         qlk != nxt_queue_tail(&engine->joints);
         qlk = next)
    {
        next = nxt_queue_next(qlk);

        joint = nxt_queue_link_data(qlk, nxt_socket_conf_joint_t, link);

        if (joint == keep) {
            continue;
        }

        if (joint->stale && joint->socket_conf->listen == ls) {
            nxt_debug(task, "engine %p: release stale joint %p", engine,
                      joint);

            nxt_router_listen_socket_release(task, joint->socket_conf);
            nxt_router_conf_release(task, joint);
        }
    }
}


#if (NXT_TESTS)

/* For src/test/nxt_router_stale_joint_test.c. */

void
nxt_router_test_listen_socket_release_stale(nxt_task_t *task,
    nxt_event_engine_t *engine, nxt_listen_socket_t *ls,
    nxt_socket_conf_joint_t *keep)
{
    nxt_router_listen_socket_release_stale(task, engine, ls, keep);
}


/* The listen socket jobs, for src/test/nxt_router_stale_joint_test.c. */

void
nxt_router_test_listen_socket_create(nxt_task_t *task, nxt_joint_job_t *job,
    nxt_socket_conf_joint_t *joint)
{
    nxt_router_listen_socket_create(task, job, joint);
}


void
nxt_router_test_listen_socket_lost(nxt_task_t *task, nxt_port_recv_msg_t *msg,
    nxt_sockaddr_t *sa)
{
    nxt_router_listen_socket_lost(task, msg, sa);
}


void
nxt_router_test_listen_socket_update(nxt_task_t *task, nxt_joint_job_t *job,
    nxt_socket_conf_joint_t *joint)
{
    nxt_router_listen_socket_update(task, job, joint);
}

#endif


static void
nxt_router_worker_thread_quit(nxt_task_t *task, void *obj, void *data)
{
    nxt_joint_job_t     *job;
    nxt_event_engine_t  *engine;

    nxt_debug(task, "router worker thread quit");

    job = obj;

    engine = task->thread->engine;

    engine->shutdown = 1;

    /*
     * Give the reference nxt_router_engine_quit() took back.  The task this
     * handler was called with is allocated from the same pool as the job, so
     * the exit below has to continue on the engine's own task.
     */

    nxt_router_conf_wait_post(job);

    if (nxt_queue_is_empty(&engine->joints)) {
        nxt_router_worker_thread_exit(&engine->task);
    }
}


static void
nxt_router_worker_thread_exit(nxt_task_t *task)
{
    /*
     * Free per-thread caches whose storage lives in this thread and can only
     * be released while running on it, then leave the thread.  The pool
     * cluster cache is freed in nxt_thread_exit().  New worker-exit paths must
     * route through here so the cleanup is never forgotten.
     */
    nxt_http_static_buf_freelist_drain();

    nxt_thread_exit(task->thread);
}


/*
 * Two-phase close of a router listen event.
 *
 *   Accepting -> Draining: nxt_router_listen_socket_close() (phase 1)
 *                          disarms accept(2), marks lev->draining = 1.
 *                          If connections are in flight it also posts the
 *                          close_job back to the configuration thread, so
 *                          the control request does not wait for them.
 *   Draining  -> Closed:   nxt_router_listen_socket_close_finish() (phase 2)
 *                          runs once lev->count == 1 (no in-flight accepted
 *                          connections), releases the FD and then posts the
 *                          close_job if phase 1 did not already.
 *
 * The intermediate state lets in-flight TLS handshakes and accepted-but-
 * not-yet-handled connections complete cleanly instead of being RST when
 * the listener is reconfigured under load (mirrors the engine->shutdown
 * pattern in nxt_router_worker_thread_quit()).
 */

static void nxt_router_listen_socket_close_ready(nxt_task_t *task,
    nxt_socket_conf_joint_t *joint);
static void nxt_router_listen_socket_close_finish(nxt_task_t *task,
    nxt_listen_event_t *lev);


static void
nxt_router_listen_socket_close(nxt_task_t *task, void *obj, void *data)
{
    nxt_timer_t              *timer;
    nxt_listen_event_t       *lev;
    nxt_event_engine_t       *engine;
    nxt_socket_conf_joint_t  *joint;

    timer = obj;
    lev = nxt_timer_data(timer, nxt_listen_event_t, timer);

    engine = task->thread->engine;
    joint = lev->socket.data;

    nxt_debug(task, "engine %p: listen socket close: %d draining:%d count:%D",
              engine, lev->socket.fd, lev->draining, lev->count);

    /*
     * Phase 1: disarm accept(2).  nxt_router_listen_socket_delete() has
     * already called nxt_fd_event_delete() on epoll/kqueue, but be
     * defensive in case this entry point is reused or the event
     * backend's delete is a no-op for events that were never armed
     * (kqueue's behaviour differs from epoll's when an FD is closed
     * with pending kevents, see nxt_kqueue_close()).
     *
     * Scope note: this drains *already-accepted* connections only.
     * TCP connections completed by the kernel but still in the listen
     * queue waiting for a userspace accept(2) are not preserved --
     * they will be RST when the FD is released in phase 2 below.
     * Draining the kernel accept queue is future work (full
     * connection drain with timeout escalation).
     */
    if (!lev->draining) {
        lev->draining = 1;

        if (nxt_fd_event_is_active(lev->socket.read)) {
            nxt_fd_event_disable_read(engine, &lev->socket);
        }
    }

    /*
     * Phase 2 gating: wait for accepted connections to release their
     * refs.  lev->count == 1 means only the original listener ref
     * remains (see nxt_listen_event() and nxt_conn_accept()).
     *
     * When connections are still in flight the configuration is
     * acknowledged here, before the FD is released: the control request
     * must not wait for idle client timing.  The listening FD then stays
     * bound until the drain completes
     * (nxt_router_listen_socket_release() closes it on the last engine's
     * phase 2), so a configuration that re-adds the same address while
     * the old listener drains can fail with EADDRINUSE at bind time in
     * the main process -- a visible, retryable config error.  Closing
     * the FD in phase 1 instead requires reworking the ls->count
     * contract across engines and the nxt_process_quit() listen-queue
     * walk; that belongs to the full-drain follow-up.
     *
     * With nothing in flight there is no drain to wait for, so the reply
     * is deferred to nxt_router_listen_socket_close_finish() below,
     * which sends it after the descriptor is closed.  That keeps the
     * pre-drain contract -- a successful reconfiguration means the port
     * is free -- for every listener that has no accepted connection on
     * it.
     */
    if (lev->count > 1) {
        nxt_debug(task, "engine %p: listen socket %d drain pending, "
                  "in-flight: %D", engine, lev->socket.fd, lev->count - 1);

        nxt_router_listen_socket_close_ready(task, joint);

        return;
    }

    nxt_router_listen_socket_close_finish(task, lev);
}


static void
nxt_router_listen_socket_close_ready(nxt_task_t *task,
    nxt_socket_conf_joint_t *joint)
{
    nxt_joint_job_t  *job;

    job = joint->close_job;
    if (job == NULL) {
        return;
    }

    joint->close_job = NULL;

    /*
     * The only record of the acknowledgement on the thread that issues
     * it.  The configuration thread's "temp conf ... count" line is
     * written after a cross-thread post, so where it lands in the log is
     * a function of that thread's wake-up latency, not of where in the
     * close path the acknowledgement was issued -- it stays in the same
     * place whether this call is made before the descriptor is released
     * or after it.  This line does not: it is written by the closing
     * engine itself, between its own records, so the order of the close
     * and the acknowledgement is readable from the log.
     * test_listeners_close_before_reply asserts exactly that.
     */
    nxt_debug(task, "engine %p: listen socket close acknowledged",
              task->thread->engine);

    nxt_router_conf_wait_post(job);
}


static void
nxt_router_listen_socket_close_finish(nxt_task_t *task,
    nxt_listen_event_t *lev)
{
    nxt_socket_conf_joint_t  *joint;

    nxt_debug(task, "engine %p: listen socket close finish: %d",
              task->thread->engine, lev->socket.fd);

    nxt_queue_remove(&lev->link);

    joint = lev->socket.data;
    lev->socket.data = NULL;

    /* 'task' refers to lev->task and we cannot use after nxt_free() */
    task = &task->thread->engine->task;

    nxt_router_listen_socket_release(task, joint->socket_conf);

    /*
     * Acknowledge only now.  nxt_router_listen_socket_release() above
     * drops this engine's reference to the listen socket, and on the
     * last engine to reach phase 2 it performs the single
     * nxt_socket_close() of the descriptor.  The configuration is not
     * reported successful until every engine has acknowledged
     * (nxt_router_conf_ready()), so acknowledging after the release --
     * rather than before it, as this function used to -- puts the reply
     * strictly after the close for a listener with nothing in flight.
     *
     * A listener that did have connections to drain acknowledged early
     * in phase 1 and left joint->close_job NULL, so this is the no-op it
     * has always been on that path, and the still-bound descriptor
     * documented there remains its known limitation.
     *
     * The joint outlives the call: its listener reference is dropped by
     * nxt_router_listen_event_release() below, and
     * nxt_router_listen_socket_release() frees the nxt_listen_socket_t,
     * not the socket configuration the joint points at.
     */
    nxt_router_listen_socket_close_ready(task, joint);

    nxt_router_listen_event_release(task, lev, joint);
}


static void
nxt_router_listen_socket_release(nxt_task_t *task, nxt_socket_conf_t *skcf)
{
    nxt_listen_socket_t    *ls;
    nxt_thread_spinlock_t  *lock;

    ls = skcf->listen;
    lock = &skcf->router_conf->router->lock;

    nxt_thread_spin_lock(lock);

    nxt_debug(task, "engine %p: listen socket release: ls->count %D",
              task->thread->engine, ls->count);

    if (--ls->count != 0) {
        ls = NULL;
    }

    nxt_thread_spin_unlock(lock);

    if (ls == NULL) {
        return;
    }

    nxt_socket_close(task, ls->socket);

    nxt_router_listen_socket_unlink(task, ls->sockaddr);

    nxt_free(ls);
}


/*
 * An error without a message: the socket was made, but its descriptor did not
 * arrive, so its file is removed.  The reply port is 1 if main could not make
 * the socket and had no memory for the message.
 */

static void
nxt_router_listen_socket_lost(nxt_task_t *task, nxt_port_recv_msg_t *msg,
    nxt_sockaddr_t *sa)
{
    if (msg->size == 0 && msg->port_msg.reply_port == 0) {
        nxt_router_listen_socket_unlink(task, sa);
    }
}


/* Asks main to remove the file of a Unix domain listener. */

static void
nxt_router_listen_socket_unlink(nxt_task_t *task, nxt_sockaddr_t *sa)
{
#if (NXT_HAVE_UNIX_DOMAIN)
    size_t         size;
    nxt_buf_t      *b;
    nxt_port_t     *main_port;
    nxt_runtime_t  *rt;

    if (sa->u.sockaddr.sa_family != AF_UNIX
        || sa->u.sockaddr_un.sun_path[0] == '\0')
    {
        return;
    }

    size = nxt_sockaddr_size(sa);

    b = nxt_buf_mem_alloc(task->thread->engine->mem_pool, size, 0);
    if (b == NULL) {
        return;
    }

    b->mem.free = nxt_cpymem(b->mem.free, sa, size);

    rt = task->thread->runtime;
    main_port = rt->port_by_type[NXT_PROCESS_MAIN];

    if (nxt_slow_path(nxt_port_socket_write(task, main_port,
                                            NXT_PORT_MSG_SOCKET_UNLINK,
                                            -1, 0, 0, b) != NXT_OK))
    {
        /* Still ours: the port layer takes the buffer only on NXT_OK. */

        nxt_work_queue_add(&task->thread->engine->fast_work_queue,
                           b->completion_handler, task, b, b->parent);
    }
#endif
}


void
nxt_router_listen_event_release(nxt_task_t *task, nxt_listen_event_t *lev,
    nxt_socket_conf_joint_t *joint)
{
    nxt_event_engine_t  *engine;

    nxt_debug(task, "listen event count: %D draining:%d",
              lev->count, lev->draining);

    engine = task->thread->engine;

    if (--lev->count == 0) {
        if (lev->next != NULL) {
            nxt_sockaddr_cache_free(engine, lev->next);

            nxt_conn_free(task, lev->next);
        }

        nxt_free(lev);

    } else if (lev->draining && lev->count == 1) {
        /*
         * Phase 1 of the two-phase close marked this listener as
         * draining and deferred FD release because in-flight accepted
         * connections still held refs.  The last such ref has just
         * been dropped, so finalise the close now.  finish() drops
         * the listener's own ref (count: 1 -> 0) and frees lev via
         * the nxt_router_listen_event_release() call at its tail.
         */
        if (joint != NULL) {
            nxt_router_conf_release(task, joint);
            joint = NULL;
        }

        nxt_router_listen_socket_close_finish(task, lev);
    }

    if (joint != NULL) {
        nxt_router_conf_release(task, joint);
    }

    if (engine->shutdown && nxt_queue_is_empty(&engine->joints)) {
        nxt_router_worker_thread_exit(task);
    }
}


void
nxt_router_conf_release(nxt_task_t *task, nxt_socket_conf_joint_t *joint)
{
    nxt_socket_conf_t      *skcf;
    nxt_router_conf_t      *rtcf;
    nxt_thread_spinlock_t  *lock;

    nxt_debug(task, "conf joint %p count: %D", joint, joint->count);

    if (--joint->count != 0) {
        return;
    }

    nxt_queue_remove(&joint->link);

    /*
     * The joint content can not be safely used after the critical
     * section protected by the spinlock because its memory pool may
     * be already destroyed by another thread.
     */
    skcf = joint->socket_conf;
    rtcf = skcf->router_conf;
    lock = &rtcf->router->lock;

    nxt_thread_spin_lock(lock);

    nxt_debug(task, "conf skcf %p: %D, rtcf %p: %D", skcf, skcf->count,
              rtcf, rtcf->count);

    if (--skcf->count != 0) {
        nxt_thread_spin_unlock(lock);
        return;
    }

    nxt_queue_remove(&skcf->link);

    nxt_thread_spin_unlock(lock);

#if (NXT_TLS)
    /*
     * The TLS configuration is allocated from rtcf->mem_pool.  Free it
     * before the reference to rtcf is dropped: after that another thread
     * may destroy the pool.
     */
    if (skcf->tls != NULL) {
        task->thread->runtime->tls->server_free(task, skcf->tls);
    }
#endif

    nxt_thread_spin_lock(lock);

    if (--rtcf->count != 0) {
        rtcf = NULL;
    }

    nxt_thread_spin_unlock(lock);

    /* TODO remove engine->port */

    if (rtcf != NULL) {
        nxt_debug(task, "old router conf is destroyed");

        nxt_router_apps_hash_use(task, rtcf, -1);

        nxt_router_access_log_release(task, lock, rtcf->access_log);

        nxt_tstr_state_release(rtcf->tstr_state);

        nxt_mp_thread_adopt(rtcf->mem_pool);

        nxt_mp_destroy(rtcf->mem_pool);
    }
}


static void
nxt_router_thread_exit_handler(nxt_task_t *task, void *obj, void *data)
{
    nxt_port_t           *port;
    nxt_thread_link_t    *link;
    nxt_event_engine_t   *engine;
    nxt_thread_handle_t  handle;

    handle = (nxt_thread_handle_t) (uintptr_t) obj;
    link = data;

    nxt_thread_wait(handle);

    engine = link->engine;

    nxt_queue_remove(&engine->link);

    port = engine->port;

    // TODO notify all apps

    port->engine = task->thread->engine;
    nxt_mp_thread_adopt(port->mem_pool);

    /* Works posted while the thread was ending hold the port. */
    nxt_port_post_cancel(task, engine, nxt_router_remove_pid_read,
                         nxt_router_remove_pid_cancel);

    nxt_port_mark_unwatch(task, port);

    /*
     * The worker thread is gone, so nothing reads port->pair[0] any more:
     * close the socket pair and the queue memfd.  Without this every engine
     * removed by a listen_threads decrease leaks 3 descriptors (2 socketpair
     * + 1 memfd) for the router's lifetime.
     *
     * nxt_runtime_port_remove() drops the reference that
     * nxt_router_engine_port_create() took for rt->ports.  The explicit
     * drop after it is the engine reference from nxt_port_new().
     */
    nxt_port_close(task, port);
    nxt_runtime_port_remove(task, port);

    nxt_port_use(task, port, -1);

    nxt_mp_thread_adopt(engine->mem_pool);
    nxt_mp_destroy(engine->mem_pool);

    nxt_event_engine_free(engine);

    nxt_free(link);
}
