
/*
 * Copyright (C) Igor Sysoev
 * Copyright (C) Valentin V. Bartenev
 * Copyright (C) NGINX, Inc.
 */

#include <nxt_main.h>
#include <nxt_runtime.h>
#include <nxt_main_process.h>
#include <nxt_conf.h>
#include <nxt_status.h>
#include <nxt_cert.h>
#include <nxt_script.h>
#include <nxt_checked.h>


/* The first configuration is given up when this many routers died in it. */
#define NXT_CONTROLLER_ROUTER_DEATHS  3


typedef struct {
    nxt_conf_value_t  *root;
    nxt_mp_t          *pool;
} nxt_controller_conf_t;


typedef struct {
    nxt_http_request_parse_t  parser;
    size_t                    length;
    nxt_controller_conf_t     conf;
    nxt_conn_t                *conn;
    nxt_queue_link_t          link;
    nxt_bool_t                status_only;
} nxt_controller_request_t;


/*
 * The status socket checks no peer credentials, so whoever its permissions
 * admit can connect, and such a peer is not trusted with the configuration.
 * Its connections are bounded, so that it cannot hold enough of them to use
 * up the descriptors or the connections of the controller and lock root out
 * of the control socket: at most NXT_CONTROLLER_STATUS_CONNS are open at a
 * time, and the next one is closed as soon as it is accepted.  A status
 * connection has NXT_CONTROLLER_STATUS_TIMEOUT to send its request, and as
 * long again for each write of the response.
 */
#define NXT_CONTROLLER_STATUS_CONNS    16
#define NXT_CONTROLLER_STATUS_TIMEOUT  (5 * 1000)


#if (NXT_TLS)
typedef struct {
    nxt_str_t                 name;
    nxt_cert_info_t           *info;
    nxt_cert_info_t           *old;
    nxt_controller_request_t  *req;
} nxt_controller_cert_store_t;


typedef struct {
    nxt_str_t                 name;
    nxt_controller_request_t  *req;
} nxt_controller_cert_delete_t;
#endif


#if (NXT_HAVE_NJS)
typedef struct {
    nxt_str_t                 name;
    nxt_controller_request_t  *req;
} nxt_controller_script_store_t;


typedef struct {
    nxt_str_t                 name;
    nxt_controller_request_t  *req;
} nxt_controller_script_delete_t;
#endif


typedef struct {
    nxt_uint_t        status;
    nxt_conf_value_t  *conf;
    nxt_buf_t         *text;       /* A "text/plain" body, not "conf". */

    u_char            *title;
    nxt_str_t         detail;
    ssize_t           offset;
    nxt_uint_t        line;
    nxt_uint_t        column;
    nxt_str_t         pointer;     /* RFC 6901 path to validation error. */
    nxt_str_t         suggestion;  /* "Did you mean" member name. */
} nxt_controller_response_t;


static nxt_int_t nxt_controller_prefork(nxt_task_t *task,
    nxt_process_t *process, nxt_mp_t *mp);
static nxt_int_t nxt_controller_file_read(nxt_task_t *task, const char *name,
    nxt_str_t *str, nxt_mp_t *mp);
static nxt_int_t nxt_controller_start(nxt_task_t *task,
    nxt_process_data_t *data);
static nxt_int_t nxt_controller_config_file_start(nxt_task_t *task,
    nxt_str_t *json);
static void nxt_controller_process_new_port_handler(nxt_task_t *task,
    nxt_port_recv_msg_t *msg);
static void nxt_controller_send_current_conf(nxt_task_t *task);
static void nxt_controller_router_ready_handler(nxt_task_t *task,
    nxt_port_recv_msg_t *msg);
static void nxt_controller_remove_pid_handler(nxt_task_t *task,
    nxt_port_recv_msg_t *msg);
static void nxt_controller_conf_release(void);
static nxt_int_t nxt_controller_conf_default(void);
static void nxt_controller_conf_init_handler(nxt_task_t *task,
    nxt_port_recv_msg_t *msg, void *data);
static void nxt_controller_flush_requests(nxt_task_t *task);
static nxt_int_t nxt_controller_conf_send(nxt_task_t *task,
    nxt_conf_value_t *conf, nxt_port_rpc_handler_t handler, void *data);

static nxt_bool_t nxt_controller_sockaddr_is_local(nxt_sockaddr_t *sa);
static void nxt_controller_listen(nxt_task_t *task);
static void nxt_controller_conn_init(nxt_task_t *task, void *obj, void *data);
static void nxt_controller_conn_read(nxt_task_t *task, void *obj, void *data);
static nxt_msec_t nxt_controller_conn_timeout_value(nxt_conn_t *c,
    uintptr_t data);
static void nxt_controller_conn_read_error(nxt_task_t *task, void *obj,
    void *data);
static void nxt_controller_conn_read_timeout(nxt_task_t *task, void *obj,
    void *data);
static void nxt_controller_conn_body_read(nxt_task_t *task, void *obj,
    void *data);
static void nxt_controller_conn_write(nxt_task_t *task, void *obj, void *data);
static void nxt_controller_conn_write_error(nxt_task_t *task, void *obj,
    void *data);
static void nxt_controller_conn_write_timeout(nxt_task_t *task, void *obj,
    void *data);
static void nxt_controller_conn_close(nxt_task_t *task, void *obj, void *data);
static void nxt_controller_conn_free(nxt_task_t *task, void *obj, void *data);

static nxt_int_t nxt_controller_request_content_length(void *ctx,
    nxt_http_field_t *field, uintptr_t data);

static void nxt_controller_process_request(nxt_task_t *task,
    nxt_controller_request_t *req);
static void nxt_controller_process_config(nxt_task_t *task,
    nxt_controller_request_t *req, nxt_str_t *path);
static nxt_bool_t nxt_controller_store_in_flight(void);
static nxt_bool_t nxt_controller_check_postpone_request(nxt_task_t *task);
static void nxt_controller_process_status(nxt_task_t *task,
    nxt_controller_request_t *req);
static void nxt_controller_status_handler(nxt_task_t *task,
    nxt_port_recv_msg_t *msg, void *data);
static void nxt_controller_status_response(nxt_task_t *task,
    nxt_controller_request_t *req, nxt_str_t *path);
#if (NXT_TLS)
static void nxt_controller_process_cert(nxt_task_t *task,
    nxt_controller_request_t *req, nxt_str_t *path);
static void nxt_controller_cert_store_handler(nxt_task_t *task,
    nxt_port_recv_msg_t *msg, void *data);
static void nxt_controller_cert_delete_handler(nxt_task_t *task,
    nxt_port_recv_msg_t *msg, void *data);
static void nxt_controller_cert_apply(nxt_task_t *task,
    nxt_controller_cert_store_t *store);
static void nxt_controller_cert_apply_handler(nxt_task_t *task,
    nxt_port_recv_msg_t *msg, void *data);
static nxt_bool_t nxt_controller_cert_in_use(nxt_conf_value_t *conf,
    nxt_str_t *name);
static void nxt_controller_cert_cleanup(nxt_task_t *task, void *obj,
    void *data);
#endif
#if (NXT_HAVE_NJS)
static void nxt_controller_process_script(nxt_task_t *task,
    nxt_controller_request_t *req, nxt_str_t *path);
static void nxt_controller_process_script_save(nxt_task_t *task,
    nxt_port_recv_msg_t *msg, void *data);
static void nxt_controller_process_script_delete(nxt_task_t *task,
    nxt_port_recv_msg_t *msg, void *data);
static nxt_bool_t nxt_controller_script_in_use(nxt_conf_value_t *conf,
    nxt_str_t *name);
static void nxt_controller_script_cleanup(nxt_task_t *task, void *obj,
    void *data);
#endif
static void nxt_controller_process_control(nxt_task_t *task,
    nxt_controller_request_t *req, nxt_str_t *path);
static void nxt_controller_app_restart_handler(nxt_task_t *task,
    nxt_port_recv_msg_t *msg, void *data);
static void nxt_controller_conf_handler(nxt_task_t *task,
    nxt_port_recv_msg_t *msg, void *data);
static void nxt_controller_stored_refused(nxt_task_t *task);
static void nxt_controller_process_conf_store(nxt_task_t *task,
    nxt_port_recv_msg_t *msg, void *data);
static nxt_int_t nxt_controller_conf_store(nxt_task_t *task,
    nxt_conf_value_t *conf, nxt_controller_request_t *req);
static void nxt_controller_response(nxt_task_t *task,
    nxt_controller_request_t *req, nxt_controller_response_t *resp);
static u_char *nxt_controller_date(u_char *buf, nxt_realtime_t *now,
    struct tm *tm, size_t size, const char *format);


static nxt_http_field_proc_t  nxt_controller_request_fields[] = {
    { nxt_string("Content-Length"),
      &nxt_controller_request_content_length, 0 },
};

static nxt_lvlhsh_t            nxt_controller_fields_hash;

static nxt_uint_t              nxt_controller_listening;
static nxt_uint_t              nxt_controller_conf_rejected;
static nxt_uint_t              nxt_controller_router_ready;
/* conf.json holds a refused configuration that the next store replaces. */
static nxt_bool_t              nxt_controller_stored_lost;
static nxt_controller_conf_t   nxt_controller_conf;
/*
 * The configuration on the disk while it differs from the running one: while
 * main stores a new one, after a store that failed, and after a start that
 * could not apply it.  The next start loads it, so the files that it names
 * must stay.  Its pool is NULL otherwise.
 */
static nxt_controller_conf_t   nxt_controller_stored_conf;
static nxt_queue_t             nxt_controller_waiting_requests;
static nxt_bool_t              nxt_controller_waiting_init_conf;
/* Routers in a row that died while they applied their first configuration. */
static nxt_uint_t              nxt_controller_router_deaths;
/* The configuration is applied, and main still stores it. */
static nxt_bool_t              nxt_controller_conf_storing;
#if (NXT_TLS)
static nxt_bool_t              nxt_controller_cert_storing;
static nxt_bool_t              nxt_controller_cert_deleting;
/* A stored bundle that waits for the first configuration of a router. */
static nxt_controller_cert_store_t  *nxt_controller_cert_stored;
#endif
#if (NXT_HAVE_NJS)
static nxt_bool_t              nxt_controller_script_storing;
static nxt_bool_t              nxt_controller_script_deleting;
#endif
/* It is set only while nxt_controller_status_handler() runs. */
static nxt_status_report_t     *nxt_controller_status_report;
/* The open connections of the status socket. */
static nxt_uint_t              nxt_controller_status_conns;


static const nxt_event_conn_state_t  nxt_controller_conn_read_state;
static const nxt_event_conn_state_t  nxt_controller_conn_body_read_state;
static const nxt_event_conn_state_t  nxt_controller_conn_write_state;
static const nxt_event_conn_state_t  nxt_controller_conn_close_state;


static const nxt_port_handlers_t  nxt_controller_process_port_handlers = {
    .quit           = nxt_signal_quit_handler,
    .new_port       = nxt_controller_process_new_port_handler,
    .change_file    = nxt_port_change_log_file_handler,
    .mmap           = nxt_port_mmap_handler,
    .process_ready  = nxt_controller_router_ready_handler,
    .data           = nxt_port_data_handler,
    .remove_pid     = nxt_controller_remove_pid_handler,
    .rpc_ready      = nxt_port_rpc_handler,
    .rpc_error      = nxt_port_rpc_handler,
};


const nxt_process_init_t  nxt_controller_process = {
    .name           = "controller",
    .type           = NXT_PROCESS_CONTROLLER,
    .prefork        = nxt_controller_prefork,
    .restart        = 1,
    .setup          = nxt_process_core_setup,
    .start          = nxt_controller_start,
    .port_handlers  = &nxt_controller_process_port_handlers,
    .signals        = nxt_process_signals,
};


static nxt_int_t
nxt_controller_prefork(nxt_task_t *task, nxt_process_t *process, nxt_mp_t *mp)
{
    nxt_str_t              ver;
    nxt_int_t              ret, num;
    nxt_runtime_t          *rt;
    nxt_controller_init_t  ctrl_init;

    nxt_log(task, NXT_LOG_INFO, "controller started");

    rt = task->thread->runtime;

    nxt_memzero(&ctrl_init, sizeof(nxt_controller_init_t));

    /*
     * nxt_controller_config_load() has read the "--config" file; no state
     * is loaded, so a certificate or a JavaScript module it names does not
     * validate.
     */

    if (rt->config_file != NULL) {
        nxt_conf_ver = NXT_VERNUM;

        ctrl_init.conf = rt->config_text;
        process->data.controller = ctrl_init;

        return NXT_OK;
    }

    /*
     * Since configuration version has only been introduced in 1.26,
     * set the default version to 1.25.
    */
    nxt_conf_ver = 12500;

    nxt_controller_stored_lost = 0;

    ret = nxt_controller_file_read(task, rt->conf, &ctrl_init.conf, mp);
    if (nxt_slow_path(ret == NXT_ERROR)) {
        return NXT_ERROR;
    }

    if (ret == NXT_DONE) {
        nxt_controller_stored_refused(task);

    } else if (ret == NXT_OK) {
        ret = nxt_controller_file_read(task, rt->ver, &ver, mp);
        if (nxt_slow_path(ret == NXT_ERROR)) {
            return NXT_ERROR;
        }

        if (ret == NXT_OK) {
            /* unitd writes no line end, but an editor may add one. */
            num = nxt_int_parse(ver.start,
                                nxt_str_strip(ver.start,
                                              ver.start + ver.length));

            if (nxt_slow_path(num < 0)) {
                nxt_alert(task, "failed to restore previous configuration: "
                          "invalid version string \"%V\"", &ver);

                nxt_controller_stored_refused(task);

                nxt_str_null(&ctrl_init.conf);

            } else {
                nxt_conf_ver = num;
            }
        }
    }

#if (NXT_TLS)
    ctrl_init.certs = nxt_cert_store_load(task, mp);

    nxt_mp_cleanup(mp, nxt_controller_cert_cleanup, task, ctrl_init.certs, rt);
#endif

#if (NXT_HAVE_NJS)
    ctrl_init.scripts = nxt_script_store_load(task, mp);

    nxt_mp_cleanup(mp, nxt_controller_script_cleanup, task, ctrl_init.scripts,
                   rt);
#endif

    process->data.controller = ctrl_init;

    return NXT_OK;
}


