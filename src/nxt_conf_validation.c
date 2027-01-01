
/*
 * Copyright (C) Valentin V. Bartenev
 * Copyright (C) NGINX, Inc.
 * Copyright 2024, Alejandro Colomar <alx@kernel.org>
 */

#include <nxt_main.h>
#include <nxt_conf.h>
#include <nxt_cert.h>
#include <nxt_script.h>
#include <nxt_router.h>
#include <nxt_http.h>
#include <nxt_http_limit_req.h>
#include <nxt_sockaddr.h>
#include <nxt_http_route_addr.h>
#include <nxt_http_compression.h>
#include <nxt_regex.h>


typedef enum {
    NXT_CONF_VLDT_NULL    = 1 << NXT_CONF_NULL,
    NXT_CONF_VLDT_BOOLEAN = 1 << NXT_CONF_BOOLEAN,
    NXT_CONF_VLDT_INTEGER = 1 << NXT_CONF_INTEGER,
    NXT_CONF_VLDT_NUMBER  = (1 << NXT_CONF_NUMBER) | NXT_CONF_VLDT_INTEGER,
    NXT_CONF_VLDT_STRING  = 1 << NXT_CONF_STRING,
    NXT_CONF_VLDT_ARRAY   = 1 << NXT_CONF_ARRAY,
    NXT_CONF_VLDT_OBJECT  = 1 << NXT_CONF_OBJECT,
} nxt_conf_vldt_type_t;

#define NXT_CONF_VLDT_ANY_TYPE  (NXT_CONF_VLDT_NULL                           \
                                 |NXT_CONF_VLDT_BOOLEAN                       \
                                 |NXT_CONF_VLDT_NUMBER                        \
                                 |NXT_CONF_VLDT_STRING                        \
                                 |NXT_CONF_VLDT_ARRAY                         \
                                 |NXT_CONF_VLDT_OBJECT)


typedef enum {
    NXT_CONF_VLDT_REQUIRED  = 1 << 0,
    NXT_CONF_VLDT_TSTR      = 1 << 1,
} nxt_conf_vldt_flags_t;


typedef nxt_int_t (*nxt_conf_vldt_handler_t)(nxt_conf_validation_t *vldt,
                                             nxt_conf_value_t *value,
                                             void *data);
typedef nxt_int_t (*nxt_conf_vldt_member_t)(nxt_conf_validation_t *vldt,
                                            nxt_str_t *name,
                                            nxt_conf_value_t *value);
typedef nxt_int_t (*nxt_conf_vldt_element_t)(nxt_conf_validation_t *vldt,
                                             nxt_conf_value_t *value);


typedef struct nxt_conf_vldt_object_s  nxt_conf_vldt_object_t;

struct nxt_conf_vldt_object_s {
    nxt_str_t                     name;
    nxt_conf_vldt_type_t          type:32;
    nxt_conf_vldt_flags_t         flags:32;
    nxt_conf_vldt_handler_t       validator;

    union {
        nxt_conf_vldt_object_t    *members;
        nxt_conf_vldt_object_t    *next;
        nxt_conf_vldt_member_t    object;
        nxt_conf_vldt_element_t   array;
        const char                *string;
    } u;
};


#define NXT_CONF_VLDT_NEXT(next)  { .u.members = next }
#define NXT_CONF_VLDT_END         { .name = nxt_null_string }


static nxt_int_t nxt_conf_vldt_type(nxt_conf_validation_t *vldt,
    const nxt_str_t *name, nxt_conf_value_t *value, nxt_conf_vldt_type_t type);
static nxt_int_t nxt_conf_vldt_verror(nxt_conf_validation_t *vldt,
    const char *fmt, va_list args);
static nxt_int_t nxt_conf_vldt_error(nxt_conf_validation_t *vldt,
    const char *fmt, ...);
static nxt_int_t nxt_conf_vldt_member_error(nxt_conf_validation_t *vldt,
    const nxt_str_t *member, const char *fmt, ...);
static nxt_int_t nxt_conf_vldt_var(nxt_conf_validation_t *vldt,
    const nxt_str_t *name, nxt_str_t *value);
static nxt_int_t nxt_conf_vldt_if(nxt_conf_validation_t *vldt,
    nxt_conf_value_t *value, void *data);
nxt_inline nxt_int_t nxt_conf_vldt_unsupported(nxt_conf_validation_t *vldt,
    nxt_conf_value_t *value, void *data)
    NXT_MAYBE_UNUSED;

static nxt_int_t nxt_conf_vldt_mtypes(nxt_conf_validation_t *vldt,
    nxt_conf_value_t *value, void *data);
static nxt_int_t nxt_conf_vldt_mtypes_type(nxt_conf_validation_t *vldt,
    nxt_str_t *name, nxt_conf_value_t *value);
static nxt_int_t nxt_conf_vldt_mtypes_extension(nxt_conf_validation_t *vldt,
    nxt_conf_value_t *value);
static nxt_int_t nxt_conf_vldt_listener(nxt_conf_validation_t *vldt,
    nxt_str_t *name, nxt_conf_value_t *value);
#if (NXT_TLS)
#if (NXT_HAVE_TLS_MODULE)
static nxt_int_t nxt_conf_vldt_tls(nxt_conf_validation_t *vldt,
    nxt_conf_value_t *value, void *data);
#endif
static nxt_int_t nxt_conf_vldt_certificate(nxt_conf_validation_t *vldt,
    nxt_conf_value_t *value, void *data);
#if (NXT_HAVE_OPENSSL_CONF_CMD)
static nxt_int_t nxt_conf_vldt_object_conf_commands(nxt_conf_validation_t *vldt,
    nxt_conf_value_t *value, void *data);
#endif
static nxt_int_t nxt_conf_vldt_certificate_element(nxt_conf_validation_t *vldt,
    nxt_conf_value_t *value);
static nxt_int_t nxt_conf_vldt_tls_cache_size(nxt_conf_validation_t *vldt,
    nxt_conf_value_t *value, void *data);
static nxt_int_t nxt_conf_vldt_tls_timeout(nxt_conf_validation_t *vldt,
    nxt_conf_value_t *value, void *data);
#if (NXT_HAVE_OPENSSL_TLSEXT)
static nxt_int_t nxt_conf_vldt_ticket_key(nxt_conf_validation_t *vldt,
    nxt_conf_value_t *value, void *data);
static nxt_int_t nxt_conf_vldt_ticket_key_element(nxt_conf_validation_t *vldt,
    nxt_conf_value_t *value);
#endif
#endif
static nxt_int_t nxt_conf_vldt_action(nxt_conf_validation_t *vldt,
    nxt_conf_value_t *value, void *data);
static nxt_int_t nxt_conf_vldt_pass(nxt_conf_validation_t *vldt,
    nxt_conf_value_t *value, void *data);
static nxt_int_t nxt_conf_vldt_return(nxt_conf_validation_t *vldt,
    nxt_conf_value_t *value, void *data);
static nxt_int_t nxt_conf_vldt_index(nxt_conf_validation_t *vldt,
    nxt_conf_value_t *value, void *data);
static nxt_int_t nxt_conf_vldt_share(nxt_conf_validation_t *vldt,
    nxt_conf_value_t *value, void *data);
static nxt_int_t nxt_conf_vldt_share_element(nxt_conf_validation_t *vldt,
    nxt_conf_value_t *value);
static nxt_int_t nxt_conf_vldt_proxy(nxt_conf_validation_t *vldt,
    nxt_conf_value_t *value, void *data);
static nxt_int_t nxt_conf_vldt_python(nxt_conf_validation_t *vldt,
    nxt_conf_value_t *value, void *data);
static nxt_int_t nxt_conf_vldt_python_path(nxt_conf_validation_t *vldt,
    nxt_conf_value_t *value, void *data);
static nxt_int_t nxt_conf_vldt_python_path_element(nxt_conf_validation_t *vldt,
    nxt_conf_value_t *value);
static nxt_int_t nxt_conf_vldt_python_protocol(nxt_conf_validation_t *vldt,
    nxt_conf_value_t *value, void *data);
static nxt_int_t nxt_conf_vldt_python_prefix(nxt_conf_validation_t *vldt,
    nxt_conf_value_t *value, void *data);
static nxt_int_t nxt_conf_vldt_listen_threads(nxt_conf_validation_t *vldt,
    nxt_conf_value_t *value, void *data);
static nxt_int_t nxt_conf_vldt_min_rate(nxt_conf_validation_t *vldt,
    nxt_conf_value_t *value, void *data);
static nxt_int_t nxt_conf_vldt_msec(nxt_conf_validation_t *vldt,
    nxt_conf_value_t *value, void *data);
static nxt_int_t nxt_conf_vldt_requests(nxt_conf_validation_t *vldt,
    nxt_conf_value_t *value, void *data);
static nxt_int_t nxt_conf_vldt_restored_range(nxt_conf_validation_t *vldt,
    const char *name, int64_t min, int64_t max, const char *effect);
static nxt_int_t nxt_conf_vldt_size(nxt_conf_validation_t *vldt,
    nxt_conf_value_t *value, void *data);
static nxt_int_t nxt_conf_vldt_threads(nxt_conf_validation_t *vldt,
    nxt_conf_value_t *value, void *data);
static nxt_int_t nxt_conf_vldt_thread_stack_size(nxt_conf_validation_t *vldt,
    nxt_conf_value_t *value, void *data);
static nxt_int_t nxt_conf_vldt_compressors(nxt_conf_validation_t *vldt,
    nxt_conf_value_t *value, void *data);
static nxt_int_t nxt_conf_vldt_compression_object(
    nxt_conf_validation_t *vldt, nxt_conf_value_t *value, void *data);
static nxt_int_t nxt_conf_vldt_compression(nxt_conf_validation_t *vldt,
    nxt_conf_value_t *value);
static nxt_int_t nxt_conf_vldt_limit_req(nxt_conf_validation_t *vldt,
    nxt_conf_value_t *value, void *data);
static nxt_int_t nxt_conf_vldt_limit_req_rate(nxt_conf_validation_t *vldt,
    nxt_conf_value_t *value, void *data);
static nxt_int_t nxt_conf_vldt_limit_req_burst(nxt_conf_validation_t *vldt,
    nxt_conf_value_t *value, void *data);
static nxt_int_t nxt_conf_vldt_limit_req_zone(nxt_conf_validation_t *vldt,
    nxt_conf_value_t *value, void *data);
static nxt_int_t nxt_conf_vldt_limit_req_key(nxt_conf_validation_t *vldt,
    nxt_conf_value_t *value, void *data);
static nxt_int_t nxt_conf_vldt_limit_req_stage(nxt_conf_validation_t *vldt,
    nxt_conf_value_t *value, void *data);
/* A "limit_req" as nxt_conf_vldt_limit_req_get() reads it. */
typedef struct {
    nxt_str_t         name;
    nxt_str_t         key;
    uint32_t          keys_max;
    int64_t           rate;
    int64_t           burst;
    uint8_t           dry_run;
    /* The "limit_req" object. */
    nxt_conf_value_t  *value;
} nxt_conf_vldt_limit_zone_t;

typedef nxt_int_t (*nxt_conf_vldt_limit_req_handler_t)(
    nxt_conf_validation_t *vldt, nxt_conf_value_t *limit, void *data);
static nxt_int_t nxt_conf_vldt_limit_req_get(nxt_conf_value_t *limit,
    nxt_conf_vldt_limit_zone_t *zone);
static nxt_int_t nxt_conf_vldt_limit_req_each(nxt_conf_validation_t *vldt,
    nxt_conf_vldt_limit_req_handler_t handler, void *data);
static nxt_int_t nxt_conf_vldt_limit_req_route(nxt_conf_validation_t *vldt,
    nxt_conf_value_t *route, nxt_conf_vldt_limit_req_handler_t handler,
    void *data);
static nxt_int_t nxt_conf_vldt_limit_req_shared(nxt_conf_validation_t *vldt,
    nxt_conf_value_t *limit, void *data);
static nxt_int_t nxt_conf_vldt_limit_req_count(nxt_conf_validation_t *vldt,
    nxt_conf_value_t *limit, void *data);
static nxt_int_t nxt_conf_vldt_limit_req_total(nxt_conf_validation_t *vldt);
static nxt_int_t nxt_conf_vldt_compression_level(nxt_conf_validation_t *vldt,
    nxt_conf_value_t *value, void *data);
static nxt_int_t nxt_conf_vldt_compression_encoding(nxt_conf_validation_t *vldt,
    nxt_conf_value_t *value, void *data);
static nxt_int_t nxt_conf_vldt_routes(nxt_conf_validation_t *vldt,
    nxt_conf_value_t *value, void *data);
static nxt_int_t nxt_conf_vldt_routes_member(nxt_conf_validation_t *vldt,
    nxt_str_t *name, nxt_conf_value_t *value);
static nxt_int_t nxt_conf_vldt_route(nxt_conf_validation_t *vldt,
    nxt_conf_value_t *value);
static nxt_int_t nxt_conf_vldt_match_encoded_patterns_sets(
    nxt_conf_validation_t *vldt, nxt_conf_value_t *value, void *data);
static nxt_int_t nxt_conf_vldt_match_encoded_patterns_set(
    nxt_conf_validation_t *vldt, nxt_conf_value_t *value);
static nxt_int_t nxt_conf_vldt_match_encoded_patterns_set_member(
    nxt_conf_validation_t *vldt, nxt_str_t *name, nxt_conf_value_t *value);
static nxt_int_t nxt_conf_vldt_match_encoded_patterns(
    nxt_conf_validation_t *vldt, nxt_conf_value_t *value, void *data);
static nxt_int_t nxt_conf_vldt_match_encoded_pattern(
    nxt_conf_validation_t *vldt, nxt_conf_value_t *value);
static nxt_int_t nxt_conf_vldt_match_patterns(nxt_conf_validation_t *vldt,
    nxt_conf_value_t *value, void *data);
static nxt_int_t nxt_conf_vldt_match_pattern(nxt_conf_validation_t *vldt,
    nxt_conf_value_t *value);
static nxt_int_t nxt_conf_vldt_match_patterns_sets(nxt_conf_validation_t *vldt,
    nxt_conf_value_t *value, void *data);
static nxt_int_t nxt_conf_vldt_match_patterns_set(nxt_conf_validation_t *vldt,
    nxt_conf_value_t *value);
static nxt_int_t nxt_conf_vldt_match_patterns_set_member(
    nxt_conf_validation_t *vldt, nxt_str_t *name, nxt_conf_value_t *value);
static nxt_int_t nxt_conf_vldt_match_scheme_pattern(nxt_conf_validation_t *vldt,
    nxt_conf_value_t *value, void *data);
static nxt_int_t nxt_conf_vldt_match_addrs(nxt_conf_validation_t *vldt,
    nxt_conf_value_t *value, void *data);
static nxt_int_t nxt_conf_vldt_match_addr(nxt_conf_validation_t *vldt,
    nxt_conf_value_t *value);
static nxt_int_t nxt_conf_vldt_response_header(nxt_conf_validation_t *vldt,
    nxt_str_t *name, nxt_conf_value_t *value);
static nxt_int_t nxt_conf_vldt_app_name(nxt_conf_validation_t *vldt,
    nxt_conf_value_t *value, void *data);
static nxt_int_t nxt_conf_vldt_forwarded(nxt_conf_validation_t *vldt,
    nxt_conf_value_t *value, void *data);
static nxt_int_t nxt_conf_vldt_listen_backlog(nxt_conf_validation_t *vldt,
    nxt_conf_value_t *value, void *data);
static nxt_int_t nxt_conf_vldt_app(nxt_conf_validation_t *vldt,
    nxt_str_t *name, nxt_conf_value_t *value);
static nxt_int_t nxt_conf_vldt_object(nxt_conf_validation_t *vldt,
    nxt_conf_value_t *value, void *data);
static nxt_int_t nxt_conf_vldt_app_limits(nxt_conf_validation_t *vldt,
    nxt_conf_value_t *value, void *data);
static nxt_int_t nxt_conf_vldt_app_shm(nxt_conf_validation_t *vldt,
    nxt_conf_value_t *value);
static nxt_int_t nxt_conf_vldt_processes(nxt_conf_validation_t *vldt,
    nxt_conf_value_t *value, void *data);
static nxt_int_t nxt_conf_vldt_object_iterator(nxt_conf_validation_t *vldt,
    nxt_conf_value_t *value, void *data);
static nxt_int_t nxt_conf_vldt_array_iterator(nxt_conf_validation_t *vldt,
    nxt_conf_value_t *value, void *data);
static nxt_int_t nxt_conf_vldt_environment(nxt_conf_validation_t *vldt,
    nxt_str_t *name, nxt_conf_value_t *value);
static nxt_int_t nxt_conf_vldt_c_string(nxt_conf_validation_t *vldt,
    nxt_conf_value_t *value, void *data);
static nxt_int_t nxt_conf_vldt_python_name(nxt_conf_validation_t *vldt,
    nxt_conf_value_t *value, void *data);
static nxt_int_t nxt_conf_vldt_wasm_wc_timeout(nxt_conf_validation_t *vldt,
    nxt_conf_value_t *value, void *data);
static nxt_int_t nxt_conf_vldt_targets_exclusive(
    nxt_conf_validation_t *vldt, nxt_conf_value_t *value, void *data);
static nxt_int_t nxt_conf_vldt_targets(nxt_conf_validation_t *vldt,
    nxt_conf_value_t *value, void *data);
static nxt_int_t nxt_conf_vldt_target(nxt_conf_validation_t *vldt,
    nxt_str_t *name, nxt_conf_value_t *value);
static nxt_int_t nxt_conf_vldt_argument(nxt_conf_validation_t *vldt,
    nxt_conf_value_t *value);
static nxt_int_t nxt_conf_vldt_wasm_dir(nxt_conf_validation_t *vldt,
    nxt_conf_value_t *value);
static nxt_int_t nxt_conf_vldt_php(nxt_conf_validation_t *vldt,
    nxt_conf_value_t *value, void *data);
static nxt_int_t nxt_conf_vldt_php_option(nxt_conf_validation_t *vldt,
    nxt_str_t *name, nxt_conf_value_t *value);
static nxt_int_t nxt_conf_vldt_java_classpath(nxt_conf_validation_t *vldt,
    nxt_conf_value_t *value);
static nxt_int_t nxt_conf_vldt_java_option(nxt_conf_validation_t *vldt,
    nxt_conf_value_t *value);
static nxt_int_t nxt_conf_vldt_upstream(nxt_conf_validation_t *vldt,
    nxt_str_t *name, nxt_conf_value_t *value);
static nxt_int_t nxt_conf_vldt_server(nxt_conf_validation_t *vldt,
    nxt_str_t *name, nxt_conf_value_t *value);
static nxt_int_t nxt_conf_vldt_server_weight(nxt_conf_validation_t *vldt,
    nxt_conf_value_t *value, void *data);
static nxt_int_t nxt_conf_vldt_access_log(nxt_conf_validation_t *vldt,
    nxt_conf_value_t *value, void *data);
static nxt_int_t nxt_conf_vldt_access_log_format(nxt_conf_validation_t *vldt,
    nxt_conf_value_t *value, void *data);
static nxt_int_t nxt_conf_vldt_access_log_format_field(
    nxt_conf_validation_t *vldt, const nxt_str_t *name,
    nxt_conf_value_t *value);

static nxt_int_t nxt_conf_vldt_isolation(nxt_conf_validation_t *vldt,
    nxt_conf_value_t *value, void *data);
static nxt_int_t nxt_conf_vldt_clone_namespaces(nxt_conf_validation_t *vldt,
    nxt_conf_value_t *value, void *data);

#if (NXT_HAVE_CLONE_NEWUSER)
static nxt_int_t nxt_conf_vldt_clone_id(nxt_conf_validation_t *vldt,
    nxt_conf_value_t *value, void *data);
static nxt_int_t nxt_conf_vldt_clone_uidmap(nxt_conf_validation_t *vldt,
    nxt_conf_value_t *value);
static nxt_int_t nxt_conf_vldt_clone_gidmap(nxt_conf_validation_t *vldt,
    nxt_conf_value_t *value);
#endif

#if (NXT_HAVE_CGROUP)
static nxt_int_t nxt_conf_vldt_cgroup_path(nxt_conf_validation_t *vldt,
    nxt_conf_value_t *value, void *data);
#endif

#if (NXT_HAVE_ISOLATION_ROOTFS)
static nxt_int_t nxt_conf_vldt_rootfs_path(nxt_conf_validation_t *vldt,
    nxt_conf_value_t *value, void *data);
#endif

#if (NXT_HAVE_ISOLATION_ROOTFS) && (NXT_HAVE_CLONE_NEWUSER) \
    && (NXT_HAVE_CLONE_NEWNS)
static nxt_int_t nxt_conf_vldt_isolation_mounts(nxt_conf_validation_t *vldt,
    nxt_conf_value_t *value, nxt_app_lang_module_t *lang);
#endif

#if (NXT_HAVE_NJS)
static nxt_int_t nxt_conf_vldt_js_module(nxt_conf_validation_t *vldt,
     nxt_conf_value_t *value, void *data);
static nxt_int_t nxt_conf_vldt_js_module_element(nxt_conf_validation_t *vldt,
    nxt_conf_value_t *value);
#endif

#if (NXT_HAVE_OTEL)
static nxt_int_t nxt_otel_validate_batch_size(nxt_conf_validation_t *vldt,
    nxt_conf_value_t *value, void *data);
static nxt_int_t nxt_otel_validate_sample_ratio(nxt_conf_validation_t *vldt,
    nxt_conf_value_t *value, void *data);
static nxt_int_t nxt_otel_validate_protocol(nxt_conf_validation_t *vldt,
    nxt_conf_value_t *value, void *data);
#endif


static nxt_conf_vldt_object_t  nxt_conf_vldt_setting_members[];
static nxt_conf_vldt_object_t  nxt_conf_vldt_http_members[];
#if (NXT_HAVE_OTEL)
static nxt_conf_vldt_object_t  nxt_conf_vldt_otel_members[];
#endif
static nxt_conf_vldt_object_t  nxt_conf_vldt_websocket_members[];
static nxt_conf_vldt_object_t  nxt_conf_vldt_static_members[];
static nxt_conf_vldt_object_t  nxt_conf_vldt_compression_members[];
static nxt_conf_vldt_object_t  nxt_conf_vldt_compressor_members[];
static nxt_conf_vldt_object_t  nxt_conf_vldt_limit_req_members[];
static nxt_conf_vldt_object_t  nxt_conf_vldt_forwarded_members[];
static nxt_conf_vldt_object_t  nxt_conf_vldt_client_ip_members[];
#if (NXT_TLS)
static nxt_conf_vldt_object_t  nxt_conf_vldt_tls_members[];
static nxt_conf_vldt_object_t  nxt_conf_vldt_session_members[];
#endif
static nxt_conf_vldt_object_t  nxt_conf_vldt_match_members[];
static nxt_conf_vldt_object_t  nxt_conf_vldt_python_target_members[];
static nxt_conf_vldt_object_t  nxt_conf_vldt_php_common_members[];
static nxt_conf_vldt_object_t  nxt_conf_vldt_php_options_members[];
static nxt_conf_vldt_object_t  nxt_conf_vldt_php_target_members[];
static nxt_conf_vldt_object_t  nxt_conf_vldt_wasm_access_members[];
static nxt_conf_vldt_object_t  nxt_conf_vldt_common_members[];
static nxt_conf_vldt_object_t  nxt_conf_vldt_app_limits_members[];
static nxt_conf_vldt_object_t  nxt_conf_vldt_app_processes_members[];
static nxt_conf_vldt_object_t  nxt_conf_vldt_app_isolation_members[];
static nxt_conf_vldt_object_t  nxt_conf_vldt_app_namespaces_members[];
#if (NXT_HAVE_CGROUP)
static nxt_conf_vldt_object_t  nxt_conf_vldt_app_cgroup_members[];
#endif
#if (NXT_HAVE_ISOLATION_ROOTFS)
static nxt_conf_vldt_object_t  nxt_conf_vldt_app_automount_members[];
#endif
static nxt_conf_vldt_object_t  nxt_conf_vldt_access_log_members[];


static nxt_conf_vldt_object_t  nxt_conf_vldt_root_members[] = {
    {
        .name       = nxt_string("settings"),
        .type       = NXT_CONF_VLDT_OBJECT,
        .validator  = nxt_conf_vldt_object,
        .u.members  = nxt_conf_vldt_setting_members,
    }, {
        .name       = nxt_string("listeners"),
        .type       = NXT_CONF_VLDT_OBJECT,
        .validator  = nxt_conf_vldt_object_iterator,
        .u.object   = nxt_conf_vldt_listener,
    }, {
        .name       = nxt_string("routes"),
        .type       = NXT_CONF_VLDT_ARRAY | NXT_CONF_VLDT_OBJECT,
        .validator  = nxt_conf_vldt_routes,
    }, {
        .name       = nxt_string("applications"),
        .type       = NXT_CONF_VLDT_OBJECT,
        .validator  = nxt_conf_vldt_object_iterator,
        .u.object   = nxt_conf_vldt_app,
    }, {
        .name       = nxt_string("upstreams"),
        .type       = NXT_CONF_VLDT_OBJECT,
        .validator  = nxt_conf_vldt_object_iterator,
        .u.object   = nxt_conf_vldt_upstream,
    }, {
        .name       = nxt_string("access_log"),
        .type       = NXT_CONF_VLDT_STRING | NXT_CONF_VLDT_OBJECT,
        .validator  = nxt_conf_vldt_access_log,
    },

    NXT_CONF_VLDT_END
};


