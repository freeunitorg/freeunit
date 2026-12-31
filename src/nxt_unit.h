
/*
 * Copyright (C) NGINX, Inc.
 */

#ifndef _NXT_UNIT_H_INCLUDED_
#define _NXT_UNIT_H_INCLUDED_


#include <inttypes.h>
#include <sys/types.h>
#include <sys/uio.h>
#include <string.h>

#include "nxt_auto_config.h"
#include "nxt_version.h"
#include "nxt_unit_typedefs.h"


enum {
    NXT_UNIT_OK          = 0,
    NXT_UNIT_ERROR       = 1,
    NXT_UNIT_AGAIN       = 2,
    NXT_UNIT_CANCELLED   = 3,
};

enum {
    NXT_UNIT_LOG_ALERT   = 0,
    NXT_UNIT_LOG_ERR     = 1,
    NXT_UNIT_LOG_WARN    = 2,
    NXT_UNIT_LOG_NOTICE  = 3,
    NXT_UNIT_LOG_INFO    = 4,
    NXT_UNIT_LOG_DEBUG   = 5,
};

#define NXT_UNIT_INIT_ENV  "NXT_UNIT_INIT"

/*
 * Set by a unitd whose router reads the sender's pid in a queue mark.  A
 * language module can be newer than the unitd that loads it, and then the
 * mark must stay the one byte that this unitd knows.
 */
#define NXT_UNIT_PID_MARK_ENV  "NXT_UNIT_PID_MARK"

#define NXT_UNIT_SHARED_PORT_ID  ((uint16_t) 0xFFFFu)

/*
 * Mostly opaque structure with library state.
 *
 * Only the user defined 'data' pointer is exposed here.  The rest is unit
 * implementation specific and hidden.
 */
struct nxt_unit_s {
    void                  *data;  /* User defined data. */
};

/*
 * Thread context.
 *
 * First (main) context is provided 'for free'.  To receive and process
 * requests in other threads, one needs to allocate a new context and use it
 * further in that thread.
 */
struct nxt_unit_ctx_s {
    void                  *data;  /* User context-specific data. */
    nxt_unit_t            *unit;
};

/*
 * Unit port identification structure.
 *
 * Each port can be uniquely identified by listen process id (pid) and port id.
 * This identification is required to refer the port from different process.
 */
struct nxt_unit_port_id_s {
    pid_t                 pid;
    uint32_t              hash;
    uint16_t              id;
};

/*
 * Unit provides port storage which is able to store and find the following
 * data structures.
 */
struct nxt_unit_port_s {
    nxt_unit_port_id_t    id;

    int                   in_fd;
    int                   out_fd;

    void                  *data;
};


struct nxt_unit_buf_s {
    char                  *start;
    char                  *free;
    char                  *end;
};


struct nxt_unit_request_info_s {
    nxt_unit_t            *unit;
    nxt_unit_ctx_t        *ctx;

    nxt_unit_port_t       *response_port;

    nxt_unit_request_t    *request;
    nxt_unit_buf_t        *request_buf;

    nxt_unit_response_t   *response;
    nxt_unit_buf_t        *response_buf;
    uint32_t              response_max_fields;

    nxt_unit_buf_t        *content_buf;
    uint64_t              content_length;
    int                   content_fd;

    void                  *data;
};


/*
 * Set of application-specific callbacks.  The application may leave all
 * optional callbacks as NULL.
 */
struct nxt_unit_callbacks_s {
    /*
     * Process request. Unlike all other callbacks, this callback is required
     * and needs to be defined by the application.
     */
    void     (*request_handler)(nxt_unit_request_info_t *req);

    void     (*data_handler)(nxt_unit_request_info_t *req);

    /* Process websocket frame. */
    void     (*websocket_handler)(nxt_unit_websocket_frame_t *ws);

    /* Connection closed. */
    void     (*close_handler)(nxt_unit_request_info_t *req);

