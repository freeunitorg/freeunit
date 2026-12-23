
/*
 * Copyright (C) FreeUnit Community
 */

/*
 * A TLS backend on rustls, through the C API of rustls-ffi.  It is built
 * only as a TLS module ("./configure rustls").  This is a prototype: see
 * "What this backend does not do" below.
 *
 * What this backend does not do, compared with nxt_openssl.c:
 *
 *   - "conf_commands" and "ciphers": rustls has no such settings.  A
 *     listener that sets them is refused, so that a configuration never
 *     silently loses a restriction.
 *   - session tickets: not issued; "tickets" is accepted and ignored.
 *     The session cache of "session" works, in nxt_rustls_session_get().
 *   - client certificates ("ca_certificate"): refused.
 *   - TLS 1.0 and 1.1: rustls has only TLS 1.2 and 1.3.
 *   - the certificate details for /certificates come from the small DER
 *     reader below: subject and issuer common name, alt names, validity.
 */

#include <nxt_main.h>
#include <nxt_conf.h>

#define DEFINE_AWS_LC_RS  1
#include <rustls.h>


/*
 * The session cache of "session": "cache_size" entries, the oldest is
 * replaced first, each lives "timeout" seconds.  The router threads share
 * it, so it has a lock.
 */
typedef struct {
    u_char            key[32];
    size_t            key_len;
    u_char            *value;
    size_t            value_len;
    time_t            expires;
} nxt_rustls_session_t;


typedef struct {
    pthread_mutex_t        lock;
    nxt_uint_t             size;
    nxt_uint_t             next;
    time_t                 timeout;
    nxt_rustls_session_t   sessions[];
} nxt_rustls_cache_t;


typedef struct {
    const struct rustls_certified_key  *key;
    const struct rustls_server_config  *config;  /* In the last bundle. */
    nxt_rustls_cache_t                 *cache;   /* In the last bundle. */

    /* The DNS names of the server certificate, for SNI. */
    nxt_uint_t                         nnames;
    nxt_str_t                          *names;
} nxt_rustls_bundle_t;


typedef struct {
    struct rustls_connection  *session;
    nxt_conn_t                *conn;
    nxt_tls_conf_t            *conf;

    /* Plaintext that rustls took and that is not on the socket yet. */
    size_t                    unsent;

    uint8_t                   handshake;  /* 1 bit */
} nxt_rustls_conn_t;


struct nxt_cert_s {
    u_char            *chain;     /* The certificates, in PEM. */
    size_t            chain_len;
    u_char            *key;       /* The private key, in PEM. */
    size_t            key_len;

    nxt_uint_t        count;
    nxt_str_t         der[];
};


/* A DER element. */
typedef struct {
    u_char            tag;
    u_char            *start;     /* The content. */
    u_char            *end;
    u_char            *next;      /* The next element. */
} nxt_der_t;


static nxt_int_t nxt_rustls_library_init(nxt_task_t *task);
static void nxt_rustls_library_free(nxt_task_t *task);
static nxt_int_t nxt_rustls_server_init(nxt_task_t *task, nxt_mp_t *mp,
    nxt_tls_init_t *tls_init, nxt_bool_t last);
static nxt_int_t nxt_rustls_config_build(nxt_task_t *task,
    nxt_tls_conf_t *conf, nxt_tls_init_t *tls_init);
static uint32_t nxt_rustls_session_get(void *userdata,
    const struct rustls_slice_bytes *key, int remove_after, uint8_t *buf,
    size_t count, size_t *out_n);
static uint32_t nxt_rustls_session_put(void *userdata,
    const struct rustls_slice_bytes *key,
    const struct rustls_slice_bytes *val);
static void nxt_rustls_cache_free(nxt_rustls_cache_t *cache);
static const struct rustls_certified_key *nxt_rustls_hello(void *userdata,
    const struct rustls_client_hello *hello);
static nxt_bool_t nxt_rustls_name_match(nxt_str_t *pattern, nxt_str_t *sn);
static void nxt_rustls_server_free(nxt_task_t *task, nxt_tls_conf_t *conf);
static void nxt_rustls_conn_init(nxt_task_t *task, nxt_tls_conf_t *conf,
    nxt_conn_t *c);
static void nxt_rustls_conn_handshake(nxt_task_t *task, void *obj,
    void *data);
static ssize_t nxt_rustls_conn_io_recvbuf(nxt_conn_t *c, nxt_buf_t *b);
static ssize_t nxt_rustls_conn_io_sendbuf(nxt_task_t *task,
    nxt_sendbuf_t *sb);
static void nxt_rustls_conn_io_shutdown(nxt_task_t *task, void *obj,
    void *data);
static void nxt_rustls_conn_io_shutdown_timeout(nxt_task_t *task, void *obj,
    void *data);
static nxt_int_t nxt_rustls_flush(nxt_rustls_conn_t *tls, nxt_err_t *err);
static void nxt_rustls_conn_free(nxt_task_t *task, nxt_conn_t *c);
static void nxt_rustls_wait_read(nxt_task_t *task, nxt_conn_t *c);
static void nxt_rustls_wait_write(nxt_task_t *task, nxt_conn_t *c);
static void nxt_rustls_log(nxt_task_t *task, nxt_uint_t level,
    rustls_result result, const char *what, int fd);

static nxt_cert_t *nxt_rustls_cert_mem(nxt_task_t *task, nxt_buf_mem_t *mbuf);
static nxt_cert_t *nxt_rustls_cert_fd(nxt_task_t *task, nxt_fd_t fd);
static nxt_cert_t *nxt_rustls_cert_parse(nxt_task_t *task, u_char *start,
    u_char *end);
static void nxt_rustls_cert_destroy(nxt_cert_t *cert);
static nxt_int_t nxt_rustls_cert_digest(nxt_cert_t *cert, u_char *digest);
static nxt_conf_value_t *nxt_rustls_cert_details(nxt_mp_t *mp,
    nxt_cert_t *cert);
static const struct rustls_certified_key *nxt_rustls_certified_key(
    nxt_task_t *task, nxt_cert_t *cert);
static u_char *nxt_rustls_read_fd(nxt_task_t *task, nxt_fd_t fd, size_t *size);

static nxt_int_t nxt_der_read(u_char *p, u_char *end, nxt_der_t *el);
static nxt_int_t nxt_der_tbs(nxt_str_t *der, nxt_der_t *issuer,
    nxt_der_t *validity, nxt_der_t *subject, nxt_der_t *extensions);
static nxt_int_t nxt_der_cn(nxt_der_t *name, nxt_str_t *cn);
static nxt_uint_t nxt_der_dns_names(nxt_der_t *extensions, nxt_str_t *names,
    nxt_uint_t max);
static nxt_int_t nxt_der_key_type(nxt_str_t *der, u_char *buf, nxt_str_t *str);
static void nxt_sha256(const u_char *data, size_t len, u_char *digest);


static const uint32_t  nxt_rustls_compat[] = NXT_TLS_LIB_COMPAT;


NXT_EXPORT const nxt_tls_lib_t  nxt_tls_module = {
    .version = NXT_TLS_LIB_VERSION,
    .compat_length = sizeof(nxt_rustls_compat),
    .compat = nxt_rustls_compat,

    .library_init = nxt_rustls_library_init,
    .library_free = nxt_rustls_library_free,

    .server_init = nxt_rustls_server_init,
    .server_free = nxt_rustls_server_free,

    .conn_init = nxt_rustls_conn_init,

    .cert_mem = nxt_rustls_cert_mem,
    .cert_fd = nxt_rustls_cert_fd,
    .cert_destroy = nxt_rustls_cert_destroy,
    .cert_digest = nxt_rustls_cert_digest,
    .cert_details = nxt_rustls_cert_details,
};