static nxt_int_t
nxt_controller_file_read(nxt_task_t *task, const char *name, nxt_str_t *str,
    nxt_mp_t *mp)
{
    ssize_t          n;
    nxt_int_t        ret;
    nxt_file_t       file;
    nxt_file_info_t  fi;

    nxt_memzero(&file, sizeof(nxt_file_t));

    file.name = (nxt_file_name_t *) name;

    ret = nxt_file_open(task, &file, NXT_FILE_RDONLY, NXT_FILE_OPEN, 0);

    if (ret == NXT_OK) {
        ret = nxt_file_info(&file, &fi);
        if (nxt_slow_path(ret != NXT_OK)) {
            goto fail;
        }

        if (nxt_fast_path(nxt_is_file(&fi))) {
            str->length = nxt_file_size(&fi);
            str->start = nxt_mp_nget(mp, str->length);
            if (nxt_slow_path(str->start == NULL)) {
                goto fail;
            }

            n = nxt_file_read(&file, str->start, str->length, 0);
            if (nxt_slow_path(n != (ssize_t) str->length)) {
                goto fail;
            }

            nxt_file_close(task, &file);

            return NXT_OK;
        }

        nxt_file_close(task, &file);

        nxt_alert(task, "cannot read \"%s\": it is not a regular file", name);

    } else if (file.error != NXT_ENOENT) {
        nxt_alert(task, "cannot read \"%s\": open() failed %E", name,
                  file.error);

    } else {
        return NXT_DECLINED;
    }

    /* The file is there, but what it holds is not known. */
    return NXT_DONE;

fail:

    nxt_file_close(task, &file);

    return NXT_ERROR;
}


#if (NXT_TLS)

static void
nxt_controller_cert_cleanup(nxt_task_t *task, void *obj, void *data)
{
    pid_t          main_pid;
    nxt_array_t    *certs;
    nxt_runtime_t  *rt;

    certs = obj;
    rt = data;

    main_pid = rt->port_by_type[NXT_PROCESS_MAIN]->pid;

    if (nxt_pid == main_pid && certs != NULL) {
        nxt_cert_store_release(certs);
    }
}

#endif


static nxt_int_t
nxt_controller_start(nxt_task_t *task, nxt_process_data_t *data)
{
    nxt_mp_t               *mp;
    nxt_int_t              ret;
    nxt_str_t              *json;
    nxt_conf_value_t       *conf;
    nxt_conf_validation_t  vldt;
    nxt_controller_init_t  *init;

    ret = nxt_http_fields_hash(&nxt_controller_fields_hash,
                               nxt_controller_request_fields,
                               nxt_nitems(nxt_controller_request_fields));

    if (nxt_slow_path(ret != NXT_OK)) {
        return NXT_ERROR;
    }

    nxt_queue_init(&nxt_controller_waiting_requests);

    init = &data->controller;

#if (NXT_TLS)
    if (init->certs != NULL) {
        nxt_cert_info_init(task, init->certs);
        nxt_cert_store_release(init->certs);
    }
#endif

#if (NXT_HAVE_NJS)
    if (init->scripts != NULL) {
        nxt_script_info_init(task, init->scripts);
        nxt_script_store_release(init->scripts);
    }
#endif

    json = &init->conf;

    if (task->thread->runtime->config_file != NULL) {
        return nxt_controller_config_file_start(task, json);
    }

    if (json->start == NULL) {
        return NXT_OK;
    }

    mp = nxt_mp_create(1024, 128, 256, 32);
    if (nxt_slow_path(mp == NULL)) {
        return NXT_ERROR;
    }

    conf = nxt_conf_json_parse_str(mp, json);
    if (nxt_slow_path(conf == NULL)) {
        nxt_alert(task, "failed to restore previous configuration: "
                  "file is corrupted or not enough memory");

        nxt_controller_stored_refused(task);

        nxt_mp_destroy(mp);
        return NXT_OK;
    }

    nxt_memzero(&vldt, sizeof(nxt_conf_validation_t));

    vldt.pool = nxt_mp_create(1024, 128, 256, 32);
    if (nxt_slow_path(vldt.pool == NULL)) {
        nxt_mp_destroy(mp);
        return NXT_ERROR;
    }

    vldt.conf = conf;
    vldt.conf_pool = mp;
    vldt.ver = nxt_conf_ver;

    /* nxt_conf_vldt_size() keeps a stored negative size, with a warning. */
    vldt.restored = 1;

    /*
     * nxt_conf_vldt_app_shm() keeps a stored "shm" that is out of
     * range.
     */
    vldt.restored = 1;

    /*
     * A state file written before this check existed can hold bytes the
     * control API would now refuse.  Rejecting it here would drop the whole
     * configuration on the next restart -- the daemon would come back serving
     * nothing -- and repairing it would silently rewrite an operator's value,
     * which is how a working non-UTF-8 "share" path becomes a broken one.  So
     * it is loaded exactly as written and reported, once, with the pointer
     * that names it.  The API refuses to store any more of them.
     */

    if (nxt_conf_validate_encoding(&vldt) == NXT_DECLINED) {
        nxt_log(task, NXT_LOG_WARN, "the restored configuration holds a value "
                "at \"%V\" that the control API would now reject: %V  It is "
                "kept as written, and the configuration is running; correct it "
                "to be able to update the configuration.",
                &vldt.pointer, &vldt.error);

        nxt_memzero(&vldt.error, sizeof(nxt_str_t));
        nxt_memzero(&vldt.pointer, sizeof(nxt_str_t));
    }

    ret = nxt_conf_validate(&vldt);

    if (nxt_slow_path(ret != NXT_OK)) {

        if (ret == NXT_DECLINED) {
            nxt_alert(task, "the previous configuration is invalid: %V",
                      &vldt.error);

            nxt_controller_stored_refused(task);

            nxt_mp_destroy(vldt.pool);
            nxt_mp_destroy(mp);

            return NXT_OK;
        }

        /* ret == NXT_ERROR */

        return NXT_ERROR;
    }

    nxt_mp_destroy(vldt.pool);

    nxt_controller_conf.root = conf;
    nxt_controller_conf.pool = mp;

    return NXT_OK;
}


/*
 * Validates the "--config" file as the control API validates a PUT, with
 * none of the allowances made for a stored conf.json.  A file that does not
 * validate is not a reason to restart the controller, which would read the
 * same file: the controller exits with NXT_CONTROLLER_EXIT_CONFIG once the
 * router is ready, and main ends unitd.
 */

static nxt_int_t
nxt_controller_config_file_start(nxt_task_t *task, nxt_str_t *json)
{
    nxt_mp_t               *mp;
    nxt_int_t              ret;
    nxt_runtime_t          *rt;
    nxt_conf_value_t       *conf;
    nxt_conf_validation_t  vldt;

    rt = task->thread->runtime;

    mp = nxt_mp_create(1024, 128, 256, 32);
    if (nxt_slow_path(mp == NULL)) {
        return NXT_ERROR;
    }

    conf = nxt_conf_json_parse_str(mp, json);
    if (nxt_slow_path(conf == NULL)) {
        nxt_mp_destroy(mp);
        return NXT_ERROR;
    }

    nxt_memzero(&vldt, sizeof(nxt_conf_validation_t));

    vldt.pool = nxt_mp_create(1024, 128, 256, 32);
    if (nxt_slow_path(vldt.pool == NULL)) {
        nxt_mp_destroy(mp);
        return NXT_ERROR;
    }

    vldt.conf = conf;
    vldt.conf_pool = mp;
    vldt.ver = NXT_VERNUM;

    ret = nxt_conf_validate_encoding(&vldt);

    if (ret == NXT_OK) {
        ret = nxt_conf_validate(&vldt);
    }

    if (ret == NXT_OK) {
        nxt_mp_destroy(vldt.pool);

        nxt_controller_conf.root = conf;
        nxt_controller_conf.pool = mp;

        return NXT_OK;
    }

    if (ret == NXT_DECLINED) {
        /* vldt.pointer and vldt.error live in vldt.pool: log before freeing. */
        nxt_alert(task, "the configuration file \"%s\" is invalid at \"%V\": "
                  "%V", rt->config_file, &vldt.pointer, &vldt.error);

        nxt_mp_destroy(vldt.pool);
        nxt_mp_destroy(mp);

        nxt_controller_conf_rejected = 1;

        return NXT_OK;
    }

    nxt_mp_destroy(vldt.pool);
    nxt_mp_destroy(mp);

    return NXT_ERROR;
}


/*
 * Reads the "--config" file into rt->config_text and checks that it is JSON.
 * It runs before unitd becomes a daemon, so an unreadable file or a syntax
 * error ends even a daemon with status 1; the rest of the validation needs
 * the modules that discovery finds later, and runs in the controller.
 */

nxt_int_t
nxt_controller_config_load(nxt_task_t *task, nxt_runtime_t *rt)
{
    u_char                 *start;
    nxt_mp_t               *mp;
    nxt_int_t              ret;
    nxt_str_t              text;
    nxt_uint_t             line, column;
    nxt_conf_value_t       *conf;
    nxt_conf_json_error_t  error;

    ret = nxt_controller_file_read(task, rt->config_file, &text, rt->mem_pool);
    if (ret != NXT_OK) {
        nxt_alert(task, "cannot read the configuration file \"%s\"",
                  rt->config_file);
        return NXT_ERROR;
    }

    /* Skip UTF-8 BOM, as the control API does. */
    if (text.length >= 3 && memcmp(text.start, "\xEF\xBB\xBF", 3) == 0) {
        text.start += 3;
        text.length -= 3;
    }

    mp = nxt_mp_create(1024, 128, 256, 32);
    if (nxt_slow_path(mp == NULL)) {
        return NXT_ERROR;
    }

    start = text.start;

    nxt_memzero(&error, sizeof(nxt_conf_json_error_t));

    conf = nxt_conf_json_parse(mp, start, start + text.length, &error);

    nxt_mp_destroy(mp);

    if (conf == NULL) {
        if (error.pos == NULL) {
            return NXT_ERROR;
        }

        nxt_conf_json_position(start, error.pos, &line, &column);

        nxt_alert(task, "the configuration file \"%s\" is not valid JSON at "
                  "line %ui, column %ui: %s",
                  rt->config_file, line, column, error.detail);

        return NXT_ERROR;
    }

    rt->config_text = text;

    return NXT_OK;
}


static void
nxt_controller_process_new_port_handler(nxt_task_t *task,
    nxt_port_recv_msg_t *msg)
{
    nxt_port_t  *port;

    nxt_port_new_port_handler(task, msg);

    port = msg->u.new_port;

    /*
     * The controller never maps a port queue, so the descriptor
     * nxt_port_new_port_handler() leaves to its caller has no use here.
     */
    nxt_port_recv_msg_close_fds(msg);

    if (port == NULL
        || port->type != NXT_PROCESS_ROUTER
        || !nxt_controller_router_ready)
    {
        return;
    }

    nxt_controller_send_current_conf(task);
}


static void
nxt_controller_send_current_conf(nxt_task_t *task)
{
    nxt_int_t         rc;
    nxt_conf_value_t  *conf;

    if (nxt_controller_conf_rejected) {
        nxt_process_quit(task, NXT_CONTROLLER_EXIT_CONFIG);
        return;
    }

    conf = nxt_controller_conf.root;

    if (conf != NULL) {
        rc = nxt_controller_conf_send(task, conf,
                                      nxt_controller_conf_init_handler, NULL);

        if (nxt_fast_path(rc == NXT_OK)) {
            nxt_controller_waiting_init_conf = 1;

            return;
        }

        nxt_alert(task, "failed to send the configuration to the router");

        if (task->thread->runtime->config_file == NULL) {
            nxt_controller_stored_refused(task);
        }

        nxt_controller_conf_release();

        /* A --config file that cannot be sent is not replaced by a default. */

        if (task->thread->runtime->config_file != NULL) {
            nxt_process_quit(task, NXT_CONTROLLER_EXIT_CONFIG);
            return;
        }

        if (nxt_slow_path(nxt_controller_conf_default() != NXT_OK)) {
            nxt_abort();
        }
    }

    if (nxt_slow_path(nxt_controller_conf_default() != NXT_OK)) {
        nxt_abort();
    }

    nxt_controller_listen(task);

    nxt_controller_flush_requests(task);
}


static void
nxt_controller_router_ready_handler(nxt_task_t *task,
    nxt_port_recv_msg_t *msg)
{
    nxt_port_t     *router_port;
    nxt_runtime_t  *rt;

    rt = task->thread->runtime;

    router_port = rt->port_by_type[NXT_PROCESS_ROUTER];

    nxt_controller_router_ready = 1;

    if (router_port != NULL) {
        nxt_controller_send_current_conf(task);
    }
}


static void
nxt_controller_remove_pid_handler(nxt_task_t *task, nxt_port_recv_msg_t *msg)
{
    nxt_pid_t      pid;
    nxt_process_t  *process;
    nxt_runtime_t  *rt;

    rt = task->thread->runtime;

    nxt_assert(nxt_buf_used_size(msg->buf) == sizeof(pid));

    nxt_memcpy(&pid, msg->buf->mem.pos, sizeof(pid));

    /* Unreferenced: the controller process runs a single engine. */

    process = nxt_runtime_process_find(rt, pid);
    if (process != NULL && nxt_process_type(process) == NXT_PROCESS_ROUTER) {
        nxt_controller_router_ready = 0;
    }

    nxt_port_remove_pid_handler(task, msg);
}


/*
 * Another configuration replaces the running one.  Keep the running one when
 * it is the one on the disk, and destroy it otherwise.
 */
static void
nxt_controller_conf_release(void)
{
    if (nxt_controller_stored_conf.pool == NULL) {
        nxt_controller_stored_conf = nxt_controller_conf;

    } else {
        nxt_mp_destroy(nxt_controller_conf.pool);
    }
}


static nxt_int_t
nxt_controller_conf_default(void)
{
    nxt_mp_t          *mp;
    nxt_conf_value_t  *conf;

    static const nxt_str_t json = nxt_string(
        "{ \"listeners\": {}, \"routes\": [], \"applications\": {} }"
    );

    mp = nxt_mp_create(1024, 128, 256, 32);

    if (nxt_slow_path(mp == NULL)) {
        return NXT_ERROR;
    }

    conf = nxt_conf_json_parse_str(mp, &json);

    if (nxt_slow_path(conf == NULL)) {
        return NXT_ERROR;
    }

    nxt_controller_conf.root = conf;
    nxt_controller_conf.pool = mp;

    return NXT_OK;
}


/* The reason is in the log already; say what runs and what to do. */
static void
nxt_controller_stored_refused(nxt_task_t *task)
{
    if (nxt_controller_stored_conf.pool != NULL) {
        /* A router restart; conf.json is older than what was refused. */
        nxt_log(task, NXT_LOG_WARN, "unitd runs with an empty configuration, "
                "because the last one, which was not stored, was refused");
        return;
    }

    nxt_controller_stored_lost = 1;

    nxt_log(task, NXT_LOG_WARN, "unitd runs with an empty configuration, "
            "because the stored one was not applied, the reason is above; the "
            "next change of the configuration replaces \"%s\", so correct the "
            "cause and restart unitd, or save a copy first (FreeUnit 1.38 "
            "will keep a copy)",
            task->thread->runtime->conf);
}


