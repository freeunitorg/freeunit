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
static void nxt_php_check_client(nxt_unit_request_info_t *req TSRMLS_DC);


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

/* PHP extension functions */
static const zend_function_entry  nxt_php_ext_functions[] = {
    ZEND_FE(fastcgi_finish_request, arginfo_fastcgi_finish_request)
    ZEND_FE_END
};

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
     */

    nxt_unit_request_done_detached(ctx->req, NXT_UNIT_OK);
    ctx->req = NULL;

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

    unit_ctx = nxt_unit_init(&php_init);
    if (nxt_slow_path(unit_ctx == NULL)) {
        goto fail;
    }

    nxt_php_unit_ctx = unit_ctx;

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
    nxt_unit_field_t  *f;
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
    SG(request_info).request_uri = nxt_unit_sptr_get(&r->target);
    SG(request_info).request_method = nxt_unit_sptr_get(&r->method);

    SG(request_info).proto_num = 1001;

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
        nxt_php_check_client(ctx->req TSRMLS_CC);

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

    nxt_php_check_client(ctx->req TSRMLS_CC);
}


/*
 * Let connection_aborted() and connection_status() tell the script that its
 * client is gone.  The script runs on, also with ignore_user_abort off: until
 * now it did, and php_handle_aborted_connection() would stop it here.
 */

static void
nxt_php_check_client(nxt_unit_request_info_t *req TSRMLS_DC)
{
    if (nxt_slow_path(nxt_unit_request_is_aborted(req))) {
        PG(connection_status) |= PHP_CONNECTION_ABORTED;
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
    if (ctx == NULL || ctx->req == NULL) {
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