    /* Add new Unit port to communicate with process pid. Optional. */
    int      (*add_port)(nxt_unit_ctx_t *, nxt_unit_port_t *port);

    /* Remove previously added port. Optional. */
    void     (*remove_port)(nxt_unit_t *, nxt_unit_ctx_t *,
                            nxt_unit_port_t *port);

    /* Remove all data associated with process pid including ports. Optional. */
    void     (*remove_pid)(nxt_unit_t *, pid_t pid);

    /* Gracefully quit the application. Optional. */
    void     (*quit)(nxt_unit_ctx_t *);

    /* Shared memory release acknowledgement. Optional. */
    void     (*shm_ack_handler)(nxt_unit_ctx_t *);

    /*
     * Send data and control to process pid using port id. Optional.
     * libunit sends some wake-ups non-blocking: a callback must check
     * nxt_unit_port_send_flags() and, when it has MSG_DONTWAIT, send without
     * blocking and return 0 on EAGAIN.  A blocking send there can hang the
     * wake-up of a context that is freed while its peer's socket is full.
     */
    ssize_t  (*port_send)(nxt_unit_ctx_t *, nxt_unit_port_t *port,
                 const void *buf, size_t buf_size,
                 const void *oob, size_t oob_size);

    /* Receive data on port id. Optional. */
    ssize_t  (*port_recv)(nxt_unit_ctx_t *, nxt_unit_port_t *port,
                 void *buf, size_t buf_size, void *oob, size_t *oob_size);

    int      (*ready_handler)(nxt_unit_ctx_t *);
};


struct nxt_unit_init_s {
    void                  *data;     /* Opaque pointer to user-defined data. */
    void                  *ctx_data; /* Opaque pointer to user-defined data. */
    int                   max_pending_requests;

    uint32_t              request_data_size;
    uint32_t              shm_limit;
    uint32_t              request_limit;

    nxt_unit_callbacks_t  callbacks;

    nxt_unit_port_t       ready_port;
    uint32_t              ready_stream;
    nxt_unit_port_t       router_port;
    nxt_unit_port_t       read_port;
    int                   shared_port_fd;
    int                   shared_queue_fd;
    int                   log_fd;
};


typedef ssize_t (*nxt_unit_read_func_t)(nxt_unit_read_info_t *read_info,
    void *dst, size_t size);


struct nxt_unit_read_info_s {
    nxt_unit_read_func_t  read;
    int                   eof;
    uint32_t              buf_size;
    void                  *data;
};


/*
 * Initialize Unit application library with necessary callbacks and
 * ready/reply port parameters, send 'READY' response to main.
 */
nxt_unit_ctx_t *nxt_unit_init(nxt_unit_init_t *);

/*
 * Main function, useful in case the application does not have its own event
 * loop. nxt_unit_run() starts an infinite message wait and process loop.
 *
 *  for (;;) {
 *      app_lib->port_recv(...);
 *      nxt_unit_process_msg(...);
 *  }
 *
 * The function returns normally when a QUIT message is received from Unit.
 */
int nxt_unit_run(nxt_unit_ctx_t *);

int nxt_unit_run_ctx(nxt_unit_ctx_t *ctx);

int nxt_unit_run_shared(nxt_unit_ctx_t *ctx);

/*
 * Inside a port_send callback: the sendmsg() flags libunit would have used
 * (MSG_DONTWAIT for wake-ups that must not block).  A callback that cannot
 * deliver a MSG_DONTWAIT send without blocking returns 0 instead.
 */
int nxt_unit_port_send_flags(nxt_unit_ctx_t *ctx);

nxt_unit_request_info_t *nxt_unit_dequeue_request(nxt_unit_ctx_t *ctx);

/*
 * Receive and process one message, and invoke configured callbacks.
 *
 * If the application implements its own event loop, each datagram received
 * from the port socket should be initially processed by unit.  This function
 * may invoke other application-defined callback for message processing.
 */