static nxt_conn_io_t  nxt_rustls_conn_io = {
    .read = nxt_conn_io_read,
    .recvbuf = nxt_rustls_conn_io_recvbuf,

    .write = nxt_conn_io_write,
    .sendbuf = nxt_rustls_conn_io_sendbuf,

    .shutdown = nxt_rustls_conn_io_shutdown,
};


static const struct rustls_crypto_provider  *nxt_rustls_provider;


static nxt_int_t
nxt_rustls_library_init(nxt_task_t *task)
{
    rustls_str  version;

    if (nxt_rustls_provider == NULL) {
        nxt_rustls_provider = rustls_aws_lc_rs_crypto_provider();
    }

    if (nxt_slow_path(nxt_rustls_provider == NULL)) {
        nxt_alert(task, "rustls: no crypto provider");
        return NXT_ERROR;
    }

    version = rustls_version();

    nxt_log(task, NXT_LOG_INFO, "TLS backend: %*s", (size_t) version.len,
            version.data);

    return NXT_OK;
}


static void
nxt_rustls_library_free(nxt_task_t *task)
{
    if (nxt_rustls_provider != NULL) {
        rustls_crypto_provider_free(nxt_rustls_provider);
        nxt_rustls_provider = NULL;
    }
}


static nxt_int_t
nxt_rustls_server_init(nxt_task_t *task, nxt_mp_t *mp,
    nxt_tls_init_t *tls_init, nxt_bool_t last)
{
    u_char                 *pem;
    size_t                 size;
    nxt_der_t              issuer, validity, subject, extensions;
    nxt_str_t              names[16];
    nxt_cert_t             *cert;
    nxt_uint_t             n;
    nxt_tls_conf_t         *conf;
    nxt_rustls_bundle_t    *rb;
    nxt_tls_bundle_conf_t  *bundle;

    conf = tls_init->conf;
    bundle = conf->bundle;

    bundle->ctx = NULL;

    pem = nxt_rustls_read_fd(task, bundle->chain_file, &size);

    nxt_fd_close(bundle->chain_file);
    bundle->chain_file = -1;

    if (nxt_slow_path(pem == NULL)) {
        return NXT_ERROR;
    }

    if (conf->ciphers != NULL || tls_init->conf_cmds != NULL) {
        nxt_alert(task, "rustls: \"ciphers\" and \"conf_commands\" are not "
                  "supported");
        nxt_free(pem);
        return NXT_ERROR;
    }

    if (conf->ca_certificate != NULL) {
        nxt_alert(task, "rustls: client certificates are not supported");
        nxt_free(pem);
        return NXT_ERROR;
    }

    cert = nxt_rustls_cert_parse(task, pem, pem + size);

    nxt_free(pem);

    if (nxt_slow_path(cert == NULL)) {
        return NXT_ERROR;
    }

    rb = nxt_mp_zget(mp, sizeof(nxt_rustls_bundle_t));
    if (nxt_slow_path(rb == NULL)) {
        goto fail;
    }

    rb->key = nxt_rustls_certified_key(task, cert);
    if (rb->key == NULL) {
        goto fail;
    }

    bundle->ctx = rb;

    /* The names of the server certificate, for SNI. */

    n = 0;

    if (nxt_der_tbs(&cert->der[0], &issuer, &validity, &subject, &extensions)
        == NXT_OK)
    {
        n = nxt_der_dns_names(&extensions, names, nxt_nitems(names) - 1);

        if (n == 0 && nxt_der_cn(&subject, &names[0]) == NXT_OK) {
            n = 1;
        }
    }

    rb->names = nxt_mp_alloc(mp, n * sizeof(nxt_str_t) + 1);
    if (nxt_slow_path(rb->names == NULL)) {
        goto fail;
    }

    for (rb->nnames = 0; rb->nnames < n; rb->nnames++) {
        if (nxt_str_dup(mp, &rb->names[rb->nnames], &names[rb->nnames])
            == NULL)
        {
            goto fail;
        }
    }

    nxt_rustls_cert_destroy(cert);

    if (last) {
        return nxt_rustls_config_build(task, conf, tls_init);
    }

    return NXT_OK;

fail:

    nxt_rustls_cert_destroy(cert);

    return NXT_ERROR;
}


static nxt_int_t
nxt_rustls_config_build(nxt_task_t *task, nxt_tls_conf_t *conf,
    nxt_tls_init_t *tls_init)
{
    rustls_result                      ret;
    nxt_rustls_bundle_t                *rb;
    struct rustls_server_config_builder  *builder;

    rb = conf->bundle->ctx;

    ret = rustls_server_config_builder_new_custom(nxt_rustls_provider,
                                                  RUSTLS_DEFAULT_VERSIONS,
                                                  RUSTLS_DEFAULT_VERSIONS_LEN,
                                                  &builder);
    if (ret != RUSTLS_RESULT_OK) {
        nxt_rustls_log(task, NXT_LOG_ALERT, ret,
                       "rustls_server_config_builder_new_custom()", -1);
        return NXT_ERROR;
    }

    (void) rustls_server_config_builder_set_ignore_client_order(builder, true);

    if (conf->bundle->next == NULL) {
        ret = rustls_server_config_builder_set_certified_keys(builder,
                                                              &rb->key, 1);

    } else {
        /* SNI: nxt_rustls_hello() picks the bundle. */
        ret = rustls_server_config_builder_set_hello_callback(builder,
                                                              nxt_rustls_hello);
    }

    if (ret != RUSTLS_RESULT_OK) {
        nxt_rustls_log(task, NXT_LOG_ALERT, ret, "certificate setup", -1);
        rustls_server_config_builder_free(builder);
        return NXT_ERROR;
    }

    /*
     * rustls keeps 256 sessions by default; "session" without "cache_size"
     * means no resumption, as with OpenSSL.  Tickets are not issued.
     */
    rb->cache = nxt_zalloc(sizeof(nxt_rustls_cache_t)
                           + tls_init->cache_size
                             * sizeof(nxt_rustls_session_t));
    if (nxt_slow_path(rb->cache == NULL)) {
        rustls_server_config_builder_free(builder);
        return NXT_ERROR;
    }

    (void) pthread_mutex_init(&rb->cache->lock, NULL);
    rb->cache->size = tls_init->cache_size;
    rb->cache->timeout = tls_init->timeout;

    rustls_server_config_builder_set_persistence(builder,
                                                 nxt_rustls_session_get,
                                                 nxt_rustls_session_put);

    ret = rustls_server_config_builder_build(builder, &rb->config);

    if (ret != RUSTLS_RESULT_OK) {
        nxt_rustls_log(task, NXT_LOG_ALERT, ret,
                       "rustls_server_config_builder_build()", -1);
        return NXT_ERROR;
    }

    return NXT_OK;
}


static const struct rustls_certified_key *
nxt_rustls_hello(void *userdata, const struct rustls_client_hello *hello)
{
    nxt_str_t              sn;
    nxt_uint_t             i;
    nxt_rustls_conn_t      *tls;
    nxt_rustls_bundle_t    *rb;
    nxt_tls_bundle_conf_t  *bundle;

    tls = userdata;

    sn.start = (u_char *) hello->server_name.data;
    sn.length = hello->server_name.len;

    if (sn.length != 0) {
        for (bundle = tls->conf->bundle; bundle != NULL; bundle = bundle->next)
        {
            rb = bundle->ctx;

            for (i = 0; i < rb->nnames; i++) {
                if (nxt_rustls_name_match(&rb->names[i], &sn)) {
                    nxt_debug(tls->conn->socket.task,
                              "rustls: SNI \"%V\" selects bundle \"%V\"",
                              &sn, &bundle->name);
                    return rb->key;
                }
            }
        }
    }

    /* The default bundle, as in nxt_openssl.c. */
    rb = tls->conf->bundle->ctx;

    return rb->key;
}


