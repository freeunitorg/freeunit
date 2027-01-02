
/*
 * Copyright (C) Igor Sysoev
 * Copyright (C) NGINX, Inc.
 */

#include <nxt_main.h>
#include <nxt_conf.h>

#define OPENSSL_SUPPRESS_DEPRECATED

#include <openssl/ssl.h>
#include <openssl/conf.h>
#include <openssl/err.h>
#include <openssl/rand.h>
#include <openssl/x509v3.h>
#include <openssl/bio.h>
#include <openssl/evp.h>

/*
 * The X509 name accessors were constified in stages, and not together:
 * X509_NAME_get_entry() and X509_NAME_ENTRY_get_data() took const arguments
 * from 1.1.0, but X509_NAME_get_index_by_NID() only from 3.0, and it is 4.0
 * that constified the values all three return.  Qualifying from 3.0 is what
 * satisfies every version at once -- an older header takes these pointers
 * non-const, and 4.0 hands them back const -- so the boundary is 3.0 rather
 * than the 1.1.0 the other guards in this file use.
 */

#if OPENSSL_VERSION_NUMBER >= 0x30000000L
#define NXT_X509_CONST  const
#else
#define NXT_X509_CONST
#endif


typedef struct {
    SSL               *session;
    nxt_conn_t        *conn;

    int               ssl_error;
    uint8_t           times;      /* 2 bits */
    uint8_t           handshake;  /* 1 bit  */

    nxt_tls_conf_t    *conf;
    nxt_buf_mem_t     buffer;
} nxt_openssl_conn_t;


#if (NXT_HAVE_OPENSSL_TLSEXT)

/*
 * OpenSSL 3.0 deprecated the HMAC_CTX flavour of the session ticket key
 * callback in favour of SSL_CTX_set_tlsext_ticket_key_evp_cb(), which hands
 * the callback an EVP_MAC_CTX instead.  The deprecation covers the
 * SSL_CTRL_SET_TLSEXT_TICKET_KEY_CB control behind the old registration
 * macro as well, so the feature guard has to follow the callback flavour:
 * once OpenSSL 5.0 drops the deprecated symbols, testing for the control
 * would silently turn Session Tickets off.
 */

#if OPENSSL_VERSION_NUMBER >= 0x30000000L

#include <openssl/core_names.h>
#include <openssl/params.h>

#define NXT_OPENSSL_TICKET_KEY_CB  1
typedef EVP_MAC_CTX  nxt_tls_ticket_mac_t;

#elif defined(SSL_CTRL_SET_TLSEXT_TICKET_KEY_CB)

#include <openssl/hmac.h>

#define NXT_OPENSSL_TICKET_KEY_CB  1
typedef HMAC_CTX     nxt_tls_ticket_mac_t;

#endif

#endif /* NXT_HAVE_OPENSSL_TLSEXT */


struct nxt_tls_ticket_s {
    u_char            name[16];
    u_char            hmac_key[32];
    u_char            aes_key[32];
    uint8_t           size;
};


typedef struct nxt_tls_ticket_ring_s  nxt_tls_ticket_ring_t;


struct nxt_tls_tickets_s {
    nxt_uint_t             count;

    /*
     * Key rotation, "ticket_lifetime": what the configuration asks of the
     * ring of its listener.  The ring gets it when the configuration is
     * first used, so a configuration that the router rejects changes nothing.
     */
    nxt_tls_ticket_ring_t  *ring;
    uint64_t               seq;       /* The order of the configurations. */
    uint64_t               lifetime;  /* Milliseconds. */
    uint64_t               time;      /* When the configuration was made. */

    nxt_tls_ticket_t       tickets[];
};


/*
 * Rotating ticket keys.  A ring belongs to a listener name, not to an
 * SSL_CTX: every reconfiguration builds new contexts, and the keys have to
 * outlive them.  The newest key issues tickets until it is one lifetime old.
 * Then a new key is generated, and the old one only decrypts, until it is
 * two lifetimes old.
 */

#define NXT_TLS_TICKET_RING_KEYS  16

typedef struct {
    nxt_tls_ticket_t           ticket;
    uint64_t                   born;        /* Monotonic milliseconds. */
    uint8_t                    configured;  /* 1 bit */
    /*
     * A configured key that left the configuration.  It still decrypts
     * until it ages out, but it no longer issues tickets.
     */
    uint8_t                    retired;     /* 1 bit */
} nxt_tls_ticket_ring_key_t;


struct nxt_tls_ticket_ring_s {
    nxt_tls_ticket_ring_t      *next;
    nxt_str_t                  listener;
    nxt_uint_t                 refs;

    /* The policy of the newest configuration that was used. */
    uint64_t                   seq;
    uint64_t                   lifetime;    /* Milliseconds. */

    /* The newest configuration of the ring; NULL after it is freed. */
    nxt_tls_tickets_t          *last;
    uint64_t                   last_seq;

    /*
     * The configuration lists keys, and nxt_tls_ticket_ring_issue() has not
     * warned yet that a generated key issues.  One warning for each
     * configuration.
     */
    uint8_t                    warn;        /* 1 bit */

    /* The key that was added last is first; only it issues tickets. */
    nxt_uint_t                 count;
    nxt_tls_ticket_ring_key_t  keys[NXT_TLS_TICKET_RING_KEYS];

    /*
     * The configured keys that are gone.  Such a key is not taken back
     * while the configuration lists it: its old tickets would work again.
     * The whole key is kept, because a new key can have the old name.  The
     * configuration that lists the key has it in memory as well, and a key
     * that leaves the configuration is wiped here too.
     */
    nxt_uint_t                 ndead;
    nxt_tls_ticket_t           dead[NXT_TLS_TICKET_KEYS_MAX];
};


typedef enum {
    NXT_OPENSSL_HANDSHAKE = 0,
    NXT_OPENSSL_READ,
    NXT_OPENSSL_WRITE,
    NXT_OPENSSL_SHUTDOWN,
} nxt_openssl_io_t;


/* What a digest in the session id context is the digest of. */

typedef enum {
    NXT_OPENSSL_SID_BUNDLE = 0,     /* The first certificate of a bundle. */
    NXT_OPENSSL_SID_CERTIFICATE,    /* One more certificate of the bundle. */
    NXT_OPENSSL_SID_CHAIN,
} nxt_openssl_sid_cert_t;


static nxt_int_t nxt_openssl_library_init(nxt_task_t *task);
static void nxt_openssl_library_free(nxt_task_t *task);
static nxt_int_t nxt_openssl_server_init(nxt_task_t *task, nxt_mp_t *mp,
    nxt_tls_init_t *tls_init, nxt_bool_t last);
static nxt_int_t nxt_openssl_chain_file(nxt_task_t *task, SSL_CTX *ctx,
    nxt_tls_conf_t *conf, nxt_mp_t *mp, nxt_bool_t single);
static nxt_int_t nxt_openssl_session_id_context(nxt_task_t *task,
    nxt_tls_conf_t *conf);
static nxt_int_t nxt_openssl_session_id_cert(EVP_MD_CTX *md, X509 *cert,
    nxt_openssl_sid_cert_t type);
#if (NXT_HAVE_OPENSSL_CONF_CMD)
static nxt_int_t nxt_ssl_conf_commands_check(nxt_task_t *task,
    nxt_tls_init_t *tls_init, nxt_mp_t *mp);
static nxt_int_t nxt_ssl_conf_commands(nxt_task_t *task, SSL_CTX *ctx,
    nxt_tls_init_t *tls_init, nxt_mp_t *mp);
static const char *nxt_ssl_conf_command_refusal(int ret);
static const char *nxt_ssl_conf_commands_bounds(SSL_CTX *ctx);
#endif
#if (NXT_HAVE_OPENSSL_TLSEXT)
static nxt_int_t nxt_tls_ticket_keys(nxt_task_t *task, SSL_CTX *ctx,
    nxt_tls_init_t *tls_init, nxt_mp_t *mp);
#ifdef NXT_OPENSSL_TICKET_KEY_CB
static int nxt_tls_ticket_key_callback(SSL *s, unsigned char *name,
    unsigned char *iv, EVP_CIPHER_CTX *ectx, nxt_tls_ticket_mac_t *hctx,
    int enc);
static int nxt_tls_ticket_crypt(nxt_conn_t *c, nxt_tls_ticket_t *ticket,
    nxt_uint_t count, nxt_bool_t renew, unsigned char *name,
    unsigned char *iv, EVP_CIPHER_CTX *ectx, nxt_tls_ticket_mac_t *hctx,
    int enc);
static nxt_int_t nxt_tls_ticket_ring_attach(nxt_task_t *task,
    nxt_tls_init_t *tls_init, nxt_tls_tickets_t *tickets);
static void nxt_tls_ticket_ring_release(nxt_tls_tickets_t *tickets);
static uint64_t nxt_tls_ticket_ring_lock(nxt_tls_tickets_t *tickets);
static void nxt_tls_ticket_ring_apply(nxt_tls_tickets_t *tickets,
    uint64_t now);
static nxt_bool_t nxt_tls_ticket_ring_has(nxt_tls_ticket_ring_t *ring,
    const nxt_tls_ticket_t *ticket);
static void nxt_tls_ticket_ring_prune(nxt_tls_ticket_ring_t *ring,
    uint64_t now);
static void nxt_tls_ticket_ring_push(nxt_tls_ticket_ring_t *ring,
    nxt_tls_ticket_t *ticket, uint64_t born, nxt_bool_t configured);
static void nxt_tls_ticket_ring_bury(nxt_tls_ticket_ring_t *ring,
    nxt_tls_ticket_ring_key_t *key);
static nxt_int_t nxt_tls_ticket_ring_issue(nxt_task_t *task,
    nxt_tls_tickets_t *tickets, nxt_tls_ticket_t *ticket);
static nxt_int_t nxt_tls_ticket_ring_find(nxt_tls_tickets_t *tickets,
    const u_char *name, nxt_tls_ticket_t *ticket, nxt_bool_t *renew);
#endif
#endif
static void nxt_ssl_session_cache(SSL_CTX *ctx, size_t cache_size,
    time_t timeout);
static nxt_uint_t nxt_openssl_cert_get_names(nxt_task_t *task, X509 *cert,
    nxt_tls_conf_t *conf, nxt_mp_t *mp);
static nxt_int_t nxt_openssl_name_text(NXT_X509_CONST X509_NAME *x509_name,
    int nid, nxt_str_t *str);
static nxt_int_t nxt_openssl_bundle_hash_test(nxt_lvlhsh_query_t *lhq,
    void *data);
static nxt_int_t nxt_openssl_bundle_hash_insert(nxt_task_t *task,
    nxt_lvlhsh_t *lvlhsh, nxt_tls_bundle_hash_item_t *item, nxt_mp_t * mp);
static nxt_int_t nxt_openssl_servername(SSL *s, int *ad, void *arg);
static nxt_tls_bundle_conf_t *nxt_openssl_find_ctx(nxt_tls_conf_t *conf,
    nxt_str_t *sn);
static void nxt_openssl_server_free(nxt_task_t *task, nxt_tls_conf_t *conf);
static void nxt_openssl_conn_init(nxt_task_t *task, nxt_tls_conf_t *conf,
    nxt_conn_t *c);
static void nxt_openssl_conn_handshake(nxt_task_t *task, void *obj, void *data);
static ssize_t nxt_openssl_conn_io_recvbuf(nxt_conn_t *c, nxt_buf_t *b);
static ssize_t nxt_openssl_conn_io_sendbuf(nxt_task_t *task, nxt_sendbuf_t *sb);
static ssize_t nxt_openssl_conn_io_send(nxt_task_t *task, nxt_sendbuf_t *sb,
    void *buf, size_t size);
static void nxt_openssl_conn_io_shutdown(nxt_task_t *task, void *obj,
    void *data);
static nxt_int_t nxt_openssl_conn_test_error(nxt_task_t *task, nxt_conn_t *c,
    int ret, nxt_err_t sys_err, nxt_openssl_io_t io);
static void nxt_openssl_conn_io_shutdown_timeout(nxt_task_t *task, void *obj,
    void *data);
static void nxt_cdecl nxt_openssl_conn_error(nxt_task_t *task,
    nxt_err_t err, const char *fmt, ...);
static nxt_uint_t nxt_openssl_log_error_level(nxt_err_t err);


static const uint32_t  nxt_openssl_compat[] = NXT_TLS_LIB_COMPAT;


const nxt_tls_lib_t  nxt_openssl_lib = {
    .version = NXT_TLS_LIB_VERSION,
    .compat_length = sizeof(nxt_openssl_compat),
    .compat = nxt_openssl_compat,

    .library_init = nxt_openssl_library_init,
    .library_free = nxt_openssl_library_free,

    .server_init = nxt_openssl_server_init,
    .server_free = nxt_openssl_server_free,

    .conn_init = nxt_openssl_conn_init,

    .cert_mem = nxt_openssl_cert_mem,
    .cert_fd = nxt_openssl_cert_fd,
    .cert_destroy = nxt_openssl_cert_destroy,
    .cert_digest = nxt_openssl_cert_digest,
    .cert_details = nxt_openssl_cert_details,
};


#if (NXT_TESTS)
nxt_uint_t  nxt_openssl_test_fail;
uint64_t    nxt_openssl_test_ticket_msec;
#endif


static nxt_conn_io_t  nxt_openssl_conn_io = {
    .read = nxt_conn_io_read,
    .recvbuf = nxt_openssl_conn_io_recvbuf,

    .write = nxt_conn_io_write,
    .sendbuf = nxt_openssl_conn_io_sendbuf,

    .shutdown = nxt_openssl_conn_io_shutdown,
};


static long  nxt_openssl_version;
static int   nxt_openssl_connection_index;