int nxt_unit_run_once(nxt_unit_ctx_t *ctx);

/*
 * Process one message from "port", for an integration that drives its own
 * event loop.  The call does not wait for a message.  It returns:
 *
 * - NXT_UNIT_OK: call again.  The call processed a message, or it found
 *   no message and a FINISH retry is pending.  Get the delay before the
 *   next call from nxt_unit_detached_retry_timeout().
 * - NXT_UNIT_AGAIN: do not call again until the port becomes readable.
 *   The call found no message and no retry is pending, or the context is
 *   offline after the call: a QUIT was processed, or a retry completed a
 *   deferred graceful quit, or the retries gave up.
 * - NXT_UNIT_ERROR: the worker is closing.  Do not call again.
 *
 * A QUIT runs the quit callback inside the call.  When that callback calls
 * nxt_unit_done(), the context can be freed when the call returns.  So
 * after NXT_UNIT_AGAIN or NXT_UNIT_ERROR the caller must not use ctx or
 * port again.  Only after NXT_UNIT_OK may it call
 * nxt_unit_detached_retry_timeout().
 */
int nxt_unit_process_port_msg(nxt_unit_ctx_t *ctx, nxt_unit_port_t *port);

/*
 * Get the delay before the next nxt_unit_process_port_msg() call, in
 * milliseconds, for an integration that drives its own event loop.  Use it
 * only after nxt_unit_process_port_msg() returns NXT_UNIT_OK.  After
 * NXT_UNIT_AGAIN or NXT_UNIT_ERROR the context can be freed already, see
 * nxt_unit_process_port_msg().  NXT_UNIT_OK means "call again".  Usually
 * the call processed a message and more can wait.  But the call also
 * returns NXT_UNIT_OK when it found no message and a FINISH retry is
 * pending (see nxt_unit_request_done_detached()).  Then the next retry is
 * not due until a deadline, and a call before it only receives.
 *
 * The function returns:
 *
 * - -1: no retry is pending, or the context is offline.  Call again at
 *   once, as for any NXT_UNIT_OK.
 * - 0: call again at once.  The retry is due now, or the last
 *   nxt_unit_process_port_msg() call on the context processed a message.
 * - more than 0: the last call found no message.  Call again after this
 *   many milliseconds, or earlier when the port becomes readable.
 *
 * The value is not more than INT_MAX.
 */
int nxt_unit_detached_retry_timeout(nxt_unit_ctx_t *ctx);

/* Destroy application library object. */
void nxt_unit_done(nxt_unit_ctx_t *);

/*
 * Allocate and initialize a new execution context with a new listen port to
 * process requests in another thread.
 */
nxt_unit_ctx_t *nxt_unit_ctx_alloc(nxt_unit_ctx_t *, void *);

/* Initialize port_id, calculate hash. */
void nxt_unit_port_id_init(nxt_unit_port_id_t *port_id, pid_t pid, uint16_t id);

/* Calculates hash for given field name. */
uint16_t nxt_unit_field_hash(const char* name, size_t name_length);

/* Group duplicate fields for easy enumeration. */
void nxt_unit_request_group_dup_fields(nxt_unit_request_info_t *req);

/*
 * Allocate response structure capable of storing a limited number of fields.
 * The structure may be accessed directly via req->response pointer or
 * filled step-by-step using functions add_field and add_content.
 */
int nxt_unit_response_init(nxt_unit_request_info_t *req,
    uint16_t status, uint32_t max_fields_count, uint32_t max_fields_size);

/*
 * The same, but does not wait for shared memory: returns NXT_UNIT_AGAIN when
 * there is not enough of it now.  The shm_ack_handler callback is called when
 * the router frees some, but call again after a while in any case.
 */
int nxt_unit_response_init_nb(nxt_unit_request_info_t *req,
    uint16_t status, uint32_t max_fields_count, uint32_t max_fields_size);