static nxt_bool_t
nxt_rustls_name_match(nxt_str_t *pattern, nxt_str_t *sn)
{
    u_char  *dot;

    if (pattern->length == sn->length
        && nxt_strncasecmp(pattern->start, sn->start, sn->length) == 0)
    {
        return 1;
    }

    /* "*.example.com" matches one label. */

    if (pattern->length > 2 && pattern->start[0] == '*'
        && pattern->start[1] == '.')
    {
        dot = memchr(sn->start, '.', sn->length);

        if (dot != NULL
            && (size_t) (sn->start + sn->length - dot) == pattern->length - 1
            && nxt_strncasecmp(dot, pattern->start + 1, pattern->length - 1)
               == 0)
        {
            return 1;
        }
    }

    return 0;
}


static nxt_rustls_cache_t *
nxt_rustls_cache(void *userdata)
{
    nxt_rustls_conn_t    *tls;
    nxt_rustls_bundle_t  *rb;

    tls = userdata;

    if (tls == NULL) {
        return NULL;
    }

    rb = tls->conf->bundle->ctx;

    return rb->cache;
}


static uint32_t
nxt_rustls_session_get(void *userdata, const struct rustls_slice_bytes *key,
    int remove_after, uint8_t *buf, size_t count, size_t *out_n)
{
    time_t                now;
    uint32_t              ret;
    nxt_uint_t            i;
    nxt_rustls_cache_t    *cache;
    nxt_rustls_session_t  *sess;

    cache = nxt_rustls_cache(userdata);

    if (cache == NULL || cache->size == 0) {
        return RUSTLS_RESULT_NOT_FOUND;
    }

    now = time(NULL);
    ret = RUSTLS_RESULT_NOT_FOUND;

    pthread_mutex_lock(&cache->lock);

    for (i = 0; i < cache->size; i++) {
        sess = &cache->sessions[i];

        if (sess->value == NULL || sess->key_len != key->len
            || memcmp(sess->key, key->data, key->len) != 0)
        {
            continue;
        }

        if (sess->expires > now && sess->value_len <= count) {
            nxt_memcpy(buf, sess->value, sess->value_len);
            *out_n = sess->value_len;
            ret = RUSTLS_RESULT_OK;

            if (!remove_after) {
                break;
            }
        }

        nxt_memzero(sess->value, sess->value_len);
        nxt_free(sess->value);
        sess->value = NULL;
        break;
    }

    pthread_mutex_unlock(&cache->lock);

    return ret;
}


static uint32_t
nxt_rustls_session_put(void *userdata, const struct rustls_slice_bytes *key,
    const struct rustls_slice_bytes *val)
{
    u_char                *value;
    nxt_rustls_cache_t    *cache;
    nxt_rustls_session_t  *sess;

    cache = nxt_rustls_cache(userdata);

    if (cache == NULL || cache->size == 0) {
        return RUSTLS_RESULT_OK;  /* Nothing is kept. */
    }

    if (key->len > sizeof(sess->key)) {
        return RUSTLS_RESULT_IO;
    }

    value = nxt_malloc(val->len);
    if (nxt_slow_path(value == NULL)) {
        return RUSTLS_RESULT_IO;
    }

    nxt_memcpy(value, val->data, val->len);

    pthread_mutex_lock(&cache->lock);

    sess = &cache->sessions[cache->next];
    cache->next = (cache->next + 1) % cache->size;

    if (sess->value != NULL) {
        nxt_memzero(sess->value, sess->value_len);
        nxt_free(sess->value);
    }

    nxt_memcpy(sess->key, key->data, key->len);
    sess->key_len = key->len;
    sess->value = value;
    sess->value_len = val->len;
    sess->expires = time(NULL) + cache->timeout;

    pthread_mutex_unlock(&cache->lock);

    return RUSTLS_RESULT_OK;
}


static void
nxt_rustls_cache_free(nxt_rustls_cache_t *cache)
{
    nxt_uint_t  i;

    for (i = 0; i < cache->size; i++) {
        if (cache->sessions[i].value != NULL) {
            nxt_memzero(cache->sessions[i].value,
                        cache->sessions[i].value_len);
            nxt_free(cache->sessions[i].value);
        }
    }

    (void) pthread_mutex_destroy(&cache->lock);
    nxt_free(cache);
}


static void
nxt_rustls_server_free(nxt_task_t *task, nxt_tls_conf_t *conf)
{
    nxt_rustls_bundle_t    *rb;
    nxt_tls_bundle_conf_t  *bundle;

    for (bundle = conf->bundle; bundle != NULL; bundle = bundle->next) {
        rb = bundle->ctx;

        if (rb == NULL) {
            continue;
        }

        if (rb->config != NULL) {
            rustls_server_config_free(rb->config);
            rb->config = NULL;
        }

        if (rb->cache != NULL) {
            nxt_rustls_cache_free(rb->cache);
            rb->cache = NULL;
        }

        if (rb->key != NULL) {
            rustls_certified_key_free(rb->key);
            rb->key = NULL;
        }
    }
}


static void
nxt_rustls_conn_init(nxt_task_t *task, nxt_tls_conf_t *conf, nxt_conn_t *c)
{
    rustls_result        ret;
    nxt_rustls_conn_t    *tls;
    nxt_rustls_bundle_t  *rb;

    nxt_log_debug(c->socket.log, "rustls conn init");

    tls = nxt_mp_zget(c->mem_pool, sizeof(nxt_rustls_conn_t));
    if (tls == NULL) {
        goto fail;
    }

    rb = conf->bundle->ctx;

    ret = rustls_server_connection_new(rb->config, &tls->session);
    if (ret != RUSTLS_RESULT_OK) {
        nxt_rustls_log(task, NXT_LOG_ALERT, ret,
                       "rustls_server_connection_new()", c->socket.fd);
        goto fail;
    }

    tls->conn = c;
    tls->conf = conf;

    /* For nxt_rustls_hello(). */
    rustls_connection_set_userdata(tls->session, tls);

    c->u.tls = tls;
    c->io = &nxt_rustls_conn_io;
    c->sendfile = NXT_CONN_SENDFILE_OFF;

    nxt_rustls_conn_handshake(task, c, c->socket.data);

    return;

fail:

    nxt_work_queue_add(c->read_work_queue, c->read_state->error_handler,
                       task, c, c->socket.data);
}


static rustls_io_result
nxt_rustls_recv(void *userdata, uint8_t *buf, size_t n, size_t *out_n)
{
    ssize_t            ret;
    nxt_rustls_conn_t  *tls;

    tls = userdata;

    ret = recv(tls->conn->socket.fd, buf, n, 0);

    if (ret < 0) {
        return nxt_socket_errno;
    }

    *out_n = ret;

    return 0;
}


static rustls_io_result
nxt_rustls_send(void *userdata, const uint8_t *buf, size_t n, size_t *out_n)
{
    ssize_t            ret;
    nxt_rustls_conn_t  *tls;

    tls = userdata;

    ret = send(tls->conn->socket.fd, buf, n, MSG_NOSIGNAL);

    if (ret < 0) {
        return nxt_socket_errno;
    }

    *out_n = ret;

    return 0;
}


/*
 * Reads TLS records from the socket and processes them.  Returns the number
 * of bytes read, 0 at the end of the stream, NXT_AGAIN, or NXT_ERROR with
 * c->socket.error set.
 */