static void
nxt_controller_conf_init_handler(nxt_task_t *task, nxt_port_recv_msg_t *msg,
    void *data)
{
    nxt_runtime_t                *rt;
#if (NXT_TLS)
    nxt_controller_cert_store_t  *store;
#endif

    nxt_controller_waiting_init_conf = 0;

    /*
     * The router died, and this says nothing about the configuration.  Main
     * starts a new router, and that one gets the same configuration.  But a
     * configuration that kills each router must not keep the control API
     * closed, so after a few routers it counts as refused.
     */
    if (msg->port_msg.type == _NXT_PORT_MSG_REMOVE_PID
        && ++nxt_controller_router_deaths < NXT_CONTROLLER_ROUTER_DEATHS)
    {
        nxt_log(task, NXT_LOG_WARN, "the router exited while it applied the "
                "configuration; the next router gets the same configuration");
        return;
    }

    nxt_controller_router_deaths = 0;

    if (msg->port_msg.type != NXT_PORT_MSG_RPC_READY) {
        rt = task->thread->runtime;

        /* The read-only API could not correct it, so unitd ends. */

        if (rt->config_file != NULL) {
            nxt_alert(task, "failed to apply the configuration file \"%s\"",
                      rt->config_file);

            nxt_process_quit(task, NXT_CONTROLLER_EXIT_CONFIG);
            return;
        }

        nxt_alert(task, "failed to apply previous configuration");

        nxt_controller_stored_refused(task);

        nxt_controller_conf_release();

        if (nxt_slow_path(nxt_controller_conf_default() != NXT_OK)) {
            nxt_abort();
        }
    }

    nxt_controller_listen(task);

#if (NXT_TLS)
    store = nxt_controller_cert_stored;

    if (store != NULL) {
        /* It runs the waiting requests when it ends. */
        nxt_controller_cert_stored = NULL;

        nxt_controller_cert_apply(task, store);
        return;
    }
#endif

    nxt_controller_flush_requests(task);
}


static void
nxt_controller_flush_requests(nxt_task_t *task)
{
    nxt_queue_t               queue;
    nxt_controller_request_t  *req;

    nxt_queue_init(&queue);
    nxt_queue_add(&queue, &nxt_controller_waiting_requests);

    nxt_queue_init(&nxt_controller_waiting_requests);

    nxt_queue_each(req, &queue, nxt_controller_request_t, link) {
        nxt_controller_process_request(task, req);
    } nxt_queue_loop;
}


static nxt_int_t
nxt_controller_conf_send(nxt_task_t *task, nxt_conf_value_t *conf,
    nxt_port_rpc_handler_t handler, void *data)
{
    void           *mem;
    u_char         *end;
    size_t         size;
    uint32_t       stream;
    nxt_fd_t       fd;
    nxt_mp_t       *mp;
    nxt_int_t      rc;
    nxt_buf_t      *b;
    nxt_port_t     *router_port, *controller_port;
    nxt_runtime_t  *rt;

    rt = task->thread->runtime;

    router_port = rt->port_by_type[NXT_PROCESS_ROUTER];

    nxt_assert(router_port != NULL);
    nxt_assert(nxt_controller_router_ready);

    controller_port = rt->port_by_type[NXT_PROCESS_CONTROLLER];

    size = nxt_conf_json_length(conf, NULL);
    if (nxt_slow_path(size == SIZE_MAX)) {
        return NXT_ERROR;
    }

    /*
     * The buffer can wait on the router's port after the pool of the
     * configuration or of the request is destroyed.
     */
    mp = task->thread->engine->mem_pool;

    b = nxt_buf_mem_alloc(mp, sizeof(size_t), 0);
    if (nxt_slow_path(b == NULL)) {
        return NXT_ERROR;
    }

    fd = nxt_shm_open(task, size);
    if (nxt_slow_path(fd == -1)) {
        nxt_mp_free(mp, b);
        return NXT_ERROR;
    }

    mem = nxt_mem_mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (nxt_slow_path(mem == MAP_FAILED)) {
        goto fail;
    }

    end = nxt_conf_json_print(mem, conf, NULL);

    nxt_mem_munmap(mem, size);

    size = end - (u_char *) mem;

    b->mem.free = nxt_cpymem(b->mem.pos, &size, sizeof(size_t));

    stream = nxt_port_rpc_register_handler(task, controller_port,
                                           handler, handler,
                                           router_port->pid, data);
    if (nxt_slow_path(stream == 0)) {
        goto fail;
    }

    rc = nxt_port_socket_write(task, router_port,
                               NXT_PORT_MSG_DATA_LAST | NXT_PORT_MSG_CLOSE_FD,
                               fd, stream, controller_port->id, b);

    if (nxt_slow_path(rc != NXT_OK)) {
        nxt_port_rpc_cancel(task, controller_port, stream);

        goto fail;
    }

    return NXT_OK;

fail:

    nxt_fd_close(fd);
    nxt_mp_free(mp, b);

    return NXT_ERROR;
}


#if (NXT_TESTS)

nxt_int_t
nxt_controller_conf_send_test(nxt_task_t *task, nxt_conf_value_t *conf)
{
    nxt_controller_router_ready = 1;

    return nxt_controller_conf_send(task, conf,
                                    nxt_controller_conf_init_handler, NULL);
}

#endif


/* A UNIX-domain or a loopback address: other hosts cannot connect to it. */

static nxt_bool_t
nxt_controller_sockaddr_is_local(nxt_sockaddr_t *sa)
{
    switch (sa->u.sockaddr.sa_family) {

    case AF_INET:
        return ((ntohl(sa->u.sockaddr_in.sin_addr.s_addr) >> 24) == 127);

#if (NXT_INET6)
    case AF_INET6:
        return IN6_IS_ADDR_LOOPBACK(&sa->u.sockaddr_in6.sin6_addr);
#endif

    default:
        return 1;
    }
}


static void
nxt_controller_listen(nxt_task_t *task)
{
    nxt_runtime_t  *rt;

    if (nxt_controller_listening) {
        return;
    }

    rt = task->thread->runtime;

    /* With "--control none" there is no control socket. */

    if (rt->controller_socket != NULL
        && nxt_slow_path(nxt_listen_event(task, rt->controller_socket)
                         == NULL))
    {
        nxt_abort();
    }

    nxt_controller_listening = 1;

    if (rt->status_socket == NULL) {
        return;
    }

    if (nxt_slow_path(nxt_listen_event(task, rt->status_socket) == NULL)) {
        nxt_abort();
    }

    if (!nxt_controller_sockaddr_is_local(rt->status_listen)) {
        nxt_log(task, NXT_LOG_WARN, "the status socket \"%*s\" has no access "
                "control and no TLS: every host that can connect to it can "
                "read the status",
                (size_t) rt->status_listen->length,
                nxt_sockaddr_start(rt->status_listen));
    }
}


/*
 * Makes the control socket or the status socket.  The status socket skips
 * the peer credential check, so its file permissions (or, for an IP address,
 * network reachability) are the only access control.
 */

nxt_listen_socket_t *
nxt_runtime_controller_socket(nxt_task_t *task, nxt_runtime_t *rt,
    nxt_sockaddr_t *sa)
{
    nxt_int_t            ret;
    nxt_listen_socket_t  *ls;

    ls = nxt_mp_alloc(rt->mem_pool, sizeof(nxt_listen_socket_t));
    if (ls == NULL) {
        return NULL;
    }

    ls->sockaddr = sa;

    nxt_listen_socket_remote_size(ls);

    ls->socket = -1;
    ls->backlog = NXT_LISTEN_BACKLOG;
    ls->read_after_accept = 1;
    ls->flags = NXT_NONBLOCK;

#if 0
    /* STUB */
    wq = nxt_mp_zget(cf->mem_pool, sizeof(nxt_work_queue_t));
    if (wq == NULL) {
        return NXT_ERROR;
    }
    nxt_work_queue_name(wq, "listen");
    /**/

    ls->work_queue = wq;
#endif
    ls->handler = nxt_controller_conn_init;

#if (NXT_HAVE_UNIX_DOMAIN)
    if (ls->sockaddr->u.sockaddr.sa_family == AF_UNIX) {
        const char *path = ls->sockaddr->u.sockaddr_un.sun_path;

        /*
         * An abstract socket has no file, and so neither a directory to
         * make nor file permissions: every local process in the network
         * namespace can connect to it.  nxt_controller_check_peer_cred()
         * is then the only access control, so the socket is refused where
         * the platform cannot tell who the peer is.  Only the control
         * socket gets here with an abstract address: the status socket
         * has no peer check, and nxt_runtime_conf_init() refuses one.
         */

        if (path[0] != '\0') {
            nxt_fs_mkdir_p_dirname((const u_char *) path, 0755);
        }

#if !(NXT_HAVE_UCRED)
        if (path[0] == '\0') {
            nxt_alert(task, "an abstract control socket needs peer "
                      "credentials to tell who connects to it, and this "
                      "platform has none: use a socket file");

            return NULL;
        }
#endif

        /*
         * Resolve the owner of each socket once.  For the control socket,
         * the same ids are used to chown the socket and to check the peer
         * credentials.  The status socket has no peer check.
         */
        if (sa == rt->status_listen) {
            ret = nxt_file_owner_ids(rt->status_user, rt->status_group,
                                     &rt->status_uid, &rt->status_gid);

        } else {
            ret = nxt_file_owner_ids(rt->control_user, rt->control_group,
                                     &rt->control_uid, &rt->control_gid);
        }

        if (ret != NXT_OK) {
            return NULL;
        }
    }
#endif

    if (nxt_listen_socket_create(task, rt->mem_pool, ls) != NXT_OK) {
        return NULL;
    }

    return ls;
}


/*
 * A peer may use the control API if it is root, runs as unitd's effective
 * UID, or is one of the principals the control socket was delegated to with
 * --control-user / --control-group.  For a socket file the kernel still
 * enforces the file permissions on connect(), so this never grants more
 * than those permissions already do.  An abstract socket has no file and no
 * permissions: there this check is the only access control.
 */

nxt_bool_t
nxt_controller_peer_allowed(nxt_uid_t uid, nxt_gid_t gid,
    const nxt_gid_t *groups, nxt_uint_t ngroups, nxt_uid_t euid,
    nxt_uid_t ctl_uid, nxt_gid_t ctl_gid)
{
    nxt_uint_t  i;

    if (uid == 0 || uid == euid) {
        return 1;
    }

    if (ctl_uid != (nxt_uid_t) -1 && uid == ctl_uid) {
        return 1;
    }

    if (ctl_gid != (nxt_gid_t) -1) {
        if (gid == ctl_gid) {
            return 1;
        }

        for (i = 0; i < ngroups; i++) {
            if (groups[i] == ctl_gid) {
                return 1;
            }
        }
    }

    return 0;
}


#if (NXT_HAVE_UNIX_DOMAIN && NXT_HAVE_UCRED && defined SO_PEERGROUPS)

static nxt_gid_t *
nxt_controller_peer_groups(nxt_socket_t fd, nxt_uint_t *ngroups)
{
    nxt_err_t   err;
    nxt_uint_t  try;
    nxt_gid_t   *groups;
    socklen_t   len;

    len = 64 * sizeof(nxt_gid_t);

    for (try = 0; try < 2; try++) {
        groups = nxt_malloc(len);
        if (nxt_slow_path(groups == NULL)) {
            return NULL;
        }

        if (getsockopt(fd, SOL_SOCKET, SO_PEERGROUPS, groups, &len) == 0) {
            *ngroups = len / sizeof(nxt_gid_t);
            return groups;
        }

        err = nxt_errno;

        nxt_free(groups);

        /*
         * On ERANGE the kernel stores the required size in len.  A kernel
         * older than Linux 4.13 returns ENOPROTOOPT: then only the primary
         * group is checked.
         */
        if (err != ERANGE) {
            break;
        }
    }

    return NULL;
}

#endif


static nxt_int_t
nxt_controller_check_peer_cred(nxt_task_t *task, nxt_conn_t *c)
{
#if (NXT_HAVE_UNIX_DOMAIN)
    /*
     * The control socket is the privilege boundary for the REST API:
     * filesystem perms on `control.unit.sock` are defense-in-depth, not the
     * boundary itself.  Require the peer's effective UID to match unitd's
     * (or be root, or the configured --control-user / --control-group) so
     * a local user with directory-write permission cannot mutate config by
     * hand-crafting connections.
     */
    if (c->remote == NULL
        || c->remote->u.sockaddr.sa_family != AF_UNIX)
    {
        return NXT_OK;
    }

#if (NXT_HAVE_UCRED)
    {
        nxt_bool_t     allowed;
        struct ucred   cred;
        socklen_t      len = sizeof(cred);
        nxt_runtime_t  *rt = task->thread->runtime;

        if (getsockopt(c->socket.fd, SOL_SOCKET, SO_PEERCRED, &cred, &len) != 0
            || len < (socklen_t) sizeof(cred))
        {
            nxt_alert(task, "controller: SO_PEERCRED failed %E", nxt_errno);
            return NXT_ERROR;
        }

        allowed = nxt_controller_peer_allowed(cred.uid, cred.gid, NULL, 0,
                                              nxt_euid, rt->control_uid,
                                              rt->control_gid);

#if (defined SO_PEERGROUPS)
        if (!allowed && rt->control_gid != (nxt_gid_t) -1) {
            nxt_gid_t   *groups;
            nxt_uint_t  ngroups;

            groups = nxt_controller_peer_groups(c->socket.fd, &ngroups);

            if (groups != NULL) {
                allowed = nxt_controller_peer_allowed(cred.uid, cred.gid,
                                                      groups, ngroups,
                                                      nxt_euid,
                                                      rt->control_uid,
                                                      rt->control_gid);
                nxt_free(groups);
            }
        }
#endif

        if (!allowed) {
            /*
             * The kernel let the peer connect, so the permissions of a
             * socket file do not keep it out, and an abstract socket has
             * none.  Name what accepts the peer: nothing else does.
             */
            nxt_alert(task, "controller: rejecting connection from uid %d "
                      "(unitd uid %d); use --control-user or "
                      "--control-group to accept it, or the permissions of "
                      "a socket file to keep it out",
                      (int) cred.uid, (int) nxt_euid);
            return NXT_ERROR;
        }

        return NXT_OK;
    }
#elif (defined(__FreeBSD__) || defined(__APPLE__) || defined(__OpenBSD__) \
       || defined(__NetBSD__) || defined(__DragonFly__))
    {
        uid_t          euid;
        gid_t          egid;
        nxt_runtime_t  *rt = task->thread->runtime;

        if (getpeereid(c->socket.fd, &euid, &egid) != 0) {
            nxt_alert(task, "controller: getpeereid failed %E", nxt_errno);
            return NXT_ERROR;
        }

        if (!nxt_controller_peer_allowed(euid, egid, NULL, 0, nxt_euid,
                                         rt->control_uid, rt->control_gid))
        {
            nxt_alert(task, "controller: rejecting connection from uid %d "
                      "(unitd uid %d)", (int) euid, (int) nxt_euid);
            return NXT_ERROR;
        }

        return NXT_OK;
    }
#else
    /*
     * No peer-credential primitive on this platform; rely on filesystem
     * permissions of control.unit.sock.  Operators must restrict the path.
     */
    return NXT_OK;
#endif

#else  /* !NXT_HAVE_UNIX_DOMAIN */
    return NXT_OK;
#endif
}


static nxt_log_moderation_t  nxt_controller_status_conns_log = {
    NXT_LOG_WARN, 1, "status socket connections closed over the limit",
    NXT_LOG_MODERATION
};


