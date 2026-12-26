/*
 * Copyright (C) Max Romanov
 * Copyright (C) Valentin V. Bartenev
 * Copyright (C) NGINX, Inc.
 */

#include "php.h"
#include "SAPI.h"
#include "php_main.h"
#include "php_variables.h"
#include "ext/standard/php_standard.h"
#if (PHP_VERSION_ID >= 80100)
#include "ext/spl/spl_exceptions.h"
#include "ext/standard/php_filestat.h"
#if (HAVE_PHP_SESSION)
#include "ext/session/php_session.h"
#endif
#include "ext/standard/php_fopen_wrappers.h"
#include "Zend/zend_exceptions.h"
#include "Zend/zend_smart_str.h"
#endif

#include <nxt_main.h>
#include <nxt_router.h>
#include <nxt_unit.h>
#include <nxt_unit_request.h>
#include <nxt_http.h>

#include NXT_PHP_MOUNTS_H


#if (PHP_VERSION_ID >= 50400)
#define NXT_HAVE_PHP_IGNORE_CWD 1
#endif

#if (PHP_VERSION_ID >= 70100)
#define NXT_HAVE_PHP_LOG_MESSAGE_WITH_SYSLOG_TYPE 1
#endif

#if (PHP_VERSION_ID >= 70000)
#define NXT_PHP7 1
#endif
#if (PHP_VERSION_ID >= 80000)
#define NXT_PHP8 1
#endif
#if (PHP_VERSION_ID >= 80100)
#define NXT_PHP_WORKER 1
#endif

/* PHP 8 */
#ifndef TSRMLS_CC
#define TSRMLS_CC
#define TSRMLS_DC
#define TSRMLS_D  void
#define TSRMLS_C
#endif


typedef struct {
    nxt_str_t  root;
    nxt_str_t  index;
    nxt_str_t  script_name;
    nxt_str_t  script_dirname;
    nxt_str_t  script_filename;
    uint8_t    worker;  /* 1 bit */
} nxt_php_target_t;


typedef struct {
    char                     *cookie;
    nxt_str_t                *root;
    nxt_str_t                *index;
    nxt_str_t                path_info;
    nxt_str_t                script_name;
    nxt_str_t                script_filename;
    nxt_str_t                script_dirname;
    nxt_unit_request_info_t  *req;
    uint8_t                  static_script;  /* 1 bit */
} nxt_php_run_ctx_t;


#if (NXT_PHP_WORKER)

/* The number of settings in nxt_php_worker_ini[]. */
#define NXT_PHP_WORKER_INI      2


#if (HAVE_PHP_SESSION)

/* The save handler of session_set_save_handler(). */

#define NXT_PHP_WORKER_SESSION_FUNCS                                          \
    (sizeof(((php_ps_globals *) 0)->mod_user_names) / sizeof(zval))

typedef struct {
    zval                     funcs[NXT_PHP_WORKER_SESSION_FUNCS];
    const ps_module          *default_mod;
#if (PHP_VERSION_ID >= 80600)
    nxt_bool_t               object_methods;
#endif
    nxt_bool_t               set;
} nxt_php_worker_session_t;

#endif


/*
 * The state of a process that runs a worker target.  The members that a
 * zend_catch sets, or that are read after a zend_try, are here in static
 * storage and not in locals: a local can lose its value when zend_try
 * returns through longjmp().
 */
typedef struct {
    nxt_php_target_t         *target;       /* NULL: a classic process */
    nxt_uint_t               index;         /* its index in nxt_php_targets */
    nxt_php_run_ctx_t        ctx;           /* SG(server_context) */

    zend_fcall_info          fci;           /* the handler of this call */
    zend_fcall_info_cache    fcc;

    zval                     error_handler; /* set_error_handler() */

    /* Before the request; NULL: not known. */
    zend_string              *ini[NXT_PHP_WORKER_INI];

#if (HAVE_PHP_SESSION)
    nxt_php_worker_session_t  session;
#endif

    nxt_unit_request_info_t  *parked;       /* FIFO of overflow requests */
    nxt_unit_request_info_t  **parked_tail;

    zend_long                *held;         /* bodies php://input reads */
    nxt_uint_t               nheld;
    nxt_uint_t               held_size;

    int                      display_errors;
    int                      exit_status;

    uint8_t                  called;        /* unit_handle_request() ran */
    uint8_t                  left;          /* it returned false */
    uint8_t                  in_call;       /* inside unit_handle_request() */
    uint8_t                  in_callback;   /* inside the libunit handler */
    uint8_t                  handled;       /* this call handled a request */
    uint8_t                  served;        /* this run handled a request */
    uint8_t                  quit;          /* the libunit context is off */
    uint8_t                  ended;         /* the script has ended */
    uint8_t                  bailout;       /* a zend_try caught a bailout */
    uint8_t                  alerted;       /* L4 was logged */
    uint8_t                  reports;       /* exceptions reported in a row */

    uint32_t                 restarts;      /* nxt_php_opcache_restarts seen */
} nxt_php_worker_t;


/* The most exceptions that nxt_php_worker_report_exception() reports. */
#define NXT_PHP_WORKER_REPORTS  4

#endif


#if NXT_PHP8
typedef int (*nxt_php_disable_t)(const char *p, size_t size);
#elif NXT_PHP7
typedef int (*nxt_php_disable_t)(char *p, size_t size);
#else
typedef int (*nxt_php_disable_t)(char *p, uint TSRMLS_DC);
#endif


static nxt_int_t nxt_php_setup(nxt_task_t *task, nxt_process_t *process,
    nxt_common_app_conf_t *conf);
static nxt_int_t nxt_php_start(nxt_task_t *task, nxt_process_data_t *data);
static void nxt_php_cleanup_targets(void);
static nxt_int_t nxt_php_set_target(nxt_task_t *task, nxt_php_target_t *target,
    nxt_conf_value_t *conf);
static nxt_int_t nxt_php_set_ini_path(nxt_task_t *task, nxt_str_t *path,
    char *workdir);
static void nxt_php_set_options(nxt_task_t *task, nxt_conf_value_t *options,
    int type);
static nxt_int_t nxt_php_alter_option(nxt_str_t *name, nxt_str_t *value,
    int type);
#ifdef NXT_PHP8
static void nxt_php_disable_functions(nxt_str_t *str);
#endif
#if (PHP_VERSION_ID < 80500)
static void nxt_php_disable(nxt_task_t *task, const char *type,
    nxt_str_t *value, char **ptr, nxt_php_disable_t disable);
#endif

static nxt_int_t nxt_php_dirname(const nxt_str_t *file, nxt_str_t *dir);
static nxt_bool_t nxt_php_path_is_under(const nxt_str_t *root,
    const nxt_str_t *path);
nxt_inline u_char *nxt_realpath(const void *c);

static nxt_int_t nxt_php_do_301(nxt_unit_request_info_t *req);
static nxt_int_t nxt_php_handle_fs_err(nxt_unit_request_info_t *req);

static void nxt_php_request_handler(nxt_unit_request_info_t *req);
static void nxt_php_dynamic_request(nxt_php_run_ctx_t *ctx,
    nxt_unit_request_t *r);
#if (PHP_VERSION_ID < 70400)
static void nxt_zend_stream_init_fp(zend_file_handle *handle, FILE *fp,
    const char *filename);
#endif
static void nxt_php_set_request_info(nxt_php_run_ctx_t *ctx,
    nxt_unit_request_t *r);
static void nxt_php_forget_request_info(void);
static void nxt_php_execute(nxt_php_run_ctx_t *ctx, nxt_unit_request_t *r);
nxt_inline void nxt_php_vcwd_chdir(nxt_unit_request_info_t *req, u_char *dir);

static int nxt_php_startup(sapi_module_struct *sapi_module);
static int nxt_php_send_headers(sapi_headers_struct *sapi_headers TSRMLS_DC);
static void *nxt_php_hash_str_find_ptr(const HashTable *ht,
    const nxt_str_t *str);
static char *nxt_php_read_cookies(TSRMLS_D);
static void nxt_php_set_sptr(nxt_unit_request_info_t *req, nxt_uint_t var,
    nxt_unit_sptr_t *v, uint32_t len, zval *track_vars_array TSRMLS_DC);
static void nxt_php_set_field(nxt_unit_request_info_t *req, const char *name,
    nxt_unit_sptr_t *v, uint32_t len, zval *track_vars_array TSRMLS_DC);
nxt_inline void nxt_php_set_str(nxt_unit_request_info_t *req, nxt_uint_t var,
    nxt_str_t *s, zval *track_vars_array TSRMLS_DC);
static void nxt_php_set_cstr(nxt_unit_request_info_t *req, nxt_uint_t var,
    const char *str, uint32_t len, zval *track_vars_array TSRMLS_DC);
nxt_inline void nxt_php_register(nxt_uint_t var, const char *str, size_t len,
    zval *track_vars_array TSRMLS_DC);
void nxt_php_register_variables(zval *track_vars_array TSRMLS_DC);
#if NXT_PHP8
static void nxt_php_log_message(const char *message, int syslog_type_int);
#else
#ifdef NXT_HAVE_PHP_LOG_MESSAGE_WITH_SYSLOG_TYPE
static void nxt_php_log_message(char *message, int syslog_type_int);
#else
static void nxt_php_log_message(char *message TSRMLS_DC);
#endif
#endif

#ifdef NXT_PHP7
static size_t nxt_php_unbuffered_write(const char *str,
    size_t str_length TSRMLS_DC);
static size_t nxt_php_read_post(char *buffer, size_t count_bytes TSRMLS_DC);
#else
static int nxt_php_unbuffered_write(const char *str, uint str_length TSRMLS_DC);
static int nxt_php_read_post(char *buffer, uint count_bytes TSRMLS_DC);
#endif
static void nxt_php_flush(void *server_context);

#if (NXT_PHP_WORKER)
static int nxt_php_worker_run(void);
static int nxt_php_worker_script(void);
static void nxt_php_worker_request_handler(nxt_unit_request_info_t *req);
static void nxt_php_worker_close_handler(nxt_unit_request_info_t *req);
static void nxt_php_worker_quit_handler(nxt_unit_ctx_t *ctx);
static void nxt_php_worker_request(nxt_unit_request_info_t *req);
static void nxt_php_worker_activate(nxt_unit_request_info_t *req);
static void nxt_php_worker_request_startup(nxt_unit_request_info_t *req);
static void nxt_php_worker_deactivate(void);
static void nxt_php_worker_request_info(nxt_unit_request_info_t *req);
static void nxt_php_worker_import_globals(void);
static nxt_bool_t nxt_php_worker_release_globals_once(void);
static void nxt_php_worker_release_bodies(php_stream *body);
static zend_long nxt_php_worker_body_handle(php_stream *body);
static nxt_bool_t nxt_php_worker_release_body(zend_long handle);
static void nxt_php_worker_report_exception(void);
static void nxt_php_worker_forget_request(void);
static void nxt_php_worker_modules_shutdown(void);
static void nxt_php_worker_module_shutdown(zend_module_entry *module);
static void nxt_php_worker_sid_reset(void);
static void nxt_php_worker_url_scanner_reset(url_adapt_state_ex_t *state);
static void nxt_php_worker_park(nxt_unit_request_info_t *req);
static nxt_unit_request_info_t *nxt_php_worker_unpark(void);
static zend_long nxt_php_worker_max_execution_time(void);
static void nxt_php_worker_ini_save(void);
static void nxt_php_worker_ini_restore(nxt_bool_t restore);
#if (HAVE_PHP_SESSION)
static php_ps_globals *nxt_php_worker_session_globals(void);
#endif
static void nxt_php_worker_session_save(void);
static void nxt_php_worker_session_restore(void);
static void nxt_php_worker_session_release(void);
static void nxt_php_worker_add_response_header(sapi_header_struct *h,
    zval *return_value);
#endif


#ifdef NXT_PHP7
#if (PHP_VERSION_ID < 70200)
ZEND_BEGIN_ARG_WITH_RETURN_TYPE_INFO_EX(arginfo_fastcgi_finish_request, 0, 0,
                                        _IS_BOOL, NULL, 0)
#else
ZEND_BEGIN_ARG_WITH_RETURN_TYPE_INFO_EX(arginfo_fastcgi_finish_request, 0, 0,
                                        _IS_BOOL, 0)
#endif
#else /* PHP5 */
ZEND_BEGIN_ARG_INFO_EX(arginfo_fastcgi_finish_request, 0, 0, 0)
#endif
ZEND_END_ARG_INFO()

ZEND_FUNCTION(fastcgi_finish_request);

#if (NXT_PHP_WORKER)

ZEND_BEGIN_ARG_WITH_RETURN_TYPE_INFO_EX(arginfo_unit_handle_request, 0, 1,
                                        _IS_BOOL, 0)
    ZEND_ARG_TYPE_INFO(0, handler, IS_CALLABLE, 0)
ZEND_END_ARG_INFO()

ZEND_BEGIN_ARG_WITH_RETURN_TYPE_INFO_EX(arginfo_unit_is_worker, 0, 0,
                                        _IS_BOOL, 0)
ZEND_END_ARG_INFO()

ZEND_BEGIN_ARG_WITH_RETURN_TYPE_INFO_EX(arginfo_unit_request_headers, 0, 0,
                                        IS_ARRAY, 0)
ZEND_END_ARG_INFO()

ZEND_BEGIN_ARG_WITH_RETURN_TYPE_INFO_EX(arginfo_unit_reset_statics, 0, 1,
                                        IS_LONG, 0)
    ZEND_ARG_TYPE_INFO(0, prefixes, IS_ARRAY, 0)
    ZEND_ARG_TYPE_INFO_WITH_DEFAULT_VALUE(0, keep, IS_ARRAY, 0, "[]")
ZEND_END_ARG_INFO()

ZEND_BEGIN_ARG_WITH_RETURN_TYPE_MASK_EX(arginfo_unit_response_headers, 0, 0,
                                        MAY_BE_ARRAY|MAY_BE_BOOL)
ZEND_END_ARG_INFO()

ZEND_FUNCTION(unit_handle_request);
ZEND_FUNCTION(unit_is_worker);
ZEND_FUNCTION(unit_request_headers);
ZEND_FUNCTION(unit_response_headers);
ZEND_FUNCTION(unit_reset_statics);

#endif

/* PHP extension functions */
static const zend_function_entry  nxt_php_ext_functions[] = {
    ZEND_FE(fastcgi_finish_request, arginfo_fastcgi_finish_request)
#if (NXT_PHP_WORKER)
    ZEND_FALIAS(unit_finish_request, fastcgi_finish_request,
                arginfo_fastcgi_finish_request)
    ZEND_FE(unit_handle_request, arginfo_unit_handle_request)
    ZEND_FE(unit_is_worker, arginfo_unit_is_worker)
    ZEND_FE(unit_request_headers, arginfo_unit_request_headers)
    ZEND_FE(unit_response_headers, arginfo_unit_response_headers)
    ZEND_FE(unit_reset_statics, arginfo_unit_reset_statics)
#endif
    ZEND_FE_END
};

#if (NXT_PHP_WORKER)
static nxt_php_worker_t  nxt_php_worker;

#if (PHP_VERSION_ID >= 80400)
#define NXT_PHP_OPCACHE_RESTART  1

/*
 * OPcache restarts its cache only when no process is inside a PHP request,
 * and a worker never leaves its request.  So the restarts that OPcache asked
 * for are counted in memory that the processes of the application share, and
 * each worker leaves its script after it has seen a new one.
 */
static uint32_t  *nxt_php_opcache_restarts;
static void      (*nxt_php_opcache_hook)(int reason);

static void nxt_php_opcache_restart_hook(int reason);
static nxt_bool_t nxt_php_opcache_restart_pending(void);
#endif
#endif

zend_auto_global  *nxt_php_server_ag;


/* The $_SERVER entries with a fixed name. */
enum {
    NXT_PHP_SERVER_SOFTWARE = 0,
    NXT_PHP_SERVER_PROTOCOL,
    NXT_PHP_PHP_SELF,
    NXT_PHP_PATH_INFO,
    NXT_PHP_SCRIPT_NAME,
    NXT_PHP_SCRIPT_FILENAME,
    NXT_PHP_DOCUMENT_ROOT,
    NXT_PHP_UNIT_REWRITTEN_PATH,
    NXT_PHP_REQUEST_METHOD,
    NXT_PHP_REQUEST_URI,
    NXT_PHP_QUERY_STRING,
    NXT_PHP_REMOTE_ADDR,
    NXT_PHP_SERVER_ADDR,
    NXT_PHP_SERVER_NAME,
    NXT_PHP_SERVER_PORT,
    NXT_PHP_HTTPS,
    NXT_PHP_CONTENT_LENGTH,
    NXT_PHP_CONTENT_TYPE,
    NXT_PHP_SERVER_NVARS,
};


static const nxt_str_t  nxt_php_server_names[NXT_PHP_SERVER_NVARS] = {
    [NXT_PHP_SERVER_SOFTWARE] = nxt_string("SERVER_SOFTWARE"),
    [NXT_PHP_SERVER_PROTOCOL] = nxt_string("SERVER_PROTOCOL"),
    [NXT_PHP_PHP_SELF] = nxt_string("PHP_SELF"),
    [NXT_PHP_PATH_INFO] = nxt_string("PATH_INFO"),
    [NXT_PHP_SCRIPT_NAME] = nxt_string("SCRIPT_NAME"),
    [NXT_PHP_SCRIPT_FILENAME] = nxt_string("SCRIPT_FILENAME"),
    [NXT_PHP_DOCUMENT_ROOT] = nxt_string("DOCUMENT_ROOT"),
    [NXT_PHP_UNIT_REWRITTEN_PATH] = nxt_string("UNIT_REWRITTEN_PATH"),
    [NXT_PHP_REQUEST_METHOD] = nxt_string("REQUEST_METHOD"),
    [NXT_PHP_REQUEST_URI] = nxt_string("REQUEST_URI"),
    [NXT_PHP_QUERY_STRING] = nxt_string("QUERY_STRING"),
    [NXT_PHP_REMOTE_ADDR] = nxt_string("REMOTE_ADDR"),
    [NXT_PHP_SERVER_ADDR] = nxt_string("SERVER_ADDR"),
    [NXT_PHP_SERVER_NAME] = nxt_string("SERVER_NAME"),
    [NXT_PHP_SERVER_PORT] = nxt_string("SERVER_PORT"),
    [NXT_PHP_HTTPS] = nxt_string("HTTPS"),
    [NXT_PHP_CONTENT_LENGTH] = nxt_string("CONTENT_LENGTH"),
    [NXT_PHP_CONTENT_TYPE] = nxt_string("CONTENT_TYPE"),
};