static nxt_conf_vldt_object_t  nxt_conf_vldt_setting_members[] = {
    {
        .name       = nxt_string("listen_threads"),
        .type       = NXT_CONF_VLDT_INTEGER,
        .validator  = nxt_conf_vldt_listen_threads,
    }, {
        .name       = nxt_string("http"),
        .type       = NXT_CONF_VLDT_OBJECT,
        .validator  = nxt_conf_vldt_object,
        .u.members  = nxt_conf_vldt_http_members,
#if (NXT_HAVE_OTEL)
    }, {
        .name       = nxt_string("telemetry"),
        .type       = NXT_CONF_VLDT_OBJECT,
        .validator  = nxt_conf_vldt_object,
        .u.members  = nxt_conf_vldt_otel_members,
#endif
#if (NXT_HAVE_NJS)
    }, {
        .name       = nxt_string("js_module"),
        .type       = NXT_CONF_VLDT_STRING | NXT_CONF_VLDT_ARRAY,
        .validator  = nxt_conf_vldt_js_module,
#endif
    },

    NXT_CONF_VLDT_END
};


static nxt_conf_vldt_object_t  nxt_conf_vldt_http_members[] = {
    {
        .name       = nxt_string("header_read_timeout"),
        .type       = NXT_CONF_VLDT_INTEGER,
        .validator  = nxt_conf_vldt_msec,
        .u.string   = "header_read_timeout",
    }, {
        .name       = nxt_string("body_read_timeout"),
        .type       = NXT_CONF_VLDT_INTEGER,
        .validator  = nxt_conf_vldt_msec,
        .u.string   = "body_read_timeout",
    }, {
        .name       = nxt_string("send_timeout"),
        .type       = NXT_CONF_VLDT_INTEGER,
        .validator  = nxt_conf_vldt_msec,
        .u.string   = "send_timeout",
    }, {
        .name       = nxt_string("body_min_rate"),
        .type       = NXT_CONF_VLDT_INTEGER,
        .validator  = nxt_conf_vldt_min_rate,
        .u.string   = "body_min_rate",
    }, {
        .name       = nxt_string("send_min_rate"),
        .type       = NXT_CONF_VLDT_INTEGER,
        .validator  = nxt_conf_vldt_min_rate,
        .u.string   = "send_min_rate",
    }, {
        .name       = nxt_string("idle_timeout"),
        .type       = NXT_CONF_VLDT_INTEGER,
        .validator  = nxt_conf_vldt_msec,
        .u.string   = "idle_timeout",
    }, {
        .name       = nxt_string("large_header_buffer_size"),
        .type       = NXT_CONF_VLDT_INTEGER,
        .validator  = nxt_conf_vldt_size,
        .u.string   = "large_header_buffer_size",
    }, {
        .name       = nxt_string("large_header_buffers"),
        .type       = NXT_CONF_VLDT_INTEGER,
        .validator  = nxt_conf_vldt_size,
        .u.string   = "large_header_buffers",
    }, {
        .name       = nxt_string("body_buffer_size"),
        .type       = NXT_CONF_VLDT_INTEGER,
        .validator  = nxt_conf_vldt_size,
        .u.string   = "body_buffer_size",
    }, {
        .name       = nxt_string("max_body_size"),
        .type       = NXT_CONF_VLDT_INTEGER,
        .validator  = nxt_conf_vldt_size,
        .u.string   = "max_body_size",
    }, {
        .name       = nxt_string("body_temp_path"),
        .type       = NXT_CONF_VLDT_STRING,
    }, {
        .name       = nxt_string("discard_unsafe_fields"),
        .type       = NXT_CONF_VLDT_BOOLEAN,
    }, {
        .name       = nxt_string("websocket"),
        .type       = NXT_CONF_VLDT_OBJECT,
        .validator  = nxt_conf_vldt_object,
        .u.members  = nxt_conf_vldt_websocket_members,
    }, {
        .name       = nxt_string("static"),
        .type       = NXT_CONF_VLDT_OBJECT,
        .validator  = nxt_conf_vldt_object,
        .u.members  = nxt_conf_vldt_static_members,
    }, {
        .name       = nxt_string("log_route"),
        .type       = NXT_CONF_VLDT_BOOLEAN,
    }, {
        .name       = nxt_string("server_version"),
        .type       = NXT_CONF_VLDT_BOOLEAN,
    }, {
        .name       = nxt_string("chunked_transform"),
        .type       = NXT_CONF_VLDT_BOOLEAN,
    }, {
        .name       = nxt_string("compression"),
        .type       = NXT_CONF_VLDT_OBJECT,
        .validator  = nxt_conf_vldt_compression_object,
        .u.members  = nxt_conf_vldt_compression_members,
    },

    NXT_CONF_VLDT_END
};


#if (NXT_HAVE_OTEL)

static nxt_conf_vldt_object_t  nxt_conf_vldt_otel_members[] = {
    {
        .name       = nxt_string("endpoint"),
        .type       = NXT_CONF_VLDT_STRING,
        .flags      = NXT_CONF_VLDT_REQUIRED
    }, {
        .name       = nxt_string("batch_size"),
        .type       = NXT_CONF_VLDT_INTEGER,
        .validator  = nxt_otel_validate_batch_size,
    }, {
        .name       = nxt_string("protocol"),
        .type       = NXT_CONF_VLDT_STRING,
        .validator  = nxt_otel_validate_protocol,
        .flags      = NXT_CONF_VLDT_REQUIRED
    }, {
        .name       = nxt_string("sampling_ratio"),
        .type       = NXT_CONF_VLDT_NUMBER,
        .validator  = nxt_otel_validate_sample_ratio,
    },

    NXT_CONF_VLDT_END
};

#endif


static nxt_conf_vldt_object_t  nxt_conf_vldt_websocket_members[] = {
    {
        .name       = nxt_string("read_timeout"),
        .type       = NXT_CONF_VLDT_INTEGER,
        .validator  = nxt_conf_vldt_msec,
        .u.string   = "read_timeout",
    }, {

        .name       = nxt_string("keepalive_interval"),
        .type       = NXT_CONF_VLDT_INTEGER,
        .validator  = nxt_conf_vldt_msec,
        .u.string   = "keepalive_interval",
    }, {
        .name       = nxt_string("max_frame_size"),
        .type       = NXT_CONF_VLDT_INTEGER,
        .validator  = nxt_conf_vldt_size,
        .u.string   = "max_frame_size",
    },

    NXT_CONF_VLDT_END
};


static nxt_conf_vldt_object_t  nxt_conf_vldt_static_members[] = {
    {
        .name       = nxt_string("mime_types"),
        .type       = NXT_CONF_VLDT_OBJECT,
        .validator  = nxt_conf_vldt_mtypes,
    },

    NXT_CONF_VLDT_END
};


static nxt_conf_vldt_object_t  nxt_conf_vldt_compression_members[] = {
    {
        .name       = nxt_string("types"),
        .type       = NXT_CONF_VLDT_STRING | NXT_CONF_VLDT_ARRAY,
        .validator  = nxt_conf_vldt_match_patterns,
    }, {
        .name       = nxt_string("compressors"),
        .type       = NXT_CONF_VLDT_OBJECT | NXT_CONF_VLDT_ARRAY,
        .validator  = nxt_conf_vldt_compressors,
    },

    NXT_CONF_VLDT_END
};


static nxt_conf_vldt_object_t  nxt_conf_vldt_compressor_members[] = {
    {
        .name       = nxt_string("encoding"),
        .type       = NXT_CONF_VLDT_STRING,
        .flags      = NXT_CONF_VLDT_REQUIRED,
        .validator  = nxt_conf_vldt_compression_encoding,
    }, {
        .name       = nxt_string("level"),
        .type       = NXT_CONF_VLDT_INTEGER,
        .validator  = nxt_conf_vldt_compression_level,
    }, {
        .name       = nxt_string("min_length"),
        .type       = NXT_CONF_VLDT_INTEGER,
        .validator  = nxt_conf_vldt_size,
        .u.string   = "min_length",
    },

    NXT_CONF_VLDT_END
};


static nxt_conf_vldt_object_t  nxt_conf_vldt_listener_members[] = {
    {
        .name       = nxt_string("pass"),
        .type       = NXT_CONF_VLDT_STRING,
        .validator  = nxt_conf_vldt_pass,
        .flags      = NXT_CONF_VLDT_TSTR,
    }, {
        .name       = nxt_string("application"),
        .type       = NXT_CONF_VLDT_STRING,
        .validator  = nxt_conf_vldt_app_name,
    }, {
        .name       = nxt_string("forwarded"),
        .type       = NXT_CONF_VLDT_OBJECT,
        .validator  = nxt_conf_vldt_forwarded,
    }, {
        .name       = nxt_string("client_ip"),
        .type       = NXT_CONF_VLDT_OBJECT,
        .validator  = nxt_conf_vldt_object,
        .u.members  = nxt_conf_vldt_client_ip_members
    }, {
        .name       = nxt_string("backlog"),
        .type       = NXT_CONF_VLDT_NUMBER,
        .validator  = nxt_conf_vldt_listen_backlog,
    },

#if (NXT_TLS)
    {
        .name       = nxt_string("tls"),
        .type       = NXT_CONF_VLDT_OBJECT,
#if (NXT_HAVE_TLS_MODULE)
        .validator  = nxt_conf_vldt_tls,
#else
        .validator  = nxt_conf_vldt_object,
#endif
        .u.members  = nxt_conf_vldt_tls_members,
    },
#endif

    NXT_CONF_VLDT_END
};


static nxt_conf_vldt_object_t  nxt_conf_vldt_forwarded_members[] = {
    {
        .name       = nxt_string("client_ip"),
        .type       = NXT_CONF_VLDT_STRING,
    }, {
        .name       = nxt_string("protocol"),
        .type       = NXT_CONF_VLDT_STRING,
    }, {
        .name       = nxt_string("source"),
        .type       = NXT_CONF_VLDT_STRING | NXT_CONF_VLDT_ARRAY,
        .validator  = nxt_conf_vldt_match_addrs,
        .flags      = NXT_CONF_VLDT_REQUIRED
    }, {
        .name       = nxt_string("recursive"),
        .type       = NXT_CONF_VLDT_BOOLEAN,
    },

    NXT_CONF_VLDT_END
};


static nxt_conf_vldt_object_t  nxt_conf_vldt_client_ip_members[] = {
    {
        .name       = nxt_string("source"),
        .type       = NXT_CONF_VLDT_STRING | NXT_CONF_VLDT_ARRAY,
        .validator  = nxt_conf_vldt_match_addrs,
        .flags      = NXT_CONF_VLDT_REQUIRED
    }, {
        .name       = nxt_string("header"),
        .type       = NXT_CONF_VLDT_STRING,
        .flags      = NXT_CONF_VLDT_REQUIRED
    }, {
        .name       = nxt_string("recursive"),
        .type       = NXT_CONF_VLDT_BOOLEAN,
    },

    NXT_CONF_VLDT_END
};


#if (NXT_TLS)

static nxt_conf_vldt_object_t  nxt_conf_vldt_tls_members[] = {
    {
        .name       = nxt_string("certificate"),
        .type       = NXT_CONF_VLDT_STRING | NXT_CONF_VLDT_ARRAY,
        .flags      = NXT_CONF_VLDT_REQUIRED,
        .validator  = nxt_conf_vldt_certificate,
    }, {
        .name       = nxt_string("conf_commands"),
        .type       = NXT_CONF_VLDT_OBJECT,
#if (NXT_HAVE_OPENSSL_CONF_CMD)
        .validator  = nxt_conf_vldt_object_conf_commands,
#else
        .validator  = nxt_conf_vldt_unsupported,
        .u.string   = "conf_commands",
#endif
    }, {
        .name       = nxt_string("session"),
        .type       = NXT_CONF_VLDT_OBJECT,
        .validator  = nxt_conf_vldt_object,
        .u.members  = nxt_conf_vldt_session_members,
    }, {
        .name       = nxt_string("http2"),
        .type       = NXT_CONF_VLDT_BOOLEAN,
#if !(NXT_HAVE_NGHTTP2)
        .validator  = nxt_conf_vldt_unsupported,
        .u.string   = "http2",
#endif
    },

    NXT_CONF_VLDT_END
};


static nxt_conf_vldt_object_t  nxt_conf_vldt_session_members[] = {
    {
        .name       = nxt_string("cache_size"),
        .type       = NXT_CONF_VLDT_INTEGER,
        .validator  = nxt_conf_vldt_tls_cache_size,
    }, {
        .name       = nxt_string("timeout"),
        .type       = NXT_CONF_VLDT_INTEGER,
        .validator  = nxt_conf_vldt_tls_timeout,
    }, {
        .name       = nxt_string("tickets"),
        .type       = NXT_CONF_VLDT_STRING
                     | NXT_CONF_VLDT_ARRAY
                     | NXT_CONF_VLDT_BOOLEAN,
#if (NXT_HAVE_OPENSSL_TLSEXT)
        .validator  = nxt_conf_vldt_ticket_key,
#else
        .validator  = nxt_conf_vldt_unsupported,
        .u.string   = "tickets",
#endif
    },

    NXT_CONF_VLDT_END
};


static nxt_int_t
nxt_conf_vldt_tls_cache_size(nxt_conf_validation_t *vldt,
    nxt_conf_value_t *value, void *data)
{
    int64_t  cache_size;

    cache_size = nxt_conf_get_number(value);

    if (cache_size < 0) {
        return nxt_conf_vldt_error(vldt, "The \"cache_size\" number must not "
                                         "be negative.");
    }

    return NXT_OK;
}


static nxt_int_t
nxt_conf_vldt_tls_timeout(nxt_conf_validation_t *vldt, nxt_conf_value_t *value,
    void *data)
{
    int64_t  timeout;

    timeout = nxt_conf_get_number(value);

    if (timeout <= 0) {
        return nxt_conf_vldt_error(vldt, "The \"timeout\" number must be "
                                         "greater than zero.");
    }

    return NXT_OK;
}

#endif

#if (NXT_HAVE_OPENSSL_TLSEXT)

static nxt_int_t
nxt_conf_vldt_ticket_key(nxt_conf_validation_t *vldt, nxt_conf_value_t *value,
    void *data)
{
    if (nxt_conf_type(value) == NXT_CONF_BOOLEAN) {
        return NXT_OK;
    }

    if (nxt_conf_type(value) == NXT_CONF_ARRAY) {
        return nxt_conf_vldt_array_iterator(vldt, value,
                                            &nxt_conf_vldt_ticket_key_element);
    }

    /* NXT_CONF_STRING */

    return nxt_conf_vldt_ticket_key_element(vldt, value);
}


static nxt_int_t
nxt_conf_vldt_ticket_key_element(nxt_conf_validation_t *vldt,
    nxt_conf_value_t *value)
{
    ssize_t    ret;
    nxt_str_t  key;

    if (nxt_conf_type(value) != NXT_CONF_STRING) {
        return nxt_conf_vldt_error(vldt, "The \"key\" array must "
                                   "contain only string values.");
    }

    nxt_conf_get_string(value, &key);

    ret = nxt_base64_decode(NULL, key.start, key.length);
    if (ret == NXT_ERROR) {
        return nxt_conf_vldt_error(vldt, "Invalid Base64 format for the ticket "
                                   "key \"%V\".", &key);
    }

    if (ret != 48 && ret != 80) {
        return nxt_conf_vldt_error(vldt, "Invalid length %d of the ticket "
                                   "key \"%V\".  Must be 48 or 80 bytes.",
                                   ret, &key);
    }

    return NXT_OK;
}

#endif


static nxt_conf_vldt_object_t  nxt_conf_vldt_route_members[] = {
    {
        .name       = nxt_string("match"),
        .type       = NXT_CONF_VLDT_OBJECT,
        .validator  = nxt_conf_vldt_object,
        .u.members  = nxt_conf_vldt_match_members,
    }, {
        .name       = nxt_string("action"),
        .type       = NXT_CONF_VLDT_OBJECT,
        .validator  = nxt_conf_vldt_action,
    },

    NXT_CONF_VLDT_END
};


static nxt_conf_vldt_object_t  nxt_conf_vldt_match_members[] = {
    {
        .name       = nxt_string("method"),
        .type       = NXT_CONF_VLDT_STRING | NXT_CONF_VLDT_ARRAY,
        .validator  = nxt_conf_vldt_match_patterns,
        .u.string   = "method",
    }, {
        .name       = nxt_string("scheme"),
        .type       = NXT_CONF_VLDT_STRING,
        .validator  = nxt_conf_vldt_match_scheme_pattern,
    }, {
        .name       = nxt_string("host"),
        .type       = NXT_CONF_VLDT_STRING | NXT_CONF_VLDT_ARRAY,
        .validator  = nxt_conf_vldt_match_patterns,
        .u.string   = "host",
    }, {
        .name       = nxt_string("source"),
        .type       = NXT_CONF_VLDT_STRING | NXT_CONF_VLDT_ARRAY,
        .validator  = nxt_conf_vldt_match_addrs,
    }, {
        .name       = nxt_string("destination"),
        .type       = NXT_CONF_VLDT_STRING | NXT_CONF_VLDT_ARRAY,
        .validator  = nxt_conf_vldt_match_addrs,
    }, {
        .name       = nxt_string("uri"),
        .type       = NXT_CONF_VLDT_STRING | NXT_CONF_VLDT_ARRAY,
        .validator  = nxt_conf_vldt_match_encoded_patterns,
        .u.string   = "uri"
    }, {
        .name       = nxt_string("query"),
        .type       = NXT_CONF_VLDT_STRING | NXT_CONF_VLDT_ARRAY,
        .validator  = nxt_conf_vldt_match_encoded_patterns,
        .u.string   = "query"
    }, {
        .name       = nxt_string("arguments"),
        .type       = NXT_CONF_VLDT_OBJECT | NXT_CONF_VLDT_ARRAY,
        .validator  = nxt_conf_vldt_match_encoded_patterns_sets,
    }, {
        .name       = nxt_string("headers"),
        .type       = NXT_CONF_VLDT_OBJECT | NXT_CONF_VLDT_ARRAY,
        .validator  = nxt_conf_vldt_match_patterns_sets,
        .u.string   = "headers"
    }, {
        .name       = nxt_string("cookies"),
        .type       = NXT_CONF_VLDT_OBJECT | NXT_CONF_VLDT_ARRAY,
        .validator  = nxt_conf_vldt_match_patterns_sets,
        .u.string   = "cookies"
    }, {
        .name       = nxt_string("if"),
        .type       = NXT_CONF_VLDT_STRING,
        .validator  = nxt_conf_vldt_if,
    },

    NXT_CONF_VLDT_END
};


static nxt_conf_vldt_object_t  nxt_conf_vldt_limit_req_members[] = {
    {
        .name       = nxt_string("zone"),
        .type       = NXT_CONF_VLDT_STRING,
        .flags      = NXT_CONF_VLDT_REQUIRED,
        .validator  = nxt_conf_vldt_limit_req_zone,
    }, {
        .name       = nxt_string("key"),
        .type       = NXT_CONF_VLDT_STRING,
        .flags      = NXT_CONF_VLDT_TSTR,
        .validator  = nxt_conf_vldt_limit_req_key,
    }, {
        .name       = nxt_string("rate"),
        .type       = NXT_CONF_VLDT_INTEGER,
        .flags      = NXT_CONF_VLDT_REQUIRED,
        .validator  = nxt_conf_vldt_limit_req_rate,
    }, {
        .name       = nxt_string("burst"),
        .type       = NXT_CONF_VLDT_INTEGER,
        .validator  = nxt_conf_vldt_limit_req_burst,
    }, {
        .name       = nxt_string("stage"),
        .type       = NXT_CONF_VLDT_STRING,
        .validator  = nxt_conf_vldt_limit_req_stage,
    }, {
        .name       = nxt_string("dry_run"),
        .type       = NXT_CONF_VLDT_BOOLEAN,
    },

    NXT_CONF_VLDT_END
};


static nxt_conf_vldt_object_t  nxt_conf_vldt_action_common_members[] = {
    {
        .name       = nxt_string("rewrite"),
        .type       = NXT_CONF_VLDT_STRING,
        .flags      = NXT_CONF_VLDT_TSTR,
    },
    {
        .name       = nxt_string("response_headers"),
        .type       = NXT_CONF_VLDT_OBJECT,
        .validator  = nxt_conf_vldt_object_iterator,
        .u.object   = nxt_conf_vldt_response_header,
    },
    {
        .name       = nxt_string("limit_req"),
        .type       = NXT_CONF_VLDT_OBJECT,
        .validator  = nxt_conf_vldt_limit_req,
    },

    NXT_CONF_VLDT_END
};


static nxt_conf_vldt_object_t  nxt_conf_vldt_pass_action_members[] = {
    {
        .name       = nxt_string("pass"),
        .type       = NXT_CONF_VLDT_STRING,
        .validator  = nxt_conf_vldt_pass,
        .flags      = NXT_CONF_VLDT_TSTR,
    },

    NXT_CONF_VLDT_NEXT(nxt_conf_vldt_action_common_members)
};


static nxt_conf_vldt_object_t  nxt_conf_vldt_return_action_members[] = {
    {
        .name       = nxt_string("return"),
        .type       = NXT_CONF_VLDT_INTEGER,
        .validator  = nxt_conf_vldt_return,
    }, {
        .name       = nxt_string("location"),
        .type       = NXT_CONF_VLDT_STRING,
        .flags      = NXT_CONF_VLDT_TSTR,
    },

    NXT_CONF_VLDT_NEXT(nxt_conf_vldt_action_common_members)
};


static nxt_conf_vldt_object_t  nxt_conf_vldt_share_action_members[] = {
    {
        .name       = nxt_string("share"),
        .type       = NXT_CONF_VLDT_STRING | NXT_CONF_VLDT_ARRAY,
        .validator  = nxt_conf_vldt_share,
    }, {
        .name       = nxt_string("index"),
        .type       = NXT_CONF_VLDT_STRING,
        .validator  = nxt_conf_vldt_index,
    }, {
        .name       = nxt_string("types"),
        .type       = NXT_CONF_VLDT_STRING | NXT_CONF_VLDT_ARRAY,
        .validator  = nxt_conf_vldt_match_patterns,
    }, {
        .name       = nxt_string("fallback"),
        .type       = NXT_CONF_VLDT_OBJECT,
        .validator  = nxt_conf_vldt_action,
    }, {
        .name       = nxt_string("chroot"),
        .type       = NXT_CONF_VLDT_STRING,
#if !(NXT_HAVE_OPENAT2)
        .validator  = nxt_conf_vldt_unsupported,
        .u.string   = "chroot",
#endif
        .flags      = NXT_CONF_VLDT_TSTR,
    }, {
        .name       = nxt_string("follow_symlinks"),
        .type       = NXT_CONF_VLDT_BOOLEAN,
#if !(NXT_HAVE_OPENAT2)
        .validator  = nxt_conf_vldt_unsupported,
        .u.string   = "follow_symlinks",
#endif
    }, {
        .name       = nxt_string("traverse_mounts"),
        .type       = NXT_CONF_VLDT_BOOLEAN,
#if !(NXT_HAVE_OPENAT2)
        .validator  = nxt_conf_vldt_unsupported,
        .u.string   = "traverse_mounts",
#endif
    },

    NXT_CONF_VLDT_NEXT(nxt_conf_vldt_action_common_members)
};


static nxt_conf_vldt_object_t  nxt_conf_vldt_proxy_action_members[] = {
    {
        .name       = nxt_string("proxy"),
        .type       = NXT_CONF_VLDT_STRING,
        .validator  = nxt_conf_vldt_proxy,
    },

    NXT_CONF_VLDT_NEXT(nxt_conf_vldt_action_common_members)
};


static nxt_conf_vldt_object_t  nxt_conf_vldt_external_members[] = {
    {
        .name       = nxt_string("executable"),
        .type       = NXT_CONF_VLDT_STRING,
        .flags      = NXT_CONF_VLDT_REQUIRED,
        .validator  = nxt_conf_vldt_c_string,
        .u.string   = "executable",
    }, {
        .name       = nxt_string("arguments"),
        .type       = NXT_CONF_VLDT_ARRAY,
        .validator  = nxt_conf_vldt_array_iterator,
        .u.array    = nxt_conf_vldt_argument,
    },

    NXT_CONF_VLDT_NEXT(nxt_conf_vldt_common_members)
};


static nxt_conf_vldt_object_t  nxt_conf_vldt_python_common_members[] = {
    {
        .name       = nxt_string("home"),
        .type       = NXT_CONF_VLDT_STRING,
        .validator  = nxt_conf_vldt_c_string,
        .u.string   = "home",
    }, {
        .name       = nxt_string("path"),
        .type       = NXT_CONF_VLDT_STRING | NXT_CONF_VLDT_ARRAY,
        .validator  = nxt_conf_vldt_python_path,
    }, {
        .name       = nxt_string("protocol"),
        .type       = NXT_CONF_VLDT_STRING,
        .validator  = nxt_conf_vldt_python_protocol,
    }, {
        .name       = nxt_string("threads"),
        .type       = NXT_CONF_VLDT_INTEGER,
        .validator  = nxt_conf_vldt_threads,
    }, {
        .name       = nxt_string("thread_stack_size"),
        .type       = NXT_CONF_VLDT_INTEGER,
        .validator  = nxt_conf_vldt_thread_stack_size,
    },

    NXT_CONF_VLDT_NEXT(nxt_conf_vldt_common_members)
};