static void
nxt_controller_conn_init(nxt_task_t *task, void *obj, void *data)
{
    nxt_buf_t                 *b;
    nxt_bool_t                status_only;
    nxt_conn_t                *c;
    nxt_runtime_t             *rt;
    nxt_event_engine_t        *engine;
    nxt_controller_request_t  *r;

    c = obj;
    rt = task->thread->runtime;

    nxt_debug(task, "controller conn init fd:%d", c->socket.fd);

    status_only = (c->listen->listen == rt->status_socket);

    if (status_only) {
        if (nxt_controller_status_conns >= NXT_CONTROLLER_STATUS_CONNS) {
            nxt_log_moderate(&nxt_controller_status_conns_log, NXT_LOG_WARN,
                             task->log, "the status socket serves at most "
                             "%d connections at a time; a new one is closed",
                             NXT_CONTROLLER_STATUS_CONNS);

            nxt_controller_conn_close(task, c, NULL);
            return;
        }

    } else if (nxt_slow_path(nxt_controller_check_peer_cred(task, c)
                             != NXT_OK))
    {
        nxt_controller_conn_close(task, c, NULL);
        return;
    }

    r = nxt_mp_zget(c->mem_pool, sizeof(nxt_controller_request_t));
    if (nxt_slow_path(r == NULL)) {
        nxt_controller_conn_close(task, c, NULL);
        return;
    }

    r->conn = c;

    /*
     * From here on every close passes through nxt_controller_conn_free(),
     * which finds the request in c->socket.data and gives a status
     * connection back.
     */
    c->socket.data = r;

    if (status_only) {
        r->status_only = 1;
        nxt_controller_status_conns++;
    }

    if (nxt_slow_path(nxt_http_parse_request_init(&r->parser, c->mem_pool)
                      != NXT_OK))
    {
        nxt_controller_conn_close(task, c, NULL);
        return;
    }

    r->parser.encoded_slashes = 1;

    b = nxt_buf_mem_alloc(c->mem_pool, 1024, 0);
    if (nxt_slow_path(b == NULL)) {
        nxt_controller_conn_close(task, c, NULL);
        return;
    }

    c->read = b;
    c->socket.read_ready = 1;
    c->read_state = &nxt_controller_conn_read_state;

    engine = task->thread->engine;
    c->read_work_queue = &engine->read_work_queue;
    c->write_work_queue = &engine->write_work_queue;

    nxt_conn_read(engine, c);
}


static const nxt_event_conn_state_t  nxt_controller_conn_read_state
    nxt_aligned(64) =
{
    .ready_handler = nxt_controller_conn_read,
    .close_handler = nxt_controller_conn_close,
    .error_handler = nxt_controller_conn_read_error,

    .timer_handler = nxt_controller_conn_read_timeout,
    .timer_value = nxt_controller_conn_timeout_value,
    .timer_data = 300 * 1000,
};


static void
nxt_controller_conn_read(nxt_task_t *task, void *obj, void *data)
{
    size_t                    preread;
    nxt_buf_t                 *b;
    nxt_int_t                 rc;
    nxt_conn_t                *c;
    nxt_controller_request_t  *r;

    c = obj;
    r = data;

    nxt_debug(task, "controller conn read");

    /*
     * This conn is engine-tracked: nxt_conn_accept() marked it idle, so all
     * tracking-state transitions must go through the nxt_conn_* macros.  Raw
     * queue surgery here would desync c->idle from the queue membership and
     * make the close handler's nxt_conn_untrack() unlink an already-unlinked
     * (NULLed under --debug) link.  Move idle->active via the macro instead;
     * it is idempotent for pipelined reads (conn already TRACK_ACTIVE).
     */
    nxt_conn_active(task->thread->engine, c);

    b = c->read;

    rc = nxt_http_parse_request(&r->parser, &b->mem);

    if (nxt_slow_path(rc != NXT_DONE)) {

        if (rc == NXT_AGAIN) {
            if (nxt_buf_mem_free_size(&b->mem) == 0) {
                nxt_log(task, NXT_LOG_ERR, "too long request headers");
                nxt_controller_conn_close(task, c, r);
                return;
            }

            nxt_conn_read(task->thread->engine, c);
            return;
        }

        /* rc == NXT_ERROR */

        nxt_log(task, NXT_LOG_ERR, "parsing error");

        nxt_controller_conn_close(task, c, r);
        return;
    }

    rc = nxt_http_fields_process(r->parser.inline_fields,
                                 r->parser.num_inline_fields,
                                 r->parser.fields,
                                 &nxt_controller_fields_hash, r);

    if (nxt_slow_path(rc != NXT_OK)) {
        nxt_controller_conn_close(task, c, r);
        return;
    }

    preread = nxt_buf_mem_used_size(&b->mem);

    nxt_debug(task, "controller request header parsing complete, "
                    "body length: %uz, preread: %uz",
                    r->length, preread);

    /*
     * Its requests need no body, so the status socket never reads one.
     * A peer that is not trusted to change the configuration cannot make
     * the controller allocate a buffer of its chosen size.
     */
    if (preread >= r->length || r->status_only) {
        /*
         * nxt_controller_conn_read_state is not autoreset, so the read
         * timer armed by a read that found nothing is still running.  Its
         * timeout frees the connection and the request with it, while the
         * request may wait in nxt_controller_waiting_requests or for the
         * router's answer.
         */
        nxt_timer_disable(task->thread->engine, &c->read_timer);

        nxt_controller_process_request(task, r);
        return;
    }

    if (r->length - preread > (size_t) nxt_buf_mem_free_size(&b->mem)) {
        b = nxt_buf_mem_alloc(c->mem_pool, r->length, 0);
        if (nxt_slow_path(b == NULL)) {
            nxt_controller_conn_close(task, c, r);
            return;
        }

        b->mem.free = nxt_cpymem(b->mem.free, c->read->mem.pos, preread);

        c->read = b;
    }

    c->read_state = &nxt_controller_conn_body_read_state;

    nxt_conn_read(task->thread->engine, c);
}


static nxt_msec_t
nxt_controller_conn_timeout_value(nxt_conn_t *c, uintptr_t data)
{
    nxt_controller_request_t  *r;

    r = c->socket.data;

    /* See NXT_CONTROLLER_STATUS_TIMEOUT. */

    if (r != NULL && r->status_only) {
        return nxt_min((nxt_msec_t) data, NXT_CONTROLLER_STATUS_TIMEOUT);
    }

    return (nxt_msec_t) data;
}


static void
nxt_controller_conn_read_error(nxt_task_t *task, void *obj, void *data)
{
    nxt_conn_t  *c;

    c = obj;

    nxt_debug(task, "controller conn read error");

    nxt_controller_conn_close(task, c, data);
}


static void
nxt_controller_conn_read_timeout(nxt_task_t *task, void *obj, void *data)
{
    nxt_timer_t  *timer;
    nxt_conn_t   *c;

    timer = obj;

    c = nxt_read_timer_conn(timer);
    c->socket.timedout = 1;
    c->socket.closed = 1;

    nxt_debug(task, "controller conn read timeout");

    nxt_controller_conn_close(task, c, data);
}


static const nxt_event_conn_state_t  nxt_controller_conn_body_read_state
    nxt_aligned(64) =
{
    .ready_handler = nxt_controller_conn_body_read,
    .close_handler = nxt_controller_conn_close,
    .error_handler = nxt_controller_conn_read_error,

    .timer_handler = nxt_controller_conn_read_timeout,
    .timer_value = nxt_controller_conn_timeout_value,
    .timer_data = 60 * 1000,
    .timer_autoreset = 1,
};


static void
nxt_controller_conn_body_read(nxt_task_t *task, void *obj, void *data)
{
    size_t                    read;
    nxt_buf_t                 *b;
    nxt_conn_t                *c;
    nxt_controller_request_t  *r;

    c = obj;
    r = data;
    b = c->read;

    read = nxt_buf_mem_used_size(&b->mem);

    nxt_debug(task, "controller conn body read: %uz of %uz",
              read, r->length);

    if (read >= r->length) {
        nxt_controller_process_request(task, r);
        return;
    }

    nxt_conn_read(task->thread->engine, c);
}


static const nxt_event_conn_state_t  nxt_controller_conn_write_state
    nxt_aligned(64) =
{
    .ready_handler = nxt_controller_conn_write,
    .error_handler = nxt_controller_conn_write_error,

    .timer_handler = nxt_controller_conn_write_timeout,
    .timer_value = nxt_controller_conn_timeout_value,
    .timer_data = 60 * 1000,
    .timer_autoreset = 1,
};


static void
nxt_controller_conn_write(nxt_task_t *task, void *obj, void *data)
{
    nxt_buf_t   *b;
    nxt_conn_t  *c;

    c = obj;

    nxt_debug(task, "controller conn write");

    /*
     * The response is a chain: the header buffer, then the body buffer.
     * nxt_conn_io_write() can send the whole header and only a part of
     * the body before EAGAIN, so look at every buffer, not only the first.
     */

    for (b = c->write; b != NULL; b = b->next) {

        if (b->mem.pos != b->mem.free) {
            c->write = b;
            nxt_conn_write(task->thread->engine, c);
            return;
        }
    }

    nxt_debug(task, "controller conn write complete");

    nxt_controller_conn_close(task, c, data);
}


static void
nxt_controller_conn_write_error(nxt_task_t *task, void *obj, void *data)
{
    nxt_conn_t  *c;

    c = obj;

    nxt_debug(task, "controller conn write error");

    nxt_controller_conn_close(task, c, data);
}


static void
nxt_controller_conn_write_timeout(nxt_task_t *task, void *obj, void *data)
{
    nxt_conn_t   *c;
    nxt_timer_t  *timer;

    timer = obj;

    c = nxt_write_timer_conn(timer);
    c->socket.timedout = 1;
    c->socket.closed = 1;

    nxt_debug(task, "controller conn write timeout");

    nxt_controller_conn_close(task, c, data);
}


static const nxt_event_conn_state_t  nxt_controller_conn_close_state
    nxt_aligned(64) =
{
    .ready_handler = nxt_controller_conn_free,
};


static void
nxt_controller_conn_close(nxt_task_t *task, void *obj, void *data)
{
    nxt_conn_t  *c;

    c = obj;

    nxt_debug(task, "controller conn close");

    /*
     * Untrack up front, before scheduling the async close: nxt_conn_close()
     * defers the real close to a handler, and until it runs the conn would
     * otherwise stay on the engine's idle/active queue.  An idle-reclaim pass
     * under fd pressure walks idle_connections and could re-select the same
     * conn, closing it twice.  Detaching here (idempotently; the async close
     * handler's untrack then no-ops) closes that window -- mirrors
     * nxt_runtime_close_idle_connections()'s untrack-before-close.
     */
    nxt_conn_untrack(task->thread->engine, c);

    c->write_state = &nxt_controller_conn_close_state;

    nxt_conn_close(task->thread->engine, c);
}


static void
nxt_controller_conn_free(nxt_task_t *task, void *obj, void *data)
{
    nxt_conn_t                *c;
    nxt_controller_request_t  *r;

    c = obj;

    nxt_debug(task, "controller conn free");

    /*
     * c->socket.data is NULL until nxt_controller_conn_init() has made the
     * request, so a connection closed before that was never counted.
     */
    r = c->socket.data;

    if (r != NULL && r->status_only) {
        nxt_controller_status_conns--;
    }

    /*
     * By the time this runs the conn has already been untracked: every path
     * here arrives through nxt_controller_conn_close(), which untracks before
     * scheduling the async close.  Keep an idempotent nxt_conn_untrack() as a
     * defensive backstop so a stray future direct caller of this free handler
     * can never leave a stale link into released pool memory -- TRACK_NONE
     * makes the repeat a no-op.
     */
    nxt_conn_untrack(task->thread->engine, c);

    nxt_sockaddr_cache_free(task->thread->engine, c);

    nxt_conn_free(task, c);
}


static nxt_int_t
nxt_controller_request_content_length(void *ctx, nxt_http_field_t *field,
    uintptr_t data)
{
    off_t                     length;
    nxt_controller_request_t  *r;

    r = ctx;

    length = nxt_off_t_parse(field->value, field->value_length);

    if (nxt_fast_path(length >= 0)) {

        if (nxt_slow_path(length > NXT_SIZE_T_MAX)) {
            nxt_log_error(NXT_LOG_ERR, &r->conn->log,
                          "Content-Length is too big");
            return NXT_ERROR;
        }

        r->length = length;
        return NXT_OK;
    }

    nxt_log_error(NXT_LOG_ERR, &r->conn->log, "Content-Length is invalid");

    return NXT_ERROR;
}