#ifdef NXT_OPENSSL_TICKET_KEY_CB
/* One lock for the list of the rings and for all that is in them. */
static nxt_thread_mutex_t     nxt_tls_ticket_ring_mutex =
                                  PTHREAD_MUTEX_INITIALIZER;
static nxt_tls_ticket_ring_t  *nxt_tls_ticket_rings;
#endif


static nxt_int_t
nxt_openssl_library_init(nxt_task_t *task)
{
    int  index;

    if (nxt_fast_path(nxt_openssl_version != 0)) {
        return NXT_OK;
    }

    OPENSSL_init_ssl(OPENSSL_INIT_LOAD_CONFIG, NULL);

    nxt_openssl_version = OpenSSL_version_num();

    nxt_log(task, NXT_LOG_INFO, "%s, %xl",
            OpenSSL_version(OPENSSL_VERSION), nxt_openssl_version);

#if (NXT_HAVE_TLS_MODULE)

    /*
     * If the process already has a library of the same name, the dynamic
     * linker gives that one to the module, whatever path the module names.
     */
    if ((nxt_openssl_version >> 20) < (OPENSSL_VERSION_NUMBER >> 20)) {
        nxt_log(task, NXT_LOG_WARN, "the TLS module was built with \"%s\", "
                "but runs with the older \"%s\"", OPENSSL_VERSION_TEXT,
                OpenSSL_version(OPENSSL_VERSION));
    }

#endif

    index = SSL_get_ex_new_index(0, NULL, NULL, NULL, NULL);

    if (index == -1) {
        nxt_openssl_log_error(task, NXT_LOG_ALERT,
                              "SSL_get_ex_new_index() failed");
        return NXT_ERROR;
    }

    nxt_openssl_connection_index = index;

    return NXT_OK;
}


static void
nxt_openssl_library_free(nxt_task_t *task)
{
}


static nxt_int_t
nxt_openssl_server_init(nxt_task_t *task, nxt_mp_t *mp,
    nxt_tls_init_t *tls_init, nxt_bool_t last)
{
    SSL_CTX                *ctx;
    const char             *ca_certificate;
    nxt_tls_conf_t         *conf;
    STACK_OF(X509_NAME)    *list;
    nxt_tls_bundle_conf_t  *bundle;

#if (NXT_HAVE_OPENSSL_CONF_CMD)
    if (tls_init->check) {
        return nxt_ssl_conf_commands_check(task, tls_init, mp);
    }
#endif

    conf = tls_init->conf;

    bundle = conf->bundle;
    nxt_assert(bundle != NULL);

    /* nxt_router_conf_error() frees the context of every bundle. */
    bundle->ctx = NULL;

    ctx = SSL_CTX_new(SSLv23_server_method());

#if (NXT_TESTS)
    if (nxt_openssl_test_fail == NXT_OPENSSL_TEST_FAIL_CTX_NEW) {
        SSL_CTX_free(ctx);
        ctx = NULL;
    }
#endif

    if (ctx == NULL) {
        nxt_openssl_log_error(task, NXT_LOG_ALERT, "SSL_CTX_new() failed");

        /* nxt_openssl_chain_file() does not run, so close the file here. */
        nxt_fd_close(bundle->chain_file);
        bundle->chain_file = -1;

        return NXT_ERROR;
    }

    bundle->ctx = ctx;

#ifdef SSL_OP_NO_RENEGOTIATION
    /* Renegration is not currently supported. */
    SSL_CTX_set_options(ctx, SSL_OP_NO_RENEGOTIATION);
#endif

#ifdef SSL_OP_NO_COMPRESSION
    /*
     * Disable gzip compression in OpenSSL 1.0.0,
     * this saves about 522K per connection.
     */
    SSL_CTX_set_options(ctx, SSL_OP_NO_COMPRESSION);
#endif

#ifdef SSL_OP_IGNORE_UNEXPECTED_EOF
    /* Request SSL_ERROR_ZERO_RETURN on EOF. */
    SSL_CTX_set_options(ctx, SSL_OP_IGNORE_UNEXPECTED_EOF);
#endif

#ifdef SSL_MODE_RELEASE_BUFFERS

    if (nxt_openssl_version >= 10001078) {
        /*
         * Allow to release read and write buffers in OpenSSL 1.0.0,
         * this saves about 34K per idle connection.  It is not safe
         * before OpenSSL 1.0.1h (CVE-2010-5298).
         */
        SSL_CTX_set_mode(ctx, SSL_MODE_RELEASE_BUFFERS);
    }

#endif

    if (nxt_openssl_chain_file(task, ctx, conf, mp,
                               last && bundle->next == NULL)
        != NXT_OK)
    {
        goto fail;
    }

/*
    key = conf->certificate_key;

    if (SSL_CTX_use_PrivateKey_file(ctx, key, SSL_FILETYPE_PEM) == 0) {
        nxt_openssl_log_error(task, NXT_LOG_ALERT,
                              "SSL_CTX_use_PrivateKey_file(\"%s\") failed",
                              key);
        goto fail;
    }
*/

    if (conf->ciphers) {  /* else use system crypto policy */
        if (SSL_CTX_set_cipher_list(ctx, conf->ciphers) == 0) {
            nxt_openssl_log_error(task, NXT_LOG_ALERT,
                              "SSL_CTX_set_cipher_list(\"%s\") failed",
                              conf->ciphers);
            goto fail;
        }
    }

#if (NXT_HAVE_OPENSSL_CONF_CMD)
    if (tls_init->conf_cmds != NULL
        && nxt_ssl_conf_commands(task, ctx, tls_init, mp) != NXT_OK)
    {
        goto fail;
    }
#endif

    nxt_ssl_session_cache(ctx, tls_init->cache_size, tls_init->timeout);

#if (NXT_HAVE_OPENSSL_TLSEXT)
    if (nxt_tls_ticket_keys(task, ctx, tls_init, mp) != NXT_OK) {
        goto fail;
    }
#endif

    SSL_CTX_set_options(ctx, SSL_OP_CIPHER_SERVER_PREFERENCE);

    if (conf->ca_certificate != NULL) {

        /* TODO: verify callback */
        SSL_CTX_set_verify(ctx, SSL_VERIFY_PEER, NULL);

        /* TODO: verify depth */
        SSL_CTX_set_verify_depth(ctx, 1);

        ca_certificate = conf->ca_certificate;

        if (SSL_CTX_load_verify_locations(ctx, ca_certificate, NULL) == 0) {
            nxt_openssl_log_error(task, NXT_LOG_ALERT,
                              "SSL_CTX_load_verify_locations(\"%s\") failed",
                              ca_certificate);
            goto fail;
        }

        list = SSL_load_client_CA_file(ca_certificate);

        if (list == NULL) {
            nxt_openssl_log_error(task, NXT_LOG_ALERT,
                              "SSL_load_client_CA_file(\"%s\") failed",
                              ca_certificate);
            goto fail;
        }

        /*
         * SSL_load_client_CA_file() in OpenSSL prior to 0.9.7h and
         * 0.9.8 versions always leaves an error in the error queue.
         */
        ERR_clear_error();

        SSL_CTX_set_client_CA_list(ctx, list);
    }

    if (last) {
        /* All bundles are linked, and their conf_commands are applied. */
        if (tls_init->sid_ctx_certificate
            && nxt_openssl_session_id_context(task, conf) != NXT_OK)
        {
            goto fail;
        }

        if (bundle->next != NULL) {
            SSL_CTX_set_tlsext_servername_callback(ctx, nxt_openssl_servername);
        }
    }

    return NXT_OK;

fail:

    SSL_CTX_free(ctx);

    /* nxt_router_conf_error() frees the contexts of the other bundles. */
    bundle->ctx = NULL;

#if (OPENSSL_VERSION_NUMBER >= 0x1010100fL \
     && OPENSSL_VERSION_NUMBER < 0x1010101fL)
    RAND_keep_random_devices_open(0);
#endif

    return NXT_ERROR;
}