static nxt_conf_vldt_object_t  nxt_conf_vldt_python_members[] = {
    {
        .name       = nxt_string("module"),
        .type       = NXT_CONF_VLDT_STRING,
        .validator  = nxt_conf_vldt_targets_exclusive,
        .u.string   = "module",
    }, {
        .name       = nxt_string("callable"),
        .type       = NXT_CONF_VLDT_STRING,
        .validator  = nxt_conf_vldt_targets_exclusive,
        .u.string   = "callable",
    }, {
        .name       = nxt_string("factory"),
        .type       = NXT_CONF_VLDT_BOOLEAN,
        .validator  = nxt_conf_vldt_targets_exclusive,
        .u.string   = "factory",
    }, {
        .name       = nxt_string("prefix"),
        .type       = NXT_CONF_VLDT_STRING,
        .validator  = nxt_conf_vldt_targets_exclusive,
        .u.string   = "prefix",
    }, {
        .name       = nxt_string("targets"),
        .type       = NXT_CONF_VLDT_OBJECT,
        .validator  = nxt_conf_vldt_targets,
        .u.members  = nxt_conf_vldt_python_target_members
    },

    NXT_CONF_VLDT_NEXT(nxt_conf_vldt_python_common_members)
};


static nxt_conf_vldt_object_t  nxt_conf_vldt_python_target_members[] = {
    {
        .name       = nxt_string("module"),
        .type       = NXT_CONF_VLDT_STRING,
        .flags      = NXT_CONF_VLDT_REQUIRED,
        .validator  = nxt_conf_vldt_python_name,
        .u.string   = "module",
    }, {
        .name       = nxt_string("callable"),
        .type       = NXT_CONF_VLDT_STRING,
        .validator  = nxt_conf_vldt_python_name,
        .u.string   = "callable",
    }, {
        .name       = nxt_string("factory"),
        .type       = NXT_CONF_VLDT_BOOLEAN,
    }, {
        .name       = nxt_string("prefix"),
        .type       = NXT_CONF_VLDT_STRING,
        .validator  = nxt_conf_vldt_python_prefix,
    },

    NXT_CONF_VLDT_END
};


static nxt_conf_vldt_object_t  nxt_conf_vldt_python_notargets_members[] = {
    {
        .name       = nxt_string("module"),
        .type       = NXT_CONF_VLDT_STRING,
        .flags      = NXT_CONF_VLDT_REQUIRED,
        .validator  = nxt_conf_vldt_python_name,
        .u.string   = "module",
    }, {
        .name       = nxt_string("callable"),
        .type       = NXT_CONF_VLDT_STRING,
        .validator  = nxt_conf_vldt_python_name,
        .u.string   = "callable",
    }, {
        .name       = nxt_string("factory"),
        .type       = NXT_CONF_VLDT_BOOLEAN,
    }, {
        .name       = nxt_string("prefix"),
        .type       = NXT_CONF_VLDT_STRING,
        .validator  = nxt_conf_vldt_python_prefix,
    },

    NXT_CONF_VLDT_NEXT(nxt_conf_vldt_python_common_members)
};


static nxt_conf_vldt_object_t  nxt_conf_vldt_php_members[] = {
    {
        .name       = nxt_string("root"),
        .type       = NXT_CONF_VLDT_ANY_TYPE,
        .validator  = nxt_conf_vldt_targets_exclusive,
        .u.string   = "root",
    }, {
        .name       = nxt_string("script"),
        .type       = NXT_CONF_VLDT_ANY_TYPE,
        .validator  = nxt_conf_vldt_targets_exclusive,
        .u.string   = "script",
    }, {
        .name       = nxt_string("index"),
        .type       = NXT_CONF_VLDT_ANY_TYPE,
        .validator  = nxt_conf_vldt_targets_exclusive,
        .u.string   = "index",
    }, {
        .name       = nxt_string("targets"),
        .type       = NXT_CONF_VLDT_OBJECT,
        .validator  = nxt_conf_vldt_targets,
        .u.members  = nxt_conf_vldt_php_target_members
    },

    NXT_CONF_VLDT_NEXT(nxt_conf_vldt_php_common_members)
};


static nxt_conf_vldt_object_t  nxt_conf_vldt_php_common_members[] = {
    {
        .name       = nxt_string("options"),
        .type       = NXT_CONF_VLDT_OBJECT,
        .validator  = nxt_conf_vldt_object,
        .u.members  = nxt_conf_vldt_php_options_members,
    },

    NXT_CONF_VLDT_NEXT(nxt_conf_vldt_common_members)
};


static nxt_conf_vldt_object_t  nxt_conf_vldt_php_options_members[] = {
    {
        .name       = nxt_string("file"),
        .type       = NXT_CONF_VLDT_STRING,
        .validator  = nxt_conf_vldt_c_string,
        .u.string   = "file",
    }, {
        .name       = nxt_string("admin"),
        .type       = NXT_CONF_VLDT_OBJECT,
        .validator  = nxt_conf_vldt_object_iterator,
        .u.object   = nxt_conf_vldt_php_option,
    }, {
        .name       = nxt_string("user"),
        .type       = NXT_CONF_VLDT_OBJECT,
        .validator  = nxt_conf_vldt_object_iterator,
        .u.object   = nxt_conf_vldt_php_option,
    },

    NXT_CONF_VLDT_END
};


static nxt_conf_vldt_object_t  nxt_conf_vldt_php_target_members[] = {
    {
        .name       = nxt_string("root"),
        .type       = NXT_CONF_VLDT_STRING,
        .flags      = NXT_CONF_VLDT_REQUIRED,
    }, {
        .name       = nxt_string("script"),
        .type       = NXT_CONF_VLDT_STRING,
    }, {
        .name       = nxt_string("index"),
        .type       = NXT_CONF_VLDT_STRING,
        .validator  = nxt_conf_vldt_index,
    },

    NXT_CONF_VLDT_END
};


static nxt_conf_vldt_object_t  nxt_conf_vldt_php_notargets_members[] = {
    {
        .name       = nxt_string("root"),
        .type       = NXT_CONF_VLDT_STRING,
        .flags      = NXT_CONF_VLDT_REQUIRED,
    }, {
        .name       = nxt_string("script"),
        .type       = NXT_CONF_VLDT_STRING,
    }, {
        .name       = nxt_string("index"),
        .type       = NXT_CONF_VLDT_STRING,
        .validator  = nxt_conf_vldt_index,
    },

    NXT_CONF_VLDT_NEXT(nxt_conf_vldt_php_common_members)
};


static nxt_conf_vldt_object_t  nxt_conf_vldt_perl_members[] = {
    {
        .name       = nxt_string("script"),
        .type       = NXT_CONF_VLDT_STRING,
        .flags      = NXT_CONF_VLDT_REQUIRED,
        .validator  = nxt_conf_vldt_c_string,
        .u.string   = "script",
    }, {
        .name       = nxt_string("threads"),
        .type       = NXT_CONF_VLDT_INTEGER,
        .validator  = nxt_conf_vldt_threads,
    }, {
        .name       = nxt_string("thread_stack_size"),
        .type       = NXT_CONF_VLDT_INTEGER,
        .validator  = nxt_conf_vldt_thread_stack_size,
    },

    NXT_CONF_VLDT_NEXT(nxt_conf_vldt_common_members)
};


static nxt_conf_vldt_object_t  nxt_conf_vldt_ruby_members[] = {
    {
        .name       = nxt_string("script"),
        .type       = NXT_CONF_VLDT_STRING,
        .flags      = NXT_CONF_VLDT_REQUIRED,
    }, {
        .name       = nxt_string("threads"),
        .type       = NXT_CONF_VLDT_INTEGER,
        .validator  = nxt_conf_vldt_threads,
    }, {
        .name       = nxt_string("hooks"),
        .type       = NXT_CONF_VLDT_STRING
    },

    NXT_CONF_VLDT_NEXT(nxt_conf_vldt_common_members)
};


static nxt_conf_vldt_object_t  nxt_conf_vldt_java_members[] = {
    {
        .name       = nxt_string("classpath"),
        .type       = NXT_CONF_VLDT_ARRAY,
        .validator  = nxt_conf_vldt_array_iterator,
        .u.array    = nxt_conf_vldt_java_classpath,
    }, {
        .name       = nxt_string("webapp"),
        .type       = NXT_CONF_VLDT_STRING,
        .flags      = NXT_CONF_VLDT_REQUIRED,
        .validator  = nxt_conf_vldt_c_string,
        .u.string   = "webapp",
    }, {
        .name       = nxt_string("options"),
        .type       = NXT_CONF_VLDT_ARRAY,
        .validator  = nxt_conf_vldt_array_iterator,
        .u.array    = nxt_conf_vldt_java_option,
    }, {
        .name       = nxt_string("unit_jars"),
        .type       = NXT_CONF_VLDT_STRING,
        .validator  = nxt_conf_vldt_c_string,
        .u.string   = "unit_jars",
    }, {
        .name       = nxt_string("threads"),
        .type       = NXT_CONF_VLDT_INTEGER,
        .validator  = nxt_conf_vldt_threads,
    }, {
        .name       = nxt_string("thread_stack_size"),
        .type       = NXT_CONF_VLDT_INTEGER,
        .validator  = nxt_conf_vldt_thread_stack_size,
    },

    NXT_CONF_VLDT_NEXT(nxt_conf_vldt_common_members)
};


static nxt_conf_vldt_object_t  nxt_conf_vldt_wasm_members[] = {
    {
        .name       = nxt_string("module"),
        .type       = NXT_CONF_VLDT_STRING,
        .flags      = NXT_CONF_VLDT_REQUIRED,
        .validator  = nxt_conf_vldt_c_string,
        .u.string   = "module",
    }, {
        .name       = nxt_string("request_handler"),
        .type       = NXT_CONF_VLDT_STRING,
        .flags      = NXT_CONF_VLDT_REQUIRED,
        .validator  = nxt_conf_vldt_c_string,
        .u.string   = "request_handler",
    },{
        .name       = nxt_string("malloc_handler"),
        .type       = NXT_CONF_VLDT_STRING,
        .flags      = NXT_CONF_VLDT_REQUIRED,
        .validator  = nxt_conf_vldt_c_string,
        .u.string   = "malloc_handler",
    }, {
        .name       = nxt_string("free_handler"),
        .type       = NXT_CONF_VLDT_STRING,
        .flags      = NXT_CONF_VLDT_REQUIRED,
        .validator  = nxt_conf_vldt_c_string,
        .u.string   = "free_handler",
    }, {
        .name       = nxt_string("module_init_handler"),
        .type       = NXT_CONF_VLDT_STRING,
        .validator  = nxt_conf_vldt_c_string,
        .u.string   = "module_init_handler",
    }, {
        .name       = nxt_string("module_end_handler"),
        .type       = NXT_CONF_VLDT_STRING,
        .validator  = nxt_conf_vldt_c_string,
        .u.string   = "module_end_handler",
    }, {
        .name       = nxt_string("request_init_handler"),
        .type       = NXT_CONF_VLDT_STRING,
        .validator  = nxt_conf_vldt_c_string,
        .u.string   = "request_init_handler",
    }, {
        .name       = nxt_string("request_end_handler"),
        .type       = NXT_CONF_VLDT_STRING,
        .validator  = nxt_conf_vldt_c_string,
        .u.string   = "request_end_handler",
    }, {
        .name       = nxt_string("response_end_handler"),
        .type       = NXT_CONF_VLDT_STRING,
        .validator  = nxt_conf_vldt_c_string,
        .u.string   = "response_end_handler",
    }, {
        .name       = nxt_string("access"),
        .type       = NXT_CONF_VLDT_OBJECT,
        .validator  = nxt_conf_vldt_object,
        .u.members  = nxt_conf_vldt_wasm_access_members,
    },

    NXT_CONF_VLDT_NEXT(nxt_conf_vldt_common_members)
};


static nxt_conf_vldt_object_t  nxt_conf_vldt_wasm_wc_members[] = {
    {
        .name       = nxt_string("component"),
        .type       = NXT_CONF_VLDT_STRING,
        .flags      = NXT_CONF_VLDT_REQUIRED,
        .validator  = nxt_conf_vldt_c_string,
        .u.string   = "component",
    }, {
        .name       = nxt_string("access"),
        .type       = NXT_CONF_VLDT_OBJECT,
        .validator  = nxt_conf_vldt_object,
        .u.members  = nxt_conf_vldt_wasm_access_members,
    }, {
        .name       = nxt_string("execution_timeout"),
        .type       = NXT_CONF_VLDT_INTEGER,
        .validator  = nxt_conf_vldt_wasm_wc_timeout,
    },

    NXT_CONF_VLDT_NEXT(nxt_conf_vldt_common_members)
};


static nxt_conf_vldt_object_t  nxt_conf_vldt_wasm_access_members[] = {
    {
        .name       = nxt_string("filesystem"),
        .type       = NXT_CONF_VLDT_ARRAY,
        .validator  = nxt_conf_vldt_array_iterator,
        .u.array    = nxt_conf_vldt_wasm_dir,
    },

    NXT_CONF_VLDT_END
};


static nxt_conf_vldt_object_t  nxt_conf_vldt_common_members[] = {
    {
        .name       = nxt_string("type"),
        .type       = NXT_CONF_VLDT_STRING,
    }, {
        .name       = nxt_string("limits"),
        .type       = NXT_CONF_VLDT_OBJECT,
        .validator  = nxt_conf_vldt_app_limits,
        .u.members  = nxt_conf_vldt_app_limits_members,
    }, {
        .name       = nxt_string("processes"),
        .type       = NXT_CONF_VLDT_INTEGER | NXT_CONF_VLDT_OBJECT,
        .validator  = nxt_conf_vldt_processes,
        .u.members  = nxt_conf_vldt_app_processes_members,
    }, {
        .name       = nxt_string("user"),
        .type       = NXT_CONF_VLDT_STRING,
        .validator  = nxt_conf_vldt_c_string,
        .u.string   = "user",
    }, {
        .name       = nxt_string("group"),
        .type       = NXT_CONF_VLDT_STRING,
        .validator  = nxt_conf_vldt_c_string,
        .u.string   = "group",
    }, {
        .name       = nxt_string("working_directory"),
        .type       = NXT_CONF_VLDT_STRING,
        .validator  = nxt_conf_vldt_c_string,
        .u.string   = "working_directory",
    }, {
        .name       = nxt_string("environment"),
        .type       = NXT_CONF_VLDT_OBJECT,
        .validator  = nxt_conf_vldt_object_iterator,
        .u.object   = nxt_conf_vldt_environment,
    }, {
        .name       = nxt_string("isolation"),
        .type       = NXT_CONF_VLDT_OBJECT,
        .validator  = nxt_conf_vldt_isolation,
        .u.members  = nxt_conf_vldt_app_isolation_members,
    }, {
        .name       = nxt_string("stdout"),
        .type       = NXT_CONF_VLDT_STRING,
        .validator  = nxt_conf_vldt_c_string,
        .u.string   = "stdout",
    }, {
        .name       = nxt_string("stderr"),
        .type       = NXT_CONF_VLDT_STRING,
        .validator  = nxt_conf_vldt_c_string,
        .u.string   = "stderr",
    },

    NXT_CONF_VLDT_END
};


static nxt_conf_vldt_object_t  nxt_conf_vldt_app_limits_members[] = {
    {
        .name       = nxt_string("timeout"),
        .type       = NXT_CONF_VLDT_INTEGER,
        .validator  = nxt_conf_vldt_msec,
        .u.string   = "timeout",
    }, {
        .name       = nxt_string("start_timeout"),
        .type       = NXT_CONF_VLDT_INTEGER,
    }, {
        .name       = nxt_string("requests"),
        .type       = NXT_CONF_VLDT_INTEGER,
        .validator  = nxt_conf_vldt_requests,
    }, {
        .name       = nxt_string("shm"),
        .type       = NXT_CONF_VLDT_INTEGER,
        .validator  = nxt_conf_vldt_size,
        .u.string   = "shm",
    },

    NXT_CONF_VLDT_END
};


static nxt_conf_vldt_object_t  nxt_conf_vldt_app_processes_members[] = {
    {
        .name       = nxt_string("spare"),
        .type       = NXT_CONF_VLDT_INTEGER,
    }, {
        .name       = nxt_string("max"),
        .type       = NXT_CONF_VLDT_INTEGER,
    }, {
        .name       = nxt_string("idle_timeout"),
        .type       = NXT_CONF_VLDT_INTEGER,
    },

    NXT_CONF_VLDT_END
};


/*
 * The isolation validator accepts arbitrary "executable" paths and
 * lets the operator disable every isolation feature here.  This is
 * intentional: any peer who can write to the control socket already
 * has the same authority as the unitd main process (see the
 * SO_PEERCRED check landed in andypost/unit#14 — local users other
 * than root, unitd's user and the --control-user / --control-group
 * principals are rejected at the socket layer, not by this validator).
 * Allow-listing executable paths or forcing isolation = true here
 * is a deployment policy decision, not a config-schema concern;
 * deployments needing that should add a wrapping admission gate
 * upstream of the control API.
 */
static nxt_conf_vldt_object_t  nxt_conf_vldt_app_isolation_members[] = {
    {
        .name       = nxt_string("namespaces"),
        .type       = NXT_CONF_VLDT_OBJECT,
        .validator  = nxt_conf_vldt_clone_namespaces,
        .u.members  = nxt_conf_vldt_app_namespaces_members,
    },

#if (NXT_HAVE_CLONE_NEWUSER)
    {
        .name       = nxt_string("uidmap"),
        .type       = NXT_CONF_VLDT_ARRAY,
        .validator  = nxt_conf_vldt_array_iterator,
        .u.array    = nxt_conf_vldt_clone_uidmap,
    }, {
        .name       = nxt_string("gidmap"),
        .type       = NXT_CONF_VLDT_ARRAY,
        .validator  = nxt_conf_vldt_array_iterator,
        .u.array    = nxt_conf_vldt_clone_gidmap,
    },
#endif

#if (NXT_HAVE_ISOLATION_ROOTFS)
    {
        .name       = nxt_string("rootfs"),
        .type       = NXT_CONF_VLDT_STRING,
        .validator  = nxt_conf_vldt_rootfs_path,
    }, {
        .name       = nxt_string("automount"),
        .type       = NXT_CONF_VLDT_OBJECT,
        .validator  = nxt_conf_vldt_object,
        .u.members  = nxt_conf_vldt_app_automount_members,
    },
#endif

#if (NXT_HAVE_PR_SET_NO_NEW_PRIVS)
    {
        .name       = nxt_string("new_privs"),
        .type       = NXT_CONF_VLDT_BOOLEAN,
    },
#endif

#if (NXT_HAVE_CGROUP)
    {
        .name       = nxt_string("cgroup"),
        .type       = NXT_CONF_VLDT_OBJECT,
        .validator  = nxt_conf_vldt_object,
        .u.members  = nxt_conf_vldt_app_cgroup_members,
    },
#endif

    NXT_CONF_VLDT_END
};


static nxt_conf_vldt_object_t  nxt_conf_vldt_app_namespaces_members[] = {

#if (NXT_HAVE_CLONE_NEWUSER)
    {
        .name       = nxt_string("credential"),
        .type       = NXT_CONF_VLDT_BOOLEAN,
    },
#endif

#if (NXT_HAVE_CLONE_NEWPID)
    {
        .name       = nxt_string("pid"),
        .type       = NXT_CONF_VLDT_BOOLEAN,
    },
#endif

#if (NXT_HAVE_CLONE_NEWNET)
    {
        .name       = nxt_string("network"),
        .type       = NXT_CONF_VLDT_BOOLEAN,
    },
#endif

#if (NXT_HAVE_CLONE_NEWNS)
    {
        .name       = nxt_string("mount"),
        .type       = NXT_CONF_VLDT_BOOLEAN,
    },
#endif

#if (NXT_HAVE_CLONE_NEWUTS)
    {
        .name       = nxt_string("uname"),
        .type       = NXT_CONF_VLDT_BOOLEAN,
    },
#endif

#if (NXT_HAVE_CLONE_NEWCGROUP)
    {
        .name       = nxt_string("cgroup"),
        .type       = NXT_CONF_VLDT_BOOLEAN,
    },
#endif

    NXT_CONF_VLDT_END
};


#if (NXT_HAVE_ISOLATION_ROOTFS)

static nxt_conf_vldt_object_t  nxt_conf_vldt_app_automount_members[] = {
    {
        .name       = nxt_string("language_deps"),
        .type       = NXT_CONF_VLDT_BOOLEAN,
    }, {
        .name       = nxt_string("tmpfs"),
        .type       = NXT_CONF_VLDT_BOOLEAN,
    }, {
        .name       = nxt_string("procfs"),
        .type       = NXT_CONF_VLDT_BOOLEAN,
    },

    NXT_CONF_VLDT_END
};

#endif


#if (NXT_HAVE_CGROUP)

static nxt_conf_vldt_object_t  nxt_conf_vldt_app_cgroup_members[] = {
    {
        .name       = nxt_string("path"),
        .type       = NXT_CONF_VLDT_STRING,
        .flags      = NXT_CONF_VLDT_REQUIRED,
        .validator  = nxt_conf_vldt_cgroup_path,
    },

    NXT_CONF_VLDT_END
};

#endif


#if (NXT_HAVE_CLONE_NEWUSER)

static nxt_conf_vldt_object_t nxt_conf_vldt_app_procmap_members[] = {
    {
        .name       = nxt_string("container"),
        .type       = NXT_CONF_VLDT_INTEGER,
        .flags      = NXT_CONF_VLDT_REQUIRED,
        .validator  = nxt_conf_vldt_clone_id,
        .u.string   = "container",
    }, {
        .name       = nxt_string("host"),
        .type       = NXT_CONF_VLDT_INTEGER,
        .flags      = NXT_CONF_VLDT_REQUIRED,
        .validator  = nxt_conf_vldt_clone_id,
        .u.string   = "host",
    }, {
        .name       = nxt_string("size"),
        .type       = NXT_CONF_VLDT_INTEGER,
        .flags      = NXT_CONF_VLDT_REQUIRED,
        .validator  = nxt_conf_vldt_clone_id,
        .u.string   = "size",
    },

    NXT_CONF_VLDT_END
};

#endif


static nxt_conf_vldt_object_t  nxt_conf_vldt_upstream_members[] = {
    {
        .name       = nxt_string("servers"),
        .type       = NXT_CONF_VLDT_OBJECT,
        .validator  = nxt_conf_vldt_object_iterator,
        .u.object   = nxt_conf_vldt_server,
    },

    NXT_CONF_VLDT_END
};


static nxt_conf_vldt_object_t  nxt_conf_vldt_upstream_server_members[] = {
    {
        .name       = nxt_string("weight"),
        .type       = NXT_CONF_VLDT_NUMBER,
        .validator  = nxt_conf_vldt_server_weight,
    },

    NXT_CONF_VLDT_END
};


static nxt_conf_vldt_object_t  nxt_conf_vldt_access_log_members[] = {
    {
        .name       = nxt_string("path"),
        .type       = NXT_CONF_VLDT_STRING,
    }, {
        .name       = nxt_string("format"),
        .type       = NXT_CONF_VLDT_STRING | NXT_CONF_VLDT_OBJECT,
        .validator  = nxt_conf_vldt_access_log_format,
    }, {
        .name       = nxt_string("if"),
        .type       = NXT_CONF_VLDT_STRING,
        .validator  = nxt_conf_vldt_if,
    },

    NXT_CONF_VLDT_END
};


nxt_int_t
nxt_conf_validate(nxt_conf_validation_t *vldt)
{
    nxt_int_t  ret;
    u_char     error[NXT_MAX_ERROR_STR];

    vldt->tstr_state = nxt_tstr_state_new(vldt->pool, 1);
    if (nxt_slow_path(vldt->tstr_state == NULL)) {
        return NXT_ERROR;
    }

    ret = nxt_conf_vldt_type(vldt, NULL, vldt->conf, NXT_CONF_VLDT_OBJECT);
    if (ret != NXT_OK) {
        return ret;
    }

    ret = nxt_conf_vldt_object(vldt, vldt->conf, nxt_conf_vldt_root_members);
    if (ret != NXT_OK) {
        return ret;
    }

    ret = nxt_tstr_state_done(vldt->tstr_state, error);
    if (ret != NXT_OK) {
        ret = nxt_conf_vldt_error(vldt, "%s", error);

        /*
         * Deferred tstr compilation runs once the traversal has unwound, so
         * vldt->path no longer names the value that failed.  An empty pointer
         * here would claim the document root; report no location instead.
         */
        vldt->pointer.start = NULL;

        return ret;
    }

    return NXT_OK;
}


#define NXT_CONF_VLDT_ANY_TYPE_STR                                            \
    "either a null, a boolean, an integer, "                                  \
    "a number, a string, an array, or an object"


#if (NXT_HAVE_OTEL)

nxt_int_t
nxt_otel_validate_batch_size(nxt_conf_validation_t *vldt,
    nxt_conf_value_t *value, void *data)
{
    double  batch_size;

    batch_size = nxt_conf_get_number(value);

    /* Negated comparisons so a NaN (which makes every ordered compare false)
     * is rejected rather than silently accepted. */
    if (!(batch_size > 0)) {
        return nxt_conf_vldt_error(vldt, "The \"batch_size\" must be greater "
                                   "than 0.");
    }

    /*
     * Upper bound guards against absurd values. Note the effective ceiling is
     * MAX_QUEUE_SIZE in src/otel/src/lib.rs (the batch processor caps the
     * export batch at the queue size); anything larger is silently clamped.
     */
    if (!(batch_size <= 65536)) {
        return nxt_conf_vldt_error(vldt, "The \"batch_size\" must not "
                                   "exceed 65536.");
    }

    return NXT_OK;
}