static ssize_t
nxt_rustls_read_tls(nxt_task_t *task, nxt_rustls_conn_t *tls)
{
    size_t         n;
    rustls_result  ret;
    nxt_conn_t     *c;
    rustls_io_result  err;

    c = tls->conn;

    err = rustls_connection_read_tls(tls->session, nxt_rustls_recv, tls, &n);

    if (err != 0) {
        if (err == NXT_EAGAIN || err == NXT_EINTR) {
            return NXT_AGAIN;
        }

        c->socket.error = err;
        return NXT_ERROR;
    }

    if (n == 0) {
        c->socket.closed = 1;
        return 0;
    }

    ret = rustls_connection_process_new_packets(tls->session);

    if (ret != RUSTLS_RESULT_OK) {
        nxt_rustls_log(task, NXT_LOG_INFO, ret, "TLS error", c->socket.fd);

        /* Send the alert, if the socket takes it. */
        (void) nxt_rustls_flush(tls, &err);

        c->socket.error = 1000;  /* Nonexistent errno code. */
        return NXT_ERROR;
    }

    return n;
}


/* Returns NXT_OK when rustls has nothing to send, or NXT_AGAIN, NXT_ERROR. */
static nxt_int_t
nxt_rustls_flush(nxt_rustls_conn_t *tls, nxt_err_t *err)
{
    size_t            n;
    rustls_io_result  ret;

    while (rustls_connection_wants_write(tls->session)) {
        ret = rustls_connection_write_tls(tls->session, nxt_rustls_send, tls,
                                          &n);
        if (ret != 0) {
            *err = ret;
            return (ret == NXT_EAGAIN || ret == NXT_EINTR) ? NXT_AGAIN
                                                           : NXT_ERROR;
        }
    }

    return NXT_OK;
}


static void
nxt_rustls_conn_handshake(nxt_task_t *task, void *obj, void *data)
{
    ssize_t                 n;
    nxt_err_t               err;
    nxt_int_t               ret;
    nxt_conn_t              *c;
    nxt_work_queue_t        *wq;
    nxt_work_handler_t      handler;
    nxt_rustls_conn_t       *tls;
    const nxt_conn_state_t  *state;

    c = obj;

    nxt_debug(task, "rustls conn handshake fd:%d", c->socket.fd);

    if (c->socket.error != 0) {
        return;
    }

    tls = c->u.tls;

    if (tls == NULL) {
        return;
    }

    state = (c->read_state != NULL) ? c->read_state : c->write_state;

    c->socket.read_handler = nxt_rustls_conn_handshake;
    c->socket.write_handler = nxt_rustls_conn_handshake;

    for ( ;; ) {
        ret = nxt_rustls_flush(tls, &err);

        if (ret == NXT_AGAIN) {
            nxt_rustls_wait_write(task, c);
            return;
        }

        if (ret == NXT_ERROR) {
            c->socket.error = err;
            handler = state->error_handler;
            goto done;
        }

        if (!rustls_connection_is_handshaking(tls->session)) {
            break;
        }

        n = nxt_rustls_read_tls(task, tls);

        if (n == NXT_AGAIN) {
            nxt_rustls_wait_read(task, c);
            return;
        }

        if (n == 0) {
            handler = state->close_handler;
            goto done;
        }

        if (n == NXT_ERROR) {
            handler = state->error_handler;
            goto done;
        }
    }

    tls->handshake = 1;

    nxt_debug(task, "rustls handshake done fd:%d", c->socket.fd);

    if (c->read_state != NULL) {
        if (state->io_read_handler != NULL || c->read != NULL) {
            nxt_conn_read(task->thread->engine, c);
            return;
        }

    } else {
        if (c->write != NULL) {
            nxt_conn_write(task->thread->engine, c);
            return;
        }
    }

    handler = state->ready_handler;

done:

    wq = (c->read_state != NULL) ? c->read_work_queue : c->write_work_queue;

    nxt_work_queue_add(wq, handler, task, c, data);
}


static void
nxt_rustls_wait_read(nxt_task_t *task, nxt_conn_t *c)
{
    c->socket.read_ready = 0;

    nxt_fd_event_block_write(task->thread->engine, &c->socket);

    if (nxt_fd_event_is_disabled(c->socket.read)) {
        nxt_fd_event_enable_read(task->thread->engine, &c->socket);
    }
}


static void
nxt_rustls_wait_write(nxt_task_t *task, nxt_conn_t *c)
{
    c->socket.write_ready = 0;

    nxt_fd_event_block_read(task->thread->engine, &c->socket);

    if (nxt_fd_event_is_disabled(c->socket.write)) {
        nxt_fd_event_enable_write(task->thread->engine, &c->socket);
    }
}


static ssize_t
nxt_rustls_conn_io_recvbuf(nxt_conn_t *c, nxt_buf_t *b)
{
    size_t             size, n;
    ssize_t            ret;
    nxt_err_t          err;
    rustls_result      rr;
    nxt_rustls_conn_t  *tls;

    tls = c->u.tls;
    size = b->mem.end - b->mem.free;

    for ( ;; ) {
        rr = rustls_connection_read(tls->session, b->mem.free, size, &n);

        nxt_debug(c->socket.task, "rustls_connection_read(%d, %uz): %d %uz",
                  c->socket.fd, size, (int) rr, n);

        if (rr == RUSTLS_RESULT_OK) {
            /* n == 0 is a close_notify. */
            return n;
        }

        if (rr != RUSTLS_RESULT_PLAINTEXT_EMPTY) {
            if (rr == RUSTLS_RESULT_UNEXPECTED_EOF) {
                c->socket.closed = 1;
                return 0;
            }

            nxt_rustls_log(c->socket.task, NXT_LOG_INFO, rr,
                           "rustls_connection_read()", c->socket.fd);
            c->socket.error = 1000;
            return NXT_ERROR;
        }

        ret = nxt_rustls_read_tls(c->socket.task, tls);

        if (ret == NXT_AGAIN) {
            c->socket.read_ready = 0;
            return NXT_AGAIN;
        }

        if (ret <= 0) {
            return ret;
        }

        /* A key update or an alert may need an answer; best effort. */
        (void) nxt_rustls_flush(tls, &err);
    }
}


/*
 * The contract of SSL_write(): the caller gives the same buffer again after
 * NXT_AGAIN.  rustls takes the plaintext at once, so the bytes it took are
 * remembered in "unsent" and reported when they are on the socket.
 */
static ssize_t
nxt_rustls_conn_io_sendbuf(nxt_task_t *task, nxt_sendbuf_t *sb)
{
    size_t             n;
    nxt_err_t          err;
    nxt_int_t          ret;
    nxt_uint_t         niov;
    struct iovec       iov;
    rustls_result      rr;
    nxt_rustls_conn_t  *tls;

    tls = sb->tls;

    if (tls->unsent == 0) {
        niov = nxt_sendbuf_mem_coalesce0(task, sb, &iov, 1);

        if (niov == 0 && sb->sync) {
            return 0;
        }

        rr = rustls_connection_write(tls->session, iov.iov_base, iov.iov_len,
                                     &n);
        if (rr != RUSTLS_RESULT_OK) {
            nxt_rustls_log(task, NXT_LOG_ALERT, rr,
                           "rustls_connection_write()", sb->socket);
            sb->error = 1000;
            return NXT_ERROR;
        }

        tls->unsent = n;
    }

    ret = nxt_rustls_flush(tls, &err);

    nxt_debug(task, "rustls send(%d): %uz flush:%i", sb->socket, tls->unsent,
              ret);

    if (ret == NXT_AGAIN) {
        sb->ready = 0;
        tls->conn->socket.write_ready = 0;
        return NXT_AGAIN;
    }

    if (ret == NXT_ERROR) {
        sb->error = err;
        tls->conn->socket.error = err;
        return NXT_ERROR;
    }

    n = tls->unsent;
    tls->unsent = 0;

    return n;
}