static nxt_int_t
nxt_openssl_chain_file(nxt_task_t *task, SSL_CTX *ctx, nxt_tls_conf_t *conf,
    nxt_mp_t *mp, nxt_bool_t single)
{
    BIO                    *bio;
    X509                   *cert, *ca;
    long                   reason;
    EVP_PKEY               *key;
    nxt_int_t              ret;
    nxt_tls_bundle_conf_t  *bundle;

    ret = NXT_ERROR;
    cert = NULL;

    bundle = conf->bundle;

    bio = BIO_new(BIO_s_fd());

#if (NXT_TESTS)
    if (nxt_openssl_test_fail == NXT_OPENSSL_TEST_FAIL_BIO_NEW) {
        BIO_free(bio);
        bio = NULL;
    }
#endif

    if (bio == NULL) {
        /* No BIO owns the file yet, so close it here. */
        nxt_fd_close(bundle->chain_file);
        bundle->chain_file = -1;

        goto end;
    }

    /* The BIO owns the file now: BIO_free() below closes it. */
    BIO_set_fd(bio, bundle->chain_file, BIO_CLOSE);
    bundle->chain_file = -1;

    cert = PEM_read_bio_X509_AUX(bio, NULL, NULL, NULL);
    if (cert == NULL) {
        goto end;
    }

    if (SSL_CTX_use_certificate(ctx, cert) != 1) {
        goto end;
    }

    if (!single && nxt_openssl_cert_get_names(task, cert, conf, mp) != NXT_OK) {
        goto clean;
    }

    for ( ;; ) {
        ca = PEM_read_bio_X509(bio, NULL, NULL, NULL);

        if (ca == NULL) {
            reason = ERR_GET_REASON(ERR_peek_last_error());
            if (reason != PEM_R_NO_START_LINE) {
                goto end;
            }

            ERR_clear_error();
            break;
        }

        /*
         * Note that ca isn't freed if it was successfully added to the chain,
         * while the main certificate needs a X509_free() call, since
         * its reference count is increased by SSL_CTX_use_certificate().
         */
#ifdef SSL_CTX_add0_chain_cert
        if (SSL_CTX_add0_chain_cert(ctx, ca) != 1) {
#else
        if (SSL_CTX_add_extra_chain_cert(ctx, ca) != 1) {
#endif
            X509_free(ca);
            goto end;
        }
    }

    if (BIO_reset(bio) != 0) {
        goto end;
    }

    key = PEM_read_bio_PrivateKey(bio, NULL, NULL, NULL);
    if (key == NULL) {
        goto end;
    }

    if (SSL_CTX_use_PrivateKey(ctx, key) == 1
        && SSL_CTX_check_private_key(ctx) == 1)
    {
        ret = NXT_OK;
    }

    EVP_PKEY_free(key);

end:

    if (ret != NXT_OK) {
        nxt_openssl_log_error(task, NXT_LOG_ALERT,
                              "nxt_openssl_chain_file() failed");
    }

clean:

    BIO_free(bio);
    X509_free(cert);

    return ret;
}


/*
 * A resumed handshake has no certificate exchange, so a session must only be
 * resumed while the listener serves the certificates it was established with.
 * OpenSSL treats a session of another session id context as a cache miss and
 * does a full handshake.
 *
 * OpenSSL uses the context of the default bundle before the servername
 * callback selects another one, so every SSL_CTX of the listener gets the same
 * context: the SHA-256 digest, which is SSL_MAX_SID_CTX_LENGTH bytes, over the
 * digests of the certificates and their chains of all bundles in the order of
 * the configuration.  A byte before each digest says what it is, so the same
 * certificates in another arrangement make another context.
 *
 * The client certificate is not asked for in a resumed handshake either.  So
 * if the listener verifies clients, random bytes join the digest, and no
 * session outlives the configuration: the next one can have other CAs.
 */

static nxt_int_t
nxt_openssl_session_id_context(nxt_task_t *task, nxt_tls_conf_t *conf)
{
    int                     i;
    long                    more;
    SSL_CTX                 *ctx;
    EVP_MD_CTX              *md;
    nxt_bool_t              verify;
    unsigned int            len;
    unsigned char           digest[EVP_MAX_MD_SIZE];
    STACK_OF(X509)          *chain;
    nxt_tls_bundle_conf_t   *bundle;
    nxt_openssl_sid_cert_t  type;

    verify = 0;

    md = EVP_MD_CTX_new();

    if (md == NULL || EVP_DigestInit_ex(md, EVP_sha256(), NULL) != 1) {
        goto fail;
    }

    for (bundle = conf->bundle; bundle != NULL; bundle = bundle->next) {
        ctx = bundle->ctx;

        if (SSL_CTX_get_verify_mode(ctx) != SSL_VERIFY_NONE) {
            verify = 1;
        }

        /*
         * An SSL_CTX can serve a certificate of each key type: "Certificate"
         * in conf_commands replaces the one of the bundle or adds another.
         */
#ifdef SSL_CERT_SET_FIRST
        if (SSL_CTX_set_current_cert(ctx, SSL_CERT_SET_FIRST) != 1) {
            goto fail;
        }
#endif

        type = NXT_OPENSSL_SID_BUNDLE;

        do {
            if (nxt_openssl_session_id_cert(md, SSL_CTX_get0_certificate(ctx),
                                            type)
                != NXT_OK)
            {
                goto fail;
            }

            chain = NULL;

            if (SSL_CTX_get0_chain_certs(ctx, &chain) != 1) {
                goto fail;
            }

            /* sk_X509_num() of no chain is -1. */
            for (i = 0; i < sk_X509_num(chain); i++) {
                if (nxt_openssl_session_id_cert(md, sk_X509_value(chain, i),
                                                NXT_OPENSSL_SID_CHAIN)
                    != NXT_OK)
                {
                    goto fail;
                }
            }

            type = NXT_OPENSSL_SID_CERTIFICATE;

#ifdef SSL_CERT_SET_FIRST
            more = SSL_CTX_set_current_cert(ctx, SSL_CERT_SET_NEXT);
#else
            more = 0;
#endif
        } while (more == 1);
    }

    if (verify
        && (RAND_bytes(digest, 32) != 1
            || EVP_DigestUpdate(md, digest, 32) != 1))
    {
        goto fail;
    }

    if (EVP_DigestFinal_ex(md, digest, &len) != 1) {
        goto fail;
    }

    EVP_MD_CTX_free(md);

    len = nxt_min(len, SSL_MAX_SID_CTX_LENGTH);

    for (bundle = conf->bundle; bundle != NULL; bundle = bundle->next) {
        if (SSL_CTX_set_session_id_context(bundle->ctx, digest, len) != 1) {
            nxt_openssl_log_error(task, NXT_LOG_ALERT,
                                  "SSL_CTX_set_session_id_context() failed");
            return NXT_ERROR;
        }
    }

    return NXT_OK;

fail:

    nxt_openssl_log_error(task, NXT_LOG_ALERT,
                          "digest of the listener certificates failed");

    EVP_MD_CTX_free(md);

    return NXT_ERROR;
}


static nxt_int_t
nxt_openssl_session_id_cert(EVP_MD_CTX *md, X509 *cert,
    nxt_openssl_sid_cert_t type)
{
    u_char         tag;
    unsigned int   len;
    unsigned char  digest[EVP_MAX_MD_SIZE];

    tag = type;

    if (cert == NULL
        || X509_digest(cert, EVP_sha256(), digest, &len) != 1
        || EVP_DigestUpdate(md, &tag, 1) != 1
        || EVP_DigestUpdate(md, digest, len) != 1)
    {
        return NXT_ERROR;
    }

    return NXT_OK;
}


#if (NXT_HAVE_OPENSSL_CONF_CMD)

/* The dry run of nxt_tls_init_t.check: a scratch context, nothing is kept. */

static nxt_int_t
nxt_ssl_conf_commands_check(nxt_task_t *task, nxt_tls_init_t *tls_init,
    nxt_mp_t *mp)
{
    SSL_CTX    *ctx;
    nxt_int_t  ret;

    ctx = SSL_CTX_new(SSLv23_server_method());
    if (nxt_slow_path(ctx == NULL)) {
        nxt_openssl_log_error(task, NXT_LOG_ALERT, "SSL_CTX_new() failed");
        return NXT_ERROR;
    }

    ret = nxt_ssl_conf_commands(task, ctx, tls_init, mp);

    SSL_CTX_free(ctx);

    return ret;
}


static nxt_int_t
nxt_ssl_conf_commands(nxt_task_t *task, SSL_CTX *ctx, nxt_tls_init_t *tls_init,
    nxt_mp_t *mp)
{
    int               ret;
    char              *zcmd, *zvalue;
    uint32_t          index;
    nxt_int_t         rc;
    nxt_str_t         cmd, value;
    SSL_CONF_CTX      *cctx;
    nxt_conf_value_t  *conf, *member;

    rc = NXT_ERROR;
    conf = tls_init->conf_cmds;

    cctx = SSL_CONF_CTX_new();
    if (nxt_slow_path(cctx == NULL)) {
        nxt_openssl_log_error(task, NXT_LOG_ALERT,
                              "SSL_CONF_CTX_new() failed");
        return NXT_ERROR;
    }

    SSL_CONF_CTX_set_flags(cctx, SSL_CONF_FLAG_FILE
                                 | SSL_CONF_FLAG_SERVER
                                 | SSL_CONF_FLAG_CERTIFICATE
                                 | SSL_CONF_FLAG_SHOW_ERRORS);

    SSL_CONF_CTX_set_ssl_ctx(cctx, ctx);

    index = 0;

    for ( ;; ) {
        member = nxt_conf_next_object_member(conf, &cmd, &index);
        if (nxt_slow_path(member == NULL)) {
            break;
        }

        nxt_conf_get_string(member, &value);

        zcmd = nxt_str_cstrz(mp, &cmd);
        zvalue = nxt_str_cstrz(mp, &value);

        if (nxt_slow_path(zcmd == NULL || zvalue == NULL)) {
            goto fail;
        }

        if (tls_init->check) {
            /*
             * A file or a directory, and what OpenSSL attaches to the
             * certificate (ServerInfoFile), can only be judged with the
             * listener's files: the router applies them as before.
             */
            ret = SSL_CONF_cmd_value_type(cctx, zcmd);

            if (ret == SSL_CONF_TYPE_FILE || ret == SSL_CONF_TYPE_DIR) {
                continue;
            }

            /* The controller also parses certificates: drop old errors. */
            ERR_clear_error();
        }

        ret = SSL_CONF_cmd(cctx, zcmd, zvalue);

        if (tls_init->check) {
            /* The validation reports the refusal; nothing is logged. */
            tls_init->check_error = nxt_ssl_conf_command_refusal(ret);

            if (tls_init->check_error != NULL) {
                tls_init->check_name = cmd;
                rc = NXT_DECLINED;
                goto fail;
            }

            continue;
        }

        if (ret == -2) {
            nxt_openssl_log_error(task, NXT_LOG_ERR,
                                  "unknown command \"%s\" in "
                                  "\"conf_commands\" option", zcmd);
            goto fail;
        }

        if (ret <= 0) {
            nxt_openssl_log_error(task, NXT_LOG_ERR,
                                  "invalid value \"%s\" for command \"%s\" "
                                  "in \"conf_commands\" option",
                                  zvalue, zcmd);
            goto fail;
        }

        nxt_debug(task, "SSL_CONF_cmd(\"%s\", \"%s\")", zcmd, zvalue);
    }

    if (tls_init->check) {
        /* The bounds can come from several commands and from the system. */
        tls_init->check_error = nxt_ssl_conf_commands_bounds(ctx);

        if (tls_init->check_error != NULL) {
            nxt_str_null(&tls_init->check_name);
            rc = NXT_DECLINED;
            goto fail;
        }
    }

    if (SSL_CONF_CTX_finish(cctx) != 1) {
        nxt_openssl_log_error(task, NXT_LOG_ALERT,
                              "SSL_CONF_finish() failed");
        goto fail;
    }

    SSL_CONF_CTX_free(cctx);

    return NXT_OK;

fail:

    SSL_CONF_CTX_free(cctx);

    return rc;
}


/* Why the validation refuses the command OpenSSL was just given, or NULL. */

static const char *
nxt_ssl_conf_command_refusal(int ret)
{
    const char  *reason;

    if (ret > 0) {
        return NULL;
    }

    reason = ERR_reason_error_string(ERR_peek_error());

    ERR_clear_error();

    return (reason != NULL) ? reason : "invalid value";
}


/* Why the protocol bounds after all commands leave no version, or NULL. */

static const char *
nxt_ssl_conf_commands_bounds(SSL_CTX *ctx)
{
#ifdef SSL_CTRL_GET_MIN_PROTO_VERSION
    /* OpenSSL accepts this, and the listener then refuses every handshake. */
    if (SSL_CTX_get_max_proto_version(ctx) != 0
        && SSL_CTX_get_min_proto_version(ctx)
           > SSL_CTX_get_max_proto_version(ctx))
    {
        return "the minimum protocol version is above the maximum";
    }
#endif

    return NULL;
}

#endif

#if (NXT_HAVE_OPENSSL_TLSEXT)

static nxt_int_t
nxt_tls_ticket_keys(nxt_task_t *task, SSL_CTX *ctx, nxt_tls_init_t *tls_init,
    nxt_mp_t *mp)
{
    size_t             len;
    uint32_t           i;
    nxt_str_t          value;
    nxt_uint_t         count;
    nxt_conf_value_t   *member, *tickets_conf;
    nxt_tls_ticket_t   *ticket;
    nxt_tls_tickets_t  *tickets;
    u_char             buf[80];

    tickets_conf = tls_init->tickets_conf;

    if (tickets_conf == NULL) {
        goto no_ticket;
    }

    if (nxt_conf_type(tickets_conf) == NXT_CONF_BOOLEAN) {
        if (nxt_conf_get_boolean(tickets_conf) == 0) {
            goto no_ticket;
        }

        if (tls_init->ticket_lifetime == 0) {
            return NXT_OK;
        }

        /* Rotation with generated keys only. */
        count = 0;

    } else {
        count = nxt_conf_array_elements_count_or_1(tickets_conf);

        if (count == 0) {
            goto no_ticket;
        }
    }

#ifdef NXT_OPENSSL_TICKET_KEY_CB

    if (tls_init->conf->tickets != NULL) {
        /* Another certificate of the listener has set the keys up. */
        goto callback;
    }

    tickets = nxt_mp_zget(mp, sizeof(nxt_tls_tickets_t)
                              + count * sizeof(nxt_tls_ticket_t));
    if (nxt_slow_path(tickets == NULL)) {
        return NXT_ERROR;
    }

    tickets->count = count;
    tls_init->conf->tickets = tickets;
    i = 0;

    while (i < count) {
        ticket = &tickets->tickets[i];

        i++;

        member = nxt_conf_get_array_element_or_itself(tickets_conf, count - i);
        if (member == NULL) {
            break;
        }

        nxt_conf_get_string(member, &value);

        len = nxt_base64_decode(buf, value.start, value.length);

        nxt_memcpy(ticket->name, buf, 16);

        if (len == 48) {
            nxt_memcpy(ticket->aes_key, buf + 16, 16);
            nxt_memcpy(ticket->hmac_key, buf + 32, 16);
            ticket->size = 16;

        } else {
            nxt_memcpy(ticket->hmac_key, buf + 16, 32);
            nxt_memcpy(ticket->aes_key, buf + 48, 32);
            ticket->size = 32;
        }
    }

    if (tls_init->ticket_lifetime != 0
        && nxt_tls_ticket_ring_attach(task, tls_init, tickets) != NXT_OK)
    {
        return NXT_ERROR;
    }

callback:

#if OPENSSL_VERSION_NUMBER >= 0x30000000L
    if (SSL_CTX_set_tlsext_ticket_key_evp_cb(ctx, nxt_tls_ticket_key_callback)
        == 0)
#else
    if (SSL_CTX_set_tlsext_ticket_key_cb(ctx, nxt_tls_ticket_key_callback)
        == 0)
#endif
    {
        nxt_openssl_log_error(task, NXT_LOG_ALERT,
                      "Unit was built with Session Tickets support, however, "
                      "now it is linked dynamically to an OpenSSL library "
                      "which has no tlsext support, therefore Session Tickets "
                      "are not available");

        return NXT_ERROR;
    }

    return NXT_OK;

#else
    nxt_alert(task, "Setting custom session ticket keys is not supported with "
                    "this version of OpenSSL library");

    return NXT_ERROR;

#endif

no_ticket:

    SSL_CTX_set_options(ctx, SSL_OP_NO_TICKET);

    return NXT_OK;
}


#ifdef NXT_OPENSSL_TICKET_KEY_CB

static int
nxt_tls_ticket_key_callback(SSL *s, unsigned char *name, unsigned char *iv,
    EVP_CIPHER_CTX *ectx, nxt_tls_ticket_mac_t *hctx, int enc)
{
    int                 ret;
    nxt_bool_t          renew;
    nxt_conn_t          *c;
    nxt_tls_ticket_t    key;
    nxt_tls_tickets_t   *tickets;
    nxt_openssl_conn_t  *tls;

    c = SSL_get_ex_data(s, nxt_openssl_connection_index);

    if (nxt_slow_path(c == NULL)) {
        nxt_thread_log_alert("SSL_get_ex_data() failed");
        return -1;
    }

    tls = c->u.tls;
    tickets = tls->conf->tickets;

    if (tickets->ring == NULL) {
        return nxt_tls_ticket_crypt(c, tickets->tickets, tickets->count, 0,
                                    name, iv, ectx, hctx, enc);
    }

    /* The key is copied out of the ring under its lock. */

    renew = 0;

    if (enc == 1) {
        if (nxt_tls_ticket_ring_issue(c->socket.task, tickets, &key)
            != NXT_OK)
        {
            return -1;
        }

    } else {
        if (nxt_tls_ticket_ring_find(tickets, name, &key, &renew) != NXT_OK) {
            nxt_debug(c->socket.task,
                      "TLS session ticket decrypt, key not found");
            return 0;
        }

#ifdef TLS1_3_VERSION
        /* A TLS 1.3 client should use a ticket once: RFC 8446, C.4. */
        if (SSL_version(s) == TLS1_3_VERSION) {
            renew = 1;
        }
#endif
    }

    ret = nxt_tls_ticket_crypt(c, &key, 1, renew, name, iv, ectx, hctx, enc);

    OPENSSL_cleanse(&key, sizeof(nxt_tls_ticket_t));

    return ret;
}


/*
 * Sets up the cipher and the MAC of a ticket with ticket[0] to encrypt, or
 * with the one of "count" keys that has the name to decrypt.  The ticket is
 * renewed unless ticket[0] decrypts it and "renew" is not set.
 */

static int
nxt_tls_ticket_crypt(nxt_conn_t *c, nxt_tls_ticket_t *ticket, nxt_uint_t count,
    nxt_bool_t renew, unsigned char *name, unsigned char *iv,
    EVP_CIPHER_CTX *ectx, nxt_tls_ticket_mac_t *hctx, int enc)
{
    nxt_uint_t        i;
    const EVP_MD      *digest;
    const EVP_CIPHER  *cipher;
#if OPENSSL_VERSION_NUMBER >= 0x30000000L
    OSSL_PARAM        params[2];
#endif

    i = 0;

    if (enc == 1) {
        /* encrypt session ticket */

        nxt_debug(c->socket.task, "TLS session ticket encrypt");

        cipher = (ticket[0].size == 16) ? EVP_aes_128_cbc() : EVP_aes_256_cbc();

        if (RAND_bytes(iv, EVP_CIPHER_iv_length(cipher)) != 1) {
            nxt_openssl_log_error(c->socket.task, NXT_LOG_ALERT,
                                  "RAND_bytes() failed");
            return -1;
        }

        nxt_memcpy(name, ticket[0].name, 16);

        if (EVP_EncryptInit_ex(ectx, cipher, NULL, ticket[0].aes_key, iv) != 1)
        {
            nxt_openssl_log_error(c->socket.task, NXT_LOG_ALERT,
                                  "EVP_EncryptInit_ex() failed");
            return -1;
        }

    } else {
        /* decrypt session ticket */

        do {
            if (memcmp(name, ticket[i].name, 16) == 0) {
                goto found;
            }

        } while (++i < count);

        nxt_debug(c->socket.task, "TLS session ticket decrypt, key not found");

        return 0;

    found:

        nxt_debug(c->socket.task,
                  "TLS session ticket decrypt, key number: \"%d\"", i);

        enc = (i == 0 && !renew) ? 1 : 2 /* renew */;

        cipher = (ticket[i].size == 16) ? EVP_aes_128_cbc() : EVP_aes_256_cbc();

        if (EVP_DecryptInit_ex(ectx, cipher, NULL, ticket[i].aes_key, iv) != 1)
        {
            nxt_openssl_log_error(c->socket.task, NXT_LOG_ALERT,
                                  "EVP_DecryptInit_ex() failed");
            return -1;
        }
    }

#ifdef OPENSSL_NO_SHA256
    digest = EVP_sha1();
#else
    digest = EVP_sha256();
#endif

#if OPENSSL_VERSION_NUMBER >= 0x30000000L

    /*
     * The EVP_MAC_CTX handed to this callback is an already created HMAC
     * context; it only needs the digest and the key.  EVP_MAC_init() takes
     * both, so the key material, its length and the digest are exactly the
     * ones HMAC_Init_ex() used to be given, and the tag length still follows
     * from the digest.
     */

    params[0] = OSSL_PARAM_construct_utf8_string(OSSL_MAC_PARAM_DIGEST,
                                       (char *) EVP_MD_get0_name(digest), 0);
    params[1] = OSSL_PARAM_construct_end();

    if (EVP_MAC_init(hctx, ticket[i].hmac_key, ticket[i].size, params) != 1) {
        nxt_openssl_log_error(c->socket.task, NXT_LOG_ALERT,
                              "EVP_MAC_init() failed");
        return -1;
    }

#else

    if (HMAC_Init_ex(hctx, ticket[i].hmac_key, ticket[i].size, digest, NULL)
        != 1)
    {
        nxt_openssl_log_error(c->socket.task, NXT_LOG_ALERT,
                              "HMAC_Init_ex() failed");
        return -1;
    }

#endif

    return enc;
}


nxt_inline uint64_t
nxt_tls_ticket_ring_msec(void)
{
    nxt_monotonic_time_t  now;

#if (NXT_TESTS)
    if (nxt_openssl_test_ticket_msec != 0) {
        return nxt_openssl_test_ticket_msec;
    }
#endif

    nxt_monotonic_time(&now);

    return now.monotonic / 1000000;
}


/* A key that was born after "now" was read is new, not very old. */

nxt_inline uint64_t
nxt_tls_ticket_ring_age(nxt_tls_ticket_ring_key_t *key, uint64_t now)
{
    return (now > key->born) ? now - key->born : 0;
}


/*
 * The same key has the same secrets too, not only the name: a new key can be
 * listed under the name of an old one.  All members are bytes, so there is
 * no padding, and the unused bytes of a short key are zeros.
 */

nxt_inline nxt_bool_t
nxt_tls_ticket_same(const nxt_tls_ticket_t *a, const nxt_tls_ticket_t *b)
{
    return memcmp(a, b, sizeof(nxt_tls_ticket_t)) == 0;
}


nxt_inline nxt_bool_t
nxt_tls_ticket_configured(nxt_tls_tickets_t *tickets,
    const nxt_tls_ticket_t *ticket)
{
    nxt_uint_t  i;

    for (i = 0; i < tickets->count; i++) {
        if (nxt_tls_ticket_same(&tickets->tickets[i], ticket)) {
            return 1;
        }
    }

    return 0;
}


/* True if the configuration lists a key of the same name. */

nxt_inline nxt_bool_t
nxt_tls_ticket_name_taken(nxt_tls_tickets_t *tickets,
    const nxt_tls_ticket_t *ticket)
{
    nxt_uint_t  i;

    for (i = 0; i < tickets->count; i++) {
        if (memcmp(tickets->tickets[i].name, ticket->name, 16) == 0) {
            return 1;
        }
    }

    return 0;
}


/*
 * Gives the configuration a reference to the ring of its listener.  The
 * keys of the ring do not change here: see nxt_tls_ticket_ring_apply().
 *
 * Only the configuration right before this one hands its ring over.  An old
 * connection can hold an older ring, from before a configuration without the
 * listener or without "ticket_lifetime": its tickets do not work again.
 */

static nxt_int_t
nxt_tls_ticket_ring_attach(nxt_task_t *task, nxt_tls_init_t *tls_init,
    nxt_tls_tickets_t *tickets)
{
    nxt_str_t              *name;
    nxt_tls_ticket_ring_t  *ring;

    if (tickets->count > NXT_TLS_TICKET_KEYS_MAX) {
        /* The validation refuses it; "dead" has no room for more. */
        nxt_alert(task, "too many session ticket keys to rotate");
        return NXT_ERROR;
    }

    name = &tls_init->listener;

    nxt_thread_mutex_lock(&nxt_tls_ticket_ring_mutex);

    for (ring = nxt_tls_ticket_rings; ring != NULL; ring = ring->next) {
        if (ring->last_seq + 1 == tls_init->conf_seq
            && nxt_strstr_eq(&ring->listener, name))
        {
            break;
        }
    }

    if (ring == NULL) {
        ring = nxt_zalloc(sizeof(nxt_tls_ticket_ring_t) + name->length);
        if (nxt_slow_path(ring == NULL)) {
            nxt_thread_mutex_unlock(&nxt_tls_ticket_ring_mutex);
            return NXT_ERROR;
        }

        ring->listener.length = name->length;
        ring->listener.start = nxt_pointer_to(ring,
                                              sizeof(nxt_tls_ticket_ring_t));
        nxt_memcpy(ring->listener.start, name->start, name->length);

        ring->next = nxt_tls_ticket_rings;
        nxt_tls_ticket_rings = ring;
    }

    ring->refs++;

    tickets->ring = ring;
    tickets->seq = tls_init->conf_seq;
    tickets->lifetime = (uint64_t) tls_init->ticket_lifetime * 1000;
    tickets->time = nxt_tls_ticket_ring_msec();

    /*
     * The router frees a rejected configuration before it makes the next
     * one.  So the previous configuration that is not freed was applied,
     * and its policy reaches the ring now, also if it served no ticket.
     */
    if (ring->last != NULL) {
        nxt_tls_ticket_ring_apply(ring->last, tickets->time);
    }

    ring->last = tickets;
    ring->last_seq = tickets->seq;

    nxt_thread_mutex_unlock(&nxt_tls_ticket_ring_mutex);

    return NXT_OK;
}


static void
nxt_tls_ticket_ring_release(nxt_tls_tickets_t *tickets)
{
    nxt_tls_ticket_ring_t  *ring, **link;

    ring = tickets->ring;

    nxt_thread_mutex_lock(&nxt_tls_ticket_ring_mutex);

    if (ring->last == tickets) {
        ring->last = NULL;

        /*
         * If this configuration was rejected, the one before it is still in
         * effect.  If it was applied, one without the ring replaced it.
         */
        ring->last_seq = tickets->seq - 1;
    }

    if (--ring->refs == 0) {
        for (link = &nxt_tls_ticket_rings; *link != ring;
             link = &(*link)->next)
        {
            /* void */
        }

        *link = ring->next;

        OPENSSL_cleanse(ring->keys, sizeof(ring->keys));
        OPENSSL_cleanse(ring->dead, sizeof(ring->dead));
        nxt_free(ring);
    }

    nxt_thread_mutex_unlock(&nxt_tls_ticket_ring_mutex);
}


/*
 * Locks the rings and brings the ring of the configuration up to date.  The
 * clock is read under the lock, so no key in the ring is born after "now".
 *
 * "tickets" is the configuration of the connection, from the start of its
 * handshake.  The router does not tell this code when it installs a new
 * configuration, so the ring takes the policy of a configuration only at its
 * first ticket operation, or when the next configuration is made.  Until
 * then a handshake that started under the old configuration finishes under
 * the old lifetime: it can resume a ticket that a new, shorter lifetime
 * would refuse, or prune a key that a new, longer lifetime would keep (one
 * more full handshake).  The window closes at the first ticket operation of
 * the new configuration.
 */

static uint64_t
nxt_tls_ticket_ring_lock(nxt_tls_tickets_t *tickets)
{
    uint64_t  now;

    nxt_thread_mutex_lock(&nxt_tls_ticket_ring_mutex);

    now = nxt_tls_ticket_ring_msec();

    nxt_tls_ticket_ring_apply(tickets, now);
    nxt_tls_ticket_ring_prune(tickets->ring, now);

    return now;
}


/*
 * Makes the policy of a configuration the policy of its ring, unless a newer
 * configuration has done so: the lifetime, and the configured keys the ring
 * does not have.  A new key is born at the time of its configuration.  This
 * runs when the configuration is used, or when the next one is made, and
 * not when it is made, because the router can still reject it then.
 */

static void
nxt_tls_ticket_ring_apply(nxt_tls_tickets_t *tickets, uint64_t now)
{
    nxt_bool_t                 configured;
    nxt_uint_t                 i, n;
    nxt_tls_ticket_t           *ticket;
    nxt_tls_ticket_ring_t      *ring;
    nxt_tls_ticket_ring_key_t  *key, front;

    ring = tickets->ring;

    if (tickets->seq <= ring->seq) {
        return;
    }

    /*
     * What had expired by the old lifetime when the configuration was made
     * does not get a new one.  A key that was alive then gets the new
     * lifetime, also if no handshake came between the configuration and
     * now: the router has applied the configuration since, it only did not
     * serve a ticket with it yet.  nxt_tls_ticket_ring_lock() prunes by
     * the new lifetime after this.
     */
    nxt_tls_ticket_ring_prune(ring, nxt_min(tickets->time, now));

    ring->seq = tickets->seq;
    ring->lifetime = tickets->lifetime;
    ring->warn = (tickets->count != 0);

    /* A dead key that left the configuration is forgotten. */

    n = 0;

    for (i = 0; i < ring->ndead; i++) {
        if (nxt_tls_ticket_configured(tickets, &ring->dead[i])) {
            ring->dead[n++] = ring->dead[i];
        }
    }

    OPENSSL_cleanse(&ring->dead[n],
                    (ring->ndead - n) * sizeof(nxt_tls_ticket_t));
    ring->ndead = n;

    /*
     * A ticket carries only the name of its key.  So an old key whose name
     * the configuration gives to a new one is dropped: a name stands for
     * one key, and which one does not depend on the order in the ring.
     */

    n = 0;

    for (i = 0; i < ring->count; i++) {
        key = &ring->keys[i];

        configured = nxt_tls_ticket_configured(tickets, &key->ticket);

        if (!configured && nxt_tls_ticket_name_taken(tickets, &key->ticket)) {
            OPENSSL_cleanse(key, sizeof(nxt_tls_ticket_ring_key_t));
            continue;
        }

        /* A generated key was never configured, so it is never retired. */
        key->retired = !configured && (key->configured || key->retired);
        key->configured = configured;

        if (n != i) {
            ring->keys[n] = *key;
            OPENSSL_cleanse(key, sizeof(nxt_tls_ticket_ring_key_t));
        }

        n++;
    }

    ring->count = n;

    /* tickets[0] is the newest configured key: it is added last. */

    for (i = tickets->count; i != 0; i--) {
        ticket = &tickets->tickets[i - 1];

        if (!nxt_tls_ticket_ring_has(ring, ticket)) {
            nxt_tls_ticket_ring_push(ring, ticket, tickets->time, 1);
        }
    }

    /*
     * The configuration names the key that issues: its last "tickets"
     * element, tickets[0].  A key the ring has already stays where it is
     * above, so after a reorder, or after the issuing key left the
     * configuration, another key would still issue.  So the named key moves
     * to the front, with its own birth time, if it can still issue.  If it
     * is too old, the key at the front issues, unless it is retired; then
     * nxt_tls_ticket_ring_issue() generates one.
     */

    if (tickets->count == 0) {
        return;
    }

    for (i = 1; i < ring->count; i++) {
        key = &ring->keys[i];

        if (!nxt_tls_ticket_same(&key->ticket, &tickets->tickets[0])) {
            continue;
        }

        if (nxt_tls_ticket_ring_age(key, now) < ring->lifetime) {
            front = *key;

            nxt_memmove(ring->keys + 1, ring->keys,
                        i * sizeof(nxt_tls_ticket_ring_key_t));

            ring->keys[0] = front;
            OPENSSL_cleanse(&front, sizeof(nxt_tls_ticket_ring_key_t));
        }

        break;
    }
}


/* True if the ring has the key, alive or dead. */

static nxt_bool_t
nxt_tls_ticket_ring_has(nxt_tls_ticket_ring_t *ring,
    const nxt_tls_ticket_t *ticket)
{
    nxt_uint_t  i;

    for (i = 0; i < ring->count; i++) {
        if (nxt_tls_ticket_same(&ring->keys[i].ticket, ticket)) {
            return 1;
        }
    }

    for (i = 0; i < ring->ndead; i++) {
        if (nxt_tls_ticket_same(&ring->dead[i], ticket)) {
            return 1;
        }
    }

    return 0;
}


/* Drops the keys that are two lifetimes old. */

static void
nxt_tls_ticket_ring_prune(nxt_tls_ticket_ring_t *ring, uint64_t now)
{
    nxt_uint_t                 i, n;
    nxt_tls_ticket_ring_key_t  *key;

    n = 0;

    for (i = 0; i < ring->count; i++) {
        key = &ring->keys[i];

        if (nxt_tls_ticket_ring_age(key, now) >= 2 * ring->lifetime) {
            nxt_tls_ticket_ring_bury(ring, key);
            continue;
        }

        if (n != i) {
            ring->keys[n] = *key;
            OPENSSL_cleanse(key, sizeof(nxt_tls_ticket_ring_key_t));
        }

        n++;
    }

    ring->count = n;
}


static void
nxt_tls_ticket_ring_push(nxt_tls_ticket_ring_t *ring, nxt_tls_ticket_t *ticket,
    uint64_t born, nxt_bool_t configured)
{
    nxt_uint_t                 i, n;
    nxt_tls_ticket_ring_key_t  *key;

    if (ring->count == NXT_TLS_TICKET_RING_KEYS) {
        /*
         * The oldest key that the configuration does not list gives way;
         * its tickets get a full handshake.  There is one: at most
         * NXT_TLS_TICKET_KEYS_MAX keys are listed.
         */
        i = 0;

        for (n = 1; n < NXT_TLS_TICKET_RING_KEYS; n++) {
            key = &ring->keys[n];

            if (!key->configured
                && (ring->keys[i].configured
                    || key->born <= ring->keys[i].born))
            {
                i = n;
            }
        }

        nxt_tls_ticket_ring_bury(ring, &ring->keys[i]);

        ring->count--;

        nxt_memmove(&ring->keys[i], &ring->keys[i + 1],
                    (ring->count - i) * sizeof(nxt_tls_ticket_ring_key_t));
    }

    key = ring->keys;

    nxt_memmove(key + 1, key,
                ring->count * sizeof(nxt_tls_ticket_ring_key_t));

    key->ticket = *ticket;
    key->born = born;
    key->configured = configured;
    key->retired = 0;

    ring->count++;
}


/* Wipes a key.  A copy of a configured key is kept: see "dead". */

static void
nxt_tls_ticket_ring_bury(nxt_tls_ticket_ring_t *ring,
    nxt_tls_ticket_ring_key_t *key)
{
    if (key->configured && ring->ndead < NXT_TLS_TICKET_KEYS_MAX) {
        ring->dead[ring->ndead++] = key->ticket;
    }

    OPENSSL_cleanse(key, sizeof(nxt_tls_ticket_ring_key_t));
}


/* Copies out the key that issues tickets now, generating one if needed. */

static nxt_int_t
nxt_tls_ticket_ring_issue(nxt_task_t *task, nxt_tls_tickets_t *tickets,
    nxt_tls_ticket_t *ticket)
{
    uint64_t               now;
    nxt_int_t              ret;
    nxt_bool_t             stale;
    nxt_tls_ticket_ring_t  *ring;

    ret = NXT_OK;
    stale = 0;
    ring = tickets->ring;

    now = nxt_tls_ticket_ring_lock(tickets);

    if (ring->count == 0
        || ring->keys[0].retired
        || nxt_tls_ticket_ring_age(ring->keys, now) >= ring->lifetime)
    {
        ticket->size = 32;

        if (RAND_bytes(ticket->name, 16) == 1
            && RAND_bytes(ticket->hmac_key, 32) == 1
            && RAND_bytes(ticket->aes_key, 32) == 1)
        {
            nxt_tls_ticket_ring_push(ring, ticket, now, 0);

        } else {
            ret = NXT_ERROR;
        }
    }

    if (nxt_fast_path(ret == NXT_OK)) {
        *ticket = ring->keys[0].ticket;

        if (!ring->keys[0].configured) {
            stale = ring->warn;
            ring->warn = 0;
        }
    }

    nxt_thread_mutex_unlock(&nxt_tls_ticket_ring_mutex);

    if (nxt_slow_path(ret != NXT_OK)) {
        OPENSSL_cleanse(ticket, sizeof(nxt_tls_ticket_t));

        nxt_openssl_log_error(task, NXT_LOG_ALERT, "RAND_bytes() failed");
        return NXT_ERROR;
    }

    if (stale) {
        nxt_log(task, NXT_LOG_WARN, "listener \"%V\": the newest configured "
                "TLS session ticket key is too old to issue tickets, a "
                "generated key issues them until a new key is configured",
                &ring->listener);
    }

    return NXT_OK;
}


/*
 * Copies out the key of the name if the ring still has it.  "renew" is set
 * if the key no longer issues: the client then gets a ticket of the newest
 * key along with the resumed session.
 */

static nxt_int_t
nxt_tls_ticket_ring_find(nxt_tls_tickets_t *tickets, const u_char *name,
    nxt_tls_ticket_t *ticket, nxt_bool_t *renew)
{
    uint64_t                   now;
    nxt_int_t                  ret;
    nxt_uint_t                 i;
    nxt_tls_ticket_ring_t      *ring;
    nxt_tls_ticket_ring_key_t  *key;

    ret = NXT_DECLINED;
    ring = tickets->ring;

    now = nxt_tls_ticket_ring_lock(tickets);

    for (i = 0; i < ring->count; i++) {
        key = &ring->keys[i];

        if (memcmp(name, key->ticket.name, 16) == 0) {
            *ticket = key->ticket;
            *renew = (i != 0 || key->retired
                      || nxt_tls_ticket_ring_age(key, now) >= ring->lifetime);

            ret = NXT_OK;
            break;
        }
    }

    nxt_thread_mutex_unlock(&nxt_tls_ticket_ring_mutex);

    return ret;
}


#if (NXT_TESTS)

nxt_int_t
nxt_openssl_test_ticket_key(nxt_task_t *task, nxt_tls_conf_t *conf,
    u_char *name, nxt_bool_t issue)
{
    nxt_int_t         ret;
    nxt_bool_t        renew;
    nxt_tls_ticket_t  ticket;

    if (issue) {
        ret = nxt_tls_ticket_ring_issue(task, conf->tickets, &ticket);

        if (ret == NXT_OK) {
            nxt_memcpy(name, ticket.name, 16);
        }

        return ret;
    }

    ret = nxt_tls_ticket_ring_find(conf->tickets, name, &ticket, &renew);

    return (ret == NXT_OK && renew) ? NXT_AGAIN : ret;
}

#endif

#endif /* NXT_OPENSSL_TICKET_KEY_CB */

#endif /* NXT_HAVE_OPENSSL_TLSEXT */


static void
nxt_ssl_session_cache(SSL_CTX *ctx, size_t cache_size, time_t timeout)
{
    /* Session tickets have this timeout too, also without the cache. */
    SSL_CTX_set_timeout(ctx, (long) timeout);

    if (cache_size == 0) {
        SSL_CTX_set_session_cache_mode(ctx, SSL_SESS_CACHE_OFF);
        return;
    }

    SSL_CTX_set_session_cache_mode(ctx, SSL_SESS_CACHE_SERVER);

    SSL_CTX_sess_set_cache_size(ctx, cache_size);
}


static nxt_uint_t
nxt_openssl_cert_get_names(nxt_task_t *task, X509 *cert, nxt_tls_conf_t *conf,
    nxt_mp_t *mp)
{
    nxt_str_t                   domain, str;
    NXT_X509_CONST              X509_NAME     *x509_name;
    nxt_uint_t                  i, n;
    GENERAL_NAME                *name;
    nxt_tls_bundle_conf_t       *bundle;
    STACK_OF(GENERAL_NAME)      *alt_names;
    nxt_tls_bundle_hash_item_t  *item;

    bundle = conf->bundle;

    alt_names = X509_get_ext_d2i(cert, NID_subject_alt_name, NULL, NULL);

    if (alt_names != NULL) {
        n = sk_GENERAL_NAME_num(alt_names);

        for (i = 0; i != n; i++) {
            name = sk_GENERAL_NAME_value(alt_names, i);

            if (name->type != GEN_DNS) {
                continue;
            }

            str.length = ASN1_STRING_length(name->d.dNSName);
            str.start = (u_char *) ASN1_STRING_get0_data(name->d.dNSName);

            domain.start = nxt_mp_nget(mp, str.length);
            if (nxt_slow_path(domain.start == NULL)) {
                goto fail;
            }

            domain.length = str.length;
            nxt_memcpy_lowcase(domain.start, str.start, str.length);

            item = nxt_mp_get(mp, sizeof(nxt_tls_bundle_hash_item_t));
            if (nxt_slow_path(item == NULL)) {
                goto fail;
            }

            item->name = domain;
            item->bundle = bundle;

            if (nxt_openssl_bundle_hash_insert(task, &conf->bundle_hash,
                                               item, mp)
                == NXT_ERROR)
            {
                goto fail;
            }
        }

        sk_GENERAL_NAME_pop_free(alt_names, GENERAL_NAME_free);

    } else {
        x509_name = X509_get_subject_name(cert);

        if (nxt_openssl_name_text(x509_name, NID_commonName, &str) != NXT_OK
            || str.length == 0)
        {
            nxt_log(task, NXT_LOG_WARN, "certificate \"%V\" has neither "
                    "Subject Alternative Name nor Common Name", &bundle->name);
            return NXT_OK;
        }

        domain.start = nxt_mp_nget(mp, str.length);
        if (nxt_slow_path(domain.start == NULL)) {
            return NXT_ERROR;
        }

        domain.length = str.length;
        nxt_memcpy_lowcase(domain.start, str.start, str.length);

        item = nxt_mp_get(mp, sizeof(nxt_tls_bundle_hash_item_t));
        if (nxt_slow_path(item == NULL)) {
            return NXT_ERROR;
        }

        item->name = domain;
        item->bundle = bundle;

        if (nxt_openssl_bundle_hash_insert(task, &conf->bundle_hash, item,
                                           mp)
            == NXT_ERROR)
        {
            return NXT_ERROR;
        }
    }

    return NXT_OK;

fail:

    sk_GENERAL_NAME_pop_free(alt_names, GENERAL_NAME_free);

    return NXT_ERROR;
}


/*
 * Return the raw contents of the first entry of x509_name that carries nid,
 * or NXT_DECLINED if there is none.
 *
 * This replaces X509_NAME_get_text_by_NID(), deprecated in OpenSSL 4.0.  The
 * only property of that function the callers ever used was "the bytes of the
 * first matching entry, verbatim", which is what the entry accessors give
 * directly and without the copy: the returned string points into the
 * certificate and stays valid for as long as it does.
 *
 * The bytes are not NUL terminated and, exactly as before, may contain
 * embedded NULs -- the callers must keep handling them with an explicit
 * length and never as a C string.
 */

static nxt_int_t
nxt_openssl_name_text(NXT_X509_CONST X509_NAME *x509_name, int nid,
    nxt_str_t *str)
{
    int             i, len;
    NXT_X509_CONST  ASN1_STRING      *data;
    NXT_X509_CONST  X509_NAME_ENTRY  *entry;

    i = X509_NAME_get_index_by_NID(x509_name, nid, -1);
    if (i < 0) {
        return NXT_DECLINED;
    }

    entry = X509_NAME_get_entry(x509_name, i);
    if (nxt_slow_path(entry == NULL)) {
        return NXT_DECLINED;
    }

    data = X509_NAME_ENTRY_get_data(entry);

    len = ASN1_STRING_length(data);
    if (nxt_slow_path(len < 0)) {
        return NXT_DECLINED;
    }

    str->length = len;
    str->start = (u_char *) ASN1_STRING_get0_data(data);

    return NXT_OK;
}


static const nxt_lvlhsh_proto_t  nxt_openssl_bundle_hash_proto
    nxt_aligned(64) =
{
    NXT_LVLHSH_DEFAULT,
    nxt_openssl_bundle_hash_test,
    nxt_mp_lvlhsh_alloc,
    nxt_mp_lvlhsh_free,
};


static nxt_int_t
nxt_openssl_bundle_hash_test(nxt_lvlhsh_query_t *lhq, void *data)
{
    nxt_tls_bundle_hash_item_t  *item;

    item = data;

    return nxt_strstr_eq(&lhq->key, &item->name) ? NXT_OK : NXT_DECLINED;
}


static nxt_int_t
nxt_openssl_bundle_hash_insert(nxt_task_t *task, nxt_lvlhsh_t *lvlhsh,
    nxt_tls_bundle_hash_item_t *item, nxt_mp_t *mp)
{
    nxt_str_t                   str;
    nxt_int_t                   ret;
    nxt_lvlhsh_query_t          lhq;
    nxt_tls_bundle_hash_item_t  *old;

    str = item->name;

    if (item->name.length > 0 && item->name.start[0] == '*') {
        item->name.start++;
        item->name.length--;

        if (item->name.length == 0 || item->name.start[0] != '.') {
            nxt_log(task, NXT_LOG_WARN, "ignored invalid name \"%V\" "
                    "in certificate \"%V\": missing \".\" "
                    "after wildcard symbol", &str, &item->bundle->name);
            return NXT_OK;
        }
    }

    lhq.pool = mp;
    lhq.key = item->name;
    lhq.value = item;
    lhq.proto = &nxt_openssl_bundle_hash_proto;
    lhq.replace = 0;
    lhq.key_hash = nxt_murmur_hash2(item->name.start, item->name.length);

    ret = nxt_lvlhsh_insert(lvlhsh, &lhq);
    if (nxt_fast_path(ret == NXT_OK)) {
        nxt_debug(task, "name \"%V\" for certificate \"%V\" is inserted",
                  &str, &item->bundle->name);
        return NXT_OK;
    }

    if (nxt_fast_path(ret == NXT_DECLINED)) {
        old = lhq.value;
        if (old->bundle != item->bundle) {
            nxt_log(task, NXT_LOG_WARN, "ignored duplicate name \"%V\" "
                    "in certificate \"%V\", identical name appears in \"%V\"",
                    &str, &old->bundle->name, &item->bundle->name);

            old->bundle = item->bundle;
        }

        return NXT_OK;
    }

    return NXT_ERROR;
}


static nxt_int_t
nxt_openssl_servername(SSL *s, int *ad, void *arg)
{
    nxt_str_t              str;
    nxt_uint_t             i;
    nxt_conn_t             *c;
    const char             *servername;
    nxt_tls_conf_t         *conf;
    nxt_openssl_conn_t     *tls;
    nxt_tls_bundle_conf_t  *bundle;

    c = SSL_get_ex_data(s, nxt_openssl_connection_index);

    if (nxt_slow_path(c == NULL)) {
        nxt_thread_log_alert("SSL_get_ex_data() failed");
        return SSL_TLSEXT_ERR_ALERT_FATAL;
    }

    servername = SSL_get_servername(s, TLSEXT_NAMETYPE_host_name);

    if (servername == NULL) {
        nxt_debug(c->socket.task, "SSL_get_servername(): NULL");
        goto done;
    }

    str.length = nxt_strlen(servername);
    if (str.length == 0) {
        nxt_debug(c->socket.task, "SSL_get_servername(): \"\" is empty");
        goto done;
    }

    if (servername[0] == '.') {
        nxt_debug(c->socket.task, "ignored the server name \"%s\": "
                                  "leading \".\"", servername);
        goto done;
    }

    nxt_debug(c->socket.task, "tls with servername \"%s\"", servername);

    str.start = nxt_mp_nget(c->mem_pool, str.length);
    if (nxt_slow_path(str.start == NULL)) {
        return SSL_TLSEXT_ERR_ALERT_FATAL;
    }

    nxt_memcpy_lowcase(str.start, (const u_char *) servername, str.length);

    tls = c->u.tls;
    conf = tls->conf;

    bundle = nxt_openssl_find_ctx(conf, &str);

    if (bundle == NULL) {
        for (i = 1; i < str.length; i++) {
            if (str.start[i] == '.') {
                str.start += i;
                str.length -= i;

                bundle = nxt_openssl_find_ctx(conf, &str);
                break;
            }
        }
    }

    if (bundle != NULL) {
        nxt_debug(c->socket.task, "new tls context found for \"%V\": \"%V\" "
                                  "(old: \"%V\")", &str, &bundle->name,
                                  &conf->bundle->name);

        if (bundle != conf->bundle) {
            if (SSL_set_SSL_CTX(s, bundle->ctx) == NULL) {
                nxt_openssl_log_error(c->socket.task, NXT_LOG_ALERT,
                                      "SSL_set_SSL_CTX() failed");

                return SSL_TLSEXT_ERR_ALERT_FATAL;
            }
        }
    }

done:

    return SSL_TLSEXT_ERR_OK;
}


static nxt_tls_bundle_conf_t *
nxt_openssl_find_ctx(nxt_tls_conf_t *conf, nxt_str_t *sn)
{
    nxt_int_t                   ret;
    nxt_lvlhsh_query_t          lhq;
    nxt_tls_bundle_hash_item_t  *item;

    lhq.key_hash = nxt_murmur_hash2(sn->start, sn->length);
    lhq.key = *sn;
    lhq.proto = &nxt_openssl_bundle_hash_proto;

    ret = nxt_lvlhsh_find(&conf->bundle_hash, &lhq);
    if (ret != NXT_OK) {
        return NULL;
    }

    item = lhq.value;

    return item->bundle;
}


static void
nxt_openssl_server_free(nxt_task_t *task, nxt_tls_conf_t *conf)
{
    nxt_tls_bundle_conf_t  *bundle;

    bundle = conf->bundle;
    nxt_assert(bundle != NULL);

    do {
        SSL_CTX_free(bundle->ctx);
        bundle = bundle->next;
    } while (bundle != NULL);

    if (conf->tickets) {
#ifdef NXT_OPENSSL_TICKET_KEY_CB
        /* First: until then the ring can take keys from ring->last. */
        if (conf->tickets->ring != NULL) {
            nxt_tls_ticket_ring_release(conf->tickets);
            conf->tickets->ring = NULL;
        }
#endif

        nxt_memzero(conf->tickets->tickets,
                    conf->tickets->count * sizeof(nxt_tls_ticket_t));
    }

#if (OPENSSL_VERSION_NUMBER >= 0x1010100fL \
     && OPENSSL_VERSION_NUMBER < 0x1010101fL)
    RAND_keep_random_devices_open(0);
#endif
}