int nxt_unit_response_realloc(nxt_unit_request_info_t *req,
    uint32_t max_fields_count, uint32_t max_fields_size);

int nxt_unit_response_is_init(nxt_unit_request_info_t *req);

int nxt_unit_response_add_field(nxt_unit_request_info_t *req,
    const char* name, uint8_t name_length,
    const char* value, uint32_t value_length);

int nxt_unit_response_add_content(nxt_unit_request_info_t *req,
    const void* src, uint32_t size);

/*
 * Send the prepared response to the Unit server.  The Response structure is
 * destroyed during this call.
 */
int nxt_unit_response_send(nxt_unit_request_info_t *req);

int nxt_unit_response_is_sent(nxt_unit_request_info_t *req);

nxt_unit_buf_t *nxt_unit_response_buf_alloc(nxt_unit_request_info_t *req,
    uint32_t size);

int nxt_unit_request_is_websocket_handshake(nxt_unit_request_info_t *req);

int nxt_unit_response_upgrade(nxt_unit_request_info_t *req);

int nxt_unit_response_is_websocket(nxt_unit_request_info_t *req);

nxt_unit_request_info_t *nxt_unit_get_request_info_from_data(void *data);

int nxt_unit_buf_send(nxt_unit_buf_t *buf);

void nxt_unit_buf_free(nxt_unit_buf_t *buf);

nxt_unit_buf_t *nxt_unit_buf_next(nxt_unit_buf_t *buf);

uint32_t nxt_unit_buf_max(void);

uint32_t nxt_unit_buf_min(void);

int nxt_unit_response_write(nxt_unit_request_info_t *req, const void *start,
    size_t size);

ssize_t nxt_unit_response_write_nb(nxt_unit_request_info_t *req,
    const void *start, size_t size, size_t min_size);

int nxt_unit_response_write_cb(nxt_unit_request_info_t *req,
    nxt_unit_read_info_t *read_info);

ssize_t nxt_unit_request_read(nxt_unit_request_info_t *req, void *dst,
    size_t size);

ssize_t nxt_unit_request_readline_size(nxt_unit_request_info_t *req,
    size_t max_size);

void nxt_unit_request_done(nxt_unit_request_info_t *req, int rc);

/*
 * Finish a request the way nxt_unit_request_done() does, and tell the router
 * that this worker is still running: the application has answered the client
 * but has not returned, so the process is busy even though it has no request.
 *
 * Without this the router counts such a worker idle the moment the response
 * goes out.  It then hands the worker's slot back to "processes": {"max"},
 * and its idle timer can reap a process that is still executing.
 *
 * libunit reports the work finished by itself, once the request handler
 * returns; the application does not have to pair this call with anything.
 * That covers the requests libunit hands to the handler, not one taken with
 * nxt_unit_dequeue_request().  libunit tracks the state per context and the
 * router counts the reports per worker, so several contexts of one worker
 * may run detached work at once: the worker stays busy until the last of
 * them returns.  PHP's fastcgi_finish_request() is the caller this exists
 * for, and PHP runs one context.
 *
 * The report to the router can fail.  Then libunit retries it from its
 * read loops and from nxt_unit_process_port_msg().  The router holds the
 * worker busy until a retry succeeds.  In that time nothing wakes an
 * integration that drives its own event loop.  So while a retry is
 * pending, nxt_unit_process_port_msg() returns NXT_UNIT_OK, and not
 * NXT_UNIT_AGAIN, to ask for the next call.  The call never waits for the
 * retry backoff, because a wait would block the event loop.  It keeps a
 * deadline instead, and a call before the deadline only receives.  An
 * integration that calls again on NXT_UNIT_OK must not call at once each
 * time, or its loop spins until the deadline.  It gets the delay for the
 * next call from nxt_unit_detached_retry_timeout().  The retries give up
 * after about 0.8 s and close the worker.
 */