nxt_int_t
nxt_otel_validate_sample_ratio(nxt_conf_validation_t *vldt,
    nxt_conf_value_t *value, void *data)
{
    double  sample_ratio;

    sample_ratio = nxt_conf_get_number(value);

    /* Negated range check so a NaN is rejected, not accepted. */
    if (!(sample_ratio >= 0 && sample_ratio <= 1)) {
        return nxt_conf_vldt_error(vldt, "The \"sampling_ratio\" must be "
                                   "between 0 and 1.");
    }

    return NXT_OK;
}


nxt_int_t
nxt_otel_validate_protocol(nxt_conf_validation_t *vldt,
    nxt_conf_value_t *value, void *data)
{
    nxt_str_t  proto;

    nxt_conf_get_string(value, &proto);

    if (nxt_str_eq(&proto, "HTTP", 4) || nxt_str_eq(&proto, "http", 4)) {
        return NXT_OK;
    }

    if (nxt_str_eq(&proto, "GRPC", 4) || nxt_str_eq(&proto, "grpc", 4)) {
        return NXT_OK;
    }

    return nxt_conf_vldt_error(vldt, "The \"protocol\" must be \"http\" "
                               "or \"grpc\".");
}

#endif


static nxt_int_t
nxt_conf_vldt_type(nxt_conf_validation_t *vldt, const nxt_str_t *name,
    nxt_conf_value_t *value, nxt_conf_vldt_type_t type)
{
    u_char      *p;
    nxt_str_t   expected;
    nxt_bool_t  comma;
    nxt_uint_t  value_type, n, t;
    u_char      buf[nxt_length(NXT_CONF_VLDT_ANY_TYPE_STR)];

    static const nxt_str_t  type_name[] = {
        nxt_string("a null"),
        nxt_string("a boolean"),
        nxt_string("an integer number"),
        nxt_string("a fractional number"),
        nxt_string("a string"),
        nxt_string("an array"),
        nxt_string("an object"),
    };

    value_type = nxt_conf_type(value);

    if ((1 << value_type) & type) {
        return NXT_OK;
    }

    p = buf;

    n = nxt_popcount(type);

    if (n > 1) {
        p = nxt_cpymem(p, "either ", 7);
    }

    comma = (n > 2);

    for ( ;; ) {
        t = __builtin_ffs(type) - 1;

        p = nxt_cpymem(p, type_name[t].start, type_name[t].length);

        n--;

        if (n == 0) {
            break;
        }

        if (comma) {
            *p++ = ',';
        }

        if (n == 1) {
            p = nxt_cpymem(p, " or", 3);
        }

        *p++ = ' ';

        type = type & ~(1 << t);
    }

    expected.length = p - buf;
    expected.start = buf;

    if (name == NULL) {
        return nxt_conf_vldt_error(vldt,
                                   "The configuration must be %V, but not %V.",
                                   &expected, &type_name[value_type]);
    }

    return nxt_conf_vldt_error(vldt,
                               "The \"%V\" value must be %V, but not %V.",
                               name, &expected, &type_name[value_type]);
}


/*
 * Serialize vldt->path into vldt->pointer as an RFC 6901 JSON Pointer.
 * Root is the empty string "". Segments are separated by '/'. Within each
 * segment, '~' is encoded as "~0" and '/' as "~1" (in that order).
 *
 * Never fails validation: on allocation failure the pointer is left empty.
 */
/*
 * A configuration string is JSON text, and RFC 8259 Sect. 8.1 defines JSON
 * text as UTF-8.  The parser does not enforce it: nxt_conf_json_parse_string()
 * copies every byte above 0x1F through untouched, so a PUT can store bytes that
 * no JSON parser reads back -- including the body of GET /config, which is
 * served as "application/json", a media type that carries no charset parameter.
 *
 * This walks the parsed tree rather than the schema.  A configuration option
 * added later cannot escape the check by forgetting to ask for it, which is the
 * property that matters here: the zero-byte guards this fork already carries
 * were written one sink at a time, and the sink nobody reported kept its hole.
 *
 * A zero byte is deliberately NOT rejected.  It is valid UTF-8, and "location"
 * accepts one today and percent-encodes it (test/test_return.py:137), so
 * refusing it here would break a documented behaviour to fix a different
 * problem.  The path sinks guard themselves; see nxt_http_static.c.
 */

static nxt_int_t
nxt_conf_vldt_encoding_str(nxt_conf_validation_t *vldt, const nxt_str_t *str,
    const char *what)
{
    if (nxt_slow_path(!nxt_utf8_is_valid(str->start, str->length))) {
        return nxt_conf_vldt_error(vldt, "The %s is not valid UTF-8.  JSON "
                                   "text is UTF-8 (RFC 8259 Sect. 8.1), so "
                                   "these bytes have no JSON representation "
                                   "and could not be read back.", what);
    }

    return NXT_OK;
}


static nxt_int_t
nxt_conf_vldt_encoding_value(nxt_conf_validation_t *vldt,
    nxt_conf_value_t *value)
{
    u_char                *p;
    uint32_t              index, next, count;
    nxt_str_t             name, str;
    nxt_int_t             ret;
    nxt_conf_value_t      *member;
    nxt_conf_vldt_path_t  seg;

    u_char                buf[sizeof("4294967295") - 1];

    switch (nxt_conf_type(value)) {

    case NXT_CONF_STRING:
        nxt_conf_get_string(value, &str);

        return nxt_conf_vldt_encoding_str(vldt, &str, "value");

    case NXT_CONF_ARRAY:
        count = nxt_conf_array_elements_count(value);

        for (index = 0; index < count; index++) {
            p = nxt_sprintf(buf, buf + sizeof(buf), "%uD", index);

            seg.prev = vldt->path;
            seg.seg.start = buf;
            seg.seg.length = p - buf;
            vldt->path = &seg;

            ret = nxt_conf_vldt_encoding_value(vldt,
                                    nxt_conf_get_array_element(value, index));

            vldt->path = seg.prev;

            if (nxt_slow_path(ret != NXT_OK)) {
                return ret;
            }
        }

        return NXT_OK;

    case NXT_CONF_OBJECT:
        next = 0;

        for ( ;; ) {
            member = nxt_conf_next_object_member(value, &name, &next);

            if (member == NULL) {
                break;
            }

            /*
             * Check the name before it becomes a path segment.  The pointer
             * rendered for an error is echoed in the response body, so putting
             * the offending bytes there would make the error report itself
             * unreadable for the same reason it is being reported.  A bad name
             * is reported against the object that holds it.
             */

            ret = nxt_conf_vldt_encoding_str(vldt, &name, "member name");

            if (nxt_slow_path(ret != NXT_OK)) {
                return ret;
            }

            seg.prev = vldt->path;
            seg.seg = name;
            vldt->path = &seg;

            ret = nxt_conf_vldt_encoding_value(vldt, member);

            vldt->path = seg.prev;

            if (nxt_slow_path(ret != NXT_OK)) {
                return ret;
            }
        }

        return NXT_OK;

    default:
        return NXT_OK;
    }
}


nxt_int_t
nxt_conf_validate_encoding(nxt_conf_validation_t *vldt)
{
    return nxt_conf_vldt_encoding_value(vldt, vldt->conf);
}


static void
nxt_conf_vldt_render_pointer(nxt_conf_validation_t *vldt)
{
    u_char                *p;
    size_t                size, n;
    u_char                c;
    nxt_conf_vldt_path_t  *node;

    static u_char  empty[1] = "";

    /*
     * Always produce a non-NULL pointer: the empty string "" is the
     * RFC 6901 pointer to the document root. Callers distinguish
     * "validation error, pointer available" from "no pointer" via
     * start != NULL.
     */
    vldt->pointer.length = 0;
    vldt->pointer.start = empty;

    if (vldt->path == NULL) {
        return;
    }

    size = 0;
    for (node = vldt->path; node != NULL; node = node->prev) {
        if (nxt_slow_path(size == NXT_SIZE_T_MAX)) {
            vldt->pointer.start = NULL;
            return;
        }
        size += 1;  /* leading '/' */
        for (n = 0; n < node->seg.length; n++) {
            c = node->seg.start[n];
            if (nxt_slow_path(size >= NXT_SIZE_T_MAX - 1)) {
                vldt->pointer.start = NULL;
                return;
            }
            size += (c == '~' || c == '/') ? 2 : 1;
        }
    }

    p = nxt_mp_nget(vldt->pool, size);
    if (p == NULL) {
        vldt->pointer.start = NULL;
        return;
    }

    vldt->pointer.start = p;
    vldt->pointer.length = size;

    p += size;

    for (node = vldt->path; node != NULL; node = node->prev) {
        for (n = node->seg.length; n > 0; n--) {
            c = node->seg.start[n - 1];
            if (c == '~') {
                *--p = '0';
                *--p = '~';
            } else if (c == '/') {
                *--p = '1';
                *--p = '~';
            } else {
                *--p = c;
            }
        }
        *--p = '/';
    }
}


static nxt_int_t
nxt_conf_vldt_verror(nxt_conf_validation_t *vldt, const char *fmt,
    va_list args)
{
    u_char   *p, *end;
    size_t   size;
    u_char   error[NXT_MAX_ERROR_STR];

    end = nxt_vsprintf(error, error + NXT_MAX_ERROR_STR, fmt, args);

    size = end - error;

    p = nxt_mp_nget(vldt->pool, size);
    if (p == NULL) {
        return NXT_ERROR;
    }

    nxt_memcpy(p, error, size);

    vldt->error.length = size;
    vldt->error.start = p;

    nxt_conf_vldt_render_pointer(vldt);

    return NXT_DECLINED;
}


static nxt_int_t
nxt_conf_vldt_error(nxt_conf_validation_t *vldt, const char *fmt, ...)
{
    va_list    args;
    nxt_int_t  ret;

    va_start(args, fmt);
    ret = nxt_conf_vldt_verror(vldt, fmt, args);
    va_end(args);

    return ret;
}


/*
 * Report an error against a member of the object being validated, for the
 * semantic checks that run once nxt_conf_vldt_object() has finished the
 * traversal and already popped that member's path segment.  Without this the
 * location would name the containing object instead of the value that failed.
 */

static nxt_int_t
nxt_conf_vldt_member_error(nxt_conf_validation_t *vldt,
    const nxt_str_t *member, const char *fmt, ...)
{
    va_list               args;
    nxt_int_t             ret;
    nxt_conf_vldt_path_t  seg;

    seg.prev = vldt->path;
    seg.seg = *member;
    vldt->path = &seg;

    va_start(args, fmt);
    ret = nxt_conf_vldt_verror(vldt, fmt, args);
    va_end(args);

    vldt->path = seg.prev;

    return ret;
}


/*
 * Damerau-Levenshtein distance between two byte strings. Rejects inputs
 * that would overflow the stack buffer by returning SIZE_MAX.
 *
 * Used only inside validation error paths; input lengths are bounded by
 * configuration member-name lengths.
 */
#define NXT_CONF_VLDT_EDIT_MAX  64

static size_t
nxt_conf_vldt_edit_distance(const nxt_str_t *a, const nxt_str_t *b)
{
    size_t  i, j, cost, ins, del, sub, tr, min;
    size_t  prev2[NXT_CONF_VLDT_EDIT_MAX + 1];
    size_t  prev[NXT_CONF_VLDT_EDIT_MAX + 1];
    size_t  curr[NXT_CONF_VLDT_EDIT_MAX + 1];

    if (a->length > NXT_CONF_VLDT_EDIT_MAX
        || b->length > NXT_CONF_VLDT_EDIT_MAX)
    {
        return (size_t) -1;
    }

    for (j = 0; j <= b->length; j++) {
        prev[j] = j;
        prev2[j] = 0;
    }

    for (i = 1; i <= a->length; i++) {
        curr[0] = i;

        for (j = 1; j <= b->length; j++) {
            cost = (a->start[i - 1] == b->start[j - 1]) ? 0 : 1;

            ins = curr[j - 1] + 1;        /* left neighbour  */
            del = prev[j] + 1;            /* upper neighbour */
            sub = prev[j - 1] + cost;     /* diagonal        */

            min = ins < del ? ins : del;
            if (sub < min) {
                min = sub;
            }

            if (i > 1 && j > 1
                && a->start[i - 1] == b->start[j - 2]
                && a->start[i - 2] == b->start[j - 1])
            {
                tr = prev2[j - 2] + 1;
                if (tr < min) {
                    min = tr;
                }
            }

            curr[j] = min;
        }

        for (j = 0; j <= b->length; j++) {
            prev2[j] = prev[j];
            prev[j] = curr[j];
        }
    }

    return prev[b->length];
}


/*
 * Emit "Unknown parameter" error for a member not present in the schema
 * table. If a sufficiently-close, uniquely-best candidate exists, store
 * its name in vldt->suggestion so the response body can surface it.
 *
 * Does NOT modify the legacy error-message wording.
 */
static nxt_int_t
nxt_conf_vldt_unknown_member(nxt_conf_validation_t *vldt,
    const nxt_str_t *name, nxt_conf_vldt_object_t *vals)
{
    size_t                  d, best, second;
    size_t                  threshold, shorter;
    nxt_conf_vldt_object_t  *v, *best_v;

    best = (size_t) -1;
    second = (size_t) -1;
    best_v = NULL;

    v = vals;

    for ( ;; ) {
        if (v->name.length == 0) {
            if (v->u.members != NULL) {
                v = v->u.members;
                continue;
            }
            break;
        }

        d = nxt_conf_vldt_edit_distance(name, &v->name);
        if (d < best) {
            second = best;
            best = d;
            best_v = v;
        } else if (d < second) {
            second = d;
        }

        v++;
    }

    threshold = nxt_max((size_t) 2, name->length / 3);

    /*
     * Require the edit to cover at most half of the shorter name as well as
     * to stay under the threshold.  The threshold alone is too permissive for
     * short names: at two bytes it admits a distance of 2, which is every
     * two-letter member in the schema, so "zz" would "did you mean" its way to
     * an unrelated name it shares no characters with.
     *
     * best < second keeps the match unambiguous.
     */

    if (best_v != NULL && best <= threshold && best < second) {
        shorter = nxt_min(name->length, best_v->name.length);

        if (best * 2 <= shorter) {
            vldt->suggestion = best_v->name;
        }
    }

    return nxt_conf_vldt_error(vldt, "Unknown parameter \"%V\".", name);
}


nxt_inline nxt_int_t
nxt_conf_vldt_unsupported(nxt_conf_validation_t *vldt, nxt_conf_value_t *value,
    void *data)
{
    return nxt_conf_vldt_error(vldt, "Unit is built without the \"%s\" "
                                     "option support.", data);
}


static nxt_int_t
nxt_conf_vldt_var(nxt_conf_validation_t *vldt, const nxt_str_t *name,
    nxt_str_t *value)
{
    u_char  error[NXT_MAX_ERROR_STR];

    if (nxt_tstr_test(vldt->tstr_state, value, error) != NXT_OK) {
        return nxt_conf_vldt_error(vldt, "%s in the \"%V\" value.",
                                   error, name);
    }

    return NXT_OK;
}


static nxt_int_t
nxt_conf_vldt_if(nxt_conf_validation_t *vldt, nxt_conf_value_t *value,
    void *data)
{
    nxt_str_t  str;

    static const nxt_str_t  if_str = nxt_string("if");

    if (nxt_conf_type(value) != NXT_CONF_STRING) {
        return nxt_conf_vldt_error(vldt, "The \"if\" must be a string");
    }

    nxt_conf_get_string(value, &str);

    if (str.length == 0) {
        return NXT_OK;
    }

    if (str.start[0] == '!') {
        str.start++;
        str.length--;
    }

    if (nxt_is_tstr(&str)) {
        return nxt_conf_vldt_var(vldt, &if_str, &str);
    }

    return NXT_OK;
}


typedef struct {
    nxt_mp_t      *pool;
    nxt_str_t     *type;
    nxt_lvlhsh_t  hash;
} nxt_conf_vldt_mtypes_ctx_t;


static nxt_int_t
nxt_conf_vldt_mtypes(nxt_conf_validation_t *vldt, nxt_conf_value_t *value,
    void *data)
{
    nxt_int_t                   ret;
    nxt_conf_vldt_mtypes_ctx_t  ctx;

    ctx.pool = nxt_mp_create(1024, 128, 256, 32);
    if (nxt_slow_path(ctx.pool == NULL)) {
        return NXT_ERROR;
    }

    nxt_lvlhsh_init(&ctx.hash);

    vldt->ctx = &ctx;

    ret = nxt_conf_vldt_object_iterator(vldt, value,
                                        &nxt_conf_vldt_mtypes_type);

    vldt->ctx = NULL;

    nxt_mp_destroy(ctx.pool);

    return ret;
}


static nxt_int_t
nxt_conf_vldt_mtypes_type(nxt_conf_validation_t *vldt, nxt_str_t *name,
    nxt_conf_value_t *value)
{
    nxt_int_t                   ret;
    nxt_conf_vldt_mtypes_ctx_t  *ctx;

    ret = nxt_conf_vldt_type(vldt, name, value,
                             NXT_CONF_VLDT_STRING|NXT_CONF_VLDT_ARRAY);
    if (ret != NXT_OK) {
        return ret;
    }

    ctx = vldt->ctx;

    ctx->type = nxt_mp_get(ctx->pool, sizeof(nxt_str_t));
    if (nxt_slow_path(ctx->type == NULL)) {
        return NXT_ERROR;
    }

    *ctx->type = *name;

    if (nxt_conf_type(value) == NXT_CONF_ARRAY) {
        return nxt_conf_vldt_array_iterator(vldt, value,
                                            &nxt_conf_vldt_mtypes_extension);
    }

    /* NXT_CONF_STRING */

    return nxt_conf_vldt_mtypes_extension(vldt, value);
}


static nxt_int_t
nxt_conf_vldt_mtypes_extension(nxt_conf_validation_t *vldt,
    nxt_conf_value_t *value)
{
    nxt_str_t                   exten, *dup_type;
    nxt_conf_vldt_mtypes_ctx_t  *ctx;

    ctx = vldt->ctx;

    if (nxt_conf_type(value) != NXT_CONF_STRING) {
        return nxt_conf_vldt_error(vldt, "The \"%V\" MIME type array must "
                                   "contain only strings.", ctx->type);
    }

    nxt_conf_get_string(value, &exten);

    if (exten.length == 0) {
        return nxt_conf_vldt_error(vldt, "An empty file extension for "
                                         "the \"%V\" MIME type.", ctx->type);
    }

    dup_type = nxt_http_static_mtype_get(&ctx->hash, &exten);

    if (dup_type->length != 0) {
        return nxt_conf_vldt_error(vldt, "The \"%V\" file extension has been "
                                         "declared for \"%V\" and \"%V\" "
                                         "MIME types at the same time.",
                                         &exten, dup_type, ctx->type);
    }

    return nxt_http_static_mtypes_hash_add(ctx->pool, &ctx->hash, &exten,
                                           ctx->type);
}


static nxt_int_t
nxt_conf_vldt_listener(nxt_conf_validation_t *vldt, nxt_str_t *name,
    nxt_conf_value_t *value)
{
    nxt_int_t       ret;
    nxt_str_t       str;
    nxt_sockaddr_t  *sa;
#if (NXT_HAVE_HTTP1_MODULE)
    nxt_thread_t    *thread;
#endif

    static const nxt_str_t  pass_str = nxt_string("pass");
    static const nxt_str_t  app_str = nxt_string("application");

#if (NXT_HAVE_HTTP1_MODULE)
    /*
     * A stored configuration passes: the router does not open the listener
     * and logs why.
     */
    thread = nxt_thread();

    if (nxt_slow_path(thread->runtime->http1_missing && !vldt->restored)) {
        return nxt_conf_vldt_error(vldt, "The HTTP/1 module is not loaded, "
                                   "so \"listeners\" cannot be used.");
    }
#endif

    if (nxt_slow_path(nxt_str_dup(vldt->pool, &str, name) == NULL)) {
        return NXT_ERROR;
    }

    sa = nxt_sockaddr_parse(vldt->pool, &str);
    if (nxt_slow_path(sa == NULL)) {
        return nxt_conf_vldt_error(vldt,
                                   "The listener address \"%V\" is invalid.",
                                   name);
    }

    ret = nxt_conf_vldt_type(vldt, name, value, NXT_CONF_VLDT_OBJECT);
    if (ret != NXT_OK) {
        return ret;
    }

    /*
     * The router refuses a listener with no action.  A stored configuration
     * cannot have one, because the router never applied it, so a restored
     * configuration is checked the same way.
     */

    if (nxt_conf_get_object_member(value, &pass_str, NULL) == NULL
        && nxt_conf_get_object_member(value, &app_str, NULL) == NULL)
    {
        return nxt_conf_vldt_error(vldt, "The listener \"%V\" must have "
                                   "either \"pass\" or \"application\" "
                                   "option set.", name);
    }

    return nxt_conf_vldt_object(vldt, value, nxt_conf_vldt_listener_members);
}


static nxt_int_t
nxt_conf_vldt_action(nxt_conf_validation_t *vldt, nxt_conf_value_t *value,
    void *data)
{
    nxt_uint_t              i;
    nxt_conf_value_t        *action;
    nxt_conf_vldt_object_t  *members;

    static const struct {
        nxt_str_t               name;
        nxt_conf_vldt_object_t  *members;

    } actions[] = {
        { nxt_string("pass"), nxt_conf_vldt_pass_action_members },
        { nxt_string("return"), nxt_conf_vldt_return_action_members },
        { nxt_string("share"), nxt_conf_vldt_share_action_members },
        { nxt_string("proxy"), nxt_conf_vldt_proxy_action_members },
    };

    members = NULL;

    for (i = 0; i < nxt_nitems(actions); i++) {
        action = nxt_conf_get_object_member(value, &actions[i].name, NULL);

        if (action == NULL) {
            continue;
        }

        if (members != NULL) {
            return nxt_conf_vldt_error(vldt, "The \"action\" object must have "
                                       "just one of \"pass\", \"return\", "
                                       "\"share\", or \"proxy\" options set.");
        }

        members = actions[i].members;
    }

    if (members == NULL) {
        return nxt_conf_vldt_error(vldt, "The \"action\" object must have "
                                   "either \"pass\", \"return\", \"share\", "
                                   "or \"proxy\" option set.");
    }

    return nxt_conf_vldt_object(vldt, value, members);
}


static nxt_int_t
nxt_conf_vldt_pass(nxt_conf_validation_t *vldt, nxt_conf_value_t *value,
    void *data)
{
    nxt_str_t  pass;
    nxt_int_t  ret;
    nxt_str_t  segments[3];

    static const nxt_str_t  targets_str = nxt_string("targets");

    nxt_conf_get_string(value, &pass);

    ret = nxt_http_pass_segments(vldt->pool, &pass, segments, 3);

    if (ret != NXT_OK) {
        if (ret == NXT_DECLINED) {
            return nxt_conf_vldt_error(vldt, "Request \"pass\" value \"%V\" "
                                       "is invalid.", &pass);
        }

        return NXT_ERROR;
    }

    if (nxt_str_eq(&segments[0], "applications", 12)) {

        if (segments[1].length == 0) {
            goto error;
        }

        value = nxt_conf_get_object_member(vldt->conf, &segments[0], NULL);

        if (value == NULL) {
            goto error;
        }

        value = nxt_conf_get_object_member(value, &segments[1], NULL);

        if (value == NULL) {
            goto error;
        }

        if (segments[2].length > 0) {
            value = nxt_conf_get_object_member(value, &targets_str, NULL);

            if (value == NULL) {
                goto error;
            }

            value = nxt_conf_get_object_member(value, &segments[2], NULL);

            if (value == NULL) {
                goto error;
            }
        }

        return NXT_OK;
    }

    if (nxt_str_eq(&segments[0], "upstreams", 9)) {

        if (segments[1].length == 0 || segments[2].length != 0) {
            goto error;
        }

        value = nxt_conf_get_object_member(vldt->conf, &segments[0], NULL);

        if (value == NULL) {
            goto error;
        }

        value = nxt_conf_get_object_member(value, &segments[1], NULL);

        if (value == NULL) {
            goto error;
        }

        return NXT_OK;
    }

    if (nxt_str_eq(&segments[0], "routes", 6)) {

        if (segments[2].length != 0) {
            goto error;
        }

        value = nxt_conf_get_object_member(vldt->conf, &segments[0], NULL);

        if (value == NULL) {
            goto error;
        }

        if (segments[1].length == 0) {
            if (nxt_conf_type(value) != NXT_CONF_ARRAY) {
                goto error;
            }

            return NXT_OK;
        }

        if (nxt_conf_type(value) != NXT_CONF_OBJECT) {
            goto error;
        }

        value = nxt_conf_get_object_member(value, &segments[1], NULL);

        if (value == NULL) {
            goto error;
        }

        return NXT_OK;
    }

error:

    return nxt_conf_vldt_error(vldt, "Request \"pass\" points to invalid "
                               "location \"%V\".", &pass);
}


static nxt_int_t
nxt_conf_vldt_return(nxt_conf_validation_t *vldt, nxt_conf_value_t *value,
    void *data)
{
    int64_t  status;

    status = nxt_conf_get_number(value);

    if (status < NXT_HTTP_INVALID || status > NXT_HTTP_STATUS_MAX) {
        return nxt_conf_vldt_error(vldt, "The \"return\" value is out of "
                                   "allowed HTTP status code range 0-999.");
    }

    return NXT_OK;
}