static void
nxt_openssl_conn_init(nxt_task_t *task, nxt_tls_conf_t *conf, nxt_conn_t *c)
{
    int                 ret;
    SSL                 *s;
    SSL_CTX             *ctx;
    nxt_openssl_conn_t  *tls;

    nxt_log_debug(c->socket.log, "openssl conn init");

    tls = nxt_mp_zget(c->mem_pool, sizeof(nxt_openssl_conn_t));
    if (tls == NULL) {
        goto fail;
    }

    c->u.tls = tls;
    nxt_buf_mem_set_size(&tls->buffer, conf->buffer_size);

    ctx = conf->bundle->ctx;

    s = SSL_new(ctx);
    if (s == NULL) {
        nxt_openssl_log_error(task, NXT_LOG_ALERT, "SSL_new() failed");
        goto fail;
    }

    tls->session = s;
    /* To pass TLS config to the nxt_openssl_servername() callback. */
    tls->conf = conf;
    tls->conn = c;

    ret = SSL_set_fd(s, c->socket.fd);

    if (ret == 0) {
        nxt_openssl_log_error(task, NXT_LOG_ALERT, "SSL_set_fd(%d) failed",
                              c->socket.fd);
        goto fail;
    }

    SSL_set_accept_state(s);

    if (SSL_set_ex_data(s, nxt_openssl_connection_index, c) == 0) {
        nxt_openssl_log_error(task, NXT_LOG_ALERT, "SSL_set_ex_data() failed");
        goto fail;
    }

    c->io = &nxt_openssl_conn_io;
    c->sendfile = NXT_CONN_SENDFILE_OFF;

    nxt_openssl_conn_handshake(task, c, c->socket.data);

    return;

fail:

    nxt_work_queue_add(c->read_work_queue, c->read_state->error_handler,
                       task, c, c->socket.data);
}