static void
nxt_controller_process_request(nxt_task_t *task, nxt_controller_request_t *req)
{
    uint32_t                   i, count;
    nxt_str_t                  path;
    nxt_conn_t                 *c;
    nxt_conf_value_t           *value, *stat;
    nxt_controller_response_t  resp;
#if (NXT_TLS)
    nxt_conf_value_t           *certs;
#endif
#if (NXT_HAVE_NJS)
    nxt_conf_value_t           *scripts;
#endif

#if (NXT_TLS)
    static const nxt_str_t certificates = nxt_string("certificates");
#endif

#if (NXT_HAVE_NJS)
    static const nxt_str_t scripts_str = nxt_string("js_modules");
#endif

    static const nxt_str_t config = nxt_string("config");
    static const nxt_str_t status = nxt_string("status");

    c = req->conn;
    path = req->parser.path;

    nxt_memzero(&resp, sizeof(nxt_controller_response_t));

    if (req->status_only && !nxt_str_eq(&req->parser.method, "GET", 3)) {
        goto invalid_method;
    }

    /*
     * The "--config" file is the configuration: a change made through the
     * API would be lost on restart, so only reads are served.
     */

    if (task->thread->runtime->config_file != NULL
        && !nxt_str_eq(&req->parser.method, "GET", 3))
    {
        resp.status = 405;
        resp.title = (u_char *) "The configuration is read-only.";
        nxt_str_set(&resp.detail, "unitd runs with \"--config\"; change the "
                    "file and restart unitd.");
        resp.offset = -1;

        nxt_controller_response(task, req, &resp);
        return;
    }

    if (path.length > 1 && path.start[path.length - 1] == '/') {
        path.length--;
    }

    if (nxt_str_start(&path, "/status", 7)
        && (path.length == 7 || path.start[7] == '/'))
    {
        if (!nxt_str_eq(&req->parser.method, "GET", 3)) {
            goto invalid_method;
        }

        if (nxt_controller_status_report == NULL) {
            nxt_controller_process_status(task, req);
            return;
        }

        if (path.length == 7) {
            path.length = 1;

        } else {
            path.length -= 7;
            path.start += 7;
        }

        nxt_controller_status_response(task, req, &path);
        return;
    }

    if (nxt_str_eq(&path, "/metrics", 8)) {

        if (!nxt_str_eq(&req->parser.method, "GET", 3)) {
            goto invalid_method;
        }

        if (nxt_controller_status_report == NULL) {
            nxt_controller_process_status(task, req);
            return;
        }

        resp.text = nxt_status_metrics(nxt_controller_status_report,
                                       c->mem_pool);
        if (nxt_slow_path(resp.text == NULL)) {
            goto alloc_fail;
        }

        resp.status = 200;

        nxt_controller_response(task, req, &resp);
        return;
    }

    /* The status socket serves nothing else. */

    if (req->status_only) {
        goto not_found;
    }

    if (nxt_str_start(&path, "/config", 7)
        && (path.length == 7 || path.start[7] == '/'))
    {
        if (path.length == 7) {
            path.length = 1;

        } else {
            path.length -= 7;
            path.start += 7;
        }

        nxt_controller_process_config(task, req, &path);
        return;
    }

#if (NXT_TLS)

    if (nxt_str_start(&path, "/certificates", 13)
        && (path.length == 13 || path.start[13] == '/'))
    {
        if (path.length == 13) {
            path.length = 1;

        } else {
            path.length -= 13;
            path.start += 13;
        }

        nxt_controller_process_cert(task, req, &path);
        return;
    }

#endif

#if (NXT_HAVE_NJS)

    if (nxt_str_start(&path, "/js_modules", 11)
        && (path.length == 11 || path.start[11] == '/'))
    {
        if (path.length == 11) {
            path.length = 1;

        } else {
            path.length -= 11;
            path.start += 11;
        }

        nxt_controller_process_script(task, req, &path);
        return;
    }

#endif

    if (nxt_str_start(&path, "/control/", 9)) {
        path.length -= 9;
        path.start += 9;

        nxt_controller_process_control(task, req, &path);
        return;
    }

    if (path.length == 1 && path.start[0] == '/') {

        if (!nxt_str_eq(&req->parser.method, "GET", 3)) {
            goto invalid_method;
        }

        /*
         * The answer has the certificates and the modules.  Wait, as in
         * their handlers.
         */
        if (nxt_controller_store_in_flight()) {
            nxt_queue_insert_tail(&nxt_controller_waiting_requests,
                                  &req->link);
            return;
        }

        if (nxt_controller_status_report == NULL) {
            nxt_controller_process_status(task, req);
            return;
        }

        count = 2;
#if (NXT_TLS)
        count++;
#endif
#if (NXT_HAVE_NJS)
        count++;
#endif

        value = nxt_conf_create_object(c->mem_pool, count);
        if (nxt_slow_path(value == NULL)) {
            goto alloc_fail;
        }

        i = 0;

#if (NXT_TLS)
        certs = nxt_cert_info_get_all(c->mem_pool);
        if (nxt_slow_path(certs == NULL)) {
            goto alloc_fail;
        }

        nxt_conf_set_member(value, &certificates, certs, i++);
#endif

#if (NXT_HAVE_NJS)
        scripts = nxt_script_info_get_all(c->mem_pool);
        if (nxt_slow_path(scripts == NULL)) {
            goto alloc_fail;
        }

        nxt_conf_set_member(value, &scripts_str, scripts, i++);
#endif

        stat = nxt_status_get(nxt_controller_status_report, c->mem_pool, 1);
        if (nxt_slow_path(stat == NULL)) {
            goto alloc_fail;
        }

        nxt_conf_set_member(value, &config, nxt_controller_conf.root, i++);
        nxt_conf_set_member(value, &status, stat, i);

        resp.status = 200;
        resp.conf = value;

        nxt_controller_response(task, req, &resp);
        return;
    }

not_found:

    resp.status = 404;
    resp.title = (u_char *) "Value doesn't exist.";
    resp.offset = -1;

    nxt_controller_response(task, req, &resp);
    return;

invalid_method:

    resp.status = 405;
    resp.title = (u_char *) "Invalid method.";
    resp.offset = -1;

    nxt_controller_response(task, req, &resp);
    return;

alloc_fail:

    resp.status = 500;
    resp.title = (u_char *) "Memory allocation failed.";
    resp.offset = -1;

    nxt_controller_response(task, req, &resp);
    return;
}


static void
nxt_controller_process_config(nxt_task_t *task, nxt_controller_request_t *req,
    nxt_str_t *path)
{
    nxt_mp_t                   *mp;
    nxt_int_t                  rc;
    nxt_conn_t                 *c;
    nxt_bool_t                 post;
    nxt_buf_mem_t              *mbuf;
    nxt_conf_op_t              *ops;
    nxt_conf_value_t           *value;
    nxt_conf_validation_t      vldt;
    nxt_conf_json_error_t      error;
    nxt_controller_response_t  resp;

    static const nxt_str_t empty_obj = nxt_string("{}");

    nxt_memzero(&resp, sizeof(nxt_controller_response_t));

    c = req->conn;

    if (nxt_str_eq(&req->parser.method, "GET", 3)) {

        value = nxt_conf_get_path(nxt_controller_conf.root, path);

        if (value == NULL) {
            goto not_found;
        }

        resp.status = 200;
        resp.conf = value;

        nxt_controller_response(task, req, &resp);
        return;
    }

    if (nxt_str_eq(&req->parser.method, "POST", 4)) {
        if (path->length == 1) {
            goto not_allowed;
        }

        post = 1;

    } else {
        post = 0;
    }

    if (post || nxt_str_eq(&req->parser.method, "PUT", 3)) {

        if (nxt_controller_check_postpone_request(task)) {
            nxt_queue_insert_tail(&nxt_controller_waiting_requests, &req->link);
            return;
        }

        mp = nxt_mp_create(1024, 128, 256, 32);

        if (nxt_slow_path(mp == NULL)) {
            goto alloc_fail;
        }

        mbuf = &c->read->mem;

        nxt_memzero(&error, sizeof(nxt_conf_json_error_t));

        /* Skip UTF-8 BOM. */
        if (nxt_buf_mem_used_size(mbuf) >= 3
            && memcmp(mbuf->pos, "\xEF\xBB\xBF", 3) == 0)
        {
            mbuf->pos += 3;
        }

        value = nxt_conf_json_parse(mp, mbuf->pos, mbuf->free, &error);

        if (value == NULL) {
            nxt_mp_destroy(mp);

            if (error.pos == NULL) {
                goto alloc_fail;
            }

            resp.status = 400;
            resp.title = (u_char *) "Invalid JSON.";
            resp.detail.length = nxt_strlen(error.detail);
            resp.detail.start = error.detail;
            resp.offset = error.pos - mbuf->pos;

            nxt_conf_json_position(mbuf->pos, error.pos,
                                   &resp.line, &resp.column);

            nxt_controller_response(task, req, &resp);
            return;
        }

        if (path->length != 1) {
            rc = nxt_conf_op_compile(c->mem_pool, &ops,
                                     nxt_controller_conf.root,
                                     path, value, post);

            if (rc != NXT_CONF_OP_OK) {
                nxt_mp_destroy(mp);

                switch (rc) {
                case NXT_CONF_OP_NOT_FOUND:
                    goto not_found;

                case NXT_CONF_OP_NOT_ALLOWED:
                    goto not_allowed;
                }

                /* rc == NXT_CONF_OP_ERROR */
                goto alloc_fail;
            }

            value = nxt_conf_clone(mp, ops, nxt_controller_conf.root);

            if (nxt_slow_path(value == NULL)) {
                nxt_mp_destroy(mp);
                goto alloc_fail;
            }
        }

        nxt_memzero(&vldt, sizeof(nxt_conf_validation_t));

        vldt.conf = value;
        vldt.pool = c->mem_pool;
        vldt.conf_pool = mp;
        vldt.ver = NXT_VERNUM;

        /*
         * Before nxt_conf_validate(), which quotes an offending member name
         * into its own error text: a name that is not UTF-8 would otherwise
         * reach the response body and make the error report unreadable for
         * the very reason it is being reported.
         *
         * This runs on the tree that would be installed, so a configuration
         * that already holds such a value has to have it corrected before any
         * other part of it can be updated.  The pointer in the error names it.
         */

        rc = nxt_conf_validate_encoding(&vldt);

        if (nxt_fast_path(rc == NXT_OK)) {
            rc = nxt_conf_validate(&vldt);
        }

        if (nxt_slow_path(rc != NXT_OK)) {
            nxt_mp_destroy(mp);

            if (rc == NXT_DECLINED) {
                resp.detail = vldt.error;
                resp.pointer = vldt.pointer;
                resp.suggestion = vldt.suggestion;
                goto invalid_conf;
            }

            /* rc == NXT_ERROR */
            goto alloc_fail;
        }

        rc = nxt_controller_conf_send(task, value,
                                      nxt_controller_conf_handler, req);

        if (nxt_slow_path(rc != NXT_OK)) {
            nxt_mp_destroy(mp);

            /* rc == NXT_ERROR */
            goto alloc_fail;
        }

        req->conf.root = value;
        req->conf.pool = mp;

        nxt_queue_insert_head(&nxt_controller_waiting_requests, &req->link);

        return;
    }

    if (nxt_str_eq(&req->parser.method, "DELETE", 6)) {

        if (nxt_controller_check_postpone_request(task)) {
            nxt_queue_insert_tail(&nxt_controller_waiting_requests, &req->link);
            return;
        }

        if (path->length == 1) {
            mp = nxt_mp_create(1024, 128, 256, 32);

            if (nxt_slow_path(mp == NULL)) {
                goto alloc_fail;
            }

            value = nxt_conf_json_parse_str(mp, &empty_obj);

        } else {
            rc = nxt_conf_op_compile(c->mem_pool, &ops,
                                     nxt_controller_conf.root,
                                     path, NULL, 0);

            if (rc != NXT_OK) {
                if (rc == NXT_CONF_OP_NOT_FOUND) {
                    goto not_found;
                }

                /* rc == NXT_CONF_OP_ERROR */
                goto alloc_fail;
            }

            mp = nxt_mp_create(1024, 128, 256, 32);

            if (nxt_slow_path(mp == NULL)) {
                goto alloc_fail;
            }

            value = nxt_conf_clone(mp, ops, nxt_controller_conf.root);
        }

        if (nxt_slow_path(value == NULL)) {
            nxt_mp_destroy(mp);
            goto alloc_fail;
        }

        nxt_memzero(&vldt, sizeof(nxt_conf_validation_t));

        vldt.conf = value;
        vldt.pool = c->mem_pool;
        vldt.conf_pool = mp;
        vldt.ver = NXT_VERNUM;

        /*
         * Before nxt_conf_validate(), which quotes an offending member name
         * into its own error text: a name that is not UTF-8 would otherwise
         * reach the response body and make the error report unreadable for
         * the very reason it is being reported.
         *
         * This runs on the tree that would be installed, so a configuration
         * that already holds such a value has to have it corrected before any
         * other part of it can be updated.  The pointer in the error names it.
         */

        rc = nxt_conf_validate_encoding(&vldt);

        if (nxt_fast_path(rc == NXT_OK)) {
            rc = nxt_conf_validate(&vldt);
        }

        if (nxt_slow_path(rc != NXT_OK)) {
            nxt_mp_destroy(mp);

            if (rc == NXT_DECLINED) {
                resp.detail = vldt.error;
                resp.pointer = vldt.pointer;
                resp.suggestion = vldt.suggestion;
                goto invalid_conf;
            }

            /* rc == NXT_ERROR */
            goto alloc_fail;
        }

        rc = nxt_controller_conf_send(task, value,
                                      nxt_controller_conf_handler, req);

        if (nxt_slow_path(rc != NXT_OK)) {
            nxt_mp_destroy(mp);

            /* rc == NXT_ERROR */
            goto alloc_fail;
        }

        req->conf.root = value;
        req->conf.pool = mp;

        nxt_queue_insert_head(&nxt_controller_waiting_requests, &req->link);

        return;
    }

not_allowed:

    resp.status = 405;
    resp.title = (u_char *) "Method isn't allowed.";
    resp.offset = -1;

    nxt_controller_response(task, req, &resp);
    return;

not_found:

    resp.status = 404;
    resp.title = (u_char *) "Value doesn't exist.";
    resp.offset = -1;

    nxt_controller_response(task, req, &resp);
    return;

invalid_conf:

    resp.status = 400;
    resp.title = (u_char *) "Invalid configuration.";
    resp.offset = -1;

    nxt_controller_response(task, req, &resp);
    return;

alloc_fail:

    resp.status = 500;
    resp.title = (u_char *) "Memory allocation failed.";
    resp.offset = -1;

    nxt_controller_response(task, req, &resp);
}


/*
 * Whether main is storing a file for a request that waits for the answer.
 * The store runs in a child of main and can take as long as a few fsync(2)
 * calls.  The request is not in the waiting queue meanwhile: a router that
 * restarts flushes the queue (nxt_controller_conf_init_handler()), and a
 * request in it would run a second time, and be freed while main still
 * answers it.  So the other requests wait while this is true.
 */
static nxt_bool_t
nxt_controller_store_in_flight(void)
{
    nxt_bool_t  storing;

    storing = 0;

    storing |= nxt_controller_conf_storing;

#if (NXT_TLS)
    storing |= nxt_controller_cert_storing;
    storing |= nxt_controller_cert_deleting;
#endif

#if (NXT_HAVE_NJS)
    storing |= nxt_controller_script_storing;
    storing |= nxt_controller_script_deleting;
#endif

    return storing;
}


static nxt_bool_t
nxt_controller_check_postpone_request(nxt_task_t *task)
{
    nxt_port_t     *router_port;
    nxt_runtime_t  *rt;

    if (!nxt_queue_is_empty(&nxt_controller_waiting_requests)
        || nxt_controller_store_in_flight()
        || nxt_controller_waiting_init_conf
        || !nxt_controller_router_ready)
    {
        return 1;
    }

    rt = task->thread->runtime;

    router_port = rt->port_by_type[NXT_PROCESS_ROUTER];

    return (router_port == NULL);
}


static void
nxt_controller_process_status(nxt_task_t *task, nxt_controller_request_t *req)
{
    uint32_t                   stream;
    nxt_int_t                  rc;
    nxt_port_t                 *router_port, *controller_port;
    nxt_runtime_t              *rt;
    nxt_controller_response_t  resp;

    if (nxt_controller_check_postpone_request(task)) {
        nxt_queue_insert_tail(&nxt_controller_waiting_requests, &req->link);
        return;
    }

    rt = task->thread->runtime;

    router_port = rt->port_by_type[NXT_PROCESS_ROUTER];

    nxt_assert(router_port != NULL);
    nxt_assert(nxt_controller_router_ready);

    controller_port = rt->port_by_type[NXT_PROCESS_CONTROLLER];

    stream = nxt_port_rpc_register_handler(task, controller_port,
                                           nxt_controller_status_handler,
                                           nxt_controller_status_handler,
                                           router_port->pid, req);
    if (nxt_slow_path(stream == 0)) {
        goto fail;
    }

    rc = nxt_port_socket_write(task, router_port, NXT_PORT_MSG_STATUS,
                               -1, stream, controller_port->id, NULL);

    if (nxt_slow_path(rc != NXT_OK)) {
        nxt_port_rpc_cancel(task, controller_port, stream);

        goto fail;
    }

    nxt_queue_insert_head(&nxt_controller_waiting_requests, &req->link);
    return;

fail:

    nxt_memzero(&resp, sizeof(nxt_controller_response_t));

    resp.status = 500;
    resp.title = (u_char *) "Failed to get status.";
    resp.offset = -1;

    nxt_controller_response(task, req, &resp);
    return;
}