/*
 * "index" is appended to a "share" directory and the result is handed to
 * open() as a NUL-terminated C string (nxt_http_static.c, where the name is
 * assembled).  An embedded NUL truncates the name there, so "a\u0000b" opens
 * "a".  Unlike "share" this value is not a template, so it can be refused once
 * at configuration time instead of on every request.
 *
 * The neighbouring "share" has the same guard applied per request, and
 * "component" and the environment names and values are refused the same way;
 * this is the sink that was missed.
 */

static nxt_int_t
nxt_conf_vldt_index(nxt_conf_validation_t *vldt, nxt_conf_value_t *value,
    void *data)
{
    nxt_str_t  str;

    nxt_conf_get_string(value, &str);

    /* memchr() on a null pointer is undefined even for a zero length. */

    if (str.length != 0
        && nxt_slow_path(memchr(str.start, '\0', str.length) != NULL))
    {
        return nxt_conf_vldt_error(vldt, "The \"index\" must not contain "
                                   "null character.");
    }

    return NXT_OK;
}


static nxt_int_t
nxt_conf_vldt_share(nxt_conf_validation_t *vldt, nxt_conf_value_t *value,
    void *data)
{
    if (nxt_conf_type(value) == NXT_CONF_ARRAY) {
        if (nxt_conf_array_elements_count(value) == 0) {
            return nxt_conf_vldt_error(vldt, "The \"share\" array "
                                       "must contain at least one element.");
        }

        return nxt_conf_vldt_array_iterator(vldt, value,
                                            &nxt_conf_vldt_share_element);
    }

    /* NXT_CONF_STRING */

    return nxt_conf_vldt_share_element(vldt, value);
}


static nxt_int_t
nxt_conf_vldt_share_element(nxt_conf_validation_t *vldt,
    nxt_conf_value_t *value)
{
    nxt_str_t  str;

    static const nxt_str_t  share = nxt_string("share");

    if (nxt_conf_type(value) != NXT_CONF_STRING) {
        return nxt_conf_vldt_error(vldt, "The \"share\" array must "
                                   "contain only string values.");
    }

    nxt_conf_get_string(value, &str);

    if (nxt_is_tstr(&str)) {
        return nxt_conf_vldt_var(vldt, &share, &str);
    }

    return NXT_OK;
}


static nxt_int_t
nxt_conf_vldt_proxy(nxt_conf_validation_t *vldt, nxt_conf_value_t *value,
    void *data)
{
    nxt_str_t       name, *ret;
    nxt_sockaddr_t  *sa;

    ret = nxt_conf_get_string_dup(value, vldt->pool, &name);
    if (nxt_slow_path(ret == NULL)) {
        return NXT_ERROR;
    }

    if (nxt_str_start(&name, "http://", 7)) {
        name.length -= 7;
        name.start += 7;

        sa = nxt_sockaddr_parse(vldt->pool, &name);
        if (sa != NULL) {
            return NXT_OK;
        }
    }

    return nxt_conf_vldt_error(vldt, "The \"proxy\" address is invalid \"%V\"",
                               &name);
}


static nxt_int_t
nxt_conf_vldt_python(nxt_conf_validation_t *vldt, nxt_conf_value_t *value,
    void *data)
{
    nxt_conf_value_t  *targets;

    static const nxt_str_t  targets_str = nxt_string("targets");

    targets = nxt_conf_get_object_member(value, &targets_str, NULL);

    if (targets != NULL) {
        return nxt_conf_vldt_object(vldt, value, nxt_conf_vldt_python_members);
    }

    return nxt_conf_vldt_object(vldt, value,
                                nxt_conf_vldt_python_notargets_members);
}


static nxt_int_t
nxt_conf_vldt_python_path(nxt_conf_validation_t *vldt,
    nxt_conf_value_t *value, void *data)
{
    if (nxt_conf_type(value) == NXT_CONF_ARRAY) {
        return nxt_conf_vldt_array_iterator(vldt, value,
                                            &nxt_conf_vldt_python_path_element);
    }

    /* NXT_CONF_STRING */

    return NXT_OK;
}


static nxt_int_t
nxt_conf_vldt_python_path_element(nxt_conf_validation_t *vldt,
    nxt_conf_value_t *value)
{
    if (nxt_conf_type(value) != NXT_CONF_STRING) {
        return nxt_conf_vldt_error(vldt, "The \"path\" array must contain "
                                   "only string values.");
    }

    return NXT_OK;
}


static nxt_int_t
nxt_conf_vldt_python_protocol(nxt_conf_validation_t *vldt,
    nxt_conf_value_t *value, void *data)
{
    nxt_str_t  proto;

    static const nxt_str_t  wsgi = nxt_string("wsgi");
    static const nxt_str_t  asgi = nxt_string("asgi");

    nxt_conf_get_string(value, &proto);

    if (nxt_strstr_eq(&proto, &wsgi) || nxt_strstr_eq(&proto, &asgi)) {
        return NXT_OK;
    }

    return nxt_conf_vldt_error(vldt, "The \"protocol\" can either be "
                                     "\"wsgi\" or \"asgi\".");
}


static nxt_int_t
nxt_conf_vldt_python_prefix(nxt_conf_validation_t *vldt,
    nxt_conf_value_t *value, void *data)
{
    nxt_str_t  prefix;

    if (nxt_conf_type(value) != NXT_CONF_STRING) {
        return nxt_conf_vldt_error(vldt, "The \"prefix\" must be a string "
                                   "beginning with \"/\".");
    }

    nxt_conf_get_string(value, &prefix);

    if (!nxt_strchr_start(&prefix, '/')) {
        return nxt_conf_vldt_error(vldt, "The \"prefix\" must be a string "
                                   "beginning with \"/\".");
    }

    return NXT_OK;
}

static nxt_int_t
nxt_conf_vldt_listen_threads(nxt_conf_validation_t *vldt,
    nxt_conf_value_t *value, void *data)
{
    int64_t  threads;

    threads = nxt_conf_get_number(value);

    if (threads < 1) {
        return nxt_conf_vldt_error(vldt, "The \"listen_threads\" number must "
                                   "be equal to or greater than 1.");
    }

    if (threads > NXT_INT32_T_MAX) {
        return nxt_conf_vldt_error(vldt, "The \"listen_threads\" number must "
                                   "not exceed %d.", NXT_INT32_T_MAX);
    }

    return NXT_OK;
}


/*
 * The rate is in bytes per second.  The router compares it with the
 * elapsed time in milliseconds as a 64-bit product.  The upper limit
 * keeps this product in range.
 */

static nxt_int_t
nxt_conf_vldt_min_rate(nxt_conf_validation_t *vldt, nxt_conf_value_t *value,
    void *data)
{
    int64_t     rate;
    const char  *name;

    name = data;
    rate = nxt_conf_get_number(value);

    if (rate < 0) {
        return nxt_conf_vldt_error(vldt, "The \"%s\" number must be "
                                   "equal to or greater than 0.", name);
    }

    if (rate > NXT_INT32_T_MAX) {
        return nxt_conf_vldt_error(vldt, "The \"%s\" number must "
                                   "not exceed %d.", name, NXT_INT32_T_MAX);
    }

    return NXT_OK;
}


/*
 * A timeout in seconds.  NXT_CONF_MAP_MSEC converts it to milliseconds in a
 * 32-bit nxt_msec_t.  nxt_msec_diff() compares two such values as a signed
 * difference, so a timeout above NXT_INT32_T_MAX milliseconds fires at once.
 * The bound is the same as for "start_timeout".
 *
 * Earlier versions accepted any integer.  A stored configuration can have a
 * value out of the range.  It is kept, with a warning.  nxt_conf_map_object()
 * maps it to 4294967 seconds, so the timer fires at once, as before on x86.
 */

static nxt_int_t
nxt_conf_vldt_msec(nxt_conf_validation_t *vldt, nxt_conf_value_t *value,
    void *data)
{
    double      num;
    const char  *name;

    name = data;
    num = nxt_conf_get_number(value);

    if (num >= 0 && num <= NXT_INT32_T_MAX / 1000) {
        return NXT_OK;
    }

    if (!vldt->restored) {
        if (num < 0) {
            return nxt_conf_vldt_error(vldt, "The \"%s\" number must not "
                                       "be negative.", name);
        }

        return nxt_conf_vldt_error(vldt, "The \"%s\" number must not "
                                   "exceed %d.", name, NXT_INT32_T_MAX / 1000);
    }

    return nxt_conf_vldt_restored_range(vldt, name, 0, NXT_INT32_T_MAX / 1000,
                                        "the timer fires at once");
}


/*
 * A stored configuration from an earlier version can have a number that the
 * control API now refuses.  Refusing it at startup would leave unitd with no
 * configuration.  So it is kept, with a warning.
 */

static nxt_int_t
nxt_conf_vldt_restored_range(nxt_conf_validation_t *vldt, const char *name,
    int64_t min, int64_t max, const char *effect)
{
    nxt_str_t  pointer;

    pointer = vldt->pointer;
    nxt_conf_vldt_render_pointer(vldt);

    nxt_thread_log_error(NXT_LOG_WARN, "the restored configuration has a "
                         "\"%s\" number out of the range %L to %L at \"%V\".  "
                         "The control API now refuses it.  It is kept, and "
                         "%s.  Correct it to be able to update the "
                         "configuration.", name, min, max, &vldt->pointer,
                         effect);

    vldt->pointer = pointer;

    return NXT_OK;
}


/*
 * The "level" of a compressor is mapped with NXT_CONF_MAP_INT.  The router
 * does not check the result of nxt_http_comp_compression_init(), so a
 * number out of the range of an int turned compression off for the whole
 * configuration.  A number in the range but not supported by the encoder
 * is replaced with its default level, with a notice in the log, when the
 * router applies the configuration.
 */

static nxt_int_t
nxt_conf_vldt_compression_level(nxt_conf_validation_t *vldt,
    nxt_conf_value_t *value, void *data)
{
    double  num;

    num = nxt_conf_get_number(value);

    if (num >= -(double) NXT_INT32_T_MAX - 1 && num <= NXT_INT32_T_MAX) {
        return NXT_OK;
    }

    if (!vldt->restored) {
        return nxt_conf_vldt_error(vldt, "The \"level\" number must be "
                                   "between %d and %d.",
                                   -NXT_INT32_T_MAX - 1, NXT_INT32_T_MAX);
    }

    return nxt_conf_vldt_restored_range(vldt, "level",
                                        -(int64_t) NXT_INT32_T_MAX - 1,
                                        NXT_INT32_T_MAX,
                                        "compression is off");
}


/*
 * A size option.  The number must be from 0 to NXT_SIZE_T_MAX
 * (NXT_CONF_SIZE_BOUND in src/nxt_conf.h).  It is compared as a double: a
 * conversion to an integer type first is undefined for a number out of range.
 *
 * Earlier versions accepted a negative size, and NXT_CONF_MAP_SIZE gave a
 * size near SIZE_MAX.  A stored configuration with one is still loaded, with
 * a warning, as nxt_controller_start() does for the encoding.  Else unitd
 * would start with no configuration at all.  The control API refuses a
 * negative size: vldt->restored is set only for the stored configuration.
 */

static nxt_int_t
nxt_conf_vldt_size(nxt_conf_validation_t *vldt, nxt_conf_value_t *value,
    void *data)
{
    double      size;
    nxt_str_t   pointer;
    const char  *name;

    name = data;
    size = nxt_conf_get_number(value);

    if (size < 0) {
        if (vldt->restored && size >= -(double) NXT_CONF_SIZE_BOUND) {
            pointer = vldt->pointer;
            nxt_conf_vldt_render_pointer(vldt);

            nxt_thread_log_error(NXT_LOG_WARN, "the restored configuration "
                                 "has a negative \"%s\" at \"%V\".  The "
                                 "control API now refuses it.  It is kept, "
                                 "and it works as before; correct it to be "
                                 "able to update the configuration.",
                                 name, &vldt->pointer);

            vldt->pointer = pointer;

            return NXT_OK;
        }

        return nxt_conf_vldt_error(vldt, "The \"%s\" number must not be "
                                   "negative.", name);
    }

    if (size >= (double) NXT_CONF_SIZE_BOUND) {
        return nxt_conf_vldt_error(vldt, "The \"%s\" number must be less "
                                   "than %uL.", name, NXT_CONF_SIZE_BOUND);
    }

    return NXT_OK;
}


/*
 * "requests" is mapped with NXT_CONF_MAP_INT32.  0, the default, means no
 * limit.
 */

static nxt_int_t
nxt_conf_vldt_requests(nxt_conf_validation_t *vldt, nxt_conf_value_t *value,
    void *data)
{
    double  num;

    num = nxt_conf_get_number(value);

    if (num >= 0 && num <= NXT_INT32_T_MAX) {
        return NXT_OK;
    }

    if (!vldt->restored) {
        if (num < 0) {
            return nxt_conf_vldt_error(vldt, "The \"requests\" number must "
                                       "be equal to or greater than 0.");
        }

        return nxt_conf_vldt_error(vldt, "The \"requests\" number must not "
                                   "exceed %d.", NXT_INT32_T_MAX);
    }

    if (num < 0 && num >= -(double) NXT_INT32_T_MAX - 1) {
        return nxt_conf_vldt_restored_range(vldt, "requests", 0,
                                            NXT_INT32_T_MAX,
                                            "it has the same effect as "
                                            "before");
    }

    return nxt_conf_vldt_restored_range(vldt, "requests", 0, NXT_INT32_T_MAX,
                                        "the application does not start");
}


static nxt_int_t
nxt_conf_vldt_threads(nxt_conf_validation_t *vldt, nxt_conf_value_t *value,
    void *data)
{
    int64_t  threads;

    threads = nxt_conf_get_number(value);

    if (threads < 1) {
        return nxt_conf_vldt_error(vldt, "The \"threads\" number must be "
                                   "equal to or greater than 1.");
    }

    if (threads > NXT_INT32_T_MAX) {
        return nxt_conf_vldt_error(vldt, "The \"threads\" number must "
                                   "not exceed %d.", NXT_INT32_T_MAX);
    }

    return NXT_OK;
}


static nxt_int_t
nxt_conf_vldt_thread_stack_size(nxt_conf_validation_t *vldt,
    nxt_conf_value_t *value, void *data)
{
    int64_t  size, min_size;

    size = nxt_conf_get_number(value);
    min_size = sysconf(_SC_THREAD_STACK_MIN);

    if (size < min_size) {
        return nxt_conf_vldt_error(vldt, "The \"thread_stack_size\" number "
                                   "must be equal to or greater than %d.",
                                   min_size);
    }

    if ((size % nxt_pagesize) != 0) {
        return nxt_conf_vldt_error(vldt, "The \"thread_stack_size\" number "
                             "must be a multiple of the system page size (%d).",
                             nxt_pagesize);
    }

    /* It is mapped with NXT_CONF_MAP_INT32. */

    if (size > NXT_INT32_T_MAX) {
        if (!vldt->restored) {
            return nxt_conf_vldt_error(vldt, "The \"thread_stack_size\" "
                                       "number must not exceed %d.",
                                       NXT_INT32_T_MAX);
        }

        return nxt_conf_vldt_restored_range(vldt, "thread_stack_size",
                                            min_size, NXT_INT32_T_MAX,
                                            "the application does not start");
    }

    return NXT_OK;
}


static nxt_int_t
nxt_conf_vldt_compressors(nxt_conf_validation_t *vldt, nxt_conf_value_t *value,
    void *data)
{
    if (nxt_conf_type(value) == NXT_CONF_ARRAY) {
        return nxt_conf_vldt_array_iterator(vldt, value,
                                            &nxt_conf_vldt_compression);
    }

    /* NXT_CONF_OBJECT */

    return nxt_conf_vldt_object(vldt, value, nxt_conf_vldt_compressor_members);
}


/*
 * A "compression" object needs "compressors".  Without it the router cannot
 * build compression and leaves it off, so earlier versions accepted such an
 * object and compressed nothing.  The control API now refuses it.  A stored
 * configuration with one is still loaded, with a warning: refusing it at
 * startup would leave unitd with no configuration.
 */

static nxt_int_t
nxt_conf_vldt_compression_object(nxt_conf_validation_t *vldt,
    nxt_conf_value_t *value, void *data)
{
    nxt_int_t             ret;
    nxt_str_t             pointer;
    nxt_conf_vldt_path_t  seg;

    static const nxt_str_t  compressors = nxt_string("compressors");

    if (nxt_conf_get_object_member(value, &compressors, NULL) == NULL) {
        seg.prev = vldt->path;
        seg.seg = compressors;
        vldt->path = &seg;

        if (!vldt->restored) {
            ret = nxt_conf_vldt_error(vldt, "Required parameter \"%V\" "
                                      "is missing.", &compressors);
            vldt->path = seg.prev;

            return ret;
        }

        pointer = vldt->pointer;
        nxt_conf_vldt_render_pointer(vldt);

        nxt_thread_log_error(NXT_LOG_WARN, "the restored configuration has "
                             "no \"%V\" at \"%V\".  The control API now "
                             "refuses it.  It is kept, and compression is "
                             "off.  Add \"%V\" to be able to update the "
                             "configuration.", &compressors, &vldt->pointer,
                             &compressors);

        vldt->pointer = pointer;
        vldt->path = seg.prev;
    }

    return nxt_conf_vldt_object(vldt, value, data);
}


static nxt_int_t
nxt_conf_vldt_compression(nxt_conf_validation_t *vldt, nxt_conf_value_t *value)
{
    if (nxt_conf_type(value) != NXT_CONF_OBJECT) {
        return nxt_conf_vldt_error(vldt,
                                   "The \"compressors\" array must contain "
                                   "only object values.");
    }

    return nxt_conf_vldt_object(vldt, value, nxt_conf_vldt_compressor_members);
}


static nxt_int_t
nxt_conf_vldt_compression_encoding(nxt_conf_validation_t *vldt,
    nxt_conf_value_t *value, void *data)
{
    nxt_str_t  token;

    nxt_conf_get_string(value, &token);

    if (nxt_http_comp_compressor_is_valid(&token)) {
        return NXT_OK;
    }

    return nxt_conf_vldt_error(vldt, "\"%V\" is not a supported compressor.",
                               &token);
}


static nxt_int_t
nxt_conf_vldt_routes(nxt_conf_validation_t *vldt, nxt_conf_value_t *value,
    void *data)
{
    if (nxt_conf_type(value) == NXT_CONF_ARRAY) {
        return nxt_conf_vldt_array_iterator(vldt, value,
                                            &nxt_conf_vldt_route);
    }

    /* NXT_CONF_OBJECT */

    return nxt_conf_vldt_object_iterator(vldt, value,
                                         &nxt_conf_vldt_routes_member);
}


static nxt_int_t
nxt_conf_vldt_routes_member(nxt_conf_validation_t *vldt, nxt_str_t *name,
    nxt_conf_value_t *value)
{
    nxt_int_t  ret;

    ret = nxt_conf_vldt_type(vldt, name, value, NXT_CONF_VLDT_ARRAY);

    if (ret != NXT_OK) {
        return ret;
    }

    return nxt_conf_vldt_array_iterator(vldt, value, &nxt_conf_vldt_route);
}


static nxt_int_t
nxt_conf_vldt_route(nxt_conf_validation_t *vldt, nxt_conf_value_t *value)
{
    if (nxt_conf_type(value) != NXT_CONF_OBJECT) {
        return nxt_conf_vldt_error(vldt, "The \"routes\" array must contain "
                                   "only object values.");
    }

    return nxt_conf_vldt_object(vldt, value, nxt_conf_vldt_route_members);
}


static nxt_int_t
nxt_conf_vldt_match_patterns(nxt_conf_validation_t *vldt,
    nxt_conf_value_t *value, void *data)
{
    nxt_int_t  ret;

    vldt->ctx = data;

    if (nxt_conf_type(value) == NXT_CONF_ARRAY) {
        ret = nxt_conf_vldt_array_iterator(vldt, value,
                                           &nxt_conf_vldt_match_pattern);

    } else {
        /* NXT_CONF_STRING */
        ret = nxt_conf_vldt_match_pattern(vldt, value);
    }

    vldt->ctx = NULL;

    return ret;
}


static nxt_int_t
nxt_conf_vldt_match_pattern(nxt_conf_validation_t *vldt,
    nxt_conf_value_t *value)
{
    nxt_str_t        pattern, original;
    nxt_int_t        ret;
    nxt_uint_t       i, first, last;
    const char       *error;
#if (NXT_HAVE_REGEX)
    nxt_regex_t      *re;
    nxt_regex_err_t  err;
#endif

    if (nxt_conf_type(value) != NXT_CONF_STRING) {
        return nxt_conf_vldt_error(vldt, "The \"match\" pattern for \"%s\" "
                                   "must be strings.", vldt->ctx);
    }

    nxt_conf_get_string(value, &pattern);

    if (pattern.length == 0) {
        return NXT_OK;
    }

    first = (pattern.start[0] == '!');

    if (first < pattern.length && pattern.start[first] == '~') {
#if (NXT_HAVE_REGEX)
        pattern.start += first + 1;
        pattern.length -= first + 1;

        re = nxt_regex_compile(vldt->pool, &pattern, &err);
        if (nxt_slow_path(re == NULL)) {
            if (err.offset < pattern.length) {
                return nxt_conf_vldt_error(vldt, "Invalid regular expression: "
                                           "%s at offset %d",
                                           err.msg, err.offset);
            }

            return nxt_conf_vldt_error(vldt, "Invalid regular expression: %s",
                                       err.msg);
        }

        return NXT_OK;
#else
        return nxt_conf_vldt_error(vldt, "Unit is built without support of "
                                   "regular expressions: \"--no-regex\" "
                                   "./configure option was set.");
#endif
    }

    last = pattern.length - 1;

    for (i = first; i < last; i++) {
        if (pattern.start[i] == '*' && pattern.start[i + 1] == '*') {
            return nxt_conf_vldt_error(vldt, "The \"match\" pattern must "
                                       "not contain double \"*\" markers.");
        }
    }

    /*
     * The router converts a Unicode host pattern to punycode at load,
     * see nxt_http_route_pattern_create(); this rejects what it cannot
     * convert, with the reason.  A regex host pattern is used as written.
     * The context is NULL for "types", which has no name set.
     *
     * Earlier versions accepted such a pattern.  If the restored
     * configuration holds one, refusing it would leave unitd with no
     * configuration.  So it is kept with a warning, and the router
     * compares it as written, as before.
     */
    if (vldt->ctx != NULL && nxt_strcmp(vldt->ctx, "host") == 0) {
        pattern.start += first;
        pattern.length -= first;

        original = pattern;

        ret = nxt_punycode_host(vldt->pool, &pattern, &error);

        if (ret == NXT_ERROR) {
            return NXT_ERROR;
        }

        if (ret == NXT_DECLINED) {
            if (!vldt->restored) {
                return nxt_conf_vldt_error(vldt, "The \"host\" pattern "
                                           "\"%V\" cannot be converted to "
                                           "punycode: %s.", &pattern, error);
            }

            nxt_thread_log_error(NXT_LOG_WARN, "the restored configuration "
                                 "has the \"host\" pattern \"%V\", which "
                                 "cannot be converted to punycode: %s.  The "
                                 "control API now refuses it.  It is kept, "
                                 "and it is compared as written.  Correct it "
                                 "to be able to update the configuration.",
                                 &pattern, error);

            return NXT_OK;
        }

        /*
         * A pattern with an uppercase non-ASCII letter or in NFD is
         * converted, but no browser sends that form.
         */
        if (nxt_punycode_host_suspect(&original)) {
            nxt_thread_log_error(NXT_LOG_WARN, "the \"host\" pattern \"%V\" "
                                 "is matched as \"%V\".  It seems to have an "
                                 "uppercase letter or a decomposed character, "
                                 "so it never matches the host name that a "
                                 "browser sends.  Write it in lowercase NFC.",
                                 &original, &pattern);
        }
    }

    return NXT_OK;
}


static nxt_int_t nxt_conf_vldt_match_encoded_patterns_sets(
    nxt_conf_validation_t *vldt, nxt_conf_value_t *value, void *data)
{
    if (nxt_conf_type(value) == NXT_CONF_ARRAY) {
        return nxt_conf_vldt_array_iterator(vldt, value,
                                     &nxt_conf_vldt_match_encoded_patterns_set);
    }

    /* NXT_CONF_OBJECT */

    return nxt_conf_vldt_match_encoded_patterns_set(vldt, value);
}


static nxt_int_t nxt_conf_vldt_match_encoded_patterns_set(
    nxt_conf_validation_t *vldt, nxt_conf_value_t *value)
{
    if (nxt_conf_type(value) != NXT_CONF_OBJECT) {
        return nxt_conf_vldt_error(vldt, "The \"match\" pattern for "
                                   "\"arguments\" must be an object.");
    }

    return nxt_conf_vldt_object_iterator(vldt, value,
                              &nxt_conf_vldt_match_encoded_patterns_set_member);
}


static nxt_int_t
nxt_conf_vldt_match_encoded_patterns_set_member(nxt_conf_validation_t *vldt,
    nxt_str_t *name, nxt_conf_value_t *value)
{
    u_char  *p, *end;

    if (nxt_slow_path(name->length == 0)) {
        return nxt_conf_vldt_error(vldt, "The \"match\" pattern objects must "
                                   "not contain empty member names.");
    }

    p = nxt_mp_nget(vldt->pool, name->length);
    if (nxt_slow_path(p == NULL)) {
        return NXT_ERROR;
    }

    end = nxt_decode_uri(p, name->start, name->length);
    if (nxt_slow_path(end == NULL)) {
        return nxt_conf_vldt_error(vldt, "The \"match\" pattern for "
                                   "\"arguments\" is encoded but is invalid.");
    }

    return nxt_conf_vldt_match_encoded_patterns(vldt, value,
                                                (void *) "arguments");
}