#if NXT_PHP8

/*
 * The fixed names and the two fixed values are interned in MINIT.  An
 * entry that this module registers itself then needs no copy, scan, hash
 * or free of its name.  With the filter extension, that is SERVER_SOFTWARE,
 * PHP_SELF, PATH_INFO, SCRIPT_NAME, SCRIPT_FILENAME, DOCUMENT_ROOT,
 * UNIT_REWRITTEN_PATH and HTTPS; the filter registers the other entries
 * itself.  Interned strings are immutable: a script that writes to such an
 * entry replaces the value in its own $_SERVER and does not change the
 * shared string.
 */
static zend_string  *nxt_php_server_keys[NXT_PHP_SERVER_NVARS];
static zend_string  *nxt_php_server_software;
static zend_string  *nxt_php_https_on;

/*
 * A bound for the $_SERVER size hint.  The field count comes from the
 * router; the hint must not depend on it without a limit.
 */
#define NXT_PHP_SERVER_FIELDS_HINT  512


static PHP_MINIT_FUNCTION(unit)
{
    nxt_uint_t       i;
    const nxt_str_t  *name;

    for (i = 0; i < NXT_PHP_SERVER_NVARS; i++) {
        name = &nxt_php_server_names[i];

        nxt_php_server_keys[i] = zend_string_init_interned(
                                     (const char *) name->start,
                                     name->length, 1);
    }

    nxt_php_server_software = zend_string_init_interned(
                                  (const char *) nxt_server.start,
                                  nxt_server.length, 1);

    nxt_php_https_on = zend_string_init_interned("on", nxt_length("on"), 1);

    return SUCCESS;
}

#endif


static zend_module_entry  nxt_php_unit_module = {
    STANDARD_MODULE_HEADER,
    "unit",
    nxt_php_ext_functions,       /* function table */
#if NXT_PHP8
    PHP_MINIT(unit),             /* initialization */
#else
    NULL,                        /* initialization */
#endif
    NULL,                        /* shutdown */
    NULL,                        /* request initialization */
    NULL,                        /* request shutdown */
    NULL,                        /* information */
    NXT_VERSION,
    STANDARD_MODULE_PROPERTIES
};


PHP_FUNCTION(fastcgi_finish_request)
{
    zend_auto_global   *ag;
    nxt_php_run_ctx_t  *ctx;

    if (nxt_slow_path(zend_parse_parameters_none() == FAILURE)) {
#ifdef NXT_PHP8
        RETURN_THROWS();
#else
        return;
#endif
    }

    ctx = SG(server_context);

    if (nxt_slow_path(ctx == NULL || ctx->req == NULL)) {
        RETURN_FALSE;
    }

#ifdef NXT_PHP7
    php_output_end_all();
    php_header();
#else
#ifdef PHP_OUTPUT_NEWAPI
    php_output_end_all(TSRMLS_C);
#else
    php_end_ob_buffers(1 TSRMLS_CC);
#endif

    php_header(TSRMLS_C);
#endif

    ag = nxt_php_server_ag;

    if (ag->armed) {
#ifdef NXT_PHP7
        ag->armed = ag->auto_global_callback(ag->name);
#else
        ag->armed = ag->auto_global_callback(ag->name, ag->name_len TSRMLS_CC);
#endif
    }

    /*
     * Detached, not plain done: the script keeps running after this returns.
     * Without telling the router that, the worker is counted idle from here
     * -- its slot goes back to "processes": {"max"} and its idle timer can
     * reap a process that is still executing.  libunit reports the work
     * finished by itself when this request handler returns, which covers the
     * exit() and fatal paths as well as an ordinary return.
     *
     * A worker runs its handler inside the request handler too, except for
     * a request that it took from the parked FIFO (nxt_php_worker_park()).
     * That handler runs after the libunit request handler has returned, so
     * nothing would report the end of the detached work: the request is
     * done plainly, and the router counts the worker idle while the handler
     * finishes, as it does for the code between two requests.
     */

#if (NXT_PHP_WORKER)
    if (nxt_php_worker.target != NULL && !nxt_php_worker.in_callback) {
        nxt_unit_request_done(ctx->req, NXT_UNIT_OK);

    } else
#endif
    {
        nxt_unit_request_done_detached(ctx->req, NXT_UNIT_OK);
    }

    ctx->req = NULL;
    ctx->cookie = NULL;

    nxt_php_forget_request_info();

    PG(connection_status) = PHP_CONNECTION_ABORTED;
#ifdef NXT_PHP7
    php_output_set_status(PHP_OUTPUT_DISABLED);
#else
#ifdef PHP_OUTPUT_NEWAPI
    php_output_set_status(PHP_OUTPUT_DISABLED TSRMLS_CC);
#else
    php_output_set_status(0 TSRMLS_CC);
#endif
#endif

    RETURN_TRUE;
}


/*
 * Designated initializers: only the members the module sets are listed, the
 * rest are zero.  PHP adds and removes members of sapi_module_struct (8.7
 * removed terminate_process, get_fd, force_http_10, get_target_uid and
 * get_target_gid), and a positional list then shifts every member after the
 * change; without -Werror that is a silent mismatch.  A removed member that
 * is named here fails to compile instead.
 */
static sapi_module_struct  nxt_php_sapi_module =
{
    .name                      = (char *) "cli-server",
    .pretty_name               = (char *) "unit",

    .startup                   = nxt_php_startup,
    .shutdown                  = php_module_shutdown_wrapper,

    .ub_write                  = nxt_php_unbuffered_write,
    .flush                     = nxt_php_flush,

    .sapi_error                = php_error,

    .send_headers              = nxt_php_send_headers,

    .read_post                 = nxt_php_read_post,
    .read_cookies              = nxt_php_read_cookies,

    .register_server_variables = nxt_php_register_variables,
    .log_message               = nxt_php_log_message,

#ifdef NXT_HAVE_PHP_IGNORE_CWD
    .php_ini_ignore_cwd        = 1,
#endif
};


static uint32_t  compat[] = {
    NXT_VERNUM, NXT_DEBUG,
};


NXT_EXPORT nxt_app_module_t  nxt_app_module = {
    sizeof(compat),
    compat,
    nxt_string("php"),
    PHP_VERSION,
    NXT_PHP_MOUNTS,
    NXT_PHP_NMOUNTS,
    nxt_php_setup,
    nxt_php_start,
};


static nxt_php_target_t  *nxt_php_targets;
static nxt_uint_t        nxt_php_targets_count;

static nxt_unit_ctx_t    *nxt_php_unit_ctx;

#if defined(ZTS) && (PHP_VERSION_ID < 70400)
static void              ***tsrm_ls;
#endif


static nxt_int_t
nxt_php_setup(nxt_task_t *task, nxt_process_t *process,
    nxt_common_app_conf_t *conf)
{
    nxt_str_t           ini_path;
    nxt_int_t           ret;
    nxt_conf_value_t    *value;
    nxt_php_app_conf_t  *c;

    static const nxt_str_t  file_str = nxt_string("file");
    static const nxt_str_t  user_str = nxt_string("user");
    static const nxt_str_t  admin_str = nxt_string("admin");

    c = &conf->u.php;

#ifdef ZTS

#if (PHP_VERSION_ID >= 70400)
    php_tsrm_startup();
#else
    tsrm_startup(1, 1, 0, NULL);
    tsrm_ls = ts_resource(0);
#endif

#endif

#if defined(NXT_PHP7) && defined(ZEND_SIGNALS)

#if (NXT_ZEND_SIGNAL_STARTUP)
    zend_signal_startup();
#elif defined(ZTS)
#error PHP is built with thread safety and broken signals.
#endif

#endif

    sapi_startup(&nxt_php_sapi_module);

    if (c->options != NULL) {
        value = nxt_conf_get_object_member(c->options, &file_str, NULL);

        if (value != NULL) {
            nxt_conf_get_string(value, &ini_path);

            ret = nxt_php_set_ini_path(task, &ini_path,
                                       conf->working_directory);

            if (nxt_slow_path(ret != NXT_OK)) {
                return NXT_ERROR;
            }
        }
    }

#if (NXT_PHP_OPCACHE_RESTART)
    nxt_php_opcache_restarts = mmap(NULL, sizeof(uint32_t),
                                    PROT_READ | PROT_WRITE,
                                    MAP_SHARED | MAP_ANON, -1, 0);
    if (nxt_slow_path(nxt_php_opcache_restarts == MAP_FAILED)) {
        nxt_php_opcache_restarts = NULL;

    } else {
        nxt_php_opcache_hook = zend_accel_schedule_restart_hook;
        zend_accel_schedule_restart_hook = nxt_php_opcache_restart_hook;
    }
#endif

    if (nxt_slow_path(nxt_php_startup(&nxt_php_sapi_module) == FAILURE)) {
        nxt_alert(task, "failed to initialize SAPI module and extension");
        return NXT_ERROR;
    }

    if (c->options != NULL) {
        value = nxt_conf_get_object_member(c->options, &admin_str, NULL);
        nxt_php_set_options(task, value, ZEND_INI_SYSTEM);

        value = nxt_conf_get_object_member(c->options, &user_str, NULL);
        nxt_php_set_options(task, value, ZEND_INI_USER);
    }

#ifdef NXT_PHP7
    nxt_php_server_ag = zend_hash_str_find_ptr(CG(auto_globals), "_SERVER",
                                               nxt_length("_SERVER"));
#else
    zend_hash_quick_find(CG(auto_globals), "_SERVER", sizeof("_SERVER"),
                         zend_hash_func("_SERVER", sizeof("_SERVER")),
                         (void **) &nxt_php_server_ag);
#endif
    if (nxt_slow_path(nxt_php_server_ag == NULL)) {
        nxt_alert(task, "failed to find $_SERVER auto global");
        return NXT_ERROR;
    }

    return NXT_OK;
}


static nxt_int_t
nxt_php_start(nxt_task_t *task, nxt_process_data_t *data)
{
#if (NXT_PHP_WORKER)
    int                    status;
#endif
    uint32_t               next;
    nxt_int_t              ret;
    nxt_str_t              name;
    nxt_uint_t             n;
    nxt_unit_ctx_t         *unit_ctx;
    nxt_unit_init_t        php_init;
    nxt_conf_value_t       *value;
    nxt_php_app_conf_t     *c;
    nxt_common_app_conf_t  *conf;

    conf = data->app;
    c = &conf->u.php;

#if (PHP_VERSION_ID >= 80500)
    /*
     * The worker is a fork() of the prototype process, which ran
     * php_module_startup() in nxt_php_setup().  Every forking PHP SAPI
     * (fpm, cgi, apache2handler, litespeed, the cli server) calls
     * php_child_init() in the child after the fork; the module did not.
     *
     * Since PHP 8.5 php_child_init() gives the child its own Zend MM heap
     * key (a release build inherits the prototype's key stream otherwise,
     * so every worker of an application shares one deterministic sequence;
     * a debug build aborts at the end of the first request on the
     * "heap was re-used ... after a fork" assertion).  From PHP 8.7 it also
     * runs the modules' child_init handlers, such as the session GC seed.
     * The max_execution_time timer does not need it: init_executor()
     * re-creates the timer on every request.
     */
    php_child_init();
#endif

    n = (c->targets != NULL) ? nxt_conf_object_members_count(c->targets) : 1;

    nxt_php_targets = nxt_zalloc(sizeof(nxt_php_target_t) * n);
    if (nxt_slow_path(nxt_php_targets == NULL)) {
        return NXT_ERROR;
    }

    nxt_php_targets_count = n;

    if (c->targets != NULL) {
        next = 0;

        for (n = 0; /* void */; n++) {
            value = nxt_conf_next_object_member(c->targets, &name, &next);
            if (value == NULL) {
                break;
            }

            ret = nxt_php_set_target(task, &nxt_php_targets[n], value);
            if (nxt_slow_path(ret != NXT_OK)) {
                goto fail;
            }
        }

    } else {
        ret = nxt_php_set_target(task, &nxt_php_targets[0], conf->self);
        if (nxt_slow_path(ret != NXT_OK)) {
            goto fail;
        }
    }

    ret = nxt_unit_default_init(task, &php_init, conf);
    if (nxt_slow_path(ret != NXT_OK)) {
        nxt_alert(task, "nxt_unit_default_init() failed");
        goto fail;
    }

    php_init.callbacks.request_handler = nxt_php_request_handler;

#if (NXT_PHP_WORKER)
    /* Validation refuses a second worker target first. */
    for (n = 0; n < nxt_php_targets_count; n++) {
        if (!nxt_php_targets[n].worker) {
            continue;
        }

        if (nxt_slow_path(nxt_php_worker.target != NULL)) {
            nxt_alert(task, "PHP application has more than one worker target");
            goto fail;
        }

        nxt_php_worker.target = &nxt_php_targets[n];
        nxt_php_worker.index = n;
        nxt_php_worker.parked_tail = &nxt_php_worker.parked;
    }

    if (nxt_php_worker.target != NULL) {
        php_init.callbacks.request_handler = nxt_php_worker_request_handler;
        php_init.callbacks.close_handler = nxt_php_worker_close_handler;
        php_init.callbacks.quit = nxt_php_worker_quit_handler;

        /* req->data is the link of the parked FIFO. */
        php_init.request_data_size = sizeof(nxt_unit_request_info_t *);
    }
#endif

    unit_ctx = nxt_unit_init(&php_init);
    if (nxt_slow_path(unit_ctx == NULL)) {
        goto fail;
    }

    nxt_php_unit_ctx = unit_ctx;

#if (NXT_PHP_WORKER)
    /*
     * The worker script runs instead of nxt_unit_run().  It ends when the
     * context goes offline, or by itself.  nxt_unit_done() fails a request
     * that libunit still holds then.
     */
    if (nxt_php_worker.target != NULL) {
        status = nxt_php_worker_run();

        nxt_unit_done(nxt_php_unit_ctx);
        nxt_php_cleanup_targets();

        exit(status);
    }
#endif

    nxt_unit_run(nxt_php_unit_ctx);
    nxt_unit_done(nxt_php_unit_ctx);

    /* Clean up allocated memory before exit */
    nxt_php_cleanup_targets();

    exit(0);

    return NXT_OK;

fail:

    nxt_php_cleanup_targets();

    return NXT_ERROR;
}


static u_char  nxt_php_index_default[] = "index.php";


static nxt_int_t
nxt_php_set_target(nxt_task_t *task, nxt_php_target_t *target,
    nxt_conf_value_t *conf)
{
    u_char            *tmp, *p;
    nxt_str_t         str;
    nxt_int_t         ret;
    nxt_conf_value_t  *value;

    static const nxt_str_t  root_str = nxt_string("root");
    static const nxt_str_t  script_str = nxt_string("script");
    static const nxt_str_t  index_str = nxt_string("index");
    static const nxt_str_t  worker_str = nxt_string("worker");

    /* Validation lets only a boolean through; absent means false. */
    value = nxt_conf_get_object_member(conf, &worker_str, NULL);
    if (value != NULL && nxt_conf_type(value) == NXT_CONF_BOOLEAN) {
        target->worker = nxt_conf_get_boolean(value);
    }

    value = nxt_conf_get_object_member(conf, &root_str, NULL);

    nxt_conf_get_string(value, &str);

    tmp = nxt_malloc(str.length + 1);
    if (nxt_slow_path(tmp == NULL)) {
        return NXT_ERROR;
    }

    p = tmp;

    p = nxt_cpymem(p, str.start, str.length);
    *p = '\0';

    p = nxt_realpath(tmp);
    if (nxt_slow_path(p == NULL)) {
        nxt_alert(task, "root realpath(%s) failed %E", tmp, nxt_errno);
        nxt_free(tmp);
        return NXT_ERROR;
    }

    nxt_free(tmp);

    target->root.length = nxt_strlen(p);
    target->root.start = p;

    while (target->root.length > 0
           && target->root.start[target->root.length - 1] == '/')
    {
        target->root.length--;
    }

    target->root.start[target->root.length] = '\0';

    value = nxt_conf_get_object_member(conf, &script_str, NULL);

    if (value != NULL) {
        nxt_conf_get_string(value, &str);

        while (str.length > 0 && str.start[0] == '/') {
            str.length--;
            str.start++;
        }

        tmp = nxt_malloc(target->root.length + 1 + str.length + 1);
        if (nxt_slow_path(tmp == NULL)) {
            goto fail;
        }

        p = tmp;

        p = nxt_cpymem(p, target->root.start, target->root.length);
        *p++ = '/';

        p = nxt_cpymem(p, str.start, str.length);
        *p = '\0';

        p = nxt_realpath(tmp);
        if (nxt_slow_path(p == NULL)) {
            nxt_alert(task, "script realpath(%s) failed %E", tmp, nxt_errno);
            nxt_free(tmp);
            goto fail;
        }

        nxt_free(tmp);

        target->script_filename.length = nxt_strlen(p);
        target->script_filename.start = p;

        if (!nxt_php_path_is_under(&target->root, &target->script_filename)) {
            nxt_alert(task, "script is not under php root");
            nxt_free(p);
            nxt_str_null(&target->script_filename);
            goto fail;
        }

        ret = nxt_php_dirname(&target->script_filename,
                              &target->script_dirname);
        if (nxt_slow_path(ret != NXT_OK)) {
            nxt_free(target->script_filename.start);
            nxt_str_null(&target->script_filename);
            nxt_str_null(&target->script_dirname);
            goto fail;
        }

        target->script_name.length = target->script_filename.length
                                     - target->root.length;
        target->script_name.start = target->script_filename.start
                                    + target->root.length;

    } else {
        value = nxt_conf_get_object_member(conf, &index_str, NULL);

        if (value != NULL) {
            nxt_conf_get_string(value, &str);

            tmp = nxt_malloc(str.length + 1);
            if (nxt_slow_path(tmp == NULL)) {
                goto fail;
            }

            nxt_memcpy(tmp, str.start, str.length);
            tmp[str.length] = '\0';

            target->index.length = str.length;
            target->index.start = tmp;

        } else {
            target->index.start = nxt_php_index_default;
            target->index.length = sizeof("index.php") - 1;
        }
    }

    /*
     * Validation refuses both cases first.  The check is repeated because a
     * stored configuration can meet another PHP module after an upgrade or
     * a downgrade.
     */
    if (target->worker) {
#if (NXT_PHP_WORKER)
        if (target->script_filename.length == 0) {
            nxt_alert(task, "PHP worker target needs a \"script\"");
            goto fail;
        }
#else
        nxt_alert(task, "PHP worker mode needs PHP 8.1 or later");
        goto fail;
#endif
    }

    return NXT_OK;

fail:

    nxt_free(target->root.start);
    nxt_str_null(&target->root);

    return NXT_ERROR;
}