static void
nxt_rustls_conn_io_shutdown(nxt_task_t *task, void *obj, void *data)
{
    nxt_err_t           err;
    nxt_int_t           ret;
    nxt_conn_t          *c;
    nxt_rustls_conn_t   *tls;
    nxt_work_handler_t  handler;

    c = obj;

    nxt_debug(task, "rustls conn shutdown fd:%d", c->socket.fd);

    c->read_state = NULL;
    tls = c->u.tls;

    if (tls == NULL) {
        return;
    }

    if (!tls->handshake || c->socket.timedout || c->socket.error != 0) {
        handler = c->write_state->close_handler;
        goto done;
    }

    if (c->socket.write_handler != nxt_rustls_conn_io_shutdown) {
        rustls_connection_send_close_notify(tls->session);
    }

    ret = nxt_rustls_flush(tls, &err);

    if (ret == NXT_AGAIN) {
        c->socket.read_handler = nxt_rustls_conn_io_shutdown;
        c->socket.write_handler = nxt_rustls_conn_io_shutdown;
        c->socket.error_handler = c->write_state->error_handler;

        nxt_rustls_wait_write(task, c);

        c->write_timer.handler = nxt_rustls_conn_io_shutdown_timeout;
        nxt_timer_add(task->thread->engine, &c->write_timer, 5000);
        return;
    }

    /* The peer's close_notify is not waited for ("no_wait_shutdown"). */
    handler = (ret == NXT_OK) ? c->write_state->ready_handler
                              : c->write_state->close_handler;

done:

    nxt_rustls_conn_free(task, c);

    nxt_work_queue_add(c->write_work_queue, handler, task, c, data);
}


static void
nxt_rustls_conn_io_shutdown_timeout(nxt_task_t *task, void *obj, void *data)
{
    nxt_conn_t   *c;
    nxt_timer_t  *timer;

    timer = obj;

    c = nxt_write_timer_conn(timer);

    c->socket.timedout = 1;
    nxt_rustls_conn_io_shutdown(task, c, NULL);
}


static void
nxt_rustls_conn_free(nxt_task_t *task, nxt_conn_t *c)
{
    nxt_rustls_conn_t  *tls;

    tls = c->u.tls;

    if (tls != NULL) {
        c->u.tls = NULL;
        rustls_connection_free(tls->session);
    }
}


static void
nxt_rustls_log(nxt_task_t *task, nxt_uint_t level, rustls_result result,
    const char *what, int fd)
{
    size_t  n;
    char    buf[256];

    rustls_error(result, buf, sizeof(buf), &n);

    nxt_log(task, level, "rustls: %s (fd:%d): %*s", what, fd, n, buf);
}


/* Certificates. */


static nxt_cert_t *
nxt_rustls_cert_mem(nxt_task_t *task, nxt_buf_mem_t *mbuf)
{
    return nxt_rustls_cert_parse(task, mbuf->pos, mbuf->free);
}


static nxt_cert_t *
nxt_rustls_cert_fd(nxt_task_t *task, nxt_fd_t fd)
{
    u_char      *pem;
    size_t      size;
    nxt_cert_t  *cert;

    pem = nxt_rustls_read_fd(task, fd, &size);
    if (pem == NULL) {
        return NULL;
    }

    cert = nxt_rustls_cert_parse(task, pem, pem + size);

    nxt_free(pem);

    return cert;
}


static u_char *
nxt_rustls_read_fd(nxt_task_t *task, nxt_fd_t fd, size_t *size)
{
    u_char       *buf;
    ssize_t      n;
    struct stat  st;

    if (nxt_slow_path(fstat(fd, &st) != 0)) {
        nxt_alert(task, "fstat(%d) failed %E", fd, nxt_errno);
        return NULL;
    }

    buf = nxt_malloc(st.st_size + 1);
    if (nxt_slow_path(buf == NULL)) {
        return NULL;
    }

    n = pread(fd, buf, st.st_size, 0);

    if (nxt_slow_path(n != st.st_size)) {
        nxt_alert(task, "pread(%d) failed %E", fd, nxt_errno);
        nxt_free(buf);
        return NULL;
    }

    *size = n;

    return buf;
}


/*
 * Splits the PEM of a bundle into the certificates and the key, and decodes
 * each certificate to DER.  The key is checked by rustls.
 */
static nxt_cert_t *
nxt_rustls_cert_parse(nxt_task_t *task, u_char *start, u_char *end)
{
    u_char            *p, *b, *e, *line, *b64, *q;
    size_t            len;
    ssize_t           dlen;
    nxt_str_t         label;
    nxt_uint_t        count;
    nxt_cert_t        *cert;
    const struct rustls_certified_key  *key;

    static const char  begin[] = "-----BEGIN ";
    static const char  end_mark[] = "-----END ";

    /* Count the certificates. */

    count = 0;

    for (p = start; p < end; p = e) {
        b = nxt_memstrn(p, end, begin, nxt_length(begin));
        if (b == NULL) {
            break;
        }

        e = b + nxt_length(begin);

        if (end - e >= 12 && memcmp(e, "CERTIFICATE-", 12) == 0) {
            count++;
        }
    }

    if (count == 0) {
        nxt_log(task, NXT_LOG_ERR, "rustls: no certificate in the bundle");
        return NULL;
    }

    cert = nxt_zalloc(sizeof(nxt_cert_t) + count * sizeof(nxt_str_t));
    if (nxt_slow_path(cert == NULL)) {
        return NULL;
    }

    cert->chain = nxt_malloc(end - start);
    cert->key = nxt_malloc(end - start);

    if (nxt_slow_path(cert->chain == NULL || cert->key == NULL)) {
        goto fail;
    }

    for (p = start; p < end; p = e) {
        b = nxt_memstrn(p, end, begin, nxt_length(begin));
        if (b == NULL) {
            break;
        }

        label.start = b + nxt_length(begin);
        q = nxt_memstrn(label.start, end, "-----", 5);
        if (q == NULL) {
            goto bad;
        }

        label.length = q - label.start;

        e = nxt_memstrn(q, end, end_mark, nxt_length(end_mark));
        if (e == NULL) {
            goto bad;
        }

        e = nxt_memstrn(e + nxt_length(end_mark), end, "-----", 5);
        if (e == NULL) {
            goto bad;
        }

        e += 5;
        len = e - b;

        if (label.length == 11
            && memcmp(label.start, "CERTIFICATE", 11) == 0)
        {
            nxt_memcpy(cert->chain + cert->chain_len, b, len);
            cert->chain_len += len;
            cert->chain[cert->chain_len++] = '\n';

            /* The base64 between the lines, without line breaks. */

            line = q + 5;
            b64 = nxt_malloc(e - line);
            if (nxt_slow_path(b64 == NULL)) {
                goto fail;
            }

            dlen = 0;

            for (q = line; q < e && *q != '-'; q++) {
                if (*q != '\n' && *q != '\r' && *q != ' ' && *q != '\t') {
                    b64[dlen++] = *q;
                }
            }

            len = nxt_base64_decode(NULL, b64, dlen);

            if ((ssize_t) len == NXT_ERROR) {
                nxt_free(b64);
                goto bad;
            }

            cert->der[cert->count].start = nxt_malloc(len);
            if (nxt_slow_path(cert->der[cert->count].start == NULL)) {
                nxt_free(b64);
                goto fail;
            }

            cert->der[cert->count].length =
                nxt_base64_decode(cert->der[cert->count].start, b64, dlen);

            cert->count++;
            nxt_free(b64);

        } else if (label.length >= 11
                   && memcmp(label.start + label.length - 11,
                                 "PRIVATE KEY", 11) == 0)
        {
            if (cert->key_len != 0) {
                nxt_log(task, NXT_LOG_ERR, "rustls: more than one key");
                goto fail;
            }

            nxt_memcpy(cert->key, b, len);
            cert->key_len = len;
        }
    }

    if (cert->key_len == 0) {
        nxt_log(task, NXT_LOG_ERR, "rustls: no private key in the bundle");
        goto fail;
    }

    /* rustls checks the chain and the key. */

    key = nxt_rustls_certified_key(task, cert);
    if (key == NULL) {
        goto fail;
    }

    rustls_certified_key_free(key);

    return cert;

bad:

    nxt_log(task, NXT_LOG_ERR, "rustls: invalid PEM in the bundle");

fail:

    nxt_rustls_cert_destroy(cert);

    return NULL;
}