static nxt_int_t
nxt_conf_vldt_match_encoded_patterns(nxt_conf_validation_t *vldt,
    nxt_conf_value_t *value, void *data)
{
    nxt_int_t  ret;

    vldt->ctx = data;

    if (nxt_conf_type(value) == NXT_CONF_ARRAY) {
        ret = nxt_conf_vldt_array_iterator(vldt, value,
                                          &nxt_conf_vldt_match_encoded_pattern);

    } else {
        /* NXT_CONF_STRING */
        ret = nxt_conf_vldt_match_encoded_pattern(vldt, value);
    }

    vldt->ctx = NULL;

    return ret;
}


static nxt_int_t
nxt_conf_vldt_match_encoded_pattern(nxt_conf_validation_t *vldt,
    nxt_conf_value_t *value)
{
    u_char     *p, *end;
    nxt_int_t  ret;
    nxt_str_t  pattern;

    if (nxt_conf_type(value) != NXT_CONF_STRING) {
        return nxt_conf_vldt_error(vldt, "The \"match\" pattern for \"%s\" "
                                   "must be a string.", vldt->ctx);
    }

    ret = nxt_conf_vldt_match_pattern(vldt, value);
    if (nxt_slow_path(ret != NXT_OK)) {
        return ret;
    }

    nxt_conf_get_string(value, &pattern);

    p = nxt_mp_nget(vldt->pool, pattern.length);
    if (nxt_slow_path(p == NULL)) {
        return NXT_ERROR;
    }

    end = nxt_decode_uri(p, pattern.start, pattern.length);
    if (nxt_slow_path(end == NULL)) {
        return nxt_conf_vldt_error(vldt, "The \"match\" pattern for \"%s\" "
                                   "is encoded but is invalid.", vldt->ctx);
    }

    return NXT_OK;
}


static nxt_int_t
nxt_conf_vldt_match_addrs(nxt_conf_validation_t *vldt,
    nxt_conf_value_t *value, void *data)
{
    if (nxt_conf_type(value) == NXT_CONF_ARRAY) {
        return nxt_conf_vldt_array_iterator(vldt, value,
                                            &nxt_conf_vldt_match_addr);
    }

    return nxt_conf_vldt_match_addr(vldt, value);
}


static nxt_int_t
nxt_conf_vldt_match_addr(nxt_conf_validation_t *vldt,
    nxt_conf_value_t *value)
{
    nxt_str_t                      str;
    nxt_http_route_addr_pattern_t  pattern;

    switch (nxt_http_route_addr_pattern_parse(vldt->pool, &pattern, value)) {

    case NXT_OK:
        if (nxt_fast_path(!pattern.base.malformed)) {
            return NXT_OK;
        }

        /*
         * Earlier versions accepted such a pattern.  Refusing it in the
         * stored configuration would leave unitd with no configuration.
         * Refusing it in the control API stops a container that applies its
         * configuration at each start, and every update of a stored
         * configuration that has one.  So it is accepted with a warning.
         */

        nxt_conf_get_string(value, &str);

        nxt_thread_log_error(NXT_LOG_WARN, "the %sconfiguration has the "
                             "address pattern \"%V\", which is not a valid "
                             "IPv4 address with a prefix.  It is accepted, and "
                             "it matches the same addresses as before, not "
                             "the ones it seems to name.  Correct it.",
                             vldt->restored ? "restored " : "", &str);

        return NXT_OK;

    case NXT_ADDR_PATTERN_PORT_ERROR:
        return nxt_conf_vldt_error(vldt, "The \"address\" port an invalid "
                                         "port.");

    case NXT_ADDR_PATTERN_CV_TYPE_ERROR:
        return nxt_conf_vldt_error(vldt, "The \"match\" pattern for "
                                         "\"address\" must be a string.");

    case NXT_ADDR_PATTERN_LENGTH_ERROR:
        return nxt_conf_vldt_error(vldt, "The \"address\" is too short.");

    case NXT_ADDR_PATTERN_FORMAT_ERROR:
        return nxt_conf_vldt_error(vldt, "The \"address\" format is invalid.");

    case NXT_ADDR_PATTERN_RANGE_OVERLAP_ERROR:
        return nxt_conf_vldt_error(vldt, "The \"address\" range is "
                                         "overlapping.");

    case NXT_ADDR_PATTERN_CIDR_ERROR:
        return nxt_conf_vldt_error(vldt, "The \"address\" has an invalid CIDR "
                                         "prefix.");

    case NXT_ADDR_PATTERN_NO_IPv6_ERROR:
        return nxt_conf_vldt_error(vldt, "The \"address\" does not support "
                                         "IPv6 with your configuration.");

    case NXT_ADDR_PATTERN_NO_UNIX_ERROR:
        return nxt_conf_vldt_error(vldt, "The \"address\" does not support "
                                         "UNIX domain sockets with your "
                                         "configuration.");

    default:
        return nxt_conf_vldt_error(vldt, "The \"address\" has an unknown "
                                         "format.");
    }
}


static nxt_int_t
nxt_conf_vldt_match_scheme_pattern(nxt_conf_validation_t *vldt,
    nxt_conf_value_t *value, void *data)
{
    nxt_str_t  scheme;

    static const nxt_str_t  http = nxt_string("http");
    static const nxt_str_t  https = nxt_string("https");

    nxt_conf_get_string(value, &scheme);

    if (nxt_strcasestr_eq(&scheme, &http)
        || nxt_strcasestr_eq(&scheme, &https))
    {
        return NXT_OK;
    }

    return nxt_conf_vldt_error(vldt, "The \"scheme\" can either be "
                                     "\"http\" or \"https\".");
}


static nxt_int_t
nxt_conf_vldt_match_patterns_sets(nxt_conf_validation_t *vldt,
    nxt_conf_value_t *value, void *data)
{
    nxt_int_t  ret;

    vldt->ctx = data;

    if (nxt_conf_type(value) == NXT_CONF_ARRAY) {
        ret = nxt_conf_vldt_array_iterator(vldt, value,
                                           &nxt_conf_vldt_match_patterns_set);

    } else {
        /* NXT_CONF_OBJECT */
        ret = nxt_conf_vldt_match_patterns_set(vldt, value);
    }

    vldt->ctx = NULL;

    return ret;
}


static nxt_int_t
nxt_conf_vldt_match_patterns_set(nxt_conf_validation_t *vldt,
    nxt_conf_value_t *value)
{
    if (nxt_conf_type(value) != NXT_CONF_OBJECT) {
        return nxt_conf_vldt_error(vldt, "The \"match\" patterns for "
                                   "\"%s\" must be objects.", vldt->ctx);
    }

    return nxt_conf_vldt_object_iterator(vldt, value,
                                     &nxt_conf_vldt_match_patterns_set_member);
}


static nxt_int_t
nxt_conf_vldt_match_patterns_set_member(nxt_conf_validation_t *vldt,
    nxt_str_t *name, nxt_conf_value_t *value)
{
    if (name->length == 0) {
        return nxt_conf_vldt_error(vldt, "The \"match\" pattern objects must "
                                   "not contain empty member names.");
    }

    return nxt_conf_vldt_match_patterns(vldt, value, vldt->ctx);
}


#if (NXT_TLS)

#if (NXT_HAVE_TLS_MODULE)

static nxt_int_t
nxt_conf_vldt_tls(nxt_conf_validation_t *vldt, nxt_conf_value_t *value,
    void *data)
{
    nxt_thread_t  *thread;

    thread = nxt_thread();

    if (thread->runtime->tls == NULL) {
        /*
         * A stored configuration passes: the router refuses it and logs
         * why.  Its certificates were not read without a module, so their
         * names cannot be checked here.
         */
        if (vldt->restored) {
            return NXT_OK;
        }

        return nxt_conf_vldt_error(vldt, "The TLS module is not loaded, "
                                   "so \"tls\" cannot be used.");
    }

    return nxt_conf_vldt_object(vldt, value, data);
}

#endif


static nxt_int_t
nxt_conf_vldt_certificate(nxt_conf_validation_t *vldt, nxt_conf_value_t *value,
    void *data)
{
    if (nxt_conf_type(value) == NXT_CONF_ARRAY) {
        if (nxt_conf_array_elements_count(value) == 0) {
            return nxt_conf_vldt_error(vldt, "The \"certificate\" array "
                                       "must contain at least one element.");
        }

        return nxt_conf_vldt_array_iterator(vldt, value,
                                            &nxt_conf_vldt_certificate_element);
    }

    /* NXT_CONF_STRING */

    return nxt_conf_vldt_certificate_element(vldt, value);
}


static nxt_int_t
nxt_conf_vldt_certificate_element(nxt_conf_validation_t *vldt,
    nxt_conf_value_t *value)
{
    nxt_int_t         ret;
    nxt_str_t         name;
    nxt_conf_value_t  *cert;

    if (nxt_conf_type(value) != NXT_CONF_STRING) {
        return nxt_conf_vldt_error(vldt, "The \"certificate\" array must "
                                   "contain only string values.");
    }

    /*
     * The certificate name is sent to the main process NUL-terminated and
     * used there as a C-string file name in the certificates storage
     * directory; an embedded NUL would silently truncate it to a different
     * certificate.
     */
    ret = nxt_conf_vldt_c_string(vldt, value, (void *) "certificate");
    if (ret != NXT_OK) {
        return ret;
    }

    nxt_conf_get_string(value, &name);

    cert = nxt_cert_info_get(&name);

    if (cert == NULL) {
        return nxt_conf_vldt_error(vldt, "Certificate \"%V\" is not found.",
                                   &name);
    }

    return NXT_OK;
}


#if (NXT_HAVE_OPENSSL_CONF_CMD)

static nxt_int_t
nxt_conf_vldt_object_conf_commands(nxt_conf_validation_t *vldt,
    nxt_conf_value_t *value, void *data)
{
    uint32_t              index;
    nxt_int_t             ret;
    nxt_str_t             name;
    nxt_conf_value_t      *member;
    nxt_conf_vldt_path_t  seg;

    index = 0;

    for ( ;; ) {
        member = nxt_conf_next_object_member(value, &name, &index);

        if (member == NULL) {
            break;
        }

        /*
         * This iterates the object itself rather than going through
         * nxt_conf_vldt_object_iterator(), so the command name has to be
         * pushed here; without it the error below would point at
         * conf_commands rather than at the command that failed.
         */

        seg.prev = vldt->path;
        seg.seg = name;
        vldt->path = &seg;

        ret = nxt_conf_vldt_type(vldt, &name, member, NXT_CONF_VLDT_STRING);

        vldt->path = seg.prev;

        if (ret != NXT_OK) {
            return ret;
        }
    }

    return NXT_OK;
}

#endif

#endif


/*
 * RFC 9110 token characters, the only bytes allowed in a header field
 * name: "!" / "#" / "$" / "%" / "&" / "'" / "*" / "+" / "-" / "." /
 * "^" / "_" / "`" / "|" / "~" / DIGIT / ALPHA.
 */
static nxt_bool_t
nxt_conf_vldt_header_name_is_token(const nxt_str_t *name)
{
    u_char  c;
    size_t  i;

    for (i = 0; i < name->length; i++) {
        c = name->start[i];

        if ((c >= 'a' && c <= 'z')
            || (c >= 'A' && c <= 'Z')
            || (c >= '0' && c <= '9'))
        {
            continue;
        }

        switch (c) {
        case '!': case '#': case '$': case '%': case '&': case '\'':
        case '*': case '+': case '-': case '.': case '^': case '_':
        case '`': case '|': case '~':
            continue;
        }

        return 0;
    }

    return 1;
}


static nxt_int_t
nxt_conf_vldt_limit_req(nxt_conf_validation_t *vldt, nxt_conf_value_t *value,
    void *data)
{
    nxt_int_t                   ret;
    nxt_conf_vldt_limit_zone_t  zone;
#if (NXT_HAVE_LIMIT_REQ_MODULE)
    nxt_thread_t                *thread;
#endif

#if (NXT_HAVE_LIMIT_REQ_MODULE)
    /*
     * A stored configuration passes: the router does not limit its requests
     * and logs why.
     */
    thread = nxt_thread();

    if (nxt_slow_path(thread->runtime->limit_req_missing && !vldt->restored)) {
        return nxt_conf_vldt_error(vldt, "The limit_req module is not "
                                   "loaded, so \"limit_req\" cannot be "
                                   "used.");
    }
#endif

    ret = nxt_conf_vldt_object(vldt, value, nxt_conf_vldt_limit_req_members);
    if (ret != NXT_OK) {
        return ret;
    }

    if (nxt_conf_vldt_limit_req_get(value, &zone) == NXT_OK) {
        ret = nxt_conf_vldt_limit_req_each(vldt,
                                           nxt_conf_vldt_limit_req_shared,
                                           &zone);
        if (ret != NXT_OK) {
            return ret;
        }
    }

    /* The zones of the whole configuration are counted once. */

    if (!vldt->limit_req_counted) {
        vldt->limit_req_counted = 1;

        return nxt_conf_vldt_limit_req_total(vldt);
    }

    return NXT_OK;
}


/*
 * The range of a "limit_req" number.  The router clamps a value outside
 * it, so a restored configuration is kept with a warning, as the timers
 * are.
 */

static nxt_int_t
nxt_conf_vldt_limit_req_number(nxt_conf_validation_t *vldt,
    nxt_conf_value_t *value, const char *name, int64_t min, int64_t max)
{
    double  num;

    num = nxt_conf_get_number(value);

    if (num >= min && num <= max) {
        return NXT_OK;
    }

    if (!vldt->restored) {
        if (num < min) {
            return nxt_conf_vldt_error(vldt, "The \"%s\" number must be "
                                       "equal to or greater than %L.",
                                       name, min);
        }

        return nxt_conf_vldt_error(vldt, "The \"%s\" number must not "
                                   "exceed %L.", name, max);
    }

    return nxt_conf_vldt_restored_range(vldt, name, min, max,
                                        "the nearest bound is used");
}


static nxt_int_t
nxt_conf_vldt_limit_req_rate(nxt_conf_validation_t *vldt,
    nxt_conf_value_t *value, void *data)
{
    return nxt_conf_vldt_limit_req_number(vldt, value, "rate", 1,
                                          NXT_LIMIT_RATE_MAX);
}


static nxt_int_t
nxt_conf_vldt_limit_req_burst(nxt_conf_validation_t *vldt,
    nxt_conf_value_t *value, void *data)
{
    return nxt_conf_vldt_limit_req_number(vldt, value, "burst", 1,
                                          NXT_LIMIT_BURST_MAX);
}


static nxt_int_t
nxt_conf_vldt_limit_req_zone(nxt_conf_validation_t *vldt,
    nxt_conf_value_t *value, void *data)
{
    uint32_t   keys_max;
    nxt_str_t  zone, name;
    nxt_int_t  ret;

    nxt_conf_get_string(value, &zone);

    ret = nxt_http_limit_req_zone_parse(&zone, &name, &keys_max);

    if (ret == NXT_OK) {
        return NXT_OK;
    }

    if (ret == NXT_DECLINED) {
        return nxt_conf_vldt_error(vldt, "The \"zone\" size in \"%V\" must "
                                   "be an integer from 1 to %d.", &zone,
                                   NXT_LIMIT_KEYS_MAX);
    }

    return nxt_conf_vldt_error(vldt, "The \"zone\" value \"%V\" must be "
                               "\"name\" or \"name:keys\".", &zone);
}


/*
 * Only a text without a variable comes here.  It is one bucket for all the
 * requests; an empty one would switch the limit off.
 */

static nxt_int_t
nxt_conf_vldt_limit_req_key(nxt_conf_validation_t *vldt,
    nxt_conf_value_t *value, void *data)
{
    nxt_str_t  key;

    nxt_conf_get_string(value, &key);

    if (key.length != 0) {
        return NXT_OK;
    }

    return nxt_conf_vldt_error(vldt, "The \"key\" value must not be empty.");
}


static nxt_int_t
nxt_conf_vldt_limit_req_stage(nxt_conf_validation_t *vldt,
    nxt_conf_value_t *value, void *data)
{
    nxt_str_t  stage;

    nxt_conf_get_string(value, &stage);

    if (nxt_str_eq(&stage, "headers", 7) || nxt_str_eq(&stage, "body", 4)) {
        return NXT_OK;
    }

    return nxt_conf_vldt_error(vldt, "The \"stage\" value must be "
                               "\"headers\" or \"body\".");
}


/*
 * Calls the handler for every "limit_req" object of the routes: in the
 * action of each step, and in the "fallback" of an action, at any depth.
 * The values are looked at before their own validation: a member of a
 * wrong type is skipped here and refused there.
 */

static nxt_int_t
nxt_conf_vldt_limit_req_each(nxt_conf_validation_t *vldt,
    nxt_conf_vldt_limit_req_handler_t handler, void *data)
{
    uint32_t          index;
    nxt_str_t         name;
    nxt_int_t         ret;
    nxt_conf_value_t  *routes, *route;

    static const nxt_str_t  routes_path = nxt_string("/routes");

    routes = nxt_conf_get_path(vldt->conf, &routes_path);
    if (routes == NULL) {
        return NXT_OK;
    }

    if (nxt_conf_type(routes) == NXT_CONF_ARRAY) {
        return nxt_conf_vldt_limit_req_route(vldt, routes, handler, data);
    }

    if (nxt_conf_type(routes) != NXT_CONF_OBJECT) {
        return NXT_OK;
    }

    index = 0;

    for ( ;; ) {
        route = nxt_conf_next_object_member(routes, &name, &index);
        if (route == NULL) {
            return NXT_OK;
        }

        if (nxt_conf_type(route) != NXT_CONF_ARRAY) {
            continue;
        }

        ret = nxt_conf_vldt_limit_req_route(vldt, route, handler, data);
        if (ret != NXT_OK) {
            return ret;
        }
    }
}


static nxt_int_t
nxt_conf_vldt_limit_req_route(nxt_conf_validation_t *vldt,
    nxt_conf_value_t *route, nxt_conf_vldt_limit_req_handler_t handler,
    void *data)
{
    uint32_t          i, n;
    nxt_int_t         ret;
    nxt_conf_value_t  *step, *action, *limit;

    static const nxt_str_t  action_str = nxt_string("action");
    static const nxt_str_t  fallback_str = nxt_string("fallback");
    static const nxt_str_t  limit_req_str = nxt_string("limit_req");

    n = nxt_conf_array_elements_count(route);

    for (i = 0; i < n; i++) {
        step = nxt_conf_get_array_element(route, i);

        if (nxt_conf_type(step) != NXT_CONF_OBJECT) {
            continue;
        }

        action = nxt_conf_get_object_member(step, &action_str, NULL);

        while (action != NULL && nxt_conf_type(action) == NXT_CONF_OBJECT) {
            limit = nxt_conf_get_object_member(action, &limit_req_str, NULL);

            if (limit != NULL && nxt_conf_type(limit) == NXT_CONF_OBJECT) {
                ret = handler(vldt, limit, data);
                if (ret != NXT_OK) {
                    return ret;
                }
            }

            action = nxt_conf_get_object_member(action, &fallback_str, NULL);
        }
    }

    return NXT_OK;
}


/*
 * The zone and the parameters that belong to it.  NXT_DECLINED
 * when one of them has a wrong type or value: its own validation says so.
 */

static nxt_int_t
nxt_conf_vldt_limit_req_get(nxt_conf_value_t *limit,
    nxt_conf_vldt_limit_zone_t *zone)
{
    nxt_str_t         str;
    nxt_conf_value_t  *member;

    static const nxt_str_t  zone_str = nxt_string("zone");
    static const nxt_str_t  rate_str = nxt_string("rate");
    static const nxt_str_t  burst_str = nxt_string("burst");
    static const nxt_str_t  key_str = nxt_string("key");
    static const nxt_str_t  dry_run_str = nxt_string("dry_run");

    zone->value = limit;

    member = nxt_conf_get_object_member(limit, &zone_str, NULL);

    if (member == NULL || nxt_conf_type(member) != NXT_CONF_STRING) {
        return NXT_DECLINED;
    }

    nxt_conf_get_string(member, &str);

    if (nxt_http_limit_req_zone_parse(&str, &zone->name, &zone->keys_max)
        != NXT_OK)
    {
        return NXT_DECLINED;
    }

    member = nxt_conf_get_object_member(limit, &rate_str, NULL);

    if (member == NULL || nxt_conf_type(member) != NXT_CONF_INTEGER) {
        return NXT_DECLINED;
    }

    zone->rate = nxt_conf_get_number(member);

    member = nxt_conf_get_object_member(limit, &burst_str, NULL);

    if (member == NULL) {
        zone->burst = 1;

    } else if (nxt_conf_type(member) != NXT_CONF_INTEGER) {
        return NXT_DECLINED;

    } else {
        zone->burst = nxt_conf_get_number(member);
    }

    nxt_str_null(&zone->key);

    member = nxt_conf_get_object_member(limit, &key_str, NULL);

    if (member != NULL) {
        if (nxt_conf_type(member) != NXT_CONF_STRING) {
            return NXT_DECLINED;
        }

        nxt_conf_get_string(member, &zone->key);
    }

    zone->dry_run = 0;

    member = nxt_conf_get_object_member(limit, &dry_run_str, NULL);

    if (member != NULL) {
        if (nxt_conf_type(member) != NXT_CONF_BOOLEAN) {
            return NXT_DECLINED;
        }

        zone->dry_run = nxt_conf_get_boolean(member);
    }

    return NXT_OK;
}


/*
 * Every "limit_req" that names one zone must ask the same size, "key",
 * "rate", "burst" and "dry_run": the zone counts a request once, so it can
 * have one of each.  "data" is the zone of
 * the "limit_req" being validated.
 */

static nxt_int_t
nxt_conf_vldt_limit_req_shared(nxt_conf_validation_t *vldt,
    nxt_conf_value_t *limit, void *data)
{
    nxt_conf_vldt_limit_zone_t  *zone, other;

    zone = data;

    if (limit == zone->value
        || nxt_conf_vldt_limit_req_get(limit, &other) != NXT_OK
        || !nxt_strstr_eq(&zone->name, &other.name))
    {
        return NXT_OK;
    }

    if (zone->keys_max != other.keys_max || zone->rate != other.rate
        || zone->burst != other.burst || zone->dry_run != other.dry_run
        || !nxt_strstr_eq(&zone->key, &other.key))
    {
        return nxt_conf_vldt_error(vldt, "The \"limit_req\" zone \"%V\" is "
                                   "used with another size, \"key\", "
                                   "\"rate\", \"burst\" or \"dry_run\" "
                                   "elsewhere.", &zone->name);
    }

    return NXT_OK;
}


/*
 * The zones of the configuration, each once, into an array of
 * nxt_conf_vldt_limit_zone_t.  The ones with another size are refused by
 * nxt_conf_vldt_limit_req_shared().
 */

static nxt_int_t
nxt_conf_vldt_limit_req_count(nxt_conf_validation_t *vldt,
    nxt_conf_value_t *limit, void *data)
{
    nxt_uint_t                  i;
    nxt_array_t                 *zones;
    nxt_conf_vldt_limit_zone_t  zone, *z;

    zones = data;

    if (nxt_conf_vldt_limit_req_get(limit, &zone) != NXT_OK) {
        return NXT_OK;
    }

    z = zones->elts;

    for (i = 0; i < zones->nelts; i++) {
        if (nxt_strstr_eq(&z[i].name, &zone.name)) {
            return NXT_OK;
        }
    }

    z = nxt_array_add(zones);
    if (nxt_slow_path(z == NULL)) {
        return NXT_ERROR;
    }

    *z = zone;

    return NXT_OK;
}


/*
 * A zone takes its memory when the configuration is applied, so the zones
 * of one configuration are limited in number and in keys.
 */

static nxt_int_t
nxt_conf_vldt_limit_req_total(nxt_conf_validation_t *vldt)
{
    int64_t                     keys;
    nxt_int_t                   ret;
    nxt_uint_t                  i, n;
    nxt_array_t                 *zones;
    nxt_conf_vldt_limit_zone_t  *z;

    zones = nxt_array_create(vldt->pool, 4,
                             sizeof(nxt_conf_vldt_limit_zone_t));
    if (nxt_slow_path(zones == NULL)) {
        return NXT_ERROR;
    }

    ret = nxt_conf_vldt_limit_req_each(vldt, nxt_conf_vldt_limit_req_count,
                                       zones);
    if (ret != NXT_OK) {
        return ret;
    }

    n = zones->nelts;

    if (n > NXT_HTTP_LIMIT_REQ_ZONES_MAX) {
        return nxt_conf_vldt_error(vldt, "The configuration has %ui "
                                   "\"limit_req\" zones, more than %d.",
                                   n, NXT_HTTP_LIMIT_REQ_ZONES_MAX);
    }

    keys = 0;
    z = zones->elts;

    for (i = 0; i < n; i++) {
        keys += z[i].keys_max;
    }

    if (keys > NXT_HTTP_LIMIT_REQ_KEYS_TOTAL) {
        return nxt_conf_vldt_error(vldt, "The \"limit_req\" zones hold %L "
                                   "keys in total, more than %d.", keys,
                                   NXT_HTTP_LIMIT_REQ_KEYS_TOTAL);
    }

    return NXT_OK;
}