static void
nxt_php_cleanup_targets(void)
{
    nxt_uint_t  i;

    if (nxt_php_targets == NULL) {
        return;
    }

    for (i = 0; i < nxt_php_targets_count; i++) {
        nxt_php_target_t *target = &nxt_php_targets[i];

        /* Free root (allocated by nxt_realpath) */
        if (target->root.start != NULL) {
            nxt_free(target->root.start);
        }

        /* Free script_filename (allocated by nxt_realpath) */
        if (target->script_filename.start != NULL) {
            nxt_free(target->script_filename.start);
        }

        /* Free script_dirname (allocated by nxt_php_dirname) */
        if (target->script_dirname.start != NULL) {
            nxt_free(target->script_dirname.start);
        }

        /* Free index if it was heap-allocated (not the static default) */
        if (target->index.start != NULL &&
            target->index.start != nxt_php_index_default) {
            nxt_free(target->index.start);
        }
    }

    nxt_free(nxt_php_targets);
    nxt_php_targets = NULL;
    nxt_php_targets_count = 0;
}


static nxt_int_t
nxt_php_set_ini_path(nxt_task_t *task, nxt_str_t *ini_path, char *workdir)
{
    size_t  wdlen;
    u_char  *p, *start;

    if (ini_path->start[0] == '/' || workdir == NULL) {
        p = nxt_malloc(ini_path->length + 1);
        if (nxt_slow_path(p == NULL)) {
            return NXT_ERROR;
        }

        start = p;

    } else {
        wdlen = nxt_strlen(workdir);

        p = nxt_malloc(wdlen + ini_path->length + 2);
        if (nxt_slow_path(p == NULL)) {
            return NXT_ERROR;
        }

        start = p;

        p = nxt_cpymem(p, workdir, wdlen);

        if (workdir[wdlen - 1] != '/') {
            *p++ = '/';
        }
    }

    p = nxt_cpymem(p, ini_path->start, ini_path->length);
    *p = '\0';

    nxt_php_sapi_module.php_ini_path_override = (char *) start;

    return NXT_OK;
}


static void
nxt_php_set_options(nxt_task_t *task, nxt_conf_value_t *options, int type)
{
    uint32_t          next;
    nxt_str_t         name, value;
    nxt_conf_value_t  *value_obj;

    if (options != NULL) {
        next = 0;

        for ( ;; ) {
            value_obj = nxt_conf_next_object_member(options, &name, &next);
            if (value_obj == NULL) {
                break;
            }

            nxt_conf_get_string(value_obj, &value);

            if (nxt_php_alter_option(&name, &value, type) != NXT_OK) {
                nxt_log(task, NXT_LOG_ERR,
                        "setting PHP option \"%V: %V\" failed", &name, &value);
                continue;
            }

            if (nxt_str_eq(&name, "disable_functions", 17)) {
#ifdef NXT_PHP8
                nxt_php_disable_functions(&value);
#else
                nxt_php_disable(task, "function", &value,
                                &PG(disable_functions),
                                zend_disable_function);
#endif
                continue;
            }

            if (nxt_str_eq(&name, "disable_classes", 15)) {
#if (PHP_VERSION_ID < 80500)
                nxt_php_disable(task, "class", &value,
                                &PG(disable_classes),
                                zend_disable_class);
#endif
                continue;
            }
        }
    }
}


#ifdef NXT_PHP7

static nxt_int_t
nxt_php_alter_option(nxt_str_t *name, nxt_str_t *value, int type)
{
    zend_string     *zs;
    zend_ini_entry  *ini_entry;

    ini_entry = nxt_php_hash_str_find_ptr(EG(ini_directives), name);
    if (nxt_slow_path(ini_entry == NULL)) {
        return NXT_ERROR;
    }

    /* PHP exits on memory allocation errors. */
    zs = zend_string_init((char *) value->start, value->length, 1);

    if (ini_entry->on_modify
        && ini_entry->on_modify(ini_entry, zs, ini_entry->mh_arg1,
                                ini_entry->mh_arg2, ini_entry->mh_arg3,
                                ZEND_INI_STAGE_ACTIVATE)
           != SUCCESS)
    {
        zend_string_release(zs);
        return NXT_ERROR;
    }

    ini_entry->value = zs;
    ini_entry->modifiable = type;

    return NXT_OK;
}

#else  /* PHP 5. */

static nxt_int_t
nxt_php_alter_option(nxt_str_t *name, nxt_str_t *value, int type)
{
    char            *cstr;
    zend_ini_entry  *ini_entry;

    ini_entry = nxt_php_hash_str_find_ptr(EG(ini_directives), name);
    if (nxt_slow_path(ini_entry == NULL)) {
        return NXT_ERROR;
    }

    cstr = nxt_malloc(value->length + 1);
    if (nxt_slow_path(cstr == NULL)) {
        return NXT_ERROR;
    }

    nxt_memcpy(cstr, value->start, value->length);
    cstr[value->length] = '\0';

    if (ini_entry->on_modify
        && ini_entry->on_modify(ini_entry, cstr, value->length,
                                ini_entry->mh_arg1, ini_entry->mh_arg2,
                                ini_entry->mh_arg3, ZEND_INI_STAGE_ACTIVATE
                                TSRMLS_CC)
           != SUCCESS)
    {
        nxt_free(cstr);
        return NXT_ERROR;
    }

    ini_entry->value = cstr;
    ini_entry->value_length = value->length;
    ini_entry->modifiable = type;

    return NXT_OK;
}

#endif


#ifdef NXT_PHP8

static void
nxt_php_disable_functions(nxt_str_t *str)
{
    char  *p;

    p = nxt_malloc(str->length + 1);
    if (nxt_slow_path(p == NULL)) {
        return;
    }

    nxt_memcpy(p, str->start, str->length);
    p[str->length] = '\0';

    zend_disable_functions(p);

    nxt_free(p);
}

#endif


