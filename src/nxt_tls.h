
/*
 * Copyright (C) Igor Sysoev
 * Copyright (C) NGINX, Inc.
 */

#ifndef _NXT_TLS_H_INCLUDED_
#define _NXT_TLS_H_INCLUDED_


#include <nxt_conf.h>


/*
 * The SSL/TLS libraries lack vector I/O interface yet add noticeable
 * overhead to each SSL/TLS record so buffering allows to decrease the
 * overhead.  The typical overhead size is about 30 bytes, however, TLS
 * supports also random padding up to 255 bytes.  The maximum SSLv3/TLS
 * record size is 16K.  However, large records increase decryption latency.
 * 4K is good compromise between 1-6% of SSL/TLS overhead and the latency.
 * 4K buffer allows to send one SSL/TLS record (4096-bytes data and up to
 * 224-bytes overhead) in three 1440-bytes TCP/IPv4 packets with timestamps
 * and compatible with tunnels.
 */

#define NXT_TLS_BUFFER_SIZE       4096

/* The size of a SHA-256 digest, as cert_digest() of a backend returns it. */
#define NXT_CERT_DIGEST_LENGTH    32


typedef struct nxt_tls_conf_s         nxt_tls_conf_t;
typedef struct nxt_tls_bundle_conf_s  nxt_tls_bundle_conf_t;
typedef struct nxt_tls_init_s         nxt_tls_init_t;
typedef struct nxt_tls_ticket_s       nxt_tls_ticket_t;
typedef struct nxt_tls_tickets_s      nxt_tls_tickets_t;

/*
 * A backend can be built apart from the core.  Change the version when
 * the table changes.
 */
#define NXT_TLS_LIB_VERSION       3

/*
 * The initializer of a uint32_t array that must be equal in a backend and
 * in the core: the release, the debug build, and the sizes of the types
 * that both of them access.  Include nxt_main.h before the use.
 */
#define NXT_TLS_LIB_COMPAT                                                    \
    {                                                                         \
        NXT_VERNUM,                                                           \
        NXT_DEBUG,                                                            \
        sizeof(nxt_conn_t),                                                   \
        sizeof(nxt_conn_io_t),                                                \
        sizeof(nxt_tls_conf_t),                                               \
        sizeof(nxt_tls_bundle_conf_t),                                        \
        sizeof(nxt_tls_init_t),                                               \
        sizeof(nxt_tls_lib_t),                                                \
        sizeof(nxt_task_t),                                                   \
        sizeof(nxt_buf_t),                                                    \
        sizeof(nxt_event_engine_t),                                           \
        sizeof(nxt_thread_t),                                                 \
        sizeof(nxt_log_t),                                                    \
        sizeof(nxt_conn_state_t),                                             \
        sizeof(nxt_sendbuf_t),                                                \
        sizeof(nxt_buf_mem_t),                                                \
        sizeof(nxt_lvlhsh_query_t),                                           \
        sizeof(nxt_lvlhsh_proto_t),                                           \
    }


/* It starts with nxt_core_module_head_t. */
typedef struct {
    uint32_t                      version;  /* Must stay the first member. */
    uint32_t                      compat_length;  /* In bytes. */
    const uint32_t                *compat;

    nxt_int_t                     (*library_init)(nxt_task_t *task);
    void                          (*library_free)(nxt_task_t *task);

    nxt_int_t                     (*server_init)(nxt_task_t *task, nxt_mp_t *mp,
                                      nxt_tls_init_t *tls_init,
                                      nxt_bool_t last);
    void                          (*server_free)(nxt_task_t *task,
                                      nxt_tls_conf_t *conf);

    /*
     * Takes over an accepted connection and starts the handshake.  It must
     * set c->u.tls, c->io and c->sendfile.  After the handshake the module
     * calls nxt_conn_read() if c->read or the io_read_handler of the read
     * state is set, and otherwise queues the ready_handler of that state.
     * After a failure it queues the close_handler or the error_handler.
     * The module sets no timer.
     */
    void                          (*conn_init)(nxt_task_t *task,
                                      nxt_tls_conf_t *conf, nxt_conn_t *c);
    /*
     * The protocol that ALPN has chosen from conf->alpn.  Returns 0 if there
     * is none, also before the end of the handshake.
     */
    nxt_bool_t                    (*conn_alpn)(nxt_conn_t *c,
                                      nxt_str_t *name);

    /*
     * A stored bundle, a chain and a key, in PEM.  cert_mem() and cert_fd()
     * return NULL for one that cannot be used, and log the reason.
     */
    nxt_cert_t                    *(*cert_mem)(nxt_task_t *task,
                                      nxt_buf_mem_t *mbuf);
    nxt_cert_t                    *(*cert_fd)(nxt_task_t *task, nxt_fd_t fd);
    void                          (*cert_destroy)(nxt_cert_t *cert);
    nxt_int_t                     (*cert_digest)(nxt_cert_t *cert,
                                      u_char *digest);
    nxt_conf_value_t              *(*cert_details)(nxt_mp_t *mp,
                                      nxt_cert_t *cert);
} nxt_tls_lib_t;