static nxt_int_t
nxt_conf_vldt_response_header(nxt_conf_validation_t *vldt, nxt_str_t *name,
    nxt_conf_value_t *value)
{
    u_char      c;
    size_t      i;
    nxt_int_t   ret;
    nxt_str_t   str, pointer;
    nxt_uint_t  type;

    static const nxt_str_t  content_length = nxt_string("Content-Length");
    static const nxt_str_t  transfer_encoding =
                                          nxt_string("Transfer-Encoding");

    if (name->length == 0) {
        return nxt_conf_vldt_error(vldt, "The response header name "
                                         "must not be empty.");
    }

    if (!nxt_conf_vldt_header_name_is_token(name)) {
        return nxt_conf_vldt_error(vldt, "The response header name \"%V\" "
                                         "contains characters that are not "
                                         "allowed in a header field name.",
                                         name);
    }

    /*
     * Header names are case-insensitive, so compare them that way.  The
     * message body length of a response is set by Unit itself, so the
     * fields that describe it can not be set here.
     *
     * Earlier versions accepted "content-length" in other letter cases and
     * any "Transfer-Encoding".  A stored configuration can have them.
     * Refusing it at startup would leave unitd with no configuration.  So
     * it is kept, with a warning, and nxt_http_set_headers_init() ignores
     * these names.
     */
    if (nxt_strcasestr_eq(name, &content_length)
        || nxt_strcasestr_eq(name, &transfer_encoding))
    {
        if (!vldt->restored) {
            return nxt_conf_vldt_error(vldt, "The \"%V\" response header "
                                             "value is not supported", name);
        }

        pointer = vldt->pointer;
        nxt_conf_vldt_render_pointer(vldt);

        nxt_thread_log_error(NXT_LOG_WARN, "the restored configuration has "
                             "the \"%V\" response header at \"%V\".  The "
                             "control API now refuses it.  It is kept, and "
                             "ignored.  Correct it to be able to update the "
                             "configuration.", name, &vldt->pointer);

        vldt->pointer = pointer;

        return NXT_OK;
    }

    type = nxt_conf_type(value);

    if (type == NXT_CONF_NULL) {
        return NXT_OK;
    }

    if (type == NXT_CONF_STRING) {
        nxt_conf_get_string(value, &str);

        if (nxt_is_tstr(&str)) {
            ret = nxt_conf_vldt_var(vldt, name, &str);
            if (ret != NXT_OK) {
                return ret;
            }
        }

        /*
         * Scan the raw configured value (template markup included, which is
         * plain printable ASCII) so a literal control character in a static
         * segment of a templated value is rejected at load time just like a
         * non-templated one, closing the response-splitting bypass.
         */
        for (i = 0; i < str.length; i++) {
            c = str.start[i];

            if ((c < 0x20 && c != '\t') || c == 0x7F) {
                return nxt_conf_vldt_error(vldt, "The \"%V\" response header "
                                           "value must not contain control "
                                           "characters.", name);
            }
        }

        return NXT_OK;
    }

    return nxt_conf_vldt_error(vldt, "The \"%V\" response header value "
                               "must either be a string or a null", name);
}


static nxt_int_t
nxt_conf_vldt_app_name(nxt_conf_validation_t *vldt, nxt_conf_value_t *value,
    void *data)
{
    nxt_str_t         name;
    nxt_conf_value_t  *apps, *app;

    static const nxt_str_t  apps_str = nxt_string("applications");

    nxt_conf_get_string(value, &name);

    apps = nxt_conf_get_object_member(vldt->conf, &apps_str, NULL);

    if (nxt_slow_path(apps == NULL)) {
        goto error;
    }

    app = nxt_conf_get_object_member(apps, &name, NULL);

    if (nxt_slow_path(app == NULL)) {
        goto error;
    }

    return NXT_OK;

error:

    return nxt_conf_vldt_error(vldt, "Listening socket is assigned for "
                                     "a non existing application \"%V\".",
                                     &name);
}


static nxt_int_t
nxt_conf_vldt_forwarded(nxt_conf_validation_t *vldt, nxt_conf_value_t *value,
    void *data)
{
    nxt_conf_value_t  *client_ip, *protocol;

    static const nxt_str_t  client_ip_str = nxt_string("client_ip");
    static const nxt_str_t  protocol_str = nxt_string("protocol");

    client_ip = nxt_conf_get_object_member(value, &client_ip_str, NULL);
    protocol = nxt_conf_get_object_member(value, &protocol_str, NULL);

    if (client_ip == NULL && protocol == NULL) {
        return nxt_conf_vldt_error(vldt, "The \"forwarded\" object must have "
                                   "either \"client_ip\" or \"protocol\" "
                                   "option set.");
    }

    return nxt_conf_vldt_object(vldt, value, nxt_conf_vldt_forwarded_members);
}


static nxt_int_t
nxt_conf_vldt_listen_backlog(nxt_conf_validation_t *vldt,
    nxt_conf_value_t *value, void *data)
{
    int64_t  backlog;

    backlog = nxt_conf_get_number(value);

    /*
     * POSIX allows this to be 0 and some systems use -1 to
     * indicate to use the OS's default value.
     */
    if (backlog < -1) {
        return nxt_conf_vldt_error(vldt, "The \"backlog\" number must be "
                                   "equal to or greater than -1.");
    }

    if (backlog > NXT_INT32_T_MAX) {
        return nxt_conf_vldt_error(vldt, "The \"backlog\" number must "
                                   "not exceed %d.", NXT_INT32_T_MAX);
    }

    return NXT_OK;
}


static nxt_int_t
nxt_conf_vldt_app_type(nxt_conf_validation_t *vldt, nxt_conf_value_t *value,
    nxt_app_lang_module_t **langp)
{
    nxt_int_t              ret;
    nxt_str_t              type;
    nxt_thread_t           *thread;
    nxt_conf_value_t       *type_value;
    nxt_app_lang_module_t  *lang;

    static const nxt_str_t  type_str = nxt_string("type");

    type_value = nxt_conf_get_object_member(value, &type_str, NULL);

    if (type_value == NULL) {
        return nxt_conf_vldt_error(vldt,
                           "Application must have the \"type\" property set.");
    }

    ret = nxt_conf_vldt_type(vldt, &type_str, type_value, NXT_CONF_VLDT_STRING);

    if (ret != NXT_OK) {
        return ret;
    }

    nxt_conf_get_string(type_value, &type);

    thread = nxt_thread();

    lang = nxt_app_lang_module(thread->runtime, &type);
    if (lang == NULL) {
        return nxt_conf_vldt_error(vldt,
                                   "The module to run \"%V\" is not found "
                                   "among the available application modules.",
                                   &type);
    }

    *langp = lang;

    return NXT_OK;
}


static nxt_int_t
nxt_conf_vldt_app(nxt_conf_validation_t *vldt, nxt_str_t *name,
    nxt_conf_value_t *value)
{
    nxt_int_t              ret;
    nxt_conf_vldt_path_t   seg;
    nxt_app_lang_module_t  *lang;

    static const nxt_str_t  type_str = nxt_string("type");

    static const struct {
        nxt_conf_vldt_handler_t  validator;
        nxt_conf_vldt_object_t   *members;

    } types[] = {
        { nxt_conf_vldt_object, nxt_conf_vldt_external_members },
        { nxt_conf_vldt_python, NULL },
        { nxt_conf_vldt_php,    NULL },
        { nxt_conf_vldt_object, nxt_conf_vldt_perl_members },
        { nxt_conf_vldt_object, nxt_conf_vldt_ruby_members },
        { nxt_conf_vldt_object, nxt_conf_vldt_java_members },
        { nxt_conf_vldt_object, nxt_conf_vldt_wasm_members },
        { nxt_conf_vldt_object, nxt_conf_vldt_wasm_wc_members },
    };

    lang = NULL;

    ret = nxt_conf_vldt_type(vldt, name, value, NXT_CONF_VLDT_OBJECT);

    if (ret != NXT_OK) {
        return ret;
    }

    /*
     * The three checks below all concern the "type" member, so they report
     * against it rather than against the application object that contains
     * it.  The nested validator that follows must run with the path back at
     * the application, so the segment is popped before it.
     */

    seg.prev = vldt->path;
    seg.seg = type_str;
    vldt->path = &seg;

    ret = nxt_conf_vldt_app_type(vldt, value, &lang);

    vldt->path = seg.prev;

    if (ret != NXT_OK) {
        return ret;
    }

    ret = types[lang->type].validator(vldt, value, types[lang->type].members);
    if (ret != NXT_OK) {
        return ret;
    }

#if (NXT_HAVE_ISOLATION_ROOTFS) && (NXT_HAVE_CLONE_NEWUSER) \
    && (NXT_HAVE_CLONE_NEWNS)
    return nxt_conf_vldt_isolation_mounts(vldt, value, lang);
#else
    return NXT_OK;
#endif
}


static nxt_int_t
nxt_conf_vldt_object(nxt_conf_validation_t *vldt, nxt_conf_value_t *value,
    void *data)
{
    uint32_t                index;
    nxt_int_t               ret;
    nxt_str_t               name, var;
    nxt_conf_value_t        *member;
    nxt_conf_vldt_object_t  *vals;
    nxt_conf_vldt_path_t    seg;

    vals = data;

    for ( ;; ) {
        if (vals->name.length == 0) {

            if (vals->u.members != NULL) {
                vals = vals->u.members;
                continue;
            }

            break;
        }

        if (vals->flags & NXT_CONF_VLDT_REQUIRED) {
            member = nxt_conf_get_object_member(value, &vals->name, NULL);

            if (member == NULL) {
                seg.prev = vldt->path;
                seg.seg = vals->name;
                vldt->path = &seg;

                ret = nxt_conf_vldt_error(vldt, "Required parameter \"%V\" "
                                          "is missing.", &vals->name);

                vldt->path = seg.prev;

                return ret;
            }
        }

        vals++;
    }

    index = 0;

    for ( ;; ) {
        member = nxt_conf_next_object_member(value, &name, &index);

        if (member == NULL) {
            return NXT_OK;
        }

        vals = data;

        for ( ;; ) {
            if (vals->name.length == 0) {

                if (vals->u.members != NULL) {
                    vals = vals->u.members;
                    continue;
                }

                return nxt_conf_vldt_unknown_member(vldt, &name, data);
            }

            if (!nxt_strstr_eq(&vals->name, &name)) {
                vals++;
                continue;
            }

            if (vals->flags & NXT_CONF_VLDT_TSTR
                && nxt_conf_type(member) == NXT_CONF_STRING)
            {
                nxt_conf_get_string(member, &var);

                if (nxt_is_tstr(&var)) {
                    seg.prev = vldt->path;
                    seg.seg = name;
                    vldt->path = &seg;

                    ret = nxt_conf_vldt_var(vldt, &name, &var);

                    vldt->path = seg.prev;

                    if (ret != NXT_OK) {
                        return ret;
                    }

                    break;
                }
            }

            seg.prev = vldt->path;
            seg.seg = name;
            vldt->path = &seg;

            ret = nxt_conf_vldt_type(vldt, &name, member, vals->type);
            if (ret != NXT_OK) {
                vldt->path = seg.prev;
                return ret;
            }

            if (vals->validator != NULL) {
                ret = vals->validator(vldt, member, vals->u.members);

                if (ret != NXT_OK) {
                    vldt->path = seg.prev;
                    return ret;
                }
            }

            vldt->path = seg.prev;
            break;
        }
    }
}


typedef struct {
    int64_t  start_timeout;
} nxt_conf_vldt_app_limits_conf_t;


static nxt_conf_map_t  nxt_conf_vldt_app_limits_conf_map[] = {
    {
        nxt_string("start_timeout"),
        NXT_CONF_MAP_INT64,
        offsetof(nxt_conf_vldt_app_limits_conf_t, start_timeout),
    },
};


/*
 * "start_timeout" reaches the router through NXT_CONF_MAP_MSEC
 * (nxt_router_app_limits_conf[], src/nxt_router.c:1733), which computes
 * (nxt_msec_t) seconds * 1000 and range-checks nothing.  Seconds above
 * NXT_INT32_T_MAX / 1000 therefore land past the sign bit of the 32-bit
 * millisecond clock, where nxt_msec_diff() (src/nxt_time.h:103) reads the
 * deadline as already past, so the bound fires at once instead of far in the
 * future; a negative value is an out-of-range conversion to an unsigned type
 * before it even gets that far.  Bound it here, exactly as "idle_timeout" is
 * bounded in nxt_conf_vldt_processes() below.
 */

static nxt_int_t
nxt_conf_vldt_app_limits(nxt_conf_validation_t *vldt, nxt_conf_value_t *value,
    void *data)
{
    nxt_int_t                        ret;
    nxt_conf_vldt_app_limits_conf_t  limits;

    static const nxt_str_t  start_timeout_str = nxt_string("start_timeout");

    ret = nxt_conf_vldt_object(vldt, value, data);
    if (ret != NXT_OK) {
        return ret;
    }

    limits.start_timeout = 0;

    ret = nxt_conf_map_object(vldt->pool, value,
                              nxt_conf_vldt_app_limits_conf_map,
                              nxt_nitems(nxt_conf_vldt_app_limits_conf_map),
                              &limits);
    if (ret != NXT_OK) {
        return ret;
    }

    if (limits.start_timeout < 0) {
        return nxt_conf_vldt_member_error(vldt, &start_timeout_str,
                                   "The \"start_timeout\" number must not "
                                   "be negative.");
    }

    if (limits.start_timeout > NXT_INT32_T_MAX / 1000) {
        return nxt_conf_vldt_member_error(vldt, &start_timeout_str,
                                   "The \"start_timeout\" number must not "
                                   "exceed %d.", NXT_INT32_T_MAX / 1000);
    }

    return nxt_conf_vldt_app_shm(vldt, value);
}


/*
 * "shm" is mapped to a size_t, but libunit takes it as a uint32_t: in
 * nxt_unit_init_t.shm_limit (src/nxt_unit.h), which is public, and in the
 * NXT_UNIT_INIT variable.  On 64-bit platforms, earlier versions cut a
 * larger number to its low 32 bits: 4294967296 gave the smallest limit, one
 * segment.
 *
 * The number is compared as a double: a conversion of a number out of range
 * to an integer type is undefined.  A negative number is refused too:
 * nxt_conf_map_object() converts it to ssize_t, so -1 is stored in the
 * size_t field as SIZE_MAX.
 *
 * A stored configuration with such a number is still loaded, with a
 * warning.  Else unitd would start with no configuration at all.
 * nxt_main_start_process_handler() gives such an application UINT32_MAX.
 */

static nxt_int_t
nxt_conf_vldt_app_shm(nxt_conf_validation_t *vldt, nxt_conf_value_t *value)
{
    double                num;
    nxt_conf_value_t      *shm;
    nxt_conf_vldt_path_t  seg;

    static const nxt_str_t  shm_str = nxt_string("shm");

    shm = nxt_conf_get_object_member(value, &shm_str, NULL);

    if (shm == NULL) {
        return NXT_OK;
    }

    num = nxt_conf_get_number(shm);

    if (num >= 0 && num <= (double) UINT32_MAX) {
        return NXT_OK;
    }

    if (!vldt->restored) {
        if (num < 0) {
            return nxt_conf_vldt_member_error(vldt, &shm_str,
                                              "The \"shm\" number must not "
                                              "be negative.");
        }

        return nxt_conf_vldt_member_error(vldt, &shm_str,
                                          "The \"shm\" number must not "
                                          "exceed %uD.", (uint32_t) UINT32_MAX);
    }

    seg.prev = vldt->path;
    seg.seg = shm_str;
    vldt->path = &seg;

    (void) nxt_conf_vldt_restored_range(vldt, "shm", 0, UINT32_MAX,
                                        "on a 64-bit platform the "
                                        "application gets a limit of "
                                        "4294967295 bytes");

    vldt->path = seg.prev;

    return NXT_OK;
}


typedef struct {
    int64_t  spare;
    int64_t  max;
    int64_t  idle_timeout;
} nxt_conf_vldt_processes_conf_t;


static nxt_conf_map_t  nxt_conf_vldt_processes_conf_map[] = {
    {
        nxt_string("spare"),
        NXT_CONF_MAP_INT64,
        offsetof(nxt_conf_vldt_processes_conf_t, spare),
    },

    {
        nxt_string("max"),
        NXT_CONF_MAP_INT64,
        offsetof(nxt_conf_vldt_processes_conf_t, max),
    },

    {
        nxt_string("idle_timeout"),
        NXT_CONF_MAP_INT64,
        offsetof(nxt_conf_vldt_processes_conf_t, idle_timeout),
    },
};


static nxt_int_t
nxt_conf_vldt_processes(nxt_conf_validation_t *vldt, nxt_conf_value_t *value,
    void *data)
{
    int64_t                         int_value;
    nxt_int_t                       ret;
    nxt_conf_vldt_processes_conf_t  proc;

    static const nxt_str_t  spare_str = nxt_string("spare");
    static const nxt_str_t  max_str = nxt_string("max");
    static const nxt_str_t  idle_timeout_str = nxt_string("idle_timeout");

    if (nxt_conf_type(value) == NXT_CONF_INTEGER) {
        int_value = nxt_conf_get_number(value);

        if (int_value < 1) {
            return nxt_conf_vldt_error(vldt, "The \"processes\" number must be "
                                       "equal to or greater than 1.");
        }

        if (int_value > NXT_INT32_T_MAX) {
            return nxt_conf_vldt_error(vldt, "The \"processes\" number must "
                                       "not exceed %d.", NXT_INT32_T_MAX);
        }

        return NXT_OK;
    }

    ret = nxt_conf_vldt_object(vldt, value, data);
    if (ret != NXT_OK) {
        return ret;
    }

    proc.spare = 0;
    proc.max = 1;
    proc.idle_timeout = 15;

    ret = nxt_conf_map_object(vldt->pool, value,
                              nxt_conf_vldt_processes_conf_map,
                              nxt_nitems(nxt_conf_vldt_processes_conf_map),
                              &proc);
    if (ret != NXT_OK) {
        return ret;
    }

    if (proc.spare < 0) {
        return nxt_conf_vldt_member_error(vldt, &spare_str,
                                   "The \"spare\" number must not be "
                                   "negative.");
    }

    if (proc.spare > NXT_INT32_T_MAX) {
        return nxt_conf_vldt_member_error(vldt, &spare_str,
                                   "The \"spare\" number must not "
                                   "exceed %d.", NXT_INT32_T_MAX);
    }

    if (proc.max < 1) {
        return nxt_conf_vldt_member_error(vldt, &max_str,
                                   "The \"max\" number must be equal "
                                   "to or greater than 1.");
    }

    if (proc.max > NXT_INT32_T_MAX) {
        return nxt_conf_vldt_member_error(vldt, &max_str,
                                   "The \"max\" number must not "
                                   "exceed %d.", NXT_INT32_T_MAX);
    }

    if (proc.max < proc.spare) {
        return nxt_conf_vldt_member_error(vldt, &spare_str,
                                   "The \"spare\" number must be "
                                   "less than or equal to \"max\".");
    }

    if (proc.idle_timeout < 0) {
        return nxt_conf_vldt_member_error(vldt, &idle_timeout_str,
                                   "The \"idle_timeout\" number must not "
                                   "be negative.");
    }

    if (proc.idle_timeout > NXT_INT32_T_MAX / 1000) {
        return nxt_conf_vldt_member_error(vldt, &idle_timeout_str,
                                   "The \"idle_timeout\" number must not "
                                   "exceed %d.", NXT_INT32_T_MAX / 1000);
    }

    return NXT_OK;
}


static nxt_int_t
nxt_conf_vldt_object_iterator(nxt_conf_validation_t *vldt,
    nxt_conf_value_t *value, void *data)
{
    uint32_t                index;
    nxt_int_t               ret;
    nxt_str_t               name;
    nxt_conf_value_t        *member;
    nxt_conf_vldt_path_t    seg;
    nxt_conf_vldt_member_t  validator;

    validator = (nxt_conf_vldt_member_t) data;
    index = 0;

    for ( ;; ) {
        member = nxt_conf_next_object_member(value, &name, &index);
        if (member == NULL) {
            return NXT_OK;
        }

        seg.prev = vldt->path;
        seg.seg = name;
        vldt->path = &seg;

        ret = validator(vldt, &name, member);

        vldt->path = seg.prev;

        if (ret != NXT_OK) {
            return ret;
        }
    }
}


static nxt_int_t
nxt_conf_vldt_array_iterator(nxt_conf_validation_t *vldt,
    nxt_conf_value_t *value, void *data)
{
    u_char                   *p;
    uint32_t                 index;
    nxt_int_t                ret;
    nxt_conf_value_t         *element;
    nxt_conf_vldt_path_t     seg;
    nxt_conf_vldt_element_t  validator;
    u_char                   buf[NXT_INT_T_LEN];

    validator = (nxt_conf_vldt_element_t) data;

    for (index = 0; /* void */ ; index++) {
        element = nxt_conf_get_array_element(value, index);

        if (element == NULL) {
            return NXT_OK;
        }

        p = nxt_sprintf(buf, buf + sizeof(buf), "%uD", index);

        seg.prev = vldt->path;
        seg.seg.start = buf;
        seg.seg.length = p - buf;
        vldt->path = &seg;

        ret = validator(vldt, element);

        vldt->path = seg.prev;

        if (ret != NXT_OK) {
            return ret;
        }
    }
}


static nxt_int_t
nxt_conf_vldt_environment(nxt_conf_validation_t *vldt, nxt_str_t *name,
    nxt_conf_value_t *value)
{
    nxt_str_t  str;

    if (name->length == 0) {
        return nxt_conf_vldt_error(vldt,
                                   "The environment name must not be empty.");
    }

    if (memchr(name->start, '\0', name->length) != NULL) {
        return nxt_conf_vldt_error(vldt, "The environment name must not "
                                   "contain null character.");
    }

    if (memchr(name->start, '=', name->length) != NULL) {
        return nxt_conf_vldt_error(vldt, "The environment name must not "
                                   "contain '=' character.");
    }

    if (nxt_conf_type(value) != NXT_CONF_STRING) {
        return nxt_conf_vldt_error(vldt, "The \"%V\" environment value must be "
                                   "a string.", name);
    }

    nxt_conf_get_string(value, &str);

    if (memchr(str.start, '\0', str.length) != NULL) {
        return nxt_conf_vldt_error(vldt, "The \"%V\" environment value must "
                                   "not contain null character.", name);
    }

    return NXT_OK;
}


/*
 * "execution_timeout" bounds one invocation of the component's "handle".
 * It reaches the module through NXT_CONF_MAP_MSEC (nxt_wasm_wc_app_conf[],
 * src/nxt_main_process.c), which computes (nxt_msec_t) seconds * 1000 and
 * range-checks nothing, so bound it here exactly as "start_timeout" is
 * bounded in nxt_conf_vldt_app_limits() above: a negative value is an
 * out-of-range conversion to an unsigned type, and seconds above
 * NXT_INT32_T_MAX / 1000 land past the sign bit of the 32-bit millisecond
 * value.  0 means unbounded.
 */

static nxt_int_t
nxt_conf_vldt_wasm_wc_timeout(nxt_conf_validation_t *vldt,
    nxt_conf_value_t *value, void *data)
{
    int64_t  timeout;

    timeout = nxt_conf_get_number(value);

    if (timeout < 0) {
        return nxt_conf_vldt_error(vldt, "The \"execution_timeout\" number "
                                   "must not be negative.");
    }

    if (timeout > NXT_INT32_T_MAX / 1000) {
        return nxt_conf_vldt_error(vldt, "The \"execution_timeout\" number "
                                   "must not exceed %d.",
                                   NXT_INT32_T_MAX / 1000);
    }

    return NXT_OK;
}


/*
 * Reject empty and embedded-NUL values for options that are later consumed
 * as NUL-terminated C strings (NXT_CONF_MAP_CSTRZ or a direct sink):
 * user/group -> getpwnam/getgrnam, working_directory -> chdir,
 * stdout/stderr -> open, executable -> execve, and the per-language app
 * targets home/script/webapp/unit_jars/module/component and the wasm
 * *_handler symbol names.  A length-tracked nxt_str_t with an embedded NUL
 * passes JSON validation but silently truncates at the sink, causing
 * privilege/target confusion or loading the wrong file/symbol.  The option
 * name is passed via the member's .u.string for the diagnostic.
 *
 * Besides application options, the helper also guards the access_log path,
 * the php.ini "file" path, and the TLS "certificate" and njs "js_module"
 * store names (custom validators call it directly).
 */
static nxt_int_t
nxt_conf_vldt_c_string(nxt_conf_validation_t *vldt, nxt_conf_value_t *value,
    void *data)
{
    nxt_str_t   str;
    const char  *option = data;

    nxt_conf_get_string(value, &str);

    if (str.length == 0) {
        return nxt_conf_vldt_error(vldt, "The \"%s\" value must not be empty.",
                                   option);
    }

    if (memchr(str.start, '\0', str.length) != NULL) {
        return nxt_conf_vldt_error(vldt, "The \"%s\" value must not contain "
                                   "null character.", option);
    }

    return NXT_OK;
}


/*
 * The "module" and "callable" of a Python application.  Earlier versions
 * accepted an empty string and a null character here.  A stored configuration
 * with one is still loaded, with a warning, as nxt_conf_vldt_size() does.
 */