#if (PHP_VERSION_ID < 80500)
static void
nxt_php_disable(nxt_task_t *task, const char *type, nxt_str_t *value,
    char **ptr, nxt_php_disable_t disable)
{
    char  c, *p, *start;

    p = nxt_malloc(value->length + 1);
    if (nxt_slow_path(p == NULL)) {
        return;
    }

    /*
     * PHP frees this memory on module shutdown.
     * See core_globals_dtor() for details.
     */
    *ptr = p;

    nxt_memcpy(p, value->start, value->length);
    p[value->length] = '\0';

    start = p;

    do {
        c = *p;

        if (c == ' ' || c == ',' || c == '\0') {

            if (p != start) {
                *p = '\0';

#ifdef NXT_PHP7
                if (disable(start, p - start)
#else
                if (disable(start, p - start TSRMLS_CC)
#endif
                    != SUCCESS)
                {
                    nxt_log(task, NXT_LOG_ERR,
                            "PHP: failed to disable \"%s\": no such %s",
                            start, type);
                }
            }

            start = p + 1;
        }

        p++;

    } while (c != '\0');
}
#endif


static nxt_int_t
nxt_php_dirname(const nxt_str_t *file, nxt_str_t *dir)
{
    size_t  length;

    if (file->length == 0 || file->start[0] != '/') {
        nxt_unit_alert(NULL, "php_dirname: invalid file name "
                       "(not starts from '/')");
        return NXT_ERROR;
    }

    length = file->length;

    while (file->start[length - 1] != '/') {
        length--;
    }

    dir->length = length;
    dir->start = nxt_malloc(length + 1);
    if (nxt_slow_path(dir->start == NULL)) {
        return NXT_ERROR;
    }

    nxt_memcpy(dir->start, file->start, length);

    dir->start[length] = '\0';

    return NXT_OK;
}


/*
 * Checks that "path" names something below "root": "root", then '/', then
 * at least one more byte.  A plain prefix test would accept "/srv/app2/x.php"
 * for the root "/srv/app".  It would also accept the root itself.
 *
 * Both paths come from realpath(), so they are absolute and have no "."
 * or ".." components, no symbolic links and no repeated or trailing '/'.
 * The root "/" is trimmed to length 0.  Every absolute path except "/"
 * itself is below that root.
 */

static nxt_bool_t
nxt_php_path_is_under(const nxt_str_t *root, const nxt_str_t *path)
{
    return path->length > root->length
           && path->length - root->length >= 2
           && path->start[root->length] == '/'
           && (root->length == 0
               || memcmp(path->start, root->start, root->length) == 0);
}


nxt_inline u_char *
nxt_realpath(const void *c)
{
    return (u_char *) realpath(c, NULL);
}


static nxt_int_t
nxt_php_do_301(nxt_unit_request_info_t *req)
{
    char                *p, *url, *port;
    uint32_t            size;
    const char          *proto;
    nxt_unit_request_t  *r;

    r = req->request;

    url = nxt_malloc(sizeof("https://") - 1
                     + r->server_name_length
                     + r->local_port_length + 1
                     + r->path_length + 1
                     + r->query_length + 1
                     + 1);
    if (nxt_slow_path(url == NULL)) {
        return NXT_UNIT_ERROR;
    }

    proto = r->tls ? "https://" : "http://";
    p = nxt_cpymem(url, proto, strlen(proto));
    p = nxt_cpymem(p, nxt_unit_sptr_get(&r->server_name),
                   r->server_name_length);

    port = nxt_unit_sptr_get(&r->local_port);
    if (r->local_port_length > 0
        && !(r->tls && strcmp(port, "443") == 0)
        && !(!r->tls && strcmp(port, "80") == 0))
    {
        *p++ = ':';
        p = nxt_cpymem(p, port, r->local_port_length);
    }

    p = nxt_cpymem(p, nxt_unit_sptr_get(&r->path), r->path_length);
    *p++ = '/';

    if (r->query_length > 0) {
        *p++ = '?';
        p = nxt_cpymem(p, nxt_unit_sptr_get(&r->query), r->query_length);
    }

    *p = '\0';

    size = p - url;

    nxt_unit_response_init(req, NXT_HTTP_MOVED_PERMANENTLY, 1,
                           nxt_length("Location") + size);
    nxt_unit_response_add_field(req, "Location", nxt_length("Location"),
                                url, size);

    nxt_free(url);

    return NXT_UNIT_OK;
}


static nxt_int_t
nxt_php_handle_fs_err(nxt_unit_request_info_t *req)
{
    switch (nxt_errno) {
    case ELOOP:
    case EPERM:
    case EACCES:
    case ENFILE:
        return nxt_unit_response_init(req, NXT_HTTP_FORBIDDEN, 0, 0);
    case ENOENT:
    case ENOTDIR:
    case ENAMETOOLONG:
    case EISDIR:
        return nxt_unit_response_init(req, NXT_HTTP_NOT_FOUND, 0, 0);
    }

    return NXT_UNIT_ERROR;
}


static void
nxt_php_request_handler(nxt_unit_request_info_t *req)
{
    uint8_t             app_target;
    nxt_php_target_t    *target;
    nxt_php_run_ctx_t   ctx;
    nxt_unit_request_t  *r;

    r = req->request;
    app_target = r->app_target;
    if (nxt_slow_path(app_target >= nxt_php_targets_count)) {
        nxt_unit_request_done(req, NXT_UNIT_ERROR);
        return;
    }

    target = &nxt_php_targets[app_target];

    nxt_memzero(&ctx, sizeof(ctx));

    ctx.req = req;
    ctx.root = &target->root;
    ctx.index = &target->index;

    if (target->script_filename.length == 0) {
        nxt_php_dynamic_request(&ctx, r);
        return;
    }

    ctx.script_filename = target->script_filename;
    ctx.script_dirname = target->script_dirname;
    ctx.script_name = target->script_name;
    ctx.static_script = 1;

    nxt_php_execute(&ctx, r);
}


static void
nxt_php_dynamic_request(nxt_php_run_ctx_t *ctx, nxt_unit_request_t *r)
{
    u_char     *p;
    nxt_str_t  path, script_name;
    nxt_int_t  ret;

    path.length = r->path_length;
    path.start = nxt_unit_sptr_get(&r->path);

    nxt_str_null(&script_name);

    ctx->path_info.start = memmem(path.start, path.length, ".php/",
                                  strlen(".php/"));
    if (ctx->path_info.start != NULL) {
        ctx->path_info.start += 4;
        path.length = ctx->path_info.start - path.start;

        ctx->path_info.length = r->path_length - path.length;
        /*
         * ctx->path_info points into the shmem-mapped request buffer
         * and is not NUL-terminated.  All consumers below use the
         * length field; do not pass path_info.start to C-string APIs.
         */

    } else if (path.start[path.length - 1] == '/') {
        script_name = *ctx->index;

    } else if (path.length < 4
               || memcmp(path.start + (path.length - 4), ".php", 4) != 0)
    {
        char         tpath[PATH_MAX];
        nxt_int_t    ec;
        struct stat  sb;

        ec = NXT_UNIT_ERROR;

        if (ctx->root->length + path.length + 1 > PATH_MAX) {
            nxt_unit_request_done(ctx->req, ec);

            return;
        }

        p = nxt_cpymem(tpath, ctx->root->start, ctx->root->length);
        p = nxt_cpymem(p, path.start, path.length);
        *p = '\0';

        ret = stat(tpath, &sb);
        if (ret == 0 && S_ISDIR(sb.st_mode)) {
            ec = nxt_php_do_301(ctx->req);
        } else if (ret == -1) {
            ec = nxt_php_handle_fs_err(ctx->req);
        }

        nxt_unit_request_done(ctx->req, ec);

        return;
    }

    ctx->script_filename.length = ctx->root->length
                                  + path.length
                                  + script_name.length;

    p = nxt_malloc(ctx->script_filename.length + 1);
    if (nxt_slow_path(p == NULL)) {
        nxt_unit_request_done(ctx->req, NXT_UNIT_ERROR);

        return;
    }

    ctx->script_filename.start = p;

    ctx->script_name.length = path.length + script_name.length;
    ctx->script_name.start = p + ctx->root->length;

    p = nxt_cpymem(p, ctx->root->start, ctx->root->length);
    p = nxt_cpymem(p, path.start, path.length);

    if (script_name.length > 0) {
        p = nxt_cpymem(p, script_name.start, script_name.length);
    }

    *p = '\0';

    ret = nxt_php_dirname(&ctx->script_filename, &ctx->script_dirname);
    if (nxt_slow_path(ret != NXT_OK)) {
        nxt_unit_request_done(ctx->req, NXT_UNIT_ERROR);
        nxt_free(ctx->script_filename.start);

        return;
    }

    nxt_php_execute(ctx, r);

    nxt_free(ctx->script_filename.start);
    nxt_free(ctx->script_dirname.start);
}


#if (PHP_VERSION_ID < 70400)
static void
nxt_zend_stream_init_fp(zend_file_handle *handle, FILE *fp,
                        const char *filename)
{
    nxt_memzero(handle, sizeof(zend_file_handle));
    handle->type = ZEND_HANDLE_FP;
    handle->handle.fp = fp;
    handle->filename = filename;
}
#else
#define nxt_zend_stream_init_fp  zend_stream_init_fp
#endif


#if (PHP_VERSION_ID >= 80100)
static ssize_t
nxt_php_stream_read(void *handle, char *buf, size_t size)
{
    return php_stream_read((php_stream *) handle, buf, size);
}


static void
nxt_php_stream_close(void *handle)
{
    php_stream_close((php_stream *) handle);
}


static size_t
nxt_php_stream_size(void *handle)
{
    php_stream_statbuf  sb;

    if (php_stream_stat((php_stream *) handle, &sb) == 0) {
        return sb.sb.st_size;
    }

    return 0;
}


static zend_result
nxt_php_stream_open(zend_file_handle *handle)
{
    int                 ret;
    php_stream          *stream;
    zend_string         *opened_path;
    php_stream_statbuf  sb;

    opened_path = handle->filename;

    /*
     * The 'n' mode sets O_NONBLOCK in PHP's plain-file wrapper.  The path
     * may have become a FIFO since stat(), so classify the opened object
     * here rather than relying on the earlier path lookup.
     */
    stream = php_stream_open_wrapper(ZSTR_VAL(handle->filename), "rbn",
                                     USE_PATH | REPORT_ERRORS
                                     | STREAM_OPEN_FOR_ZEND_STREAM,
                                     &opened_path);
    if (stream == NULL) {
        return FAILURE;
    }

    ret = php_stream_stat(stream, &sb);
    if (ret != 0 || !S_ISREG(sb.sb.st_mode)) {
        int  save_errno;

        /* All non-regular script types use the 404 mapping. */
        save_errno = (ret == 0) ? EISDIR : errno;
        php_stream_close(stream);
        if (opened_path != NULL) {
            zend_string_release(opened_path);
        }
        errno = save_errno;

        return FAILURE;
    }

    handle->type = ZEND_HANDLE_STREAM;
    handle->opened_path = opened_path;
    handle->handle.stream.handle = stream;
    handle->handle.stream.reader = nxt_php_stream_read;
    handle->handle.stream.closer = nxt_php_stream_close;
    handle->handle.stream.fsizer = nxt_php_stream_size;
    handle->handle.stream.isatty = 0;
    php_stream_auto_cleanup(stream);
    php_stream_set_option(stream, PHP_STREAM_OPTION_READ_BUFFER,
                          PHP_STREAM_BUFFER_NONE, NULL);

    return SUCCESS;
}


/* The status for a script that nxt_php_stream_open() cannot open. */
static int
nxt_php_open_status(int err)
{
    switch (err) {
    case EACCES:
    case EPERM:
    case ELOOP:
    case ENFILE:
        return NXT_HTTP_FORBIDDEN;
    case ENOENT:
    case ENOTDIR:
    case ENAMETOOLONG:
    case EISDIR:
        return NXT_HTTP_NOT_FOUND;
    default:
        return NXT_HTTP_INTERNAL_SERVER_ERROR;
    }
}


/*
 * The stream of a script that runs from OPcache without an open.  On a cache
 * hit, nothing reads it.  If the compile misses the cache, which can happen
 * after nxt_php_opcache_serves() said that OPcache holds the script, the
 * compile reads the stream, and the first read opens the script.
 *
 * OPcache reads the handle of each ZEND_HANDLE_STREAM as a php_stream to get
 * the timestamp of the script: zend_get_file_handle_timestamp() tests
 * stream->ops, the first member of php_stream, and returns 0 if it is NULL.
 * So the first member here is "ops", and it is always NULL.  With the
 * timestamp 0, OPcache compiles the script and does not cache it in this
 * request, unless "opcache.file_update_protection" is 0.
 */
typedef struct {
    const void               *ops;
    php_stream               *stream;
    const char               *filename;
    nxt_unit_request_info_t  *req;
} nxt_php_miss_t;


/*
 * The script is opened as nxt_php_execute() opens it when OPcache does not
 * serve it: the open is nonblocking, the descriptor must be a regular file,
 * and display_errors is off for the open.  If the open fails, the status is
 * set as nxt_php_execute() sets it, and zend_bailout() ends the script before
 * PHP reports a failed read.  So a removed, unreadable or refused script
 * gets the status and no body, as without OPcache.  An "auto_prepend_file"
 * script has already run.  Its output stays in the body; if it has sent the
 * response headers (flush(), or output with "output_buffering" off), the
 * status cannot change, and the request ends with that output and no body
 * from the script.
 */
static void
nxt_php_miss_open(nxt_php_miss_t *miss)
{
    int               display_errors, err;
    zend_result       ret;
    zend_file_handle  fh;

    if (nxt_fast_path(miss->stream != NULL)) {
        return;
    }

    zend_stream_init_filename(&fh, miss->filename);

    display_errors = PG(display_errors);
    PG(display_errors) = 0;

    errno = 0;
    ret = nxt_php_stream_open(&fh);
    err = errno;

    PG(display_errors) = display_errors;

    if (nxt_fast_path(ret == SUCCESS)) {
        /* The stream is closed by nxt_php_miss_close(). */
        miss->stream = fh.handle.stream.handle;
        fh.handle.stream.handle = NULL;
    }

    zend_destroy_file_handle(&fh);

    if (nxt_fast_path(ret == SUCCESS)) {
        nxt_unit_req_debug(miss->req, "PHP script \"%s\" missed OPcache "
                           "and is opened", miss->filename);
        return;
    }

    nxt_unit_req_debug(miss->req, "PHP script \"%s\" missed OPcache "
                       "and cannot be opened (%d: %s)",
                       miss->filename, err, strerror(err));

    SG(sapi_headers).http_response_code = nxt_php_open_status(err);

    /* As in nxt_php_execute(): nxt_unit_request_done() would answer 200. */
    (void) sapi_send_headers(TSRMLS_C);

    zend_bailout();
}


static ssize_t
nxt_php_miss_read(void *handle, char *buf, size_t size)
{
    nxt_php_miss_t  *miss;

    miss = handle;

    nxt_php_miss_open(miss);

    return nxt_php_stream_read(miss->stream, buf, size);
}


static size_t
nxt_php_miss_size(void *handle)
{
    nxt_php_miss_t  *miss;

    miss = handle;

    nxt_php_miss_open(miss);

    return nxt_php_stream_size(miss->stream);
}


static void
nxt_php_miss_close(void *handle)
{
    nxt_php_miss_t  *miss;

    miss = handle;

    if (miss->stream != NULL) {
        nxt_php_stream_close(miss->stream);
        miss->stream = NULL;
    }
}


/*
 * The value of an ini entry, or NULL when it has no value or does not
 * exist, as with OPcache not loaded.
 */
static zend_string *
nxt_php_ini_value(const char *name, size_t len)
{
    zend_ini_entry  *ini;

    ini = zend_hash_str_find_ptr(EG(ini_directives), name, len);

    return (ini != NULL) ? ini->value : NULL;
}


/*
 * Whether a fixed "script" target can run from OPcache without an open of
 * its path.  Each condition below that fails sends the request to the open
 * path, which answers every error itself:
 *
 *   - "open_basedir" is empty.  With it set, php_check_open_basedir_ex()
 *     resolves the path again, with a stat() for each path component, so
 *     the checks here cost as much as the open that they save, or more
 *     for a deeper path.
 *   - "opcache.validate_timestamps" is off.  With it on, the file decides
 *     what runs, so the open path is used.
 *   - "opcache.revalidate_path" is off.  With it on, OPcache opens the path
 *     and finds the script by the opened path, instead of a lookup by the
 *     key.
 *   - "opcache.restrict_api" is empty.  With it set,
 *     opcache_is_script_cached() warns on every request and returns false:
 *     validate_api_restriction() compares SG(request_info).path_translated,
 *     which this module leaves NULL.
 *   - OPcache holds the script.  OPcache has no C interface for this, so the
 *     userland function is called.  With the timestamps not validated, it is a
 *     hash lookup and makes no syscall.
 *   - The path is a regular file that this process can read.  The open
 *     path checks the same, so a removed, replaced or unreadable script gets
 *     the status that it gets without OPcache.  access() tests the real
 *     ids; a worker sets all its ids with setuid() and setgid(), so it is
 *     the test that open() makes.
 *
 * What runs is the compiled script, as with any OPcache hit; with the
 * timestamps not validated, a changed file is not compiled again.
 *
 * The checks take no lock on the cache.  After the query, these make the
 * compile miss: an opcache_invalidate() of the script, a cache restart that
 * another process completes, or an "auto_prepend_file" script that calls
 * opcache_invalidate() or uses ini_set() to disable OPcache.  The compile
 * then reads the stream that nxt_php_execute() gives it, and
 * nxt_php_miss_open() opens the script as the open path does and answers a
 * failed open with its status.
 */
static nxt_int_t
nxt_php_opcache_serves(nxt_php_run_ctx_t *ctx, const char *filename)
{
    zval           param, retval;
    nxt_int_t      cached;
    struct stat    sb;
    zend_string    *value;
    zend_function  *fn;

    if (!ctx->static_script) {
        return 0;
    }

    if (PG(open_basedir) != NULL && PG(open_basedir)[0] != '\0') {
        return 0;
    }

    /*
     * A boolean setting without a value counts as on, so the open path is
     * used.  zend_ini_parse_bool() is the rule that OnUpdateBool applies.
     */
    value = nxt_php_ini_value("opcache.validate_timestamps",
                              nxt_length("opcache.validate_timestamps"));
    if (value == NULL || zend_ini_parse_bool(value)) {
        return 0;
    }

    value = nxt_php_ini_value("opcache.revalidate_path",
                              nxt_length("opcache.revalidate_path"));
    if (value == NULL || zend_ini_parse_bool(value)) {
        return 0;
    }

    value = nxt_php_ini_value("opcache.restrict_api",
                              nxt_length("opcache.restrict_api"));
    if (value != NULL && ZSTR_LEN(value) != 0) {
        return 0;
    }

    fn = zend_hash_str_find_ptr(EG(function_table), "opcache_is_script_cached",
                                nxt_length("opcache_is_script_cached"));
    if (fn == NULL) {
        return 0;
    }

    ZVAL_UNDEF(&retval);
    ZVAL_STRINGL(&param, filename, ctx->script_filename.length);

    zend_call_known_function(fn, NULL, NULL, &retval, 1, &param, NULL);

    zval_ptr_dtor(&param);

    cached = (Z_TYPE(retval) == IS_TRUE);

    zval_ptr_dtor(&retval);

    if (!cached) {
        return 0;
    }

    if (stat(filename, &sb) != 0 || !S_ISREG(sb.st_mode)) {
        return 0;
    }

    if (access(filename, R_OK) != 0) {
        return 0;
    }

    return 1;
}


#endif


/*
 * The request data that PHP reads from the SAPI globals during the request
 * startup and after it.  The strings point into the request's shared
 * memory: they are valid until nxt_unit_request_done().  Classic mode and
 * worker mode both set them here.
 */
static void
nxt_php_set_request_info(nxt_php_run_ctx_t *ctx, nxt_unit_request_t *r)
{
    nxt_unit_field_t  *f;

    SG(request_info).request_uri = nxt_unit_sptr_get(&r->target);
    SG(request_info).request_method = nxt_unit_sptr_get(&r->method);
    SG(request_info).query_string = r->query.offset
                                    ? nxt_unit_sptr_get(&r->query) : NULL;
    SG(request_info).content_length = r->content_length;

    if (r->content_type_field != NXT_UNIT_NONE_FIELD) {
        f = r->fields + r->content_type_field;

        SG(request_info).content_type = nxt_unit_sptr_get(&f->value);

    } else {
        SG(request_info).content_type = NULL;
    }

    if (r->cookie_field != NXT_UNIT_NONE_FIELD) {
        f = r->fields + r->cookie_field;

        ctx->cookie = nxt_unit_sptr_get(&f->value);
    }

    if (r->authorization_field != NXT_UNIT_NONE_FIELD) {
        f = r->fields + r->authorization_field;

#ifdef NXT_PHP7
        php_handle_auth_data(nxt_unit_sptr_get(&f->value));
#else
        php_handle_auth_data(nxt_unit_sptr_get(&f->value) TSRMLS_CC);
#endif

    } else {
        SG(request_info).auth_digest = NULL;
        SG(request_info).auth_user = NULL;
        SG(request_info).auth_password = NULL;
    }

    SG(sapi_headers).http_response_code = 200;

    SG(request_info).path_translated = NULL;
}


/*
 * Clears the request data of the SAPI globals that point into the shared
 * memory of the request, for a request that is complete:
 * nxt_unit_request_done() releases that memory (a debug build fills it
 * with 0xA5).  The auth strings are PHP's copies, which sapi_deactivate()
 * frees, and stay.
 */
static void
nxt_php_forget_request_info(void)
{
    SG(request_info).cookie_data = NULL;
    SG(request_info).request_uri = NULL;
    SG(request_info).request_method = NULL;
    SG(request_info).query_string = NULL;
    SG(request_info).content_length = 0;
    SG(request_info).content_type = NULL;
    SG(request_info).path_translated = NULL;
}


static void
nxt_php_execute(nxt_php_run_ctx_t *ctx, nxt_unit_request_t *r)
{
#if (PHP_VERSION_ID < 80100)
    int               fd, ret;
    FILE              *fp;
#endif
#if (PHP_VERSION_ID < 50600)
    void              *read_post;
#endif
#if (PHP_VERSION_ID >= 80100)
    int               display_errors;
    zend_result       open_ret;
    nxt_php_miss_t    miss;
#endif
    const char        *filename;
    zend_file_handle  file_handle;
    struct stat       sb;

    filename = (const char *) ctx->script_filename.start;

    nxt_unit_req_debug(ctx->req, "PHP execute script %s", filename);

    /*
     * A dynamic target's path comes from the request.  Its errors are
     * preserved here, before PHP's virtual-CWD resolver changes errno, so an
     * overlong path gets 404.  A fixed "script" target was resolved with
     * realpath() when the configuration was loaded, so its path cannot be
     * overlong, and the checks after the request startup answer everything
     * this stat() would: 404 for a missing script, a directory or a FIFO, and
     * 403 for one that cannot be read.  The stat() is skipped for it.
     */
    if (!ctx->static_script) {
        if (nxt_slow_path(stat(filename, &sb) != 0)) {
            nxt_int_t  ec;

            ec = nxt_php_handle_fs_err(ctx->req);
            nxt_unit_request_done(ctx->req, ec);

            return;
        }

        if (nxt_slow_path(!S_ISREG(sb.st_mode))) {
            nxt_int_t  ec;

            ec = nxt_unit_response_init(ctx->req, NXT_HTTP_NOT_FOUND, 0, 0);
            nxt_unit_request_done(ctx->req, ec);

            return;
        }
    }

#if (PHP_VERSION_ID < 80100)
    fd = open(filename, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
    if (fd == -1) {
        nxt_int_t  ec;

        ec = nxt_php_handle_fs_err(ctx->req);
        nxt_unit_request_done(ctx->req, ec);

        return;
    }

    ret = fstat(fd, &sb);
    if (ret != 0 || !S_ISREG(sb.st_mode)) {
        nxt_int_t  ec;
        int        save_errno;

        /* All non-regular script types use the 404 mapping. */
        save_errno = (ret == 0) ? EISDIR : errno;
        close(fd);
        errno = save_errno;
        ec = nxt_php_handle_fs_err(ctx->req);
        nxt_unit_request_done(ctx->req, ec);

        return;
    }

    fp = fdopen(fd, "r");
    if (fp == NULL) {
        close(fd);
        nxt_unit_request_done(ctx->req, NXT_UNIT_ERROR);

        return;
    }
#endif

    SG(server_context) = ctx;
    SG(options) |= SAPI_OPTION_NO_CHDIR;

    nxt_php_set_request_info(ctx, r);

    SG(request_info).proto_num = 1001;

#if (PHP_VERSION_ID >= 80100)
    /*
     * Output from a request-startup handler would send the headers with the
     * 200 that SG(sapi_headers).http_response_code holds now, before the open
     * below can answer.  Its diagnostics are off for the startup and for the
     * open; log_errors still records them and the body stays the
     * application's.  The value comes back after the open, before the script
     * runs.
     */
    display_errors = PG(display_errors);
    PG(display_errors) = 0;
#endif

#ifdef NXT_PHP7
    if (nxt_slow_path(php_request_startup() == FAILURE)) {
#else
    if (nxt_slow_path(php_request_startup(TSRMLS_C) == FAILURE)) {
#endif
        nxt_unit_req_alert(ctx->req,
                           "php_request_startup() failed, the worker exits");

#if (PHP_VERSION_ID >= 80100)
        PG(display_errors) = display_errors;
#endif
        SG(server_context) = NULL;
        nxt_unit_request_done(ctx->req, NXT_UNIT_ERROR);
#if (PHP_VERSION_ID < 80100)
        fclose(fp);
#endif

        /*
         * The engine left php_request_startup() in the middle of its setup.
         * There is no valid request to shut down, so nothing resets the state
         * that the failed setup built, and the next request would start on
         * top of it.  PHP-FPM ends its child process in this case.  The error
         * is on the wire already, and the router starts a replacement worker
         * when the application needs one.  A PHP worker has one thread, so
         * the exit stops no other script.  SG(server_context) is NULL above,
         * so a PHP message that is logged on the way out goes to the context
         * log and not to the released request (nxt_php_log_message()).
         */
        exit(1);
    }

    /*
     * The script path of a "script" target was resolved when the
     * configuration was loaded, and a directory on it can be renamed or
     * replaced while the process runs.  A script can also call chdir().
     * So the working directory is set on every request.  It is set before
     * the open below, so a relative "open_basedir" entry resolves against
     * the directory of the script being requested, not against the one the
     * previous request left.
     */
    nxt_php_vcwd_chdir(ctx->req, ctx->script_dirname.start);

#if (PHP_VERSION_ID >= 80100)
    /*
     * A fixed "script" target that OPcache holds runs without an open of its
     * path; nxt_php_opcache_serves() says when.  It gets a stream that opens
     * the script on the first read, which only a compile that misses the
     * cache makes; see nxt_php_miss_t.  Otherwise the script is opened once,
     * here, and php_execute_script() runs the stream this open produced.
     * Its nonblocking open and descriptor check also cover a file replaced
     * after the preliminary stat().  PHP's stream layer applies
     * "open_basedir" and its diagnostics are off for the open, so a refusal
     * is a status from here and not a warning in the body.
     */
    zend_stream_init_filename(&file_handle, filename);

    if (nxt_php_opcache_serves(ctx, filename)) {
        nxt_unit_req_debug(ctx->req, "PHP script \"%s\" runs from OPcache "
                           "without an open", filename);

        miss.ops = NULL;
        miss.stream = NULL;
        miss.filename = filename;
        miss.req = ctx->req;

        file_handle.type = ZEND_HANDLE_STREAM;
        file_handle.handle.stream.handle = &miss;
        file_handle.handle.stream.reader = nxt_php_miss_read;
        file_handle.handle.stream.closer = nxt_php_miss_close;
        file_handle.handle.stream.fsizer = nxt_php_miss_size;
        file_handle.handle.stream.isatty = 0;

        open_ret = SUCCESS;

    } else {
        errno = 0;
        open_ret = nxt_php_stream_open(&file_handle);
    }

    PG(display_errors) = display_errors;

    if (nxt_slow_path(open_ret == FAILURE)) {
        nxt_unit_req_debug(ctx->req,
                           "PHP script \"%s\" cannot be opened (%d: %s)",
                           filename, errno, strerror(errno));

        SG(sapi_headers).http_response_code = nxt_php_open_status(errno);

        /*
         * Nothing writes output on this path, so the status has to be sent
         * here.  nxt_unit_request_done() would answer its own 200.
         */
        (void) sapi_send_headers(TSRMLS_C);

        zend_destroy_file_handle(&file_handle);

        goto shutdown;
    }
#endif

#if (PHP_VERSION_ID < 80100)
    nxt_zend_stream_init_fp(&file_handle, fp, filename);
#endif

    php_execute_script(&file_handle TSRMLS_CC);

#if (PHP_VERSION_ID >= 80100)
    zend_destroy_file_handle(&file_handle);

shutdown:
#endif

    /* Prevention of consuming possible unread request body. */
#if (PHP_VERSION_ID < 50600)
    read_post = sapi_module.read_post;
    sapi_module.read_post = NULL;
#else
    SG(post_read) = 1;
#endif

    php_request_shutdown(NULL);

    SG(server_context) = NULL;

    if (ctx->req != NULL) {
        nxt_unit_request_done(ctx->req, NXT_UNIT_OK);
    }

#if (PHP_VERSION_ID < 50600)
    sapi_module.read_post = read_post;
#endif
}


nxt_inline void
nxt_php_vcwd_chdir(nxt_unit_request_info_t *req, u_char *dir)
{
#ifdef VIRTUAL_DIR
    char  real[PATH_MAX];

    /*
     * A thread-safe (ZTS) PHP has a virtual working directory: VCWD_CHDIR()
     * is virtual_chdir(), which does no chdir() and resolves the path
     * through the realpath cache of PHP.  The cache keeps a symlink on the
     * path for "realpath_cache_ttl" seconds, 120 by default, so after a
     * deploy that replaces a symlink the requests would run in the old
     * directory.  The path is resolved by the system here on every request,
     * as chdir() does for a non-thread-safe PHP.  A resolved path has no
     * symlink, so the cache cannot make it stale.
     */
    if (nxt_fast_path(realpath((char *) dir, real) != NULL)) {
        dir = (u_char *) real;
    }
#endif

    if (nxt_slow_path(VCWD_CHDIR((char *) dir) != 0)) {
        nxt_unit_req_alert(req, "VCWD_CHDIR(%s) failed (%d: %s)",
                           dir, errno, strerror(errno));
    }
}


static int
nxt_php_startup(sapi_module_struct *sapi_module)
{
#if (PHP_VERSION_ID < 80200)
    return php_module_startup(sapi_module, &nxt_php_unit_module, 1);
#else
    return php_module_startup(sapi_module, &nxt_php_unit_module);
#endif
}


#ifdef NXT_PHP7
static size_t
nxt_php_unbuffered_write(const char *str, size_t str_length TSRMLS_DC)
#else
static int
nxt_php_unbuffered_write(const char *str, uint str_length TSRMLS_DC)
#endif
{
    int                rc;
    nxt_php_run_ctx_t  *ctx;

    ctx = SG(server_context);

    /* Module startup, opcache.preload included, runs before any request. */
    if (ctx == NULL || ctx->req == NULL) {
        nxt_unit_log(nxt_php_unit_ctx, NXT_UNIT_LOG_INFO,
                     "PHP output: %.*s", (int)str_length, str);
        return str_length;
    }

    rc = nxt_unit_response_write(ctx->req, str, str_length);
    if (nxt_fast_path(rc == NXT_UNIT_OK)) {
        return str_length;
    }

    php_handle_aborted_connection();
    return 0;
}


/*
 * PHP calls this for flush(), and after each write when implicit_flush is
 * on.  nxt_php_unbuffered_write() sends each write to the router at once.
 * Thus only the response header can wait here.  This function does not
 * empty the output buffers of PHP; ob_flush() does that, as in mod_php.
 */

static void
nxt_php_flush(void *server_context)
{
    nxt_php_run_ctx_t  *ctx;

    ctx = server_context;

    /*
     * Module startup has no context.  fastcgi_finish_request() leaves the
     * context without a request.
     */
    if (ctx == NULL || ctx->req == NULL) {
        return;
    }

    /*
     * If the send fails, SG(headers_sent) stays 0.  The next output then
     * tries again and handles the error, as it does without flush().
     */
    if (!SG(headers_sent)) {
        (void) sapi_send_headers(TSRMLS_C);
    }

    if (nxt_unit_response_is_init(ctx->req)
        && !nxt_unit_response_is_sent(ctx->req))
    {
        (void) nxt_unit_response_send(ctx->req);
    }
}


static int
nxt_php_send_headers(sapi_headers_struct *sapi_headers TSRMLS_DC)
{
    int                      rc, fields_count;
    char                     *colon, *value;
    uint16_t                 status;
    uint32_t                 resp_size;
    nxt_php_run_ctx_t        *ctx;
    sapi_header_struct       *h;
    zend_llist_position      zpos;
    nxt_unit_request_info_t  *req;

    ctx = SG(server_context);

    /* Module startup, opcache.preload included, runs before any request. */
    if (ctx == NULL || ctx->req == NULL) {
        return SAPI_HEADER_SENT_SUCCESSFULLY;
    }

    req = ctx->req;

    nxt_unit_req_debug(req, "nxt_php_send_headers");

    if (SG(request_info).no_headers == 1) {
        rc = nxt_unit_response_init(req, 200, 0, 0);
        if (nxt_slow_path(rc != NXT_UNIT_OK)) {
            return SAPI_HEADER_SEND_FAILED;
        }

        return SAPI_HEADER_SENT_SUCCESSFULLY;
    }

    resp_size = 0;
    fields_count = zend_llist_count(&sapi_headers->headers);

    for (h = zend_llist_get_first_ex(&sapi_headers->headers, &zpos);
         h;
         h = zend_llist_get_next_ex(&sapi_headers->headers, &zpos))
    {
        resp_size += h->header_len;

        /*
         * libunit stores the name length in a uint8_t: a longer name would
         * go out cut to its length modulo 256.  Answer 500 instead.  Output
         * is disabled after SAPI_HEADER_SEND_FAILED, so the body is empty.
         * PHP sends the headers again at request shutdown after a failure.
         * The response is initialized then, so log only the first time.
         */
        colon = memchr(h->header, ':', h->header_len);
        if (nxt_slow_path(colon != NULL
                          && (size_t) (colon - h->header) > UINT8_MAX))
        {
            if (!nxt_unit_response_is_init(req)) {
                nxt_unit_req_error(req, "response header name is too long "
                                   "(%zu bytes, the limit is %d)",
                                   (size_t) (colon - h->header), UINT8_MAX);
            }

            (void) nxt_unit_response_init(req, NXT_HTTP_INTERNAL_SERVER_ERROR,
                                          0, 0);

            return SAPI_HEADER_SEND_FAILED;
        }
    }

    status = SG(sapi_headers).http_response_code;

    rc = nxt_unit_response_init(req, status, fields_count, resp_size);
    if (nxt_slow_path(rc != NXT_UNIT_OK)) {
        return SAPI_HEADER_SEND_FAILED;
    }

    for (h = zend_llist_get_first_ex(&sapi_headers->headers, &zpos);
         h;
         h = zend_llist_get_next_ex(&sapi_headers->headers, &zpos))
    {
        colon = memchr(h->header, ':', h->header_len);
        if (nxt_slow_path(colon == NULL)) {
            nxt_unit_req_warn(req, "colon not found in header '%.*s'",
                              (int) h->header_len, h->header);
            continue;
        }

        value = colon + 1;
        while (value < h->header + h->header_len
               && isspace((unsigned char) *value))
        {
            value++;
        }

        nxt_unit_response_add_field(req, h->header, colon - h->header,
                                    value,
                                    h->header_len - (value - h->header));
    }

    return SAPI_HEADER_SENT_SUCCESSFULLY;
}


#ifdef NXT_PHP7
static size_t
nxt_php_read_post(char *buffer, size_t count_bytes TSRMLS_DC)
#else
static int
nxt_php_read_post(char *buffer, uint count_bytes TSRMLS_DC)
#endif
{
    nxt_php_run_ctx_t  *ctx;

    ctx = SG(server_context);

    /*
     * fastcgi_finish_request() clears the request while PHP keeps running,
     * and request_parse_body() can reach this callback afterwards.
     */
    if (ctx == NULL || ctx->req == NULL) {
        return 0;
    }

    nxt_unit_req_debug(ctx->req, "nxt_php_read_post %d", (int) count_bytes);

    return nxt_unit_request_read(ctx->req, buffer, count_bytes);
}


static char *
nxt_php_read_cookies(TSRMLS_D)
{
    nxt_php_run_ctx_t  *ctx;

    ctx = SG(server_context);

    /* Module startup runs before any request. */
    if (ctx == NULL) {
        return NULL;
    }

    nxt_unit_req_debug(ctx->req, "nxt_php_read_cookies");

    return ctx->cookie;
}


void
nxt_php_register_variables(zval *track_vars_array TSRMLS_DC)
{
    const char               *name;
    const char               *rewritten_path;
#if NXT_PHP8
    zval                     value;
    uint32_t                 size, nfields;
    HashTable                *ht;
#endif
    nxt_unit_field_t         *f, *f_end;
    nxt_php_run_ctx_t        *ctx;
    nxt_unit_request_t       *r;
    nxt_unit_request_info_t  *req;

    ctx = SG(server_context);

    /*
     * PHP creates $_SERVER, and with it calls this callback, from script
     * content rather than from request state, so it can be reached before
     * the first request.
     */
    if (ctx == NULL) {
        return;
    }

    if (ctx->req == NULL) {
#if (NXT_PHP_WORKER)
        /*
         * A worker script while it boots and between two requests: the
         * entries that do not depend on a request.  Runners read
         * SCRIPT_FILENAME while they boot.
         */
        if (ctx == &nxt_php_worker.ctx
            && Z_TYPE_P(track_vars_array) == IS_ARRAY)
        {
            nxt_php_set_cstr(NULL, NXT_PHP_SERVER_SOFTWARE,
                             (char *) nxt_server.start, nxt_server.length,
                             track_vars_array TSRMLS_CC);
            nxt_php_set_str(NULL, NXT_PHP_PHP_SELF, &ctx->script_name,
                            track_vars_array TSRMLS_CC);
            nxt_php_set_str(NULL, NXT_PHP_SCRIPT_NAME, &ctx->script_name,
                            track_vars_array TSRMLS_CC);
            nxt_php_set_str(NULL, NXT_PHP_SCRIPT_FILENAME,
                            &ctx->script_filename, track_vars_array TSRMLS_CC);
            nxt_php_set_str(NULL, NXT_PHP_DOCUMENT_ROOT, ctx->root,
                            track_vars_array TSRMLS_CC);
        }
#endif
        return;
    }

    req = ctx->req;
    r = req->request;

    nxt_unit_req_debug(req, "nxt_php_register_variables");

#if NXT_PHP8
    if (nxt_slow_path(Z_TYPE_P(track_vars_array) != IS_ARRAY)) {
        return;
    }

    ht = Z_ARRVAL_P(track_vars_array);

    /*
     * PHP creates $_SERVER with 8 slots and doubles it as it fills.  Size
     * it once for the fixed entries, the header fields, and the five
     * PHP_AUTH_* and REQUEST_TIME* entries that PHP adds after this callback.
     */
    if (HT_FLAGS(ht) & HASH_FLAG_UNINITIALIZED) {
        nfields = r->fields_count;

        size = NXT_PHP_SERVER_NVARS + 5
               + nxt_min(nfields, NXT_PHP_SERVER_FIELDS_HINT);

        zend_hash_extend(ht, size, 0);
    }

    ZVAL_INTERNED_STR(&value, nxt_php_server_software);
    zend_hash_update(ht, nxt_php_server_keys[NXT_PHP_SERVER_SOFTWARE], &value);
#else
    php_register_variable_safe((char *) "SERVER_SOFTWARE",
                               (char *) nxt_server.start,
                               nxt_server.length, track_vars_array TSRMLS_CC);
#endif

    nxt_php_set_sptr(req, NXT_PHP_SERVER_PROTOCOL, &r->version,
                     r->version_length, track_vars_array TSRMLS_CC);

    /*
     * 'PHP_SELF'
     * The filename of the currently executing script, relative to the document
     * root.  For instance, $_SERVER['PHP_SELF'] in a script at the address
     * http://example.com/foo/bar.php would be /foo/bar.php.  The __FILE__
     * constant contains the full path and filename of the current (i.e.
     * included) file.  If PHP is running as a command-line processor this
     * variable contains the script name since PHP 4.3.0. Previously it was not
     * available.
     */

    if (ctx->path_info.length != 0) {
        nxt_php_set_sptr(req, NXT_PHP_PHP_SELF, &r->path, r->path_length,
                         track_vars_array TSRMLS_CC);

        nxt_php_set_str(req, NXT_PHP_PATH_INFO, &ctx->path_info,
                        track_vars_array TSRMLS_CC);

    } else {
        nxt_php_set_str(req, NXT_PHP_PHP_SELF, &ctx->script_name,
                        track_vars_array TSRMLS_CC);
    }

    /*
     * 'SCRIPT_NAME'
     * Contains the current script's path.  This is useful for pages which need
     * to point to themselves.  The __FILE__ constant contains the full path and
     * filename of the current (i.e. included) file.
     */

    nxt_php_set_str(req, NXT_PHP_SCRIPT_NAME, &ctx->script_name,
                    track_vars_array TSRMLS_CC);

    /*
     * 'SCRIPT_FILENAME'
     * The absolute pathname of the currently executing script.
     */

    nxt_php_set_str(req, NXT_PHP_SCRIPT_FILENAME, &ctx->script_filename,
                    track_vars_array TSRMLS_CC);

    /*
     * 'DOCUMENT_ROOT'
     * The document root directory under which the current script is executing,
     * as defined in the server's configuration file.
     */

    nxt_php_set_str(req, NXT_PHP_DOCUMENT_ROOT, ctx->root,
                    track_vars_array TSRMLS_CC);

    /*
     * 'UNIT_REWRITTEN_PATH'
     * The decoded, normalized request path, without the query.  The router
     * points req->path at the target's bytes when the target's own path is
     * already the decoded, normalized path and no rewrite action ran, and at
     * a separate copy when the path differs or a rewrite ran
     * (src/nxt_router.c).  Comparing the two resolved pointers is that flag,
     * without changing the shared nxt_unit_request_t: a request whose target
     * needs neither a rewrite nor decoding or normalization does no further
     * $_SERVER work and the key stays absent.  Like SCRIPT_NAME and
     * DOCUMENT_ROOT the value is registered with its interned key and
     * without the INPUT_SERVER filter, which it does not need.
     */

    rewritten_path = nxt_unit_sptr_get(&r->path);

    if (rewritten_path != (const char *) nxt_unit_sptr_get(&r->target)) {
        nxt_php_set_cstr(req, NXT_PHP_UNIT_REWRITTEN_PATH, rewritten_path,
                         r->path_length, track_vars_array TSRMLS_CC);
    }

    nxt_php_set_sptr(req, NXT_PHP_REQUEST_METHOD, &r->method, r->method_length,
                     track_vars_array TSRMLS_CC);
    nxt_php_set_sptr(req, NXT_PHP_REQUEST_URI, &r->target, r->target_length,
                     track_vars_array TSRMLS_CC);
    nxt_php_set_sptr(req, NXT_PHP_QUERY_STRING, &r->query, r->query_length,
                     track_vars_array TSRMLS_CC);

    nxt_php_set_sptr(req, NXT_PHP_REMOTE_ADDR, &r->remote, r->remote_length,
                     track_vars_array TSRMLS_CC);
    nxt_php_set_sptr(req, NXT_PHP_SERVER_ADDR, &r->local_addr,
                     r->local_addr_length, track_vars_array TSRMLS_CC);

    nxt_php_set_sptr(req, NXT_PHP_SERVER_NAME, &r->server_name,
                     r->server_name_length, track_vars_array TSRMLS_CC);
    nxt_php_set_sptr(req, NXT_PHP_SERVER_PORT, &r->local_port,
                     r->local_port_length, track_vars_array TSRMLS_CC);

    if (r->tls) {
#if NXT_PHP8
        nxt_unit_req_debug(req, "php: register HTTPS='on'");

        ZVAL_INTERNED_STR(&value, nxt_php_https_on);
        zend_hash_update(ht, nxt_php_server_keys[NXT_PHP_HTTPS], &value);
#else
        nxt_php_set_cstr(req, NXT_PHP_HTTPS, "on", 2,
                         track_vars_array TSRMLS_CC);
#endif
    }

    f_end = r->fields + r->fields_count;
    for (f = r->fields; f < f_end; f++) {
        name = nxt_unit_sptr_get(&f->name);

        nxt_php_set_field(req, name, &f->value, f->value_length,
                          track_vars_array TSRMLS_CC);
    }

    if (r->content_length_field != NXT_UNIT_NONE_FIELD) {
        f = r->fields + r->content_length_field;

        nxt_php_set_sptr(req, NXT_PHP_CONTENT_LENGTH, &f->value,
                         f->value_length, track_vars_array TSRMLS_CC);
    }

    if (r->content_type_field != NXT_UNIT_NONE_FIELD) {
        f = r->fields + r->content_type_field;

        nxt_php_set_sptr(req, NXT_PHP_CONTENT_TYPE, &f->value,
                         f->value_length, track_vars_array TSRMLS_CC);
    }
}


/*
 * The input filter decides whether the value is registered here.  The
 * filter extension registers the value itself and returns 0.
 */

static void
nxt_php_set_sptr(nxt_unit_request_info_t *req, nxt_uint_t var,
    nxt_unit_sptr_t *v, uint32_t len, zval *track_vars_array TSRMLS_DC)
{
    char          *str, *name;
#if NXT_PHP7
    size_t        new_len;
#else
    unsigned int  new_len;
#endif

    name = (char *) nxt_php_server_names[var].start;
    str = nxt_unit_sptr_get(v);

    nxt_unit_req_debug(req, "php: register %s='%.*s'", name, (int) len, str);

    if (sapi_module.input_filter(PARSE_SERVER, name, &str, len,
                                 &new_len TSRMLS_CC))
    {
        nxt_php_register(var, str, new_len, track_vars_array TSRMLS_CC);
    }
}


static void
nxt_php_set_field(nxt_unit_request_info_t *req, const char *name,
    nxt_unit_sptr_t *v, uint32_t len, zval *track_vars_array TSRMLS_DC)
{
    char          *str;
#if NXT_PHP7
    size_t        new_len;
#else
    unsigned int  new_len;
#endif

    str = nxt_unit_sptr_get(v);

    nxt_unit_req_debug(req, "php: register %s='%.*s'", name, (int) len, str);

    if (sapi_module.input_filter(PARSE_SERVER, (char *) name, &str, len,
                                 &new_len TSRMLS_CC))
    {
        php_register_variable_safe((char *) name, str, new_len,
                                   track_vars_array TSRMLS_CC);
    }
}


nxt_inline void
nxt_php_set_str(nxt_unit_request_info_t *req, nxt_uint_t var,
    nxt_str_t *s, zval *track_vars_array TSRMLS_DC)
{
    nxt_php_set_cstr(req, var, (char *) s->start, s->length,
                     track_vars_array TSRMLS_CC);
}


/*
 * A fixed name needs none of the checks and none of the mangling that
 * php_register_variable_safe() applies, so with PHP 8 its interned key
 * goes into the array directly.
 */

nxt_inline void
nxt_php_register(nxt_uint_t var, const char *str, size_t len,
    zval *track_vars_array TSRMLS_DC)
{
#if NXT_PHP8
    zval  value;

    ZVAL_STRINGL_FAST(&value, str, len);

    zend_hash_update(Z_ARRVAL_P(track_vars_array), nxt_php_server_keys[var],
                     &value);
#else
    php_register_variable_safe((char *) nxt_php_server_names[var].start,
                               (char *) str, len, track_vars_array TSRMLS_CC);
#endif
}


#ifdef NXT_PHP7

static void *
nxt_php_hash_str_find_ptr(const HashTable *ht, const nxt_str_t *str)
{
    return zend_hash_str_find_ptr(ht, (const char *) str->start, str->length);
}

#else

static void *
nxt_php_hash_str_find_ptr(const HashTable *ht, const nxt_str_t *str)
{
    int   ret;
    void  *entry;
    char  buf[256];

    if (nxt_slow_path(str->length >= (sizeof(buf) - 1))) {
        return NULL;
    }

    nxt_memcpy(buf, str->start, str->length);
    buf[str->length] = '\0';

    ret = zend_hash_find(ht, buf, str->length + 1, &entry);
    if (nxt_fast_path(ret == SUCCESS)) {
        return entry;
    }

    return NULL;
}

#endif


static void
nxt_php_set_cstr(nxt_unit_request_info_t *req, nxt_uint_t var,
    const char *cstr, uint32_t len, zval *track_vars_array TSRMLS_DC)
{
    if (nxt_slow_path(cstr == NULL)) {
        return;
    }

    nxt_unit_req_debug(req, "php: register %s='%.*s'",
                       (char *) nxt_php_server_names[var].start, (int) len,
                       cstr);

    nxt_php_register(var, cstr, len, track_vars_array TSRMLS_CC);
}


#if NXT_PHP8
static void
nxt_php_log_message(const char *message, int syslog_type_int)
#else
#ifdef NXT_HAVE_PHP_LOG_MESSAGE_WITH_SYSLOG_TYPE
static void
nxt_php_log_message(char *message, int syslog_type_int)
#else
static void
nxt_php_log_message(char *message TSRMLS_DC)
#endif
#endif
{
    nxt_php_run_ctx_t  *ctx;

    ctx = SG(server_context);

    /* fastcgi_finish_request() leaves the context without a request. */
    if (ctx != NULL && ctx->req != NULL) {
        nxt_unit_req_log(ctx->req, NXT_UNIT_LOG_NOTICE,
                         "php message: %s", message);

    } else {
        nxt_unit_log(nxt_php_unit_ctx, NXT_UNIT_LOG_NOTICE,
                     "php message: %s", message);
    }
}


#if (NXT_PHP_WORKER)

/*
 * Worker mode.
 *
 * The worker script runs as one PHP request for the life of the process:
 * php_request_startup(), the script, php_request_shutdown().  The script
 * calls unit_handle_request() in a loop.  Each call runs nxt_unit_run_once()
 * until libunit calls nxt_php_worker_request_handler() with a request, and
 * the callable of the call runs inside that libunit callback.  So libunit
 * sees the end of the callable as the end of its request handler, and it
 * reports the end of the work that unit_finish_request() detached, as it
 * does for a classic script.
 *
 * The output and SAPI layers of PHP are active all the time.  Between two
 * requests, and while the script boots, ctx->req is NULL ("idle"): output
 * is logged and dropped, and headers go to a list that is thrown away.  For
 * each request the module ends the idle layers and starts them again with
 * the request data, and after the callable it does the reverse
 * (nxt_php_worker_deactivate() and nxt_php_worker_activate()).  The layers
 * are not shut down between requests: after php_output_deactivate() the
 * handler stack has no elements but keeps its size, and an ob_start() in
 * the code between two calls would write through a NULL pointer.
 *
 * A bailout (a fatal error, a timeout) must not cross a libunit frame:
 * libunit would be left with its use counts taken and a list half walked.
 * So every call into PHP from the libunit callback is inside zend_try, and
 * unit_handle_request() throws the bailout again after nxt_unit_run_once()
 * has returned.
 */


/*
 * The state of php://input, php_stream_input_t of PHP's
 * ext/standard/php_fopen_wrapper.c.  It has the same members in PHP 8.1 to
 * PHP 8.6.
 */
typedef struct {
    php_stream  *body;
    zend_off_t  position;
} nxt_php_stream_input_t;


/*
 * The extensions whose request state is reset by their own RSHUTDOWN and
 * RINIT between two requests.  "session" holds the session id, the session
 * data and the save handler of a request; "filter" holds its copies of the
 * request's input arrays.  Other extensions keep their state, as the rest
 * of the script does.
 */
static const char  *nxt_php_worker_modules[] = { "filter", "session" };


/*
 * The settings that PHP functions change for one request, and that a worker
 * puts back after it.  set_time_limit() changes "max_execution_time": one
 * long task would raise or remove the limit of every later request.
 * session_set_save_handler() sets "session.save_handler" to "user", and the
 * RSHUTDOWN of the session extension drops the handler: without the old
 * value, session_start() of a later request that has no handler of its own
 * would throw.  See also nxt_php_worker_session_save().  Other ini_set()
 * changes stay: a framework makes them once for each process, often while
 * it serves the first request.
 */
static const nxt_str_t  nxt_php_worker_ini[NXT_PHP_WORKER_INI] = {
    nxt_string("max_execution_time"),
    nxt_string("session.save_handler"),
};


/*
 * libunit calls this when it takes the context offline: a QUIT from the
 * router (a reconfiguration, the idle timer, "limits.requests"), an OPcache
 * restart, or an error.  nxt_unit_run_once() then returns without a request.  libunit's
 * "online" flag is not visible to the module, hence the copy.
 */
static void
nxt_php_worker_quit_handler(nxt_unit_ctx_t *ctx)
{
    nxt_php_worker.quit = 1;
}


/*
 * One nxt_unit_run_once() can call the request handler more than once:
 * pending messages and ready requests are processed in one loop.  Only the
 * first request of a unit_handle_request() call runs in the callback; each
 * further one waits in a FIFO, linked through req->data, and the next call
 * takes it without a libunit read in between.
 */
static void
nxt_php_worker_park(nxt_unit_request_info_t *req)
{
    nxt_php_worker_t  *w;

    w = &nxt_php_worker;

    *(nxt_unit_request_info_t **) req->data = NULL;

    *w->parked_tail = req;
    w->parked_tail = req->data;

    nxt_unit_req_debug(req, "PHP worker: request parked");
}


static nxt_unit_request_info_t *
nxt_php_worker_unpark(void)
{
    nxt_php_worker_t         *w;
    nxt_unit_request_info_t  *req;

    w = &nxt_php_worker;

    req = w->parked;

    if (req != NULL) {
        w->parked = *(nxt_unit_request_info_t **) req->data;

        if (w->parked == NULL) {
            w->parked_tail = &w->parked;
        }
    }

    return req;
}


/*
 * A QUIT that is not graceful ends every request that libunit holds.  A
 * parked request is one of them: it leaves the FIFO here, before libunit
 * releases it.  The open request is another, when the script ended inside
 * it (exit() or a fatal error in the callable) and the libunit read that
 * ran the callable goes on to a QUIT that waited, for example while the
 * callable waited for the router to take a large response.  The script
 * has not ended yet then: its shutdown functions and destructors run in
 * nxt_php_worker_run(), which would write to the request and complete it
 * again.  So the request is forgotten here, before libunit releases it,
 * and nothing completes it twice.  As after unit_finish_request(), the
 * output is disabled: later output is dropped, where the idle state would
 * log it, and connection_aborted() is true.  Leaving the request open
 * for nxt_php_worker_run() instead would write to a router that is going
 * away, on a context that is offline.
 */
static void
nxt_php_worker_close_handler(nxt_unit_request_info_t *req)
{
    nxt_php_worker_t         *w;
    nxt_unit_request_info_t  **link;

    w = &nxt_php_worker;

    if (req == w->ctx.req) {
        nxt_php_worker_forget_request();

        PG(connection_status) = PHP_CONNECTION_ABORTED;
        php_output_set_status(PHP_OUTPUT_DISABLED);

        nxt_unit_request_done(req, NXT_UNIT_ERROR);

        return;
    }

    for (link = &w->parked;
         *link != NULL;
         link = (nxt_unit_request_info_t **) (*link)->data)
    {
        if (*link == req) {
            *link = *(nxt_unit_request_info_t **) req->data;

            if (*link == NULL) {
                w->parked_tail = link;
            }

            break;
        }
    }

    nxt_unit_request_done(req, NXT_UNIT_ERROR);
}


/*
 * Sets the request data of the SAPI globals from "req", or clears them for
 * the idle state.  The strings point into the request's shared memory,
 * which nxt_unit_request_done() releases (a debug build fills it with
 * 0xA5); PHP reads them later, header("Location: ...") reads the method.
 * The auth strings are PHP's copies: nxt_php_worker_deactivate() has freed
 * them, and the pointers are cleared so that nothing frees them again.
 */
static void
nxt_php_worker_request_info(nxt_unit_request_info_t *req)
{
    nxt_php_run_ctx_t  *ctx;

    SG(request_info).auth_user = NULL;
    SG(request_info).auth_password = NULL;
    SG(request_info).auth_digest = NULL;

    if (req == NULL) {
        nxt_php_worker_forget_request();
        return;
    }

    ctx = &nxt_php_worker.ctx;

    ctx->req = req;
    ctx->cookie = NULL;

    SG(request_info).cookie_data = NULL;

    nxt_php_set_request_info(ctx, req->request);
}


/*
 * Clears the request and the pointers into its shared memory.  The auth
 * strings stay: the close handler runs this while the request is open, and
 * sapi_deactivate() frees them later.
 */
static void
nxt_php_worker_forget_request(void)
{
    nxt_php_run_ctx_t  *ctx;

    ctx = &nxt_php_worker.ctx;

    ctx->req = NULL;
    ctx->cookie = NULL;

    nxt_php_forget_request_info();
}


/*
 * sapi_deactivate() drops the request body stream without a close; in
 * classic mode the resource list frees it at the end of the PHP request,
 * which in a worker is the end of the process.  So the body is deleted
 * here, unless a php://input stream that the script keeps still reads it.
 * Such a body is held: it is tried again at the end of each later request
 * and deleted once no stream reads it.  A body is held by its resource
 * handle, which the PHP request never reuses, so a body that the script
 * closed itself (through get_resources()) is not found and not freed
 * twice.  At the end of the script the resource list frees what is left.
 */
static void
nxt_php_worker_release_bodies(php_stream *body)
{
    zend_long         handle, *held;
    nxt_uint_t        i, n;
    nxt_php_worker_t  *w;

    w = &nxt_php_worker;

    n = 0;

    for (i = 0; i < w->nheld; i++) {
        if (!nxt_php_worker_release_body(w->held[i])) {
            w->held[n++] = w->held[i];
        }
    }

    w->nheld = n;

    if (body == NULL) {
        return;
    }

    handle = nxt_php_worker_body_handle(body);

    if (nxt_php_worker_release_body(handle)) {
        return;
    }

    if (w->nheld == w->held_size) {
        n = (w->held_size != 0) ? w->held_size * 2 : 4;

        held = nxt_realloc(w->held, n * sizeof(zend_long));

        /* Without memory the body stays until the script ends. */
        if (nxt_slow_path(held == NULL)) {
            return;
        }

        w->held = held;
        w->held_size = n;
    }

    w->held[w->nheld++] = handle;
}


/*
 * The resource handle of a body, or -1.  The body is matched by its
 * address and not read: the script may have closed it.
 */
static zend_long
nxt_php_worker_body_handle(php_stream *body)
{
    zend_resource  *res;

    ZEND_HASH_FOREACH_PTR(&EG(regular_list), res) {

        if (res->type == php_file_le_stream() && res->ptr == body) {
            return res->handle;
        }

    } ZEND_HASH_FOREACH_END();

    return -1;
}


/*
 * Deletes the body with the resource "handle" unless a php://input stream
 * reads it.  The input stream is matched by the address of its body: the
 * script may have closed and freed its own handle already.  Returns false
 * for a body that stays.
 */
static nxt_bool_t
nxt_php_worker_release_body(zend_long handle)
{
    php_stream              *body, *stream;
    zend_resource           *res, *body_res;
    nxt_php_stream_input_t  *input;

    body_res = zend_hash_index_find_ptr(&EG(regular_list), handle);

    if (body_res == NULL || body_res->type != php_file_le_stream()) {
        return 1;
    }

    body = body_res->ptr;

    ZEND_HASH_FOREACH_PTR(&EG(regular_list), res) {

        if (res->type != php_file_le_stream()) {
            continue;
        }

        stream = res->ptr;

        if (stream->wrapper == &php_stream_php_wrapper
            && stream->abstract != NULL
            && strcmp(stream->ops->label, "Input") == 0)
        {
            input = stream->abstract;

            if (input->body == body) {
                return 0;
            }
        }

    } ZEND_HASH_FOREACH_END();

    zend_list_delete(body_res);

    return 1;
}


/*
 * The request shutdown of the modules in nxt_php_worker_modules[].  The
 * session one writes and closes an active session and drops the session id
 * and the save handler; the filter one frees its copies of the input
 * arrays.  Both test each pointer before they free it, so a second run in
 * a row is harmless: they run at the end of a request and again when the
 * idle state ends before the next one, which also closes a session that
 * the code between two requests started.
 */
static void
nxt_php_worker_modules_shutdown(void)
{
    nxt_uint_t         i;
    const char         *name;
    zend_module_entry  *module;

    for (i = 0; i < nxt_nitems(nxt_php_worker_modules); i++) {
        name = nxt_php_worker_modules[i];

        module = zend_hash_str_find_ptr(&module_registry, name, strlen(name));

        if (module != NULL && module->request_shutdown_func != NULL) {
            nxt_php_worker_module_shutdown(module);
        }
    }

    nxt_php_worker_sid_reset();
}


/*
 * The zend_try is here and not in the loop above: the loop counter would
 * change between the setjmp() and a longjmp(), and could lose its value.
 */
static void
nxt_php_worker_module_shutdown(zend_module_entry *module)
{
    zend_try {
        module->request_shutdown_func(module->type, module->module_number);
    } zend_catch {
        nxt_php_worker.bailout = 1;
    } zend_end_try();
}


/*
 * The constant SID, which session_start() defines as "PHPSESSID=<id>" with
 * session.use_only_cookies=0.  In classic mode it ends with the PHP
 * request; in a worker it would give the session id of one client to the
 * next.  The session RSHUTDOWN keeps it.  It is emptied and not deleted,
 * as php_session_reset_id() does: the VM caches the address of a constant
 * that a script used, for the life of the PHP request, so a deleted one
 * would be read after it was freed.  The next session_start() sets it
 * again.
 */
static void
nxt_php_worker_sid_reset(void)
{
    zval  *sid;

    sid = zend_get_constant_str("SID", nxt_length("SID"));

    if (sid != NULL && Z_TYPE_P(sid) == IS_STRING && Z_STRLEN_P(sid) != 0) {
        zval_ptr_dtor(sid);
        ZVAL_EMPTY_STRING(sid);
    }
}


/*
 * The URL rewriter state of the standard extension, which its RSHUTDOWN
 * frees; the RSHUTDOWN is not exported.  Without the reset, a value of
 * output_add_rewrite_var() or a session id of session.use_trans_sid would
 * be written into the next client's HTML.
 */
static void
nxt_php_worker_url_scanner_reset(url_adapt_state_ex_t *state)
{
    smart_str_free(&state->result);
    smart_str_free(&state->buf);
    smart_str_free(&state->tag);
    smart_str_free(&state->arg);
    smart_str_free(&state->attr_val);
    smart_str_free(&state->form_app);
    smart_str_free(&state->url_app);

    state->active = 0;
    state->tag_type = 0;
    state->attr_type = 0;
}


/*
 * Ends the output and SAPI layers of a request, or of the idle state.  The
 * steps and their order are those of php_request_shutdown().  Each step
 * that can run PHP code has its own zend_try, so the sequence always
 * completes; a bailout is recorded in nxt_php_worker.bailout.
 */
static void
nxt_php_worker_deactivate(void)
{
    php_stream  *body;

    /*
     * The user output buffers reach nxt_php_unbuffered_write(), and with
     * the first output the headers.  In the idle state the output is
     * logged and dropped.
     */
    zend_try {
        php_output_end_all();
    } zend_catch {
        nxt_php_worker.bailout = 1;
    } zend_end_try();

    /*
     * An output handler, a session save handler or a header callback can
     * throw here.  Each exception is reported before the next step, which
     * would not call PHP code with one pending, and before the headers are
     * sent, so that the report can still set the status 500.
     */
    nxt_php_worker_report_exception();

    nxt_php_worker_modules_shutdown();

    nxt_php_worker_report_exception();

    /* Sends the headers if no output sent them, and frees the handlers. */
    zend_try {
        php_output_deactivate();
    } zend_catch {
        nxt_php_worker.bailout = 1;
    } zend_end_try();

    nxt_php_worker_report_exception();

    /*
     * As the RSHUTDOWN of the standard extension: the result of the last
     * stat() would stay for the next request, after another process has
     * changed or removed the file.
     */
    php_clear_stat_cache(0, NULL, 0);

    nxt_php_worker_url_scanner_reset(&BG(url_adapt_session_ex));
    nxt_php_worker_url_scanner_reset(&BG(url_adapt_output_ex));

    /* sapi_deactivate() clears the pointer. */
    body = SG(request_info).request_body;

    /* Prevention of consuming possible unread request body. */
    SG(post_read) = 1;

    /*
     * Frees the header list, the auth strings, the uploaded temporary files
     * and the status line, and resets SG(headers_sent).
     */
    zend_try {
        sapi_deactivate();
    } zend_catch {
        nxt_php_worker.bailout = 1;
    } zend_end_try();

#if (PHP_VERSION_ID < 80600)
    /*
     * Before PHP 8.6, sapi_deactivate() frees these and keeps the pointers
     * (all five in 8.1 and 8.3, the last two in 8.2.30, 8.4 and 8.5), and
     * the next sapi_deactivate() would free them again.  PHP 8.6 clears them
     * itself and has no current_user_length.
     */
    SG(request_info).auth_user = NULL;
    SG(request_info).auth_password = NULL;
    SG(request_info).auth_digest = NULL;
    SG(request_info).content_type_dup = NULL;
    SG(request_info).current_user = NULL;
    SG(request_info).current_user_length = 0;
#endif

    nxt_php_worker_release_bodies(body);

    /* As php_request_shutdown(): a handler of a memory error may raise it. */
    zend_set_memory_limit(PG(memory_limit));
}


/*
 * Reports an exception that PHP code left pending when it was called from
 * the module (the callable, the destructor of its return value, a handler
 * at the end of a request or of the idle state), as PHP reports an
 * uncaught exception at the top of a script: logged, and the status 500
 * when "display_errors" is off and the headers are not sent.  The loop
 * goes on, so the status 255 that the report gives the script is taken
 * back.  The report can leave another exception: one that __toString() of
 * the reported one threw, which PHP names in a warning, or one from a
 * destructor.  It is reported too, up to NXT_PHP_WORKER_REPORTS in a row,
 * and further ones are dropped.  Only exit() leaves an exception pending:
 * an unwind exit, which ends the script.
 */
static void
nxt_php_worker_report_exception(void)
{
    nxt_php_worker_t  *w;

    w = &nxt_php_worker;

    /* After a bailout the script ends; the exception is not reported. */
    if (w->bailout) {
        return;
    }

    w->reports = 0;

    zend_try {

        while (EG(exception) != NULL
               && !zend_is_unwind_exit(EG(exception))
               && !zend_is_graceful_exit(EG(exception)))
        {
            if (w->reports == NXT_PHP_WORKER_REPORTS) {
                zend_clear_exception();
                continue;
            }

            w->reports++;

            w->exit_status = EG(exit_status);
            zend_exception_error(EG(exception), E_ERROR);
            EG(exit_status) = w->exit_status;
        }

    } zend_catch {
        w->bailout = 1;
    } zend_end_try();
}


/*
 * The value of "max_execution_time", which set_time_limit() changes.  The
 * INI_INT() macro is gone in PHP 8.6.
 */
static zend_long
nxt_php_worker_max_execution_time(void)
{
    zend_string  *value;

    value = nxt_php_ini_value("max_execution_time",
                              nxt_length("max_execution_time"));

    return (value != NULL) ? ZEND_STRTOL(ZSTR_VAL(value), NULL, 10) : 0;
}


static void
nxt_php_worker_ini_save(void)
{
    nxt_uint_t   i;
    zend_string  *value;

    for (i = 0; i < NXT_PHP_WORKER_INI; i++) {
        value = nxt_php_ini_value((char *) nxt_php_worker_ini[i].start,
                                  nxt_php_worker_ini[i].length);

        nxt_php_worker.ini[i] = (value != NULL) ? zend_string_copy(value)
                                                : NULL;
    }
}


/*
 * Runs after the RSHUTDOWN of the session extension, which still uses the
 * save handler.  With the "deactivate" stage PHP does not test whether the
 * headers were sent.  No PHP code runs here.  Without "restore" the values
 * are only released: the script ends with the settings of its last request.
 */
static void
nxt_php_worker_ini_restore(nxt_bool_t restore)
{
    nxt_uint_t      i;
    zend_string     *name, *value, *old;
#if (HAVE_PHP_SESSION)
    php_ps_globals  *ps;

    /* PHP refuses the value "user" that it did not set itself. */
    ps = nxt_php_worker_session_globals();

    if (ps != NULL) {
        ps->set_handler = 1;
    }
#endif

    for (i = 0; i < NXT_PHP_WORKER_INI; i++) {
        old = nxt_php_worker.ini[i];
        nxt_php_worker.ini[i] = NULL;

        if (old == NULL) {
            continue;
        }

        value = nxt_php_ini_value((char *) nxt_php_worker_ini[i].start,
                                  nxt_php_worker_ini[i].length);

        if (restore && value != NULL && !zend_string_equals(value, old)) {
            name = zend_string_init((char *) nxt_php_worker_ini[i].start,
                                    nxt_php_worker_ini[i].length, 0);

            (void) zend_alter_ini_entry(name, old, PHP_INI_USER,
                                        PHP_INI_STAGE_DEACTIVATE);

            zend_string_release(name);
        }

        zend_string_release(old);
    }

#if (HAVE_PHP_SESSION)
    if (ps != NULL) {
        ps->set_handler = 0;
    }
#endif
}


#if (HAVE_PHP_SESSION)

/*
 * The globals of the session extension, or NULL.  They are found through
 * the module entry: the extension can be a shared one that is not loaded,
 * so this module must not refer to its symbols.
 */
static php_ps_globals *
nxt_php_worker_session_globals(void)
{
    zend_module_entry  *module;

    module = zend_hash_str_find_ptr(&module_registry, "session",
                                    nxt_length("session"));

    if (module == NULL || module->globals_size != sizeof(php_ps_globals)) {
        return NULL;
    }

#ifdef ZTS
    return TSRMG_BULK(*module->globals_id_ptr, php_ps_globals *);
#else
    return module->globals_ptr;
#endif
}

#endif


/*
 * Keeps the save handler that the script set outside of a request, as a
 * framework does while it boots.  The RSHUTDOWN of the session extension
 * drops it before and after each request, and nxt_php_worker_session_restore()
 * puts it back.  A handler that a request sets ends with that request: it
 * can hold objects of the request.
 */
static void
nxt_php_worker_session_save(void)
{
#if (HAVE_PHP_SESSION)
    zval                      *funcs;
    nxt_uint_t                i;
    php_ps_globals            *ps;
    nxt_php_worker_session_t  *s;

    s = &nxt_php_worker.session;
    s->set = 0;

    ps = nxt_php_worker_session_globals();

    if (ps == NULL) {
        return;
    }

    funcs = (zval *) &ps->mod_user_names;

    /* The first one is "open", which each handler has. */
    if (Z_ISUNDEF(funcs[0])) {
        return;
    }

    for (i = 0; i < NXT_PHP_WORKER_SESSION_FUNCS; i++) {
        ZVAL_COPY(&s->funcs[i], &funcs[i]);
    }

    s->default_mod = ps->default_mod;
#if (PHP_VERSION_ID >= 80600)
    s->object_methods = ps->mod_user_uses_object_methods_as_handlers;
#endif
    s->set = 1;
#endif
}


/*
 * Runs after the RSHUTDOWN of the session extension, so no handler is set.
 * No PHP code runs here.
 */
static void
nxt_php_worker_session_restore(void)
{
#if (HAVE_PHP_SESSION)
    zval                      *funcs;
    nxt_uint_t                i;
    php_ps_globals            *ps;
    nxt_php_worker_session_t  *s;

    s = &nxt_php_worker.session;

    if (!s->set) {
        return;
    }

    ps = nxt_php_worker_session_globals();
    funcs = (zval *) &ps->mod_user_names;

    for (i = 0; i < NXT_PHP_WORKER_SESSION_FUNCS; i++) {
        ZVAL_COPY(&funcs[i], &s->funcs[i]);
    }

    ps->default_mod = s->default_mod;
#if (PHP_VERSION_ID >= 80600)
    ps->mod_user_uses_object_methods_as_handlers = s->object_methods;
#endif
#endif
}


/* The last reference to a handler can run its destructor. */
static void
nxt_php_worker_session_release(void)
{
#if (HAVE_PHP_SESSION)
    nxt_uint_t                i;
    nxt_php_worker_session_t  *s;

    s = &nxt_php_worker.session;

    if (!s->set) {
        return;
    }

    s->set = 0;

    zend_try {
        for (i = 0; i < NXT_PHP_WORKER_SESSION_FUNCS; i++) {
            zval_ptr_dtor(&s->funcs[i]);
        }
    } zend_catch {
        nxt_php_worker.bailout = 1;
    } zend_end_try();
#endif
}


/*
 * Imports the superglobals of the request, as php_hash_environment() does
 * at the request startup.  That function is not called: with
 * "auto_globals_jit" off it would build $_ENV again and lose what the
 * script put there.  $_ENV stays as the script left it.
 */
static void
nxt_php_worker_import_globals(void)
{
    zval              *files;
    zend_auto_global  *ag;

    /* The multipart parser adds to an existing $_FILES array. */
    files = &PG(http_globals)[TRACK_VARS_FILES];
    zval_ptr_dtor_nogc(files);
    ZVAL_UNDEF(files);

    /*
     * The order is that of the registration: $_GET, $_POST, $_COOKIE,
     * $_SERVER, $_ENV, $_REQUEST, $_FILES.  The POST parse fills $_FILES
     * before its callback binds it.
     */
    ZEND_HASH_FOREACH_PTR(CG(auto_globals), ag) {

        if (ag->auto_global_callback == NULL) {
            ag->armed = 0;
            continue;
        }

        if (zend_string_equals_literal(ag->name, "_ENV")) {
            continue;
        }

        /*
         * A JIT superglobal that no compiled code used yet ($_REQUEST) is
         * created by the compiler when code uses it.  $_SERVER is always
         * imported: the code that uses it was compiled when the script
         * booted.
         */
        if (ag->jit
            && !zend_string_equals_literal(ag->name, "_SERVER")
            && !zend_hash_exists(&EG(symbol_table), ag->name))
        {
            ag->armed = 1;
            continue;
        }

        ag->armed = ag->auto_global_callback(ag->name);

    } ZEND_HASH_FOREACH_END();
}


/*
 * Replaces each non-empty superglobal but $_ENV by an empty array, and
 * deletes $_SESSION.  It runs at the start of unit_handle_request(), not
 * after the callable, so that the code between two calls still sees the
 * request it just handled.  Destructors of objects that the script stored
 * in a superglobal run here, in the idle state, where their output cannot
 * reach a client.  A destructor can put data back, so the caller loops
 * until nothing is released.
 */
static nxt_bool_t
nxt_php_worker_release_globals_once(void)
{
    zval              *value, *array, garbage;
    nxt_bool_t        released;
    zend_auto_global  *ag;

    released = (zend_hash_str_del(&EG(symbol_table), "_SESSION",
                                  nxt_length("_SESSION"))
                == SUCCESS);

    ZEND_HASH_FOREACH_PTR(CG(auto_globals), ag) {

        if (ag->auto_global_callback == NULL
            || zend_string_equals_literal(ag->name, "_ENV"))
        {
            continue;
        }

        value = zend_hash_find(&EG(symbol_table), ag->name);
        if (value == NULL) {
            continue;
        }

        array = value;
        ZVAL_DEREF(array);

        if (Z_TYPE_P(array) == IS_ARRAY
            && zend_hash_num_elements(Z_ARRVAL_P(array)) == 0)
        {
            continue;
        }

        ZVAL_COPY_VALUE(&garbage, value);
        ZVAL_EMPTY_ARRAY(value);
        zval_ptr_dtor(&garbage);

        released = 1;

    } ZEND_HASH_FOREACH_END();

    return released;
}


/*
 * Starts the output and SAPI layers for "req", or for the idle state when
 * "req" is NULL.  The steps and their order are those of
 * php_request_startup() and php_execute_script().  The caller catches a
 * bailout.
 */
static void
nxt_php_worker_activate(nxt_unit_request_info_t *req)
{
    zval               oh;
    zend_long          max_execution_time;
    nxt_uint_t         i;
    const char         *name;
    zend_module_entry  *module;

    /* Also clears the "disabled" status that unit_finish_request() set. */
    php_output_activate();

    PG(header_is_being_sent) = 0;
    PG(connection_status) = PHP_CONNECTION_NORMAL;

    /*
     * A new header list, the HEAD flag, the POST body for a known content
     * type, the cookie string, and the input filter.
     */
    sapi_activate();

    SG(sapi_started) = 1;

    if (req == NULL) {
        return;
    }

    max_execution_time = nxt_php_worker_max_execution_time();

    zend_set_timeout((PG(max_input_time) == -1) ? max_execution_time
                                                : PG(max_input_time), 1);

    if (PG(expose_php)) {
        sapi_add_header(SAPI_PHP_VERSION_HEADER,
                        sizeof(SAPI_PHP_VERSION_HEADER) - 1, 1);
    }

#if (PHP_VERSION_ID < 80600)
    if (PG(output_handler) != NULL && PG(output_handler)[0] != '\0') {
        ZVAL_STRING(&oh, PG(output_handler));
#else
    if (PG(output_handler) != NULL && ZSTR_LEN(PG(output_handler)) != 0) {
        ZVAL_STR_COPY(&oh, PG(output_handler));
#endif
        php_output_start_user(&oh, 0, PHP_OUTPUT_HANDLER_STDFLAGS);
        zval_ptr_dtor(&oh);

    } else if (PG(output_buffering)) {
        php_output_start_user(NULL, (PG(output_buffering) > 1)
                                    ? PG(output_buffering) : 0,
                              PHP_OUTPUT_HANDLER_STDFLAGS);

    } else if (PG(implicit_flush)) {
        php_output_set_implicit_flush(1);
    }

    nxt_php_worker_import_globals();

    /*
     * After the import, as zend_activate_modules() runs after
     * php_hash_environment(): "session.auto_start" needs $_COOKIE.
     */
    for (i = 0; i < nxt_nitems(nxt_php_worker_modules); i++) {
        name = nxt_php_worker_modules[i];

        module = zend_hash_str_find_ptr(&module_registry, name, strlen(name));

        if (module != NULL && module->request_startup_func != NULL) {
            module->request_startup_func(module->type, module->module_number);
        }
    }

    /*
     * As php_execute_script(): the timer of the request.  The wait in
     * unit_handle_request() stopped the one of the previous request.
     */
    if (PG(max_input_time) != -1) {
        zend_set_timeout(max_execution_time, 0);
    }
}


/*
 * The request startup of "req", without the error handler that the script
 * set with set_error_handler().  In classic mode no user handler exists at
 * that point, and the diagnostics of the startup ("Input variables
 * exceeded", "POST Content-Length ... exceeds the limit") go to the log.
 * A handler that throws, as frameworks install one, would fail the startup
 * and end the process; one that prints would write into the response.  No
 * PHP code runs here, so the handler stack and the exception handler need
 * nothing.  The handler is put back on every path, after a bailout too.
 */
static void
nxt_php_worker_request_startup(nxt_unit_request_info_t *req)
{
    nxt_php_worker_t  *w;

    w = &nxt_php_worker;

    ZVAL_COPY_VALUE(&w->error_handler, &EG(user_error_handler));
    ZVAL_UNDEF(&EG(user_error_handler));

    zend_try {
        nxt_php_worker_activate(req);
    } zend_catch {
        w->bailout = 1;
    } zend_end_try();

    zval_ptr_dtor(&EG(user_error_handler));
    ZVAL_COPY_VALUE(&EG(user_error_handler), &w->error_handler);
    ZVAL_UNDEF(&w->error_handler);
}


/*
 * Runs the callable of the current unit_handle_request() call for "req":
 * from the libunit request handler, or from unit_handle_request() for a
 * parked request.
 */
static void
nxt_php_worker_request(nxt_unit_request_info_t *req)
{
    zval               retval;
    nxt_php_worker_t   *w;
    nxt_php_run_ctx_t  *ctx;

    w = &nxt_php_worker;
    ctx = &w->ctx;

    w->handled = 1;
    w->served = 1;

    /*
     * idle -> request.  As in nxt_php_execute(), the diagnostics of the
     * request startup (such as "Input variables exceeded") must not start
     * the response with the status 200 before the callable runs.
     */
    w->display_errors = PG(display_errors);
    PG(display_errors) = 0;

    nxt_php_worker_session_save();

    zend_try {
        nxt_php_worker_deactivate();
        nxt_php_worker_session_restore();
        nxt_php_worker_request_info(req);
        nxt_php_worker_request_startup(req);

    } zend_catch {
        w->bailout = 1;
    } zend_end_try();

    PG(display_errors) = w->display_errors;

    /*
     * A memory error while PHP parses the request body ends in a bailout
     * or, with a script frame on the stack, in a pending exit.  The state
     * of the engine is not known then, so the process ends, as
     * nxt_php_execute() ends it after a failed php_request_startup().
     */
    if (nxt_slow_path(w->bailout || EG(exception) != NULL)) {
        nxt_unit_req_alert(req, "PHP worker request startup failed, "
                           "the worker exits");

        SG(server_context) = NULL;
        nxt_unit_request_done(req, NXT_UNIT_ERROR);

        exit(1);
    }

    nxt_php_worker_ini_save();

    ZVAL_UNDEF(&retval);

    w->fci.retval = &retval;
    w->fci.params = NULL;
    w->fci.param_count = 0;

    zend_try {
        (void) zend_call_function(&w->fci, &w->fcc);

        /* The return value is ignored; its destructor may run PHP code. */
        zval_ptr_dtor(&retval);

    } zend_catch {
        w->bailout = 1;
    } zend_end_try();

    /* An uncaught exception; the loop goes on. */
    nxt_php_worker_report_exception();

    if (w->bailout || EG(exception) != NULL) {
        /*
         * A fatal error, or exit(): after the report only an unwind exit
         * is left pending.  The request stays open: the script ends, its
         * shutdown functions can still answer, and nxt_php_worker_run()
         * completes the response after php_request_shutdown(), as
         * nxt_php_execute() does.
         */
        nxt_php_worker_ini_restore(0);

        if (!w->bailout) {
            nxt_php_worker_session_release();
        }

        return;
    }

    /* request -> idle. */
    nxt_php_worker_deactivate();
    nxt_php_worker_ini_restore(1);
    nxt_php_worker_session_restore();
    nxt_php_worker_session_release();

    /* NULL after unit_finish_request(). */
    if (ctx->req != NULL) {
        nxt_unit_request_done(ctx->req, NXT_UNIT_OK);
    }

    nxt_php_worker_request_info(NULL);

    zend_try {
        nxt_php_worker_activate(NULL);
    } zend_catch {
        w->bailout = 1;
    } zend_end_try();
}


static void
nxt_php_worker_request_handler(nxt_unit_request_info_t *req)
{
    uint8_t           app_target;
    nxt_php_worker_t  *w;

    w = &nxt_php_worker;

    /*
     * Another target of the application.  Its request is read only while
     * the worker script waits in unit_handle_request(), and nothing can
     * serve it.
     */
    app_target = req->request->app_target;

    if (nxt_slow_path(app_target != w->index)) {
        if (!w->alerted) {
            w->alerted = 1;

            nxt_unit_req_alert(req, "PHP target %d is not served: the "
                               "application runs a worker target",
                               (int) app_target);
        }

        (void) nxt_unit_response_init(req, NXT_HTTP_INTERNAL_SERVER_ERROR,
                                      0, 0);
        nxt_unit_request_done(req, NXT_UNIT_OK);

        return;
    }

    if (!w->in_call || w->handled || w->bailout || EG(exception) != NULL) {
        nxt_php_worker_park(req);
        return;
    }

    w->in_callback = 1;

    nxt_php_worker_request(req);

    w->in_callback = 0;
}


/*
 * Waits for one request, runs the callable for it and completes the
 * response.  Returns true for a handled request, and false when the
 * process must stop.
 */
PHP_FUNCTION(unit_handle_request)
{
    zend_fcall_info          fci;
    nxt_php_worker_t         *w;
    zend_fcall_info_cache    fcc;
    nxt_unit_request_info_t  *req;

    ZEND_PARSE_PARAMETERS_START(1, 1)
        Z_PARAM_FUNC(fci, fcc)
    ZEND_PARSE_PARAMETERS_END();

    w = &nxt_php_worker;

    if (nxt_slow_path(w->target == NULL)) {
        zend_throw_exception(spl_ce_RuntimeException, "unit_handle_request() "
                             "called while not in worker mode", 0);
        RETURN_THROWS();
    }

    /*
     * From the callable, or from a shutdown function after the callable
     * ended the script.  libunit is not entered: a nested request would
     * share the output and SAPI layers of the open one.
     */
    if (nxt_slow_path(w->in_call || w->ctx.req != NULL)) {
        zend_throw_exception(spl_ce_RuntimeException, "unit_handle_request() "
                             "called from a request handler", 0);
        RETURN_THROWS();
    }

    w->called = 1;

#if (NXT_PHP_OPCACHE_RESTART)
    /* After a request, never before the first one: no fork loop. */
    if (w->handled && w->parked == NULL && nxt_php_opcache_restarts != NULL
        && w->restarts != __atomic_load_n(nxt_php_opcache_restarts,
                                          __ATOMIC_RELAXED))
    {
        /*
         * libunit can hold requests that wait for their bodies.  They are
         * served first: the quit handler runs after the last of them.
         */
        nxt_unit_ctx_quit(nxt_php_unit_ctx);
    }
#endif

    /*
     * A shutdown function or a destructor after the script ended, by a
     * fatal error, exit() or the end of its loop.  libunit is not entered
     * again: after a bailout, the request handler would park every request
     * and the call would never return.
     */
    if (w->quit || w->ended) {
        if (!w->left) {
            w->left = 1;
            RETURN_FALSE;
        }

        /*
         * A script that ignores the result would call again for ever and
         * the process would never exit.  The script ends as exit() ends
         * it, so its shutdown functions and destructors run.
         */
        nxt_unit_warn(nxt_php_unit_ctx, "unit_handle_request() called again "
                      "after it returned false, the script ends");

        zend_throw_unwind_exit();
        RETURN_THROWS();
    }

    while (nxt_php_worker_release_globals_once()) {
        /* void */
    }

    if (EG(exception) != NULL) {
        RETURN_THROWS();
    }

    /*
     * The timer of the previous request has run through the code between
     * the two calls; the wait for a request is not limited.  A ZTS PHP on
     * Linux has a wall-clock timer, so the wait would hit it.
     */
    zend_unset_timeout();

    w->fci = fci;
    w->fcc = fcc;
    w->in_call = 1;
    w->handled = 0;

    req = nxt_php_worker_unpark();

    if (req != NULL) {
        nxt_php_worker_request(req);

    } else {
        /* nxt_unit_run_once() waits in poll() with a timeout and retries. */
        while (!w->handled && !w->quit) {
            if (nxt_unit_run_once(nxt_php_unit_ctx) == NXT_UNIT_ERROR) {
                w->quit = 1;
            }
        }
    }

    w->in_call = 0;

    /* A bailout caught in the libunit callback; libunit is left now. */
    if (nxt_slow_path(w->bailout)) {
        zend_bailout();
    }

    /*
     * exit() in the callable or in a handler at the end of the request:
     * the script unwinds as exit() unwinds it.  Other exceptions have been
     * reported and cleared.
     */
    if (nxt_slow_path(EG(exception) != NULL)) {
        RETURN_THROWS();
    }

    if (!w->handled) {
        w->left = 1;
        RETURN_FALSE;
    }

    RETURN_TRUE;
}


PHP_FUNCTION(unit_is_worker)
{
    ZEND_PARSE_PARAMETERS_NONE();

    RETURN_BOOL(nxt_php_worker.target != NULL);
}


/*
 * The headers of the current request.  The router sends the names in the
 * CGI form ("HTTP_ACCEPT_LANGUAGE"); they are rebuilt as PHP-FPM's
 * getallheaders() does: without "HTTP_", '_' as '-', each word capitalized
 * ("Accept-Language").  The request is in shared memory that other
 * processes can write, so each length is read once.
 */
PHP_FUNCTION(unit_request_headers)
{
    zval                zv;
    char                c, *name, *p;
    size_t              i, len;
    uint8_t             name_length;
    uint32_t            n, fields_count, value_length;
    nxt_bool_t          first;
    zend_string         *key;
    nxt_unit_field_t    *f;
    nxt_php_run_ctx_t   *ctx;
    nxt_unit_request_t  *r;

    ZEND_PARSE_PARAMETERS_NONE();

    array_init(return_value);

    ctx = SG(server_context);

    if (ctx == NULL || ctx->req == NULL) {
        return;
    }

    r = ctx->req->request;

    fields_count = r->fields_count;

    for (n = 0; n < fields_count; n++) {
        f = &r->fields[n];

        name_length = f->name_length;
        value_length = f->value_length;

        if (name_length <= nxt_length("HTTP_")) {
            continue;
        }

        name = nxt_unit_sptr_get(&f->name);

        if (memcmp(name, "HTTP_", nxt_length("HTTP_")) != 0) {
            continue;
        }

        name += nxt_length("HTTP_");
        len = name_length - nxt_length("HTTP_");

        key = zend_string_alloc(len, 0);
        p = ZSTR_VAL(key);

        first = 1;

        for (i = 0; i < len; i++) {
            c = name[i];

            if (c == '_') {
                p[i] = '-';
                first = 1;
                continue;
            }

            p[i] = first ? c : nxt_lowcase(c);
            first = 0;
        }

        p[len] = '\0';

        ZVAL_STRINGL(&zv, nxt_unit_sptr_get(&f->value), value_length);

        zend_symtable_update(Z_ARRVAL_P(return_value), key, &zv);

        zend_string_release(key);
    }
}


/* The apache_response_headers() of PHP's cli server. */
static void
nxt_php_worker_add_response_header(sapi_header_struct *h, zval *return_value)
{
    char    *colon, *value, *end;
    size_t  len;

    colon = memchr(h->header, ':', h->header_len);
    if (colon == NULL) {
        return;
    }

    len = colon - h->header;

    while (len != 0
           && (h->header[len - 1] == ' ' || h->header[len - 1] == '\t'))
    {
        len--;
    }

    if (len == 0) {
        return;
    }

    end = h->header + h->header_len;
    value = colon + 1;

    while (value < end && (*value == ' ' || *value == '\t')) {
        value++;
    }

    add_assoc_stringl_ex(return_value, h->header, len, value, end - value);
}


/*
 * The headers queued with header() so far.  False without a SAPI context,
 * as in an "opcache.preload" script.
 */
PHP_FUNCTION(unit_response_headers)
{
    ZEND_PARSE_PARAMETERS_NONE();

    if (SG(server_context) == NULL) {
        RETURN_FALSE;
    }

    array_init(return_value);

    zend_llist_apply_with_argument(&SG(sapi_headers).headers,
                                   (llist_apply_with_arg_func_t)
                                   nxt_php_worker_add_response_header,
                                   return_value);
}


/* Drops the live static variables of one function, and counts it. */
static zend_long
nxt_php_worker_reset_function(zend_function *f)
{
    HashTable  *vars;

    if (f->type != ZEND_USER_FUNCTION
        || f->op_array.static_variables == NULL
        || !ZEND_MAP_PTR(f->op_array.static_variables_ptr))
    {
        return 0;
    }

    vars = ZEND_MAP_PTR_GET(f->op_array.static_variables_ptr);

    if (vars == NULL) {
        return 0;
    }

    /* First the pointer: a destructor may call the function again. */
    ZEND_MAP_PTR_SET(f->op_array.static_variables_ptr, NULL);
    zend_array_destroy(vars);

    return 1;
}


static nxt_bool_t
nxt_php_worker_class_matches(zend_string *name, HashTable *prefixes)
{
    zval  *prefix;

    ZEND_HASH_FOREACH_VAL(prefixes, prefix) {
        if (Z_TYPE_P(prefix) == IS_STRING
            && ZSTR_LEN(name) >= Z_STRLEN_P(prefix)
            && zend_binary_strcasecmp(ZSTR_VAL(name), Z_STRLEN_P(prefix),
                                      Z_STRVAL_P(prefix), Z_STRLEN_P(prefix))
               == 0)
        {
            return 1;
        }
    } ZEND_HASH_FOREACH_END();

    return 0;
}


/*
 * Resets "static $x" variables, which PHP code cannot reach, as
 * shutdown_executor() does at the end of a classic request: the next call
 * of the function starts from the declared value.
 *
 * The tables are walked by index and read again in each step, because a
 * destructor can run any code: it can load a class, and the tables grow.
 */
PHP_FUNCTION(unit_reset_statics)
{
    Bucket            *b;
    uint32_t          i, j;
    zend_long         n;
    HashTable         *prefixes, *keep;
    zend_class_entry  *ce;

    keep = NULL;

    ZEND_PARSE_PARAMETERS_START(1, 2)
        Z_PARAM_ARRAY_HT(prefixes)
        Z_PARAM_OPTIONAL
        Z_PARAM_ARRAY_HT(keep)
    ZEND_PARSE_PARAMETERS_END();

    n = 0;

    for (i = 0; i < EG(function_table)->nNumUsed; i++) {
        b = &EG(function_table)->arData[i];

        if (Z_TYPE(b->val) != IS_PTR || b->key == NULL
            || (keep != NULL && zend_hash_exists(keep, b->key)))
        {
            continue;
        }

        n += nxt_php_worker_reset_function(Z_PTR(b->val));
    }

    for (i = 0; i < EG(class_table)->nNumUsed; i++) {
        b = &EG(class_table)->arData[i];

        /* Not IS_PTR: a class_alias(), the class has its own entry. */
        if (Z_TYPE(b->val) != IS_PTR) {
            continue;
        }

        ce = Z_PTR(b->val);

        if (ce->type != ZEND_USER_CLASS
            || !(ce->ce_flags & ZEND_HAS_STATIC_IN_METHODS)
            || !nxt_php_worker_class_matches(ce->name, prefixes))
        {
            continue;
        }

        for (j = 0; j < ce->function_table.nNumUsed; j++) {
            b = &ce->function_table.arData[j];

            if (Z_TYPE(b->val) == IS_PTR) {
                n += nxt_php_worker_reset_function(Z_PTR(b->val));
            }
        }
    }

    RETURN_LONG(n);
}


#if (NXT_PHP_OPCACHE_RESTART)

static void
nxt_php_opcache_restart_hook(int reason)
{
    __atomic_add_fetch(nxt_php_opcache_restarts, 1, __ATOMIC_RELAXED);

    if (nxt_php_opcache_hook != NULL) {
        nxt_php_opcache_hook(reason);
    }
}


static nxt_bool_t
nxt_php_opcache_restart_pending(void)
{
    zval           param, retval, *value;
    nxt_bool_t     pending;
    zend_function  *fn;

    fn = zend_hash_str_find_ptr(EG(function_table), "opcache_get_status",
                                nxt_length("opcache_get_status"));
    if (fn == NULL) {
        return 0;
    }

    ZVAL_FALSE(&param);
    ZVAL_UNDEF(&retval);

    zend_call_known_function(fn, NULL, NULL, &retval, 1, &param, NULL);

    pending = 0;

    if (Z_TYPE(retval) == IS_ARRAY) {
        value = zend_hash_str_find(Z_ARRVAL(retval), "restart_pending",
                                   nxt_length("restart_pending"));
        pending = (value != NULL && Z_TYPE_P(value) == IS_TRUE);
    }

    zval_ptr_dtor(&retval);

    return pending;
}

#endif


/*
 * Runs the worker script and returns the exit status of the process.
 *
 * The script can end by itself: exit(), a fatal error, the end of its loop.
 * libunit can hold requests then, parked ones and ones that wait for their
 * bodies, and the router cannot give them to another process.  So the
 * context stops gracefully, and the script runs again, as a new PHP request,
 * for the requests that are left.  It does not run without a request to
 * serve, nor again after a run that served none, so this ends.
 */
static int
nxt_php_worker_run(void)
{
    int                      ret, status;
    nxt_php_worker_t         *w;
    nxt_unit_request_info_t  *req;

    w = &nxt_php_worker;
    status = 0;

    for ( ;; ) {
        ret = nxt_php_worker_script();

        if (w->quit) {
            break;
        }

        /* The status of the first run that failed. */
        if (status == 0) {
            status = ret;
        }

        /* It has been reported. */
        if (!w->called) {
            break;
        }

        if (w->served) {
            nxt_unit_ctx_quit(nxt_php_unit_ctx);

            /* The request handler parks a request: no script runs. */
            while (!w->quit && w->parked == NULL) {
                if (nxt_unit_run_once(nxt_php_unit_ctx) == NXT_UNIT_ERROR) {
                    w->quit = 1;
                }
            }
        }

        if (!w->served || w->parked == NULL) {
            nxt_unit_log(nxt_php_unit_ctx,
                         (ret == 0) ? NXT_UNIT_LOG_NOTICE : NXT_UNIT_LOG_WARN,
                         "PHP worker script ended with status %d, the worker "
                         "exits", ret);
            break;
        }

        nxt_unit_log(nxt_php_unit_ctx,
                     (ret == 0) ? NXT_UNIT_LOG_NOTICE : NXT_UNIT_LOG_WARN,
                     "PHP worker script ended with status %d, it runs again "
                     "for the requests that the worker holds", ret);
    }

    /*
     * No script serves the requests that are left.  Each is read to its end
     * and gets an error: if the process just exited, the router would miss
     * one that has not been acknowledged for two deadlines.
     */
    nxt_unit_ctx_quit(nxt_php_unit_ctx);

    for ( ;; ) {
        while ((req = nxt_php_worker_unpark()) != NULL) {
            nxt_unit_req_warn(req, "PHP worker script ended, the request is "
                              "not processed");

            nxt_unit_request_done(req, NXT_UNIT_ERROR);
        }

        if (w->quit) {
            break;
        }

        if (nxt_unit_run_once(nxt_php_unit_ctx) == NXT_UNIT_ERROR) {
            break;
        }
    }

    return status;
}


/*
 * Runs the worker script once, as one PHP request, and returns its exit
 * status.
 */
static int
nxt_php_worker_script(void)
{
    int                status, err;
    const char         *filename;
    nxt_php_worker_t   *w;
    zend_file_handle   file_handle;
    nxt_php_run_ctx_t  *ctx;

    w = &nxt_php_worker;
    ctx = &w->ctx;

    nxt_memzero(ctx, sizeof(nxt_php_run_ctx_t));

    w->called = 0;
    w->left = 0;
    w->in_call = 0;
    w->handled = 0;
    w->served = 0;
    w->ended = 0;
    w->bailout = 0;
    w->reports = 0;

    ctx->root = &w->target->root;
    ctx->index = &w->target->index;
    ctx->script_filename = w->target->script_filename;
    ctx->script_dirname = w->target->script_dirname;
    ctx->script_name = w->target->script_name;
    ctx->static_script = 1;

    filename = (const char *) ctx->script_filename.start;

    SG(server_context) = ctx;
    SG(options) |= SAPI_OPTION_NO_CHDIR;

    nxt_php_worker_request_info(NULL);

    SG(sapi_headers).http_response_code = 200;

    /*
     * A client that closed its connection must not end the worker script:
     * php_handle_aborted_connection() bails out otherwise.  The write
     * fails, and the output of the request is disabled.
     */
    PG(ignore_user_abort) = 1;

    if (nxt_slow_path(php_request_startup() == FAILURE)) {
        nxt_unit_alert(nxt_php_unit_ctx, "PHP worker: php_request_startup() "
                       "failed, the worker exits");

        SG(server_context) = NULL;

        return 1;
    }

#if (NXT_PHP_OPCACHE_RESTART)
    if (nxt_php_opcache_restarts != NULL) {
        w->restarts = __atomic_load_n(nxt_php_opcache_restarts,
                                      __ATOMIC_RELAXED);

        /*
         * Another worker still holds the cache, so this process runs without
         * OPcache.  It serves one request and leaves too.
         */
        if (nxt_php_opcache_restart_pending()) {
            w->restarts--;
        }
    }
#endif

    /*
     * Once: classic mode sets the directory on every request, a worker
     * keeps it as it keeps all its state, a chdir() of the script included.
     */
    nxt_php_vcwd_chdir(NULL, ctx->script_dirname.start);

    /*
     * The script is opened once for each run, so the OPcache gate of
     * nxt_php_execute() would save nothing.
     */
    zend_stream_init_filename(&file_handle, filename);

    errno = 0;

    if (nxt_slow_path(nxt_php_stream_open(&file_handle) == FAILURE)) {
        err = errno;

        nxt_unit_alert(nxt_php_unit_ctx, "PHP worker script \"%s\" cannot be "
                       "opened (%d: %s), the worker exits",
                       filename, err, strerror(err));

        zend_destroy_file_handle(&file_handle);

        SG(post_read) = 1;
        php_request_shutdown(NULL);
        SG(server_context) = NULL;

        return 1;
    }

    php_execute_script(&file_handle);

    /* unit_handle_request() in a shutdown function returns false. */
    w->ended = 1;

    /* 0, the argument of exit(), or 255 after a fatal error. */
    status = EG(exit_status);

    zend_destroy_file_handle(&file_handle);

    /* Prevention of consuming possible unread request body. */
    SG(post_read) = 1;

    /*
     * The shutdown functions and destructors run here.  If the script ended
     * inside a request, by exit() or a fatal error in the callable, they
     * still reach the client, and the response is built here, unless a
     * QUIT has closed the request meanwhile.
     */
    php_request_shutdown(NULL);

    SG(server_context) = NULL;

    /* The resource list has freed the held bodies. */
    nxt_free(w->held);
    w->held = NULL;
    w->nheld = 0;
    w->held_size = 0;

    /* NULL if the close handler has completed the request. */
    if (ctx->req != NULL) {
        nxt_unit_request_done(ctx->req, NXT_UNIT_OK);
        ctx->req = NULL;
    }

    if (!w->called && !w->quit) {
        nxt_unit_alert(nxt_php_unit_ctx, "PHP worker script \"%s\" ended "
                       "without a call to unit_handle_request(), "
                       "the worker exits", filename);

        return (status != 0) ? status : 1;
    }

    return status;
}

#endif