void nxt_unit_request_done_detached(nxt_unit_request_info_t *req, int rc);

/*
 * Set the function that libunit calls when the client of a request is gone
 * before the end of the response.  Set it after nxt_unit_init(), before the
 * application gets a request.
 *
 * This is not close_handler.  The request still belongs to the application,
 * which can write to it (the data is dropped) and must still end it with
 * nxt_unit_request_done(), in the handler or later.  The call can come more
 * than once for a request, and only after the response has begun.  It runs
 * in the thread that reads the port of the context.
 *
 * If other threads end requests, the request can end while the function
 * starts, and "req" can then hold another request.  Such an application must
 * keep its own list of requests under a lock, and take a request off the list
 * before nxt_unit_request_done().  A request that the function finds in the
 * list cannot end while the lock is held, and nxt_unit_request_abort_seen()
 * tells whether it is the right one.
 */
void nxt_unit_set_abort_handler(nxt_unit_t *unit,
    void (*handler)(nxt_unit_request_info_t *req));

/*
 * Whether the client of the request is gone.  For a request handler that
 * blocks: the call also looks for the news that waits in the port of the
 * context.  It does not wait.  Call it in the thread that runs the context.
 */
int nxt_unit_request_is_aborted(nxt_unit_request_info_t *req);

/*
 * The same without a look into the port: whether the news has been read.  For
 * the abort handler of an application that ends requests in other threads.
 */
int nxt_unit_request_abort_seen(nxt_unit_request_info_t *req);


int nxt_unit_websocket_send(nxt_unit_request_info_t *req, uint8_t opcode,
    uint8_t last, const void *start, size_t size);

int nxt_unit_websocket_sendv(nxt_unit_request_info_t *req, uint8_t opcode,
    uint8_t last, const struct iovec *iov, int iovcnt);

ssize_t nxt_unit_websocket_read(nxt_unit_websocket_frame_t *ws, void *dst,
    size_t size);

int nxt_unit_websocket_retain(nxt_unit_websocket_frame_t *ws);

void nxt_unit_websocket_done(nxt_unit_websocket_frame_t *ws);


void *nxt_unit_malloc(nxt_unit_ctx_t *ctx, size_t size);

void nxt_unit_free(nxt_unit_ctx_t *ctx, void *p);

#if defined __has_attribute

#if __has_attribute(format)

#define NXT_ATTR_FORMAT  __attribute__((format(printf, 3, 4)))

#endif

#endif


#if !defined(NXT_ATTR_FORMAT)

#define NXT_ATTR_FORMAT

#endif


void nxt_unit_log(nxt_unit_ctx_t *ctx, int level, const char* fmt, ...)
    NXT_ATTR_FORMAT;

void nxt_unit_req_log(nxt_unit_request_info_t *req, int level,
    const char* fmt, ...) NXT_ATTR_FORMAT;

#if (NXT_DEBUG)