static const struct rustls_certified_key *
nxt_rustls_certified_key(nxt_task_t *task, nxt_cert_t *cert)
{
    rustls_result                      ret;
    struct rustls_signing_key          *sk;
    const struct rustls_certified_key  *key;

    /*
     * The controller uses the certificate entries without library_init().
     */
    if (nxt_rustls_provider == NULL) {
        nxt_rustls_provider = rustls_aws_lc_rs_crypto_provider();
    }

    ret = rustls_crypto_provider_load_key(nxt_rustls_provider, cert->key,
                                          cert->key_len, &sk);
    if (ret != RUSTLS_RESULT_OK) {
        nxt_rustls_log(task, NXT_LOG_ERR, ret, "invalid private key", -1);
        return NULL;
    }

    ret = rustls_certified_key_build_with_signing_key(cert->chain,
                                                      cert->chain_len, sk,
                                                      &key);
    /* The call owns "sk" now, also on an error. */

    if (ret != RUSTLS_RESULT_OK) {
        nxt_rustls_log(task, NXT_LOG_ERR, ret, "invalid certificate chain",
                       -1);
        return NULL;
    }

    ret = rustls_certified_key_keys_match(key);

    if (ret != RUSTLS_RESULT_OK) {
        nxt_rustls_log(task, NXT_LOG_ERR, ret,
                       "the key does not match the certificate", -1);
        rustls_certified_key_free(key);
        return NULL;
    }

    return key;
}


static void
nxt_rustls_cert_destroy(nxt_cert_t *cert)
{
    nxt_uint_t  i;

    if (cert == NULL) {
        return;
    }

    for (i = 0; i < cert->count; i++) {
        nxt_free(cert->der[i].start);
    }

    if (cert->key != NULL) {
        nxt_memzero(cert->key, cert->key_len);
        nxt_free(cert->key);
    }

    nxt_free(cert->chain);
    nxt_free(cert);
}


static nxt_int_t
nxt_rustls_cert_digest(nxt_cert_t *cert, u_char *digest)
{
    u_char      *buf, *p;
    nxt_uint_t  i;

    buf = nxt_malloc(cert->count * NXT_CERT_DIGEST_LENGTH);
    if (nxt_slow_path(buf == NULL)) {
        return NXT_ERROR;
    }

    p = buf;

    for (i = 0; i < cert->count; i++) {
        nxt_sha256(cert->der[i].start, cert->der[i].length, p);
        p += NXT_CERT_DIGEST_LENGTH;
    }

    nxt_sha256(buf, p - buf, digest);

    nxt_free(buf);

    return NXT_OK;
}


static nxt_conf_value_t *
nxt_rustls_name_details(nxt_mp_t *mp, nxt_der_t *name, nxt_der_t *extensions)
{
    nxt_str_t         str, names[16];
    nxt_bool_t        cn;
    nxt_uint_t        i, j, n;
    nxt_conf_value_t  *object, *list;

    static const nxt_str_t  cn_str = nxt_string("common_name");
    static const nxt_str_t  alt_str = nxt_string("alt_names");

    n = (extensions != NULL)
        ? nxt_der_dns_names(extensions, names, nxt_nitems(names)) : 0;

    cn = (nxt_der_cn(name, &str) == NXT_OK);

    object = nxt_conf_create_object(mp, cn + (n != 0));
    if (nxt_slow_path(object == NULL)) {
        return NULL;
    }

    i = 0;

    if (cn) {
        if (nxt_conf_set_member_string_dup(object, mp, &cn_str, &str, i++)
            != NXT_OK)
        {
            return NULL;
        }
    }

    if (n != 0) {
        list = nxt_conf_create_array(mp, n);
        if (nxt_slow_path(list == NULL)) {
            return NULL;
        }

        for (j = 0; j < n; j++) {
            if (nxt_conf_set_element_string_dup(list, mp, j, &names[j])
                != NXT_OK)
            {
                return NULL;
            }
        }

        nxt_conf_set_member(object, &alt_str, list, i);
    }

    return object;
}


static nxt_int_t
nxt_rustls_time(nxt_der_t *t, u_char *buf, nxt_str_t *str)
{
    u_char      *p, *y;
    size_t      ylen;
    nxt_uint_t  i, mon;

    static const char  months[] = "JanFebMarAprMayJunJulAugSepOctNovDec";

    p = t->start;

    /* UTCTime "YYMMDDHHMMSSZ" or GeneralizedTime "YYYYMMDDHHMMSSZ". */
    if (t->tag == 0x17 && t->end - p == 13) {
        y = p;
        ylen = 2;
        p += 2;

    } else if (t->tag == 0x18 && t->end - p == 15) {
        y = p;
        ylen = 4;
        p += 4;

    } else {
        return NXT_ERROR;
    }

    for (i = 0; i < 10; i++) {
        if (p[i] < '0' || p[i] > '9') {
            return NXT_ERROR;
        }
    }

    mon = (p[0] - '0') * 10 + p[1] - '0';

    if (mon < 1 || mon > 12) {
        return NXT_ERROR;
    }

    /* "Mon DD HH:MM:SS YYYY GMT", as ASN1_TIME_print() writes it. */
    str->start = buf;
    str->length = nxt_sprintf(buf, buf + 64, "%*s %c%c %*s:%*s:%*s %s%*s GMT",
                              (size_t) 3, &months[(mon - 1) * 3],
                              (p[2] == '0') ? ' ' : p[2], p[3],
                              (size_t) 2, p + 4, (size_t) 2, p + 6,
                              (size_t) 2, p + 8,
                              (ylen == 2) ? ((y[0] < '5') ? "20" : "19") : "",
                              ylen, y)
                  - buf;

    return NXT_OK;
}