static void
nxt_controller_status_handler(nxt_task_t *task, nxt_port_recv_msg_t *msg,
    void *data)
{
    u_char                     *p;
    nxt_buf_t                  *b;
    nxt_status_report_t        *report, *copy;
    nxt_controller_request_t   *req;
    nxt_controller_response_t  resp;

    nxt_debug(task, "controller status handler");

    report = NULL;
    copy = NULL;

    if (msg->port_msg.type == NXT_PORT_MSG_RPC_READY) {
        b = msg->buf;
        report = (nxt_status_report_t *) b->mem.pos;

        /*
         * The port layer splits a large message into a chain of buffers, and
         * the report has offsets from its start to the names at its end.
         */
        if (b->next != NULL) {
            copy = nxt_malloc(nxt_buf_chain_length(b));
            report = copy;

            if (nxt_fast_path(copy != NULL)) {
                p = (u_char *) copy;

                for ( /* void */ ; b != NULL; b = b->next) {
                    if (!nxt_buf_is_sync(b)) {
                        p = nxt_cpymem(p, b->mem.pos,
                                       nxt_buf_mem_used_size(&b->mem));
                    }
                }
            }
        }
    }

    if (nxt_slow_path(report == NULL)) {
        req = data;

        nxt_queue_remove(&req->link);

        nxt_memzero(&resp, sizeof(nxt_controller_response_t));

        resp.status = 500;
        resp.title = (u_char *) "Failed to get status.";
        resp.offset = -1;

        nxt_controller_response(task, req, &resp);
    }

    nxt_controller_status_report = report;

    nxt_controller_flush_requests(task);

    nxt_controller_status_report = NULL;

    nxt_free(copy);
}


static void
nxt_controller_status_response(nxt_task_t *task, nxt_controller_request_t *req,
    nxt_str_t *path)
{
    nxt_conf_value_t           *status;
    nxt_controller_response_t  resp;

    nxt_memzero(&resp, sizeof(nxt_controller_response_t));

    /* No file names for a peer whose credentials are not checked. */

    status = nxt_status_get(nxt_controller_status_report, req->conn->mem_pool,
                            !req->status_only);
    if (nxt_slow_path(status == NULL)) {
        resp.status = 500;
        resp.title = (u_char *) "Memory allocation failed.";
        resp.offset = -1;

        nxt_controller_response(task, req, &resp);
        return;
    }

    status = nxt_conf_get_path(status, path);

    if (status == NULL) {
        resp.status = 404;
        resp.title = (u_char *) "Invalid path.";
        resp.offset = -1;

        nxt_controller_response(task, req, &resp);
        return;
    }

    resp.status = 200;
    resp.conf = status;

    nxt_controller_response(task, req, &resp);
}


#if (NXT_TLS)

static void
nxt_controller_process_cert(nxt_task_t *task,
    nxt_controller_request_t *req, nxt_str_t *path)
{
    u_char                       *p;
    nxt_str_t                    name;
    nxt_conn_t                   *c;
    nxt_cert_t                   *cert;
    nxt_conf_value_t             *value;
    nxt_controller_response_t    resp;
    nxt_controller_cert_store_t  *store;
    nxt_controller_cert_delete_t *del;

    name.length = path->length - 1;
    name.start = path->start + 1;

    p = memchr(name.start, '/', name.length);

    if (p != NULL) {
        name.length = p - name.start;

        path->length -= p - path->start;
        path->start = p;

    } else {
        path = NULL;
    }

    nxt_memzero(&resp, sizeof(nxt_controller_response_t));

    c = req->conn;

    if (nxt_str_eq(&req->parser.method, "GET", 3)) {

        /*
         * While main stores or deletes a bundle, its metadata can roll
         * back, or name a file that is already gone.  Wait.
         */
        if (nxt_controller_cert_storing || nxt_controller_cert_deleting) {
            nxt_queue_insert_tail(&nxt_controller_waiting_requests,
                                  &req->link);
            return;
        }

        if (name.length != 0) {
            value = nxt_cert_info_get(&name);
            if (value == NULL) {
                goto cert_not_found;
            }

            if (path != NULL) {
                value = nxt_conf_get_path(value, path);
                if (value == NULL) {
                    goto not_found;
                }
            }

        } else {
            value = nxt_cert_info_get_all(c->mem_pool);
            if (value == NULL) {
                goto alloc_fail;
            }
        }

        resp.status = 200;
        resp.conf = value;

        nxt_controller_response(task, req, &resp);
        return;
    }

    /*
     * Names starting with "." are reserved for the store's own files.  A
     * name over NAME_MAX cannot be stored, so it is refused here with 400,
     * not by main with ENAMETOOLONG and 500.
     */
    if (name.length == 0 || path != NULL || name.start[0] == '.'
        || name.length > NXT_CERT_NAME_MAX_LENGTH)
    {
        goto invalid_name;
    }

    /*
     * A store or a delete waits for the current reconfiguration: the router
     * reads the bundles while it applies a configuration.
     */
    if (nxt_controller_check_postpone_request(task)) {
        nxt_queue_insert_tail(&nxt_controller_waiting_requests, &req->link);
        return;
    }

    if (nxt_str_eq(&req->parser.method, "PUT", 3)) {
        /* Main refuses a larger bundle.  Send 413 here, not 500. */
        if (nxt_buf_mem_used_size(&c->read->mem) > NXT_CERT_STORE_MAX_SIZE) {
            goto too_large;
        }

        cert = nxt_cert_mem(task, &c->read->mem);
        if (cert == NULL) {
            goto invalid_cert;
        }

        /*
         * The same certificates as the stored bundle, and the router has
         * them.  A store would write the same file, and a reconfiguration
         * would build the same contexts.  A script that uploads on a timer
         * causes no work here.
         */
        if (nxt_cert_info_equal(&name, cert)) {
            nxt_cert_destroy(cert);
            goto unchanged;
        }

        store = nxt_mp_get(c->mem_pool, sizeof(nxt_controller_cert_store_t));
        if (nxt_slow_path(store == NULL)) {
            nxt_cert_destroy(cert);
            goto alloc_fail;
        }

        /*
         * Publish the new metadata before main replaces the file.  All the
         * allocations are here, so a failure changes nothing on disk, and
         * the rollback after a failed store cannot fail.
         */
        store->info = nxt_cert_info_create(&name, cert);

        nxt_cert_destroy(cert);

        if (nxt_slow_path(store->info == NULL)) {
            goto alloc_fail;
        }

        if (nxt_slow_path(nxt_cert_info_replace(store->info, &store->old)
                          != NXT_OK))
        {
            nxt_cert_info_release(store->info);
            goto alloc_fail;
        }

        nxt_controller_cert_storing = 1;

        store->name = name;
        store->req = req;

        /*
         * Any other change waits until main answers: see
         * nxt_controller_store_in_flight().  The request itself is not in
         * the waiting queue, so a flush of the queue cannot run it again.
         */

        nxt_cert_store_put(task, &name, &c->read->mem, c->mem_pool,
                           nxt_controller_cert_store_handler, store);
        return;
    }

    if (nxt_str_eq(&req->parser.method, "DELETE", 6)) {

        if (nxt_controller_cert_in_use(nxt_controller_conf.root, &name)) {
            goto cert_in_use;
        }

        if (nxt_controller_cert_in_use(nxt_controller_stored_conf.root,
                                       &name))
        {
            goto cert_in_stored;
        }

        if (nxt_cert_info_get(&name) == NULL) {
            goto cert_not_found;
        }

        /* What a refused conf.json names is not known for sure: keep all. */
        if (nxt_controller_stored_lost) {
            goto cert_refused_stored;
        }

        del = nxt_mp_get(c->mem_pool, sizeof(nxt_controller_cert_delete_t));
        if (nxt_slow_path(del == NULL)) {
            goto alloc_fail;
        }

        nxt_controller_cert_deleting = 1;

        del->name = name;
        del->req = req;

        /*
         * The bundle stays listed, and the answer waits, until the store
         * child has removed the file: see
         * nxt_controller_store_in_flight().
         */

        nxt_cert_store_delete(task, &name, c->mem_pool,
                              nxt_controller_cert_delete_handler, del);
        return;
    }

    resp.status = 405;
    resp.title = (u_char *) "Invalid method.";
    resp.offset = -1;

    nxt_controller_response(task, req, &resp);
    return;

unchanged:

    /*
     * The answer a store gives, so that a script keyed on either text
     * keeps working.  The postpone check above has found a ready router,
     * so a store of a bundle in use would have applied the configuration.
     */
    resp.status = 200;

    if (nxt_controller_cert_in_use(nxt_controller_conf.root, &name)) {
        resp.title = (u_char *) "Certificate chain updated.";

    } else {
        resp.title = (u_char *) "Certificate chain uploaded.";
    }

    nxt_controller_response(task, req, &resp);
    return;

invalid_name:

    resp.status = 400;
    resp.title = (u_char *) "Invalid certificate name.";
    resp.offset = -1;

    nxt_controller_response(task, req, &resp);
    return;

invalid_cert:

    resp.status = 400;
    resp.title = (u_char *) "Invalid certificate.";
    resp.offset = -1;

    nxt_controller_response(task, req, &resp);
    return;

too_large:

    resp.status = 413;
    resp.title = (u_char *) "Certificate bundle is too large.";
    resp.offset = -1;

    nxt_controller_response(task, req, &resp);
    return;

cert_in_use:

    resp.status = 400;
    resp.title = (u_char *) "Certificate is used in the configuration.";
    resp.offset = -1;

    nxt_controller_response(task, req, &resp);
    return;

cert_in_stored:

    resp.status = 400;
    resp.title = (u_char *) "Certificate is used in the stored configuration.";
    nxt_str_set(&resp.detail, "The running configuration is not stored.");
    resp.offset = -1;

    nxt_controller_response(task, req, &resp);
    return;

cert_refused_stored:

    resp.status = 400;
    resp.title = (u_char *) "The stored configuration was not applied.";
    nxt_str_set(&resp.detail, "A certificate cannot be deleted until a change "
                "of the configuration is stored.");
    resp.offset = -1;

    nxt_controller_response(task, req, &resp);
    return;

cert_not_found:

    resp.status = 404;
    resp.title = (u_char *) "Certificate doesn't exist.";
    resp.offset = -1;

    nxt_controller_response(task, req, &resp);
    return;

not_found:

    resp.status = 404;
    resp.title = (u_char *) "Invalid path.";
    resp.offset = -1;

    nxt_controller_response(task, req, &resp);
    return;

alloc_fail:

    resp.status = 500;
    resp.title = (u_char *) "Memory allocation failed.";
    resp.offset = -1;

    nxt_controller_response(task, req, &resp);
    return;
}


/*
 * Main stored the bundle, or the store failed.  On failure, the old metadata
 * goes back, so a failed store leaves no metadata without a file.
 */
static void
nxt_controller_cert_store_handler(nxt_task_t *task, nxt_port_recv_msg_t *msg,
    void *data)
{
    nxt_controller_response_t    resp;
    nxt_controller_cert_store_t  *store;

    store = data;

    nxt_controller_cert_storing = 0;

    if (msg == NULL || msg->port_msg.type != NXT_PORT_MSG_RPC_READY) {
        nxt_cert_info_restore(store->info, store->old);

        nxt_memzero(&resp, sizeof(nxt_controller_response_t));

        resp.status = 500;
        resp.title = (u_char *) "Failed to store certificate.";
        resp.offset = -1;

        nxt_controller_response(task, store->req, &resp);

        nxt_controller_flush_requests(task);
        return;
    }

    nxt_cert_info_release(store->old);

    /*
     * The router restarted during the store, and the new router applies
     * its first configuration now.  A second configuration sent before
     * that one ends would run at the same time in the router, and the
     * router does not support that.  nxt_controller_conf_init_handler()
     * goes on with this store.  The other changes wait meanwhile, because
     * nxt_controller_waiting_init_conf is set.
     */
    if (nxt_controller_waiting_init_conf) {
        nxt_controller_cert_stored = store;
        return;
    }

    nxt_controller_cert_apply(task, store);
}


static void
nxt_controller_cert_delete_handler(nxt_task_t *task, nxt_port_recv_msg_t *msg,
    void *data)
{
    nxt_controller_response_t     resp;
    nxt_controller_cert_delete_t  *del;

    del = data;

    nxt_controller_cert_deleting = 0;

    nxt_memzero(&resp, sizeof(nxt_controller_response_t));

    if (msg == NULL || msg->port_msg.type != NXT_PORT_MSG_RPC_READY) {
        /*
         * The bundle could not be removed.  Keep it listed: its file is
         * still in the store, and the next start loads it again.
         */
        resp.status = 500;
        resp.title = (u_char *) "Failed to delete certificate.";
        resp.offset = -1;

    } else {
        (void) nxt_cert_info_delete(&del->name);

        resp.status = 200;
        resp.title = (u_char *) "Certificate deleted.";
    }

    nxt_controller_response(task, del->req, &resp);

    nxt_controller_flush_requests(task);
}


/*
 * When the current configuration names the stored bundle, the controller
 * sends the configuration to the router again.  The router reads every
 * bundle during a reconfiguration, so new handshakes get the new
 * certificate.  Accepted connections keep their old TLS context.  The
 * first configuration of a new router may have read the old bundle, so a
 * bundle that waited for it is applied as well.
 */
static void
nxt_controller_cert_apply(nxt_task_t *task, nxt_controller_cert_store_t *store)
{
    nxt_int_t                  rc;
    nxt_runtime_t              *rt;
    nxt_controller_request_t   *req;
    nxt_controller_response_t  resp;

    req = store->req;

    nxt_memzero(&resp, sizeof(nxt_controller_response_t));

    rt = task->thread->runtime;

    /* When no router is ready, the next router loads the new bundle. */

    if (nxt_controller_cert_in_use(nxt_controller_conf.root, &store->name)
        && nxt_controller_router_ready
        && rt->port_by_type[NXT_PROCESS_ROUTER] != NULL)
    {
        rc = nxt_controller_conf_send(task, nxt_controller_conf.root,
                                      nxt_controller_cert_apply_handler,
                                      store);

        if (nxt_fast_path(rc == NXT_OK)) {
            nxt_queue_insert_head(&nxt_controller_waiting_requests,
                                  &req->link);
            return;
        }

        nxt_cert_info_applied(&store->name, 0);

        resp.status = 500;
        resp.title = (u_char *) "Certificate stored but not applied.";
        resp.offset = -1;

    } else {
        resp.status = 200;
        resp.title = (u_char *) "Certificate chain uploaded.";
    }

    nxt_controller_response(task, req, &resp);

    nxt_controller_flush_requests(task);
}