nxt_inline void
nxt_openssl_conn_free(nxt_task_t *task, nxt_conn_t *c)
{
    nxt_openssl_conn_t  *tls;

    nxt_debug(task, "openssl conn free");

    tls = c->u.tls;

    if (tls != NULL) {
        c->u.tls = NULL;
        nxt_free(tls->buffer.start);
        SSL_free(tls->session);
    }
}


static void
nxt_openssl_conn_handshake(nxt_task_t *task, void *obj, void *data)
{
    int                     ret;
    nxt_int_t               n;
    nxt_err_t               err;
    nxt_conn_t              *c;
    nxt_work_queue_t        *wq;
    nxt_work_handler_t      handler;
    nxt_openssl_conn_t      *tls;
    const nxt_conn_state_t  *state;

    c = obj;

    nxt_debug(task, "openssl conn handshake fd:%d", c->socket.fd);

    if (c->socket.error != 0) {
        return;
    }

    tls = c->u.tls;

    if (tls == NULL) {
        return;
    }

    nxt_debug(task, "openssl conn handshake: %d times", tls->times);

    /* "tls->times == 1" is suitable to run SSL_do_handshake() in job. */

    ret = SSL_do_handshake(tls->session);

    err = (ret <= 0) ? nxt_socket_errno : 0;

    nxt_thread_time_debug_update(task->thread);

    nxt_debug(task, "SSL_do_handshake(%d): %d err:%d", c->socket.fd, ret, err);

    state = (c->read_state != NULL) ? c->read_state : c->write_state;

    if (ret > 0) {
        /* ret == 1, the handshake was successfully completed. */
        tls->handshake = 1;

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

    } else {
        c->socket.read_handler = nxt_openssl_conn_handshake;
        c->socket.write_handler = nxt_openssl_conn_handshake;

        n = nxt_openssl_conn_test_error(task, c, ret, err,
                                        NXT_OPENSSL_HANDSHAKE);
        switch (n) {

        case NXT_AGAIN:
            if (tls->ssl_error == SSL_ERROR_WANT_READ && tls->times < 2) {
                tls->times++;
            }

            return;

        case 0:
            handler = state->close_handler;
            break;

        default:
        case NXT_ERROR:
            nxt_openssl_conn_error(task, err, "SSL_do_handshake(%d) failed",
                                   c->socket.fd);

            handler = state->error_handler;
            break;
        }
    }

    wq = (c->read_state != NULL) ? c->read_work_queue : c->write_work_queue;

    nxt_work_queue_add(wq, handler, task, c, data);
}