#define nxt_unit_debug(ctx, fmt, ARGS...) \
    nxt_unit_log(ctx, NXT_UNIT_LOG_DEBUG, fmt, ##ARGS)

#define nxt_unit_req_debug(req, fmt, ARGS...) \
    nxt_unit_req_log(req, NXT_UNIT_LOG_DEBUG, fmt, ##ARGS)

#else

#define nxt_unit_debug(ctx, fmt, ARGS...)

#define nxt_unit_req_debug(req, fmt, ARGS...)

#endif


#define nxt_unit_warn(ctx, fmt, ARGS...) \
    nxt_unit_log(ctx, NXT_UNIT_LOG_WARN, fmt, ##ARGS)

#define nxt_unit_req_warn(req, fmt, ARGS...) \
    nxt_unit_req_log(req, NXT_UNIT_LOG_WARN, fmt, ##ARGS)

#define nxt_unit_error(ctx, fmt, ARGS...) \
    nxt_unit_log(ctx, NXT_UNIT_LOG_ERR, fmt, ##ARGS)

#define nxt_unit_req_error(req, fmt, ARGS...) \
    nxt_unit_req_log(req, NXT_UNIT_LOG_ERR, fmt, ##ARGS)

#define nxt_unit_alert(ctx, fmt, ARGS...) \
    nxt_unit_log(ctx, NXT_UNIT_LOG_ALERT, fmt, ##ARGS)

#define nxt_unit_req_alert(req, fmt, ARGS...) \
    nxt_unit_req_log(req, NXT_UNIT_LOG_ALERT, fmt, ##ARGS)


#if (NXT_TESTS)
void     nxt_unit_test_send_detached_failures(unsigned int failures);
void     nxt_unit_test_send_detached_finish_failures(unsigned int failures);
unsigned int  nxt_unit_test_send_detached_finish_injected(void);
void     nxt_unit_test_request_info_failures(unsigned int failures);
uint8_t  nxt_unit_test_ctx_detached(nxt_unit_ctx_t *ctx);
uint8_t  nxt_unit_test_ctx_detached_retries(nxt_unit_ctx_t *ctx);
void     nxt_unit_test_ctx_set_detached(nxt_unit_ctx_t *ctx, uint8_t val);
void     nxt_unit_test_ctx_set_detached_retries(nxt_unit_ctx_t *ctx,
    uint8_t val);
uint8_t  nxt_unit_test_ctx_detached_unreported(nxt_unit_ctx_t *ctx);
void     nxt_unit_test_ctx_detached_start(nxt_unit_ctx_t *ctx);
void     nxt_unit_test_ctx_detached_done(nxt_unit_ctx_t *ctx);
int      nxt_unit_test_ctx_detached_retry(nxt_unit_ctx_t *ctx);
nxt_unit_port_t  *nxt_unit_test_ctx_read_port(nxt_unit_ctx_t *ctx);
void     *nxt_unit_test_port_queue(nxt_unit_port_t *port);
int      nxt_unit_test_wait_shm_ack(nxt_unit_ctx_t *ctx, size_t *held);
size_t   nxt_unit_test_parked_rbufs(nxt_unit_ctx_t *ctx);
int      nxt_unit_test_port_awaited(nxt_unit_ctx_t *ctx, pid_t pid,
    uint16_t id);
uint64_t nxt_unit_test_detached_now(void);
uint8_t  nxt_unit_test_ctx_online(nxt_unit_ctx_t *ctx);
void     nxt_unit_test_ctx_set_quit_pending(nxt_unit_ctx_t *ctx,
             uint8_t quit_param);
uint8_t  nxt_unit_test_ctx_ready(nxt_unit_ctx_t *ctx);
void     nxt_unit_test_ctx_set_ready(nxt_unit_ctx_t *ctx, uint8_t val);
void     nxt_unit_test_ctx_quit_graceful(nxt_unit_ctx_t *ctx);
int      nxt_unit_test_add_queue_port(nxt_unit_ctx_t *ctx, pid_t pid,
    uint16_t id, int out_fd, void *queue);
void     nxt_unit_test_new_mmap_failures(unsigned int failures);
void     nxt_unit_test_shm_probe_failures(unsigned int failures);
void     nxt_unit_test_read_buf_failures(unsigned int failures);
void     nxt_unit_test_passcred_failure(unsigned int n);
void     nxt_unit_test_passcred_sockets(int fds[2]);
int      nxt_unit_test_memcasecmp(const void *p1, const void *p2,
    size_t length);
#endif

#if (NXT_TESTS || NXT_FUZZ_BUILD)
int      nxt_unit_test_process_msg(nxt_unit_ctx_t *ctx, const void *msg,
    size_t size, int fd);
int      nxt_unit_test_process_shared_msg(nxt_unit_ctx_t *ctx,
    const void *msg, size_t size, int fd);
#endif


#endif /* _NXT_UNIT_H_INCLUDED_ */