static void
nxt_controller_cert_apply_handler(nxt_task_t *task, nxt_port_recv_msg_t *msg,
    void *data)
{
    nxt_bool_t                   applied;
    nxt_controller_request_t     *req;
    nxt_controller_response_t    resp;
    nxt_controller_cert_store_t  *store;

    store = data;
    req = store->req;

    nxt_queue_remove(&req->link);

    nxt_memzero(&resp, sizeof(nxt_controller_response_t));

    applied = (msg->port_msg.type == NXT_PORT_MSG_RPC_READY);

    /* Other changes waited, so the name still holds this bundle. */
    nxt_cert_info_applied(&store->name, applied);

    if (applied) {
        resp.status = 200;
        resp.title = (u_char *) "Certificate chain updated.";

    } else {
        /* The router kept the old configuration and the old contexts. */
        resp.status = 500;
        resp.title = (u_char *) "Certificate stored but not applied.";
        resp.offset = -1;
    }

    nxt_controller_response(task, req, &resp);

    nxt_controller_flush_requests(task);
}


static nxt_bool_t
nxt_controller_cert_in_use(nxt_conf_value_t *conf, nxt_str_t *name)
{
    uint32_t          i, n, next;
    nxt_str_t         str;
    nxt_conf_value_t  *listeners, *listener, *value, *element;

    static const nxt_str_t  listeners_path = nxt_string("/listeners");
    static const nxt_str_t  certificate_path = nxt_string("/tls/certificate");

    if (conf == NULL) {
        return 0;
    }

    listeners = nxt_conf_get_path(conf, &listeners_path);

    if (listeners != NULL) {
        next = 0;

        for ( ;; ) {
            listener = nxt_conf_next_object_member(listeners, &str, &next);
            if (listener == NULL) {
                break;
            }

            value = nxt_conf_get_path(listener, &certificate_path);
            if (value == NULL) {
                continue;
            }

            if (nxt_conf_type(value) == NXT_CONF_ARRAY) {
                n = nxt_conf_array_elements_count(value);

                for (i = 0; i < n; i++) {
                    element = nxt_conf_get_array_element(value, i);

                    nxt_conf_get_string(element, &str);

                    if (nxt_strstr_eq(&str, name)) {
                        return 1;
                    }
                }

            } else {
                /* NXT_CONF_STRING */

                nxt_conf_get_string(value, &str);

                if (nxt_strstr_eq(&str, name)) {
                    return 1;
                }
            }
        }
    }

    return 0;
}

#endif


#if (NXT_HAVE_NJS)

static void
nxt_controller_process_script(nxt_task_t *task,
    nxt_controller_request_t *req, nxt_str_t *path)
{
    u_char                         *p;
    nxt_int_t                      ret;
    nxt_str_t                      name;
    nxt_conn_t                     *c;
    nxt_script_t                   *script;
    nxt_buf_mem_t                  *bm;
    nxt_conf_value_t               *value;
    nxt_controller_response_t      resp;
    nxt_controller_script_store_t  *store;
    nxt_controller_script_delete_t *del;
    u_char                         error[NXT_MAX_ERROR_STR];

    name.length = path->length - 1;
    name.start = path->start + 1;

    p = memchr(name.start, '/', name.length);

    if (p != NULL) {
        name.length = p - name.start;

        path->length -= p - path->start;
        path->start = p;

    } else {
        path = NULL;
    }

    nxt_memzero(&resp, sizeof(nxt_controller_response_t));

    c = req->conn;

    if (nxt_str_eq(&req->parser.method, "GET", 3)) {

        /*
         * While main stores or deletes a module, its metadata can roll
         * back, or name a file that is already gone.  Wait.
         */
        if (nxt_controller_script_storing || nxt_controller_script_deleting) {
            nxt_queue_insert_tail(&nxt_controller_waiting_requests,
                                  &req->link);
            return;
        }

        if (name.length != 0) {
            value = nxt_script_info_get(&name);
            if (value == NULL) {
                goto script_not_found;
            }

            if (path != NULL) {
                value = nxt_conf_get_path(value, path);
                if (value == NULL) {
                    goto not_found;
                }
            }

        } else {
            value = nxt_script_info_get_all(c->mem_pool);
            if (value == NULL) {
                goto alloc_fail;
            }
        }

        resp.status = 200;
        resp.conf = value;

        nxt_controller_response(task, req, &resp);
        return;
    }

    /*
     * The name is a file name in the scripts directory.  Main keeps its
     * temporary file there under a name that starts with ".", and refuses
     * such a name.  Answer 400 here, not 500 from main.
     */
    if (name.length == 0 || path != NULL || name.start[0] == '.'
        || name.length > NXT_SCRIPT_NAME_MAX_LENGTH)
    {
        goto invalid_name;
    }

    /*
     * A store or a delete waits for the current reconfiguration: the router
     * reads the modules while it applies a configuration.
     */
    if (nxt_controller_check_postpone_request(task)) {
        nxt_queue_insert_tail(&nxt_controller_waiting_requests, &req->link);
        return;
    }

    if (nxt_str_eq(&req->parser.method, "PUT", 3)) {
        value = nxt_script_info_get(&name);
        if (value != NULL) {
            goto exists_script;
        }

        bm = &c->read->mem;

        /* Main refuses a larger module.  Send 413 here, not 500. */
        if (nxt_buf_mem_used_size(bm) > NXT_SCRIPT_STORE_MAX_SIZE) {
            goto too_large;
        }

        store = nxt_mp_get(c->mem_pool, sizeof(nxt_controller_script_store_t));
        if (nxt_slow_path(store == NULL)) {
            goto alloc_fail;
        }

        script = nxt_script_new(task, &name, bm->pos,
                                nxt_buf_mem_used_size(bm), error);
        if (script == NULL) {
            goto invalid_script;
        }

        /* A failed store deletes the metadata again. */
        ret = nxt_script_info_save(&name, script);

        nxt_script_destroy(script);

        if (nxt_slow_path(ret != NXT_OK)) {
            goto alloc_fail;
        }

        nxt_controller_script_storing = 1;

        store->name = name;
        store->req = req;

        /*
         * Any other change waits until main answers: see
         * nxt_controller_store_in_flight().  The request itself is not in
         * the waiting queue, so a flush of the queue cannot run it again.
         */

        nxt_script_store_put(task, &name, bm, c->mem_pool,
                             nxt_controller_process_script_save, store);
        return;
    }

    if (nxt_str_eq(&req->parser.method, "DELETE", 6)) {

        if (nxt_controller_script_in_use(nxt_controller_conf.root, &name)) {
            goto script_in_use;
        }

        if (nxt_controller_script_in_use(nxt_controller_stored_conf.root,
                                         &name))
        {
            goto script_in_stored;
        }

        if (nxt_script_info_get(&name) == NULL) {
            goto script_not_found;
        }

        if (nxt_controller_stored_lost) {
            goto script_refused_stored;
        }

        del = nxt_mp_get(c->mem_pool, sizeof(nxt_controller_script_delete_t));
        if (nxt_slow_path(del == NULL)) {
            goto alloc_fail;
        }

        nxt_controller_script_deleting = 1;

        del->name = name;
        del->req = req;

        /*
         * The module stays listed, and the answer waits, until the store
         * child has removed the file: see
         * nxt_controller_store_in_flight().
         */

        nxt_script_store_delete(task, &name, c->mem_pool,
                                nxt_controller_process_script_delete, del);
        return;
    }

    resp.status = 405;
    resp.title = (u_char *) "Invalid method.";
    resp.offset = -1;

    nxt_controller_response(task, req, &resp);
    return;

invalid_name:

    resp.status = 400;
    resp.title = (u_char *) "Invalid JS module name.";
    resp.offset = -1;

    nxt_controller_response(task, req, &resp);
    return;

invalid_script:

    resp.status = 400;
    resp.title = (u_char *) "Invalid JS module.";
    resp.offset = -1;

    resp.detail.start = error;
    resp.detail.length = nxt_strlen(error);

    nxt_controller_response(task, req, &resp);
    return;

exists_script:

    resp.status = 400;
    resp.title = (u_char *) "JS module already exists.";
    resp.offset = -1;

    nxt_controller_response(task, req, &resp);
    return;

too_large:

    resp.status = 413;
    resp.title = (u_char *) "JS module is too large.";
    resp.offset = -1;

    nxt_controller_response(task, req, &resp);
    return;

script_in_use:

    resp.status = 400;
    resp.title = (u_char *) "JS module is used in the configuration.";
    resp.offset = -1;

    nxt_controller_response(task, req, &resp);
    return;

script_in_stored:

    resp.status = 400;
    resp.title = (u_char *) "JS module is used in the stored configuration.";
    nxt_str_set(&resp.detail, "The running configuration is not stored.");
    resp.offset = -1;

    nxt_controller_response(task, req, &resp);
    return;

script_refused_stored:

    resp.status = 400;
    resp.title = (u_char *) "The stored configuration was not applied.";
    nxt_str_set(&resp.detail, "A JS module cannot be deleted until a change "
                "of the configuration is stored.");
    resp.offset = -1;

    nxt_controller_response(task, req, &resp);
    return;

script_not_found:

    resp.status = 404;
    resp.title = (u_char *) "JS module doesn't exist.";
    resp.offset = -1;

    nxt_controller_response(task, req, &resp);
    return;

not_found:

    resp.status = 404;
    resp.title = (u_char *) "Invalid path.";
    resp.offset = -1;

    nxt_controller_response(task, req, &resp);
    return;

alloc_fail:

    resp.status = 500;
    resp.title = (u_char *) "Memory allocation failed.";
    resp.offset = -1;

    nxt_controller_response(task, req, &resp);
}


static void
nxt_controller_process_script_save(nxt_task_t *task, nxt_port_recv_msg_t *msg,
    void *data)
{
    nxt_controller_request_t       *req;
    nxt_controller_response_t      resp;
    nxt_controller_script_store_t  *store;

    store = data;
    req = store->req;

    nxt_controller_script_storing = 0;

    nxt_memzero(&resp, sizeof(nxt_controller_response_t));

    if (msg == NULL || msg->port_msg.type != NXT_PORT_MSG_RPC_READY) {
        /*
         * A store child that failed after rename(2) leaves the file, and
         * the next start loads it.
         */
        (void) nxt_script_info_delete(&store->name);

        resp.status = 500;
        resp.title = (u_char *) "Failed to store script.";
        resp.offset = -1;

    } else {
        resp.status = 200;
        resp.title = (u_char *) "JS module uploaded.";
    }

    nxt_controller_response(task, req, &resp);

    nxt_controller_flush_requests(task);
}


static void
nxt_controller_process_script_delete(nxt_task_t *task,
    nxt_port_recv_msg_t *msg, void *data)
{
    nxt_controller_response_t       resp;
    nxt_controller_script_delete_t  *del;

    del = data;

    nxt_controller_script_deleting = 0;

    nxt_memzero(&resp, sizeof(nxt_controller_response_t));

    if (msg == NULL || msg->port_msg.type != NXT_PORT_MSG_RPC_READY) {
        /*
         * The module could not be removed.  Keep it listed: its file is
         * still in the store, and the next start loads it again.
         */
        resp.status = 500;
        resp.title = (u_char *) "Failed to delete script.";
        resp.offset = -1;

    } else {
        (void) nxt_script_info_delete(&del->name);

        resp.status = 200;
        resp.title = (u_char *) "JS module deleted.";
    }

    nxt_controller_response(task, del->req, &resp);

    nxt_controller_flush_requests(task);
}


static nxt_bool_t
nxt_controller_script_in_use(nxt_conf_value_t *conf, nxt_str_t *name)
{
    uint32_t          i, n;
    nxt_str_t         str;
    nxt_conf_value_t  *js_module, *element;

    static const nxt_str_t  js_module_path = nxt_string("/settings/js_module");

    if (conf == NULL) {
        return 0;
    }

    js_module = nxt_conf_get_path(conf, &js_module_path);

    if (js_module != NULL) {

        if (nxt_conf_type(js_module) == NXT_CONF_ARRAY) {
            n = nxt_conf_array_elements_count(js_module);

            for (i = 0; i < n; i++) {
                element = nxt_conf_get_array_element(js_module, i);

                nxt_conf_get_string(element, &str);

                if (nxt_strstr_eq(&str, name)) {
                    return 1;
                }
            }

        } else {
            /* NXT_CONF_STRING */

            nxt_conf_get_string(js_module, &str);

            if (nxt_strstr_eq(&str, name)) {
                return 1;
            }
        }
    }

    return 0;
}


static void
nxt_controller_script_cleanup(nxt_task_t *task, void *obj, void *data)
{
    pid_t          main_pid;
    nxt_array_t    *scripts;
    nxt_runtime_t  *rt;

    scripts = obj;
    rt = data;

    main_pid = rt->port_by_type[NXT_PROCESS_MAIN]->pid;

    if (nxt_pid == main_pid && scripts != NULL) {
        nxt_script_store_release(scripts);
    }
}

#endif


static void
nxt_controller_conf_handler(nxt_task_t *task, nxt_port_recv_msg_t *msg,
    void *data)
{
    nxt_controller_request_t   *req;
    nxt_controller_response_t  resp;

    req = data;

    nxt_debug(task, "controller conf ready: %*s",
              nxt_buf_mem_used_size(&msg->buf->mem), msg->buf->mem.pos);

    nxt_queue_remove(&req->link);

    nxt_memzero(&resp, sizeof(nxt_controller_response_t));

    if (msg->port_msg.type == NXT_PORT_MSG_RPC_READY) {
        nxt_controller_conf_release();

        nxt_controller_conf = req->conf;

        /*
         * The client waits until the store child of main has written the
         * configuration and flushed it, so a 200 means "on the disk".  The
         * answer comes from nxt_controller_process_conf_store().
         */
        nxt_controller_conf_storing = 1;

        if (nxt_fast_path(nxt_controller_conf_store(task, req->conf.root, req)
                          == NXT_OK))
        {
            return;
        }

        nxt_controller_conf_storing = 0;

        resp.status = 500;
        resp.title = (u_char *) "Failed to store the configuration.";
        resp.offset = -1;

    } else {
        nxt_mp_destroy(req->conf.pool);

        resp.status = 500;
        resp.title = (u_char *) "Failed to apply new configuration.";
        resp.offset = -1;
    }

    nxt_controller_response(task, req, &resp);

    nxt_controller_flush_requests(task);
}


/*
 * Main answers the store of a configuration only when its store child has
 * ended.  The configuration runs either way; this answer says whether it
 * reached the disk.
 */
static void
nxt_controller_process_conf_store(nxt_task_t *task, nxt_port_recv_msg_t *msg,
    void *data)
{
    nxt_controller_request_t   *req;
    nxt_controller_response_t  resp;

    req = data;

    nxt_controller_conf_storing = 0;

    nxt_memzero(&resp, sizeof(nxt_controller_response_t));

    if (msg == NULL || msg->port_msg.type != NXT_PORT_MSG_RPC_READY) {
        /*
         * The configuration runs, but a restart loads the one before it.
         * The client must not read this as stored.
         */
        resp.status = 500;
        resp.title = (u_char *) "Failed to store the configuration.";
        resp.offset = -1;

    } else {
        /* The running configuration is on the disk now. */
        nxt_mp_destroy(nxt_controller_stored_conf.pool);
        nxt_controller_stored_conf.root = NULL;
        nxt_controller_stored_conf.pool = NULL;

        if (nxt_controller_stored_lost) {
            nxt_controller_stored_lost = 0;

            nxt_log(task, NXT_LOG_WARN, "a change of the configuration has "
                    "replaced \"%s\", which was not applied before",
                    task->thread->runtime->conf);
        }

        resp.status = 200;
        resp.title = (u_char *) "Reconfiguration done.";
    }

    nxt_controller_response(task, req, &resp);

    nxt_controller_flush_requests(task);
}