static ssize_t
nxt_openssl_conn_io_recvbuf(nxt_conn_t *c, nxt_buf_t *b)
{
    int                 ret;
    size_t              size;
    nxt_int_t           n;
    nxt_err_t           err;
    nxt_openssl_conn_t  *tls;

    tls = c->u.tls;
    size = b->mem.end - b->mem.free;

    ret = SSL_read(tls->session, b->mem.free, size);

    err = (ret <= 0) ? nxt_socket_errno : 0;

    nxt_debug(c->socket.task, "SSL_read(%d, %p, %uz): %d err:%d",
              c->socket.fd, b->mem.free, size, ret, err);

    if (ret > 0) {
        return ret;
    }

    n = nxt_openssl_conn_test_error(c->socket.task, c, ret, err,
                                    NXT_OPENSSL_READ);
    if (n == NXT_ERROR) {
        nxt_openssl_conn_error(c->socket.task, err,
                               "SSL_read(%d, %p, %uz) failed",
                               c->socket.fd, b->mem.free, size);
    }

    return n;
}


static ssize_t
nxt_openssl_conn_io_sendbuf(nxt_task_t *task, nxt_sendbuf_t *sb)
{
    nxt_uint_t    niov;
    struct iovec  iov;

    niov = nxt_sendbuf_mem_coalesce0(task, sb, &iov, 1);

    if (niov == 0 && sb->sync) {
        return 0;
    }

    return nxt_openssl_conn_io_send(task, sb, iov.iov_base, iov.iov_len);
}


static ssize_t
nxt_openssl_conn_io_send(nxt_task_t *task, nxt_sendbuf_t *sb, void *buf,
    size_t size)
{
    int                 ret;
    nxt_err_t           err;
    nxt_int_t           n;
    nxt_conn_t          *c;
    nxt_openssl_conn_t  *tls;

    tls = sb->tls;

    ret = SSL_write(tls->session, buf, size);

    err = (ret <= 0) ? nxt_socket_errno : 0;

    nxt_debug(task, "SSL_write(%d, %p, %uz): %d err:%d",
              sb->socket, buf, size, ret, err);

    if (ret > 0) {
        return ret;
    }

    c = tls->conn;
    c->socket.write_ready = sb->ready;

    n = nxt_openssl_conn_test_error(task, c, ret, err, NXT_OPENSSL_WRITE);

    sb->ready = c->socket.write_ready;

    if (n == NXT_ERROR) {
        sb->error = c->socket.error;
        nxt_openssl_conn_error(task, err, "SSL_write(%d, %p, %uz) failed",
                               sb->socket, buf, size);
    }

    return n;
}


static void
nxt_openssl_conn_io_shutdown(nxt_task_t *task, void *obj, void *data)
{
    int                 ret, mode;
    SSL                 *s;
    nxt_err_t           err;
    nxt_int_t           n;
    nxt_bool_t          quiet, once;
    nxt_conn_t          *c;
    nxt_openssl_conn_t  *tls;
    nxt_work_handler_t  handler;

    c = obj;

    nxt_debug(task, "openssl conn shutdown fd:%d", c->socket.fd);

    c->read_state = NULL;
    tls = c->u.tls;

    if (tls == NULL) {
        return;
    }

    s = tls->session;

    if (s == NULL || !tls->handshake) {
        handler = c->write_state->ready_handler;
        goto done;
    }

    /*
     * SSL_shutdown() refuses a session in init: with "shutdown while in
     * init" or, in OpenSSL 4.0, with SSL_ERROR_SSL and an empty error queue,
     * which logs at alert.  A session is in init after a fatal TLS error
     * (the peer has had a fatal alert, and the error was logged where it
     * happened) or while a renegotiation or post-handshake message is still
     * in progress.  No close_notify can be sent in either case.  nginx skips
     * SSL_shutdown() here too.
     */
    if (SSL_in_init(s)) {
        nxt_debug(task, "SSL_shutdown(%d) skipped: session in init",
                  c->socket.fd);

        handler = c->write_state->close_handler;
        goto done;
    }

    mode = SSL_get_shutdown(s);

    if (c->socket.timedout || c->socket.error != 0) {
        quiet = 1;

    } else if (c->socket.closed && !(mode & SSL_RECEIVED_SHUTDOWN)) {
        quiet = 1;

    } else {
        quiet = 0;
    }

    SSL_set_quiet_shutdown(s, quiet);

    if (tls->conf->no_wait_shutdown) {
        mode |= SSL_RECEIVED_SHUTDOWN;
    }

    once = 1;

    for ( ;; ) {
        SSL_set_shutdown(s, mode);

        ret = SSL_shutdown(s);

        err = (ret <= 0) ? nxt_socket_errno : 0;

        nxt_debug(task, "SSL_shutdown(%d, %d, %b): %d err:%d",
                  c->socket.fd, mode, quiet, ret, err);

        if (ret > 0) {
            /* ret == 1, the shutdown was successfully completed. */
            handler = c->write_state->ready_handler;
            goto done;
        }

        if (ret == 0) {
            /*
             * If SSL_shutdown() returns 0 then it should be called
             * again.  The second SSL_shutdown() call should return
             * -1/SSL_ERROR_WANT_READ or -1/SSL_ERROR_WANT_WRITE.
             * OpenSSL prior to 0.9.8m version however never returns
             * -1 at all.  Fortunately, OpenSSL preserves internally
             * correct status available via SSL_get_error(-1).
             */
            if (once) {
                once = 0;
                mode = SSL_get_shutdown(s);
                continue;
            }

            ret = -1;
        }

        /* ret == -1 */

        break;
    }

    c->socket.read_handler = nxt_openssl_conn_io_shutdown;
    c->socket.write_handler = nxt_openssl_conn_io_shutdown;
    c->socket.error_handler = c->write_state->error_handler;

    n = nxt_openssl_conn_test_error(task, c, ret, err, NXT_OPENSSL_SHUTDOWN);

    switch (n) {

    case 0:
        handler = c->write_state->close_handler;
        break;

    case NXT_AGAIN:
        c->write_timer.handler = nxt_openssl_conn_io_shutdown_timeout;
        nxt_timer_add(task->thread->engine, &c->write_timer, 5000);
        return;

    default:
    case NXT_ERROR:
        nxt_openssl_conn_error(task, err, "SSL_shutdown(%d) failed",
                               c->socket.fd);
        handler = c->write_state->error_handler;
    }

done:

    nxt_openssl_conn_free(task, c);

    nxt_work_queue_add(c->write_work_queue, handler, task, c, data);
}