typedef struct {
    nxt_tls_bundle_conf_t         *bundle;

    nxt_str_t                     name;
} nxt_tls_bundle_hash_item_t;


struct nxt_tls_bundle_conf_s {
    void                          *ctx;

    nxt_fd_t                      chain_file;
    nxt_str_t                     name;

    nxt_tls_bundle_conf_t         *next;
};


struct nxt_tls_conf_s {
    nxt_tls_bundle_conf_t         *bundle;
    nxt_lvlhsh_t                  bundle_hash;

    nxt_tls_tickets_t             *tickets;

    const nxt_tls_lib_t           *lib;

    char                          *ciphers;

    char                          *ca_certificate;

    /*
     * The ALPN names that the server accepts, in its order of preference, in
     * the wire format: a length byte before each name.  Empty for no ALPN.
     */
    nxt_str_t                     alpn;

    size_t                        buffer_size;

    uint8_t                       no_wait_shutdown;  /* 1 bit */
};


struct nxt_tls_init_s {
    size_t                        cache_size;
    nxt_time_t                    timeout;
    nxt_conf_value_t              *conf_cmds;
    nxt_conf_value_t              *tickets_conf;

    nxt_tls_conf_t                *conf;

    uint8_t                       http2;       /* 1 bit */
};


/*
 * nxt_tls_lib_load() gives the backend of the process.  The router and the
 * controller call it once.  With NXT_HAVE_TLS_MODULE it loads the backend
 * from a module file in the modules directory, and returns NULL if there is
 * none.
 */
#if (NXT_HAVE_TLS_MODULE)
const nxt_tls_lib_t *nxt_tls_module_load(nxt_task_t *task);

#define nxt_tls_lib_load(task)                                                \
    nxt_tls_module_load(task)
#else
#define nxt_tls_lib_load(task)                                                \
    nxt_service_get((task)->thread->runtime->services, "SSL/TLS", "OpenSSL")
#endif


#if (NXT_HAVE_OPENSSL)
#if (NXT_HAVE_TLS_MODULE)
/*
 * NXT_HAVE_OPENSSL with NXT_HAVE_TLS_MODULE is the build of the module.
 * The loader finds its table by this name.
 */
#define nxt_openssl_lib  nxt_tls_module
NXT_EXPORT extern const nxt_tls_lib_t  nxt_openssl_lib;
#else
extern const nxt_tls_lib_t        nxt_openssl_lib;
#endif

void nxt_cdecl nxt_openssl_log_error(nxt_task_t *task, nxt_uint_t level,
    const char *fmt, ...);
u_char *nxt_openssl_copy_error(u_char *p, u_char *end);

/* The certificate entries of nxt_openssl_lib, in nxt_openssl_cert.c. */
nxt_cert_t *nxt_openssl_cert_mem(nxt_task_t *task, nxt_buf_mem_t *mbuf);
nxt_cert_t *nxt_openssl_cert_fd(nxt_task_t *task, nxt_fd_t fd);
void nxt_openssl_cert_destroy(nxt_cert_t *cert);
nxt_int_t nxt_openssl_cert_digest(nxt_cert_t *cert, u_char *digest);
nxt_conf_value_t *nxt_openssl_cert_details(nxt_mp_t *mp, nxt_cert_t *cert);

#if (NXT_TESTS)
/*
 * Makes nxt_openssl_server_init() take one of its failure paths, for
 * src/test/nxt_openssl_server_init_test.c.
 */
#define NXT_OPENSSL_TEST_FAIL_CTX_NEW  1
#define NXT_OPENSSL_TEST_FAIL_BIO_NEW  2

NXT_EXPORT extern nxt_uint_t  nxt_openssl_test_fail;

NXT_EXPORT nxt_uint_t nxt_openssl_test_log_level(int reason);
#endif
#endif

#endif /* _NXT_TLS_H_INCLUDED_ */