static nxt_int_t
nxt_conf_vldt_python_name(nxt_conf_validation_t *vldt, nxt_conf_value_t *value,
    void *data)
{
    nxt_str_t   str, pointer;
    const char  *name;

    if (!vldt->restored) {
        return nxt_conf_vldt_c_string(vldt, value, data);
    }

    name = data;
    nxt_conf_get_string(value, &str);

    if (str.length != 0 && memchr(str.start, '\0', str.length) == NULL) {
        return NXT_OK;
    }

    pointer = vldt->pointer;
    nxt_conf_vldt_render_pointer(vldt);

    nxt_thread_log_error(NXT_LOG_WARN, "the restored configuration has a "
                         "\"%s\" value at \"%V\" that is empty or has a null "
                         "character.  The control API now refuses it.  It is "
                         "kept, and it works as before; correct it to be able "
                         "to update the configuration.", name, &vldt->pointer);

    vldt->pointer = pointer;

    return NXT_OK;
}


static nxt_int_t
nxt_conf_vldt_targets_exclusive(nxt_conf_validation_t *vldt,
    nxt_conf_value_t *value, void *data)
{
    return nxt_conf_vldt_error(vldt, "The \"%s\" option is mutually exclusive "
                               "with the \"targets\" object.", data);
}


static nxt_int_t
nxt_conf_vldt_targets(nxt_conf_validation_t *vldt, nxt_conf_value_t *value,
    void *data)
{
    nxt_int_t   ret;
    nxt_uint_t  n;

    n = nxt_conf_object_members_count(value);

    if (n > 254) {
        return nxt_conf_vldt_error(vldt, "The \"targets\" object must not "
                                   "contain more than 254 members.");
    }

    vldt->ctx = data;

    ret = nxt_conf_vldt_object_iterator(vldt, value, &nxt_conf_vldt_target);

    vldt->ctx = NULL;

    return ret;
}


static nxt_int_t
nxt_conf_vldt_target(nxt_conf_validation_t *vldt, nxt_str_t *name,
    nxt_conf_value_t *value)
{
    if (name->length == 0) {
        return nxt_conf_vldt_error(vldt,
                                   "The target name must not be empty.");
    }

    if (nxt_conf_type(value) != NXT_CONF_OBJECT) {
        return nxt_conf_vldt_error(vldt, "The \"%V\" target must be "
                                   "an object.", name);
    }

    return nxt_conf_vldt_object(vldt, value, vldt->ctx);
}


#if (NXT_HAVE_CGROUP)

static nxt_int_t
nxt_conf_vldt_cgroup_path(nxt_conf_validation_t *vldt, nxt_conf_value_t *value,
    void *data)
{
    char       path[NXT_MAX_PATH_LEN];
    nxt_str_t  cgpath;

    nxt_conf_get_string(value, &cgpath);
    if (cgpath.length >= NXT_MAX_PATH_LEN - strlen(NXT_CGROUP_ROOT) - 1) {
        return nxt_conf_vldt_error(vldt, "The cgroup path \"%V\" is too long.",
                                   &cgpath);
    }

    if (cgpath.length == 0
        || memchr(cgpath.start, '\0', cgpath.length) != NULL)
    {
        return nxt_conf_vldt_error(vldt,
                                   "The cgroup path \"%V\" is invalid.",
                                   &cgpath);
    }

    snprintf(path, sizeof(path), "/%.*s/", (int) cgpath.length, cgpath.start);

    if (strstr(path, "/../") != NULL) {
        return nxt_conf_vldt_error(vldt,
                                   "The cgroup path \"%V\" is invalid.",
                                   &cgpath);
    }

    return NXT_OK;
}

#endif


#if (NXT_HAVE_ISOLATION_ROOTFS)

/*
 * Return TRUE if the absolute, NUL-free path normalizes to "/" once "." and
 * ".." components are collapsed (".." is clamped at root, matching what the
 * kernel does at chroot/pivot_root time).  Such a path silently defeats rootfs
 * isolation -- chroot("/") is a no-op -- so the validators reject it.  Caller
 * ensures the path begins with '/' and contains no embedded NUL.
 */
static nxt_bool_t
nxt_rootfs_resolves_to_root(const u_char *path, size_t length)
{
    size_t  i, comp_len, depth;

    depth = 0;

    for (i = 1; i < length; ) {           /* skip the leading '/' */

        comp_len = 0;
        while (i < length && path[i] != '/') {
            comp_len++;
            i++;
        }

        if (comp_len == 2 && path[i - 2] == '.' && path[i - 1] == '.') {
            if (depth > 0) {
                depth--;
            }

        } else if (comp_len != 0
                   && !(comp_len == 1 && path[i - 1] == '.'))
        {
            depth++;
        }

        if (i < length) {
            i++;                         /* skip the separator */
        }
    }

    return depth == 0;
}


static nxt_int_t
nxt_conf_vldt_rootfs_path(nxt_conf_validation_t *vldt, nxt_conf_value_t *value,
    void *data)
{
    size_t     trimmed_len;
    nxt_str_t  rootfs;

    nxt_conf_get_string(value, &rootfs);

    /*
     * "//" resolves to "/" and is rejected like "/"; the NUL scan below
     * covers the full, untrimmed length.
     */
    trimmed_len = rootfs.length;

    while (trimmed_len > 1 && rootfs.start[trimmed_len - 1] == '/') {
        trimmed_len--;
    }

    if (trimmed_len <= 1
        || rootfs.start[0] != '/'
        || memchr(rootfs.start, '\0', rootfs.length) != NULL)
    {
        return nxt_conf_vldt_error(vldt,
                                   "The \"rootfs\" path \"%V\" is invalid; "
                                   "an absolute path other than \"/\" "
                                   "is required.",
                                   &rootfs);
    }

    if (nxt_rootfs_resolves_to_root(rootfs.start, trimmed_len)) {
        return nxt_conf_vldt_error(vldt,
                                   "The \"rootfs\" path \"%V\" is invalid; "
                                   "it resolves to \"/\".",
                                   &rootfs);
    }

    return NXT_OK;
}

#endif


static nxt_int_t
nxt_conf_vldt_clone_namespaces(nxt_conf_validation_t *vldt,
    nxt_conf_value_t *value, void *data)
{
    return nxt_conf_vldt_object(vldt, value, data);
}


static nxt_int_t
nxt_conf_vldt_isolation(nxt_conf_validation_t *vldt, nxt_conf_value_t *value,
    void *data)
{
    return nxt_conf_vldt_object(vldt, value, data);
}


#if (NXT_HAVE_ISOLATION_ROOTFS) && (NXT_HAVE_CLONE_NEWUSER) \
    && (NXT_HAVE_CLONE_NEWNS)

static nxt_bool_t
nxt_conf_vldt_boolean_member(nxt_conf_value_t *object, const nxt_str_t *name,
    nxt_bool_t dflt)
{
    nxt_conf_value_t  *member;

    if (object == NULL) {
        return dflt;
    }

    member = nxt_conf_get_object_member(object, name, NULL);

    if (member == NULL || nxt_conf_type(member) != NXT_CONF_BOOLEAN) {
        return dflt;
    }

    return nxt_conf_get_boolean(member);
}


/*
 * A rootfs with "namespaces": {"credential": true} needs "mount": true, too,
 * when it has an automount.
 *
 * Without it the prototype still gets a mount namespace for its mounts, see
 * nxt_isolation_set_mounts(), but the root is changed with chroot() only.  An
 * application that runs as root has all capabilities in its user namespace,
 * CAP_SYS_CHROOT too, and can leave that root.  With "mount": true the root
 * is changed with pivot_root(), and the old root is unmounted.
 *
 * The procfs also needs "pid": true: mount() checks CAP_SYS_ADMIN in the user
 * namespace that owns the PID namespace, and only a new PID namespace belongs
 * to the new user namespace.  This function names "pid" only in its error: with
 * "mount": true, a procfs automount and no "pid" the application fails to
 * start, and the log says so.
 *
 * A configuration without automounts was always accepted and stays valid, so
 * that an update does not stop an application.  Its root is changed with
 * chroot() only, so an application that runs as root can leave it.
 * "language_deps" counts when the module declares language dependency mounts.
 * Whether the host paths exist is not checked here: the controller runs as
 * the unitd user, while the prototype mounts as root.
 */
static nxt_int_t
nxt_conf_vldt_isolation_mounts(nxt_conf_validation_t *vldt,
    nxt_conf_value_t *value, nxt_app_lang_module_t *lang)
{
    u_char            *p, *q;
    u_char            names_buf[64], disable_buf[96];
    nxt_str_t         names, disable;
    nxt_bool_t        need_pid;
    nxt_uint_t        i, n;
    nxt_conf_value_t  *isolation, *namespaces, *automount;
    const nxt_str_t   *enabled[3];

    static const nxt_str_t  isolation_str = nxt_string("isolation");
    static const nxt_str_t  namespaces_str = nxt_string("namespaces");
    static const nxt_str_t  automount_str = nxt_string("automount");
    static const nxt_str_t  rootfs_str = nxt_string("rootfs");
    static const nxt_str_t  credential_str = nxt_string("credential");
    static const nxt_str_t  mount_str = nxt_string("mount");
    static const nxt_str_t  pid_str = nxt_string("pid");
    static const nxt_str_t  tmpfs_str = nxt_string("tmpfs");
    static const nxt_str_t  procfs_str = nxt_string("procfs");
    static const nxt_str_t  langdeps_str = nxt_string("language_deps");

    isolation = nxt_conf_get_object_member(value, &isolation_str,
                                           NULL);
    if (isolation == NULL
        || nxt_conf_type(isolation) != NXT_CONF_OBJECT
        || nxt_conf_get_object_member(isolation, &rootfs_str,
                                      NULL) == NULL)
    {
        return NXT_OK;
    }

    namespaces = nxt_conf_get_object_member(isolation,
                                            &namespaces_str,
                                            NULL);
    if (namespaces == NULL || nxt_conf_type(namespaces) != NXT_CONF_OBJECT) {
        return NXT_OK;
    }

    if (!nxt_conf_vldt_boolean_member(namespaces, &credential_str, 0)
        || nxt_conf_vldt_boolean_member(namespaces, &mount_str, 0))
    {
        return NXT_OK;
    }

    automount = nxt_conf_get_object_member(isolation,
                                           &automount_str, NULL);
    if (automount != NULL && nxt_conf_type(automount) != NXT_CONF_OBJECT) {
        automount = NULL;
    }

    /*
     * Collect every automount that would be attempted, so that one error
     * names them all and the operator can turn them off in a single edit.
     */

    n = 0;
    need_pid = 0;

    if (nxt_conf_vldt_boolean_member(automount, &procfs_str, 1)) {
        enabled[n++] = &procfs_str;
        need_pid = !nxt_conf_vldt_boolean_member(namespaces, &pid_str, 0);
    }

    if (nxt_conf_vldt_boolean_member(automount, &tmpfs_str, 1)) {
        enabled[n++] = &tmpfs_str;
    }

    if (nxt_conf_vldt_boolean_member(automount, &langdeps_str, 1)
        && lang->mounts != NULL && lang->mounts->nelts > 0)
    {
        enabled[n++] = &langdeps_str;
    }

    if (n == 0) {
        return NXT_OK;
    }

    p = names_buf;
    q = disable_buf;

    for (i = 0; i < n; i++) {
        p = nxt_sprintf(p, names_buf + sizeof(names_buf), "%s\"%V\"",
                        (i == 0) ? (u_char *) "" :
                        (i + 1 == n) ? (u_char *) " and " : (u_char *) ", ",
                        enabled[i]);

        q = nxt_sprintf(q, disable_buf + sizeof(disable_buf),
                        "%s\"%V\": false",
                        (i == 0) ? (u_char *) "" : (u_char *) ", ",
                        enabled[i]);
    }

    names.start = names_buf;
    names.length = p - names_buf;

    disable.start = disable_buf;
    disable.length = q - disable_buf;

    return nxt_conf_vldt_error(vldt,
                               "The \"isolation\" object sets \"rootfs\" with "
                               "\"namespaces\": {\"credential\": true} but "
                               "without \"namespaces\": {\"mount\": true}; "
                               "this is not allowed with the %V %s.  Set "
                               "\"namespaces\": {\"mount\": true%s}, "
                               "drop \"namespaces\": {\"credential\": true}, "
                               "or set \"automount\": {%V}.",
                               &names,
                               (n == 1) ? (u_char *) "automount"
                                        : (u_char *) "automounts",
                               need_pid ? (u_char *) ", \"pid\": true"
                                        : (u_char *) "",
                               &disable);
}

#endif


#if (NXT_HAVE_CLONE_NEWUSER)

/*
 * The kernel reads each number of uid_map and gid_map as 32-bit unsigned, and
 * nxt_clone_credential_map_set() has space for 10 digits.
 */
static nxt_int_t
nxt_conf_vldt_clone_id(nxt_conf_validation_t *vldt, nxt_conf_value_t *value,
    void *data)
{
    double      num;
    const char  *option = data;

    num = nxt_conf_get_number(value);

    if (num >= 0 && num <= 4294967295.0) {
        return NXT_OK;
    }

    if (!vldt->restored) {
        return nxt_conf_vldt_error(vldt, "The \"%s\" number must be between 0 "
                                   "and 4294967295.", option);
    }

    return nxt_conf_vldt_restored_range(vldt, option, 0, 4294967295,
                                        "it works as before");
}


static nxt_int_t
nxt_conf_vldt_clone_uidmap(nxt_conf_validation_t *vldt, nxt_conf_value_t *value)
{
    nxt_int_t  ret;

    if (nxt_conf_type(value) != NXT_CONF_OBJECT) {
        return nxt_conf_vldt_error(vldt, "The \"uidmap\" array "
                                   "must contain only object values.");
    }

    ret = nxt_conf_vldt_object(vldt, value,
                               (void *) nxt_conf_vldt_app_procmap_members);
    if (nxt_slow_path(ret != NXT_OK)) {
        return ret;
    }

    return NXT_OK;
}


static nxt_int_t
nxt_conf_vldt_clone_gidmap(nxt_conf_validation_t *vldt, nxt_conf_value_t *value)
{
    nxt_int_t ret;

    if (nxt_conf_type(value) != NXT_CONF_OBJECT) {
        return nxt_conf_vldt_error(vldt, "The \"gidmap\" array "
                                   "must contain only object values.");
    }

    ret = nxt_conf_vldt_object(vldt, value,
                               (void *) nxt_conf_vldt_app_procmap_members);
    if (nxt_slow_path(ret != NXT_OK)) {
        return ret;
    }

    return NXT_OK;
}

#endif


static nxt_int_t
nxt_conf_vldt_argument(nxt_conf_validation_t *vldt, nxt_conf_value_t *value)
{
    nxt_str_t  str, *name;

    /* The array: "arguments", or "filesystem" of a wasm application. */
    name = &vldt->path->prev->seg;

    if (nxt_conf_type(value) != NXT_CONF_STRING) {
        return nxt_conf_vldt_error(vldt, "The \"%V\" array "
                                   "must contain only string values.", name);
    }

    nxt_conf_get_string(value, &str);

    if (memchr(str.start, '\0', str.length) != NULL) {
        return nxt_conf_vldt_error(vldt, "The \"%V\" array must not "
                                   "contain strings with null character.",
                                   name);
    }

    return NXT_OK;
}


/* A stored entry is only deprecated: 1.38 is to refuse it like a new one. */

static nxt_int_t
nxt_conf_vldt_wasm_dir(nxt_conf_validation_t *vldt, nxt_conf_value_t *value)
{
    nxt_int_t  ret;

    ret = nxt_conf_vldt_argument(vldt, value);

    if (ret != NXT_DECLINED || !vldt->restored) {
        return ret;
    }

    nxt_thread_log_error(NXT_LOG_WARN, "the restored configuration has a "
                         "deprecated value at \"%V\": %V  Correct it: unitd "
                         "1.38 will not load this configuration.",
                         &vldt->pointer, &vldt->error);

    return NXT_OK;
}


static nxt_int_t
nxt_conf_vldt_php(nxt_conf_validation_t *vldt, nxt_conf_value_t *value,
    void *data)
{
    nxt_conf_value_t  *targets;

    static const nxt_str_t  targets_str = nxt_string("targets");

    targets = nxt_conf_get_object_member(value, &targets_str, NULL);

    if (targets != NULL) {
        return nxt_conf_vldt_object(vldt, value, nxt_conf_vldt_php_members);
    }

    return nxt_conf_vldt_object(vldt, value,
                                nxt_conf_vldt_php_notargets_members);
}


static nxt_int_t
nxt_conf_vldt_php_option(nxt_conf_validation_t *vldt, nxt_str_t *name,
    nxt_conf_value_t *value)
{
    if (name->length == 0) {
        return nxt_conf_vldt_error(vldt,
                                   "The PHP option name must not be empty.");
    }

    if (nxt_conf_type(value) != NXT_CONF_STRING) {
        return nxt_conf_vldt_error(vldt, "The \"%V\" PHP option must be "
                                   "a string.", name);
    }

    return NXT_OK;
}


static nxt_int_t
nxt_conf_vldt_java_classpath(nxt_conf_validation_t *vldt,
    nxt_conf_value_t *value)
{
    nxt_str_t  str;

    if (nxt_conf_type(value) != NXT_CONF_STRING) {
        return nxt_conf_vldt_error(vldt, "The \"classpath\" array "
                                   "must contain only string values.");
    }

    nxt_conf_get_string(value, &str);

    if (memchr(str.start, '\0', str.length) != NULL) {
        return nxt_conf_vldt_error(vldt, "The \"classpath\" array must not "
                                   "contain strings with null character.");
    }

    return NXT_OK;
}


static nxt_int_t
nxt_conf_vldt_java_option(nxt_conf_validation_t *vldt, nxt_conf_value_t *value)
{
    nxt_str_t  str;

    if (nxt_conf_type(value) != NXT_CONF_STRING) {
        return nxt_conf_vldt_error(vldt, "The \"options\" array "
                                   "must contain only string values.");
    }

    nxt_conf_get_string(value, &str);

    if (memchr(str.start, '\0', str.length) != NULL) {
        return nxt_conf_vldt_error(vldt, "The \"options\" array must not "
                                   "contain strings with null character.");
    }

    return NXT_OK;
}


static nxt_int_t
nxt_conf_vldt_upstream(nxt_conf_validation_t *vldt, nxt_str_t *name,
    nxt_conf_value_t *value)
{
    nxt_int_t             ret;
    nxt_conf_value_t      *conf;
    nxt_conf_vldt_path_t  seg;

    static const nxt_str_t  servers = nxt_string("servers");

    ret = nxt_conf_vldt_type(vldt, name, value, NXT_CONF_VLDT_OBJECT);

    if (ret != NXT_OK) {
        return ret;
    }

    ret = nxt_conf_vldt_object(vldt, value, nxt_conf_vldt_upstream_members);

    if (ret != NXT_OK) {
        return ret;
    }

    conf = nxt_conf_get_object_member(value, &servers, NULL);
    if (conf == NULL) {
        /* Same convention as the NXT_CONF_VLDT_REQUIRED check: a missing
         * member is reported against the member, not its container. */

        seg.prev = vldt->path;
        seg.seg = servers;
        vldt->path = &seg;

        ret = nxt_conf_vldt_error(vldt, "The \"%V\" upstream must contain "
                                  "\"servers\" object value.", name);

        vldt->path = seg.prev;

        return ret;
    }

    return NXT_OK;
}


static nxt_int_t
nxt_conf_vldt_server(nxt_conf_validation_t *vldt, nxt_str_t *name,
    nxt_conf_value_t *value)
{
    nxt_int_t       ret;
    nxt_str_t       str;
    nxt_sockaddr_t  *sa;

    ret = nxt_conf_vldt_type(vldt, name, value, NXT_CONF_VLDT_OBJECT);
    if (ret != NXT_OK) {
        return ret;
    }

    if (nxt_slow_path(nxt_str_dup(vldt->pool, &str, name) == NULL)) {
        return NXT_ERROR;
    }

    sa = nxt_sockaddr_parse(vldt->pool, &str);
    if (sa == NULL) {
        return nxt_conf_vldt_error(vldt, "The \"%V\" is not valid "
                                   "server address.", name);
    }

    return nxt_conf_vldt_object(vldt, value,
                                nxt_conf_vldt_upstream_server_members);
}


static nxt_int_t
nxt_conf_vldt_server_weight(nxt_conf_validation_t *vldt,
    nxt_conf_value_t *value, void *data)
{
    double  num_value;

    num_value = nxt_conf_get_number(value);

    if (num_value < 0) {
        return nxt_conf_vldt_error(vldt, "The \"weight\" number must be "
                                   "positive.");
    }

    if (num_value > 1000000) {
        return nxt_conf_vldt_error(vldt, "The \"weight\" number must "
                                   "not exceed 1,000,000");
    }

    return NXT_OK;
}


#if (NXT_HAVE_NJS)

static nxt_int_t
nxt_conf_vldt_js_module(nxt_conf_validation_t *vldt, nxt_conf_value_t *value,
    void *data)
{
    if (nxt_conf_type(value) == NXT_CONF_ARRAY) {
        return nxt_conf_vldt_array_iterator(vldt, value,
                                            &nxt_conf_vldt_js_module_element);
    }

    /* NXT_CONF_STRING */

    return nxt_conf_vldt_js_module_element(vldt, value);
}


static nxt_int_t
nxt_conf_vldt_js_module_element(nxt_conf_validation_t *vldt,
    nxt_conf_value_t *value)
{
    nxt_int_t         ret;
    nxt_str_t         name;
    nxt_conf_value_t  *module;

    if (nxt_conf_type(value) != NXT_CONF_STRING) {
        return nxt_conf_vldt_error(vldt, "The \"js_module\" array must "
                                   "contain only string values.");
    }

    /*
     * The module name is sent to the main process NUL-terminated and used
     * there as a C-string file name in the scripts storage directory; an
     * embedded NUL would silently truncate it to a different module.
     */
    ret = nxt_conf_vldt_c_string(vldt, value, (void *) "js_module");
    if (ret != NXT_OK) {
        return ret;
    }

    nxt_conf_get_string(value, &name);

    module = nxt_script_info_get(&name);
    if (module == NULL) {
        return nxt_conf_vldt_error(vldt, "JS module \"%V\" is not found.",
                                   &name);
    }

    return NXT_OK;
}

#endif


typedef struct {
    nxt_str_t  path;
    nxt_str_t  format;
} nxt_conf_vldt_access_log_conf_t;


static nxt_conf_map_t  nxt_conf_vldt_access_log_map[] = {
    {
        nxt_string("path"),
        NXT_CONF_MAP_STR,
        offsetof(nxt_conf_vldt_access_log_conf_t, path),
    },

    {
        nxt_string("format"),
        NXT_CONF_MAP_STR,
        offsetof(nxt_conf_vldt_access_log_conf_t, format),
    },
};


static nxt_int_t
nxt_conf_vldt_access_log(nxt_conf_validation_t *vldt, nxt_conf_value_t *value,
    void *data)
{
    nxt_int_t                        ret;
    nxt_conf_vldt_path_t             seg;
    nxt_conf_vldt_access_log_conf_t  conf;

    static const nxt_str_t  format_str = nxt_string("format");
    static const nxt_str_t  path_str = nxt_string("path");

    if (nxt_conf_type(value) == NXT_CONF_STRING) {
        return nxt_conf_vldt_c_string(vldt, value, (void *) "access_log");
    }

    ret = nxt_conf_vldt_object(vldt, value, nxt_conf_vldt_access_log_members);
    if (ret != NXT_OK) {
        return ret;
    }

    nxt_memzero(&conf, sizeof(nxt_conf_vldt_access_log_conf_t));

    ret = nxt_conf_map_object(vldt->pool, value,
                              nxt_conf_vldt_access_log_map,
                              nxt_nitems(nxt_conf_vldt_access_log_map),
                              &conf);
    if (ret != NXT_OK) {
        return ret;
    }

    if (conf.path.length == 0) {
        return nxt_conf_vldt_member_error(vldt, &path_str,
                                   "The \"path\" string must not be empty.");
    }

    /* The log path is opened as a NUL-terminated C string. */

    if (memchr(conf.path.start, '\0', conf.path.length) != NULL) {
        return nxt_conf_vldt_member_error(vldt, &path_str,
                                   "The \"path\" value must not "
                                   "contain null character.");
    }

    if (nxt_is_tstr(&conf.format)) {
        seg.prev = vldt->path;
        seg.seg = format_str;
        vldt->path = &seg;

        ret = nxt_conf_vldt_var(vldt, &format_str, &conf.format);

        vldt->path = seg.prev;

        return ret;
    }

    return NXT_OK;
}


static nxt_int_t
nxt_conf_vldt_access_log_format(nxt_conf_validation_t *vldt,
    nxt_conf_value_t *value, void *data)
{
    static const nxt_str_t  format = nxt_string("format");

    if (nxt_conf_type(value) == NXT_CONF_OBJECT) {
        return nxt_conf_vldt_object_iterator(vldt, value,
                                         nxt_conf_vldt_access_log_format_field);
    }

    /* NXT_CONF_STRING */

    return nxt_conf_vldt_access_log_format_field(vldt, &format, value);
}


static nxt_int_t
nxt_conf_vldt_access_log_format_field(nxt_conf_validation_t *vldt,
    const nxt_str_t *name, nxt_conf_value_t *value)
{
    nxt_str_t  str;

    if (name->length == 0) {
        return nxt_conf_vldt_error(vldt, "In the access log format, the name "
                                         "must not be empty.");
    }

    if (nxt_conf_type(value) != NXT_CONF_STRING) {
        return nxt_conf_vldt_error(vldt, "In the access log format, the value "
                                         "must be a string.");
    }

    nxt_conf_get_string(value, &str);

    if (nxt_is_tstr(&str)) {
        return nxt_conf_vldt_var(vldt, name, &str);
    }

    return NXT_OK;
}