static nxt_int_t
nxt_openssl_conn_test_error(nxt_task_t *task, nxt_conn_t *c, int ret,
    nxt_err_t sys_err, nxt_openssl_io_t io)
{
    u_long              lib_err;
    nxt_openssl_conn_t  *tls;

    tls = c->u.tls;

    tls->ssl_error = SSL_get_error(tls->session, ret);

    nxt_debug(task, "SSL_get_error(): %d", tls->ssl_error);

    switch (tls->ssl_error) {

    case SSL_ERROR_WANT_READ:
        c->socket.read_ready = 0;

        if (io != NXT_OPENSSL_READ) {
            nxt_fd_event_block_write(task->thread->engine, &c->socket);

            if (nxt_fd_event_is_disabled(c->socket.read)) {
                nxt_fd_event_enable_read(task->thread->engine, &c->socket);
            }
        }

        return NXT_AGAIN;

    case SSL_ERROR_WANT_WRITE:
        c->socket.write_ready = 0;

        if (io != NXT_OPENSSL_WRITE) {
            nxt_fd_event_block_read(task->thread->engine, &c->socket);

            if (nxt_fd_event_is_disabled(c->socket.write)) {
                nxt_fd_event_enable_write(task->thread->engine, &c->socket);
            }
        }

        return NXT_AGAIN;

    case SSL_ERROR_SYSCALL:
        lib_err = ERR_peek_error();

        nxt_debug(task, "ERR_peek_error(): %l", lib_err);

        /* Treat a broken pipe on shutdown as a normal close */
        if (sys_err != NXT_EPIPE && (sys_err != 0 || lib_err != 0)) {
            c->socket.error = sys_err;
            return NXT_ERROR;
        }

        if (io == NXT_OPENSSL_WRITE) {
            /* Cannot write to a closed connection. */
            c->socket.error = sys_err ? sys_err : NXT_ECONNRESET;
            return NXT_ERROR;
        }

        /* A connection was just closed. */
        c->socket.closed = 1;
        return 0;

    case SSL_ERROR_ZERO_RETURN:
        /*
         * SSL_write() may return SSL_ERROR_ZERO_RETURN when the peer has
         * sent a TLS close_notify.  Writing to a half-closed session is
         * not possible; treat it as a fatal write error so the connection
         * is closed rather than spinning the write loop.
         */
        if (io == NXT_OPENSSL_WRITE) {
            c->socket.error = NXT_ECONNRESET;
            return NXT_ERROR;
        }

        /* A "close notify" alert. */
        return 0;

    default: /* SSL_ERROR_SSL, etc. */
        c->socket.error = 1000;  /* Nonexistent errno code. */
        return NXT_ERROR;
    }
}


static void
nxt_openssl_conn_io_shutdown_timeout(nxt_task_t *task, void *obj, void *data)
{
    nxt_conn_t   *c;
    nxt_timer_t  *timer;

    timer = obj;

    nxt_debug(task, "openssl conn shutdown timeout");

    c = nxt_write_timer_conn(timer);

    c->socket.timedout = 1;
    nxt_openssl_conn_io_shutdown(task, c, NULL);
}


static void nxt_cdecl
nxt_openssl_conn_error(nxt_task_t *task, nxt_err_t err, const char *fmt, ...)
{
    u_char      *p, *end;
    va_list     args;
    nxt_uint_t  level;
    u_char      msg[NXT_MAX_ERROR_STR];

    level = nxt_openssl_log_error_level(err);

    if (nxt_log_level_enough(task->log, level)) {

        end = msg + sizeof(msg);

        va_start(args, fmt);
        p = nxt_vsprintf(msg, end, fmt, args);
        va_end(args);

        if (err != 0) {
            p = nxt_sprintf(p, end, " %E", err);
        }

        p = nxt_openssl_copy_error(p, end);

        nxt_log(task, level, "%*s", p - msg, msg);

    } else {
        ERR_clear_error();
    }
}


/*
 * OpenSSL 4.0 renamed the SSLv3-era alert reason codes to SSL_R_TLS_ALERT_*
 * and removed the old spellings, so a build against it with deprecated APIs
 * disabled cannot see SSL_R_SSLV3_ALERT_*.  1.1.1 and 3.x have only the old
 * names.  Define the new spelling in terms of the old one where it is
 * missing, so the switch below needs one spelling rather than a version
 * conditional per label.
 *
 * The SSL_R_TLSV1_ALERT_* codes are deliberately not bridged: 4.0 kept those
 * names, and no SSL_R_TLS_ALERT_ spelling exists for them.
 */

#ifndef SSL_R_TLS_ALERT_UNEXPECTED_MESSAGE
#define SSL_R_TLS_ALERT_UNEXPECTED_MESSAGE  SSL_R_SSLV3_ALERT_UNEXPECTED_MESSAGE
#endif
#ifndef SSL_R_TLS_ALERT_BAD_RECORD_MAC
#define SSL_R_TLS_ALERT_BAD_RECORD_MAC  SSL_R_SSLV3_ALERT_BAD_RECORD_MAC
#endif
#ifndef SSL_R_TLS_ALERT_DECOMPRESSION_FAILURE
#define SSL_R_TLS_ALERT_DECOMPRESSION_FAILURE  SSL_R_SSLV3_ALERT_DECOMPRESSION_FAILURE
#endif
#ifndef SSL_R_TLS_ALERT_HANDSHAKE_FAILURE
#define SSL_R_TLS_ALERT_HANDSHAKE_FAILURE  SSL_R_SSLV3_ALERT_HANDSHAKE_FAILURE
#endif
#ifndef SSL_R_TLS_ALERT_ILLEGAL_PARAMETER
#define SSL_R_TLS_ALERT_ILLEGAL_PARAMETER  SSL_R_SSLV3_ALERT_ILLEGAL_PARAMETER
#endif
#ifndef SSL_R_TLS_ALERT_NO_CERTIFICATE
#define SSL_R_TLS_ALERT_NO_CERTIFICATE  SSL_R_SSLV3_ALERT_NO_CERTIFICATE
#endif
#ifndef SSL_R_TLS_ALERT_BAD_CERTIFICATE
#define SSL_R_TLS_ALERT_BAD_CERTIFICATE  SSL_R_SSLV3_ALERT_BAD_CERTIFICATE
#endif
#ifndef SSL_R_TLS_ALERT_UNSUPPORTED_CERTIFICATE
#define SSL_R_TLS_ALERT_UNSUPPORTED_CERTIFICATE  SSL_R_SSLV3_ALERT_UNSUPPORTED_CERTIFICATE
#endif
#ifndef SSL_R_TLS_ALERT_CERTIFICATE_REVOKED
#define SSL_R_TLS_ALERT_CERTIFICATE_REVOKED  SSL_R_SSLV3_ALERT_CERTIFICATE_REVOKED
#endif
#ifndef SSL_R_TLS_ALERT_CERTIFICATE_EXPIRED
#define SSL_R_TLS_ALERT_CERTIFICATE_EXPIRED  SSL_R_SSLV3_ALERT_CERTIFICATE_EXPIRED
#endif
#ifndef SSL_R_TLS_ALERT_CERTIFICATE_UNKNOWN
#define SSL_R_TLS_ALERT_CERTIFICATE_UNKNOWN  SSL_R_SSLV3_ALERT_CERTIFICATE_UNKNOWN
#endif