static nxt_conf_value_t *
nxt_rustls_cert_details(nxt_mp_t *mp, nxt_cert_t *cert)
{
    u_char            *end;
    nxt_str_t         str;
    nxt_der_t         issuer, validity, subject, extensions, t1, t2;
    nxt_uint_t        i;
    nxt_conf_value_t  *object, *chain, *element, *value;
    u_char            buf[128], md[NXT_CERT_DIGEST_LENGTH];

    static const u_char  hex[] = "0123456789ABCDEF";

    static const nxt_str_t  key_str = nxt_string("key");
    static const nxt_str_t  chain_str = nxt_string("chain");
    static const nxt_str_t  fingerprint_str = nxt_string("fingerprint");
    static const nxt_str_t  since_str = nxt_string("since");
    static const nxt_str_t  until_str = nxt_string("until");
    static const nxt_str_t  issuer_str = nxt_string("issuer");
    static const nxt_str_t  subject_str = nxt_string("subject");
    static const nxt_str_t  validity_str = nxt_string("validity");

    object = nxt_conf_create_object(mp, 3);
    if (nxt_slow_path(object == NULL)) {
        return NULL;
    }

    /* As nxt_openssl_cert_details() names it: "RSA (2048 bits)", "ECDH". */
    if (nxt_der_key_type(&cert->der[0], buf, &str) != NXT_OK) {
        nxt_str_set(&str, "unknown");
    }

    if (nxt_conf_set_member_string_dup(object, mp, &key_str, &str, 0)
        != NXT_OK)
    {
        return NULL;
    }

    nxt_sha256(cert->der[0].start, cert->der[0].length, md);

    end = buf;

    for (i = 0; i < NXT_CERT_DIGEST_LENGTH; i++) {
        if (i != 0) {
            *end++ = ':';
        }

        *end++ = hex[md[i] >> 4];
        *end++ = hex[md[i] & 0x0f];
    }

    str.start = buf;
    str.length = end - buf;

    if (nxt_conf_set_member_string_dup(object, mp, &fingerprint_str, &str, 1)
        != NXT_OK)
    {
        return NULL;
    }

    chain = nxt_conf_create_array(mp, cert->count);
    if (nxt_slow_path(chain == NULL)) {
        return NULL;
    }

    for (i = 0; i < cert->count; i++) {
        if (nxt_der_tbs(&cert->der[i], &issuer, &validity, &subject,
                        &extensions)
            != NXT_OK)
        {
            return NULL;
        }

        element = nxt_conf_create_object(mp, 3);
        if (nxt_slow_path(element == NULL)) {
            return NULL;
        }

        value = nxt_rustls_name_details(mp, &subject, &extensions);
        if (value == NULL) {
            return NULL;
        }

        nxt_conf_set_member(element, &subject_str, value, 0);

        value = nxt_rustls_name_details(mp, &issuer, NULL);
        if (value == NULL) {
            return NULL;
        }

        nxt_conf_set_member(element, &issuer_str, value, 1);

        value = nxt_conf_create_object(mp, 2);
        if (nxt_slow_path(value == NULL)) {
            return NULL;
        }

        if (nxt_der_read(validity.start, validity.end, &t1) != NXT_OK
            || nxt_der_read(t1.next, validity.end, &t2) != NXT_OK
            || nxt_rustls_time(&t1, buf, &str) != NXT_OK
            || nxt_conf_set_member_string_dup(value, mp, &since_str, &str, 0)
               != NXT_OK
            || nxt_rustls_time(&t2, buf, &str) != NXT_OK
            || nxt_conf_set_member_string_dup(value, mp, &until_str, &str, 1)
               != NXT_OK)
        {
            return NULL;
        }

        nxt_conf_set_member(element, &validity_str, value, 2);

        nxt_conf_set_element(chain, i, element);
    }

    nxt_conf_set_member(object, &chain_str, chain, 2);

    return object;
}


/* A small DER reader: enough for the names and the validity. */


static nxt_int_t
nxt_der_read(u_char *p, u_char *end, nxt_der_t *el)
{
    size_t      len;
    nxt_uint_t  n;

    if (end - p < 2) {
        return NXT_ERROR;
    }

    el->tag = *p++;
    len = *p++;

    if (len & 0x80) {
        n = len & 0x7f;

        if (n == 0 || n > 4 || (size_t) (end - p) < n) {
            return NXT_ERROR;
        }

        len = 0;

        while (n--) {
            len = (len << 8) | *p++;
        }
    }

    if ((size_t) (end - p) < len) {
        return NXT_ERROR;
    }

    el->start = p;
    el->end = p + len;
    el->next = p + len;

    return NXT_OK;
}


static nxt_int_t
nxt_der_tbs(nxt_str_t *der, nxt_der_t *issuer, nxt_der_t *validity,
    nxt_der_t *subject, nxt_der_t *extensions)
{
    u_char     *p, *end;
    nxt_der_t  cert, tbs, el;

    if (nxt_der_read(der->start, der->start + der->length, &cert) != NXT_OK
        || nxt_der_read(cert.start, cert.end, &tbs) != NXT_OK)
    {
        return NXT_ERROR;
    }

    p = tbs.start;
    end = tbs.end;

    if (nxt_der_read(p, end, &el) != NXT_OK) {
        return NXT_ERROR;
    }

    if (el.tag == 0xa0) {  /* [0] version */
        p = el.next;
    }

    /* serialNumber, signature */
    if (nxt_der_read(p, end, &el) != NXT_OK
        || nxt_der_read(el.next, end, &el) != NXT_OK
        || nxt_der_read(el.next, end, issuer) != NXT_OK
        || nxt_der_read(issuer->next, end, validity) != NXT_OK
        || nxt_der_read(validity->next, end, subject) != NXT_OK
        || nxt_der_read(subject->next, end, &el) != NXT_OK)  /* SPKI */
    {
        return NXT_ERROR;
    }

    extensions->start = NULL;
    extensions->end = NULL;

    for (p = el.next; p < end; p = el.next) {
        if (nxt_der_read(p, end, &el) != NXT_OK) {
            return NXT_ERROR;
        }

        if (el.tag == 0xa3) {  /* [3] extensions */
            return nxt_der_read(el.start, el.end, extensions);
        }
    }

    return NXT_OK;
}


static nxt_int_t
nxt_der_cn(nxt_der_t *name, nxt_str_t *cn)
{
    u_char     *p, *q;
    nxt_der_t  set, atv, oid, value;

    static const u_char  cn_oid[] = { 0x55, 0x04, 0x03 };

    for (p = name->start; p < name->end; p = set.next) {
        if (nxt_der_read(p, name->end, &set) != NXT_OK) {
            return NXT_ERROR;
        }

        for (q = set.start; q < set.end; q = atv.next) {
            if (nxt_der_read(q, set.end, &atv) != NXT_OK
                || nxt_der_read(atv.start, atv.end, &oid) != NXT_OK
                || nxt_der_read(oid.next, atv.end, &value) != NXT_OK)
            {
                return NXT_ERROR;
            }

            if (oid.end - oid.start == 3
                && memcmp(oid.start, cn_oid, 3) == 0)
            {
                cn->start = value.start;
                cn->length = value.end - value.start;
                return NXT_OK;
            }
        }
    }

    return NXT_DECLINED;
}


static nxt_uint_t
nxt_der_dns_names(nxt_der_t *extensions, nxt_str_t *names, nxt_uint_t max)
{
    u_char      *p, *q;
    nxt_der_t   ext, oid, el, seq, gn;
    nxt_uint_t  n;

    static const u_char  san_oid[] = { 0x55, 0x1d, 0x11 };

    n = 0;

    if (extensions->start == NULL) {
        return 0;
    }

    for (p = extensions->start; p < extensions->end; p = ext.next) {
        if (nxt_der_read(p, extensions->end, &ext) != NXT_OK
            || nxt_der_read(ext.start, ext.end, &oid) != NXT_OK)
        {
            return n;
        }

        if (oid.end - oid.start != 3 || memcmp(oid.start, san_oid, 3) != 0)
        {
            continue;
        }

        if (nxt_der_read(oid.next, ext.end, &el) != NXT_OK) {
            return n;
        }

        if (el.tag == 0x01) {  /* critical */
            if (nxt_der_read(el.next, ext.end, &el) != NXT_OK) {
                return n;
            }
        }

        if (nxt_der_read(el.start, el.end, &seq) != NXT_OK) {
            return n;
        }

        for (q = seq.start; q < seq.end && n < max; q = gn.next) {
            if (nxt_der_read(q, seq.end, &gn) != NXT_OK) {
                return n;
            }

            if (gn.tag == 0x82) {  /* [2] dNSName */
                names[n].start = gn.start;
                names[n].length = gn.end - gn.start;
                n++;
            }
        }
    }

    return n;
}