static void
nxt_controller_process_control(nxt_task_t *task,
    nxt_controller_request_t *req, nxt_str_t *path)
{
    uint32_t                   stream;
    nxt_buf_t                  *b;
    nxt_int_t                  rc;
    nxt_port_t                 *router_port, *controller_port;
    nxt_runtime_t              *rt;
    nxt_conf_value_t           *value;
    nxt_controller_response_t  resp;

    static const nxt_str_t applications = nxt_string("applications");

    nxt_memzero(&resp, sizeof(nxt_controller_response_t));

    if (!nxt_str_eq(&req->parser.method, "GET", 3)) {
        goto not_allowed;
    }

    if (!nxt_str_start(path, "applications/", 13)
        || memcmp(path->start + path->length - 8, "/restart", 8) != 0)
    {
        goto not_found;
    }

    path->start += 13;
    path->length -= 13 + 8;

    if (nxt_controller_check_postpone_request(task)) {
        nxt_queue_insert_tail(&nxt_controller_waiting_requests, &req->link);
        return;
    }

    value = nxt_controller_conf.root;
    if (value == NULL) {
        goto not_found;
    }

    value = nxt_conf_get_object_member(value, &applications, NULL);
    if (value == NULL) {
        goto not_found;
    }

    value = nxt_conf_get_object_member(value, path, NULL);
    if (value == NULL) {
        goto not_found;
    }

    /* As in nxt_controller_conf_send(): the connection can close first. */
    b = nxt_buf_mem_alloc(task->thread->engine->mem_pool, path->length, 0);
    if (nxt_slow_path(b == NULL)) {
        goto alloc_fail;
    }

    b->mem.free = nxt_cpymem(b->mem.pos, path->start, path->length);

    rt = task->thread->runtime;

    controller_port = rt->port_by_type[NXT_PROCESS_CONTROLLER];
    router_port = rt->port_by_type[NXT_PROCESS_ROUTER];

    stream = nxt_port_rpc_register_handler(task, controller_port,
                                           nxt_controller_app_restart_handler,
                                           nxt_controller_app_restart_handler,
                                           router_port->pid, req);
    if (nxt_slow_path(stream == 0)) {
        nxt_mp_free(task->thread->engine->mem_pool, b);
        goto alloc_fail;
    }

    rc = nxt_port_socket_write(task, router_port, NXT_PORT_MSG_APP_RESTART,
                               -1, stream, 0, b);
    if (nxt_slow_path(rc != NXT_OK)) {
        nxt_port_rpc_cancel(task, controller_port, stream);
        nxt_mp_free(task->thread->engine->mem_pool, b);

        goto fail;
    }

    nxt_queue_insert_head(&nxt_controller_waiting_requests, &req->link);

    return;

not_allowed:

    resp.status = 405;
    resp.title = (u_char *) "Method isn't allowed.";
    resp.offset = -1;

    nxt_controller_response(task, req, &resp);
    return;

not_found:

    resp.status = 404;
    resp.title = (u_char *) "Value doesn't exist.";
    resp.offset = -1;

    nxt_controller_response(task, req, &resp);
    return;

alloc_fail:

    resp.status = 500;
    resp.title = (u_char *) "Memory allocation failed.";
    resp.offset = -1;

    nxt_controller_response(task, req, &resp);
    return;

fail:

    resp.status = 500;
    resp.title = (u_char *) "Send restart failed.";
    resp.offset = -1;

    nxt_controller_response(task, req, &resp);
}


static void
nxt_controller_app_restart_handler(nxt_task_t *task, nxt_port_recv_msg_t *msg,
    void *data)
{
    nxt_controller_request_t   *req;
    nxt_controller_response_t  resp;

    req = data;

    nxt_debug(task, "controller app restart handler");

    nxt_queue_remove(&req->link);

    nxt_memzero(&resp, sizeof(nxt_controller_response_t));

    if (msg->port_msg.type == NXT_PORT_MSG_RPC_READY) {
        resp.status = 200;
        resp.title = (u_char *) "Ok";

    } else {
        resp.status = 500;
        resp.title = (u_char *) "Failed to restart app.";
        resp.offset = -1;
    }

    nxt_controller_response(task, req, &resp);

    nxt_controller_flush_requests(task);
}


static nxt_int_t
nxt_controller_conf_store(nxt_task_t *task, nxt_conf_value_t *conf,
    nxt_controller_request_t *req)
{
    void           *mem;
    u_char         *end;
    size_t         size;
    uint32_t       stream;
    nxt_fd_t       fd;
    nxt_int_t      rc;
    nxt_buf_t      *b;
    nxt_port_t     *main_port, *controller_port;
    nxt_runtime_t  *rt;

    rt = task->thread->runtime;

    main_port = rt->port_by_type[NXT_PROCESS_MAIN];
    controller_port = rt->port_by_type[NXT_PROCESS_CONTROLLER];

    size = nxt_conf_json_length(conf, NULL);
    if (nxt_slow_path(size == SIZE_MAX)) {
        nxt_alert(task, "failed to store current configuration: "
                  "it is too large");
        return NXT_ERROR;
    }

    fd = nxt_shm_open(task, size);
    if (nxt_slow_path(fd == -1)) {
        return NXT_ERROR;
    }

    mem = nxt_mem_mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (nxt_slow_path(mem == MAP_FAILED)) {
        goto fail;
    }

    end = nxt_conf_json_print(mem, conf, NULL);

    nxt_mem_munmap(mem, size);

    size = end - (u_char *) mem;

    b = nxt_buf_mem_alloc(task->thread->engine->mem_pool, sizeof(size_t), 0);
    if (nxt_slow_path(b == NULL)) {
        goto fail;
    }

    b->mem.free = nxt_cpymem(b->mem.pos, &size, sizeof(size_t));

    stream = nxt_port_rpc_register_handler(task, controller_port,
                                           nxt_controller_process_conf_store,
                                           nxt_controller_process_conf_store,
                                           -1, req);
    if (nxt_slow_path(stream == 0)) {
        goto fail_b;
    }

    rc = nxt_port_socket_write(task, main_port,
                               NXT_PORT_MSG_CONF_STORE | NXT_PORT_MSG_CLOSE_FD,
                               fd, stream, controller_port->id, b);

    if (nxt_slow_path(rc != NXT_OK)) {
        /*
         * Port layer did not take ownership of fd or b (e.g. malloc
         * failure inside nxt_port_msg_alloc); close the shm fd and
         * queue the buffer completion so the engine memory pool is
         * not left with an unreclaimed buffer.
         */
        nxt_port_rpc_cancel(task, controller_port, stream);

        nxt_fd_close(fd);

        nxt_work_queue_add(&task->thread->engine->fast_work_queue,
                           b->completion_handler, task, b, b->parent);

        return NXT_ERROR;
    }

    return NXT_OK;

fail_b:

    nxt_work_queue_add(&task->thread->engine->fast_work_queue,
                       b->completion_handler, task, b, b->parent);

fail:

    nxt_fd_close(fd);

    return NXT_ERROR;
}


static void
nxt_controller_response(nxt_task_t *task, nxt_controller_request_t *req,
    nxt_controller_response_t *resp)
{
    size_t                  size;
    nxt_str_t               status_line, content_type, str;
    nxt_buf_t               *b, *body;
    nxt_conn_t              *c;
    nxt_uint_t              n;
    nxt_conf_value_t        *value, *location;
    nxt_conf_json_pretty_t  pretty;

    static const nxt_str_t  success_str = nxt_string("success");
    static const nxt_str_t  error_str = nxt_string("error");
    static const nxt_str_t  detail_str = nxt_string("detail");
    static const nxt_str_t  location_str = nxt_string("location");
    static const nxt_str_t  offset_str = nxt_string("offset");
    static const nxt_str_t  line_str = nxt_string("line");
    static const nxt_str_t  column_str = nxt_string("column");
    static const nxt_str_t  path_str = nxt_string("path");
    static const nxt_str_t  suggestion_str = nxt_string("suggestion");

    static nxt_time_string_t  date_cache = {
        (nxt_atomic_uint_t) -1,
        nxt_controller_date,
        "%s, %02d %s %4d %02d:%02d:%02d GMT",
        nxt_length("Wed, 31 Dec 1986 16:40:00 GMT"),
        NXT_THREAD_TIME_GMT,
        NXT_THREAD_TIME_SEC,
    };

    switch (resp->status) {

    case 200:
        nxt_str_set(&status_line, "200 OK");
        break;

    case 400:
        nxt_str_set(&status_line, "400 Bad Request");
        break;

    case 404:
        nxt_str_set(&status_line, "404 Not Found");
        break;

    case 405:
        nxt_str_set(&status_line, "405 Method Not Allowed");
        break;

    case 413:
        nxt_str_set(&status_line, "413 Payload Too Large");
        break;

    default:
        nxt_str_set(&status_line, "500 Internal Server Error");
        break;
    }

    c = req->conn;
    value = resp->conf;
    body = resp->text;

    if (body != NULL) {
        nxt_str_set(&content_type, "text/plain; version=0.0.4; charset=utf-8");
        goto headers;
    }

    nxt_str_set(&content_type, "application/json");

    if (value == NULL) {
        nxt_uint_t  loc_n, loc_i, have_offset, have_pointer;

        have_offset = (resp->status >= 400 && resp->offset != -1);
        have_pointer = (resp->status >= 400 && resp->pointer.start != NULL);

        n = 1
            + (resp->detail.length != 0)
            + (have_offset || have_pointer)
            + (resp->suggestion.length != 0);

        value = nxt_conf_create_object(c->mem_pool, n);

        if (nxt_slow_path(value == NULL)) {
            nxt_controller_conn_close(task, c, req);
            return;
        }

        str.length = nxt_strlen(resp->title);
        str.start = resp->title;

        if (resp->status < 400) {
            nxt_conf_set_member_string(value, &success_str, &str, 0);

        } else {
            nxt_conf_set_member_string(value, &error_str, &str, 0);
        }

        n = 0;

        if (resp->detail.length != 0) {
            n++;

            nxt_conf_set_member_string(value, &detail_str, &resp->detail, n);
        }

        if (have_offset || have_pointer) {
            n++;

            loc_n = (have_offset ? (resp->line != 0 ? 3 : 1) : 0) + have_pointer;

            location = nxt_conf_create_object(c->mem_pool, loc_n);

            if (nxt_slow_path(location == NULL)) {
                nxt_controller_conn_close(task, c, req);
                return;
            }

            nxt_conf_set_member(value, &location_str, location, n);

            loc_i = 0;

            if (have_offset) {
                nxt_conf_set_member_integer(location, &offset_str,
                                            resp->offset, loc_i++);

                if (resp->line != 0) {
                    nxt_conf_set_member_integer(location, &line_str,
                                                resp->line, loc_i++);

                    nxt_conf_set_member_integer(location, &column_str,
                                                resp->column, loc_i++);
                }
            }

            if (have_pointer) {
                nxt_conf_set_member_string(location, &path_str,
                                           &resp->pointer, loc_i++);
            }
        }

        if (resp->suggestion.length != 0) {
            n++;

            nxt_conf_set_member_string(value, &suggestion_str,
                                       &resp->suggestion, n);
        }
    }

    nxt_memzero(&pretty, sizeof(nxt_conf_json_pretty_t));

    /* The body and "\r\n". */
    if (nxt_slow_path(nxt_size_add(nxt_conf_json_length(value, &pretty), 2,
                                   &size)
                      != 0))
    {
        nxt_controller_conn_close(task, c, req);
        return;
    }

    body = nxt_buf_mem_alloc(c->mem_pool, size, 0);
    if (nxt_slow_path(body == NULL)) {
        nxt_controller_conn_close(task, c, req);
        return;
    }

    nxt_memzero(&pretty, sizeof(nxt_conf_json_pretty_t));

    body->mem.free = nxt_conf_json_print(body->mem.free, value, &pretty);

    body->mem.free = nxt_cpymem(body->mem.free, "\r\n", 2);

headers:

    size = nxt_length("HTTP/1.1 " "\r\n") + status_line.length
           + nxt_length("Server: " NXT_SERVER "\r\n")
           + nxt_length("Date: Wed, 31 Dec 1986 16:40:00 GMT\r\n")
           + nxt_length("Content-Type: " "\r\n") + content_type.length
           + nxt_length("Content-Length: " "\r\n") + NXT_SIZE_T_LEN
           + nxt_length("Connection: close\r\n")
           + nxt_length("\r\n");

    b = nxt_buf_mem_alloc(c->mem_pool, size, 0);
    if (nxt_slow_path(b == NULL)) {
        nxt_controller_conn_close(task, c, req);
        return;
    }

    b->next = body;

    nxt_str_set(&str, "HTTP/1.1 ");

    b->mem.free = nxt_cpymem(b->mem.free, str.start, str.length);
    b->mem.free = nxt_cpymem(b->mem.free, status_line.start,
                             status_line.length);

    nxt_str_set(&str, "\r\n"
                      "Server: " NXT_SERVER "\r\n"
                      "Date: ");

    b->mem.free = nxt_cpymem(b->mem.free, str.start, str.length);

    b->mem.free = nxt_thread_time_string(task->thread, &date_cache,
                                         b->mem.free);

    b->mem.free = nxt_sprintf(b->mem.free, b->mem.end,
                              "\r\n"
                              "Content-Type: %V\r\n"
                              "Content-Length: %uz",
                              &content_type,
                              nxt_buf_mem_used_size(&body->mem));

    nxt_str_set(&str, "\r\n"
                      "Connection: close\r\n"
                      "\r\n");

    b->mem.free = nxt_cpymem(b->mem.free, str.start, str.length);

    c->write = b;
    c->write_state = &nxt_controller_conn_write_state;

    nxt_conn_write(task->thread->engine, c);
}


static u_char *
nxt_controller_date(u_char *buf, nxt_realtime_t *now, struct tm *tm,
    size_t size, const char *format)
{
    static const char * const  week[] = { "Sun", "Mon", "Tue", "Wed", "Thu",
                                          "Fri", "Sat" };

    static const char * const  month[] = { "Jan", "Feb", "Mar", "Apr", "May",
                                           "Jun", "Jul", "Aug", "Sep", "Oct",
                                           "Nov", "Dec" };

    return nxt_sprintf(buf, buf + size, format,
                       week[tm->tm_wday], tm->tm_mday,
                       month[tm->tm_mon], tm->tm_year + 1900,
                       tm->tm_hour, tm->tm_min, tm->tm_sec);
}