static nxt_uint_t
nxt_openssl_log_error_level(nxt_err_t err)
{
    int            reason;
    unsigned long  lib_err;

    lib_err = ERR_peek_error();

    /*
     * System-library errors (e.g. a client that aborts mid-write: OpenSSL 3.x
     * records EPIPE/ECONNRESET in the error queue while errno reads EAGAIN)
     * carry a reason that is a plain errno, not an SSL_R_* code.  Classify them
     * by errno so a peer disconnect is logged at info, not alert; otherwise the
     * errno value falls through the SSL_R_* switch to the NXT_LOG_ALERT default.
     *
     * This check reads the first error on purpose.  SSL_get_error() returns
     * SSL_ERROR_SYSCALL when the first error is in ERR_LIB_SYS.  nginx
     * classifies SSL_ERROR_SYSCALL by errno and SSL_ERROR_SSL by the last
     * error.  This check and the one below follow the same two rules.
     */
    if (ERR_GET_LIB(lib_err) == ERR_LIB_SYS) {
        return nxt_socket_error_level(ERR_GET_REASON(lib_err));
    }

    /*
     * Classify by the last error, as ngx_ssl_connection_error() does.  A bad
     * key share queues the EC or provider error first and the SSL reason
     * after it.  The reason codes below are SSL_R_* values, and other
     * libraries reuse the same numbers (RAND_R_ERROR_RETRIEVING_ENTROPY is
     * 110, as is SSL_R_BAD_EXTENSION), so a queue that ends in another
     * library's error must not match them.
     */
    lib_err = ERR_peek_last_error();

    if (lib_err != 0 && ERR_GET_LIB(lib_err) != ERR_LIB_SSL) {
        return NXT_LOG_ALERT;
    }

    reason = ERR_GET_REASON(lib_err);

    switch (reason) {

    case 0:
        return nxt_socket_error_level(err);

    /*
     * Handshake and record failures caused by what the peer sent.  The list
     * follows ngx_ssl_connection_error() in nginx; the TLS 1.3 era reasons
     * (key share, signature algorithm, version too low, unsupported protocol)
     * are what internet scanners trigger most.  A TLS 1.3 resumption with a
     * binder that does not verify (253) is not in nginx's list; the binder
     * comes from the client, so it is listed here too.  The same holds for
     * a TLS 1.3 key share without the supported groups extension (209):
     * RFC 8446 requires the extension, and only the client can omit it.
     *
     * Three reasons are left out on purpose, so they reach the default
     * branch below and log at alert.  In Unit, all three point at the
     * server, not at the peer.  When the SNI callback,
     * nxt_openssl_servername(), fails, OpenSSL raises SSL_R_CALLBACK_FAILED
     * (234) and LibreSSL raises SSL_R_CLIENTHELLO_TLSEXT (226) in TLS 1.2.
     * OpenSSL raises 226 only when the OCSP status or SRP callback fails,
     * and Unit sets neither.  SSL_R_CERT_CB_ERROR (377) comes from a
     * certificate callback, which Unit does not set today.
     *
     * LibreSSL has no SSL_R_CALLBACK_FAILED.  It uses 234 for
     * SSL_R_TLS_RSA_ENCRYPTED_VALUE_LENGTH_IS_WRONG, which it raises only
     * when the RSA key exchange from the peer has the wrong length.  No
     * library defines both names, so the #ifdef on the LibreSSL name keeps
     * OpenSSL's 234 out of the list.
     */
#ifdef SSL_R_NO_SUITABLE_KEY_SHARE
    case SSL_R_NO_SUITABLE_KEY_SHARE:                     /*  101 */
#endif
    case SSL_R_BAD_CHANGE_CIPHER_SPEC:                    /*  103 */
#ifdef SSL_R_BAD_KEY_SHARE
    case SSL_R_BAD_KEY_SHARE:                             /*  108 */
#endif
#ifdef SSL_R_BAD_EXTENSION
    case SSL_R_BAD_EXTENSION:                             /*  110 */
#endif
#ifdef SSL_R_BAD_DIGEST_LENGTH
    case SSL_R_BAD_DIGEST_LENGTH:                         /*  111 */
#endif
#ifdef SSL_R_MISSING_SIGALGS_EXTENSION
    case SSL_R_MISSING_SIGALGS_EXTENSION:                 /*  112 */
#endif
#ifdef SSL_R_BAD_PACKET_LENGTH
    case SSL_R_BAD_PACKET_LENGTH:                         /*  115 */
#endif
#ifdef SSL_R_NO_SUITABLE_SIGNATURE_ALGORITHM
    case SSL_R_NO_SUITABLE_SIGNATURE_ALGORITHM:           /*  118 */
#endif
#ifdef SSL_R_BAD_KEY_UPDATE
    case SSL_R_BAD_KEY_UPDATE:                            /*  122 */
#endif
    case SSL_R_BLOCK_CIPHER_PAD_IS_WRONG:                 /*  129 */
#ifdef SSL_R_CCS_RECEIVED_EARLY
    case SSL_R_CCS_RECEIVED_EARLY:                        /*  133 */
#endif
#ifdef SSL_R_DATA_BETWEEN_CCS_AND_FINISHED
    case SSL_R_DATA_BETWEEN_CCS_AND_FINISHED:             /*  145 */
#endif
#ifdef SSL_R_DATA_LENGTH_TOO_LONG
    case SSL_R_DATA_LENGTH_TOO_LONG:                      /*  146 */
#endif
    case SSL_R_DIGEST_CHECK_FAILED:                       /*  149 */
#ifdef SSL_R_ENCRYPTED_LENGTH_TOO_LONG
    case SSL_R_ENCRYPTED_LENGTH_TOO_LONG:                 /*  150 */
#endif
    case SSL_R_ERROR_IN_RECEIVED_CIPHER_LIST:             /*  151 */
    case SSL_R_EXCESSIVE_MESSAGE_SIZE:                    /*  152 */
#ifdef SSL_R_GOT_A_FIN_BEFORE_A_CCS
    case SSL_R_GOT_A_FIN_BEFORE_A_CCS:                    /*  154 */
#endif
#ifdef SSL_R_HTTPS_PROXY_REQUEST
    case SSL_R_HTTPS_PROXY_REQUEST:                       /*  155 */
#endif
#ifdef SSL_R_HTTP_REQUEST
    case SSL_R_HTTP_REQUEST:                              /*  156 */
#endif
    case SSL_R_LENGTH_MISMATCH:                           /*  159 */
#ifdef SSL_R_LENGTH_TOO_SHORT
    case SSL_R_LENGTH_TOO_SHORT:                          /*  160 */
#endif
#ifdef SSL_R_NO_CIPHERS_PASSED
    case SSL_R_NO_CIPHERS_PASSED:                         /*  182 */
#endif
    case SSL_R_NO_CIPHERS_SPECIFIED:                      /*  183 */
#ifdef SSL_R_BAD_CIPHER
    case SSL_R_BAD_CIPHER:                                /*  186 */
#endif
    case SSL_R_NO_COMPRESSION_SPECIFIED:                  /*  187 */
    case SSL_R_NO_SHARED_CIPHER:                          /*  193 */
#ifdef SSL_R_PACKET_LENGTH_TOO_LONG
    case SSL_R_PACKET_LENGTH_TOO_LONG:                    /*  198 */
#endif
#ifdef SSL_R_INVALID_ALERT
    case SSL_R_INVALID_ALERT:                             /*  205 */
#endif
#ifdef SSL_R_MISSING_SUPPORTED_GROUPS_EXTENSION
    case SSL_R_MISSING_SUPPORTED_GROUPS_EXTENSION:        /*  209 */
#endif
    case SSL_R_RECORD_LENGTH_MISMATCH:                    /*  213 */
#ifdef SSL_R_PARSE_TLSEXT
    case SSL_R_PARSE_TLSEXT:                              /*  227 */
#endif
#ifdef SSL_R_TLS_RSA_ENCRYPTED_VALUE_LENGTH_IS_WRONG
    case SSL_R_TLS_RSA_ENCRYPTED_VALUE_LENGTH_IS_WRONG:   /*  234 */
#endif
#ifdef SSL_R_NO_APPLICATION_PROTOCOL
    case SSL_R_NO_APPLICATION_PROTOCOL:                   /*  235 */
#endif
    case SSL_R_UNEXPECTED_MESSAGE:                        /*  244 */
    case SSL_R_UNEXPECTED_RECORD:                         /*  245 */
    case SSL_R_UNKNOWN_ALERT_TYPE:                        /*  246 */
    case SSL_R_UNKNOWN_PROTOCOL:                          /*  252 */
#ifdef SSL_R_BINDER_DOES_NOT_VERIFY
    case SSL_R_BINDER_DOES_NOT_VERIFY:                    /*  253 */
#endif
#ifdef SSL_R_UNSUPPORTED_PROTOCOL
    case SSL_R_UNSUPPORTED_PROTOCOL:                      /*  258 */
#endif
    case SSL_R_WRONG_VERSION_NUMBER:                      /*  267 */
#ifdef SSL_R_BAD_LENGTH
    case SSL_R_BAD_LENGTH:                                /*  271 */
#endif
    case SSL_R_DECRYPTION_FAILED_OR_BAD_RECORD_MAC:       /*  281 */
#ifdef SSL_R_APPLICATION_DATA_AFTER_CLOSE_NOTIFY
    case SSL_R_APPLICATION_DATA_AFTER_CLOSE_NOTIFY:       /*  291 */
#endif
#ifdef SSL_R_BAD_LEGACY_VERSION
    case SSL_R_BAD_LEGACY_VERSION:                        /*  292 */
#endif
#ifdef SSL_R_MIXED_HANDSHAKE_AND_NON_HANDSHAKE_DATA
    case SSL_R_MIXED_HANDSHAKE_AND_NON_HANDSHAKE_DATA:    /*  293 */
#endif
#ifdef SSL_R_UNEXPECTED_EOF_WHILE_READING
    case SSL_R_UNEXPECTED_EOF_WHILE_READING:              /*  294 */
#endif
#ifdef SSL_R_RECORD_TOO_SMALL
    case SSL_R_RECORD_TOO_SMALL:                          /*  298 */
#endif
#ifdef SSL_R_SSL3_SESSION_ID_TOO_LONG
    case SSL_R_SSL3_SESSION_ID_TOO_LONG:                  /*  300 */
#elif defined SSL_R_TLS_SESSION_ID_TOO_LONG
    case SSL_R_TLS_SESSION_ID_TOO_LONG:                   /*  300 */
#endif
#ifdef SSL_R_BAD_ECPOINT
    case SSL_R_BAD_ECPOINT:                               /*  306 */
#endif
#ifdef SSL_R_RECORD_LAYER_FAILURE
    case SSL_R_RECORD_LAYER_FAILURE:                      /*  313 */
#endif
#ifdef SSL_R_RENEGOTIATE_EXT_TOO_LONG
    case SSL_R_RENEGOTIATE_EXT_TOO_LONG:                  /*  335 */
    case SSL_R_RENEGOTIATION_ENCODING_ERR:                /*  336 */
    case SSL_R_RENEGOTIATION_MISMATCH:                    /*  337 */
#endif
#ifdef SSL_R_UNSAFE_LEGACY_RENEGOTIATION_DISABLED
    case SSL_R_UNSAFE_LEGACY_RENEGOTIATION_DISABLED:      /*  338 */
#endif
#ifdef SSL_R_NO_RENEGOTIATION
    case SSL_R_NO_RENEGOTIATION:                          /*  339 */
#endif
#ifdef SSL_R_SCSV_RECEIVED_WHEN_RENEGOTIATING
    case SSL_R_SCSV_RECEIVED_WHEN_RENEGOTIATING:          /*  345 */
#endif
#ifdef SSL_R_INAPPROPRIATE_FALLBACK
    case SSL_R_INAPPROPRIATE_FALLBACK:                    /*  373 */
#endif
#ifdef SSL_R_NO_SHARED_SIGNATURE_ALGORITHMS
    case SSL_R_NO_SHARED_SIGNATURE_ALGORITHMS:            /*  376 */
#endif
#ifdef SSL_R_VERSION_TOO_LOW
    case SSL_R_VERSION_TOO_LOW:                           /*  396 */
#endif
#ifdef SSL_R_TOO_MANY_WARN_ALERTS
    case SSL_R_TOO_MANY_WARN_ALERTS:                      /*  409 */
#endif
#ifdef SSL_R_BAD_RECORD_TYPE
    case SSL_R_BAD_RECORD_TYPE:                           /*  443 */
#endif
    case 1000:/* SSL_R_SSLV3_ALERT_CLOSE_NOTIFY */
    case SSL_R_TLS_ALERT_UNEXPECTED_MESSAGE:            /* 1010 */
    case SSL_R_TLS_ALERT_BAD_RECORD_MAC:                /* 1020 */
    case SSL_R_TLSV1_ALERT_DECRYPTION_FAILED:             /* 1021 */
    case SSL_R_TLSV1_ALERT_RECORD_OVERFLOW:               /* 1022 */
    case SSL_R_TLS_ALERT_DECOMPRESSION_FAILURE:         /* 1030 */
    case SSL_R_TLS_ALERT_HANDSHAKE_FAILURE:             /* 1040 */
    case SSL_R_TLS_ALERT_ILLEGAL_PARAMETER:             /* 1047 */
        break;

    case SSL_R_TLS_ALERT_NO_CERTIFICATE:                /* 1041 */
    case SSL_R_TLS_ALERT_BAD_CERTIFICATE:               /* 1042 */
    case SSL_R_TLS_ALERT_UNSUPPORTED_CERTIFICATE:       /* 1043 */
    case SSL_R_TLS_ALERT_CERTIFICATE_REVOKED:           /* 1044 */
    case SSL_R_TLS_ALERT_CERTIFICATE_EXPIRED:           /* 1045 */
    case SSL_R_TLS_ALERT_CERTIFICATE_UNKNOWN:           /* 1046 */
    case SSL_R_TLSV1_ALERT_UNKNOWN_CA:                    /* 1048 */
    case SSL_R_TLSV1_ALERT_ACCESS_DENIED:                 /* 1049 */
    case SSL_R_TLSV1_ALERT_DECODE_ERROR:                  /* 1050 */
    case SSL_R_TLSV1_ALERT_DECRYPT_ERROR:                 /* 1051 */
    case SSL_R_TLSV1_ALERT_EXPORT_RESTRICTION:            /* 1060 */
    case SSL_R_TLSV1_ALERT_PROTOCOL_VERSION:              /* 1070 */
    case SSL_R_TLSV1_ALERT_INSUFFICIENT_SECURITY:         /* 1071 */
    case SSL_R_TLSV1_ALERT_INTERNAL_ERROR:                /* 1080 */
    case SSL_R_TLSV1_ALERT_USER_CANCELLED:                /* 1090 */
    case SSL_R_TLSV1_ALERT_NO_RENEGOTIATION:              /* 1100 */
#ifdef SSL_R_TLSV1_CERTIFICATE_UNOBTAINABLE
    case SSL_R_TLSV1_CERTIFICATE_UNOBTAINABLE:            /* 1111 */
#endif
#ifdef SSL_R_TLSV1_BAD_CERTIFICATE_STATUS_RESPONSE
    case SSL_R_TLSV1_BAD_CERTIFICATE_STATUS_RESPONSE:     /* 1113 */
#endif
#ifdef SSL_R_TLSV1_BAD_CERTIFICATE_HASH_VALUE
    case SSL_R_TLSV1_BAD_CERTIFICATE_HASH_VALUE:          /* 1114 */
#endif
        return NXT_LOG_ERR;

    default:
        /*
         * Any other alert the peer sent (1000..1255, e.g. unrecognized name,
         * certificate required) is the peer's decision, not a server fault.
         * The certificate alerts above point at the server's certificate or
         * OCSP response, so they stay at err.
         */
        if (reason >= SSL_AD_REASON_OFFSET
            && reason <= SSL_AD_REASON_OFFSET + 255)
        {
            return NXT_LOG_INFO;
        }

        return NXT_LOG_ALERT;
    }

    return NXT_LOG_INFO;
}


#if (NXT_TESTS)

/*
 * Returns the level that nxt_openssl_log_error_level() gives to an SSL error
 * with this reason, for src/test/nxt_openssl_log_level_test.c.  A peer can
 * send only alert codes 0 to 255, so a reason outside the alert range cannot
 * come over the wire.
 */

nxt_uint_t
nxt_openssl_test_log_level(int reason)
{
    nxt_uint_t  level;

    ERR_clear_error();

#ifdef ERR_raise
    ERR_raise(ERR_LIB_SSL, reason);
#else
    ERR_put_error(ERR_LIB_SSL, 0, reason, __FILE__, __LINE__);
#endif

    level = nxt_openssl_log_error_level(0);

    ERR_clear_error();

    return level;
}

#endif


void nxt_cdecl
nxt_openssl_log_error(nxt_task_t *task, nxt_uint_t level, const char *fmt, ...)
{
    u_char   *p, *end;
    va_list  args;
    u_char   msg[NXT_MAX_ERROR_STR];

    end = msg + sizeof(msg);

    va_start(args, fmt);
    p = nxt_vsprintf(msg, end, fmt, args);
    va_end(args);

    p = nxt_openssl_copy_error(p, end);

    nxt_log(task, level, "%*s", p - msg, msg);
}


u_char *
nxt_openssl_copy_error(u_char *p, u_char *end)
{
    int         flags;
    u_long      err;
    nxt_bool_t  clear;
    const char  *data, *delimiter;

    err = ERR_peek_error();
    if (err == 0) {
        return p;
    }

    /* Log the most relevant error message ... */
    data = ERR_reason_error_string(err);

    p = nxt_sprintf(p, end, " (%d: %s) (OpenSSL: ", ERR_GET_REASON(err), data);

    /*
     * ... followed by all queued cumbersome OpenSSL error messages
     * and drain the error queue.
     */
    delimiter = "";
    clear = 0;

    for ( ;; ) {
#if OPENSSL_VERSION_NUMBER >= 0x30000000L
        err = ERR_get_error_all(NULL, NULL, NULL, &data, &flags);
#else
        err = ERR_get_error_line_data(NULL, NULL, &data, &flags);
#endif
        if (err == 0) {
            break;
        }

        p = nxt_sprintf(p, end, "%s", delimiter);

        ERR_error_string_n(err, (char *) p, end - p);

        while (p < end && *p != '\0') {
            p++;
        }

        if ((flags & ERR_TXT_STRING) != 0) {
            p = nxt_sprintf(p, end, ":%s", data);
        }

        clear |= ((flags & ERR_TXT_MALLOCED) != 0);

        delimiter = "; ";
    }

    /* Deallocate additional data. */

    if (clear) {
        ERR_clear_error();
    }

    if (p < end) {
        *p++ = ')';
    }

    return p;
}