static nxt_int_t
nxt_der_key_type(nxt_str_t *der, u_char *buf, nxt_str_t *str)
{
    u_char     *p, *end, mask;
    size_t     bits;
    nxt_der_t  cert, tbs, el, spki, alg, oid, bs, seq, n;

    static const u_char  rsa_oid[] = { 0x2a, 0x86, 0x48, 0x86, 0xf7, 0x0d,
                                       0x01, 0x01, 0x01 };
    static const u_char  ec_oid[] = { 0x2a, 0x86, 0x48, 0xce, 0x3d, 0x02,
                                      0x01 };

    if (nxt_der_read(der->start, der->start + der->length, &cert) != NXT_OK
        || nxt_der_read(cert.start, cert.end, &tbs) != NXT_OK
        || nxt_der_read(tbs.start, tbs.end, &el) != NXT_OK)
    {
        return NXT_ERROR;
    }

    p = (el.tag == 0xa0) ? el.next : tbs.start;
    end = tbs.end;

    /* serialNumber, signature, issuer, validity, subject, then SPKI. */
    if (nxt_der_read(p, end, &el) != NXT_OK
        || nxt_der_read(el.next, end, &el) != NXT_OK
        || nxt_der_read(el.next, end, &el) != NXT_OK
        || nxt_der_read(el.next, end, &el) != NXT_OK
        || nxt_der_read(el.next, end, &el) != NXT_OK
        || nxt_der_read(el.next, end, &spki) != NXT_OK
        || nxt_der_read(spki.start, spki.end, &alg) != NXT_OK
        || nxt_der_read(alg.start, alg.end, &oid) != NXT_OK)
    {
        return NXT_ERROR;
    }

    if ((size_t) (oid.end - oid.start) == sizeof(ec_oid)
        && memcmp(oid.start, ec_oid, sizeof(ec_oid)) == 0)
    {
        nxt_str_set(str, "ECDH");
        return NXT_OK;
    }

    if ((size_t) (oid.end - oid.start) != sizeof(rsa_oid)
        || memcmp(oid.start, rsa_oid, sizeof(rsa_oid)) != 0)
    {
        return NXT_DECLINED;
    }

    /* BIT STRING: the unused bits, then RSAPublicKey { modulus, ... }. */
    if (nxt_der_read(alg.next, spki.end, &bs) != NXT_OK
        || bs.end - bs.start < 1
        || nxt_der_read(bs.start + 1, bs.end, &seq) != NXT_OK
        || nxt_der_read(seq.start, seq.end, &n) != NXT_OK)
    {
        return NXT_ERROR;
    }

    p = n.start;

    while (p < n.end && *p == 0) {
        p++;
    }

    if (p == n.end) {
        return NXT_ERROR;
    }

    bits = (n.end - p) * 8;

    for (mask = 0x80; !(*p & mask); mask >>= 1) {
        bits--;
    }

    str->start = buf;
    str->length = nxt_sprintf(buf, buf + 64, "RSA (%uz bits)", bits) - buf;

    return NXT_OK;
}


/* SHA-256 (FIPS 180-4), for the digest and the fingerprint. */

#define NXT_ROR32(x, n)  (((x) >> (n)) | ((x) << (32 - (n))))

static void
nxt_sha256_block(uint32_t *h, const u_char *p)
{
    uint32_t    a, b, c, d, e, f, g, k, t1, t2, w[64];
    nxt_uint_t  i;

    static const uint32_t  K[64] = {
        0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b,
        0x59f111f1, 0x923f82a4, 0xab1c5ed5, 0xd807aa98, 0x12835b01,
        0x243185be, 0x550c7dc3, 0x72be5d74, 0x80deb1fe, 0x9bdc06a7,
        0xc19bf174, 0xe49b69c1, 0xefbe4786, 0x0fc19dc6, 0x240ca1cc,
        0x2de92c6f, 0x4a7484aa, 0x5cb0a9dc, 0x76f988da, 0x983e5152,
        0xa831c66d, 0xb00327c8, 0xbf597fc7, 0xc6e00bf3, 0xd5a79147,
        0x06ca6351, 0x14292967, 0x27b70a85, 0x2e1b2138, 0x4d2c6dfc,
        0x53380d13, 0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85,
        0xa2bfe8a1, 0xa81a664b, 0xc24b8b70, 0xc76c51a3, 0xd192e819,
        0xd6990624, 0xf40e3585, 0x106aa070, 0x19a4c116, 0x1e376c08,
        0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a, 0x5b9cca4f,
        0x682e6ff3, 0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208,
        0x90befffa, 0xa4506ceb, 0xbef9a3f7, 0xc67178f2
    };

    for (i = 0; i < 16; i++) {
        w[i] = ((uint32_t) p[4 * i] << 24) | ((uint32_t) p[4 * i + 1] << 16)
               | ((uint32_t) p[4 * i + 2] << 8) | p[4 * i + 3];
    }

    for (i = 16; i < 64; i++) {
        t1 = NXT_ROR32(w[i - 2], 17) ^ NXT_ROR32(w[i - 2], 19)
             ^ (w[i - 2] >> 10);
        t2 = NXT_ROR32(w[i - 15], 7) ^ NXT_ROR32(w[i - 15], 18)
             ^ (w[i - 15] >> 3);
        w[i] = t1 + w[i - 7] + t2 + w[i - 16];
    }

    a = h[0]; b = h[1]; c = h[2]; d = h[3];
    e = h[4]; f = h[5]; g = h[6]; k = h[7];

    for (i = 0; i < 64; i++) {
        t1 = k + (NXT_ROR32(e, 6) ^ NXT_ROR32(e, 11) ^ NXT_ROR32(e, 25))
             + ((e & f) ^ (~e & g)) + K[i] + w[i];
        t2 = (NXT_ROR32(a, 2) ^ NXT_ROR32(a, 13) ^ NXT_ROR32(a, 22))
             + ((a & b) ^ (a & c) ^ (b & c));
        k = g; g = f; f = e; e = d + t1;
        d = c; c = b; b = a; a = t1 + t2;
    }

    h[0] += a; h[1] += b; h[2] += c; h[3] += d;
    h[4] += e; h[5] += f; h[6] += g; h[7] += k;
}


static void
nxt_sha256(const u_char *data, size_t len, u_char *digest)
{
    size_t      n;
    uint64_t    bits;
    uint32_t    h[8] = { 0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a,
                         0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19 };
    nxt_uint_t  i;
    u_char      block[64];

    bits = (uint64_t) len * 8;

    for (n = len; n >= 64; n -= 64, data += 64) {
        nxt_sha256_block(h, data);
    }

    nxt_memzero(block, 64);
    nxt_memcpy(block, data, n);
    block[n] = 0x80;

    if (n >= 56) {
        nxt_sha256_block(h, block);
        nxt_memzero(block, 64);
    }

    for (i = 0; i < 8; i++) {
        block[63 - i] = (u_char) (bits >> (8 * i));
    }

    nxt_sha256_block(h, block);

    for (i = 0; i < 8; i++) {
        digest[4 * i] = (u_char) (h[i] >> 24);
        digest[4 * i + 1] = (u_char) (h[i] >> 16);
        digest[4 * i + 2] = (u_char) (h[i] >> 8);
        digest[4 * i + 3] = (u_char) h[i];
    }
}
