
/*
 * Copyright (C) NGINX, Inc.
 */

#include "nxt_main.h"
#include "nxt_port_memory_int.h"
#include "nxt_checked.h"
#include "nxt_span.h"
#include "nxt_socket_msg.h"
#include "nxt_port_queue.h"
#include "nxt_app_queue.h"
#include "nxt_usdt.h"

#include "nxt_unit.h"
#include "nxt_unit_request.h"
#include "nxt_unit_response.h"
#include "nxt_unit_websocket.h"

#include "nxt_websocket.h"

#if (NXT_HAVE_MEMFD_CREATE)
#if (NXT_HAVE_LINUX_MEMFD_H)
#include <linux/memfd.h>
#else
#include <sys/mman.h>
#endif
#endif

/* nxt_unit_websocket_retain() copies a frame of up to this size. */
#define NXT_UNIT_WEBSOCKET_COPY_SIZE  (PORT_MMAP_CHUNK_SIZE / 4)

#define NXT_UNIT_MAX_PLAIN_SIZE  1024
#define NXT_UNIT_LOCAL_BUF_SIZE  \
    (NXT_UNIT_MAX_PLAIN_SIZE + sizeof(nxt_port_msg_t))
#define NXT_UNIT_RESPONSE_PLAIN_ALLOC  \
    (NXT_UNIT_MAX_PLAIN_SIZE - sizeof(nxt_port_msg_t))

/* The most data a plain message can carry and still fit a queue item. */
#define NXT_UNIT_QUEUE_PLAIN_SIZE  \
    (NXT_PORT_QUEUE_MSG_SIZE - sizeof(nxt_port_msg_t))

/* nxt_unit_impl_t.shm: what the outgoing shared memory last showed. */
#define NXT_UNIT_SHM_UNKNOWN  0
#define NXT_UNIT_SHM_OK       1
#define NXT_UNIT_SHM_FAILED   2     /* A new segment failed. */
#define NXT_UNIT_SHM_FULL     3     /* At the "shm" limit, no free chunk. */

/* Seconds before a small buffer tries shared memory again after FAILED. */
#define NXT_UNIT_SHM_RETRY    60

/* nxt_unit_request_info_impl_t.queue_state; see nxt_unit_req_send(). */
#define NXT_UNIT_REQ_UNQUEUED  0    /* No message in the queue yet. */
#define NXT_UNIT_REQ_QUEUED    1    /* Messages in the queue. */
#define NXT_UNIT_REQ_SOCKET    2    /* On the socket until the last one. */
#define NXT_UNIT_REQ_FAILED    3    /* The drain failed; nothing more goes. */

/* nxt_unit_req_queue_drain(): yields, then sleeps of 100 us, up to 1 s. */
#define NXT_UNIT_DRAIN_YIELDS   100
#define NXT_UNIT_DRAIN_TIMEOUT  1000    /* Milliseconds. */

/*
 * Wire-protocol QUIT mode selector.  The canonical enum lives in
 * src/nxt_port.h alongside NXT_PORT_MSG_QUIT itself; the aliases
 * below preserve the original local names without risking divergence
 * from the daemon-side usage (the preprocessor substitutes the same
 * enum value into every reference, so a compile-time mismatch is
 * impossible).
 */
#define NXT_QUIT_NORMAL    NXT_PORT_QUIT_NORMAL
#define NXT_QUIT_GRACEFUL  NXT_PORT_QUIT_GRACEFUL

typedef struct nxt_unit_impl_s                  nxt_unit_impl_t;
typedef struct nxt_unit_mmap_s                  nxt_unit_mmap_t;
typedef struct nxt_unit_mmaps_s                 nxt_unit_mmaps_t;
typedef struct nxt_unit_process_s               nxt_unit_process_t;
typedef struct nxt_unit_mmap_buf_s              nxt_unit_mmap_buf_t;
typedef struct nxt_unit_recv_msg_s              nxt_unit_recv_msg_t;
typedef struct nxt_unit_read_buf_s              nxt_unit_read_buf_t;
typedef struct nxt_unit_ctx_impl_s              nxt_unit_ctx_impl_t;
typedef struct nxt_unit_port_impl_s             nxt_unit_port_impl_t;
typedef struct nxt_unit_request_info_impl_s     nxt_unit_request_info_impl_t;
typedef struct nxt_unit_websocket_frame_impl_s  nxt_unit_websocket_frame_impl_t;

static nxt_unit_impl_t *nxt_unit_create(nxt_unit_init_t *init);
static int nxt_unit_ctx_init(nxt_unit_impl_t *lib,
    nxt_unit_ctx_impl_t *ctx_impl, void *data);
nxt_inline void nxt_unit_ctx_use(nxt_unit_ctx_t *ctx);
nxt_inline void nxt_unit_ctx_release(nxt_unit_ctx_t *ctx);
nxt_inline void nxt_unit_lib_use(nxt_unit_impl_t *lib);
nxt_inline void nxt_unit_lib_release(nxt_unit_impl_t *lib);
nxt_inline void nxt_unit_mmap_buf_insert(nxt_unit_mmap_buf_t **head,
    nxt_unit_mmap_buf_t *mmap_buf);
nxt_inline void nxt_unit_mmap_buf_insert_tail(nxt_unit_mmap_buf_t **prev,
    nxt_unit_mmap_buf_t *mmap_buf);
nxt_inline void nxt_unit_mmap_buf_unlink(nxt_unit_mmap_buf_t *mmap_buf);
static int nxt_unit_read_env(nxt_unit_port_t *ready_port,
    nxt_unit_port_t *router_port, nxt_unit_port_t *read_port,
    int *shared_port_fd, int *shared_queue_fd,
    int *log_fd, uint32_t *stream, uint32_t *shm_limit,
    uint32_t *request_limit);
static int nxt_unit_ready(nxt_unit_ctx_t *ctx, int ready_fd, uint32_t stream,
    int queue_fd);
static int nxt_unit_process_read_msg(nxt_unit_ctx_t *ctx,
    nxt_unit_read_buf_t *rbuf);
static int nxt_unit_process_msg(nxt_unit_ctx_t *ctx, nxt_unit_read_buf_t *rbuf,
    nxt_unit_request_info_t **preq, nxt_bool_t *lost);
static int nxt_unit_process_new_port(nxt_unit_ctx_t *ctx,
    nxt_unit_recv_msg_t *recv_msg);
static int nxt_unit_ctx_ready(nxt_unit_ctx_t *ctx);
static int nxt_unit_process_req_headers(nxt_unit_ctx_t *ctx,
    nxt_unit_recv_msg_t *recv_msg, nxt_unit_request_info_t **preq);
static void nxt_unit_ctx_detached_start(nxt_unit_ctx_t *ctx);
static void nxt_unit_ctx_detached_done(nxt_unit_ctx_t *ctx);
static int nxt_unit_ctx_detached_retry(nxt_unit_ctx_t *ctx);
static int nxt_unit_detached_timeout(nxt_unit_ctx_impl_t *ctx_impl);
static int nxt_unit_detached_poll(nxt_unit_ctx_t *ctx, int fd);
static uint64_t nxt_unit_detached_now(void);
static uint64_t nxt_unit_detached_delay(nxt_unit_ctx_impl_t *ctx_impl,
    uint64_t now);
static int nxt_unit_detached_wake(nxt_unit_ctx_impl_t *ctx_impl);
static int nxt_unit_send_detached(nxt_unit_ctx_t *ctx, uint8_t state);
static int nxt_unit_process_req_body(nxt_unit_ctx_t *ctx,
    nxt_unit_recv_msg_t *recv_msg);
static int nxt_unit_request_check_response_port(nxt_unit_request_info_t *req,
    nxt_unit_port_id_t *port_id);
static int nxt_unit_send_req_headers_ack(nxt_unit_request_info_t *req);
static void nxt_unit_request_hold(nxt_unit_request_info_t *req);
static void nxt_unit_request_unhold(nxt_unit_request_info_t *req);
static void nxt_unit_req_headers_fail(nxt_unit_ctx_t *ctx,
    nxt_unit_recv_msg_t *recv_msg);
static void nxt_unit_request_msg_lost(nxt_unit_ctx_t *ctx,
    nxt_port_msg_t *port_msg);
static int nxt_unit_process_websocket(nxt_unit_ctx_t *ctx,
    nxt_unit_recv_msg_t *recv_msg);
static int nxt_unit_process_shm_ack(nxt_unit_ctx_t *ctx);
static nxt_unit_request_info_impl_t *nxt_unit_request_info_get(
    nxt_unit_ctx_t *ctx);
static void nxt_unit_request_info_release(nxt_unit_request_info_t *req);
static void nxt_unit_request_info_free(nxt_unit_request_info_impl_t *req);
static nxt_unit_websocket_frame_impl_t *nxt_unit_websocket_frame_get(
    nxt_unit_ctx_t *ctx);
static void nxt_unit_websocket_frame_release(nxt_unit_websocket_frame_t *ws);
static void nxt_unit_websocket_frame_free(nxt_unit_ctx_t *ctx,
    nxt_unit_websocket_frame_impl_t *ws);
static nxt_unit_mmap_buf_t *nxt_unit_mmap_buf_get(nxt_unit_ctx_t *ctx);
static void nxt_unit_mmap_buf_release(nxt_unit_mmap_buf_t *mmap_buf);
static int nxt_unit_mmap_buf_send(nxt_unit_request_info_t *req,
    nxt_unit_mmap_buf_t *mmap_buf, int last);
static void nxt_unit_mmap_buf_free(nxt_unit_mmap_buf_t *mmap_buf);
static void nxt_unit_free_outgoing_buf(nxt_unit_mmap_buf_t *mmap_buf);
static nxt_unit_read_buf_t *nxt_unit_read_buf_get(nxt_unit_ctx_t *ctx);
static nxt_unit_read_buf_t *nxt_unit_read_buf_get_impl(
    nxt_unit_ctx_impl_t *ctx_impl);
static void nxt_unit_read_buf_release(nxt_unit_ctx_t *ctx,
    nxt_unit_read_buf_t *rbuf);
static nxt_unit_read_buf_t *nxt_unit_read_buf_shrink(nxt_unit_ctx_t *ctx,
    nxt_unit_read_buf_t *rbuf);
static nxt_unit_mmap_buf_t *nxt_unit_request_preread(
    nxt_unit_request_info_t *req, size_t size);
static ssize_t nxt_unit_buf_read(nxt_unit_buf_t **b, uint64_t *len, void *dst,
    size_t size);
static nxt_port_mmap_header_t *nxt_unit_mmap_get(nxt_unit_ctx_t *ctx,
    nxt_unit_port_t *port, nxt_chunk_id_t *c, int *n, int min_n, int probe,
    int nowait);
static int nxt_unit_send_oosm(nxt_unit_ctx_t *ctx, nxt_unit_port_t *port);
static int nxt_unit_wait_shm_ack(nxt_unit_ctx_t *ctx);
static nxt_unit_mmap_t *nxt_unit_mmap_at(nxt_unit_mmaps_t *mmaps, uint32_t i);
static nxt_port_mmap_header_t *nxt_unit_new_mmap(nxt_unit_ctx_t *ctx,
    nxt_unit_port_t *port, int n);
static int nxt_unit_shm_open(nxt_unit_ctx_t *ctx, size_t size);
static int nxt_unit_send_mmap(nxt_unit_ctx_t *ctx, nxt_unit_port_t *port,
    int fd);
static int nxt_unit_get_outgoing_buf(nxt_unit_request_info_t *req,
    uint32_t size, uint32_t min_size, nxt_unit_mmap_buf_t *mmap_buf,
    char *local_buf, int nowait);
static int nxt_unit_incoming_mmap(nxt_unit_ctx_t *ctx, pid_t pid, int fd);

static void nxt_unit_awake_ctx(nxt_unit_ctx_t *ctx,
    nxt_unit_ctx_impl_t *ctx_impl);
static void nxt_unit_awake_port(nxt_unit_ctx_t *ctx, nxt_unit_port_t *port);
static int nxt_unit_mmaps_init(nxt_unit_mmaps_t *mmaps);
nxt_inline void nxt_unit_process_use(nxt_unit_process_t *process);
nxt_inline void nxt_unit_process_release(nxt_unit_process_t *process);
static void nxt_unit_mmaps_destroy(nxt_unit_mmaps_t *mmaps);
static int nxt_unit_check_rbuf_mmap(nxt_unit_ctx_t *ctx,
    nxt_unit_mmaps_t *mmaps, pid_t pid, uint32_t id,
    nxt_port_mmap_header_t **hdr, nxt_unit_read_buf_t *rbuf);
static int nxt_unit_mmap_read(nxt_unit_ctx_t *ctx,
    nxt_unit_recv_msg_t *recv_msg, nxt_unit_read_buf_t *rbuf);
static int nxt_unit_get_mmap(nxt_unit_ctx_t *ctx, pid_t pid, uint32_t id);
static void nxt_unit_unpark_rbufs(nxt_unit_ctx_t *ctx,
    nxt_queue_t *awaiting_rbuf);
static void nxt_unit_take_awaiting_rbufs(nxt_queue_t *awaiting_rbuf,
    nxt_unit_mmap_t *mm);
static int nxt_unit_rbuf_is_parked(nxt_unit_mmap_t *mm,
    nxt_unit_read_buf_t *rbuf);
static int nxt_unit_process_mmap_refused(nxt_unit_ctx_t *ctx);
static void nxt_unit_mmap_release(nxt_unit_ctx_t *ctx,
    nxt_port_mmap_header_t *hdr, void *start, uint32_t size);
static int nxt_unit_send_shm_ack(nxt_unit_ctx_t *ctx, pid_t pid);

static nxt_unit_process_t *nxt_unit_process_get(nxt_unit_ctx_t *ctx, pid_t pid);
static nxt_unit_process_t *nxt_unit_process_find(nxt_unit_impl_t *lib,
    pid_t pid, int remove);
static nxt_unit_process_t *nxt_unit_process_pop_first(nxt_unit_impl_t *lib);
static nxt_unit_buf_t *nxt_unit_response_buf_alloc_impl(
    nxt_unit_request_info_t *req, uint32_t size, int *nb_rc);
static int nxt_unit_run_once_impl(nxt_unit_ctx_t *ctx);
static nxt_bool_t nxt_unit_port_socket_ready(nxt_unit_port_t *port);
static int nxt_unit_read_buf(nxt_unit_ctx_t *ctx, nxt_unit_read_buf_t *rbuf);
static int nxt_unit_chk_ready(nxt_unit_ctx_t *ctx);
static int nxt_unit_process_pending_rbuf(nxt_unit_ctx_t *ctx);
static void nxt_unit_process_ready_req(nxt_unit_ctx_t *ctx);
nxt_inline int nxt_unit_is_read_queue(nxt_unit_read_buf_t *rbuf);
nxt_inline int nxt_unit_is_read_socket(nxt_unit_read_buf_t *rbuf);
nxt_inline int nxt_unit_is_shm_ack(nxt_unit_read_buf_t *rbuf);
nxt_inline int nxt_unit_is_quit(nxt_unit_read_buf_t *rbuf);
nxt_inline int nxt_unit_is_mmap(nxt_unit_read_buf_t *rbuf);
nxt_inline int nxt_unit_is_mmap_refused(nxt_unit_read_buf_t *rbuf);
nxt_inline int nxt_unit_is_ordered(nxt_unit_read_buf_t *rbuf);
nxt_inline int nxt_unit_is_socket_quit(nxt_unit_read_buf_t *rbuf);
static int nxt_unit_process_port_msg_impl(nxt_unit_ctx_t *ctx,
    nxt_unit_port_t *port);
static void nxt_unit_ctx_free(nxt_unit_ctx_impl_t *ctx_impl);
static void nxt_unit_ctx_free_rbufs(nxt_unit_impl_t *lib,
    nxt_unit_ctx_impl_t *ctx_impl);
static void nxt_unit_read_buf_drop(nxt_unit_ctx_impl_t *ctx_impl,
    nxt_unit_read_buf_t *rbuf);
static nxt_unit_port_t *nxt_unit_create_port(nxt_unit_ctx_t *ctx);

static int nxt_unit_send_port(nxt_unit_ctx_t *ctx, nxt_unit_port_t *dst,
    nxt_unit_port_t *port, int queue_fd);

nxt_inline void nxt_unit_port_use(nxt_unit_port_t *port);
nxt_inline void nxt_unit_port_release(nxt_unit_port_t *port);
static nxt_unit_port_t *nxt_unit_add_port(nxt_unit_ctx_t *ctx,
    nxt_unit_port_t *port, void *queue);
static void nxt_unit_process_awaiting_req(nxt_unit_ctx_t *ctx,
    nxt_queue_t *awaiting_req);
static void nxt_unit_ctx_unpark_req(nxt_unit_impl_t *lib,
    nxt_unit_ctx_impl_t *ctx_impl);
static void nxt_unit_process_port_refused(nxt_unit_ctx_t *ctx,
    nxt_unit_recv_msg_t *recv_msg);
static void nxt_unit_remove_port(nxt_unit_impl_t *lib, nxt_unit_ctx_t *ctx,
    nxt_unit_port_id_t *port_id);
static nxt_unit_port_t *nxt_unit_remove_port_unsafe(nxt_unit_impl_t *lib,
    nxt_unit_port_id_t *port_id);
static void nxt_unit_remove_pid(nxt_unit_impl_t *lib, pid_t pid);
static void nxt_unit_remove_process(nxt_unit_impl_t *lib,
    nxt_unit_process_t *process);
static void nxt_unit_quit(nxt_unit_ctx_t *ctx, uint8_t quit_param);
static void nxt_unit_quit_lost_fd(nxt_unit_ctx_t *ctx, nxt_bool_t *lost);
static void nxt_unit_check_quit_pending(nxt_unit_ctx_t *ctx);
static void nxt_unit_claim_done(nxt_unit_ctx_t *ctx);
static void nxt_unit_send_quit(nxt_unit_ctx_t *ctx,
    nxt_unit_ctx_impl_t *target, uint8_t quit_param);
static void nxt_unit_take_quit(nxt_unit_ctx_t *ctx, nxt_atomic_uint_t pending);
static int nxt_unit_get_port(nxt_unit_ctx_t *ctx, nxt_unit_port_id_t *port_id);
static int nxt_unit_response_port_ready(nxt_unit_request_info_t *req);
static ssize_t nxt_unit_port_send(nxt_unit_ctx_t *ctx,
    nxt_unit_port_t *port, const void *buf, size_t buf_size,
    const nxt_send_oob_t *oob);
static ssize_t nxt_unit_req_send(nxt_unit_request_info_t *req,
    const void *buf, size_t buf_size);
static int nxt_unit_req_queue_drain(nxt_unit_request_info_t *req);
static void nxt_unit_req_send_error(nxt_unit_request_info_t *req);
static ssize_t nxt_unit_port_send_impl(nxt_unit_ctx_t *ctx,
    nxt_unit_port_t *port, const void *buf, size_t buf_size,
    const nxt_send_oob_t *oob, int queue, nxt_nncq_atomic_t *pos, int flags);
static ssize_t nxt_unit_sendmsg(nxt_unit_ctx_t *ctx, nxt_unit_port_t *port,
    int fd, const void *buf, size_t buf_size, const nxt_send_oob_t *oob,
    int flags);
static int nxt_unit_ctx_port_recv(nxt_unit_ctx_t *ctx, nxt_unit_port_t *port,
    nxt_unit_read_buf_t *rbuf);
static int nxt_unit_ctx_port_wait(nxt_unit_ctx_t *ctx, nxt_unit_port_t *port,
    nxt_unit_read_buf_t *rbuf, int router_fd);
nxt_inline void nxt_unit_rbuf_cpy(nxt_unit_read_buf_t *dst,
    nxt_unit_read_buf_t *src);
static int nxt_unit_shared_port_recv(nxt_unit_ctx_t *ctx, nxt_unit_port_t *port,
    nxt_unit_read_buf_t *rbuf);
static int nxt_unit_port_recv(nxt_unit_ctx_t *ctx, nxt_unit_port_t *port,
    nxt_unit_read_buf_t *rbuf);
static int nxt_unit_port_queue_recv(nxt_unit_port_t *port,
    nxt_unit_read_buf_t *rbuf);
static int nxt_unit_app_queue_recv(nxt_unit_ctx_t *ctx, nxt_unit_port_t *port,
    nxt_unit_read_buf_t *rbuf);
/* Non-static so src/test/nxt_unit_close_test.c can drive it directly. */
int nxt_unit_close_impl(int fd, const char *from, int line);

/*
 * A failed close() is almost always a double-close, but the bare
 * "close(N) failed: EBADF" alert names neither which of the many
 * nxt_unit_close() sites issued it nor who closed N first.  Capture the
 * caller so the alert is self-locating, and consult a small ring of recent
 * successful closes (see nxt_unit_close_impl) to name the prior closer.
 */
#define nxt_unit_close(fd)  nxt_unit_close_impl((fd), __func__, __LINE__)
static int nxt_unit_fd_blocking(int fd);

static int nxt_unit_port_hash_add(nxt_lvlhsh_t *port_hash,
    nxt_unit_port_t *port);
static nxt_unit_port_t *nxt_unit_port_hash_find(nxt_lvlhsh_t *port_hash,
    nxt_unit_port_id_t *port_id, int remove);

static int nxt_unit_request_hash_add(nxt_unit_ctx_t *ctx,
    nxt_unit_request_info_t *req);
static nxt_unit_request_info_t *nxt_unit_request_hash_find(
    nxt_unit_ctx_t *ctx, uint32_t stream, int remove);

static char * nxt_unit_snprint_prefix(char *p, char *end, pid_t pid,
    int level);
static void *nxt_unit_lvlhsh_alloc(void *data, size_t size);
static void nxt_unit_lvlhsh_free(void *data, void *p);
static int nxt_unit_memcasecmp(const void *p1, const void *p2, size_t length);
nxt_inline void nxt_unit_shm_copy(void *dst, const void *src, size_t size);


/*
 * Compute the response buffer size for a given (max_fields_count,
 * max_fields_size) pair, rejecting integer overflow.  Both inputs come
 * from the application; an overflow here would yield an undersized
 * allocation that subsequent field memcpy()s overrun.
 */
static int
nxt_unit_response_buf_size(uint32_t max_fields_count,
    uint32_t max_fields_size, uint32_t *buf_size)
{
    /*
     * Each field name and value is 0-terminated by libunit, hence
     * the '+ 2' per field (matches the historical formula).
     */
    uint32_t  total;

    if (max_fields_count
        > (UINT32_MAX - (uint32_t) sizeof(nxt_unit_response_t))
          / (uint32_t) (sizeof(nxt_unit_field_t) + 2))
    {
        return NXT_UNIT_ERROR;
    }

    total = (uint32_t) sizeof(nxt_unit_response_t)
            + max_fields_count * (uint32_t) (sizeof(nxt_unit_field_t) + 2);

    if (max_fields_size > UINT32_MAX - total) {
        return NXT_UNIT_ERROR;
    }

    *buf_size = total + max_fields_size;

    return NXT_UNIT_OK;
}


/*
 * nxt_unit_sptr_in_buf() moved to nxt_unit_sptr.h: the router's response
 * parser (src/nxt_router.c) needs the exact same bounds check against a
 * peer-supplied buffer, on the other side of the trust boundary.
 */


/*
 * Copies "size" bytes out of shared memory, each read once through volatile.
 * For a record whose size is not known before its first bytes are read.
 */

nxt_inline void
nxt_unit_shm_copy(void *dst, const void *src, size_t size)
{
    u_char                 *d;
    const volatile u_char  *s;

    d = dst;
    s = src;

    while (size-- != 0) {
        *d++ = *s++;
    }
}


struct nxt_unit_mmap_buf_s {
    nxt_unit_buf_t           buf;

    nxt_unit_mmap_buf_t      *next;
    nxt_unit_mmap_buf_t      **prev;

    nxt_port_mmap_header_t   *hdr;
    nxt_unit_request_info_t  *req;
    nxt_unit_ctx_impl_t      *ctx_impl;
    char                     *free_ptr;
    char                     *plain_ptr;
};


struct nxt_unit_recv_msg_s {
    uint32_t                 stream;
    nxt_pid_t                pid;
    nxt_port_id_t            reply_port;

    uint8_t                  last;      /* 1 bit */
    uint8_t                  mmap;      /* 1 bit */

    void                     *start;
    uint32_t                 size;

    int                      fd[2];

    nxt_unit_mmap_buf_t      *incoming_buf;
};


typedef enum {
    NXT_UNIT_RS_START           = 0,
    NXT_UNIT_RS_RESPONSE_INIT,
    NXT_UNIT_RS_RESPONSE_HAS_CONTENT,
    NXT_UNIT_RS_RESPONSE_SENT,
    NXT_UNIT_RS_RELEASED,
} nxt_unit_req_state_t;


struct nxt_unit_request_info_impl_s {
    nxt_unit_request_info_t  req;

    uint32_t                 stream;

    nxt_unit_mmap_buf_t      *outgoing_buf;
    nxt_unit_mmap_buf_t      *incoming_buf;

    nxt_unit_req_state_t     state;
    uint8_t                  websocket;
    uint8_t                  in_hash;

    /* The mark in the request is set, see nxt_unit_request_hold(). */
    uint8_t                  held;

    /* In the awaiting_req list of a port.  lib->mutex protects it. */
    uint8_t                  port_wait;

    /* NXT_UNIT_REQ_*, and the queue position of its last queue message. */
    uint8_t                  queue_state;
    nxt_nncq_atomic_t        queue_pos;

    /*  for nxt_unit_ctx_impl_t.free_req or active_req */
    nxt_queue_link_t         link;
    /*  for nxt_unit_port_impl_t.awaiting_req */
    nxt_queue_link_t         port_wait_link;

    char                     extra_data[];
};


struct nxt_unit_websocket_frame_impl_s {
    nxt_unit_websocket_frame_t  ws;

    nxt_unit_mmap_buf_t         *buf;

    nxt_queue_link_t            link;

    nxt_unit_ctx_impl_t         *ctx_impl;
};


struct nxt_unit_read_buf_s {
    nxt_queue_link_t              link;
    nxt_unit_ctx_impl_t           *ctx_impl;
    ssize_t                       size;
    /* A copy with only "size" bytes of buf; see nxt_unit_read_buf_shrink(). */
    uint8_t                       shrunk;       /* 1 bit */
    /* Counted in ctx_impl->claimed; see nxt_unit_claim_done(). */
    uint8_t                       claimed;      /* 1 bit */
    nxt_recv_oob_t                oob;
    char                          buf[16384];
};


enum {
    NXT_UNIT_DETACHED_NONE    = 0,
    NXT_UNIT_DETACHED_RUNNING = 1,
};


struct nxt_unit_ctx_impl_s {
    nxt_unit_ctx_t                ctx;

    nxt_atomic_t                  use_count;
    nxt_atomic_t                  wait_items;

    /*
     * The read buffers of this context that wait for a segment.  While
     * there is one, the messages that keep their order wait behind it in
     * pending_rbuf.
     */
    nxt_atomic_t                  parked;

    /*
     * The read buffers of this context that nxt_unit_unpark_rbufs() took
     * off a segment and has not put into pending_rbuf yet.
     * nxt_unit_ctx_free() waits until it is 0.  The wait does not include
     * a write.
     */
    nxt_atomic_t                  unparking;

    /*
     * The requests that nxt_unit_app_queue_recv() took and counted against
     * "request_limit", and that are not in active_req yet.  A graceful quit
     * waits for them.
     */
    nxt_atomic_t                  claimed;

    pthread_mutex_t               mutex;

    nxt_unit_port_t               *read_port;

    nxt_queue_link_t              link;

    nxt_unit_mmap_buf_t           *free_buf;

    /*  of nxt_unit_request_info_impl_t */
    nxt_queue_t                   free_req;

    /*  of nxt_unit_websocket_frame_impl_t */
    nxt_queue_t                   free_ws;

    /*  of nxt_unit_request_info_impl_t */
    nxt_queue_t                   active_req;

    /*  of nxt_unit_request_info_impl_t */
    nxt_lvlhsh_t                  requests;

    /*  of nxt_unit_request_info_impl_t */
    nxt_queue_t                   ready_req;

    /*  of nxt_unit_read_buf_t */
    nxt_queue_t                   pending_rbuf;

    /*  of nxt_unit_read_buf_t */
    nxt_queue_t                   free_rbuf;

    uint8_t                       online;       /* 1 bit */
    uint8_t                       ready;        /* 1 bit */
    uint8_t                       quit_param;

    /* nxt_unit_run_shared() runs, and another thread reads the port. */
    uint8_t                       run_shared;

    /*
     * The application answered a request with
     * nxt_unit_request_done_detached() and has not returned from its
     * request handler yet.  Holds the router's view of this worker as
     * busy, and holds off a graceful quit, until it does.
     */
    uint8_t                       detached;     /* 1 bit */

    /* Failed FINISH sends so far; 0 when none is pending. */
    uint8_t                       detached_retries;

    /*
     * Set while nxt_unit_process_port_msg() runs.  The embedder owns the
     * event loop, so a pending retry must not block it.
     */
    uint8_t                       detached_nowait;  /* 1 bit */

    /*
     * The last nxt_unit_process_port_msg() call found no message, and it
     * returned NXT_UNIT_OK only for a pending FINISH retry.
     */
    uint8_t                       detached_idle;  /* 1 bit */

    /*
     * A QUIT that another context could not send to this one without
     * blocking: its quit_param + 1, or 0.  nxt_unit_process_msg() takes it
     * after the message in hand.
     */
    nxt_atomic_t                  quit_pending;

    /*
     * The earliest time for the next FINISH retry from
     * nxt_unit_process_port_msg(), in milliseconds of a monotonic clock.
     */
    uint64_t                      detached_deadline;

    /*
     * The START edge was never delivered.  The worker retires when the
     * request handler returns.
     */
    uint8_t                       detached_unreported;  /* 1 bit */

    nxt_unit_mmap_buf_t           ctx_buf[2];
    nxt_unit_read_buf_t           ctx_read_buf;

    nxt_unit_request_info_impl_t  req;
};


struct nxt_unit_mmap_s {
    nxt_port_mmap_header_t   *hdr;
    pthread_t                src_thread;

    /*  of nxt_unit_read_buf_t */
    nxt_queue_t              awaiting_rbuf;
};


struct nxt_unit_mmaps_s {
    pthread_mutex_t          mutex;
    uint32_t                 size;
    uint32_t                 cap;
    /* Of "size": the segments that nxt_unit_new_mmap() could not remove. */
    uint32_t                 dead;
    nxt_atomic_t             allocated_chunks;
    nxt_unit_mmap_t          *elts;
};


struct nxt_unit_impl_s {
    nxt_unit_t               unit;
    nxt_unit_callbacks_t     callbacks;

    nxt_atomic_t             use_count;
    nxt_atomic_t             request_count;

    uint32_t                 request_data_size;
    uint8_t                  pid_mark;  /* See NXT_UNIT_PID_MARK_ENV. */
    uint32_t                 shm_mmap_limit;
    uint32_t                 request_limit;

    pthread_mutex_t          mutex;

    nxt_lvlhsh_t             processes;        /* of nxt_unit_process_t */
    nxt_lvlhsh_t             ports;            /* of nxt_unit_port_impl_t */

    nxt_unit_port_t          *router_port;
    nxt_unit_port_t          *shared_port;

    nxt_queue_t              contexts;         /* of nxt_unit_ctx_impl_t */

    nxt_unit_mmaps_t         incoming;
    nxt_unit_mmaps_t         outgoing;

    /*
     * NXT_UNIT_SHM_* and the time of the next try after FAILED (seconds).
     * Written under outgoing.mutex and read without it, as a hint: a stale
     * value only picks plain or shared memory, or the socket or the queue,
     * for one message.  The order of the messages does not depend on it.
     */
    nxt_atomic_t             shm;
    nxt_atomic_t             shm_retry;

    pid_t                    pid;
    int                      log_fd;

    nxt_unit_ctx_impl_t      main_ctx;
};


struct nxt_unit_port_impl_s {
    nxt_unit_port_t          port;

    nxt_atomic_t             use_count;

    /*  for nxt_unit_process_t.ports */
    nxt_queue_link_t         link;
    nxt_unit_process_t       *process;

    /*  of nxt_unit_request_info_impl_t */
    nxt_queue_t              awaiting_req;

    int                      ready;

    void                     *queue;

    int                      from_socket;
    nxt_unit_read_buf_t      *socket_rbuf;
};


struct nxt_unit_process_s {
    pid_t                    pid;

    nxt_queue_t              ports;            /* of nxt_unit_port_impl_t */

    nxt_unit_impl_t          *lib;

    nxt_atomic_t             use_count;

    uint32_t                 next_port_id;
};


/* Explicitly using 32 bit types to avoid possible alignment. */
typedef struct {
    int32_t   pid;
    uint32_t  id;
} nxt_unit_port_hash_id_t;


static pid_t  nxt_unit_pid;


/*
 * The number of segments for a limit of shm_limit bytes, rounded up.  It
 * was (shm_limit + PORT_MMAP_DATA_SIZE - 1) / PORT_MMAP_DATA_SIZE.  For a
 * limit of 2^32 - PORT_MMAP_DATA_SIZE + 1 or more, the sum wrapped in
 * uint32_t and gave 0, which nxt_unit_init() raises to one segment.  With
 * 10 MiB segments that is from 4284481537 to 4294967295.
 */

nxt_inline uint32_t
nxt_unit_shm_mmap_limit(uint32_t shm_limit)
{
    return shm_limit / PORT_MMAP_DATA_SIZE
           + (shm_limit % PORT_MMAP_DATA_SIZE != 0);
}


nxt_unit_ctx_t *
nxt_unit_init(nxt_unit_init_t *init)
{
    int              rc, queue_fd, shared_queue_fd;
    void             *mem;
    uint32_t         ready_stream, shm_limit, request_limit;
    nxt_unit_ctx_t   *ctx;
    nxt_unit_impl_t  *lib;
    nxt_unit_port_t  ready_port, router_port, read_port, shared_port;

    nxt_unit_pid = getpid();

    lib = nxt_unit_create(init);
    if (nxt_slow_path(lib == NULL)) {
        return NULL;
    }

    queue_fd = -1;
    mem = MAP_FAILED;
    shared_port.out_fd = -1;
    shared_port.data = NULL;

    if (init->ready_port.id.pid != 0
        && init->ready_stream != 0
        && init->read_port.id.pid != 0)
    {
        ready_port = init->ready_port;
        ready_stream = init->ready_stream;
        router_port = init->router_port;
        read_port = init->read_port;
        lib->log_fd = init->log_fd;

        nxt_unit_port_id_init(&ready_port.id, ready_port.id.pid,
                              ready_port.id.id);
        nxt_unit_port_id_init(&router_port.id, router_port.id.pid,
                              router_port.id.id);
        nxt_unit_port_id_init(&read_port.id, read_port.id.pid,
                              read_port.id.id);

        shared_port.in_fd = init->shared_port_fd;
        shared_queue_fd = init->shared_queue_fd;

    } else {
        rc = nxt_unit_read_env(&ready_port, &router_port, &read_port,
                               &shared_port.in_fd, &shared_queue_fd,
                               &lib->log_fd, &ready_stream, &shm_limit,
                               &request_limit);
        if (nxt_slow_path(rc != NXT_UNIT_OK)) {
            goto fail;
        }

        lib->shm_mmap_limit = nxt_unit_shm_mmap_limit(shm_limit);
        lib->request_limit = request_limit;
    }

    if (nxt_slow_path(lib->shm_mmap_limit < 1)) {
        lib->shm_mmap_limit = 1;
    }

    lib->pid = read_port.id.pid;
    nxt_unit_pid = lib->pid;
    lib->pid_mark = (getenv(NXT_UNIT_PID_MARK_ENV) != NULL);

    ctx = &lib->main_ctx.ctx;

    rc = nxt_unit_fd_blocking(router_port.out_fd);
    if (nxt_slow_path(rc != NXT_UNIT_OK)) {
        goto fail;
    }

    lib->router_port = nxt_unit_add_port(ctx, &router_port, NULL);
    if (nxt_slow_path(lib->router_port == NULL)) {
        nxt_unit_alert(NULL, "failed to add router_port");

        goto fail;
    }

    queue_fd = nxt_unit_shm_open(ctx, sizeof(nxt_port_queue_t));
    if (nxt_slow_path(queue_fd == -1)) {
        goto fail;
    }

    mem = mmap(NULL, sizeof(nxt_port_queue_t),
               PROT_READ | PROT_WRITE, MAP_SHARED, queue_fd, 0);
    if (nxt_slow_path(mem == MAP_FAILED)) {
        nxt_unit_alert(ctx, "mmap(%d) failed: %s (%d)", queue_fd,
                       strerror(errno), errno);

        goto fail;
    }

    nxt_port_queue_init(mem);

    rc = nxt_unit_fd_blocking(read_port.in_fd);
    if (nxt_slow_path(rc != NXT_UNIT_OK)) {
        goto fail;
    }

    lib->main_ctx.read_port = nxt_unit_add_port(ctx, &read_port, mem);
    if (nxt_slow_path(lib->main_ctx.read_port == NULL)) {
        nxt_unit_alert(NULL, "failed to add read_port");

        goto fail;
    }

    rc = nxt_unit_fd_blocking(ready_port.out_fd);
    if (nxt_slow_path(rc != NXT_UNIT_OK)) {
        goto fail;
    }

    nxt_unit_port_id_init(&shared_port.id, read_port.id.pid,
                          NXT_UNIT_SHARED_PORT_ID);

    mem = mmap(NULL, sizeof(nxt_app_queue_t), PROT_READ | PROT_WRITE,
               MAP_SHARED, shared_queue_fd, 0);
    if (nxt_slow_path(mem == MAP_FAILED)) {
        nxt_unit_alert(ctx, "mmap(%d) failed: %s (%d)", shared_queue_fd,
                       strerror(errno), errno);

        goto fail;
    }

    nxt_unit_close(shared_queue_fd);

    lib->shared_port = nxt_unit_add_port(ctx, &shared_port, mem);
    if (nxt_slow_path(lib->shared_port == NULL)) {
        nxt_unit_alert(NULL, "failed to add shared_port");

        goto fail;
    }

    rc = nxt_unit_ready(ctx, ready_port.out_fd, ready_stream, queue_fd);
    if (nxt_slow_path(rc != NXT_UNIT_OK)) {
        nxt_unit_alert(NULL, "failed to send READY message");

        goto fail;
    }

    nxt_unit_close(ready_port.out_fd);
    nxt_unit_close(queue_fd);

    return ctx;

fail:

    if (mem != MAP_FAILED) {
        munmap(mem, sizeof(nxt_port_queue_t));
    }

    if (queue_fd != -1) {
        nxt_unit_close(queue_fd);
    }

    nxt_unit_ctx_release(&lib->main_ctx.ctx);

    return NULL;
}


static nxt_unit_impl_t *
nxt_unit_create(nxt_unit_init_t *init)
{
    int              rc;
    nxt_unit_impl_t  *lib;

    if (nxt_slow_path(init->callbacks.request_handler == NULL)) {
        nxt_unit_alert(NULL, "request_handler is NULL");

        return NULL;
    }

    lib = nxt_unit_malloc(NULL,
                          sizeof(nxt_unit_impl_t) + init->request_data_size);
    if (nxt_slow_path(lib == NULL)) {
        nxt_unit_alert(NULL, "failed to allocate unit struct");

        return NULL;
    }

    rc = pthread_mutex_init(&lib->mutex, NULL);
    if (nxt_slow_path(rc != 0)) {
        nxt_unit_alert(NULL, "failed to initialize mutex (%d)", rc);

        goto out_unit_free;
    }

    lib->unit.data = init->data;
    lib->callbacks = init->callbacks;

    lib->request_data_size = init->request_data_size;
    lib->shm_mmap_limit = nxt_unit_shm_mmap_limit(init->shm_limit);
    lib->request_limit = init->request_limit;

    lib->processes.slot = NULL;
    lib->ports.slot = NULL;

    lib->log_fd = STDERR_FILENO;

    nxt_queue_init(&lib->contexts);

    lib->use_count = 0;
    lib->request_count = 0;
    lib->router_port = NULL;
    lib->shared_port = NULL;
    lib->shm = NXT_UNIT_SHM_UNKNOWN;
    lib->shm_retry = 0;

    rc = nxt_unit_ctx_init(lib, &lib->main_ctx, init->ctx_data);
    if (nxt_slow_path(rc != NXT_UNIT_OK)) {
        goto out_mutex_destroy;
    }

    rc = nxt_unit_mmaps_init(&lib->incoming);
    if (nxt_slow_path(rc != 0)) {
        nxt_unit_alert(NULL, "failed to initialize mutex (%d)", rc);

        goto out_ctx_free;
    }

    rc = nxt_unit_mmaps_init(&lib->outgoing);
    if (nxt_slow_path(rc != 0)) {
        nxt_unit_alert(NULL, "failed to initialize mutex (%d)", rc);

        goto out_mmaps_destroy;
    }

    return lib;

out_mmaps_destroy:
    nxt_unit_mmaps_destroy(&lib->incoming);

out_ctx_free:
    nxt_unit_ctx_free(&lib->main_ctx);

out_mutex_destroy:
    pthread_mutex_destroy(&lib->mutex);

out_unit_free:
    nxt_unit_free(NULL, lib);

    return NULL;
}


static int
nxt_unit_ctx_init(nxt_unit_impl_t *lib, nxt_unit_ctx_impl_t *ctx_impl,
    void *data)
{
    int  rc;

    ctx_impl->ctx.data = data;
    ctx_impl->ctx.unit = &lib->unit;

    rc = pthread_mutex_init(&ctx_impl->mutex, NULL);
    if (nxt_slow_path(rc != 0)) {
        nxt_unit_alert(NULL, "failed to initialize mutex (%d)", rc);

        return NXT_UNIT_ERROR;
    }

    nxt_unit_lib_use(lib);

    pthread_mutex_lock(&lib->mutex);

    nxt_queue_insert_tail(&lib->contexts, &ctx_impl->link);

    pthread_mutex_unlock(&lib->mutex);

    ctx_impl->use_count = 1;
    ctx_impl->wait_items = 0;
    ctx_impl->parked = 0;
    ctx_impl->unparking = 0;
    ctx_impl->online = 1;
    ctx_impl->ready = 0;
    ctx_impl->quit_param = NXT_QUIT_GRACEFUL;
    ctx_impl->quit_pending = 0;
    ctx_impl->run_shared = 0;
    ctx_impl->claimed = 0;

    /*
     * Explicitly, like every field above it: this function initialises the
     * context field by field and never memsets it, so anything left out
     * starts as whatever the allocator left behind -- 0xAA in a debug
     * build, which reads as "detached" and sends the finish report to a
     * poison pointer.
     */

    ctx_impl->detached = NXT_UNIT_DETACHED_NONE;
    ctx_impl->detached_retries = 0;
    ctx_impl->detached_nowait = 0;
    ctx_impl->detached_idle = 0;
    ctx_impl->detached_deadline = 0;
    ctx_impl->detached_unreported = 0;

    nxt_queue_init(&ctx_impl->free_req);
    nxt_queue_init(&ctx_impl->free_ws);
    nxt_queue_init(&ctx_impl->active_req);
    nxt_queue_init(&ctx_impl->ready_req);
    nxt_queue_init(&ctx_impl->pending_rbuf);
    nxt_queue_init(&ctx_impl->free_rbuf);

    ctx_impl->free_buf = NULL;
    nxt_unit_mmap_buf_insert(&ctx_impl->free_buf, &ctx_impl->ctx_buf[1]);
    nxt_unit_mmap_buf_insert(&ctx_impl->free_buf, &ctx_impl->ctx_buf[0]);

    nxt_queue_insert_tail(&ctx_impl->free_req, &ctx_impl->req.link);
    nxt_queue_insert_tail(&ctx_impl->free_rbuf, &ctx_impl->ctx_read_buf.link);

    ctx_impl->ctx_read_buf.ctx_impl = ctx_impl;
    ctx_impl->ctx_read_buf.shrunk = 0;

    ctx_impl->req.req.ctx = &ctx_impl->ctx;
    ctx_impl->req.req.unit = &lib->unit;

    ctx_impl->read_port = NULL;
    ctx_impl->requests.slot = NULL;

    return NXT_UNIT_OK;
}


nxt_inline void
nxt_unit_ctx_use(nxt_unit_ctx_t *ctx)
{
    nxt_unit_ctx_impl_t  *ctx_impl;

    ctx_impl = nxt_container_of(ctx, nxt_unit_ctx_impl_t, ctx);

    nxt_atomic_fetch_add(&ctx_impl->use_count, 1);
}


nxt_inline void
nxt_unit_ctx_release(nxt_unit_ctx_t *ctx)
{
    long                 c;
    nxt_unit_ctx_impl_t  *ctx_impl;

    ctx_impl = nxt_container_of(ctx, nxt_unit_ctx_impl_t, ctx);

    c = nxt_atomic_fetch_add(&ctx_impl->use_count, -1);

    if (c == 1) {
        nxt_unit_ctx_free(ctx_impl);
    }
}


nxt_inline void
nxt_unit_lib_use(nxt_unit_impl_t *lib)
{
    nxt_atomic_fetch_add(&lib->use_count, 1);
}


nxt_inline void
nxt_unit_lib_release(nxt_unit_impl_t *lib)
{
    long                c;
    nxt_unit_process_t  *process;

    c = nxt_atomic_fetch_add(&lib->use_count, -1);

    if (c == 1) {
        for ( ;; ) {
            pthread_mutex_lock(&lib->mutex);

            process = nxt_unit_process_pop_first(lib);
            if (process == NULL) {
                pthread_mutex_unlock(&lib->mutex);

                break;
            }

            nxt_unit_remove_process(lib, process);
        }

        pthread_mutex_destroy(&lib->mutex);

        if (nxt_fast_path(lib->router_port != NULL)) {
            nxt_unit_port_release(lib->router_port);
        }

        if (nxt_fast_path(lib->shared_port != NULL)) {
            nxt_unit_port_release(lib->shared_port);
        }

        nxt_unit_mmaps_destroy(&lib->incoming);
        nxt_unit_mmaps_destroy(&lib->outgoing);

        nxt_unit_free(NULL, lib);
    }
}


nxt_inline void
nxt_unit_mmap_buf_insert(nxt_unit_mmap_buf_t **head,
    nxt_unit_mmap_buf_t *mmap_buf)
{
    mmap_buf->next = *head;

    if (mmap_buf->next != NULL) {
        mmap_buf->next->prev = &mmap_buf->next;
    }

    *head = mmap_buf;
    mmap_buf->prev = head;
}


nxt_inline void
nxt_unit_mmap_buf_insert_tail(nxt_unit_mmap_buf_t **prev,
    nxt_unit_mmap_buf_t *mmap_buf)
{
    while (*prev != NULL) {
        prev = &(*prev)->next;
    }

    nxt_unit_mmap_buf_insert(prev, mmap_buf);
}


nxt_inline void
nxt_unit_mmap_buf_unlink(nxt_unit_mmap_buf_t *mmap_buf)
{
    nxt_unit_mmap_buf_t  **prev;

    prev = mmap_buf->prev;

    if (mmap_buf->next != NULL) {
        mmap_buf->next->prev = prev;
    }

    if (prev != NULL) {
        *prev = mmap_buf->next;
    }
}


static int
nxt_unit_read_env(nxt_unit_port_t *ready_port, nxt_unit_port_t *router_port,
    nxt_unit_port_t *read_port, int *shared_port_fd, int *shared_queue_fd,
    int *log_fd, uint32_t *stream,
    uint32_t *shm_limit, uint32_t *request_limit)
{
    int       rc;
    int       ready_fd, router_fd, read_in_fd, read_out_fd;
    char      *unit_init, *version_end, *vars;
    size_t    version_length;
    int64_t   ready_pid, router_pid, read_pid;
    uint32_t  ready_stream, router_id, ready_id, read_id;

    unit_init = getenv(NXT_UNIT_INIT_ENV);
    if (nxt_slow_path(unit_init == NULL)) {
        nxt_unit_alert(NULL, "%s is not in the current environment",
                       NXT_UNIT_INIT_ENV);

        return NXT_UNIT_ERROR;
    }

    version_end = strchr(unit_init, ';');
    if (nxt_slow_path(version_end == NULL)) {
        nxt_unit_alert(NULL, "Unit version not found in %s=\"%s\"",
                       NXT_UNIT_INIT_ENV, unit_init);

        return NXT_UNIT_ERROR;
    }

    version_length = version_end - unit_init;

    rc = version_length != nxt_length(NXT_VERSION)
         || memcmp(unit_init, NXT_VERSION, nxt_length(NXT_VERSION));

    if (nxt_slow_path(rc != 0)) {
        nxt_unit_alert(NULL, "versions mismatch: the Unit daemon has version "
                       "%.*s, while the app was compiled with libunit %s",
                       (int) version_length, unit_init, NXT_VERSION);

        return NXT_UNIT_ERROR;
    }

    vars = version_end + 1;

    rc = sscanf(vars,
                "%"PRIu32";"
                "%"PRId64",%"PRIu32",%d;"
                "%"PRId64",%"PRIu32",%d;"
                "%"PRId64",%"PRIu32",%d,%d;"
                "%d,%d;"
                "%d,%"PRIu32",%"PRIu32,
                &ready_stream,
                &ready_pid, &ready_id, &ready_fd,
                &router_pid, &router_id, &router_fd,
                &read_pid, &read_id, &read_in_fd, &read_out_fd,
                shared_port_fd, shared_queue_fd,
                log_fd, shm_limit, request_limit);

    if (nxt_slow_path(rc == EOF)) {
        nxt_unit_alert(NULL, "sscanf(%s) failed: %s (%d) for %s env",
                       vars, strerror(errno), errno, NXT_UNIT_INIT_ENV);

        return NXT_UNIT_ERROR;
    }

    if (nxt_slow_path(rc != 16)) {
        nxt_unit_alert(NULL, "invalid number of variables in %s env: "
                       "found %d of %d in %s", NXT_UNIT_INIT_ENV, rc, 16, vars);

        return NXT_UNIT_ERROR;
    }

    nxt_unit_debug(NULL, "%s='%s'", NXT_UNIT_INIT_ENV, unit_init);

    nxt_unit_port_id_init(&ready_port->id, (pid_t) ready_pid, ready_id);

    ready_port->in_fd = -1;
    ready_port->out_fd = ready_fd;
    ready_port->data = NULL;

    nxt_unit_port_id_init(&router_port->id, (pid_t) router_pid, router_id);

    router_port->in_fd = -1;
    router_port->out_fd = router_fd;
    router_port->data = NULL;

    nxt_unit_port_id_init(&read_port->id, (pid_t) read_pid, read_id);

    read_port->in_fd = read_in_fd;
    read_port->out_fd = read_out_fd;
    read_port->data = NULL;

    *stream = ready_stream;

    return NXT_UNIT_OK;
}


static int
nxt_unit_ready(nxt_unit_ctx_t *ctx, int ready_fd, uint32_t stream, int queue_fd)
{
    ssize_t          res;
    nxt_send_oob_t   oob;
    nxt_port_msg_t   msg = {};
    nxt_unit_impl_t  *lib;
    int              fds[2] = {queue_fd, -1};

    lib = nxt_container_of(ctx->unit, nxt_unit_impl_t, unit);

    msg.stream = stream;
    msg.pid = lib->pid;
    msg.type = _NXT_PORT_MSG_PROCESS_READY;
    msg.last = 1;

    nxt_socket_msg_oob_init(&oob, fds);

    res = nxt_unit_sendmsg(ctx, NULL, ready_fd, &msg, sizeof(msg), &oob, 0);
    if (res != sizeof(msg)) {
        return NXT_UNIT_ERROR;
    }

    return NXT_UNIT_OK;
}


/*
 * Processes a message just read from a port, unless an earlier message
 * that keeps its order is still waiting: parked for a segment, or in
 * pending_rbuf.  Then the message goes to the tail of pending_rbuf, and the
 * caller's nxt_unit_process_pending_rbuf() takes it in order.  Before, it
 * was processed at once, ahead of the earlier ones: a websocket frame in a
 * mapped segment passed the frames that waited for a new segment, and a
 * fragmented message lost its middle.
 */

static int
nxt_unit_process_read_msg(nxt_unit_ctx_t *ctx, nxt_unit_read_buf_t *rbuf)
{
    int                  wait;
    nxt_atomic_t         parked;
    nxt_unit_ctx_impl_t  *ctx_impl;

    if (!nxt_unit_is_ordered(rbuf)) {
        return nxt_unit_process_msg(ctx, rbuf, NULL, NULL);
    }

    ctx_impl = nxt_container_of(ctx, nxt_unit_ctx_impl_t, ctx);

    pthread_mutex_lock(&ctx_impl->mutex);

    wait = nxt_atomic_load(&ctx_impl->parked) > 0
           || !nxt_queue_is_empty(&ctx_impl->pending_rbuf);

    parked = ctx_impl->parked;

    pthread_mutex_unlock(&ctx_impl->mutex);

    if (!wait) {
        return nxt_unit_process_msg(ctx, rbuf, NULL, NULL);
    }

    if (parked > 0) {
        nxt_unit_debug(ctx, "reading is paused, %u buffers wait for mmap "
                       "segments", (unsigned) parked);
    }

    /*
     * Unlocked meanwhile.  Only the thread that reads the port of a
     * context takes from its pending_rbuf, and nxt_unit_unpark_rbufs()
     * puts buffers at the head.  So the tail is still the place of rbuf.
     */

    rbuf = nxt_unit_read_buf_shrink(ctx, rbuf);

    pthread_mutex_lock(&ctx_impl->mutex);

    nxt_queue_insert_tail(&ctx_impl->pending_rbuf, &rbuf->link);

    pthread_mutex_unlock(&ctx_impl->mutex);

    return NXT_UNIT_AGAIN;
}


static int
nxt_unit_process_msg(nxt_unit_ctx_t *ctx, nxt_unit_read_buf_t *rbuf,
    nxt_unit_request_info_t **preq, nxt_bool_t *lost)
{
    int                  rc;
    pid_t                pid;
    uint8_t              quit_param;
    nxt_port_msg_t       *port_msg;
    nxt_unit_impl_t      *lib;
    nxt_unit_recv_msg_t  recv_msg;

    lib = nxt_container_of(ctx->unit, nxt_unit_impl_t, unit);

    recv_msg.incoming_buf = NULL;
    recv_msg.fd[0] = -1;
    recv_msg.fd[1] = -1;

    rc = nxt_socket_msg_oob_get_fds(&rbuf->oob, recv_msg.fd);
    if (nxt_slow_path(rc != NXT_OK)) {
        if (rbuf->oob.truncated) {
            /*
             * The descriptor this message was meant to carry may not be
             * here: NEW_PORT and MMAP would take their fd-less path on a
             * message that otherwise looks whole.  Refuse it; "done" closes
             * whatever part of the SCM_RIGHTS did arrive.
             */
            nxt_unit_alert(ctx, "control data truncated on a %d byte "
                           "message; message dropped", (int) rbuf->size);
            port_msg = (nxt_port_msg_t *) rbuf->buf;

            if (rbuf->size >= (ssize_t) sizeof(nxt_port_msg_t)
                && (port_msg->type == _NXT_PORT_MSG_NEW_PORT
                    || port_msg->type == _NXT_PORT_MSG_MMAP))
            {
                nxt_unit_quit_lost_fd(ctx, lost);
            }

        } else {
            nxt_unit_alert(ctx, "failed to receive file descriptor over cmsg");
        }

        rc = NXT_UNIT_ERROR;
        goto done;
    }

    if (nxt_slow_path(rbuf->size < (ssize_t) sizeof(nxt_port_msg_t))) {
        if (nxt_slow_path(rbuf->size == 0)) {
            nxt_unit_debug(ctx, "read port closed");

            nxt_unit_quit(ctx, NXT_QUIT_GRACEFUL);
            rc = NXT_UNIT_OK;
            goto done;
        }

        nxt_unit_alert(ctx, "message too small (%d bytes)", (int) rbuf->size);

        rc = NXT_UNIT_ERROR;
        goto done;
    }

    port_msg = (nxt_port_msg_t *) rbuf->buf;

    nxt_unit_debug(ctx, "#%"PRIu32": process message %d fd[0] %d fd[1] %d",
                   port_msg->stream, (int) port_msg->type,
                   recv_msg.fd[0], recv_msg.fd[1]);

    recv_msg.stream = port_msg->stream;
    recv_msg.pid = port_msg->pid;
    recv_msg.reply_port = port_msg->reply_port;
    recv_msg.last = port_msg->last;
    recv_msg.mmap = port_msg->mmap;

    recv_msg.start = port_msg + 1;
    recv_msg.size = rbuf->size - sizeof(nxt_port_msg_t);

    if (nxt_slow_path(port_msg->type >= NXT_PORT_MSG_MAX)) {
        nxt_unit_alert(ctx, "#%"PRIu32": unknown message type (%d)",
                       port_msg->stream, (int) port_msg->type);
        rc = NXT_UNIT_ERROR;
        goto done;
    }

    /* Fragmentation is unsupported. */
    if (nxt_slow_path(port_msg->nf != 0 || port_msg->mf != 0)) {
        nxt_unit_alert(ctx, "#%"PRIu32": fragmented message type (%d)",
                       port_msg->stream, (int) port_msg->type);
        rc = NXT_UNIT_ERROR;
        goto done;
    }

    if (port_msg->mmap) {
        rc = nxt_unit_mmap_read(ctx, &recv_msg, rbuf);

        if (nxt_slow_path(rc != NXT_UNIT_OK)) {
            if (rc == NXT_UNIT_AGAIN) {
                recv_msg.fd[0] = -1;
                recv_msg.fd[1] = -1;

            } else if (port_msg->type == _NXT_PORT_MSG_REQ_HEADERS) {
                nxt_unit_req_headers_fail(ctx, &recv_msg);
            }

            goto done;
        }
    }

    switch (port_msg->type) {

    case _NXT_PORT_MSG_RPC_READY:
        rc = NXT_UNIT_OK;
        break;

    case _NXT_PORT_MSG_QUIT:
        if (recv_msg.size == sizeof(quit_param)) {
            memcpy(&quit_param, recv_msg.start, sizeof(quit_param));

        } else {
            quit_param = NXT_QUIT_NORMAL;
        }

        nxt_unit_debug(ctx, "#%"PRIu32": %squit", port_msg->stream,
                       (quit_param == NXT_QUIT_GRACEFUL ? "graceful " : ""));

        nxt_unit_quit(ctx, quit_param);

        rc = NXT_UNIT_OK;
        break;

    case _NXT_PORT_MSG_NEW_PORT:
        rc = nxt_unit_process_new_port(ctx, &recv_msg);

        if (nxt_slow_path(rc == NXT_UNIT_ERROR)) {
            nxt_unit_quit_lost_fd(ctx, lost);
        }

        break;

    case _NXT_PORT_MSG_PORT_ACK:
        rc = nxt_unit_ctx_ready(ctx);
        break;

    case _NXT_PORT_MSG_CHANGE_FILE:
        nxt_unit_debug(ctx, "#%"PRIu32": change_file: fd %d",
                       port_msg->stream, recv_msg.fd[0]);

        if (dup2(recv_msg.fd[0], lib->log_fd) == -1) {
            nxt_unit_alert(ctx, "#%"PRIu32": dup2(%d, %d) failed: %s (%d)",
                           port_msg->stream, recv_msg.fd[0], lib->log_fd,
                           strerror(errno), errno);

            rc = NXT_UNIT_ERROR;
            goto done;
        }

        rc = NXT_UNIT_OK;
        break;

    case _NXT_PORT_MSG_MMAP:
        if (nxt_slow_path(recv_msg.fd[0] < 0)) {
            nxt_unit_alert(ctx, "#%"PRIu32": invalid fd %d for mmap",
                           port_msg->stream, recv_msg.fd[0]);

            rc = NXT_UNIT_ERROR;
            goto done;
        }

        rc = nxt_unit_incoming_mmap(ctx, port_msg->pid, recv_msg.fd[0]);

        if (nxt_slow_path(rc == NXT_UNIT_ERROR)) {
            nxt_unit_quit_lost_fd(ctx, lost);
        }

        break;

    case _NXT_PORT_MSG_REQ_HEADERS:
        rc = nxt_unit_process_req_headers(ctx, &recv_msg, preq);
        break;

    case _NXT_PORT_MSG_REQ_BODY:
        rc = nxt_unit_process_req_body(ctx, &recv_msg);
        break;

    case _NXT_PORT_MSG_WEBSOCKET:
        rc = nxt_unit_process_websocket(ctx, &recv_msg);
        break;

    case _NXT_PORT_MSG_REMOVE_PID:
        if (nxt_slow_path(recv_msg.size != sizeof(pid))) {
            nxt_unit_alert(ctx, "#%"PRIu32": remove_pid: invalid message size "
                           "(%d != %d)", port_msg->stream, (int) recv_msg.size,
                           (int) sizeof(pid));

            rc = NXT_UNIT_ERROR;
            goto done;
        }

        memcpy(&pid, recv_msg.start, sizeof(pid));

        nxt_unit_debug(ctx, "#%"PRIu32": remove_pid: %d",
                       port_msg->stream, (int) pid);

        nxt_unit_remove_pid(lib, pid);

        rc = NXT_UNIT_OK;
        break;

    case _NXT_PORT_MSG_SHM_ACK:
        rc = nxt_unit_process_shm_ack(ctx);
        break;

    case _NXT_PORT_MSG_RPC_ERROR:
        if (port_msg->stream == 0
            && recv_msg.size == sizeof(nxt_port_msg_get_port_t))
        {
            nxt_unit_process_port_refused(ctx, &recv_msg);

            rc = NXT_UNIT_OK;
            break;
        }

        /*
         * A refused GET_MMAP: the router answers with the stream of the
         * request, which is 0, and no payload.  The router sends no other
         * RPC_ERROR with stream 0 to an application.  One refusal drops
         * the messages of all segments that this context asked for, so
         * the refusal of the second segment finds nothing.  That is not
         * an error: an error here ends nxt_unit_run() and
         * nxt_unit_run_ctx().
         */
        if (port_msg->stream == 0) {
            if (nxt_unit_process_mmap_refused(ctx) != NXT_UNIT_OK) {
                nxt_unit_warn(ctx, "a refused GET_MMAP, but no message of "
                              "this context waits for a segment");
            }

            rc = NXT_UNIT_OK;
            break;
        }

        nxt_unit_alert(ctx, "#%"PRIu32": ignore message type: %d",
                       port_msg->stream, (int) port_msg->type);

        rc = NXT_UNIT_ERROR;
        goto done;

    default:
        nxt_unit_alert(ctx, "#%"PRIu32": ignore message type: %d",
                       port_msg->stream, (int) port_msg->type);

        rc = NXT_UNIT_ERROR;
        goto done;
    }

done:

    if (recv_msg.fd[0] != -1) {
        nxt_unit_close(recv_msg.fd[0]);
    }

    if (recv_msg.fd[1] != -1) {
        nxt_unit_close(recv_msg.fd[1]);
    }

    while (recv_msg.incoming_buf != NULL) {
        nxt_unit_mmap_buf_free(recv_msg.incoming_buf);
    }

    if (nxt_fast_path(rc != NXT_UNIT_AGAIN)) {
#if (NXT_DEBUG)
        memset(rbuf->buf, 0xAC, rbuf->size);
#endif
        nxt_unit_read_buf_release(ctx, rbuf);
    }

    /*
     * A QUIT that could not be sent waits in quit_pending (see
     * nxt_unit_send_quit()).  It is taken after the message in hand, not
     * before: that message was already read from the port, so it was sent
     * before the dropped QUIT datagram would have arrived.  Taking the
     * QUIT first could take the context offline and then create a request
     * on it from this very buffer; with a body to come, that request was
     * never finished.  Taken after, a graceful QUIT waits for the request
     * like any other, and a normal QUIT closes it through close_handler.
     * A request handed back through "preq" is not ours to close yet: the
     * caller runs it next, so the QUIT stays pending for the next message.
     */
    if (preq == NULL || *preq == NULL) {
        nxt_unit_check_quit_pending(ctx);
    }

    return rc;
}


/*
 * The answer of the router to GET_PORT or GET_MMAP could not be taken.  The
 * router sends it once, and nothing here asks again: every request that needs
 * the port or the segment would wait for ever.  A caller of
 * nxt_unit_process_port_msg() can go on after an error, so do not leave it to
 * the caller: the process quits, and the router starts another one.
 */

static void
nxt_unit_quit_lost_fd(nxt_unit_ctx_t *ctx, nxt_bool_t *lost)
{
    nxt_unit_impl_t  *lib;

    lib = nxt_container_of(ctx->unit, nxt_unit_impl_t, unit);

    nxt_unit_alert(ctx, "a port or a memory segment of the router is lost, "
                   "the process exits");

    /*
     * A quit here would free the request whose handler is on the stack.
     * The main context is not told yet either: it would send the QUIT back
     * to this one.
     */

    if (lost != NULL) {
        *lost = 1;
        return;
    }

    /* The main context passes the QUIT to all the others. */

    if (ctx != &lib->main_ctx.ctx) {
        nxt_unit_send_quit(ctx, &lib->main_ctx, NXT_QUIT_NORMAL);
    }

    nxt_unit_quit(ctx, NXT_QUIT_NORMAL);
}


static void
nxt_unit_check_quit_pending(nxt_unit_ctx_t *ctx)
{
    nxt_atomic_uint_t    pending;
    nxt_unit_ctx_impl_t  *ctx_impl;

    ctx_impl = nxt_container_of(ctx, nxt_unit_ctx_impl_t, ctx);

    pending = ctx_impl->quit_pending;

    if (nxt_slow_path(pending != 0)) {
        nxt_unit_take_quit(ctx, pending);
    }
}


#if (NXT_TESTS || NXT_FUZZ_BUILD)

/*
 * Puts one message into a read buffer of "ctx", as if it had just been read
 * from a port.  "fd", when not -1, arrives as the message's SCM_RIGHTS
 * descriptor and is owned by libunit from here on.
 */

static nxt_unit_read_buf_t *
nxt_unit_test_read_buf(nxt_unit_ctx_t *ctx, const void *msg, size_t size,
    int fd)
{
    struct cmsghdr       *cmsg;
    nxt_unit_read_buf_t  *rbuf;

    rbuf = nxt_unit_read_buf_get(ctx);
    if (nxt_slow_path(rbuf == NULL)) {
        return NULL;
    }

    if (nxt_slow_path(size > sizeof(rbuf->buf))) {
        nxt_unit_read_buf_release(ctx, rbuf);

        return NULL;
    }

    /* Deterministic bytes past the message, whatever the buffer held. */
    memset(rbuf->buf, 0, sizeof(rbuf->buf));
    memcpy(rbuf->buf, msg, size);

    rbuf->size = size;
    rbuf->oob.size = 0;
    rbuf->oob.truncated = 0;

    if (fd != -1) {
        cmsg = (struct cmsghdr *) rbuf->oob.buf;

        memset(cmsg, 0, CMSG_SPACE(sizeof(int)));

        cmsg->cmsg_len = CMSG_LEN(sizeof(int));
        cmsg->cmsg_level = SOL_SOCKET;
        cmsg->cmsg_type = SCM_RIGHTS;

        memcpy(CMSG_DATA(cmsg), &fd, sizeof(int));

        rbuf->oob.size = CMSG_SPACE(sizeof(int));
    }

    return rbuf;
}


/*
 * Feeds one message through nxt_unit_process_read_msg() as if it had just been
 * read from a port of "ctx", then reads the buffers it made pending and
 * runs whatever request it made ready through callbacks.request_handler,
 * the way the read loops do.  Used by src/test/nxt_unit_msg_test.c and
 * fuzzing/nxt_unit_msg_fuzz.c.
 */

int
nxt_unit_test_process_msg(nxt_unit_ctx_t *ctx, const void *msg, size_t size,
    int fd)
{
    int                  rc;
    nxt_unit_read_buf_t  *rbuf;

    rbuf = nxt_unit_test_read_buf(ctx, msg, size, fd);
    if (nxt_slow_path(rbuf == NULL)) {
        return NXT_UNIT_ERROR;
    }

    rc = nxt_unit_process_read_msg(ctx, rbuf);

    if (rc != NXT_UNIT_ERROR) {
        rc = nxt_unit_process_pending_rbuf(ctx);
    }

    nxt_unit_process_ready_req(ctx);

    return rc;
}


/*
 * Feeds one message to nxt_unit_process_msg() at once, the way
 * nxt_unit_run_shared() and nxt_unit_dequeue_request() do with a message
 * from the shared port.  It does not wait behind a parked buffer, so a
 * context can get more than one parked buffer this way.
 */

int
nxt_unit_test_process_shared_msg(nxt_unit_ctx_t *ctx, const void *msg,
    size_t size, int fd)
{
    nxt_unit_read_buf_t  *rbuf;

    rbuf = nxt_unit_test_read_buf(ctx, msg, size, fd);
    if (nxt_slow_path(rbuf == NULL)) {
        return NXT_UNIT_ERROR;
    }

    return nxt_unit_process_msg(ctx, rbuf, NULL, NULL);
}

#endif


static int
nxt_unit_process_new_port(nxt_unit_ctx_t *ctx, nxt_unit_recv_msg_t *recv_msg)
{
    void                     *mem;
    nxt_unit_port_t          new_port, *port;
    nxt_port_msg_new_port_t  *new_port_msg;

    if (nxt_slow_path(recv_msg->size != sizeof(nxt_port_msg_new_port_t))) {
        nxt_unit_warn(ctx, "#%"PRIu32": new_port: "
                      "invalid message size (%d)",
                      recv_msg->stream, (int) recv_msg->size);

        return NXT_UNIT_ERROR;
    }

    if (nxt_slow_path(recv_msg->fd[0] < 0)) {
        nxt_unit_alert(ctx, "#%"PRIu32": invalid fd %d for new port",
                       recv_msg->stream, recv_msg->fd[0]);

        return NXT_UNIT_ERROR;
    }

    new_port_msg = recv_msg->start;

    nxt_unit_debug(ctx, "#%"PRIu32": new_port: port{%d,%d} fd[0] %d fd[1] %d",
                   recv_msg->stream, (int) new_port_msg->pid,
                   (int) new_port_msg->id, recv_msg->fd[0], recv_msg->fd[1]);

    if (nxt_slow_path(nxt_unit_fd_blocking(recv_msg->fd[0]) != NXT_UNIT_OK)) {
        return NXT_UNIT_ERROR;
    }

    nxt_unit_port_id_init(&new_port.id, new_port_msg->pid, new_port_msg->id);

    new_port.in_fd = -1;
    new_port.out_fd = recv_msg->fd[0];

    mem = mmap(NULL, sizeof(nxt_port_queue_t), PROT_READ | PROT_WRITE,
               MAP_SHARED, recv_msg->fd[1], 0);

    if (nxt_slow_path(mem == MAP_FAILED)) {
        nxt_unit_alert(ctx, "mmap(%d) failed: %s (%d)", recv_msg->fd[1],
                       strerror(errno), errno);

        return NXT_UNIT_ERROR;
    }

    new_port.data = NULL;

    recv_msg->fd[0] = -1;

    port = nxt_unit_add_port(ctx, &new_port, mem);
    if (nxt_slow_path(port == NULL)) {
        return NXT_UNIT_ERROR;
    }

    nxt_unit_port_release(port);

    return NXT_UNIT_OK;
}


#if (NXT_TESTS)

/*
 * Adds a port with a shared memory queue, as NEW_PORT does for a router
 * engine port.  libunit owns "out_fd" and "queue" from here on; "queue" is
 * a mapping of sizeof(nxt_port_queue_t) bytes.
 */

int
nxt_unit_test_add_queue_port(nxt_unit_ctx_t *ctx, pid_t pid, uint16_t id,
    int out_fd, void *queue)
{
    nxt_unit_port_t  new_port, *port;

    nxt_unit_port_id_init(&new_port.id, pid, id);

    new_port.in_fd = -1;
    new_port.out_fd = out_fd;
    new_port.data = NULL;

    port = nxt_unit_add_port(ctx, &new_port, queue);
    if (nxt_slow_path(port == NULL)) {
        return NXT_UNIT_ERROR;
    }

    nxt_unit_port_release(port);

    return NXT_UNIT_OK;
}

#endif


static int
nxt_unit_ctx_ready(nxt_unit_ctx_t *ctx)
{
    nxt_unit_impl_t      *lib;
    nxt_unit_ctx_impl_t  *ctx_impl;

    ctx_impl = nxt_container_of(ctx, nxt_unit_ctx_impl_t, ctx);

    if (nxt_slow_path(ctx_impl->ready)) {
        return NXT_UNIT_OK;
    }

    ctx_impl->ready = 1;

    lib = nxt_container_of(ctx->unit, nxt_unit_impl_t, unit);

    /* Call ready_handler() only for main context. */
    if (&lib->main_ctx == ctx_impl && lib->callbacks.ready_handler != NULL) {
        return lib->callbacks.ready_handler(ctx);
    }

    if (&lib->main_ctx != ctx_impl) {
        /* Check if the main context is already stopped or quit. */
        if (nxt_slow_path(!lib->main_ctx.ready)) {
            ctx_impl->ready = 0;

            nxt_unit_quit(ctx, lib->main_ctx.quit_param);

            return NXT_UNIT_OK;
        }

        if (lib->callbacks.add_port != NULL) {
            lib->callbacks.add_port(ctx, lib->shared_port);
        }
    }

    return NXT_UNIT_OK;
}


static int
nxt_unit_process_req_headers(nxt_unit_ctx_t *ctx, nxt_unit_recv_msg_t *recv_msg,
    nxt_unit_request_info_t **preq)
{
    char                          *method, *target, *preread;
    int                           res, wait_body;
    nxt_unit_impl_t               *lib;
    nxt_unit_port_id_t            port_id;
    nxt_unit_request_t            hdr;
    nxt_unit_mmap_buf_t           *b;
    nxt_unit_request_info_t       *req;
    nxt_unit_request_info_impl_t  *req_impl;

    if (nxt_slow_path(recv_msg->mmap == 0)) {
        nxt_unit_warn(ctx, "#%"PRIu32": data is not in shared memory",
                      recv_msg->stream);

        goto fail;
    }

    if (nxt_slow_path(recv_msg->size < sizeof(nxt_unit_request_t))) {
        nxt_unit_warn(ctx, "#%"PRIu32": data too short: %d while at least "
                      "%d expected", recv_msg->stream, (int) recv_msg->size,
                      (int) sizeof(nxt_unit_request_t));

        goto fail;
    }

    /*
     * The request is in a segment that every process of the application
     * maps writable: the router wrote it, but a sibling process can change
     * it at any time.  So every value is read once.  The fixed part and
     * each field are copied out through volatile, the checks and the uses
     * take the copies, and every sptr is resolved with
     * nxt_unit_sptr_in_buf(), which reads the offset once.  The pointers it
     * returns are the ones used.
     */
    {
        void                *name, *value, *end;
        uint32_t            i;
        nxt_unit_field_t    uf;
        nxt_unit_request_t  *vr = recv_msg->start;
        uint32_t            vsize = recv_msg->size;

        hdr = *(volatile nxt_unit_request_t *) vr;

        /*
         * The fields[] array trails the fixed request struct; its region
         * (fields_count * sizeof(nxt_unit_field_t)) must lie within the
         * received buffer before the per-field sptr loop below -- and
         * before nxt_unit_request_group_dup_fields() and the language
         * modules -- dereference fields[i].  64-bit math keeps the
         * multiplication from overflowing a 32-bit fields_count.
         */
        if (nxt_slow_path(sizeof(nxt_unit_request_t)
                          + (uint64_t) hdr.fields_count
                            * sizeof(nxt_unit_field_t)
                          > vsize))
        {
            nxt_unit_warn(ctx, "#%"PRIu32": malformed request: fields_count "
                          "%"PRIu32" exceeds buffer", recv_msg->stream,
                          hdr.fields_count);
            goto fail;
        }

        method = nxt_unit_sptr_in_buf(&vr->method, hdr.method_length,
                                      recv_msg->start, vsize);
        target = nxt_unit_sptr_in_buf(&vr->target, hdr.target_length,
                                      recv_msg->start, vsize);
        preread = nxt_unit_sptr_in_buf(&vr->preread_content, 0,
                                       recv_msg->start, vsize);

        if (nxt_slow_path(
               method == NULL || target == NULL || preread == NULL
            || !nxt_unit_sptr_in_buf(&vr->version, hdr.version_length,
                                     recv_msg->start, vsize)
            || !nxt_unit_sptr_in_buf(&vr->remote, hdr.remote_length,
                                     recv_msg->start, vsize)
            || !nxt_unit_sptr_in_buf(&vr->local_addr, hdr.local_addr_length,
                                     recv_msg->start, vsize)
            || !nxt_unit_sptr_in_buf(&vr->local_port, hdr.local_port_length,
                                     recv_msg->start, vsize)
            || !nxt_unit_sptr_in_buf(&vr->server_name,
                                     hdr.server_name_length,
                                     recv_msg->start, vsize)
            || !nxt_unit_sptr_in_buf(&vr->path, hdr.path_length,
                                     recv_msg->start, vsize)
            || !nxt_unit_sptr_in_buf(&vr->query, hdr.query_length,
                                     recv_msg->start, vsize)))
        {
            nxt_unit_warn(ctx, "#%"PRIu32": malformed request: "
                          "sptr out of buffer", recv_msg->stream);
            goto fail;
        }

        /*
         * Field strings must also lie past fields[]: the router puts them
         * there, and nxt_unit_request_group_dup_fields() moves fields one
         * slot on by subtracting sizeof(nxt_unit_field_t) from their
         * offsets, which a target inside fields[] would underflow.
         */
        end = &vr->fields[hdr.fields_count];

        for (i = 0; i < hdr.fields_count; i++) {
            uf = *(volatile nxt_unit_field_t *) &vr->fields[i];

            name = nxt_unit_sptr_in_buf(&vr->fields[i].name, uf.name_length,
                                        recv_msg->start, vsize);
            value = nxt_unit_sptr_in_buf(&vr->fields[i].value,
                                         uf.value_length,
                                         recv_msg->start, vsize);

            if (nxt_slow_path(name == NULL || value == NULL
                              || name < end || value < end))
            {
                nxt_unit_warn(ctx, "#%"PRIu32": malformed request: field "
                              "%"PRIu32" sptr out of buffer",
                              recv_msg->stream, i);
                goto fail;
            }
        }

        /*
         * The cached header indexes also arrive from the peer.  Consumers
         * (language modules) dereference fields[<index>] after only
         * checking against NXT_UNIT_NONE_FIELD, so an in-range fields_count
         * paired with an out-of-range cached index still drives an OOB
         * read.  Reject any that is neither "unset" nor a valid index.
         */
        if (nxt_slow_path(
               (hdr.content_length_field != NXT_UNIT_NONE_FIELD
                && hdr.content_length_field >= hdr.fields_count)
            || (hdr.content_type_field != NXT_UNIT_NONE_FIELD
                && hdr.content_type_field >= hdr.fields_count)
            || (hdr.cookie_field != NXT_UNIT_NONE_FIELD
                && hdr.cookie_field >= hdr.fields_count)
            || (hdr.authorization_field != NXT_UNIT_NONE_FIELD
                && hdr.authorization_field >= hdr.fields_count)))
        {
            nxt_unit_warn(ctx, "#%"PRIu32": malformed request: cached field "
                          "index out of range", recv_msg->stream);
            goto fail;
        }
    }

    req_impl = nxt_unit_request_info_get(ctx);
    if (nxt_slow_path(req_impl == NULL)) {
        nxt_unit_warn(ctx, "#%"PRIu32": request info allocation failed",
                      recv_msg->stream);

        goto fail;
    }

    req = &req_impl->req;

    /*
     * A new request info does not have this field set, and a released one
     * has it NULL.  The ERROR path of the check below reads it.
     */
    req->response_port = NULL;

    req->request = recv_msg->start;

    b = recv_msg->incoming_buf;

    req->request_buf = &b->buf;
    req->response = NULL;
    req->response_buf = NULL;

    req->content_length = hdr.content_length;

    /* The pointer from the check, not the sptr read again. */
    req->content_buf = req->request_buf;
    req->content_buf->free = preread;

    req_impl->stream = recv_msg->stream;

    req_impl->outgoing_buf = NULL;

    for (b = recv_msg->incoming_buf; b != NULL; b = b->next) {
        b->req = req;
    }

    /* "Move" incoming buffer list to req_impl. */
    req_impl->incoming_buf = recv_msg->incoming_buf;
    req_impl->incoming_buf->prev = &req_impl->incoming_buf;
    recv_msg->incoming_buf = NULL;

    req->content_fd = recv_msg->fd[0];
    recv_msg->fd[0] = -1;

    req->response_max_fields = 0;
    req_impl->state = NXT_UNIT_RS_START;
    req_impl->websocket = 0;
    req_impl->in_hash = 0;
    req_impl->held = 0;
    /*
     * The frames of a websocket can wait in the router for a slow client.
     * In plain memory they wait in the router's heap; in shared memory each
     * would hold a chunk of the "shm" limit of the application.  So a
     * websocket stays on the socket, as in 1.37.0.
     */
    req_impl->queue_state = hdr.websocket_handshake ? NXT_UNIT_REQ_SOCKET
                                                    : NXT_UNIT_REQ_UNQUEUED;

    nxt_unit_debug(ctx, "#%"PRIu32": %.*s %.*s (%d)", recv_msg->stream,
                   (int) hdr.method_length, method,
                   (int) hdr.target_length, target,
                   (int) hdr.content_length);

    nxt_unit_port_id_init(&port_id, recv_msg->pid, recv_msg->reply_port);

    res = nxt_unit_request_check_response_port(req, &port_id);
    if (nxt_slow_path(res == NXT_UNIT_ERROR)) {
        /*
         * libunit has no descriptor for the reply port, so it cannot send
         * RPC_ERROR.  Release the request now.  Otherwise nxt_unit_quit()
         * finds it active and sends RPC_ERROR through ->response_port,
         * which is NULL or a port with no descriptor.
         */
        nxt_unit_request_info_release(req);

        return NXT_UNIT_ERROR;
    }

    if (nxt_fast_path(res == NXT_UNIT_OK)) {
        lib = nxt_container_of(ctx->unit, nxt_unit_impl_t, unit);

        wait_body = req->content_length
                    > (uint64_t) (req->content_buf->end
                                  - req->content_buf->free);

        /*
         * The router sends the rest of the body after the acknowledgement.
         * Another thread can read it at once: a Go application reads the
         * shared port and the port of the context in two threads.  So the
         * request must be in the hash before the acknowledgement is sent.
         */
        if (wait_body) {
            res = nxt_unit_request_hash_add(ctx, req);
            if (nxt_slow_path(res != NXT_UNIT_OK)) {
                nxt_unit_req_warn(req, "failed to add request to hash");

                nxt_unit_request_done(req, NXT_UNIT_ERROR);

                return NXT_UNIT_ERROR;
            }

            if (lib->callbacks.data_handler == NULL) {
                nxt_unit_request_hold(req);
            }
        }

        res = nxt_unit_send_req_headers_ack(req);
        if (nxt_slow_path(res == NXT_UNIT_ERROR)) {
            nxt_unit_request_done(req, NXT_UNIT_ERROR);

            return NXT_UNIT_ERROR;
        }

        /*
         * If application have separate data handler, we may start
         * request processing and process data when it is arrived.
         * Otherwise "req" belongs to the thread that reads the body.
         */
        if (wait_body && lib->callbacks.data_handler == NULL) {
            return NXT_UNIT_OK;
        }

        if (preq == NULL) {
            lib->callbacks.request_handler(req);

            nxt_unit_ctx_detached_done(ctx);

        } else {
            *preq = req;
        }
    }

    return NXT_UNIT_OK;

fail:

    nxt_unit_req_headers_fail(ctx, recv_msg);

    return NXT_UNIT_ERROR;
}


static int
nxt_unit_process_req_body(nxt_unit_ctx_t *ctx, nxt_unit_recv_msg_t *recv_msg)
{
    uint64_t                 l;
    nxt_unit_impl_t          *lib;
    nxt_unit_mmap_buf_t      *b;
    nxt_unit_request_info_t  *req;

    req = nxt_unit_request_hash_find(ctx, recv_msg->stream, recv_msg->last);
    if (req == NULL) {
        return NXT_UNIT_OK;
    }

    lib = nxt_container_of(ctx->unit, nxt_unit_impl_t, unit);

    /*
     * The router sends a body part of a few bytes in the message itself
     * and not through shared memory.  The read buffer of the message does
     * not live as long as the request, so the part is copied.
     */
    if (recv_msg->mmap == 0 && recv_msg->size > 0) {
        b = nxt_unit_mmap_buf_get(ctx);

        if (nxt_fast_path(b != NULL)) {
            /* A buffer must be in a list before it can be released. */
            nxt_unit_mmap_buf_insert(&recv_msg->incoming_buf, b);

            b->free_ptr = nxt_unit_malloc(ctx, recv_msg->size);

            if (nxt_slow_path(b->free_ptr == NULL)) {
                nxt_unit_mmap_buf_release(b);
                b = NULL;
            }
        }

        if (nxt_slow_path(b == NULL)) {
            nxt_unit_req_alert(req, "failed to allocate memory for a body "
                               "part");

            /*
             * With a data handler the application has the request already,
             * so it is not released here.  In the other case nobody else
             * knows the request.
             */
            if (lib->callbacks.data_handler == NULL) {
                nxt_unit_request_done(req, NXT_UNIT_ERROR);
            }

            return NXT_UNIT_ERROR;
        }

        memcpy(b->free_ptr, recv_msg->start, recv_msg->size);

        b->plain_ptr = b->free_ptr;
        b->buf.start = b->free_ptr;
        b->buf.free = b->buf.start;
        b->buf.end = b->buf.start + recv_msg->size;
    }

    l = req->content_buf->end - req->content_buf->free;

    for (b = recv_msg->incoming_buf; b != NULL; b = b->next) {
        b->req = req;
        l += b->buf.end - b->buf.free;
    }

    if (recv_msg->incoming_buf != NULL) {
        b = nxt_container_of(req->content_buf, nxt_unit_mmap_buf_t, buf);

        while (b->next != NULL) {
            b = b->next;
        }

        /* "Move" incoming buffer list to req_impl. */
        b->next = recv_msg->incoming_buf;
        b->next->prev = &b->next;

        recv_msg->incoming_buf = NULL;
    }

    req->content_fd = recv_msg->fd[0];
    recv_msg->fd[0] = -1;

    if (lib->callbacks.data_handler != NULL) {
        lib->callbacks.data_handler(req);

        return NXT_UNIT_OK;
    }

    if (req->content_fd != -1 || l == req->content_length) {
        nxt_unit_request_unhold(req);

        lib->callbacks.request_handler(req);

        nxt_unit_ctx_detached_done(ctx);
    }

    return NXT_UNIT_OK;
}


static int
nxt_unit_request_check_response_port(nxt_unit_request_info_t *req,
    nxt_unit_port_id_t *port_id)
{
    int                           res;
    nxt_unit_ctx_t                *ctx;
    nxt_unit_impl_t               *lib;
    nxt_unit_port_t               *port;
    nxt_unit_process_t            *process;
    nxt_unit_ctx_impl_t           *ctx_impl;
    nxt_unit_port_impl_t          *port_impl;
    nxt_unit_request_info_impl_t  *req_impl;

    ctx = req->ctx;
    lib = nxt_container_of(ctx->unit, nxt_unit_impl_t, unit);
    ctx_impl = nxt_container_of(ctx, nxt_unit_ctx_impl_t, ctx);

    pthread_mutex_lock(&lib->mutex);

    port = nxt_unit_port_hash_find(&lib->ports, port_id, 0);

    if (nxt_fast_path(port != NULL)) {
        port_impl = nxt_container_of(port, nxt_unit_port_impl_t, port);
        req->response_port = port;

        if (nxt_fast_path(port_impl->ready)) {
            pthread_mutex_unlock(&lib->mutex);

            nxt_unit_debug(ctx, "check_response_port: found port{%d,%d}",
                           (int) port->id.pid, (int) port->id.id);

            return NXT_UNIT_OK;
        }

        nxt_unit_debug(ctx, "check_response_port: "
                       "port{%d,%d} already requested",
                       (int) port->id.pid, (int) port->id.id);

        req_impl = nxt_container_of(req, nxt_unit_request_info_impl_t, req);

        nxt_queue_insert_tail(&port_impl->awaiting_req,
                              &req_impl->port_wait_link);
        req_impl->port_wait = 1;

        pthread_mutex_unlock(&lib->mutex);

        nxt_atomic_fetch_add(&ctx_impl->wait_items, 1);

        return NXT_UNIT_AGAIN;
    }

    port_impl = nxt_unit_malloc(ctx, sizeof(nxt_unit_port_impl_t));
    if (nxt_slow_path(port_impl == NULL)) {
        nxt_unit_alert(ctx, "check_response_port: malloc(%d) failed",
                       (int) sizeof(nxt_unit_port_impl_t));

        pthread_mutex_unlock(&lib->mutex);

        return NXT_UNIT_ERROR;
    }

    port = &port_impl->port;

    port->id = *port_id;
    port->in_fd = -1;
    port->out_fd = -1;
    port->data = NULL;

    res = nxt_unit_port_hash_add(&lib->ports, port);
    if (nxt_slow_path(res != NXT_UNIT_OK)) {
        nxt_unit_alert(ctx, "check_response_port: %d,%d hash_add failed",
                       port->id.pid, port->id.id);

        pthread_mutex_unlock(&lib->mutex);

        nxt_unit_free(ctx, port);

        return NXT_UNIT_ERROR;
    }

    process = nxt_unit_process_find(lib, port_id->pid, 0);
    if (nxt_slow_path(process == NULL)) {
        nxt_unit_alert(ctx, "check_response_port: process %d not found",
                       port->id.pid);

        nxt_unit_port_hash_find(&lib->ports, port_id, 1);

        pthread_mutex_unlock(&lib->mutex);

        nxt_unit_free(ctx, port);

        return NXT_UNIT_ERROR;
    }

    nxt_queue_insert_tail(&process->ports, &port_impl->link);

    port_impl->process = process;
    port_impl->queue = NULL;
    port_impl->from_socket = 0;
    port_impl->socket_rbuf = NULL;

    nxt_queue_init(&port_impl->awaiting_req);

    req_impl = nxt_container_of(req, nxt_unit_request_info_impl_t, req);

    nxt_queue_insert_tail(&port_impl->awaiting_req, &req_impl->port_wait_link);
    req_impl->port_wait = 1;

    port_impl->use_count = 2;
    port_impl->ready = 0;

    req->response_port = port;

    /*
     * Send GET_PORT with the mutex held, as nxt_unit_quit() sends its QUIT
     * broadcast.  Then no NEW_PORT for this port can move the request off
     * ->awaiting_req (nxt_unit_process_awaiting_req()) before a failure is
     * undone below.
     */
    res = nxt_unit_get_port(ctx, port_id);
    if (nxt_slow_path(res == NXT_UNIT_ERROR)) {
        /*
         * The caller releases the request, so it must not stay on the
         * port's list.  Remove the port too.  It has no descriptor, and a
         * later request would find it and wait for a NEW_PORT that was
         * never asked for.  The request holds the other reference.
         */
        nxt_queue_remove(&req_impl->port_wait_link);
        req_impl->port_wait = 0;

        (void) nxt_unit_port_hash_find(&lib->ports, port_id, 1);

        nxt_queue_remove(&port_impl->link);

        pthread_mutex_unlock(&lib->mutex);

        nxt_unit_port_release(port);

        return NXT_UNIT_ERROR;
    }

    pthread_mutex_unlock(&lib->mutex);

    nxt_atomic_fetch_add(&ctx_impl->wait_items, 1);

    return NXT_UNIT_AGAIN;
}


static int
nxt_unit_response_port_ready(nxt_unit_request_info_t *req)
{
    int                   ready;
    nxt_unit_impl_t       *lib;
    nxt_unit_port_impl_t  *port_impl;

    lib = nxt_container_of(req->ctx->unit, nxt_unit_impl_t, unit);
    port_impl = nxt_container_of(req->response_port, nxt_unit_port_impl_t,
                                 port);

    pthread_mutex_lock(&lib->mutex);
    ready = port_impl->ready;
    pthread_mutex_unlock(&lib->mutex);

    return ready;
}


static int
nxt_unit_send_req_headers_ack(nxt_unit_request_info_t *req)
{
    ssize_t                       res;
    nxt_port_msg_t                msg;
    nxt_unit_impl_t               *lib;
    nxt_unit_ctx_impl_t           *ctx_impl;
    nxt_unit_request_info_impl_t  *req_impl;

    lib = nxt_container_of(req->ctx->unit, nxt_unit_impl_t, unit);
    ctx_impl = nxt_container_of(req->ctx, nxt_unit_ctx_impl_t, ctx);
    req_impl = nxt_container_of(req, nxt_unit_request_info_impl_t, req);

    memset(&msg, 0, sizeof(nxt_port_msg_t));

    msg.stream = req_impl->stream;
    msg.pid = lib->pid;
    msg.reply_port = ctx_impl->read_port->id.id;
    msg.type = _NXT_PORT_MSG_REQ_HEADERS_ACK;

    res = nxt_unit_req_send(req, &msg, sizeof(msg));
    if (nxt_slow_path(res != sizeof(msg))) {
        return NXT_UNIT_ERROR;
    }

    return NXT_UNIT_OK;
}


/*
 * An application without a data handler gets a request when its body is
 * complete.  Until then libunit holds the request, and meanwhile the context
 * can take another one from the shared queue and run it.  If the process
 * dies there, no application code has seen the held request.  The mark in
 * the shared memory of the request tells this to the router, which sends
 * the request to another process instead of answering 503.
 *
 * Call it before the acknowledgement is sent: another thread can read the
 * body at once (nxt_unit_process_req_headers()).
 */

static void
nxt_unit_request_hold(nxt_unit_request_info_t *req)
{
    nxt_unit_request_info_impl_t  *req_impl;

    req_impl = nxt_container_of(req, nxt_unit_request_info_impl_t, req);

    req_impl->held = 1;

    /* A release store: see nxt_port_mmap_buf_held() in the router. */
    nxt_atomic_store_release(&req->request->tls,
                             req->request->tls | NXT_UNIT_REQUEST_HELD);
}


/*
 * Application code can see the request from here on, or its memory is
 * released: the router must not send it again.  The store comes before the
 * call of the request handler in program order, and the router reads the
 * mark only after the kernel has reported the death of the process.
 */

static void
nxt_unit_request_unhold(nxt_unit_request_info_t *req)
{
    nxt_unit_request_info_impl_t  *req_impl;

    req_impl = nxt_container_of(req, nxt_unit_request_info_impl_t, req);

    if (req_impl->held) {
        req_impl->held = 0;

        nxt_atomic_store(&req->request->tls,
                         req->request->tls & ~NXT_UNIT_REQUEST_HELD);
    }
}


/*
 * A worker that took a request from the shared queue holds it alone: the
 * router cannot take it back, and it waits for REQ_HEADERS_ACK.  When the
 * request fails before the acknowledgement, libunit sends RPC_ERROR, the
 * message that nxt_unit_request_done() sends for a failed request.  The
 * router then answers 503 and releases the request
 * (nxt_router_response_error_handler()).  Without this message the router
 * waits for ever, or until "limits": {"timeout"}.
 *
 * The message goes to the reply port of the request.  libunit can send it
 * only when it knows that port and has its descriptor.  A port that is not
 * ready has no descriptor yet.
 *
 * The message goes to the socket, as the acknowledgement does.  The request
 * sent nothing before it, so the order of its messages does not matter
 * here.  Thus every request still sends one datagram (nxt_unit_req_send()).
 *
 * Call it once for each failed request, before a request info holds the
 * stream.  After that, nxt_unit_request_done() answers.
 */

static void
nxt_unit_req_headers_fail(nxt_unit_ctx_t *ctx, nxt_unit_recv_msg_t *recv_msg)
{
    int                   ready;
    nxt_port_msg_t        msg;
    nxt_unit_impl_t       *lib;
    nxt_unit_port_t       *port;
    nxt_unit_port_id_t    port_id;
    nxt_unit_port_impl_t  *port_impl;

    lib = nxt_container_of(ctx->unit, nxt_unit_impl_t, unit);

    nxt_unit_port_id_init(&port_id, recv_msg->pid, recv_msg->reply_port);

    ready = 0;

    pthread_mutex_lock(&lib->mutex);

    port = nxt_unit_port_hash_find(&lib->ports, &port_id, 0);

    if (port != NULL) {
        port_impl = nxt_container_of(port, nxt_unit_port_impl_t, port);
        ready = port_impl->ready;
    }

    pthread_mutex_unlock(&lib->mutex);

    if (nxt_slow_path(port == NULL)) {
        nxt_unit_warn(ctx, "#%"PRIu32": port{%d,%d} is not known, the router "
                      "is not told of the error", recv_msg->stream,
                      (int) recv_msg->pid, (int) recv_msg->reply_port);
        return;
    }

    if (nxt_slow_path(!ready)) {
        nxt_unit_warn(ctx, "#%"PRIu32": port{%d,%d} is not ready, the router "
                      "is not told of the error", recv_msg->stream,
                      (int) recv_msg->pid, (int) recv_msg->reply_port);

        nxt_unit_port_release(port);

        return;
    }

    memset(&msg, 0, sizeof(nxt_port_msg_t));

    msg.stream = recv_msg->stream;
    msg.pid = lib->pid;
    msg.type = _NXT_PORT_MSG_RPC_ERROR;
    msg.last = 1;

    (void) nxt_unit_port_send_impl(ctx, port, &msg, sizeof(msg), NULL, 0,
                                   NULL, 0);

    nxt_unit_port_release(port);
}


static int
nxt_unit_process_websocket(nxt_unit_ctx_t *ctx, nxt_unit_recv_msg_t *recv_msg)
{
    size_t                           size, hsize;
    nxt_unit_impl_t                  *lib;
    nxt_websocket_header_t           wsh;
    nxt_unit_mmap_buf_t              *b;
    nxt_unit_callbacks_t             *cb;
    nxt_unit_request_info_t          *req;
    nxt_unit_request_info_impl_t     *req_impl;
    nxt_unit_websocket_frame_impl_t  *ws_impl;

    req = nxt_unit_request_hash_find(ctx, recv_msg->stream, recv_msg->last);
    if (nxt_slow_path(req == NULL)) {
        return NXT_UNIT_OK;
    }

    req_impl = nxt_container_of(req, nxt_unit_request_info_impl_t, req);

    lib = nxt_container_of(ctx->unit, nxt_unit_impl_t, unit);
    cb = &lib->callbacks;

    if (cb->websocket_handler && recv_msg->size >= 2) {
        ws_impl = nxt_unit_websocket_frame_get(ctx);
        if (nxt_slow_path(ws_impl == NULL)) {
            nxt_unit_warn(ctx, "#%"PRIu32": websocket frame allocation failed",
                          req_impl->stream);

            return NXT_UNIT_ERROR;
        }

        ws_impl->ws.req = req;

        ws_impl->buf = NULL;

        if (recv_msg->mmap) {
            for (b = recv_msg->incoming_buf; b != NULL; b = b->next) {
                b->req = req;
            }

            /* "Move" incoming buffer list to ws_impl. */
            ws_impl->buf = recv_msg->incoming_buf;
            ws_impl->buf->prev = &ws_impl->buf;
            recv_msg->incoming_buf = NULL;

            b = ws_impl->buf;

        } else {
            b = nxt_unit_mmap_buf_get(ctx);
            if (nxt_slow_path(b == NULL)) {
                nxt_unit_alert(ctx, "#%"PRIu32": failed to allocate buf",
                               req_impl->stream);

                nxt_unit_websocket_frame_release(&ws_impl->ws);

                return NXT_UNIT_ERROR;
            }

            b->req = req;
            b->buf.start = recv_msg->start;
            b->buf.free = b->buf.start;
            b->buf.end = b->buf.start + recv_msg->size;

            nxt_unit_mmap_buf_insert(&ws_impl->buf, b);
        }

        ws_impl->ws.header = (void *) b->buf.start;

        size = b->buf.end - b->buf.start;

        if (nxt_slow_path(size < 2)) {
            nxt_unit_warn(ctx, "#%"PRIu32": truncated websocket frame header",
                          req_impl->stream);
            nxt_unit_websocket_frame_release(&ws_impl->ws);
            return NXT_UNIT_ERROR;
        }

        /*
         * The frame is in shared memory a sibling process can write, so the
         * header is copied out once: the two fixed bytes first, which give
         * the header size, then the rest.  The length and the mask flag
         * come from the copy.
         */
        nxt_unit_shm_copy(&wsh, b->buf.start, 2);

        hsize = nxt_websocket_frame_header_size(&wsh);

        /*
         * Reject truncated frames before reading the extended length /
         * mask fields or advancing buf.free past buf.end.  A 2-byte
         * frame whose header advertises a 14-byte extended length would
         * otherwise OOB-read b->buf.start + hsize - 4 (mask) and the
         * 8-byte extended length, and break the buffer invariant.
         */
        if (nxt_slow_path(size < hsize)) {
            nxt_unit_warn(ctx, "#%"PRIu32": truncated websocket frame: "
                          "hsize %zu > buf size %zu",
                          req_impl->stream, hsize, size);

            nxt_unit_websocket_frame_release(&ws_impl->ws);

            return NXT_UNIT_ERROR;
        }

        if (hsize > 2) {
            nxt_unit_shm_copy(wsh.payload_len_, b->buf.start + 2,
                              nxt_min(hsize, sizeof(wsh)) - 2);
        }

        ws_impl->ws.payload_len = nxt_websocket_frame_payload_len(&wsh);

        if (wsh.mask) {
            ws_impl->ws.mask = (uint8_t *) b->buf.start + hsize - 4;

        } else {
            ws_impl->ws.mask = NULL;
        }

        b->buf.free += hsize;

        ws_impl->ws.content_buf = &b->buf;
        ws_impl->ws.content_length = ws_impl->ws.payload_len;

        nxt_unit_req_debug(req, "websocket_handler: opcode=%d, "
                           "payload_len=%"PRIu64,
                            ws_impl->ws.header->opcode,
                            ws_impl->ws.payload_len);

        cb->websocket_handler(&ws_impl->ws);
    }

    if (recv_msg->last) {
        if (cb->close_handler) {
            nxt_unit_req_debug(req, "close_handler");

            cb->close_handler(req);

        } else {
            nxt_unit_request_done(req, NXT_UNIT_ERROR);
        }
    }

    return NXT_UNIT_OK;
}


static int
nxt_unit_process_shm_ack(nxt_unit_ctx_t *ctx)
{
    nxt_unit_impl_t       *lib;
    nxt_unit_callbacks_t  *cb;

    lib = nxt_container_of(ctx->unit, nxt_unit_impl_t, unit);
    cb = &lib->callbacks;

    if (cb->shm_ack_handler != NULL) {
        cb->shm_ack_handler(ctx);
    }

    return NXT_UNIT_OK;
}


#if (NXT_TESTS)
static unsigned int  nxt_unit_test_request_info_failure_count;


void
nxt_unit_test_request_info_failures(unsigned int failures)
{
    nxt_unit_test_request_info_failure_count = failures;
}
#endif


static nxt_unit_request_info_impl_t *
nxt_unit_request_info_get(nxt_unit_ctx_t *ctx)
{
    nxt_unit_impl_t               *lib;
    nxt_queue_link_t              *lnk;
    nxt_unit_ctx_impl_t           *ctx_impl;
    nxt_unit_request_info_impl_t  *req_impl;

#if (NXT_TESTS)
    if (nxt_slow_path(nxt_unit_test_request_info_failure_count > 0)) {
        nxt_unit_test_request_info_failure_count--;
        return NULL;
    }
#endif

    ctx_impl = nxt_container_of(ctx, nxt_unit_ctx_impl_t, ctx);

    lib = nxt_container_of(ctx->unit, nxt_unit_impl_t, unit);

    pthread_mutex_lock(&ctx_impl->mutex);

    if (nxt_queue_is_empty(&ctx_impl->free_req)) {
        pthread_mutex_unlock(&ctx_impl->mutex);

        req_impl = nxt_unit_malloc(ctx, sizeof(nxt_unit_request_info_impl_t)
                                        + lib->request_data_size);
        if (nxt_slow_path(req_impl == NULL)) {
            return NULL;
        }

        req_impl->req.unit = ctx->unit;
        req_impl->req.ctx = ctx;

        pthread_mutex_lock(&ctx_impl->mutex);

    } else {
        lnk = nxt_queue_first(&ctx_impl->free_req);
        nxt_queue_remove(lnk);

        req_impl = nxt_container_of(lnk, nxt_unit_request_info_impl_t, link);
    }

    /* Before the request is in active_req: nxt_unit_ctx_unpark_req(). */
    req_impl->port_wait = 0;

    nxt_queue_insert_tail(&ctx_impl->active_req, &req_impl->link);

    pthread_mutex_unlock(&ctx_impl->mutex);

    req_impl->req.data = NULL;

    /*
     * nxt_unit_quit() calls close_handler() also for a request which still
     * waits for its body, and request_handler() has not seen that one.  The
     * zeros let the module tell it from a request it has set up; the memory
     * is not initialized, or holds the data of an earlier request.
     */
    if (lib->request_data_size != 0) {
        req_impl->req.data = req_impl->extra_data;

        memset(req_impl->extra_data, 0, lib->request_data_size);
    }

    return req_impl;
}


static void
nxt_unit_request_info_release(nxt_unit_request_info_t *req)
{
    nxt_unit_ctx_t                *ctx;
    nxt_unit_ctx_impl_t           *ctx_impl;
    nxt_unit_request_info_impl_t  *req_impl;

    ctx = req->ctx;
    ctx_impl = nxt_container_of(ctx, nxt_unit_ctx_impl_t, ctx);
    req_impl = nxt_container_of(req, nxt_unit_request_info_impl_t, req);

    /*
     * Another thread can run the context, as in the Go module.  Without a
     * request the context can quit, and that thread then releases it.
     */
    nxt_unit_ctx_use(ctx);

    req->response = NULL;
    req->response_buf = NULL;

    nxt_unit_request_unhold(req);

    if (req_impl->in_hash) {
        nxt_unit_request_hash_find(req->ctx, req_impl->stream, 1);
    }

    while (req_impl->outgoing_buf != NULL) {
        nxt_unit_mmap_buf_free(req_impl->outgoing_buf);
    }

    while (req_impl->incoming_buf != NULL) {
        nxt_unit_mmap_buf_free(req_impl->incoming_buf);
    }

    if (req->content_fd != -1) {
        nxt_unit_close(req->content_fd);

        req->content_fd = -1;
    }

    if (req->response_port != NULL) {
        nxt_unit_port_release(req->response_port);

        req->response_port = NULL;
    }

    req_impl->state = NXT_UNIT_RS_RELEASED;

    pthread_mutex_lock(&ctx_impl->mutex);

    nxt_queue_remove(&req_impl->link);

    nxt_queue_insert_tail(&ctx_impl->free_req, &req_impl->link);

    pthread_mutex_unlock(&ctx_impl->mutex);

    if (nxt_slow_path(!nxt_unit_chk_ready(ctx))) {
        nxt_unit_quit(ctx, NXT_QUIT_GRACEFUL);
    }

    nxt_unit_ctx_release(ctx);
}


static void
nxt_unit_request_info_free(nxt_unit_request_info_impl_t *req_impl)
{
    nxt_unit_ctx_impl_t  *ctx_impl;

    ctx_impl = nxt_container_of(req_impl->req.ctx, nxt_unit_ctx_impl_t, ctx);

    nxt_queue_remove(&req_impl->link);

    if (req_impl != &ctx_impl->req) {
        nxt_unit_free(&ctx_impl->ctx, req_impl);
    }
}


static nxt_unit_websocket_frame_impl_t *
nxt_unit_websocket_frame_get(nxt_unit_ctx_t *ctx)
{
    nxt_queue_link_t                 *lnk;
    nxt_unit_ctx_impl_t              *ctx_impl;
    nxt_unit_websocket_frame_impl_t  *ws_impl;

    ctx_impl = nxt_container_of(ctx, nxt_unit_ctx_impl_t, ctx);

    pthread_mutex_lock(&ctx_impl->mutex);

    if (nxt_queue_is_empty(&ctx_impl->free_ws)) {
        pthread_mutex_unlock(&ctx_impl->mutex);

        ws_impl = nxt_unit_malloc(ctx, sizeof(nxt_unit_websocket_frame_impl_t));
        if (nxt_slow_path(ws_impl == NULL)) {
            return NULL;
        }

    } else {
        lnk = nxt_queue_first(&ctx_impl->free_ws);
        nxt_queue_remove(lnk);

        pthread_mutex_unlock(&ctx_impl->mutex);

        ws_impl = nxt_container_of(lnk, nxt_unit_websocket_frame_impl_t, link);
    }

    ws_impl->ctx_impl = ctx_impl;

    return ws_impl;
}


static void
nxt_unit_websocket_frame_release(nxt_unit_websocket_frame_t *ws)
{
    nxt_unit_websocket_frame_impl_t  *ws_impl;

    ws_impl = nxt_container_of(ws, nxt_unit_websocket_frame_impl_t, ws);

    while (ws_impl->buf != NULL) {
        nxt_unit_mmap_buf_free(ws_impl->buf);
    }

    ws->req = NULL;

    pthread_mutex_lock(&ws_impl->ctx_impl->mutex);

    nxt_queue_insert_tail(&ws_impl->ctx_impl->free_ws, &ws_impl->link);

    pthread_mutex_unlock(&ws_impl->ctx_impl->mutex);
}


static void
nxt_unit_websocket_frame_free(nxt_unit_ctx_t *ctx,
    nxt_unit_websocket_frame_impl_t *ws_impl)
{
    nxt_queue_remove(&ws_impl->link);

    nxt_unit_free(ctx, ws_impl);
}


uint16_t
nxt_unit_field_hash(const char *name, size_t name_length)
{
    u_char      ch;
    uint32_t    hash;
    const char  *p, *end;

    hash = 159406; /* Magic value copied from nxt_http_parse.c */
    end = name + name_length;

    for (p = name; p < end; p++) {
        ch = *p;
        hash = (hash << 4) + hash + nxt_lowcase(ch);
    }

    hash = (hash >> 16) ^ hash;

    return hash;
}


void
nxt_unit_request_group_dup_fields(nxt_unit_request_info_t *req)
{
    char                *name, *jname;
    void                *start;
    uint32_t            i, j, n, size;
    uint64_t            bit, seen_hashes, dup_hashes;
    nxt_unit_field_t    *fields, f, fi, fj;
    nxt_unit_request_t  *r;

    static const nxt_str_t  content_length = nxt_string("content-length");
    static const nxt_str_t  content_type = nxt_string("content-type");
    static const nxt_str_t  cookie = nxt_string("cookie");
    static const nxt_str_t  authorization = nxt_string("authorization");

    nxt_unit_req_debug(req, "group_dup_fields");

    r = req->request;
    fields = r->fields;

    /*
     * The request was checked on arrival, but it is in shared memory a
     * sibling process can write, and this runs later.  So the count is read
     * once and checked again, each field is copied out before use, and the
     * names are resolved with nxt_unit_sptr_in_buf().  A request that does
     * not pass is left as it is.  So is a request without duplicate hashes:
     * it returns below, before any name is resolved.
     */
    start = req->request_buf->start;
    size = req->request_buf->end - req->request_buf->start;

    n = *(volatile uint32_t *) &r->fields_count;

    if (nxt_slow_path(sizeof(nxt_unit_request_t)
                      + (uint64_t) n * sizeof(nxt_unit_field_t)
                      > size))
    {
        nxt_unit_req_warn(req, "group_dup_fields: fields_count %"PRIu32
                          " exceeds buffer", n);
        return;
    }

    /*
     * Two fields with equal hashes set the same bit.  So a field whose bit
     * is not in dup_hashes has no duplicate, and a request with no bit in
     * dup_hashes has nothing to group.
     */

    seen_hashes = 0;
    dup_hashes = 0;

    for (i = 0; i < n; i++) {
        bit = 1ULL << (fields[i].hash & 63);
        dup_hashes |= seen_hashes & bit;
        seen_hashes |= bit;
    }

    if (nxt_fast_path(dup_hashes == 0)) {
        return;
    }

    for (i = 0; i < n; i++) {
        fi = *(volatile nxt_unit_field_t *) &fields[i];

        name = nxt_unit_sptr_in_buf(&fields[i].name, fi.name_length,
                                    start, size);
        if (nxt_slow_path(name == NULL)) {
            nxt_unit_req_warn(req, "group_dup_fields: field %"PRIu32
                              " name out of buffer", i);
            return;
        }

        switch (fi.hash) {
        case NXT_UNIT_HASH_CONTENT_LENGTH:
            if (fi.name_length == content_length.length
                && nxt_unit_memcasecmp(name, content_length.start,
                                       content_length.length) == 0)
            {
                r->content_length_field = i;
            }

            break;

        case NXT_UNIT_HASH_CONTENT_TYPE:
            if (fi.name_length == content_type.length
                && nxt_unit_memcasecmp(name, content_type.start,
                                       content_type.length) == 0)
            {
                r->content_type_field = i;
            }

            break;

        case NXT_UNIT_HASH_COOKIE:
            if (fi.name_length == cookie.length
                && nxt_unit_memcasecmp(name, cookie.start,
                                       cookie.length) == 0)
            {
                r->cookie_field = i;
            }

            break;

        case NXT_UNIT_HASH_AUTHORIZATION:
            if (fi.name_length == authorization.length
                && nxt_unit_memcasecmp(name, authorization.start,
                                       authorization.length) == 0)
            {
                r->authorization_field = i;
            }

            break;
        }

        if ((dup_hashes & (1ULL << (fi.hash & 63))) == 0) {
            continue;
        }

        for (j = i + 1; j < n; j++) {
            fj = *(volatile nxt_unit_field_t *) &fields[j];

            if (fi.hash != fj.hash || fi.name_length != fj.name_length) {
                continue;
            }

            jname = nxt_unit_sptr_in_buf(&fields[j].name, fj.name_length,
                                         start, size);
            if (nxt_slow_path(jname == NULL)) {
                nxt_unit_req_warn(req, "group_dup_fields: field %"PRIu32
                                  " name out of buffer", j);
                return;
            }

            if (nxt_unit_memcasecmp(name, jname, fj.name_length) != 0) {
                continue;
            }

            f = fj;
            f.value.offset += (j - (i + 1)) * sizeof(f);

            while (j > i + 1) {
                fields[j] = fields[j - 1];
                fields[j].name.offset -= sizeof(f);
                fields[j].value.offset -= sizeof(f);
                j--;
            }

            fields[j] = f;

            /* Assign the same name pointer for further grouping simplicity. */
            nxt_unit_sptr_set(&fields[j].name, name);

            i++;
        }
    }
}


static int
nxt_unit_response_init_impl(nxt_unit_request_info_t *req,
    uint16_t status, uint32_t max_fields_count, uint32_t max_fields_size,
    int nonblocking)
{
    int                           rc;
    uint32_t                      buf_size;
    nxt_unit_buf_t                *buf;
    nxt_unit_request_info_impl_t  *req_impl;

    req_impl = nxt_container_of(req, nxt_unit_request_info_impl_t, req);

    if (nxt_slow_path(req_impl->state >= NXT_UNIT_RS_RESPONSE_SENT)) {
        nxt_unit_req_warn(req, "init: response already sent");

        return NXT_UNIT_ERROR;
    }

    nxt_unit_req_debug(req, "init: %d, max fields %d/%d", (int) status,
                       (int) max_fields_count, (int) max_fields_size);

    if (nxt_slow_path(req_impl->state >= NXT_UNIT_RS_RESPONSE_INIT)) {
        nxt_unit_req_debug(req, "duplicate response init");
    }

    if (nxt_slow_path(nxt_unit_response_buf_size(max_fields_count,
                                                 max_fields_size,
                                                 &buf_size) != NXT_UNIT_OK))
    {
        nxt_unit_req_alert(req, "init: response buffer size overflow "
                           "(max_fields_count=%"PRIu32", max_fields_size=%"PRIu32")",
                           max_fields_count, max_fields_size);
        return NXT_UNIT_ERROR;
    }

    if (buf_size < NXT_UNIT_RESPONSE_PLAIN_ALLOC) {
        buf_size = NXT_UNIT_RESPONSE_PLAIN_ALLOC;
    }

    if (nxt_slow_path(req->response_buf != NULL)) {
        buf = req->response_buf;

        if (nxt_fast_path(buf_size <= (uint32_t) (buf->end - buf->start))) {
            goto init_response;
        }

        nxt_unit_buf_free(buf);

        req->response_buf = NULL;
        req->response = NULL;
        req->response_max_fields = 0;

        req_impl->state = NXT_UNIT_RS_START;
    }

    rc = NXT_UNIT_ERROR;

    buf = nxt_unit_response_buf_alloc_impl(req, buf_size,
                                           nonblocking ? &rc : NULL);
    if (nxt_slow_path(buf == NULL)) {
        return rc;
    }

init_response:

    memset(buf->start, 0, sizeof(nxt_unit_response_t));

    req->response_buf = buf;

    req->response = (nxt_unit_response_t *) buf->start;
    req->response->status = status;

    buf->free = buf->start + sizeof(nxt_unit_response_t)
                + max_fields_count * sizeof(nxt_unit_field_t);

    req->response_max_fields = max_fields_count;
    req_impl->state = NXT_UNIT_RS_RESPONSE_INIT;

    return NXT_UNIT_OK;
}


int
nxt_unit_response_init(nxt_unit_request_info_t *req,
    uint16_t status, uint32_t max_fields_count, uint32_t max_fields_size)
{
    return nxt_unit_response_init_impl(req, status, max_fields_count,
                                       max_fields_size, 0);
}


int
nxt_unit_response_init_nb(nxt_unit_request_info_t *req,
    uint16_t status, uint32_t max_fields_count, uint32_t max_fields_size)
{
    return nxt_unit_response_init_impl(req, status, max_fields_count,
                                       max_fields_size, 1);
}


int
nxt_unit_response_realloc(nxt_unit_request_info_t *req,
    uint32_t max_fields_count, uint32_t max_fields_size)
{
    char                          *p;
    uint32_t                      i, buf_size;
    nxt_unit_buf_t                *buf;
    nxt_unit_field_t              *f, *src;
    nxt_unit_response_t           *resp;
    nxt_unit_request_info_impl_t  *req_impl;

    req_impl = nxt_container_of(req, nxt_unit_request_info_impl_t, req);

    if (nxt_slow_path(req_impl->state < NXT_UNIT_RS_RESPONSE_INIT)) {
        nxt_unit_req_warn(req, "realloc: response not init");

        return NXT_UNIT_ERROR;
    }

    if (nxt_slow_path(req_impl->state >= NXT_UNIT_RS_RESPONSE_SENT)) {
        nxt_unit_req_warn(req, "realloc: response already sent");

        return NXT_UNIT_ERROR;
    }

    if (nxt_slow_path(max_fields_count < req->response->fields_count)) {
        nxt_unit_req_warn(req, "realloc: new max_fields_count is too small");

        return NXT_UNIT_ERROR;
    }

    if (nxt_slow_path(nxt_unit_response_buf_size(max_fields_count,
                                                 max_fields_size,
                                                 &buf_size) != NXT_UNIT_OK))
    {
        nxt_unit_req_alert(req, "realloc: response buffer size overflow "
                           "(max_fields_count=%"PRIu32", max_fields_size=%"PRIu32")",
                           max_fields_count, max_fields_size);
        return NXT_UNIT_ERROR;
    }

    if (buf_size < NXT_UNIT_RESPONSE_PLAIN_ALLOC) {
        buf_size = NXT_UNIT_RESPONSE_PLAIN_ALLOC;
    }

    nxt_unit_req_debug(req, "realloc %"PRIu32"", buf_size);

    buf = nxt_unit_response_buf_alloc(req, buf_size);
    if (nxt_slow_path(buf == NULL)) {
        nxt_unit_req_warn(req, "realloc: new buf allocation failed");
        return NXT_UNIT_ERROR;
    }

    resp = (nxt_unit_response_t *) buf->start;

    memset(resp, 0, sizeof(nxt_unit_response_t));

    resp->status = req->response->status;
    resp->content_length = req->response->content_length;

    p = buf->start + sizeof(nxt_unit_response_t)
        + max_fields_count * sizeof(nxt_unit_field_t);
    f = resp->fields;

    for (i = 0; i < req->response->fields_count; i++) {
        src = req->response->fields + i;

        if (nxt_slow_path(src->skip != 0)) {
            continue;
        }

        if (nxt_slow_path(src->name_length + src->value_length + 2
                          > (uint32_t) (buf->end - p)))
        {
            nxt_unit_req_warn(req, "realloc: not enough space for field"
                  " #%"PRIu32" (%p), (%"PRIu32" + %"PRIu32") required",
                  i, src, src->name_length, src->value_length);

            goto fail;
        }

        nxt_unit_sptr_set(&f->name, p);
        p = nxt_cpymem(p, nxt_unit_sptr_get(&src->name), src->name_length);
        *p++ = '\0';

        nxt_unit_sptr_set(&f->value, p);
        p = nxt_cpymem(p, nxt_unit_sptr_get(&src->value), src->value_length);
        *p++ = '\0';

        f->hash = src->hash;
        f->skip = 0;
        f->name_length = src->name_length;
        f->value_length = src->value_length;

        resp->fields_count++;
        f++;
    }

    if (req->response->piggyback_content_length > 0) {
        if (nxt_slow_path(req->response->piggyback_content_length
                          > (uint32_t) (buf->end - p)))
        {
            nxt_unit_req_warn(req, "realloc: not enought space for content"
                  " #%"PRIu32", %"PRIu32" required",
                  i, req->response->piggyback_content_length);

            goto fail;
        }

        resp->piggyback_content_length =
                                       req->response->piggyback_content_length;

        nxt_unit_sptr_set(&resp->piggyback_content, p);
        p = nxt_cpymem(p, nxt_unit_sptr_get(&req->response->piggyback_content),
                       req->response->piggyback_content_length);
    }

    buf->free = p;

    nxt_unit_buf_free(req->response_buf);

    req->response = resp;
    req->response_buf = buf;
    req->response_max_fields = max_fields_count;

    return NXT_UNIT_OK;

fail:

    nxt_unit_buf_free(buf);

    return NXT_UNIT_ERROR;
}


int
nxt_unit_response_is_init(nxt_unit_request_info_t *req)
{
    nxt_unit_request_info_impl_t  *req_impl;

    req_impl = nxt_container_of(req, nxt_unit_request_info_impl_t, req);

    return req_impl->state >= NXT_UNIT_RS_RESPONSE_INIT;
}


int
nxt_unit_response_add_field(nxt_unit_request_info_t *req,
    const char *name, uint8_t name_length,
    const char *value, uint32_t value_length)
{
    nxt_unit_buf_t                *buf;
    nxt_unit_field_t              *f;
    nxt_unit_response_t           *resp;
    nxt_unit_request_info_impl_t  *req_impl;

    req_impl = nxt_container_of(req, nxt_unit_request_info_impl_t, req);

    if (nxt_slow_path(req_impl->state != NXT_UNIT_RS_RESPONSE_INIT)) {
        nxt_unit_req_warn(req, "add_field: response not initialized or "
                          "already sent");

        return NXT_UNIT_ERROR;
    }

    resp = req->response;

    if (nxt_slow_path(resp->fields_count >= req->response_max_fields)) {
        nxt_unit_req_warn(req, "add_field: too many response fields (%d)",
                          (int) resp->fields_count);

        return NXT_UNIT_ERROR;
    }

    buf = req->response_buf;

    if (nxt_slow_path(name_length + value_length + 2
                      > (uint32_t) (buf->end - buf->free)))
    {
        nxt_unit_req_warn(req, "add_field: response buffer overflow");

        return NXT_UNIT_ERROR;
    }

    nxt_unit_req_debug(req, "add_field #%"PRIu32": %.*s: %.*s",
                       resp->fields_count,
                       (int) name_length, name,
                       (int) value_length, value);

    f = resp->fields + resp->fields_count;

    nxt_unit_sptr_set(&f->name, buf->free);
    buf->free = nxt_cpymem(buf->free, name, name_length);
    *buf->free++ = '\0';

    nxt_unit_sptr_set(&f->value, buf->free);
    buf->free = nxt_cpymem(buf->free, value, value_length);
    *buf->free++ = '\0';

    f->hash = nxt_unit_field_hash(name, name_length);
    f->skip = 0;
    f->name_length = name_length;
    f->value_length = value_length;

    resp->fields_count++;

    return NXT_UNIT_OK;
}


int
nxt_unit_response_add_content(nxt_unit_request_info_t *req,
    const void* src, uint32_t size)
{
    nxt_unit_buf_t                *buf;
    nxt_unit_response_t           *resp;
    nxt_unit_request_info_impl_t  *req_impl;

    req_impl = nxt_container_of(req, nxt_unit_request_info_impl_t, req);

    if (nxt_slow_path(req_impl->state < NXT_UNIT_RS_RESPONSE_INIT)) {
        nxt_unit_req_warn(req, "add_content: response not initialized yet");

        return NXT_UNIT_ERROR;
    }

    if (nxt_slow_path(req_impl->state >= NXT_UNIT_RS_RESPONSE_SENT)) {
        nxt_unit_req_warn(req, "add_content: response already sent");

        return NXT_UNIT_ERROR;
    }

    buf = req->response_buf;

    if (nxt_slow_path(size > (uint32_t) (buf->end - buf->free))) {
        nxt_unit_req_warn(req, "add_content: buffer overflow");

        return NXT_UNIT_ERROR;
    }

    resp = req->response;

    if (resp->piggyback_content_length == 0) {
        nxt_unit_sptr_set(&resp->piggyback_content, buf->free);
        req_impl->state = NXT_UNIT_RS_RESPONSE_HAS_CONTENT;
    }

    resp->piggyback_content_length += size;

    buf->free = nxt_cpymem(buf->free, src, size);

    return NXT_UNIT_OK;
}


int
nxt_unit_response_send(nxt_unit_request_info_t *req)
{
    int                           rc;
    nxt_unit_mmap_buf_t           *mmap_buf;
    nxt_unit_request_info_impl_t  *req_impl;

    req_impl = nxt_container_of(req, nxt_unit_request_info_impl_t, req);

    if (nxt_slow_path(req_impl->state < NXT_UNIT_RS_RESPONSE_INIT)) {
        nxt_unit_req_warn(req, "send: response is not initialized yet");

        return NXT_UNIT_ERROR;
    }

    if (nxt_slow_path(req_impl->state >= NXT_UNIT_RS_RESPONSE_SENT)) {
        nxt_unit_req_warn(req, "send: response already sent");

        return NXT_UNIT_ERROR;
    }

    if (req->request->websocket_handshake && req->response->status == 101) {
        nxt_unit_response_upgrade(req);

    } else {
        /*
         * The application can replace the response after the upgrade, with an
         * error page for example.  The router does not switch the protocol
         * then, so there will be no frames and no close.
         */
        req_impl->websocket = 0;
    }

    nxt_unit_req_debug(req, "send: %"PRIu32" fields, %d bytes",
                       req->response->fields_count,
                       (int) (req->response_buf->free
                              - req->response_buf->start));

    mmap_buf = nxt_container_of(req->response_buf, nxt_unit_mmap_buf_t, buf);

    rc = nxt_unit_mmap_buf_send(req, mmap_buf, 0);

    /*
     * The buffer is released also when the send fails, for example because
     * the router has exited.  nxt_unit_request_done() must not send it again.
     */
    req->response = NULL;
    req->response_buf = NULL;
    req_impl->state = NXT_UNIT_RS_RESPONSE_SENT;

    nxt_unit_mmap_buf_free(mmap_buf);

    return rc;
}


int
nxt_unit_response_is_sent(nxt_unit_request_info_t *req)
{
    nxt_unit_request_info_impl_t  *req_impl;

    req_impl = nxt_container_of(req, nxt_unit_request_info_impl_t, req);

    return req_impl->state >= NXT_UNIT_RS_RESPONSE_SENT;
}


static nxt_unit_buf_t *
nxt_unit_response_buf_alloc_impl(nxt_unit_request_info_t *req, uint32_t size,
    int *nb_rc)
{
    int                           rc;
    nxt_unit_mmap_buf_t           *mmap_buf;
    nxt_unit_request_info_impl_t  *req_impl;

    if (nxt_slow_path(size > PORT_MMAP_DATA_SIZE)) {
        nxt_unit_req_warn(req, "response_buf_alloc: "
                          "requested buffer (%"PRIu32") too big", size);

        return NULL;
    }

    nxt_unit_req_debug(req, "response_buf_alloc: %"PRIu32, size);

    req_impl = nxt_container_of(req, nxt_unit_request_info_impl_t, req);

    mmap_buf = nxt_unit_mmap_buf_get(req->ctx);
    if (nxt_slow_path(mmap_buf == NULL)) {
        nxt_unit_req_alert(req, "response_buf_alloc: failed to allocate buf");

        return NULL;
    }

    mmap_buf->req = req;

    nxt_unit_mmap_buf_insert_tail(&req_impl->outgoing_buf, mmap_buf);

    /*
     * Non-blocking mode if "nb_rc" is given.  The buffer is of the full size
     * in both modes.  One of up to NXT_UNIT_MAX_PLAIN_SIZE is a plain one
     * without free shared memory and never waits.
     */
    rc = nxt_unit_get_outgoing_buf(req, size, size, mmap_buf, NULL,
                                   nb_rc != NULL);
    if (nxt_slow_path(rc != NXT_UNIT_OK)) {
        nxt_unit_mmap_buf_release(mmap_buf);

        nxt_unit_req_alert(req, "response_buf_alloc: failed to get out buf");

        return NULL;
    }

    /* Non-blocking mode: no shared memory for now. */
    if (nxt_slow_path(mmap_buf->buf.start == NULL)) {
        nxt_unit_buf_free(&mmap_buf->buf);

        *nb_rc = NXT_UNIT_AGAIN;

        return NULL;
    }

    return &mmap_buf->buf;
}


nxt_unit_buf_t *
nxt_unit_response_buf_alloc(nxt_unit_request_info_t *req, uint32_t size)
{
    return nxt_unit_response_buf_alloc_impl(req, size, NULL);
}


static nxt_unit_mmap_buf_t *
nxt_unit_mmap_buf_get(nxt_unit_ctx_t *ctx)
{
    nxt_unit_mmap_buf_t  *mmap_buf;
    nxt_unit_ctx_impl_t  *ctx_impl;

    ctx_impl = nxt_container_of(ctx, nxt_unit_ctx_impl_t, ctx);

    pthread_mutex_lock(&ctx_impl->mutex);

    if (ctx_impl->free_buf == NULL) {
        pthread_mutex_unlock(&ctx_impl->mutex);

        mmap_buf = nxt_unit_malloc(ctx, sizeof(nxt_unit_mmap_buf_t));
        if (nxt_slow_path(mmap_buf == NULL)) {
            return NULL;
        }

    } else {
        mmap_buf = ctx_impl->free_buf;

        nxt_unit_mmap_buf_unlink(mmap_buf);

        pthread_mutex_unlock(&ctx_impl->mutex);
    }

    mmap_buf->ctx_impl = ctx_impl;

    mmap_buf->hdr = NULL;
    mmap_buf->free_ptr = NULL;

    return mmap_buf;
}


static void
nxt_unit_mmap_buf_release(nxt_unit_mmap_buf_t *mmap_buf)
{
    nxt_unit_mmap_buf_unlink(mmap_buf);

    pthread_mutex_lock(&mmap_buf->ctx_impl->mutex);

    nxt_unit_mmap_buf_insert(&mmap_buf->ctx_impl->free_buf, mmap_buf);

    pthread_mutex_unlock(&mmap_buf->ctx_impl->mutex);
}


int
nxt_unit_request_is_websocket_handshake(nxt_unit_request_info_t *req)
{
    return req->request->websocket_handshake;
}


int
nxt_unit_response_upgrade(nxt_unit_request_info_t *req)
{
    int                           rc;
    nxt_unit_request_info_impl_t  *req_impl;

    req_impl = nxt_container_of(req, nxt_unit_request_info_impl_t, req);

    if (nxt_slow_path(req_impl->websocket != 0)) {
        nxt_unit_req_debug(req, "upgrade: already upgraded");

        return NXT_UNIT_OK;
    }

    if (nxt_slow_path(req_impl->state < NXT_UNIT_RS_RESPONSE_INIT)) {
        nxt_unit_req_warn(req, "upgrade: response is not initialized yet");

        return NXT_UNIT_ERROR;
    }

    if (nxt_slow_path(req_impl->state >= NXT_UNIT_RS_RESPONSE_SENT)) {
        nxt_unit_req_warn(req, "upgrade: response already sent");

        return NXT_UNIT_ERROR;
    }

    rc = nxt_unit_request_hash_add(req->ctx, req);
    if (nxt_slow_path(rc != NXT_UNIT_OK)) {
        nxt_unit_req_warn(req, "upgrade: failed to add request to hash");

        return NXT_UNIT_ERROR;
    }

    req_impl->websocket = 1;

    req->response->status = 101;

    return NXT_UNIT_OK;
}


int
nxt_unit_response_is_websocket(nxt_unit_request_info_t *req)
{
    nxt_unit_request_info_impl_t  *req_impl;

    req_impl = nxt_container_of(req, nxt_unit_request_info_impl_t, req);

    return req_impl->websocket;
}


nxt_unit_request_info_t *
nxt_unit_get_request_info_from_data(void *data)
{
    nxt_unit_request_info_impl_t  *req_impl;

    req_impl = nxt_container_of(data, nxt_unit_request_info_impl_t, extra_data);

    return &req_impl->req;
}


int
nxt_unit_buf_send(nxt_unit_buf_t *buf)
{
    int                           rc;
    nxt_unit_mmap_buf_t           *mmap_buf;
    nxt_unit_request_info_t       *req;
    nxt_unit_request_info_impl_t  *req_impl;

    mmap_buf = nxt_container_of(buf, nxt_unit_mmap_buf_t, buf);

    req = mmap_buf->req;
    req_impl = nxt_container_of(req, nxt_unit_request_info_impl_t, req);

    nxt_unit_req_debug(req, "buf_send: %d bytes",
                       (int) (buf->free - buf->start));

    if (nxt_slow_path(req_impl->state < NXT_UNIT_RS_RESPONSE_INIT)) {
        nxt_unit_req_warn(req, "buf_send: response not initialized yet");

        return NXT_UNIT_ERROR;
    }

    if (nxt_slow_path(req_impl->state < NXT_UNIT_RS_RESPONSE_SENT)) {
        nxt_unit_req_warn(req, "buf_send: headers not sent yet");

        return NXT_UNIT_ERROR;
    }

    if (nxt_fast_path(buf->free > buf->start)) {
        rc = nxt_unit_mmap_buf_send(req, mmap_buf, 0);
        if (nxt_slow_path(rc != NXT_UNIT_OK)) {
            return rc;
        }
    }

    nxt_unit_mmap_buf_free(mmap_buf);

    return NXT_UNIT_OK;
}


static void
nxt_unit_buf_send_done(nxt_unit_buf_t *buf)
{
    int                      rc;
    nxt_unit_mmap_buf_t      *mmap_buf;
    nxt_unit_request_info_t  *req;

    mmap_buf = nxt_container_of(buf, nxt_unit_mmap_buf_t, buf);

    req = mmap_buf->req;

    rc = nxt_unit_mmap_buf_send(req, mmap_buf, 1);
    if (nxt_slow_path(rc == NXT_UNIT_OK)) {
        nxt_unit_mmap_buf_free(mmap_buf);

        nxt_unit_request_info_release(req);

    } else {
        nxt_unit_request_done(req, rc);
    }
}


static int
nxt_unit_mmap_buf_send(nxt_unit_request_info_t *req,
    nxt_unit_mmap_buf_t *mmap_buf, int last)
{
    struct {
        nxt_port_msg_t       msg;
        nxt_port_mmap_msg_t  mmap_msg;
    } m;

    int                           rc;
    u_char                        *last_used, *first_free;
    ssize_t                       res;
    nxt_chunk_id_t                first_free_chunk;
    nxt_unit_buf_t                *buf;
    nxt_unit_impl_t               *lib;
    nxt_port_mmap_header_t        *hdr;
    nxt_unit_request_info_impl_t  *req_impl;

    lib = nxt_container_of(req->ctx->unit, nxt_unit_impl_t, unit);
    req_impl = nxt_container_of(req, nxt_unit_request_info_impl_t, req);

    buf = &mmap_buf->buf;
    hdr = mmap_buf->hdr;

    m.mmap_msg.size = buf->free - buf->start;

    m.msg.stream = req_impl->stream;
    m.msg.pid = lib->pid;
    m.msg.reply_port = 0;
    m.msg.type = _NXT_PORT_MSG_DATA;
    m.msg.last = last != 0;
    m.msg.mmap = hdr != NULL && m.mmap_msg.size > 0;
    m.msg.nf = 0;
    m.msg.mf = 0;

    rc = NXT_UNIT_ERROR;

    if (m.msg.mmap) {
        m.mmap_msg.mmap_id = hdr->id;
        m.mmap_msg.chunk_id = nxt_port_mmap_chunk_id(hdr,
                                                     (u_char *) buf->start);

        nxt_unit_debug(req->ctx, "#%"PRIu32": send mmap: (%d,%d,%d)",
                       req_impl->stream,
                       (int) m.mmap_msg.mmap_id,
                       (int) m.mmap_msg.chunk_id,
                       (int) m.mmap_msg.size);

        res = nxt_unit_req_send(req, &m, sizeof(m));
        if (nxt_slow_path(res != sizeof(m))) {
            goto free_buf;
        }

        last_used = (u_char *) buf->free - 1;
        first_free_chunk = nxt_port_mmap_chunk_id(hdr, last_used) + 1;

        if (buf->end - buf->free >= PORT_MMAP_CHUNK_SIZE) {
            first_free = nxt_port_mmap_chunk_start(hdr, first_free_chunk);

            buf->start = (char *) first_free;
            buf->free = buf->start;

            if (buf->end < buf->start) {
                buf->end = buf->start;
            }

        } else {
            buf->start = NULL;
            buf->free = NULL;
            buf->end = NULL;

            mmap_buf->hdr = NULL;
        }

        nxt_atomic_fetch_add(&lib->outgoing.allocated_chunks,
                            (int) m.mmap_msg.chunk_id - (int) first_free_chunk);

        nxt_unit_debug(req->ctx, "allocated_chunks %d",
                       (int) nxt_atomic_load(&lib->outgoing.allocated_chunks));

    } else {
        if (nxt_slow_path(mmap_buf->plain_ptr == NULL
                          || mmap_buf->plain_ptr > buf->start - sizeof(m.msg)))
        {
            nxt_unit_alert(req->ctx,
                           "#%"PRIu32": failed to send plain memory buffer"
                           ": no space reserved for message header",
                           req_impl->stream);

            goto free_buf;
        }

        memcpy(buf->start - sizeof(m.msg), &m.msg, sizeof(m.msg));

        nxt_unit_debug(req->ctx, "#%"PRIu32": send plain: %d",
                       req_impl->stream,
                       (int) (sizeof(m.msg) + m.mmap_msg.size));

        res = nxt_unit_req_send(req, buf->start - sizeof(m.msg),
                                m.mmap_msg.size + sizeof(m.msg));

        if (nxt_slow_path(res != (ssize_t) (m.mmap_msg.size + sizeof(m.msg)))) {
            goto free_buf;
        }
    }

    rc = NXT_UNIT_OK;

free_buf:

    nxt_unit_free_outgoing_buf(mmap_buf);

    return rc;
}


void
nxt_unit_buf_free(nxt_unit_buf_t *buf)
{
    nxt_unit_mmap_buf_free(nxt_container_of(buf, nxt_unit_mmap_buf_t, buf));
}


static void
nxt_unit_mmap_buf_free(nxt_unit_mmap_buf_t *mmap_buf)
{
    nxt_unit_free_outgoing_buf(mmap_buf);

    nxt_unit_mmap_buf_release(mmap_buf);
}


static void
nxt_unit_free_outgoing_buf(nxt_unit_mmap_buf_t *mmap_buf)
{
    if (mmap_buf->hdr != NULL) {
        nxt_unit_mmap_release(&mmap_buf->ctx_impl->ctx,
                              mmap_buf->hdr, mmap_buf->buf.start,
                              mmap_buf->buf.end - mmap_buf->buf.start);

        mmap_buf->hdr = NULL;

        return;
    }

    if (mmap_buf->free_ptr != NULL) {
        nxt_unit_free(&mmap_buf->ctx_impl->ctx, mmap_buf->free_ptr);

        mmap_buf->free_ptr = NULL;
    }
}


#if (NXT_TESTS)
static unsigned int  nxt_unit_test_read_buf_failure_count;


void
nxt_unit_test_read_buf_failures(unsigned int failures)
{
    nxt_unit_test_read_buf_failure_count = failures;
}
#endif


static nxt_unit_read_buf_t *
nxt_unit_read_buf_get(nxt_unit_ctx_t *ctx)
{
    nxt_unit_ctx_impl_t  *ctx_impl;
    nxt_unit_read_buf_t  *rbuf;

    ctx_impl = nxt_container_of(ctx, nxt_unit_ctx_impl_t, ctx);

    pthread_mutex_lock(&ctx_impl->mutex);

    rbuf = nxt_unit_read_buf_get_impl(ctx_impl);

    pthread_mutex_unlock(&ctx_impl->mutex);

    if (nxt_fast_path(rbuf != NULL)) {
        nxt_socket_msg_oob_reset(&rbuf->oob);
        rbuf->claimed = 0;
    }

    return rbuf;
}


static nxt_unit_read_buf_t *
nxt_unit_read_buf_get_impl(nxt_unit_ctx_impl_t *ctx_impl)
{
    nxt_queue_link_t     *link;
    nxt_unit_read_buf_t  *rbuf;

#if (NXT_TESTS)
    if (nxt_slow_path(nxt_unit_test_read_buf_failure_count > 0)) {
        nxt_unit_test_read_buf_failure_count--;
        return NULL;
    }
#endif

    if (!nxt_queue_is_empty(&ctx_impl->free_rbuf)) {
        link = nxt_queue_first(&ctx_impl->free_rbuf);
        nxt_queue_remove(link);

        rbuf = nxt_container_of(link, nxt_unit_read_buf_t, link);

        return rbuf;
    }

    rbuf = nxt_unit_malloc(&ctx_impl->ctx, sizeof(nxt_unit_read_buf_t));

    if (nxt_fast_path(rbuf != NULL)) {
        rbuf->ctx_impl = ctx_impl;
        rbuf->shrunk = 0;
    }

    return rbuf;
}


static void
nxt_unit_read_buf_release(nxt_unit_ctx_t *ctx,
    nxt_unit_read_buf_t *rbuf)
{
    nxt_unit_ctx_impl_t  *ctx_impl;

    /* Too short to read into: it never goes to free_rbuf. */
    if (rbuf->shrunk) {
        nxt_unit_free(ctx, rbuf);
        return;
    }

    ctx_impl = nxt_container_of(ctx, nxt_unit_ctx_impl_t, ctx);

    pthread_mutex_lock(&ctx_impl->mutex);

    nxt_queue_insert_head(&ctx_impl->free_rbuf, &rbuf->link);

    pthread_mutex_unlock(&ctx_impl->mutex);
}


/*
 * A copy of rbuf with only the bytes of its message, for a message that
 * waits in pending_rbuf.  A read buffer is over 16 KiB, and a websocket
 * frame message is 28 bytes.  While a context waits for a segment, or for
 * SHM_ACK in nxt_unit_wait_shm_ack(), it reads on and the messages wait.
 * The Node.js websocket test held up to 28491 of them while a segment
 * waited.  On an allocation failure, rbuf itself waits.
 */

static nxt_unit_read_buf_t *
nxt_unit_read_buf_shrink(nxt_unit_ctx_t *ctx, nxt_unit_read_buf_t *rbuf)
{
    size_t               size;
    nxt_unit_read_buf_t  *copy;

    if (nxt_slow_path(rbuf->shrunk || rbuf->size < 0
                      || nxt_size_add(offsetof(nxt_unit_read_buf_t, buf),
                                      (size_t) rbuf->size, &size)))
    {
        return rbuf;
    }

    copy = nxt_unit_malloc(ctx, size);
    if (nxt_slow_path(copy == NULL)) {
        return rbuf;
    }

    memcpy(copy, rbuf, size);

    copy->shrunk = 1;

    nxt_unit_read_buf_release(ctx, rbuf);

    return copy;
}


nxt_unit_buf_t *
nxt_unit_buf_next(nxt_unit_buf_t *buf)
{
    nxt_unit_mmap_buf_t  *mmap_buf;

    mmap_buf = nxt_container_of(buf, nxt_unit_mmap_buf_t, buf);

    if (mmap_buf->next == NULL) {
        return NULL;
    }

    return &mmap_buf->next->buf;
}


uint32_t
nxt_unit_buf_max(void)
{
    return PORT_MMAP_DATA_SIZE;
}


uint32_t
nxt_unit_buf_min(void)
{
    return PORT_MMAP_CHUNK_SIZE;
}


int
nxt_unit_response_write(nxt_unit_request_info_t *req, const void *start,
    size_t size)
{
    ssize_t  res;

    res = nxt_unit_response_write_nb(req, start, size, size);

    return res < 0 ? -res : NXT_UNIT_OK;
}


ssize_t
nxt_unit_response_write_nb(nxt_unit_request_info_t *req, const void *start,
    size_t size, size_t min_size)
{
    int                           rc;
    ssize_t                       sent;
    uint32_t                      part_size, min_part_size, buf_size;
    const char                    *part_start;
    nxt_unit_mmap_buf_t           mmap_buf;
    nxt_unit_request_info_impl_t  *req_impl;
    char                          local_buf[NXT_UNIT_LOCAL_BUF_SIZE];

    nxt_unit_req_debug(req, "write: %d", (int) size);

    req_impl = nxt_container_of(req, nxt_unit_request_info_impl_t, req);

    part_start = start;
    sent = 0;

    if (nxt_slow_path(req_impl->state < NXT_UNIT_RS_RESPONSE_INIT)) {
        nxt_unit_req_alert(req, "write: response not initialized yet");

        return -NXT_UNIT_ERROR;
    }

    /* Check if response is not send yet. */
    if (nxt_slow_path(req->response_buf != NULL)) {
        part_size = req->response_buf->end - req->response_buf->free;

        if (req->response_buf->end - req->response_buf->start
            <= NXT_UNIT_MAX_PLAIN_SIZE
            && size > part_size)
        {
            part_size = 0;

        } else {
            part_size = nxt_min(size, part_size);
        }

        rc = nxt_unit_response_add_content(req, part_start, part_size);
        if (nxt_slow_path(rc != NXT_UNIT_OK)) {
            return -rc;
        }

        rc = nxt_unit_response_send(req);
        if (nxt_slow_path(rc != NXT_UNIT_OK)) {
            return -rc;
        }

        size -= part_size;
        part_start += part_size;
        sent += part_size;

        min_size -= nxt_min(min_size, part_size);
    }

    while (size > 0) {
        part_size = nxt_min(size, PORT_MMAP_DATA_SIZE);
        min_part_size = nxt_min(min_size, part_size);
        min_part_size = nxt_min(min_part_size, PORT_MMAP_CHUNK_SIZE);

        rc = nxt_unit_get_outgoing_buf(req, part_size, min_part_size,
                                       &mmap_buf, local_buf, 0);
        if (nxt_slow_path(rc != NXT_UNIT_OK)) {
            return -rc;
        }

        buf_size = mmap_buf.buf.end - mmap_buf.buf.free;
        if (nxt_slow_path(buf_size == 0)) {
            return sent;
        }
        part_size = nxt_min(buf_size, part_size);

        mmap_buf.buf.free = nxt_cpymem(mmap_buf.buf.free,
                                       part_start, part_size);

        rc = nxt_unit_mmap_buf_send(req, &mmap_buf, 0);
        if (nxt_slow_path(rc != NXT_UNIT_OK)) {
            return -rc;
        }

        size -= part_size;
        part_start += part_size;
        sent += part_size;

        min_size -= nxt_min(min_size, part_size);
    }

    return sent;
}


int
nxt_unit_response_write_cb(nxt_unit_request_info_t *req,
    nxt_unit_read_info_t *read_info)
{
    int                           rc;
    ssize_t                       n;
    uint32_t                      buf_size;
    nxt_unit_buf_t                *buf;
    nxt_unit_mmap_buf_t           mmap_buf;
    nxt_unit_request_info_impl_t  *req_impl;
    char                          local_buf[NXT_UNIT_LOCAL_BUF_SIZE];

    req_impl = nxt_container_of(req, nxt_unit_request_info_impl_t, req);

    if (nxt_slow_path(req_impl->state < NXT_UNIT_RS_RESPONSE_INIT)) {
        nxt_unit_req_alert(req, "write: response not initialized yet");

        return NXT_UNIT_ERROR;
    }

    /* Check if response is not send yet. */
    if (nxt_slow_path(req->response_buf != NULL)) {
        buf = req->response_buf;

        if (buf->end - buf->start > NXT_UNIT_MAX_PLAIN_SIZE
            || read_info->buf_size <= (uint32_t) (buf->end - buf->free))
        {
            /* Enable content in headers buf. */
            rc = nxt_unit_response_add_content(req, "", 0);
            if (nxt_slow_path(rc != NXT_UNIT_OK)) {
                nxt_unit_req_error(req, "Failed to add piggyback content");

                return rc;
            }

            while (buf->end - buf->free > 0) {
                n = read_info->read(read_info, buf->free, buf->end - buf->free);
                if (nxt_slow_path(n < 0)) {
                    nxt_unit_req_error(req, "Read error");

                    return NXT_UNIT_ERROR;
                }

                /* Manually increase sizes. */
                buf->free += n;
                req->response->piggyback_content_length += n;

                if (read_info->eof) {
                    break;
                }
            }
        }

        rc = nxt_unit_response_send(req);
        if (nxt_slow_path(rc != NXT_UNIT_OK)) {
            nxt_unit_req_error(req, "Failed to send headers with content");

            return rc;
        }

        if (read_info->eof) {
            return NXT_UNIT_OK;
        }
    }

    while (!read_info->eof) {
        nxt_unit_req_debug(req, "write_cb, alloc %"PRIu32"",
                           read_info->buf_size);

        buf_size = nxt_min(read_info->buf_size, PORT_MMAP_DATA_SIZE);

        rc = nxt_unit_get_outgoing_buf(req, buf_size, buf_size,
                                       &mmap_buf, local_buf, 0);
        if (nxt_slow_path(rc != NXT_UNIT_OK)) {
            return rc;
        }

        buf = &mmap_buf.buf;

        while (!read_info->eof && buf->end > buf->free) {
            n = read_info->read(read_info, buf->free, buf->end - buf->free);
            if (nxt_slow_path(n < 0)) {
                nxt_unit_req_error(req, "Read error");

                nxt_unit_free_outgoing_buf(&mmap_buf);

                return NXT_UNIT_ERROR;
            }

            buf->free += n;
        }

        if (buf->free == buf->start) {
            /*
             * The end was not known before this read: the data end where the
             * previous buffer does.  A shared memory buffer has no room for
             * a plain message header.
             */
            nxt_unit_free_outgoing_buf(&mmap_buf);

            continue;
        }

        rc = nxt_unit_mmap_buf_send(req, &mmap_buf, 0);
        if (nxt_slow_path(rc != NXT_UNIT_OK)) {
            nxt_unit_req_error(req, "Failed to send content");

            return rc;
        }
    }

    return NXT_UNIT_OK;
}


ssize_t
nxt_unit_request_read(nxt_unit_request_info_t *req, void *dst, size_t size)
{
    ssize_t  buf_res, res;

    buf_res = nxt_unit_buf_read(&req->content_buf, &req->content_length,
                                dst, size);

    if ((size_t) buf_res < size && req->content_fd != -1) {
        dst = nxt_pointer_to(dst, buf_res);
        size -= (size_t) buf_res;

        res = read(req->content_fd, dst, size);
        if (nxt_slow_path(res < 0)) {
            nxt_unit_req_alert(req, "failed to read content: %s (%d)",
                               strerror(errno), errno);

            return (buf_res > 0) ? buf_res : res;
        }

        if ((size_t) res < size) {
            nxt_unit_close(req->content_fd);

            req->content_fd = -1;
        }

        req->content_length -= res;

    } else {
        res = 0;
    }

    return buf_res + res;
}


ssize_t
nxt_unit_request_readline_size(nxt_unit_request_info_t *req, size_t max_size)
{
    char                 *p;
    size_t               l_size, b_size;
    nxt_unit_buf_t       *b;
    nxt_unit_mmap_buf_t  *mmap_buf, *preread_buf;

    if (req->content_length == 0) {
        return 0;
    }

    l_size = 0;

    b = req->content_buf;

    while (b != NULL) {
        b_size = b->end - b->free;
        p = memchr(b->free, '\n', b_size);

        if (p != NULL) {
            p++;
            l_size += p - b->free;
            break;
        }

        l_size += b_size;

        if (max_size <= l_size) {
            break;
        }

        mmap_buf = nxt_container_of(b, nxt_unit_mmap_buf_t, buf);
        if (mmap_buf->next == NULL
            && req->content_fd != -1
            && l_size < req->content_length)
        {
            preread_buf = nxt_unit_request_preread(req, 16384);
            if (nxt_slow_path(preread_buf == NULL)) {
                return -1;
            }

            nxt_unit_mmap_buf_insert(&mmap_buf->next, preread_buf);
        }

        b = nxt_unit_buf_next(b);
    }

    return nxt_min(max_size, l_size);
}


static nxt_unit_mmap_buf_t *
nxt_unit_request_preread(nxt_unit_request_info_t *req, size_t size)
{
    ssize_t              res;
    nxt_unit_mmap_buf_t  *mmap_buf;

    if (req->content_fd == -1) {
        nxt_unit_req_alert(req, "preread: content_fd == -1");
        return NULL;
    }

    mmap_buf = nxt_unit_mmap_buf_get(req->ctx);
    if (nxt_slow_path(mmap_buf == NULL)) {
        nxt_unit_req_alert(req, "preread: failed to allocate buf");
        return NULL;
    }

    mmap_buf->free_ptr = nxt_unit_malloc(req->ctx, size);
    if (nxt_slow_path(mmap_buf->free_ptr == NULL)) {
        nxt_unit_req_alert(req, "preread: failed to allocate buf memory");
        nxt_unit_mmap_buf_release(mmap_buf);
        return NULL;
    }

    mmap_buf->plain_ptr = mmap_buf->free_ptr;

    mmap_buf->hdr = NULL;
    mmap_buf->buf.start = mmap_buf->free_ptr;
    mmap_buf->buf.free = mmap_buf->buf.start;
    mmap_buf->buf.end = mmap_buf->buf.start + size;

    res = read(req->content_fd, mmap_buf->free_ptr, size);
    if (res < 0) {
        nxt_unit_req_alert(req, "failed to read content: %s (%d)",
                           strerror(errno), errno);

        nxt_unit_mmap_buf_free(mmap_buf);

        return NULL;
    }

    if (res < (ssize_t) size) {
        nxt_unit_close(req->content_fd);

        req->content_fd = -1;
    }

    nxt_unit_req_debug(req, "preread: read %d", (int) res);

    mmap_buf->buf.end = mmap_buf->buf.free + res;

    return mmap_buf;
}


static ssize_t
nxt_unit_buf_read(nxt_unit_buf_t **b, uint64_t *len, void *dst, size_t size)
{
    u_char          *p;
    size_t          rest, copy, read;
    nxt_unit_buf_t  *buf, *last_buf;

    p = dst;
    rest = size;

    buf = *b;
    last_buf = buf;

    while (buf != NULL) {
        last_buf = buf;

        copy = buf->end - buf->free;
        copy = nxt_min(rest, copy);

        p = nxt_cpymem(p, buf->free, copy);

        buf->free += copy;
        rest -= copy;

        if (rest == 0) {
            if (buf->end == buf->free) {
                buf = nxt_unit_buf_next(buf);
            }

            break;
        }

        buf = nxt_unit_buf_next(buf);
    }

    *b = last_buf;

    read = size - rest;

    *len -= read;

    return read;
}


/*
 * Tell the router this worker is, or is no longer, running work of its own
 * after a response.  One byte of payload says which edge; see
 * nxt_port_detached_t in src/nxt_port.h for why it is a byte and a new
 * message type rather than a flag on the header.
 *
 * Sent to the router's own port, the way OOSM is, not to the port the
 * response went to.  The router reads that port on its main thread, which
 * is the thread that owns the accounting, and one socket keeps the finish
 * edge behind the start edge that preceded it: the next request's response
 * may belong to another router engine, and two engines' reads of two
 * sockets race.  The router looks the worker up by pid.
 */

#if (NXT_TESTS)
static unsigned int  nxt_unit_test_send_detached_failure_count;
static unsigned int  nxt_unit_test_send_detached_finish_failure_count;
static unsigned int  nxt_unit_test_send_detached_finish_injected_count;


void
nxt_unit_test_send_detached_failures(unsigned int failures)
{
    nxt_unit_test_send_detached_failure_count = failures;
}


/*
 * The same, for the FINISH edge alone.  A test that arms a shared count and
 * then calls nxt_unit_request_done_detached() never reaches FINISH with
 * anything left to spend: START is sent first, inside that call, and its
 * retry loop consumes the count before the handler returns.  FINISH then
 * goes out on its first attempt and the retry path is not run at all.  The
 * count here is consumed by FINISH and by nothing else.
 */

void
nxt_unit_test_send_detached_finish_failures(unsigned int failures)
{
    nxt_unit_test_send_detached_finish_failure_count = failures;
    nxt_unit_test_send_detached_finish_injected_count = 0;
}


/*
 * How many FINISH sends the count above has turned into a failure since the
 * count was last set.  A caller asks after the run: a count armed for n
 * failures that reports n here failed the FINISH edge n times, and one that
 * reports less had its failures spent on START, which is sent first and
 * which a shared count cannot tell apart from FINISH.
 */

unsigned int
nxt_unit_test_send_detached_finish_injected(void)
{
    return nxt_unit_test_send_detached_finish_injected_count;
}
#endif


static int
nxt_unit_send_detached(nxt_unit_ctx_t *ctx, uint8_t state)
{
    int              res;
    nxt_unit_impl_t  *lib;
    struct {
        nxt_port_msg_t  msg;
        uint8_t         state;
    } m;

#if (NXT_TESTS)
    if (nxt_slow_path(nxt_unit_test_send_detached_failure_count > 0)) {
        nxt_unit_test_send_detached_failure_count--;
        return NXT_UNIT_ERROR;
    }

    if (state == NXT_PORT_DETACHED_FINISH
        && nxt_slow_path(nxt_unit_test_send_detached_finish_failure_count > 0))
    {
        nxt_unit_test_send_detached_finish_failure_count--;
        nxt_unit_test_send_detached_finish_injected_count++;
        return NXT_UNIT_ERROR;
    }
#endif

    lib = nxt_container_of(ctx->unit, nxt_unit_impl_t, unit);

    if (nxt_slow_path(lib->router_port == NULL)) {
        nxt_unit_debug(ctx, "detached %d: no router port to report on",
                       (int) state);
        return NXT_UNIT_ERROR;
    }

    memset(&m, 0, sizeof(m));

    m.msg.pid = lib->pid;
    m.msg.type = _NXT_PORT_MSG_DETACHED;
    m.msg.last = 1;
    m.state = state;

    res = nxt_unit_port_send(ctx, lib->router_port, &m, sizeof(m), NULL);
    if (nxt_slow_path(res != sizeof(m))) {
        return NXT_UNIT_ERROR;
    }

    return NXT_UNIT_OK;
}


void
nxt_unit_request_done_detached(nxt_unit_request_info_t *req, int rc)
{
    /*
     * Before the response, not after.  The two go to different ports, so
     * this orders nothing on the router's side by itself -- the router
     * takes a worker it has already parked as idle back out when the edge
     * arrives -- but it does keep the window in which the port sits in the
     * idle queue as short as the router's own read makes it.
     *
     * A failure here is not fatal to the request: the response still goes
     * out below.
     */

    nxt_unit_ctx_detached_start(req->ctx);

    nxt_unit_request_done(req, rc);
}


/*
 * Report the START edge.  The application continues inside its request
 * handler, and the read loop does not run again until the handler returns,
 * so a retry from the read loop is too late.  Retry here: 8 attempts, with
 * sleeps of 1, 2, ... 64 ms between them, 127 ms in total.
 *
 * If all attempts fail, the router counts this worker idle while the
 * application runs.  Do not set ->detached, because the router does not
 * know about the work.  Retire the worker when the handler returns.
 */

#define NXT_UNIT_DETACHED_START_ATTEMPTS  8

static void
nxt_unit_ctx_detached_start(nxt_unit_ctx_t *ctx)
{
    int                  i;
    struct timespec      ts;
    nxt_unit_ctx_impl_t  *ctx_impl;

    ctx_impl = nxt_container_of(ctx, nxt_unit_ctx_impl_t, ctx);

    if (ctx_impl->detached != NXT_UNIT_DETACHED_NONE
        || ctx_impl->detached_unreported)
    {
        return;
    }

    for (i = 0; i < NXT_UNIT_DETACHED_START_ATTEMPTS; i++) {

        if (i > 0) {
            ts.tv_sec = 0;
            ts.tv_nsec = (1L << (i - 1)) * 1000000L;

            (void) nanosleep(&ts, NULL);
        }

        if (nxt_unit_send_detached(ctx, NXT_PORT_DETACHED_START)
            == NXT_UNIT_OK)
        {
            ctx_impl->detached = NXT_UNIT_DETACHED_RUNNING;
            return;
        }
    }

    ctx_impl->detached_unreported = 1;

    nxt_unit_alert(ctx, "failed to report a detached response, "
                   "retiring the worker when the request handler returns");
}


/*
 * The application's request handler has returned, so whatever it was doing
 * after its response is over.  Runs on every return path -- a normal return,
 * and the ones PHP reaches through exit() and a fatal error, which all come
 * back through the handler call site.
 */

static void
nxt_unit_ctx_detached_done(nxt_unit_ctx_t *ctx)
{
    int                  rc;
    nxt_unit_ctx_impl_t  *ctx_impl;

    ctx_impl = nxt_container_of(ctx, nxt_unit_ctx_impl_t, ctx);

    if (nxt_slow_path(ctx_impl->detached_unreported)) {
        ctx_impl->detached_unreported = 0;

        /*
         * The START edge was never delivered.  Quit gracefully, the same
         * way as the deferred quit below: the router then settles the
         * process and starts a replacement if one is needed.
         */

        nxt_unit_quit(ctx, NXT_QUIT_GRACEFUL);

        return;
    }

    if (ctx_impl->detached == NXT_UNIT_DETACHED_NONE) {
        return;
    }

    rc = nxt_unit_send_detached(ctx, NXT_PORT_DETACHED_FINISH);
    if (nxt_fast_path(rc == NXT_UNIT_OK)) {
        ctx_impl->detached = NXT_UNIT_DETACHED_NONE;
        ctx_impl->detached_retries = 0;

        /*
         * A graceful QUIT that arrived during the work was deferred by
         * nxt_unit_quit() on this flag, the way one that arrives during a
         * request is deferred on active_req.  That one is retried when the
         * request is released; this is the equivalent.
         */

        if (nxt_slow_path(!nxt_unit_chk_ready(ctx))) {
            nxt_unit_quit(ctx, NXT_QUIT_GRACEFUL);
        }

        return;
    }

    /*
     * The FINISH edge was not delivered.  Keep ->detached set and let the
     * read loop retry; its blocking waits are bounded while a retry is
     * pending (see nxt_unit_detached_timeout()).  The give-up is not run
     * here, inside nxt_unit_process_ready_req().
     *
     * Only arm the retry if it is not armed.  Otherwise each request handler
     * that returns while the FINISH is pending resets the budget, and a
     * worker that serves traffic never reaches the give-up.
     */

    if (ctx_impl->detached_retries == 0) {
        ctx_impl->detached_retries = 1;
        ctx_impl->detached_deadline = 0;
    }
}


/*
 * Retry the FINISH edge.  Called from the read loop, outside request
 * processing.  After 10 failed retries, close the worker.
 */

static int
nxt_unit_ctx_detached_retry(nxt_unit_ctx_t *ctx)
{
    int                  res;
    nxt_unit_impl_t      *lib;
    nxt_unit_ctx_impl_t  *ctx_impl;

    ctx_impl = nxt_container_of(ctx, nxt_unit_ctx_impl_t, ctx);

    if (nxt_fast_path(ctx_impl->detached_retries == 0)) {
        return NXT_UNIT_OK;
    }

    /*
     * A resend is safe only because a failed send delivered nothing.  The
     * router counts the edges and they name no context, so a FINISH that
     * arrived twice would settle another context's START and hand a worker
     * that is still executing back to the idle economy.
     * nxt_unit_send_detached() fails on a missing router port, on a queue
     * overflow, which enqueues nothing, and on a short send, which a port
     * socket (SOCK_DGRAM or SOCK_SEQPACKET) makes all or nothing; none of
     * these delivers the edge.  Keep it that way, or give the edge a
     * context id first.
     */

    res = nxt_unit_send_detached(ctx, NXT_PORT_DETACHED_FINISH);
    if (nxt_fast_path(res == NXT_UNIT_OK)) {
        ctx_impl->detached = NXT_UNIT_DETACHED_NONE;
        ctx_impl->detached_retries = 0;

        if (nxt_slow_path(!nxt_unit_chk_ready(ctx))) {
            nxt_unit_quit(ctx, NXT_QUIT_GRACEFUL);
        }

        return NXT_UNIT_OK;
    }

    if (++ctx_impl->detached_retries > 10) {
        lib = nxt_container_of(ctx->unit, nxt_unit_impl_t, unit);

        /*
         * Close the main context: the router keeps the detached count on
         * the main port (id 0), and only closing that port settles the
         * count and the application reference.  This assumes one context,
         * as in PHP, the only caller of nxt_unit_request_done_detached().
         * A non-main context closing alone would leave this context's start
         * counted for the life of the process, and the main context is
         * changed here without cross-thread synchronization.  This is a
         * comment and not nxt_assert(): libunit does not link the thread
         * context that nxt_assert() needs.
         */

        nxt_unit_alert(ctx, "failed to report detached finish, closing worker");
        nxt_unit_quit(&lib->main_ctx.ctx, NXT_QUIT_NORMAL);
        return NXT_UNIT_ERROR;
    }

    return NXT_UNIT_OK;
}


/*
 * How long a read may block while a FINISH retry is pending: 2 ms after the
 * first failed retry, doubling up to 256 ms.  The ten retries then span
 * about 0.8 s without traffic.
 */

static int
nxt_unit_detached_timeout(nxt_unit_ctx_impl_t *ctx_impl)
{
    return 1 << nxt_min(ctx_impl->detached_retries - 1, 8);
}


/*
 * Wait for "fd" to become readable while a FINISH retry is pending.
 * Returns NXT_UNIT_AGAIN when the wait expires, so that the caller returns
 * to the read loop, which retries.  Inside nxt_unit_process_port_msg() the
 * wait is zero.  The embedder's event loop must not block, so the backoff
 * is a deadline there.
 */

static int
nxt_unit_detached_poll(nxt_unit_ctx_t *ctx, int fd)
{
    int                  nevents, timeout;
    struct pollfd        pfd;
    nxt_unit_ctx_impl_t  *ctx_impl;

    ctx_impl = nxt_container_of(ctx, nxt_unit_ctx_impl_t, ctx);

    pfd.fd = fd;
    pfd.events = POLLIN;
    pfd.revents = 0;

    timeout = ctx_impl->detached_nowait ? 0
                                        : nxt_unit_detached_timeout(ctx_impl);

    nevents = poll(&pfd, 1, timeout);

    if (nevents == 0 || (nevents == -1 && errno == EINTR)) {
        return NXT_UNIT_AGAIN;
    }

    return NXT_UNIT_OK;
}


/*
 * The time for the FINISH retry deadline, in milliseconds.  libunit does
 * not link nxt_monotonic_time(), so this makes the same choice of clock,
 * in the same order, with one difference.  nxt_monotonic_time() prefers
 * CLOCK_MONOTONIC_COARSE on Linux and CLOCK_MONOTONIC_FAST on FreeBSD.
 * Those clocks lag up to one kernel tick behind the fine clock of the
 * embedder's timers.  An embedder that waits for the delay from
 * nxt_unit_detached_retry_timeout() would then find the retry not due
 * yet, and wake up once more for each retry.  So the fine clock is used.
 * See src/nxt_time.c for the other choices.
 */

static uint64_t
nxt_unit_detached_now(void)
{
#if (NXT_HAVE_HG_GETHRTIME)

    return (uint64_t) hg_gethrtime() / 1000000;

#elif (NXT_SOLARIS || NXT_HPUX)

    return (uint64_t) gethrtime() / 1000000;

#elif (NXT_HAVE_CLOCK_MONOTONIC)

    struct timespec  ts;

    (void) clock_gettime(CLOCK_MONOTONIC, &ts);

    return (uint64_t) ts.tv_sec * 1000 + ts.tv_nsec / 1000000;

#elif (NXT_MACOSX)

    /*
     * mach_absolute_time() returns ticks.  The timebase gives their length
     * in nanoseconds as a fraction: 1/1 on Intel Macs, 125/3 on Apple
     * silicon.  The quotient and the remainder are scaled apart, so the
     * result is exact and no product can overflow before the nanoseconds
     * themselves do, in centuries.
     */

    uint64_t                   ns, ticks;
    mach_timebase_info_data_t  tb;

    (void) mach_timebase_info(&tb);

    ticks = mach_absolute_time();

    ns = ticks / tb.denom * tb.numer + ticks % tb.denom * tb.numer / tb.denom;

    return ns / 1000000;

#else

    /*
     * No monotonic clock.  nxt_monotonic_time() emulates one with a
     * per-thread state.  This helper keeps no state, so a step of the
     * clock moves the deadline.  nxt_unit_detached_delay() bounds that.
     */

    struct timeval  tv;

    (void) gettimeofday(&tv, NULL);

    return (uint64_t) tv.tv_sec * 1000 + tv.tv_usec / 1000;

#endif
}


/*
 * The time from "now" to the FINISH retry deadline, in milliseconds, or 0
 * when the retry is due.  A deadline that is more than one backoff step
 * ahead can only come from a clock that went back.  The retry is due then:
 * an early retry is harmless, and a late one holds the worker detached.
 */

static uint64_t
nxt_unit_detached_delay(nxt_unit_ctx_impl_t *ctx_impl, uint64_t now)
{
    uint64_t  delay;

    if (now >= ctx_impl->detached_deadline) {
        return 0;
    }

    delay = ctx_impl->detached_deadline - now;

    if (nxt_slow_path(delay > (uint64_t) nxt_unit_detached_timeout(ctx_impl))) {
        return 0;
    }

    return delay;
}


/*
 * Return the code for a call that found no message.  A pending FINISH
 * retry needs another call, and the embedder's descriptor stays quiet
 * until unrelated traffic arrives.  So report NXT_UNIT_OK: an integration
 * that drives its own event loop calls again on that code, and
 * NXT_UNIT_AGAIN stops it.  Nothing waits here.  The backoff is
 * ->detached_deadline, and a call before the deadline only receives.
 */

static int
nxt_unit_detached_wake(nxt_unit_ctx_impl_t *ctx_impl)
{
    if (nxt_fast_path(ctx_impl->detached_retries == 0 || !ctx_impl->online)) {
        return NXT_UNIT_AGAIN;
    }

    ctx_impl->detached_idle = 1;

    return NXT_UNIT_OK;
}


/*
 * Tell an integration with its own event loop when to call
 * nxt_unit_process_port_msg() again.  A delay is returned only after a
 * call that found no message.  After a call that processed a message,
 * more messages can wait, so the next call must come at once.
 */

int
nxt_unit_detached_retry_timeout(nxt_unit_ctx_t *ctx)
{
    uint64_t             now;
    nxt_unit_ctx_impl_t  *ctx_impl;

    ctx_impl = nxt_container_of(ctx, nxt_unit_ctx_impl_t, ctx);

    if (ctx_impl->detached_retries == 0
        || ctx_impl->detached_retries > 10
        || !ctx_impl->online)
    {
        return -1;
    }

    if (!ctx_impl->detached_idle) {
        return 0;
    }

    now = nxt_unit_detached_now();

    return (int) nxt_min(nxt_unit_detached_delay(ctx_impl, now), INT_MAX);
}


#if (NXT_TESTS)
uint8_t
nxt_unit_test_ctx_detached(nxt_unit_ctx_t *ctx)
{
    nxt_unit_ctx_impl_t  *ctx_impl;

    ctx_impl = nxt_container_of(ctx, nxt_unit_ctx_impl_t, ctx);

    return ctx_impl->detached;
}


uint8_t
nxt_unit_test_ctx_detached_retries(nxt_unit_ctx_t *ctx)
{
    nxt_unit_ctx_impl_t  *ctx_impl;

    ctx_impl = nxt_container_of(ctx, nxt_unit_ctx_impl_t, ctx);

    return ctx_impl->detached_retries;
}


void
nxt_unit_test_ctx_set_detached(nxt_unit_ctx_t *ctx, uint8_t val)
{
    nxt_unit_ctx_impl_t  *ctx_impl;

    ctx_impl = nxt_container_of(ctx, nxt_unit_ctx_impl_t, ctx);

    ctx_impl->detached = val;
}


void
nxt_unit_test_ctx_set_detached_retries(nxt_unit_ctx_t *ctx, uint8_t val)
{
    nxt_unit_ctx_impl_t  *ctx_impl;

    ctx_impl = nxt_container_of(ctx, nxt_unit_ctx_impl_t, ctx);

    ctx_impl->detached_retries = val;
}


uint8_t
nxt_unit_test_ctx_detached_unreported(nxt_unit_ctx_t *ctx)
{
    nxt_unit_ctx_impl_t  *ctx_impl;

    ctx_impl = nxt_container_of(ctx, nxt_unit_ctx_impl_t, ctx);

    return ctx_impl->detached_unreported;
}


void
nxt_unit_test_ctx_detached_start(nxt_unit_ctx_t *ctx)
{
    nxt_unit_ctx_detached_start(ctx);
}


void
nxt_unit_test_ctx_detached_done(nxt_unit_ctx_t *ctx)
{
    nxt_unit_ctx_detached_done(ctx);
}


int
nxt_unit_test_ctx_detached_retry(nxt_unit_ctx_t *ctx)
{
    return nxt_unit_ctx_detached_retry(ctx);
}


nxt_unit_port_t *
nxt_unit_test_ctx_read_port(nxt_unit_ctx_t *ctx)
{
    nxt_unit_ctx_impl_t  *ctx_impl;

    ctx_impl = nxt_container_of(ctx, nxt_unit_ctx_impl_t, ctx);

    return ctx_impl->read_port;
}


void *
nxt_unit_test_port_queue(nxt_unit_port_t *port)
{
    nxt_unit_port_impl_t  *port_impl;

    port_impl = nxt_container_of(port, nxt_unit_port_impl_t, port);

    return port_impl->queue;
}


/*
 * Runs nxt_unit_wait_shm_ack(), then reports in "held" how many bytes the
 * buffers in pending_rbuf take.
 */

int
nxt_unit_test_wait_shm_ack(nxt_unit_ctx_t *ctx, size_t *held)
{
    int                  rc;
    nxt_unit_ctx_impl_t  *ctx_impl;
    nxt_unit_read_buf_t  *rbuf;

    ctx_impl = nxt_container_of(ctx, nxt_unit_ctx_impl_t, ctx);

    rc = nxt_unit_wait_shm_ack(ctx);

    *held = 0;

    pthread_mutex_lock(&ctx_impl->mutex);

    nxt_queue_each(rbuf, &ctx_impl->pending_rbuf, nxt_unit_read_buf_t, link) {

        *held += rbuf->shrunk
                 ? offsetof(nxt_unit_read_buf_t, buf) + (size_t) rbuf->size
                 : sizeof(nxt_unit_read_buf_t);

    } nxt_queue_loop;

    pthread_mutex_unlock(&ctx_impl->mutex);

    return rc;
}


/*
 * The read buffers of all contexts that are parked on a segment, or
 * (size_t) -1 when the list of a segment is not linked to its head.
 */

size_t
nxt_unit_test_parked_rbufs(nxt_unit_ctx_t *ctx)
{
    size_t            n;
    nxt_unit_mmap_t   *mm, *end;
    nxt_unit_impl_t   *lib;
    nxt_queue_link_t  *head, *lnk;

    lib = nxt_container_of(ctx->unit, nxt_unit_impl_t, unit);

    n = 0;

    pthread_mutex_lock(&lib->incoming.mutex);

    end = lib->incoming.elts + lib->incoming.size;

    for (mm = lib->incoming.elts; mm < end; mm++) {

        head = nxt_queue_head(&mm->awaiting_rbuf);

        if (head->next->prev != head || head->prev->next != head) {
            n = (size_t) -1;
            break;
        }

        for (lnk = head->next; lnk != head; lnk = lnk->next) {
            n++;
        }
    }

    pthread_mutex_unlock(&lib->incoming.mutex);

    return n;
}


/* Non-zero when a request is in the awaiting_req list of the port. */

int
nxt_unit_test_port_awaited(nxt_unit_ctx_t *ctx, pid_t pid, uint16_t id)
{
    int                   awaited;
    nxt_unit_impl_t       *lib;
    nxt_unit_port_t       *port;
    nxt_unit_port_id_t    port_id;
    nxt_unit_port_impl_t  *port_impl;

    lib = nxt_container_of(ctx->unit, nxt_unit_impl_t, unit);

    nxt_unit_port_id_init(&port_id, pid, id);

    awaited = 0;

    pthread_mutex_lock(&lib->mutex);

    port = nxt_unit_port_hash_find(&lib->ports, &port_id, 0);

    if (port != NULL) {
        port_impl = nxt_container_of(port, nxt_unit_port_impl_t, port);

        /* Only the head is read: a request in the list can be freed. */
        awaited = !nxt_queue_is_empty(&port_impl->awaiting_req);
    }

    pthread_mutex_unlock(&lib->mutex);

    if (port != NULL) {
        nxt_unit_port_release(port);
    }

    return awaited;
}


uint64_t
nxt_unit_test_detached_now(void)
{
    return nxt_unit_detached_now();
}


void
nxt_unit_test_ctx_set_quit_pending(nxt_unit_ctx_t *ctx, uint8_t quit_param)
{
    nxt_unit_ctx_impl_t  *ctx_impl;

    ctx_impl = nxt_container_of(ctx, nxt_unit_ctx_impl_t, ctx);

    ctx_impl->quit_pending = (nxt_atomic_uint_t) quit_param + 1;
}


uint8_t
nxt_unit_test_ctx_online(nxt_unit_ctx_t *ctx)
{
    nxt_unit_ctx_impl_t  *ctx_impl;

    ctx_impl = nxt_container_of(ctx, nxt_unit_ctx_impl_t, ctx);

    return ctx_impl->online;
}


uint8_t
nxt_unit_test_ctx_ready(nxt_unit_ctx_t *ctx)
{
    nxt_unit_ctx_impl_t  *ctx_impl;

    ctx_impl = nxt_container_of(ctx, nxt_unit_ctx_impl_t, ctx);

    return ctx_impl->ready;
}


void
nxt_unit_test_ctx_set_ready(nxt_unit_ctx_t *ctx, uint8_t val)
{
    nxt_unit_ctx_impl_t  *ctx_impl;

    ctx_impl = nxt_container_of(ctx, nxt_unit_ctx_impl_t, ctx);

    ctx_impl->ready = val;
}


void
nxt_unit_test_ctx_quit_graceful(nxt_unit_ctx_t *ctx)
{
    nxt_unit_quit(ctx, NXT_QUIT_GRACEFUL);
}
#endif


void
nxt_unit_request_done(nxt_unit_request_info_t *req, int rc)
{
    uint32_t                      size;
    nxt_port_msg_t                msg = {};
    nxt_unit_impl_t               *lib;
    nxt_unit_request_info_impl_t  *req_impl;

    req_impl = nxt_container_of(req, nxt_unit_request_info_impl_t, req);

    nxt_unit_req_debug(req, "done: %d", rc);

    if (nxt_slow_path(rc != NXT_UNIT_OK)) {
        goto skip_response_send;
    }

    if (nxt_slow_path(req_impl->state < NXT_UNIT_RS_RESPONSE_INIT)) {

        size = nxt_length("Content-Type") + nxt_length("text/plain");

        rc = nxt_unit_response_init(req, 200, 1, size);
        if (nxt_slow_path(rc != NXT_UNIT_OK)) {
            goto skip_response_send;
        }

        rc = nxt_unit_response_add_field(req, "Content-Type",
                                   nxt_length("Content-Type"),
                                   "text/plain", nxt_length("text/plain"));
        if (nxt_slow_path(rc != NXT_UNIT_OK)) {
            goto skip_response_send;
        }
    }

    if (nxt_slow_path(req_impl->state < NXT_UNIT_RS_RESPONSE_SENT)) {

        req_impl->state = NXT_UNIT_RS_RESPONSE_SENT;

        nxt_unit_buf_send_done(req->response_buf);

        return;
    }

skip_response_send:

    lib = nxt_container_of(req->unit, nxt_unit_impl_t, unit);

    msg.stream = req_impl->stream;
    msg.pid = lib->pid;
    msg.type = (rc == NXT_UNIT_OK) ? _NXT_PORT_MSG_DATA
                                   : _NXT_PORT_MSG_RPC_ERROR;
    msg.last = 1;

    (void) nxt_unit_req_send(req, &msg, sizeof(msg));

    nxt_unit_request_info_release(req);
}


int
nxt_unit_websocket_send(nxt_unit_request_info_t *req, uint8_t opcode,
    uint8_t last, const void *start, size_t size)
{
    const struct iovec  iov = { (void *) start, size };

    return nxt_unit_websocket_sendv(req, opcode, last, &iov, 1);
}


int
nxt_unit_websocket_sendv(nxt_unit_request_info_t *req, uint8_t opcode,
    uint8_t last, const struct iovec *iov, int iovcnt)
{
    int                     i, rc;
    size_t                  l, copy;
    uint32_t                payload_len, buf_size, alloc_size;
    const uint8_t           *b;
    nxt_unit_buf_t          *buf;
    nxt_unit_mmap_buf_t     mmap_buf;
    nxt_websocket_header_t  *wh;
    char                    local_buf[NXT_UNIT_LOCAL_BUF_SIZE];

    payload_len = 0;

    for (i = 0; i < iovcnt; i++) {
        payload_len += iov[i].iov_len;
    }

    buf_size = 10 + payload_len;
    alloc_size = nxt_min(buf_size, PORT_MMAP_DATA_SIZE);

    rc = nxt_unit_get_outgoing_buf(req, alloc_size, alloc_size,
                                   &mmap_buf, local_buf, 0);
    if (nxt_slow_path(rc != NXT_UNIT_OK)) {
        return rc;
    }

    buf = &mmap_buf.buf;

    buf->start[0] = 0;
    buf->start[1] = 0;

    buf_size -= buf->end - buf->start;

    wh = (void *) buf->free;

    buf->free = nxt_websocket_frame_init(wh, payload_len);
    wh->fin = last;
    wh->opcode = opcode;

    for (i = 0; i < iovcnt; i++) {
        b = iov[i].iov_base;
        l = iov[i].iov_len;

        while (l > 0) {
            copy = buf->end - buf->free;
            copy = nxt_min(l, copy);

            buf->free = nxt_cpymem(buf->free, b, copy);
            b += copy;
            l -= copy;

            if (l > 0) {
                if (nxt_fast_path(buf->free > buf->start)) {
                    rc = nxt_unit_mmap_buf_send(req, &mmap_buf, 0);

                    if (nxt_slow_path(rc != NXT_UNIT_OK)) {
                        return rc;
                    }
                }

                alloc_size = nxt_min(buf_size, PORT_MMAP_DATA_SIZE);

                rc = nxt_unit_get_outgoing_buf(req, alloc_size, alloc_size,
                                               &mmap_buf, local_buf, 0);
                if (nxt_slow_path(rc != NXT_UNIT_OK)) {
                    return rc;
                }

                buf_size -= buf->end - buf->start;
            }
        }
    }

    if (buf->free > buf->start) {
        rc = nxt_unit_mmap_buf_send(req, &mmap_buf, 0);
    }

    return rc;
}


ssize_t
nxt_unit_websocket_read(nxt_unit_websocket_frame_t *ws, void *dst,
    size_t size)
{
    ssize_t   res;
    uint8_t   *b;
    uint64_t  i, d;

    res = nxt_unit_buf_read(&ws->content_buf, &ws->content_length,
                            dst, size);

    if (ws->mask == NULL) {
        return res;
    }

    b = dst;
    d = (ws->payload_len - ws->content_length - res) % 4;

    for (i = 0; i < (uint64_t) res; i++) {
        b[i] ^= ws->mask[ (i + d) % 4 ];
    }

    return res;
}


/*
 * A frame in plain memory lies in the read buffer, so it is copied.  A frame
 * in shared memory can stay there, but it holds whole chunks: a frame of a
 * few bytes keeps PORT_MMAP_CHUNK_SIZE bytes in use for as long as the
 * application retains it.  So a small frame is copied too, and its chunk is
 * released at once.
 */

int
nxt_unit_websocket_retain(nxt_unit_websocket_frame_t *ws)
{
    char                             *b, *start;
    size_t                           size;
    nxt_unit_mmap_buf_t              *buf;
    nxt_unit_websocket_frame_impl_t  *ws_impl;

    ws_impl = nxt_container_of(ws, nxt_unit_websocket_frame_impl_t, ws);

    buf = ws_impl->buf;

    if (buf->free_ptr != NULL) {
        return NXT_UNIT_OK;
    }

    start = buf->buf.start;
    size = buf->buf.end - start;

    if (buf->hdr != NULL
        && (buf->next != NULL || size > NXT_UNIT_WEBSOCKET_COPY_SIZE))
    {
        return NXT_UNIT_OK;
    }

    b = nxt_unit_malloc(ws->req->ctx, size);
    if (nxt_slow_path(b == NULL)) {
        /* A frame in shared memory stays valid without the copy. */
        return (buf->hdr != NULL) ? NXT_UNIT_OK : NXT_UNIT_ERROR;
    }

    memcpy(b, start, size);

    /*
     * nxt_unit_process_websocket() checked that the whole frame header is in
     * this buffer.  The offsets are kept, so a payload that was read in part
     * goes on from the same byte.
     */

    ws->header = (nxt_websocket_header_t *) b;

    if (ws->mask != NULL) {
        ws->mask = (uint8_t *) b + ((char *) ws->mask - start);
    }

    buf->buf.start = b;
    buf->buf.free = b + (buf->buf.free - start);
    buf->buf.end = b + size;

    if (buf->hdr != NULL) {
        nxt_unit_mmap_release(ws->req->ctx, buf->hdr, start, size);
        buf->hdr = NULL;
    }

    buf->free_ptr = b;

    return NXT_UNIT_OK;
}


void
nxt_unit_websocket_done(nxt_unit_websocket_frame_t *ws)
{
    nxt_unit_websocket_frame_release(ws);
}


/*
 * With "probe" set, the caller can use plain memory instead: then at the
 * "shm" limit this returns NULL at once, without OOSM and without asking
 * the router for a SHM_ACK.  Below the limit, a probe can still make a new
 * segment.
 */

static nxt_port_mmap_header_t *
nxt_unit_mmap_get(nxt_unit_ctx_t *ctx, nxt_unit_port_t *port,
    nxt_chunk_id_t *c, int *n, int min_n, int probe, int nowait)
{
    int                     res, nchunks, i;
    uint32_t                outgoing_size, live;
    nxt_unit_mmap_t         *mm, *mm_end;
    nxt_unit_impl_t         *lib;
    nxt_port_mmap_header_t  *hdr;

    lib = nxt_container_of(ctx->unit, nxt_unit_impl_t, unit);

    pthread_mutex_lock(&lib->outgoing.mutex);

    if (nxt_slow_path(lib->outgoing.elts == NULL)) {
        goto skip;
    }

retry:

    outgoing_size = lib->outgoing.size;

    mm_end = lib->outgoing.elts + outgoing_size;

    for (mm = lib->outgoing.elts; mm < mm_end; mm++) {
        hdr = mm->hdr;

        if (hdr->sent_over != 0xFFFFu
            && (hdr->sent_over != port->id.id
                || mm->src_thread != pthread_self()))
        {
            continue;
        }

        *c = 0;

        while (nxt_port_mmap_get_free_chunk(hdr->free_map, c)) {
            nchunks = 1;

            while (nchunks < *n) {
                res = nxt_port_mmap_chk_set_chunk_busy(hdr->free_map,
                                                       *c + nchunks);

                if (res == 0) {
                    if (nchunks >= min_n) {
                        *n = nchunks;

                        goto unlock;
                    }

                    for (i = 0; i < nchunks; i++) {
                        nxt_port_mmap_set_chunk_free(hdr->free_map, *c + i);
                    }

                    *c += nchunks + 1;
                    nchunks = 0;
                    break;
                }

                nchunks++;
            }

            if (nchunks >= min_n) {
                *n = nchunks;

                goto unlock;
            }
        }

        if (!probe) {
            /*
             * No data is published with the flag and setting it twice changes
             * nothing; the clear is the side that uses the compare-and-set
             * result.
             */
            nxt_atomic_store(&hdr->oosm, 1);
        }
    }

    live = outgoing_size - lib->outgoing.dead;

    /* The router refuses a segment id from NXT_PORT_MMAP_MAX_SEGMENTS on. */
    if (live >= lib->shm_mmap_limit
        || outgoing_size >= NXT_PORT_MMAP_MAX_SEGMENTS)
    {
        /* Cannot allocate more shared memory. */
        nxt_atomic_store(&lib->shm, NXT_UNIT_SHM_FULL);

        pthread_mutex_unlock(&lib->outgoing.mutex);

        if (probe) {
            return NULL;
        }

        if (nxt_slow_path(nxt_atomic_load(&lib->outgoing.allocated_chunks)
                          + min_n
                          >= live * PORT_MMAP_CHUNK_COUNT))
        {
            /* Memory allocated by application, but not send to router. */

            /*
             * A caller that does not wait tries again: other requests can
             * hold these chunks, unless "min_n" never fits.
             */
            if (min_n == 0
                || (nowait && (uint32_t) min_n <= live * PORT_MMAP_CHUNK_COUNT))
            {
                *n = 0;
            }

            return NULL;
        }

        /* Notify router about OOSM condition. */

        res = nxt_unit_send_oosm(ctx, port);

        /*
         * Return if caller does not wait: "*n" is zeroed for "no memory for
         * now".  It stays for a failed send, so that the caller gets an
         * error, unless the send can succeed later.
         */

        if (min_n == 0 || nowait) {
            if (res != NXT_UNIT_ERROR) {
                *n = 0;
            }

            return NULL;
        }

        if (nxt_slow_path(res != NXT_UNIT_OK)) {
            return NULL;
        }

        nxt_unit_debug(ctx, "oosm: waiting for ACK");

        res = nxt_unit_wait_shm_ack(ctx);
        if (nxt_slow_path(res != NXT_UNIT_OK)) {
            return NULL;
        }

        nxt_unit_debug(ctx, "oosm: retry");

        pthread_mutex_lock(&lib->outgoing.mutex);

        goto retry;
    }

skip:

    *c = 0;
    hdr = nxt_unit_new_mmap(ctx, port, *n);

unlock:

    if (nxt_fast_path(hdr != NULL)) {
        nxt_atomic_store(&lib->shm, NXT_UNIT_SHM_OK);

        nxt_atomic_fetch_add(&lib->outgoing.allocated_chunks, *n);
    }

    nxt_unit_debug(ctx, "allocated_chunks %d",
                   (int) nxt_atomic_load(&lib->outgoing.allocated_chunks));

    pthread_mutex_unlock(&lib->outgoing.mutex);

    return hdr;
}


static int
nxt_unit_send_oosm(nxt_unit_ctx_t *ctx, nxt_unit_port_t *port)
{
    ssize_t          res;
    nxt_port_msg_t   msg;
    nxt_unit_impl_t  *lib;

    lib = nxt_container_of(ctx->unit, nxt_unit_impl_t, unit);

    msg.stream = 0;
    msg.pid = lib->pid;
    msg.reply_port = 0;
    msg.type = _NXT_PORT_MSG_OOSM;
    msg.last = 0;
    msg.mmap = 0;
    msg.nf = 0;
    msg.mf = 0;

    errno = 0;

    res = nxt_unit_port_send(ctx, lib->router_port, &msg, sizeof(msg), NULL);
    if (nxt_slow_path(res != sizeof(msg))) {
        /* A full socket, unlike a router that is gone, is no lasting error. */
        if (errno == NXT_EAGAIN || errno == ENOBUFS) {
            return NXT_UNIT_AGAIN;
        }

        return NXT_UNIT_ERROR;
    }

    return NXT_UNIT_OK;
}


static int
nxt_unit_wait_shm_ack(nxt_unit_ctx_t *ctx)
{
    int                  rc, res;
    nxt_bool_t           lost;
    nxt_unit_impl_t      *lib;
    nxt_unit_ctx_impl_t  *ctx_impl;
    nxt_unit_read_buf_t  *rbuf;

    lib = nxt_container_of(ctx->unit, nxt_unit_impl_t, unit);
    ctx_impl = nxt_container_of(ctx, nxt_unit_ctx_impl_t, ctx);

    /*
     * Unlike the parked buffer above, this wait blocks the thread in
     * recv: a dump that shows every thread in epoll rules this state out,
     * and this line in the log names it when the wait is real.
     */
    nxt_unit_log(ctx, NXT_UNIT_LOG_INFO, "the application waits for a "
                 "shared memory ack, the thread blocks in recv");

    /*
     * This runs under a request handler, so a lost descriptor found here
     * only sets "lost": the QUIT follows the handler.
     */
    lost = 0;
    rc = NXT_UNIT_OK;

    while (1) {
        rbuf = nxt_unit_read_buf_get(ctx);
        if (nxt_slow_path(rbuf == NULL)) {
            rc = NXT_UNIT_ERROR;
            break;
        }

        do {
            res = nxt_unit_ctx_port_wait(ctx, ctx_impl->read_port, rbuf,
                                         lib->router_port->out_fd);
        } while (res == NXT_UNIT_AGAIN);

        if (res == NXT_UNIT_ERROR) {
            nxt_unit_read_buf_release(ctx, rbuf);

            rc = NXT_UNIT_ERROR;
            break;
        }

        if (nxt_unit_is_shm_ack(rbuf)) {
            nxt_unit_read_buf_release(ctx, rbuf);

            nxt_unit_debug(ctx, "the shared memory ack arrived, the wait is "
                           "over");

            break;
        }

        /*
         * A parked buffer may wait for this segment, and pending_rbuf is
         * not processed while one does.
         */
        if (nxt_unit_is_mmap(rbuf)) {
            res = nxt_unit_process_msg(ctx, rbuf, NULL, &lost);

            /*
             * A segment that is lost here is one of the router's, and the
             * ack is about ours: the request in hand can still be answered.
             */
            if (nxt_slow_path(res == NXT_UNIT_ERROR && !lost)) {
                rc = NXT_UNIT_ERROR;
                break;
            }

            continue;
        }

        rbuf = nxt_unit_read_buf_shrink(ctx, rbuf);

        pthread_mutex_lock(&ctx_impl->mutex);

        /*
         * The refusal of a segment is the other answer to GET_MMAP.  At
         * the tail, it waited behind the buffer that it must drop: the
         * pending messages are not taken while a buffer is parked.  So it
         * goes to the head, where nxt_unit_process_pending_rbuf() takes
         * it.  It is not processed here, as MMAP is: it ends a request,
         * and the application is in a write of a request now.
         */

        if (nxt_unit_is_mmap_refused(rbuf)) {
            nxt_queue_insert_head(&ctx_impl->pending_rbuf, &rbuf->link);

        } else {
            nxt_queue_insert_tail(&ctx_impl->pending_rbuf, &rbuf->link);
        }

        pthread_mutex_unlock(&ctx_impl->mutex);

        if (nxt_unit_is_quit(rbuf)) {
            nxt_unit_debug(ctx, "oosm: quit received");

            rc = NXT_UNIT_ERROR;
            break;
        }
    }

    /* Read from the port once the handler has returned. */

    if (nxt_slow_path(lost)) {
        if (ctx != &lib->main_ctx.ctx) {
            nxt_unit_send_quit(ctx, &lib->main_ctx, NXT_QUIT_NORMAL);
        }

        nxt_unit_send_quit(ctx, ctx_impl, NXT_QUIT_NORMAL);
    }

    return rc;
}


static nxt_unit_mmap_t *
nxt_unit_mmap_at(nxt_unit_mmaps_t *mmaps, uint32_t i)
{
    size_t           bytes;
    uint32_t         cap, n;
    nxt_unit_mmap_t  *e;

    if (nxt_fast_path(mmaps->size > i)) {
        return mmaps->elts + i;
    }

    /*
     * The same guards as nxt_port_mmap_at() on the router side.  "i" is a
     * segment id taken from the peer (an mmap record or a segment header),
     * or the next id of an outgoing segment.  Past NXT_PORT_MMAPS_MAX it is
     * refused before any growth: the array is grown to hold slot i, so an
     * id like 100000000 would otherwise cost a huge allocation and its
     * initialisation from one message.  The limit also keeps i + 1 in
     * uint32_t; for i == UINT32_MAX "i + 1 > cap" wraps to 0, skips the
     * growth, and the element pointer lands 4G elements past the array.
     */
    if (nxt_slow_path(i >= NXT_PORT_MMAPS_MAX)) {
        return NULL;
    }

    cap = mmaps->cap;

    if (cap == 0) {
        cap = i + 1;
    }

    while (cap <= i) {

        if (cap < 16) {
            cap = cap * 2;

        } else {
            /* The 1.5x step would wrap below the target and spin. */
            if (nxt_slow_path(cap > UINT32_MAX - cap / 2)) {
                return NULL;
            }

            cap = cap + cap / 2;
        }
    }

    if (cap != mmaps->cap) {

        if (nxt_slow_path(nxt_size_mul(cap, sizeof(nxt_unit_mmap_t),
                                       &bytes)
                          != 0))
        {
            return NULL;
        }

        /*
         * Not realloc(): an empty list points to its own head, and a list
         * of parked read buffers points back to it.  So each list moves to
         * the head in the new array.
         */
        e = malloc(bytes);
        if (nxt_slow_path(e == NULL)) {
            return NULL;
        }

        for (n = 0; n < mmaps->cap; n++) {
            e[n] = mmaps->elts[n];

            nxt_queue_init(&e[n].awaiting_rbuf);
            nxt_queue_add(&e[n].awaiting_rbuf, &mmaps->elts[n].awaiting_rbuf);
        }

        free(mmaps->elts);

        mmaps->elts = e;

        for (n = mmaps->cap; n < cap; n++) {
            e = mmaps->elts + n;

            e->hdr = NULL;
            nxt_queue_init(&e->awaiting_rbuf);
        }

        mmaps->cap = cap;
    }

    if (i + 1 > mmaps->size) {
        mmaps->size = i + 1;
    }

    return mmaps->elts + i;
}


#if (NXT_TESTS)
static unsigned int  nxt_unit_test_new_mmap_failure_count;


void
nxt_unit_test_new_mmap_failures(unsigned int failures)
{
    nxt_unit_test_new_mmap_failure_count = failures;
}
#endif


static nxt_port_mmap_header_t *
nxt_unit_new_mmap(nxt_unit_ctx_t *ctx, nxt_unit_port_t *port, int n)
{
    int                     i, fd, rc;
    void                    *mem;
    nxt_unit_mmap_t         *mm;
    nxt_unit_impl_t         *lib;
    nxt_port_mmap_header_t  *hdr;

    lib = nxt_container_of(ctx->unit, nxt_unit_impl_t, unit);

#if (NXT_TESTS)
    if (nxt_slow_path(nxt_unit_test_new_mmap_failure_count > 0)) {
        nxt_unit_test_new_mmap_failure_count--;
        goto fail;
    }
#endif

    mm = nxt_unit_mmap_at(&lib->outgoing, lib->outgoing.size);
    if (nxt_slow_path(mm == NULL)) {
        nxt_unit_alert(ctx, "failed to add mmap to outgoing array");
        goto fail;
    }

    fd = nxt_unit_shm_open(ctx, PORT_MMAP_SIZE);
    if (nxt_slow_path(fd == -1)) {
        goto remove_fail;
    }

    mem = mmap(NULL, PORT_MMAP_SIZE, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (nxt_slow_path(mem == MAP_FAILED)) {
        nxt_unit_alert(ctx, "mmap(%d) failed: %s (%d)", fd,
                       strerror(errno), errno);

        nxt_unit_close(fd);

        goto remove_fail;
    }

    mm->hdr = mem;
    hdr = mem;

    memset(hdr->free_map, 0xFFU, sizeof(hdr->free_map));

    hdr->id = lib->outgoing.size - 1;
    hdr->src_pid = lib->pid;
    hdr->dst_pid = port->id.pid;
    hdr->sent_over = port->id.id;
    mm->src_thread = pthread_self();

    /* Mark first n chunk(s) as busy */
    for (i = 0; i < n; i++) {
        nxt_port_mmap_set_chunk_busy(hdr->free_map, i);
    }

    /* Mark as busy chunk followed the last available chunk. */
    nxt_port_mmap_set_chunk_busy(hdr->free_map, PORT_MMAP_CHUNK_COUNT);

    pthread_mutex_unlock(&lib->outgoing.mutex);

    rc = nxt_unit_send_mmap(ctx, port, fd);

    nxt_unit_close(fd);

    pthread_mutex_lock(&lib->outgoing.mutex);

    if (nxt_fast_path(rc == NXT_UNIT_OK)) {
        nxt_unit_debug(ctx, "new mmap #%"PRIu32" created for %d -> %d",
                       hdr->id, (int) lib->pid, (int) port->id.pid);

        return hdr;
    }

    /*
     * The mutex was released for the send, so another thread may have
     * scanned this entry or appended one after it.  The segment is unmapped
     * only while the mutex is held and only if the entry is still the last
     * one.  Otherwise it stays as a segment with no free chunk, which nothing
     * allocates from, until nxt_unit_mmaps_destroy(): removing it with
     * "size--" dropped the other thread's entry instead.  It does not count
     * against the "shm" limit.
     */
    if (hdr->id == lib->outgoing.size - 1) {
        munmap(mem, PORT_MMAP_SIZE);

        lib->outgoing.size--;

    } else {
        memset(hdr->free_map, 0, sizeof(hdr->free_map));

        lib->outgoing.dead++;
    }

    goto fail;

remove_fail:

    lib->outgoing.size--;

fail:

    nxt_atomic_store(&lib->shm, NXT_UNIT_SHM_FAILED);
    nxt_atomic_store(&lib->shm_retry,
                     nxt_unit_detached_now() / 1000 + NXT_UNIT_SHM_RETRY);

    return NULL;
}


static int
nxt_unit_shm_open(nxt_unit_ctx_t *ctx, size_t size)
{
    int              fd;

#if (NXT_HAVE_MEMFD_CREATE || NXT_HAVE_SHM_OPEN)
    char             name[64];
    nxt_unit_impl_t  *lib;

    lib = nxt_container_of(ctx->unit, nxt_unit_impl_t, unit);
    snprintf(name, sizeof(name), NXT_SHM_PREFIX "unit.%d.%p",
             lib->pid, (void *) (uintptr_t) pthread_self());
#endif

#if (NXT_HAVE_MEMFD_CREATE)

    fd = syscall(SYS_memfd_create, name, MFD_CLOEXEC);
    if (nxt_slow_path(fd == -1)) {
        nxt_unit_alert(ctx, "memfd_create(%s) failed: %s (%d)", name,
                       strerror(errno), errno);

        return -1;
    }

    nxt_unit_debug(ctx, "memfd_create(%s): %d", name, fd);

#elif (NXT_HAVE_SHM_OPEN_ANON)

    fd = shm_open(SHM_ANON, O_RDWR, 0600);
    if (nxt_slow_path(fd == -1)) {
        nxt_unit_alert(ctx, "shm_open(SHM_ANON) failed: %s (%d)",
                       strerror(errno), errno);

        return -1;
    }

#elif (NXT_HAVE_SHM_OPEN)

    /* Just in case. */
    shm_unlink(name);

    fd = shm_open(name, O_CREAT | O_EXCL | O_RDWR, 0600);
    if (nxt_slow_path(fd == -1)) {
        nxt_unit_alert(ctx, "shm_open(%s) failed: %s (%d)", name,
                       strerror(errno), errno);

        return -1;
    }

    if (nxt_slow_path(shm_unlink(name) == -1)) {
        nxt_unit_alert(ctx, "shm_unlink(%s) failed: %s (%d)", name,
                       strerror(errno), errno);
    }

#else

#error No working shared memory implementation.

#endif

    if (nxt_slow_path(ftruncate(fd, size) == -1)) {
        nxt_unit_alert(ctx, "ftruncate(%d) failed: %s (%d)", fd,
                       strerror(errno), errno);

        nxt_unit_close(fd);

        return -1;
    }

    return fd;
}


static int
nxt_unit_send_mmap(nxt_unit_ctx_t *ctx, nxt_unit_port_t *port, int fd)
{
    ssize_t          res;
    nxt_send_oob_t   oob;
    nxt_port_msg_t   msg;
    nxt_unit_impl_t  *lib;
    int              fds[2] = {fd, -1};

    lib = nxt_container_of(ctx->unit, nxt_unit_impl_t, unit);

    msg.stream = 0;
    msg.pid = lib->pid;
    msg.reply_port = 0;
    msg.type = _NXT_PORT_MSG_MMAP;
    msg.last = 0;
    msg.mmap = 0;
    msg.nf = 0;
    msg.mf = 0;

    nxt_socket_msg_oob_init(&oob, fds);

    res = nxt_unit_port_send(ctx, port, &msg, sizeof(msg), &oob);
    if (nxt_slow_path(res != sizeof(msg))) {
        return NXT_UNIT_ERROR;
    }

    return NXT_UNIT_OK;
}


#if (NXT_TESTS)
static unsigned int  nxt_unit_test_shm_probe_failure_count;


/* The next "failures" small buffers find no free chunk. */

void
nxt_unit_test_shm_probe_failures(unsigned int failures)
{
    nxt_unit_test_shm_probe_failure_count = failures;
}
#endif


/*
 * A buffer for "size" bytes of the response of "req", in shared memory or,
 * up to NXT_UNIT_MAX_PLAIN_SIZE, in plain memory.  A plain buffer goes to
 * the router as one message with the data, so above
 * NXT_UNIT_QUEUE_PLAIN_SIZE bytes it does not fit a queue item and goes to
 * the socket.  A shared memory buffer goes as a 28-byte message.
 *
 * A small buffer gets shared memory only if it can without waiting.  Else it
 * gets plain memory, which never waits.  A request that has no message in
 * the queue yet then stays on the socket until its last message.  A request
 * with messages in the queue moves to the socket when the buffer is sent
 * (nxt_unit_req_send()).
 */

static int
nxt_unit_get_outgoing_buf(nxt_unit_request_info_t *req, uint32_t size,
    uint32_t min_size, nxt_unit_mmap_buf_t *mmap_buf, char *local_buf,
    int nowait)
{
    int                           nchunks, min_nchunks, plain_ok;
    uint32_t                      now;
    nxt_chunk_id_t                c;
    nxt_unit_ctx_t                *ctx;
    nxt_unit_impl_t               *lib;
    nxt_port_mmap_header_t        *hdr;
    nxt_unit_port_impl_t          *port_impl;
    nxt_unit_request_info_impl_t  *req_impl;

    ctx = req->ctx;
    lib = nxt_container_of(ctx->unit, nxt_unit_impl_t, unit);
    port_impl = nxt_container_of(req->response_port, nxt_unit_port_impl_t,
                                 port);
    req_impl = nxt_container_of(req, nxt_unit_request_info_impl_t, req);

    plain_ok = (size <= NXT_UNIT_MAX_PLAIN_SIZE);

    if (size <= NXT_UNIT_QUEUE_PLAIN_SIZE
        || (plain_ok
            && (port_impl->queue == NULL
                || req_impl->queue_state == NXT_UNIT_REQ_SOCKET)))
    {
        goto plain;
    }

    if (plain_ok && nxt_atomic_load(&lib->shm) == NXT_UNIT_SHM_FAILED) {
        now = nxt_unit_detached_now() / 1000;

        if (now < nxt_atomic_load(&lib->shm_retry)) {
            goto plain;
        }

        nxt_atomic_store(&lib->shm_retry, now + NXT_UNIT_SHM_RETRY);
    }

#if (NXT_TESTS)
    if (plain_ok && nxt_unit_test_shm_probe_failure_count > 0) {
        nxt_unit_test_shm_probe_failure_count--;
        goto plain;
    }
#endif

    nchunks = (size + PORT_MMAP_CHUNK_SIZE - 1) / PORT_MMAP_CHUNK_SIZE;
    min_nchunks = (min_size + PORT_MMAP_CHUNK_SIZE - 1) / PORT_MMAP_CHUNK_SIZE;

    if (plain_ok) {
        min_nchunks = nchunks;
    }

    hdr = nxt_unit_mmap_get(ctx, req->response_port, &c, &nchunks,
                            min_nchunks, plain_ok, nowait);
    if (nxt_slow_path(hdr == NULL)) {
        if (plain_ok) {
            goto plain;
        }

        if (nxt_fast_path(nchunks == 0)) {
            mmap_buf->hdr = NULL;
            mmap_buf->buf.start = NULL;
            mmap_buf->buf.free = NULL;
            mmap_buf->buf.end = NULL;
            mmap_buf->free_ptr = NULL;

            return NXT_UNIT_OK;
        }

        return NXT_UNIT_ERROR;
    }

    mmap_buf->hdr = hdr;
    mmap_buf->buf.start = (char *) nxt_port_mmap_chunk_start(hdr, c);
    mmap_buf->buf.free = mmap_buf->buf.start;
    /*
     * A buffer that could have been plain gets no more room than asked for,
     * as a plain one: else nxt_unit_response_write_nb() puts body data into
     * the free rest of the chunk of the response headers, and the router
     * sends that piggyback content without compression.
     */
    mmap_buf->buf.end = mmap_buf->buf.start
                        + (plain_ok ? size
                                    : (uint32_t) nchunks * PORT_MMAP_CHUNK_SIZE);
    mmap_buf->free_ptr = NULL;
    mmap_buf->ctx_impl = nxt_container_of(ctx, nxt_unit_ctx_impl_t, ctx);

    nxt_unit_debug(ctx, "outgoing mmap allocation: (%d,%d,%d)",
                  (int) hdr->id, (int) c,
                  (int) (nchunks * PORT_MMAP_CHUNK_SIZE));

    return NXT_UNIT_OK;

plain:

    if (size > NXT_UNIT_QUEUE_PLAIN_SIZE
        && req_impl->queue_state == NXT_UNIT_REQ_UNQUEUED)
    {
        req_impl->queue_state = NXT_UNIT_REQ_SOCKET;
    }

    if (local_buf != NULL) {
        mmap_buf->free_ptr = NULL;
        mmap_buf->plain_ptr = local_buf;

    } else {
        mmap_buf->free_ptr = nxt_unit_malloc(ctx,
                                             size + sizeof(nxt_port_msg_t));
        if (nxt_slow_path(mmap_buf->free_ptr == NULL)) {
            return NXT_UNIT_ERROR;
        }

        mmap_buf->plain_ptr = mmap_buf->free_ptr;
    }

    mmap_buf->hdr = NULL;
    mmap_buf->buf.start = mmap_buf->plain_ptr + sizeof(nxt_port_msg_t);
    mmap_buf->buf.free = mmap_buf->buf.start;
    mmap_buf->buf.end = mmap_buf->buf.start + size;

    nxt_unit_debug(ctx, "outgoing plain buffer allocation: (%p, %d)",
                   mmap_buf->buf.start, (int) size);

    return NXT_UNIT_OK;
}


static int
nxt_unit_incoming_mmap(nxt_unit_ctx_t *ctx, pid_t pid, int fd)
{
    int                     rc;
    void                    *mem;
    uint32_t                id;
    nxt_queue_t             awaiting_rbuf;
    struct stat             mmap_stat;
    nxt_unit_mmap_t         *mm;
    nxt_unit_impl_t         *lib;
    nxt_port_mmap_header_t  *hdr;

    lib = nxt_container_of(ctx->unit, nxt_unit_impl_t, unit);

    nxt_unit_debug(ctx, "incoming_mmap: fd %d from process %d", fd, (int) pid);

    if (fstat(fd, &mmap_stat) == -1) {
        nxt_unit_alert(ctx, "incoming_mmap: fstat(%d) failed: %s (%d)", fd,
                       strerror(errno), errno);

        return NXT_UNIT_ERROR;
    }

    /*
     * Every chunk offset is computed against PORT_MMAP_SIZE, and only
     * PORT_MMAP_SIZE bytes are mapped.  A shorter object faults on access
     * and is refused.  A longer one is accepted: macOS rounds a shm object
     * up to a whole page, and PORT_MMAP_SIZE is not a multiple of 16 KiB.
     * The router side checks the same (nxt_port_incoming_port_mmap()).
     */
    if (nxt_slow_path(mmap_stat.st_size < (off_t) PORT_MMAP_SIZE)) {
        nxt_unit_alert(ctx, "incoming_mmap: segment size %d is less than %d",
                       (int) mmap_stat.st_size, (int) PORT_MMAP_SIZE);

        return NXT_UNIT_ERROR;
    }

    mem = mmap(NULL, PORT_MMAP_SIZE, PROT_READ | PROT_WRITE,
               MAP_SHARED, fd, 0);
    if (nxt_slow_path(mem == MAP_FAILED)) {
        nxt_unit_alert(ctx, "incoming_mmap: mmap() failed: %s (%d)",
                       strerror(errno), errno);

        return NXT_UNIT_ERROR;
    }

    hdr = mem;

    if (nxt_slow_path(hdr->src_pid != pid)) {

        nxt_unit_alert(ctx, "incoming_mmap: unexpected pid in mmap header "
                       "detected: %d != %d or %d != %d", (int) hdr->src_pid,
                       (int) pid, (int) hdr->dst_pid, (int) lib->pid);

        munmap(mem, PORT_MMAP_SIZE);

        return NXT_UNIT_ERROR;
    }

    /*
     * The segment id lives in memory the sender keeps mapped writable: read
     * it once and use only the copy.  It indexes lib->incoming, which
     * nxt_unit_mmap_at() grows to fit and which refuses an id past
     * NXT_PORT_MMAPS_MAX.
     */
    id = hdr->id;

    nxt_queue_init(&awaiting_rbuf);

    pthread_mutex_lock(&lib->incoming.mutex);

    mm = nxt_unit_mmap_at(&lib->incoming, id);
    if (nxt_slow_path(mm == NULL)) {
        nxt_unit_alert(ctx, "incoming_mmap: failed to add to incoming array");

        munmap(mem, PORT_MMAP_SIZE);

        rc = NXT_UNIT_ERROR;

    } else if (nxt_slow_path(mm->hdr != NULL)) {
        /*
         * A duplicate id: buffers may point into the segment already
         * there, so it stays and the new mapping goes.
         */
        nxt_unit_warn(ctx, "incoming_mmap: duplicate segment id %"PRIu32,
                      id);

        munmap(mem, PORT_MMAP_SIZE);

        rc = NXT_UNIT_OK;

    } else {
        mm->hdr = hdr;

        hdr->sent_over = 0xFFFFu;

        nxt_unit_take_awaiting_rbufs(&awaiting_rbuf, mm);

        rc = NXT_UNIT_OK;
    }

    pthread_mutex_unlock(&lib->incoming.mutex);

    nxt_unit_unpark_rbufs(ctx, &awaiting_rbuf);

    return rc;
}


/*
 * Hands the read buffers parked on a segment back to their contexts as
 * pending, so each context reads its message again.  A parked buffer was
 * read before everything in the pending_rbuf of its context, so it goes to
 * the head.  The list is walked from its tail, so the buffers of one
 * context keep their order.  Walked from the head, they were replayed in
 * reverse.  With the ordering in nxt_unit_process_read_msg(), a context has
 * one parked buffer at most, except through nxt_unit_run_shared() and
 * nxt_unit_dequeue_request(); the tail walk keeps the order there.
 */

static void
nxt_unit_unpark_rbufs(nxt_unit_ctx_t *ctx, nxt_queue_t *awaiting_rbuf)
{
    nxt_unit_port_t      *port;
    nxt_queue_link_t     *lnk, *prev;
    nxt_unit_ctx_impl_t  *ctx_impl;
    nxt_unit_read_buf_t  *rbuf;

    for (lnk = nxt_queue_last(awaiting_rbuf);
         lnk != nxt_queue_head(awaiting_rbuf);
         lnk = prev)
    {
        prev = nxt_queue_prev(lnk);

        rbuf = nxt_queue_link_data(lnk, nxt_unit_read_buf_t, link);
        ctx_impl = rbuf->ctx_impl;

        pthread_mutex_lock(&ctx_impl->mutex);

        nxt_queue_insert_head(&ctx_impl->pending_rbuf, &rbuf->link);

        nxt_atomic_fetch_add(&ctx_impl->parked, -1);

        port = (ctx == &ctx_impl->ctx) ? NULL : ctx_impl->read_port;

        if (port != NULL) {
            nxt_unit_port_use(port);
        }

        pthread_mutex_unlock(&ctx_impl->mutex);

        nxt_atomic_fetch_add(&ctx_impl->wait_items, -1);

        /*
         * The last use of ctx_impl: nxt_unit_ctx_free() may free it now.
         * The wake-up below runs after that, so it uses the port
         * reference, and nxt_unit_ctx_free() does not wait for it.
         */
        nxt_atomic_fetch_add(&ctx_impl->unparking, -1);

        if (port != NULL) {
            nxt_unit_awake_port(ctx, port);
            nxt_unit_port_release(port);
        }
    }
}


/*
 * Moves the read buffers parked on "mm" to "awaiting_rbuf", for
 * nxt_unit_unpark_rbufs().  The caller holds the mutex of the mmaps.  Each
 * buffer counts in "unparking" of its context until it is unparked, and the
 * count is what lets nxt_unit_ctx_free() wait for them.
 */

static void
nxt_unit_take_awaiting_rbufs(nxt_queue_t *awaiting_rbuf, nxt_unit_mmap_t *mm)
{
    nxt_unit_read_buf_t  *rbuf;

    nxt_queue_each(rbuf, &mm->awaiting_rbuf, nxt_unit_read_buf_t, link) {

        nxt_atomic_fetch_add(&rbuf->ctx_impl->unparking, 1);

    } nxt_queue_loop;

    /*
     * "awaiting_rbuf" is never the list of "mm" itself, and nxt_queue_add()
     * would corrupt the list if it were: it would stitch the head to
     * itself.  So a future caller that passes one list twice, or passes the
     * list of "mm", fails here instead of walking a broken list later.
     */

    if (nxt_slow_path(awaiting_rbuf == &mm->awaiting_rbuf)) {
        return;
    }

    nxt_queue_add(awaiting_rbuf, &mm->awaiting_rbuf);
    nxt_queue_init(&mm->awaiting_rbuf);
}


/*
 * Whether "rbuf" is on the list of "mm".  The caller holds the mutex of the
 * mmaps.  Only the address is compared: rbuf can be released already.
 */

static int
nxt_unit_rbuf_is_parked(nxt_unit_mmap_t *mm, nxt_unit_read_buf_t *rbuf)
{
    nxt_queue_link_t  *lnk;

    for (lnk = nxt_queue_first(&mm->awaiting_rbuf);
         lnk != nxt_queue_tail(&mm->awaiting_rbuf);
         lnk = nxt_queue_next(lnk))
    {
        if (lnk == &rbuf->link) {
            return 1;
        }
    }

    return 0;
}


/*
 * The router refused a GET_MMAP (nxt_router_get_mmap_handler()): the
 * segment is not known to it, or this process is no longer of an
 * application.  Its RPC_ERROR does not name the segment, and it comes to
 * the port of the context that asked.  The first buffer on the list of a
 * segment asked for it, so the refusal is about the buffers of this context
 * that are first.  No answer brings the segment, and asking again gets the
 * same answer.  So each of these messages is dropped, and the router is told
 * of a dropped request, as when the message cannot be read at all.  Before,
 * the answer was ignored: the buffer stayed parked, and the context read no
 * request after it and never quit gracefully.
 *
 * The buffers behind them go back to their contexts, which ask themselves,
 * as in nxt_unit_check_rbuf_mmap().  With more than one segment asked for,
 * which is possible only through nxt_unit_run_shared() and
 * nxt_unit_dequeue_request(), the messages of all of them are dropped.
 *
 * NXT_UNIT_ERROR means that this context asked for no segment.
 */

static int
nxt_unit_process_mmap_refused(nxt_unit_ctx_t *ctx)
{
    int                  fd[2];
    uint32_t             id;
    nxt_queue_t          others, refused;
    nxt_port_msg_t       *port_msg;
    nxt_unit_impl_t      *lib;
    nxt_unit_mmap_t      *mm;
    nxt_queue_link_t     *lnk;
    nxt_unit_recv_msg_t  recv_msg;
    nxt_unit_ctx_impl_t  *ctx_impl;
    nxt_unit_read_buf_t  *rbuf;

    lib = nxt_container_of(ctx->unit, nxt_unit_impl_t, unit);
    ctx_impl = nxt_container_of(ctx, nxt_unit_ctx_impl_t, ctx);

    if (nxt_atomic_load(&ctx_impl->parked) == 0) {
        return NXT_UNIT_ERROR;
    }

    nxt_queue_init(&others);
    nxt_queue_init(&refused);

    pthread_mutex_lock(&lib->incoming.mutex);

    for (id = 0; id < lib->incoming.size; id++) {
        mm = &lib->incoming.elts[id];

        if (nxt_queue_is_empty(&mm->awaiting_rbuf)) {
            continue;
        }

        lnk = nxt_queue_first(&mm->awaiting_rbuf);
        rbuf = nxt_queue_link_data(lnk, nxt_unit_read_buf_t, link);

        if (rbuf->ctx_impl != ctx_impl) {
            continue;
        }

        nxt_unit_warn(ctx, "mmap segment %"PRIu32" refused by the router, "
                      "the message that waits for it is dropped", id);

        nxt_queue_remove(lnk);
        nxt_queue_insert_tail(&refused, lnk);

        nxt_unit_take_awaiting_rbufs(&others, mm);
    }

    pthread_mutex_unlock(&lib->incoming.mutex);

    if (nxt_queue_is_empty(&refused)) {
        return NXT_UNIT_ERROR;
    }

    nxt_queue_each(rbuf, &refused, nxt_unit_read_buf_t, link) {

        nxt_queue_remove(&rbuf->link);

        port_msg = (nxt_port_msg_t *) rbuf->buf;

        if (port_msg->type == _NXT_PORT_MSG_REQ_HEADERS) {
            recv_msg.stream = port_msg->stream;
            recv_msg.pid = port_msg->pid;
            recv_msg.reply_port = port_msg->reply_port;

            nxt_unit_req_headers_fail(ctx, &recv_msg);

        } else if (port_msg->type == _NXT_PORT_MSG_REQ_BODY
                   || port_msg->type == _NXT_PORT_MSG_WEBSOCKET)
        {
            nxt_unit_request_msg_lost(ctx, port_msg);
        }

        fd[0] = -1;
        fd[1] = -1;

        (void) nxt_socket_msg_oob_get_fds(&rbuf->oob, fd);

        if (fd[0] != -1) {
            nxt_unit_close(fd[0]);
        }

        if (fd[1] != -1) {
            nxt_unit_close(fd[1]);
        }

        nxt_unit_read_buf_release(ctx, rbuf);

        nxt_atomic_fetch_add(&ctx_impl->parked, -1);
        nxt_atomic_fetch_add(&ctx_impl->wait_items, -1);

    } nxt_queue_loop;

    nxt_unit_unpark_rbufs(ctx, &others);

    /* As after a pending message: a graceful quit may wait for this. */

    if (!ctx_impl->ready) {
        nxt_unit_quit(ctx, NXT_QUIT_GRACEFUL);
    }

    return NXT_UNIT_OK;
}


/*
 * The body or a websocket frame of a request was dropped.  The request
 * cannot go on: its handler waits for the body for ever, or the frames
 * after the lost one are out of sequence.  It also holds off a graceful
 * quit.  So the request ends here, as an active request does in
 * nxt_unit_quit().  An application without a data handler has not seen a
 * request that waits for its body, so its close handler is not called.
 */

static void
nxt_unit_request_msg_lost(nxt_unit_ctx_t *ctx, nxt_port_msg_t *port_msg)
{
    nxt_unit_impl_t          *lib;
    nxt_unit_callbacks_t     *cb;
    nxt_unit_request_info_t  *req;

    req = nxt_unit_request_hash_find(ctx, port_msg->stream, 1);
    if (req == NULL) {
        return;
    }

    lib = nxt_container_of(ctx->unit, nxt_unit_impl_t, unit);
    cb = &lib->callbacks;

    nxt_unit_req_warn(req, "a message of the request was dropped, the "
                      "request is closed");

    if (cb->close_handler != NULL
        && (port_msg->type == _NXT_PORT_MSG_WEBSOCKET
            || cb->data_handler != NULL))
    {
        cb->close_handler(req);

    } else {
        nxt_unit_request_done(req, NXT_UNIT_ERROR);
    }
}


static void
nxt_unit_awake_ctx(nxt_unit_ctx_t *ctx, nxt_unit_ctx_impl_t *ctx_impl)
{
    if (nxt_fast_path(ctx == &ctx_impl->ctx)) {
        return;
    }

    nxt_unit_awake_port(ctx, ctx_impl->read_port);
}


static void
nxt_unit_awake_port(nxt_unit_ctx_t *ctx, nxt_unit_port_t *port)
{
    nxt_port_msg_t  msg;

    if (nxt_slow_path(port == NULL || port->out_fd == -1)) {
        nxt_unit_alert(ctx, "target context read_port is NULL or not writable");

        return;
    }

    memset(&msg, 0, sizeof(nxt_port_msg_t));

    msg.type = _NXT_PORT_MSG_RPC_READY;

    /*
     * This is a wake-up, not data, and the caller is often the thread that
     * frees a context and must make progress: if the target stopped reading,
     * its socket is full, and a blocking send here hangs the worker at quit
     * (issue 663).  So it is sent with MSG_DONTWAIT, and a port_send callback
     * gets that through nxt_unit_port_send_flags(); the target is already
     * readable when its socket is full, so the nudge is not needed then.  The
     * port reference stays held by the caller for the lifetime of this call.
     */
    (void) nxt_unit_port_send_impl(ctx, port, &msg, sizeof(msg), NULL, 1,
                                   NULL, MSG_DONTWAIT);
}


static int
nxt_unit_mmaps_init(nxt_unit_mmaps_t *mmaps)
{
    mmaps->size = 0;
    mmaps->cap = 0;
    mmaps->dead = 0;
    mmaps->elts = NULL;
    mmaps->allocated_chunks = 0;

    return pthread_mutex_init(&mmaps->mutex, NULL);
}


nxt_inline void
nxt_unit_process_use(nxt_unit_process_t *process)
{
    nxt_atomic_fetch_add(&process->use_count, 1);
}


nxt_inline void
nxt_unit_process_release(nxt_unit_process_t *process)
{
    long c;

    c = nxt_atomic_fetch_add(&process->use_count, -1);

    if (c == 1) {
        nxt_unit_debug(NULL, "destroy process #%d", (int) process->pid);

        nxt_unit_free(NULL, process);
    }
}


static void
nxt_unit_mmaps_destroy(nxt_unit_mmaps_t *mmaps)
{
    nxt_unit_mmap_t  *mm, *end;

    if (mmaps->elts != NULL) {
        end = mmaps->elts + mmaps->size;

        for (mm = mmaps->elts; mm < end; mm++) {
            munmap(mm->hdr, PORT_MMAP_SIZE);
        }

        nxt_unit_free(NULL, mmaps->elts);
    }

    pthread_mutex_destroy(&mmaps->mutex);
}


static int
nxt_unit_check_rbuf_mmap(nxt_unit_ctx_t *ctx, nxt_unit_mmaps_t *mmaps,
    pid_t pid, uint32_t id, nxt_port_mmap_header_t **hdr,
    nxt_unit_read_buf_t *rbuf)
{
    int                  res, need_rbuf;
    nxt_atomic_t         parked;
    nxt_queue_t          awaiting_rbuf;
    nxt_unit_mmap_t      *mm;
    nxt_unit_ctx_impl_t  *ctx_impl;

    mm = nxt_unit_mmap_at(mmaps, id);
    if (nxt_slow_path(mm == NULL)) {
        nxt_unit_alert(ctx, "failed to allocate mmap");

        pthread_mutex_unlock(&mmaps->mutex);

        *hdr = NULL;

        return NXT_UNIT_ERROR;
    }

    *hdr = mm->hdr;

    if (nxt_fast_path(*hdr != NULL)) {
        return NXT_UNIT_OK;
    }

    need_rbuf = nxt_queue_is_empty(&mm->awaiting_rbuf);

    nxt_queue_insert_tail(&mm->awaiting_rbuf, &rbuf->link);

    /* Before the unlock: nxt_unit_unpark_rbufs() can take rbuf after it. */
    parked = nxt_atomic_fetch_add(&rbuf->ctx_impl->parked, 1);

    pthread_mutex_unlock(&mmaps->mutex);

    ctx_impl = nxt_container_of(ctx, nxt_unit_ctx_impl_t, ctx);

    nxt_atomic_fetch_add(&ctx_impl->wait_items, 1);

    if (need_rbuf) {
        /*
         * The first buffer parked on this segment: the context reads
         * nothing until the segment arrives (the parked count gates
         * nxt_unit_process_read_msg()), so this line and the one in
         * nxt_unit_process_read_msg() say whether a connection that went
         * quiet is waiting for a segment or for something else.
         */
        nxt_unit_log(ctx, NXT_UNIT_LOG_INFO, "the first read buffer waits "
                     "for mmap segment %u of port %d, reading paused, %u "
                     "parked", (unsigned) id, (int) pid, (unsigned) parked + 1);

        res = nxt_unit_get_mmap(ctx, pid, id);
        if (nxt_slow_path(res == NXT_UNIT_ERROR)) {
            /*
             * The caller releases rbuf on ERROR, so take it back off the
             * wait queue first -- unless the segment arrived meanwhile and
             * nxt_unit_incoming_mmap() already took it, in which case it
             * is pending and still ours to wait on.  Another thread of
             * this context can also have read a refusal meanwhile (the Go
             * module reads the shared port and the port of the context on
             * different threads): nxt_unit_process_mmap_refused() then
             * dropped and released rbuf, and told the router.  So rbuf is
             * taken only when it is still on the list.
             *
             * Buffers other contexts parked behind this one did not ask
             * for the segment themselves and nobody will ask for it now,
             * so they go back to their contexts: the next read asks again.
             */
            nxt_queue_init(&awaiting_rbuf);

            pthread_mutex_lock(&mmaps->mutex);

            /*
             * Not the "mm" of nxt_unit_mmap_at() above: that call can grow
             * the array, which now always moves it, so "mm" may be a freed
             * element by the time the mutex is held again.  Read the slot
             * afresh from the array.
             */

            if (mmaps->elts[id].hdr == NULL
                && nxt_unit_rbuf_is_parked(&mmaps->elts[id], rbuf))
            {
                nxt_queue_remove(&rbuf->link);
                res = NXT_UNIT_ERROR;

                nxt_unit_take_awaiting_rbufs(&awaiting_rbuf, &mmaps->elts[id]);

            } else {
                res = NXT_UNIT_AGAIN;
            }

            pthread_mutex_unlock(&mmaps->mutex);

            if (res == NXT_UNIT_ERROR) {
                nxt_atomic_fetch_add(&ctx_impl->wait_items, -1);
                nxt_atomic_fetch_add(&rbuf->ctx_impl->parked, -1);

                nxt_unit_unpark_rbufs(ctx, &awaiting_rbuf);
            }

            return res;
        }
    }

    return NXT_UNIT_AGAIN;
}


/*
 * The payload of an mmap message is an array of nxt_port_mmap_msg_t written
 * by the router.  It is walked with nxt_span_copy(): a payload that is not a
 * whole number of records -- a partial tail -- is refused as a whole before
 * anything is allocated, instead of its last "record" being read past the
 * end of the message.  Each record is copied out before use, and every
 * field is bounds-checked before it reaches an index or pointer arithmetic:
 * mmap_id by nxt_unit_mmap_at(), which refuses an id past NXT_PORT_MMAPS_MAX
 * (see there), chunk_id and size by nxt_port_mmap_chunk_range_valid().
 */

static int
nxt_unit_mmap_read(nxt_unit_ctx_t *ctx, nxt_unit_recv_msg_t *recv_msg,
    nxt_unit_read_buf_t *rbuf)
{
    int                     res;
    void                    *start;
    size_t                  nchunks;
    uint32_t                size;
    nxt_bool_t              first;
    nxt_span_t              span;
    nxt_unit_impl_t         *lib;
    nxt_unit_mmaps_t        *mmaps;
    nxt_unit_mmap_buf_t     *b, **incoming_tail;
    nxt_port_mmap_msg_t     mmap_msg;
    nxt_port_mmap_header_t  *hdr;

    if (nxt_slow_path(recv_msg->size < sizeof(nxt_port_mmap_msg_t))) {
        nxt_unit_warn(ctx, "#%"PRIu32": mmap_read: too small message (%d)",
                      recv_msg->stream, (int) recv_msg->size);

        return NXT_UNIT_ERROR;
    }

    if (nxt_slow_path(recv_msg->size % sizeof(nxt_port_mmap_msg_t) != 0)) {
        nxt_unit_alert(ctx, "#%"PRIu32": mmap_read: message size %d is not "
                       "a whole number of mmap records",
                       recv_msg->stream, (int) recv_msg->size);

        return NXT_UNIT_ERROR;
    }

    incoming_tail = &recv_msg->incoming_buf;

    /* Allocating buffer structures, one per whole record. */
    for (size = 0;
         size < recv_msg->size;
         size += sizeof(nxt_port_mmap_msg_t))
    {
        b = nxt_unit_mmap_buf_get(ctx);
        if (nxt_slow_path(b == NULL)) {
            nxt_unit_warn(ctx, "#%"PRIu32": mmap_read: failed to allocate buf",
                          recv_msg->stream);

            while (recv_msg->incoming_buf != NULL) {
                nxt_unit_mmap_buf_release(recv_msg->incoming_buf);
            }

            return NXT_UNIT_ERROR;
        }

        nxt_unit_mmap_buf_insert(incoming_tail, b);
        incoming_tail = &b->next;
    }

    b = recv_msg->incoming_buf;
    first = 1;

    nxt_span_init(&span, recv_msg->start,
                  nxt_pointer_to(recv_msg->start, recv_msg->size));

    lib = nxt_container_of(ctx->unit, nxt_unit_impl_t, unit);

    mmaps = &lib->incoming;

    pthread_mutex_lock(&mmaps->mutex);

    while (nxt_span_copy(&span, &mmap_msg, sizeof(nxt_port_mmap_msg_t)) == 0) {

        res = nxt_unit_check_rbuf_mmap(ctx, mmaps,
                                       recv_msg->pid, mmap_msg.mmap_id,
                                       &hdr, rbuf);

        if (nxt_slow_path(res != NXT_UNIT_OK)) {
            while (recv_msg->incoming_buf != NULL) {
                nxt_unit_mmap_buf_release(recv_msg->incoming_buf);
            }

            return res;
        }

        /*
         * mmap_msg fields originate from the router; reject offsets that
         * would point outside the mapped data area before they reach the
         * pointer arithmetic below.
         */
        if (nxt_slow_path(!nxt_port_mmap_chunk_range_valid(mmap_msg.chunk_id,
                                                           mmap_msg.size,
                                                           &nchunks)))
        {
            nxt_unit_alert(ctx, "#%"PRIu32": mmap_read: invalid mmap message: "
                           "chunk_id %"PRIu32", size %"PRIu32
                           " (chunks %zu, max %d)",
                           recv_msg->stream, mmap_msg.chunk_id,
                           mmap_msg.size, nchunks, PORT_MMAP_CHUNK_COUNT);

            goto invalid;
        }

        start = nxt_port_mmap_chunk_start(hdr, mmap_msg.chunk_id);
        size = mmap_msg.size;

        if (first) {
            recv_msg->start = start;
            recv_msg->size = size;
            first = 0;
        }

        b->buf.start = start;
        b->buf.free = start;
        b->buf.end = b->buf.start + size;
        b->hdr = hdr;

        b = b->next;

        nxt_unit_debug(ctx, "#%"PRIu32": mmap_read: [%p,%d] %d->%d,(%d,%d,%d)",
                       recv_msg->stream,
                       start, (int) size,
                       (int) hdr->src_pid, (int) hdr->dst_pid,
                       (int) hdr->id, (int) mmap_msg.chunk_id,
                       (int) mmap_msg.size);
    }

    pthread_mutex_unlock(&mmaps->mutex);

    return NXT_UNIT_OK;

invalid:

    pthread_mutex_unlock(&mmaps->mutex);

    /*
     * Entries before the rejected one are already populated, and this
     * message is dropped rather than retried, so their chunks have to be
     * marked free as well: nxt_unit_mmap_buf_release() alone would recycle
     * the wrappers and leave the chunks busy in the peer's segment for good.
     * Entries not reached yet have a NULL hdr and are skipped by
     * nxt_unit_free_outgoing_buf().
     */
    while (recv_msg->incoming_buf != NULL) {
        nxt_unit_mmap_buf_free(recv_msg->incoming_buf);
    }

    return NXT_UNIT_ERROR;
}


static int
nxt_unit_get_mmap(nxt_unit_ctx_t *ctx, pid_t pid, uint32_t id)
{
    ssize_t              res;
    nxt_unit_impl_t      *lib;
    nxt_unit_ctx_impl_t  *ctx_impl;

    struct {
        nxt_port_msg_t           msg;
        nxt_port_msg_get_mmap_t  get_mmap;
    } m;

    lib = nxt_container_of(ctx->unit, nxt_unit_impl_t, unit);
    ctx_impl = nxt_container_of(ctx, nxt_unit_ctx_impl_t, ctx);

    memset(&m.msg, 0, sizeof(nxt_port_msg_t));

    m.msg.pid = lib->pid;
    m.msg.reply_port = ctx_impl->read_port->id.id;
    m.msg.type = _NXT_PORT_MSG_GET_MMAP;

    m.get_mmap.id = id;

    nxt_unit_debug(ctx, "get_mmap: %d %d", (int) pid, (int) id);

    res = nxt_unit_port_send(ctx, lib->router_port, &m, sizeof(m), NULL);
    if (nxt_slow_path(res != sizeof(m))) {
        return NXT_UNIT_ERROR;
    }

    return NXT_UNIT_OK;
}


static void
nxt_unit_mmap_release(nxt_unit_ctx_t *ctx, nxt_port_mmap_header_t *hdr,
    void *start, uint32_t size)
{
    int              freed_chunks;
    u_char           *p, *end;
    nxt_chunk_id_t   c;
    nxt_unit_impl_t  *lib;

#if (NXT_DEBUG)
    memset(start, 0xA5, size);
#endif

    p = start;
    end = p + size;
    c = nxt_port_mmap_chunk_id(hdr, p);
    freed_chunks = 0;

    while (p < end) {
        nxt_port_mmap_set_chunk_free(hdr->free_map, c);

        p += PORT_MMAP_CHUNK_SIZE;
        c++;
        freed_chunks++;
    }

    lib = nxt_container_of(ctx->unit, nxt_unit_impl_t, unit);

    if (hdr->src_pid == lib->pid && freed_chunks != 0) {
        nxt_atomic_fetch_add(&lib->outgoing.allocated_chunks, -freed_chunks);

        nxt_unit_debug(ctx, "allocated_chunks %d",
                       (int) nxt_atomic_load(&lib->outgoing.allocated_chunks));
    }

    if (hdr->dst_pid == lib->pid
        && freed_chunks != 0
        && nxt_atomic_cmp_set(&hdr->oosm, 1, 0))
    {
        nxt_unit_send_shm_ack(ctx, hdr->src_pid);
    }
}


static int
nxt_unit_send_shm_ack(nxt_unit_ctx_t *ctx, pid_t pid)
{
    ssize_t          res;
    nxt_port_msg_t   msg;
    nxt_unit_impl_t  *lib;

    lib = nxt_container_of(ctx->unit, nxt_unit_impl_t, unit);

    msg.stream = 0;
    msg.pid = lib->pid;
    msg.reply_port = 0;
    msg.type = _NXT_PORT_MSG_SHM_ACK;
    msg.last = 0;
    msg.mmap = 0;
    msg.nf = 0;
    msg.mf = 0;

    res = nxt_unit_port_send(ctx, lib->router_port, &msg, sizeof(msg), NULL);
    if (nxt_slow_path(res != sizeof(msg))) {
        return NXT_UNIT_ERROR;
    }

    return NXT_UNIT_OK;
}


static nxt_int_t
nxt_unit_lvlhsh_pid_test(nxt_lvlhsh_query_t *lhq, void *data)
{
    nxt_process_t  *process;

    process = data;

    if (lhq->key.length == sizeof(pid_t)
        && *(pid_t *) lhq->key.start == process->pid)
    {
        return NXT_OK;
    }

    return NXT_DECLINED;
}


static const nxt_lvlhsh_proto_t  lvlhsh_processes_proto  nxt_aligned(64) = {
    NXT_LVLHSH_DEFAULT,
    nxt_unit_lvlhsh_pid_test,
    nxt_unit_lvlhsh_alloc,
    nxt_unit_lvlhsh_free,
};


static inline void
nxt_unit_process_lhq_pid(nxt_lvlhsh_query_t *lhq, pid_t *pid)
{
    lhq->key_hash = nxt_murmur_hash2(pid, sizeof(*pid));
    lhq->key.length = sizeof(*pid);
    lhq->key.start = (u_char *) pid;
    lhq->proto = &lvlhsh_processes_proto;
    lhq->pool = NULL;
}


static nxt_unit_process_t *
nxt_unit_process_get(nxt_unit_ctx_t *ctx, pid_t pid)
{
    nxt_unit_impl_t     *lib;
    nxt_unit_process_t  *process;
    nxt_lvlhsh_query_t  lhq;

    lib = nxt_container_of(ctx->unit, nxt_unit_impl_t, unit);

    nxt_unit_process_lhq_pid(&lhq, &pid);

    if (nxt_lvlhsh_find(&lib->processes, &lhq) == NXT_OK) {
        process = lhq.value;
        nxt_unit_process_use(process);

        return process;
    }

    process = nxt_unit_malloc(ctx, sizeof(nxt_unit_process_t));
    if (nxt_slow_path(process == NULL)) {
        nxt_unit_alert(ctx, "failed to allocate process for #%d", (int) pid);

        return NULL;
    }

    process->pid = pid;
    process->use_count = 2;
    process->next_port_id = 0;
    process->lib = lib;

    nxt_queue_init(&process->ports);

    lhq.replace = 0;
    lhq.value = process;

    switch (nxt_lvlhsh_insert(&lib->processes, &lhq)) {

    case NXT_OK:
        break;

    default:
        nxt_unit_alert(ctx, "process %d insert failed", (int) pid);

        nxt_unit_free(ctx, process);
        process = NULL;
        break;
    }

    return process;
}


static nxt_unit_process_t *
nxt_unit_process_find(nxt_unit_impl_t *lib, pid_t pid, int remove)
{
    int                 rc;
    nxt_lvlhsh_query_t  lhq;

    nxt_unit_process_lhq_pid(&lhq, &pid);

    if (remove) {
        rc = nxt_lvlhsh_delete(&lib->processes, &lhq);

    } else {
        rc = nxt_lvlhsh_find(&lib->processes, &lhq);
    }

    if (rc == NXT_OK) {
        if (!remove) {
            nxt_unit_process_use(lhq.value);
        }

        return lhq.value;
    }

    return NULL;
}


static nxt_unit_process_t *
nxt_unit_process_pop_first(nxt_unit_impl_t *lib)
{
    return nxt_lvlhsh_retrieve(&lib->processes, &lvlhsh_processes_proto, NULL);
}


int
nxt_unit_run(nxt_unit_ctx_t *ctx)
{
    int                  rc;
    nxt_unit_ctx_impl_t  *ctx_impl;

    nxt_unit_ctx_use(ctx);

    ctx_impl = nxt_container_of(ctx, nxt_unit_ctx_impl_t, ctx);

    rc = NXT_UNIT_OK;

    while (nxt_fast_path(ctx_impl->online)) {
        rc = nxt_unit_run_once_impl(ctx);

        if (nxt_slow_path(rc == NXT_UNIT_ERROR)) {
            nxt_unit_quit(ctx, NXT_QUIT_NORMAL);
            break;
        }

        /*
         * A read that returned no message because the context went offline
         * ends the loop the same way a QUIT message does, so report it the
         * same way: callers exit the process with this code.
         */

        if (nxt_slow_path(rc == NXT_UNIT_AGAIN && !ctx_impl->online)) {
            rc = NXT_UNIT_OK;
            break;
        }
    }

    nxt_unit_ctx_release(ctx);

    return rc;
}


int
nxt_unit_run_once(nxt_unit_ctx_t *ctx)
{
    int  rc;

    nxt_unit_ctx_use(ctx);

    rc = nxt_unit_run_once_impl(ctx);

    nxt_unit_ctx_release(ctx);

    return rc;
}


static int
nxt_unit_run_once_impl(nxt_unit_ctx_t *ctx)
{
    int                  rc;
    uint8_t              claimed;
    nxt_unit_read_buf_t  *rbuf;

    rbuf = nxt_unit_read_buf_get(ctx);
    if (nxt_slow_path(rbuf == NULL)) {
        return NXT_UNIT_ERROR;
    }

    rc = nxt_unit_read_buf(ctx, rbuf);
    if (nxt_slow_path(rc != NXT_UNIT_OK)) {
        nxt_unit_read_buf_release(ctx, rbuf);

        return rc;
    }

    claimed = rbuf->claimed;

    rc = nxt_unit_process_read_msg(ctx, rbuf);

    /*
     * The request is in active_req now, or its buffer is in pending_rbuf.
     * Both hold off a graceful quit.
     */
    if (nxt_slow_path(claimed)) {
        nxt_unit_claim_done(ctx);
    }

    if (nxt_slow_path(rc == NXT_UNIT_ERROR)) {
        return NXT_UNIT_ERROR;
    }

    rc = nxt_unit_process_pending_rbuf(ctx);
    if (nxt_slow_path(rc == NXT_UNIT_ERROR)) {
        return NXT_UNIT_ERROR;
    }

    nxt_unit_process_ready_req(ctx);

    /*
     * A message was read; ask for another call, as
     * nxt_unit_process_port_msg_impl() does.  NXT_UNIT_AGAIN from the
     * pending messages only means that one was parked again, and an
     * embedder with its own event loop takes it as "stop".
     */

    return NXT_UNIT_OK;
}


/* True if a read of the port socket returns a message at once. */

static nxt_bool_t
nxt_unit_port_socket_ready(nxt_unit_port_t *port)
{
    struct pollfd         pfd;
    nxt_unit_port_impl_t  *port_impl;

    port_impl = nxt_container_of(port, nxt_unit_port_impl_t, port);

    if (port_impl->socket_rbuf != NULL && port_impl->socket_rbuf->size > 0) {
        return 1;
    }

    pfd.fd = port->in_fd;
    pfd.events = POLLIN;
    pfd.revents = 0;

    return poll(&pfd, 1, 0) > 0 && (pfd.revents & POLLIN) != 0;
}


static int
nxt_unit_read_buf(nxt_unit_ctx_t *ctx, nxt_unit_read_buf_t *rbuf)
{
    int                   nevents, res, err, timeout;
    nxt_uint_t            nfds;
    nxt_unit_impl_t       *lib;
    nxt_unit_ctx_impl_t   *ctx_impl;
    nxt_unit_port_impl_t  *port_impl;
    struct pollfd         fds[2];

    ctx_impl = nxt_container_of(ctx, nxt_unit_ctx_impl_t, ctx);

    timeout = -1;

    if (nxt_slow_path(ctx_impl->detached_retries > 0)) {
        res = nxt_unit_ctx_detached_retry(ctx);
        if (nxt_slow_path(res != NXT_UNIT_OK)) {
            return res;
        }

        if (nxt_slow_path(!ctx_impl->online)) {
            /*
             * The retry completed a graceful quit that was deferred on the
             * detached flag, so the read port is removed.  Report "no
             * message": the caller releases the buffer and its loop stops
             * on ->online.  A receive here would wait for a message the
             * router will never send.
             */

            rbuf->size = -1;

            return NXT_UNIT_AGAIN;
        }

        if (ctx_impl->detached_retries > 0) {
            timeout = nxt_unit_detached_timeout(ctx_impl);
        }
    }

    if (timeout < 0) {
        timeout = 1000;
    }

    if (nxt_atomic_load(&ctx_impl->wait_items) > 0
        || !nxt_unit_chk_ready(ctx))
    {
        return nxt_unit_ctx_port_recv(ctx, ctx_impl->read_port, rbuf);
    }

    port_impl = nxt_container_of(ctx_impl->read_port, nxt_unit_port_impl_t,
                                 port);

    lib = nxt_container_of(ctx->unit, nxt_unit_impl_t, unit);

retry:

    if (port_impl->from_socket == 0) {
        res = nxt_unit_port_queue_recv(ctx_impl->read_port, rbuf);
        if (res == NXT_UNIT_OK) {
            if (nxt_unit_is_read_socket(rbuf)) {
                port_impl->from_socket++;

                nxt_unit_debug(ctx, "port{%d,%d} dequeue 1 read_socket %d",
                               (int) ctx_impl->read_port->id.pid,
                               (int) ctx_impl->read_port->id.id,
                               port_impl->from_socket);

            } else {
                nxt_unit_debug(ctx, "port{%d,%d} dequeue %d",
                               (int) ctx_impl->read_port->id.pid,
                               (int) ctx_impl->read_port->id.id,
                               (int) rbuf->size);

                return NXT_UNIT_OK;
            }
        }
    }

    /*
     * The READ_SOCKET marker says that a message is in the socket of the
     * context, for example a request body.  Take it before a new request:
     * while the shared queue is never empty, the poll() below is not
     * reached, and the request would wait for its body for ever.  Do not
     * wait for the message here: the router can still be about to send it.
     */
    if (port_impl->from_socket > 0
        && nxt_unit_port_socket_ready(ctx_impl->read_port))
    {
        res = nxt_unit_ctx_port_recv(ctx, ctx_impl->read_port, rbuf);
        if (res == NXT_UNIT_AGAIN) {
            goto retry;
        }

        return res;
    }

    if (nxt_fast_path(nxt_unit_chk_ready(ctx))) {
        res = nxt_unit_app_queue_recv(ctx, lib->shared_port, rbuf);
        if (res == NXT_UNIT_OK) {
            return NXT_UNIT_OK;
        }

        fds[1].fd = lib->shared_port->in_fd;
        fds[1].events = POLLIN;

        nfds = 2;

    } else {
        nfds = 1;
    }

    fds[0].fd = ctx_impl->read_port->in_fd;
    fds[0].events = POLLIN;
    fds[0].revents = 0;

    fds[1].revents = 0;

    nevents = poll(fds, nfds, timeout);

    if (nxt_slow_path(nevents == 0)) {
        if (ctx_impl->detached_retries == 0) {
            goto retry;
        }

        /* A pending FINISH retry bounded the wait; the caller retries. */
        rbuf->size = -1;

        return NXT_UNIT_AGAIN;
    }

    if (nxt_slow_path(nevents == -1)) {
        err = errno;

        if (err == EINTR) {
            goto retry;
        }

        nxt_unit_alert(ctx, "poll(%d,%d) failed: %s (%d)",
                       fds[0].fd, fds[1].fd, strerror(err), err);

        rbuf->size = -1;

        return (err == EAGAIN) ? NXT_UNIT_AGAIN : NXT_UNIT_ERROR;
    }

    nxt_unit_debug(ctx, "poll(%d,%d): %d, revents [%04X, %04X]",
                   fds[0].fd, fds[1].fd, nevents, fds[0].revents,
                   fds[1].revents);

    if ((fds[0].revents & POLLIN) != 0) {
        res = nxt_unit_ctx_port_recv(ctx, ctx_impl->read_port, rbuf);
        if (res == NXT_UNIT_AGAIN) {
            goto retry;
        }

        return res;
    }

    if ((fds[1].revents & POLLIN) != 0) {
        res = nxt_unit_shared_port_recv(ctx, lib->shared_port, rbuf);
        if (res == NXT_UNIT_AGAIN) {
            goto retry;
        }

        return res;
    }

    nxt_unit_alert(ctx, "poll(%d,%d): %d unexpected revents [%04uXi, %04uXi]",
                   fds[0].fd, fds[1].fd, nevents, fds[0].revents,
                   fds[1].revents);

    return NXT_UNIT_ERROR;
}


static int
nxt_unit_chk_ready(nxt_unit_ctx_t *ctx)
{
    nxt_unit_impl_t      *lib;
    nxt_unit_ctx_impl_t  *ctx_impl;

    ctx_impl = nxt_container_of(ctx, nxt_unit_ctx_impl_t, ctx);
    lib = nxt_container_of(ctx->unit, nxt_unit_impl_t, unit);

    return (ctx_impl->ready
            && (lib->request_limit == 0
                || nxt_atomic_load(&lib->request_count)
                   < lib->request_limit));
}


/*
 * Takes the buffers one at a time from the head, and stops while one of
 * the context is parked for a segment: the rest were read after it.  The
 * segment arrives in an MMAP message, and those are never left here
 * behind a parked buffer: nxt_unit_process_read_msg() and
 * nxt_unit_wait_shm_ack() process them at once.  Before, the whole queue
 * was taken at once, and a buffer that parked again was passed by the
 * ones after it.
 *
 * A refused GET_MMAP at the head is taken also while a buffer is parked:
 * it is the answer that the parked buffer waits for.
 * nxt_unit_wait_shm_ack() puts it there.
 */

static int
nxt_unit_process_pending_rbuf(nxt_unit_ctx_t *ctx)
{
    int                  rc, processed;
    nxt_queue_link_t     *lnk;
    nxt_unit_ctx_impl_t  *ctx_impl;
    nxt_unit_read_buf_t  *rbuf;

    ctx_impl = nxt_container_of(ctx, nxt_unit_ctx_impl_t, ctx);

    rc = NXT_UNIT_OK;
    processed = 0;

    for ( ;; ) {
        pthread_mutex_lock(&ctx_impl->mutex);

        if (nxt_queue_is_empty(&ctx_impl->pending_rbuf)) {
            pthread_mutex_unlock(&ctx_impl->mutex);

            break;
        }

        lnk = nxt_queue_first(&ctx_impl->pending_rbuf);
        rbuf = nxt_queue_link_data(lnk, nxt_unit_read_buf_t, link);

        if (nxt_atomic_load(&ctx_impl->parked) > 0
            && !nxt_unit_is_mmap_refused(rbuf))
        {
            pthread_mutex_unlock(&ctx_impl->mutex);

            break;
        }

        nxt_queue_remove(lnk);

        /*
         * A request in this buffer is in neither queue until it is
         * processed: count it, so that no other thread completes a quit.
         */
        nxt_atomic_fetch_add(&ctx_impl->claimed, 1);

        pthread_mutex_unlock(&ctx_impl->mutex);

        processed = 1;

        if (nxt_fast_path(rc != NXT_UNIT_ERROR)) {
            rc = nxt_unit_process_msg(&ctx_impl->ctx, rbuf, NULL, NULL);

        } else {
            nxt_unit_read_buf_release(ctx, rbuf);
        }

        nxt_atomic_fetch_add(&ctx_impl->claimed, -1);
    }

    if (processed && !ctx_impl->ready) {
        nxt_unit_quit(ctx, NXT_QUIT_GRACEFUL);
    }

    return rc;
}


static void
nxt_unit_process_ready_req(nxt_unit_ctx_t *ctx)
{
    int                           res, wait_body;
    nxt_queue_t                   ready_req;
    nxt_unit_impl_t               *lib;
    nxt_unit_ctx_impl_t           *ctx_impl;
    nxt_unit_request_info_t       *req;
    nxt_unit_request_info_impl_t  *req_impl;

    ctx_impl = nxt_container_of(ctx, nxt_unit_ctx_impl_t, ctx);

    pthread_mutex_lock(&ctx_impl->mutex);

    if (nxt_queue_is_empty(&ctx_impl->ready_req)) {
        pthread_mutex_unlock(&ctx_impl->mutex);

        return;
    }

    nxt_queue_init(&ready_req);

    nxt_queue_add(&ready_req, &ctx_impl->ready_req);
    nxt_queue_init(&ctx_impl->ready_req);

    pthread_mutex_unlock(&ctx_impl->mutex);

    nxt_queue_each(req_impl, &ready_req,
                   nxt_unit_request_info_impl_t, port_wait_link)
    {
        if (nxt_slow_path(!ctx_impl->online)) {
            break;
        }

        lib = nxt_container_of(ctx_impl->ctx.unit, nxt_unit_impl_t, unit);

        req = &req_impl->req;

        if (nxt_slow_path(!nxt_unit_response_port_ready(req))) {
            /* The router refused the port (nxt_unit_process_port_refused()). */
            nxt_unit_request_info_release(req);

            continue;
        }

        wait_body = req->content_length
                    > (uint64_t) (req->content_buf->end
                                  - req->content_buf->free);

        /* The hash is first, see nxt_unit_process_req_headers(). */

        if (wait_body) {
            res = nxt_unit_request_hash_add(ctx, req);
            if (nxt_slow_path(res != NXT_UNIT_OK)) {
                nxt_unit_req_warn(req, "failed to add request to hash");

                nxt_unit_request_done(req, NXT_UNIT_ERROR);

                continue;
            }

            if (lib->callbacks.data_handler == NULL) {
                nxt_unit_request_hold(req);
            }
        }

        res = nxt_unit_send_req_headers_ack(req);
        if (nxt_slow_path(res != NXT_UNIT_OK)) {
            nxt_unit_request_done(req, NXT_UNIT_ERROR);

            continue;
        }

        if (wait_body && lib->callbacks.data_handler == NULL) {
            continue;
        }

        lib->callbacks.request_handler(&req_impl->req);

        nxt_unit_ctx_detached_done(ctx);

    } nxt_queue_loop;
}


int
nxt_unit_run_ctx(nxt_unit_ctx_t *ctx)
{
    int                  rc;
    nxt_unit_read_buf_t  *rbuf;
    nxt_unit_ctx_impl_t  *ctx_impl;

    nxt_unit_ctx_use(ctx);

    ctx_impl = nxt_container_of(ctx, nxt_unit_ctx_impl_t, ctx);

    rc = NXT_UNIT_OK;

    while (nxt_fast_path(ctx_impl->online)) {
        if (nxt_slow_path(ctx_impl->detached_retries > 0)) {
            rc = nxt_unit_ctx_detached_retry(ctx);
            if (nxt_slow_path(rc != NXT_UNIT_OK)) {
                break;
            }

            /*
             * The retry may have completed a deferred graceful quit, which
             * removes the read port.  Leave with the retry's NXT_UNIT_OK,
             * before a buffer is taken; "rc" is that value.
             */

            if (nxt_slow_path(!ctx_impl->online)) {
                break;
            }
        }

        rbuf = nxt_unit_read_buf_get(ctx);
        if (nxt_slow_path(rbuf == NULL)) {
            rc = NXT_UNIT_ERROR;
            break;
        }

    retry:

        rc = nxt_unit_ctx_port_recv(ctx, ctx_impl->read_port, rbuf);
        if (rc == NXT_UNIT_AGAIN) {
            if (nxt_slow_path(!ctx_impl->online)) {
                /*
                 * Another thread ended the last request and with it the
                 * context.  In the Go module that also ends the read.
                 */
                nxt_unit_read_buf_release(ctx, rbuf);
                rc = NXT_UNIT_OK;
                break;
            }

            if (nxt_slow_path(ctx_impl->detached_retries > 0)) {
                nxt_unit_read_buf_release(ctx, rbuf);
                continue;
            }

            goto retry;
        }

        rc = nxt_unit_process_read_msg(ctx, rbuf);
        if (nxt_slow_path(rc == NXT_UNIT_ERROR)) {
            break;
        }

        rc = nxt_unit_process_pending_rbuf(ctx);
        if (nxt_slow_path(rc == NXT_UNIT_ERROR)) {
            break;
        }

        nxt_unit_process_ready_req(ctx);
    }

    nxt_unit_ctx_release(ctx);

    return rc;
}


nxt_inline int
nxt_unit_is_read_queue(nxt_unit_read_buf_t *rbuf)
{
    nxt_port_msg_t  *port_msg;

    if (nxt_fast_path(rbuf->size == (ssize_t) sizeof(nxt_port_msg_t))) {
        port_msg = (nxt_port_msg_t *) rbuf->buf;

        return port_msg->type == _NXT_PORT_MSG_READ_QUEUE;
    }

    return 0;
}


nxt_inline int
nxt_unit_is_read_socket(nxt_unit_read_buf_t *rbuf)
{
    if (nxt_fast_path(rbuf->size == 1)) {
        return rbuf->buf[0] == _NXT_PORT_MSG_READ_SOCKET;
    }

    return 0;
}


nxt_inline int
nxt_unit_is_shm_ack(nxt_unit_read_buf_t *rbuf)
{
    nxt_port_msg_t  *port_msg;

    if (nxt_fast_path(rbuf->size == (ssize_t) sizeof(nxt_port_msg_t))) {
        port_msg = (nxt_port_msg_t *) rbuf->buf;

        return port_msg->type == _NXT_PORT_MSG_SHM_ACK;
    }

    return 0;
}


nxt_inline int
nxt_unit_is_quit(nxt_unit_read_buf_t *rbuf)
{
    nxt_port_msg_t  *port_msg;

    if (nxt_fast_path(rbuf->size == (ssize_t) sizeof(nxt_port_msg_t))) {
        port_msg = (nxt_port_msg_t *) rbuf->buf;

        return port_msg->type == _NXT_PORT_MSG_QUIT;
    }

    return 0;
}


nxt_inline int
nxt_unit_is_mmap(nxt_unit_read_buf_t *rbuf)
{
    nxt_port_msg_t  *port_msg;

    if (nxt_fast_path(rbuf->size == (ssize_t) sizeof(nxt_port_msg_t))) {
        port_msg = (nxt_port_msg_t *) rbuf->buf;

        return port_msg->type == _NXT_PORT_MSG_MMAP;
    }

    return 0;
}


/*
 * The answer of the router to a refused GET_MMAP, as nxt_unit_process_msg()
 * takes it: an RPC_ERROR with stream 0 that is not the answer to a refused
 * GET_PORT.  That one carries the port.
 */

nxt_inline int
nxt_unit_is_mmap_refused(nxt_unit_read_buf_t *rbuf)
{
    nxt_port_msg_t  *port_msg;

    if (rbuf->size < (ssize_t) sizeof(nxt_port_msg_t)
        || rbuf->size == (ssize_t) (sizeof(nxt_port_msg_t)
                                    + sizeof(nxt_port_msg_get_port_t)))
    {
        return 0;
    }

    port_msg = (nxt_port_msg_t *) rbuf->buf;

    return port_msg->type == _NXT_PORT_MSG_RPC_ERROR
           && port_msg->stream == 0
           && !port_msg->mmap;
}


/*
 * A request, its body, or a websocket frame: these are processed in the
 * order the context read them.  The other messages are about the process,
 * and are processed when read.  One of them, MMAP, brings the segment that
 * a parked buffer waits for.
 */

nxt_inline int
nxt_unit_is_ordered(nxt_unit_read_buf_t *rbuf)
{
    nxt_port_msg_t  *port_msg;

    if (nxt_slow_path(rbuf->size < (ssize_t) sizeof(nxt_port_msg_t))) {
        return 0;
    }

    port_msg = (nxt_port_msg_t *) rbuf->buf;

    return port_msg->mmap
           || port_msg->type == _NXT_PORT_MSG_REQ_HEADERS
           || port_msg->type == _NXT_PORT_MSG_REQ_BODY
           || port_msg->type == _NXT_PORT_MSG_WEBSOCKET;
}


/*
 * A QUIT as nxt_runtime_port_send_quit() writes it.  It is the header and
 * one byte for the quit mode.  The byte is absent when the runtime had no
 * memory for it.
 */

nxt_inline int
nxt_unit_is_socket_quit(nxt_unit_read_buf_t *rbuf)
{
    nxt_port_msg_t  *port_msg;

    if (rbuf->size == (ssize_t) sizeof(nxt_port_msg_t)
        || rbuf->size == (ssize_t) sizeof(nxt_port_msg_t) + 1)
    {
        port_msg = (nxt_port_msg_t *) rbuf->buf;

        return port_msg->type == _NXT_PORT_MSG_QUIT && !port_msg->mmap;
    }

    return 0;
}


int
nxt_unit_run_shared(nxt_unit_ctx_t *ctx)
{
    int                  rc;
    uint8_t              claimed;
    struct timespec      ts;
    nxt_unit_impl_t      *lib;
    nxt_unit_read_buf_t  *rbuf;
    nxt_unit_ctx_impl_t  *ctx_impl;

    nxt_unit_ctx_use(ctx);

    lib = nxt_container_of(ctx->unit, nxt_unit_impl_t, unit);
    ctx_impl = nxt_container_of(ctx, nxt_unit_ctx_impl_t, ctx);
    ctx_impl->run_shared = 1;

    rc = NXT_UNIT_OK;

    while (nxt_fast_path(ctx_impl->online)) {

        /*
         * A request from the shared port also runs the application's
         * handler.  So this loop can end detached work, and the finish
         * report can fail.  Retry it here, as nxt_unit_run_ctx() does.  The
         * wait below is bounded while a retry is pending.
         */

        if (nxt_slow_path(ctx_impl->detached_retries > 0)) {
            rc = nxt_unit_ctx_detached_retry(ctx);
            if (nxt_slow_path(rc != NXT_UNIT_OK)) {
                break;
            }

            /*
             * The retry can complete a deferred graceful quit.  That
             * removes the read port.  Leave with the retry's NXT_UNIT_OK.
             */

            if (nxt_slow_path(!ctx_impl->online)) {
                break;
            }
        }

        if (nxt_slow_path(!nxt_unit_chk_ready(ctx))) {

            /*
             * No request can arrive now, so the loop ends here.  The loop
             * runs on ->online and not on nxt_unit_chk_ready() for one
             * reason: a pending retry must not be left behind here.  Both
             * causes of a false nxt_unit_chk_ready() can occur with a retry
             * pending.  The request that ended the detached work can be the
             * one that reached "request_limit".  A graceful quit deferred on
             * the detached state has already cleared ->ready.  There is no
             * descriptor to wait on, so sleep for the backoff and retry
             * above.  nxt_unit_detached_poll() does the same for a loop that
             * has one.  This goes on up to the give-up that closes the
             * worker.
             */

            if (nxt_fast_path(ctx_impl->detached_retries == 0)) {
                break;
            }

            ts.tv_sec = 0;
            ts.tv_nsec = nxt_unit_detached_timeout(ctx_impl) * 1000000L;

            (void) nanosleep(&ts, NULL);

            continue;
        }

        rbuf = nxt_unit_read_buf_get(ctx);
        if (nxt_slow_path(rbuf == NULL)) {
            rc = NXT_UNIT_ERROR;
            break;
        }

    retry:

        rc = nxt_unit_shared_port_recv(ctx, lib->shared_port, rbuf);
        if (rc == NXT_UNIT_AGAIN) {
            if (nxt_slow_path(ctx_impl->detached_retries > 0)) {
                nxt_unit_read_buf_release(ctx, rbuf);
                continue;
            }

            goto retry;
        }

        if (nxt_slow_path(rc == NXT_UNIT_ERROR)) {
            nxt_unit_read_buf_release(ctx, rbuf);
            break;
        }

        claimed = rbuf->claimed;

        rc = nxt_unit_process_msg(ctx, rbuf, NULL, NULL);

        if (nxt_slow_path(claimed)) {
            nxt_unit_claim_done(ctx);
        }

        if (nxt_slow_path(rc == NXT_UNIT_ERROR)) {
            break;
        }
    }

    nxt_unit_ctx_release(ctx);

    return rc;
}


/*
 * A counted request is in active_req now, or it failed.  At the limit the
 * context quits, after this request and those of the other threads.
 */

static void
nxt_unit_claim_done(nxt_unit_ctx_t *ctx)
{
    nxt_unit_ctx_impl_t  *ctx_impl;

    ctx_impl = nxt_container_of(ctx, nxt_unit_ctx_impl_t, ctx);

    nxt_atomic_fetch_add(&ctx_impl->claimed, -1);

    if (nxt_slow_path(!nxt_unit_chk_ready(ctx))) {
        nxt_unit_quit(ctx, NXT_QUIT_GRACEFUL);
    }
}


nxt_unit_request_info_t *
nxt_unit_dequeue_request(nxt_unit_ctx_t *ctx)
{
    int                      rc;
    uint8_t                  claimed;
    nxt_unit_impl_t          *lib;
    nxt_unit_read_buf_t      *rbuf;
    nxt_unit_request_info_t  *req;

    nxt_unit_ctx_use(ctx);

    lib = nxt_container_of(ctx->unit, nxt_unit_impl_t, unit);

    req = NULL;

    if (nxt_slow_path(!nxt_unit_chk_ready(ctx))) {
        goto done;
    }

    rbuf = nxt_unit_read_buf_get(ctx);
    if (nxt_slow_path(rbuf == NULL)) {
        goto done;
    }

    rc = nxt_unit_app_queue_recv(ctx, lib->shared_port, rbuf);
    if (rc != NXT_UNIT_OK) {
        nxt_unit_read_buf_release(ctx, rbuf);
        goto done;
    }

    claimed = rbuf->claimed;

    (void) nxt_unit_process_msg(ctx, rbuf, &req, NULL);

    if (nxt_slow_path(claimed)) {
        nxt_unit_claim_done(ctx);
    }

done:

    nxt_unit_ctx_release(ctx);

    return req;
}


int
nxt_unit_process_port_msg(nxt_unit_ctx_t *ctx, nxt_unit_port_t *port)
{
    int  rc;

    nxt_unit_ctx_impl_t  *ctx_impl;

    ctx_impl = nxt_container_of(ctx, nxt_unit_ctx_impl_t, ctx);

    nxt_unit_ctx_use(ctx);

    ctx_impl->detached_nowait = 1;
    ctx_impl->detached_idle = 0;

    rc = nxt_unit_process_port_msg_impl(ctx, port);

    ctx_impl->detached_nowait = 0;

    /*
     * A QUIT in this call runs the quit callback.  When the callback calls
     * nxt_unit_done(), the reference above is the last one, and the release
     * below frees the context.  The caller cannot know this from ctx, so
     * tell it here: NXT_UNIT_AGAIN means "nothing to schedule, stop".  An
     * offline context has no read port, so a call again has no use.
     */

    if (rc == NXT_UNIT_OK && nxt_slow_path(!ctx_impl->online)) {
        rc = NXT_UNIT_AGAIN;
    }

    nxt_unit_ctx_release(ctx);

    return rc;
}


static int
nxt_unit_process_port_msg_impl(nxt_unit_ctx_t *ctx, nxt_unit_port_t *port)
{
    int                  rc;
    uint8_t              claimed;
    uint64_t             now;
    nxt_unit_impl_t      *lib;
    nxt_unit_read_buf_t  *rbuf;
    nxt_unit_ctx_impl_t  *ctx_impl;

    lib = nxt_container_of(ctx->unit, nxt_unit_impl_t, unit);
    ctx_impl = nxt_container_of(ctx, nxt_unit_ctx_impl_t, ctx);

    /*
     * The embedder runs its own event loop, so this call is the only
     * wake-up that libunit gets.  The read loops retry from their own
     * waits.  Run the retry before anything that can return early.  If
     * not, a worker whose finish report failed stays detached in the
     * router until traffic arrives.  The backoff is a deadline and not a
     * wait, because a wait would block the embedder's loop.  A call before
     * the deadline only receives.
     */

    if (nxt_slow_path(ctx_impl->detached_retries > 0 && ctx_impl->online)) {
        now = nxt_unit_detached_now();

        if (nxt_unit_detached_delay(ctx_impl, now) > 0) {
            goto recv;
        }

        rc = nxt_unit_ctx_detached_retry(ctx);
        if (nxt_slow_path(rc != NXT_UNIT_OK)) {
            return rc;
        }

        if (ctx_impl->detached_retries > 0) {
            ctx_impl->detached_deadline = now
                                        + nxt_unit_detached_timeout(ctx_impl);
        }

        /*
         * The retry can complete a graceful quit that was deferred on the
         * detached state.  That removes the read port.  Report "no
         * message" here.  A receive would wait for a message that the
         * router will never send, and NXT_UNIT_AGAIN makes the embedder
         * stop calling.
         */

        if (nxt_slow_path(!ctx_impl->online)) {
            return NXT_UNIT_AGAIN;
        }
    }

recv:

    if (port == lib->shared_port && !nxt_unit_chk_ready(ctx)) {
        return nxt_unit_detached_wake(ctx_impl);
    }

    rbuf = nxt_unit_read_buf_get(ctx);
    if (nxt_slow_path(rbuf == NULL)) {
        return NXT_UNIT_ERROR;
    }

    if (port == lib->shared_port) {
        rc = nxt_unit_shared_port_recv(ctx, port, rbuf);

    } else {
        rc = nxt_unit_ctx_port_recv(ctx, port, rbuf);
    }

    if (rc != NXT_UNIT_OK) {
        nxt_unit_read_buf_release(ctx, rbuf);

        if (rc == NXT_UNIT_AGAIN) {
            return nxt_unit_detached_wake(ctx_impl);
        }

        return rc;
    }

    claimed = rbuf->claimed;

    rc = nxt_unit_process_read_msg(ctx, rbuf);

    if (nxt_slow_path(claimed)) {
        nxt_unit_claim_done(ctx);
    }

    if (nxt_slow_path(rc == NXT_UNIT_ERROR)) {
        return NXT_UNIT_ERROR;
    }

    rc = nxt_unit_process_pending_rbuf(ctx);
    if (nxt_slow_path(rc == NXT_UNIT_ERROR)) {
        return NXT_UNIT_ERROR;
    }

    nxt_unit_process_ready_req(ctx);

    /*
     * A message was read; ask for another call.  The next call answers
     * NXT_UNIT_AGAIN when the queue is empty.  Do not pass on the result of
     * the pending messages: NXT_UNIT_AGAIN there means that one was parked
     * again, for a segment it waits for, and it makes the embedder stop and
     * wait for the port to become readable.  But the router signals the
     * port only when its queue turns non-empty, so a queue that is still
     * full stays silent, and the MMAP reply that the parked message waits
     * for needs room in that same queue.
     */

    return NXT_UNIT_OK;
}


void
nxt_unit_done(nxt_unit_ctx_t *ctx)
{
    nxt_unit_ctx_release(ctx);
}


nxt_unit_ctx_t *
nxt_unit_ctx_alloc(nxt_unit_ctx_t *ctx, void *data)
{
    int                   rc, queue_fd;
    void                  *mem;
    nxt_unit_impl_t       *lib;
    nxt_unit_port_t       *port;
    nxt_unit_ctx_impl_t   *new_ctx;
    nxt_unit_port_impl_t  *port_impl;

    lib = nxt_container_of(ctx->unit, nxt_unit_impl_t, unit);

    new_ctx = nxt_unit_malloc(ctx, sizeof(nxt_unit_ctx_impl_t)
                                   + lib->request_data_size);
    if (nxt_slow_path(new_ctx == NULL)) {
        nxt_unit_alert(ctx, "failed to allocate context");

        return NULL;
    }

    rc = nxt_unit_ctx_init(lib, new_ctx, data);
    if (nxt_slow_path(rc != NXT_UNIT_OK)) {
        nxt_unit_free(ctx, new_ctx);

        return NULL;
    }

    queue_fd = -1;

    port = nxt_unit_create_port(&new_ctx->ctx);
    if (nxt_slow_path(port == NULL)) {
        goto fail;
    }

    new_ctx->read_port = port;

    queue_fd = nxt_unit_shm_open(&new_ctx->ctx, sizeof(nxt_port_queue_t));
    if (nxt_slow_path(queue_fd == -1)) {
        goto fail;
    }

    mem = mmap(NULL, sizeof(nxt_port_queue_t),
               PROT_READ | PROT_WRITE, MAP_SHARED, queue_fd, 0);
    if (nxt_slow_path(mem == MAP_FAILED)) {
        nxt_unit_alert(ctx, "mmap(%d) failed: %s (%d)", queue_fd,
                       strerror(errno), errno);

        goto fail;
    }

    nxt_port_queue_init(mem);

    port_impl = nxt_container_of(port, nxt_unit_port_impl_t, port);
    port_impl->queue = mem;

    rc = nxt_unit_send_port(&new_ctx->ctx, lib->router_port, port, queue_fd);
    if (nxt_slow_path(rc != NXT_UNIT_OK)) {
        goto fail;
    }

    nxt_unit_close(queue_fd);

    return &new_ctx->ctx;

fail:

    if (queue_fd != -1) {
        nxt_unit_close(queue_fd);
    }

    nxt_unit_ctx_release(&new_ctx->ctx);

    return NULL;
}


static void
nxt_unit_ctx_free(nxt_unit_ctx_impl_t *ctx_impl)
{
    nxt_unit_impl_t                  *lib;
    nxt_unit_mmap_buf_t              *mmap_buf;
    nxt_unit_read_buf_t              *rbuf;
    nxt_unit_request_info_impl_t     *req_impl;
    nxt_unit_websocket_frame_impl_t  *ws_impl;

    lib = nxt_container_of(ctx_impl->ctx.unit, nxt_unit_impl_t, unit);

    /*
     * Each request that ends below takes and drops a reference, see
     * nxt_unit_request_info_release().  It must not free the context again.
     */
    nxt_unit_ctx_use(&ctx_impl->ctx);

    nxt_unit_ctx_unpark_req(lib, ctx_impl);

    nxt_queue_each(req_impl, &ctx_impl->active_req,
                   nxt_unit_request_info_impl_t, link)
    {
        nxt_unit_req_warn(&req_impl->req, "active request on ctx free");

        nxt_unit_request_done(&req_impl->req, NXT_UNIT_ERROR);

    } nxt_queue_loop;

    nxt_unit_mmap_buf_unlink(&ctx_impl->ctx_buf[0]);
    nxt_unit_mmap_buf_unlink(&ctx_impl->ctx_buf[1]);

    while (ctx_impl->free_buf != NULL) {
        mmap_buf = ctx_impl->free_buf;
        nxt_unit_mmap_buf_unlink(mmap_buf);
        nxt_unit_free(&ctx_impl->ctx, mmap_buf);
    }

    nxt_queue_each(req_impl, &ctx_impl->free_req,
                   nxt_unit_request_info_impl_t, link)
    {
        nxt_unit_request_info_free(req_impl);

    } nxt_queue_loop;

    nxt_queue_each(ws_impl, &ctx_impl->free_ws,
                   nxt_unit_websocket_frame_impl_t, link)
    {
        nxt_unit_websocket_frame_free(&ctx_impl->ctx, ws_impl);

    } nxt_queue_loop;

    nxt_unit_ctx_free_rbufs(lib, ctx_impl);

    nxt_queue_each(rbuf, &ctx_impl->free_rbuf, nxt_unit_read_buf_t, link)
    {
        if (rbuf != &ctx_impl->ctx_read_buf) {
            nxt_unit_free(&ctx_impl->ctx, rbuf);
        }
    } nxt_queue_loop;

    pthread_mutex_destroy(&ctx_impl->mutex);

    pthread_mutex_lock(&lib->mutex);

    nxt_queue_remove(&ctx_impl->link);

    pthread_mutex_unlock(&lib->mutex);

    if (nxt_fast_path(ctx_impl->read_port != NULL)) {
        nxt_unit_remove_port(lib, NULL, &ctx_impl->read_port->id);
        nxt_unit_port_release(ctx_impl->read_port);
    }

    if (ctx_impl != &lib->main_ctx) {
        nxt_unit_free(&lib->main_ctx.ctx, ctx_impl);
    }

    nxt_unit_lib_release(lib);
}


/*
 * Frees the read buffers of a context that wait: the ones parked on a
 * segment and the ones in pending_rbuf.  A graceful quit waits for them,
 * but a non-graceful quit and the last nxt_unit_ctx_release() do not.  A
 * parked buffer stayed on the list of its segment.  When the segment came,
 * nxt_unit_unpark_rbufs() used the freed context.
 *
 * The first buffer on the list of a segment asked the router for it, and
 * the answer goes to the port of this context.  So when that buffer is of
 * this context, the buffers of other contexts behind it go back to them,
 * and they ask again, as in nxt_unit_check_rbuf_mmap().
 *
 * No thread uses this context any more, so only nxt_unit_unpark_rbufs()
 * can still change "parked" and pending_rbuf.  Without a parked buffer,
 * lib->incoming is not touched: nxt_unit_create() can free the main context
 * when lib->incoming is not initialized.
 */

static void
nxt_unit_ctx_free_rbufs(nxt_unit_impl_t *lib, nxt_unit_ctx_impl_t *ctx_impl)
{
    nxt_bool_t           first, asked;
    nxt_queue_t          others, rbufs;
    nxt_unit_mmap_t      *mm, *end;
    nxt_unit_read_buf_t  *rbuf;

    nxt_queue_init(&others);
    nxt_queue_init(&rbufs);

    if (nxt_atomic_load(&ctx_impl->parked) > 0) {
        pthread_mutex_lock(&lib->incoming.mutex);

        end = lib->incoming.elts + lib->incoming.size;

        for (mm = lib->incoming.elts; mm < end; mm++) {
            first = 1;
            asked = 0;

            nxt_queue_each(rbuf, &mm->awaiting_rbuf, nxt_unit_read_buf_t,
                           link)
            {
                if (rbuf->ctx_impl == ctx_impl) {
                    asked |= first;

                    nxt_queue_remove(&rbuf->link);
                    nxt_queue_insert_tail(&rbufs, &rbuf->link);
                }

                first = 0;

            } nxt_queue_loop;

            if (asked) {
                nxt_unit_take_awaiting_rbufs(&others, mm);
            }
        }

        pthread_mutex_unlock(&lib->incoming.mutex);

        nxt_unit_unpark_rbufs(&ctx_impl->ctx, &others);
    }

    /*
     * Another thread may still put buffers of this context in pending_rbuf.
     * The acquire load pairs with the full barrier of its decrement, so the
     * free below comes after the last access of that thread.
     */
    while (nxt_atomic_load_acquire(&ctx_impl->unparking) != 0) {
        nxt_thread_yield();
    }

    pthread_mutex_lock(&ctx_impl->mutex);

    nxt_queue_add(&rbufs, &ctx_impl->pending_rbuf);
    nxt_queue_init(&ctx_impl->pending_rbuf);

    pthread_mutex_unlock(&ctx_impl->mutex);

    nxt_queue_each(rbuf, &rbufs, nxt_unit_read_buf_t, link) {

        nxt_unit_read_buf_drop(ctx_impl, rbuf);

    } nxt_queue_loop;
}


/*
 * Frees a read buffer whose message was not processed, and closes the
 * descriptors that came with the message.
 */

static void
nxt_unit_read_buf_drop(nxt_unit_ctx_impl_t *ctx_impl, nxt_unit_read_buf_t *rbuf)
{
    int  fd[2];

    fd[0] = -1;
    fd[1] = -1;

    /* With truncated control data, fd[] still has the descriptors that came. */
    (void) nxt_socket_msg_oob_get_fds(&rbuf->oob, fd);

    if (fd[0] != -1) {
        nxt_unit_close(fd[0]);
    }

    if (fd[1] != -1) {
        nxt_unit_close(fd[1]);
    }

    if (rbuf != &ctx_impl->ctx_read_buf) {
        nxt_unit_free(&ctx_impl->ctx, rbuf);
    }
}


/* SOCK_SEQPACKET is disabled to test SOCK_DGRAM on all platforms. */
#if (0 || NXT_HAVE_AF_UNIX_SOCK_SEQPACKET)
#define NXT_UNIX_SOCKET  SOCK_SEQPACKET
#else
#define NXT_UNIX_SOCKET  SOCK_DGRAM
#endif


void
nxt_unit_port_id_init(nxt_unit_port_id_t *port_id, pid_t pid, uint16_t id)
{
    nxt_unit_port_hash_id_t  port_hash_id;

    port_hash_id.pid = pid;
    port_hash_id.id = id;

    port_id->pid = pid;
    port_id->hash = nxt_murmur_hash2(&port_hash_id, sizeof(port_hash_id));
    port_id->id = id;
}


#if (NXT_TESTS)
static unsigned int  nxt_unit_test_passcred_fail_at;
static int           nxt_unit_test_passcred_fds[2] = { -1, -1 };


/*
 * The "n"th (1 or 2) SO_PASSCRED call of the next port fails, as the kernel
 * can refuse it.  0 turns it off.
 */

void
nxt_unit_test_passcred_failure(unsigned int n)
{
    nxt_unit_test_passcred_fail_at = n;
}


/* The descriptors of the last socketpair that nxt_unit_create_port() made. */

void
nxt_unit_test_passcred_sockets(int fds[2])
{
    fds[0] = nxt_unit_test_passcred_fds[0];
    fds[1] = nxt_unit_test_passcred_fds[1];
}
#endif


#if (NXT_HAVE_SOCKOPT_SO_PASSCRED)

static int
nxt_unit_set_passcred(int fd, unsigned int n)
{
    int  enable_creds;

#if (NXT_TESTS)
    if (nxt_unit_test_passcred_fail_at == n) {
        errno = EINVAL;

        return -1;
    }
#endif

    enable_creds = 1;

    return setsockopt(fd, SOL_SOCKET, SO_PASSCRED, &enable_creds,
                      sizeof(enable_creds));
}

#endif


static nxt_unit_port_t *
nxt_unit_create_port(nxt_unit_ctx_t *ctx)
{
    int                 rc, port_sockets[2];
    nxt_unit_impl_t     *lib;
    nxt_unit_port_t     new_port, *port;
    nxt_unit_process_t  *process;

    lib = nxt_container_of(ctx->unit, nxt_unit_impl_t, unit);

    rc = socketpair(AF_UNIX, NXT_UNIX_SOCKET, 0, port_sockets);
    if (nxt_slow_path(rc != 0)) {
        nxt_unit_warn(ctx, "create_port: socketpair() failed: %s (%d)",
                      strerror(errno), errno);

        return NULL;
    }

#if (NXT_TESTS)
    nxt_unit_test_passcred_fds[0] = port_sockets[0];
    nxt_unit_test_passcred_fds[1] = port_sockets[1];
#endif

#if (NXT_HAVE_SOCKOPT_SO_PASSCRED)
    if (nxt_slow_path(nxt_unit_set_passcred(port_sockets[0], 1) == -1)) {
        nxt_unit_warn(ctx, "failed to set SO_PASSCRED %s", strerror(errno));
        goto fail;
    }

    if (nxt_slow_path(nxt_unit_set_passcred(port_sockets[1], 2) == -1)) {
        nxt_unit_warn(ctx, "failed to set SO_PASSCRED %s", strerror(errno));
        goto fail;
    }
#endif

    nxt_unit_debug(ctx, "create_port: new socketpair: %d->%d",
                   port_sockets[0], port_sockets[1]);

    pthread_mutex_lock(&lib->mutex);

    process = nxt_unit_process_get(ctx, lib->pid);
    if (nxt_slow_path(process == NULL)) {
        pthread_mutex_unlock(&lib->mutex);
        goto fail;
    }

    nxt_unit_port_id_init(&new_port.id, lib->pid, process->next_port_id++);

    new_port.in_fd = port_sockets[0];
    new_port.out_fd = port_sockets[1];
    new_port.data = NULL;

    pthread_mutex_unlock(&lib->mutex);

    nxt_unit_process_release(process);

    port = nxt_unit_add_port(ctx, &new_port, NULL);
    if (nxt_slow_path(port == NULL)) {
        goto fail;
    }

    return port;

fail:

    nxt_unit_close(port_sockets[0]);
    nxt_unit_close(port_sockets[1]);

    return NULL;
}


static int
nxt_unit_send_port(nxt_unit_ctx_t *ctx, nxt_unit_port_t *dst,
    nxt_unit_port_t *port, int queue_fd)
{
    ssize_t          res;
    nxt_send_oob_t   oob;
    nxt_unit_impl_t  *lib;
    int              fds[2] = { port->out_fd, queue_fd };

    struct {
        nxt_port_msg_t            msg;
        nxt_port_msg_new_port_t   new_port;
    } m;

    lib = nxt_container_of(ctx->unit, nxt_unit_impl_t, unit);

    m.msg.stream = 0;
    m.msg.pid = lib->pid;
    m.msg.reply_port = 0;
    m.msg.type = _NXT_PORT_MSG_NEW_PORT;
    m.msg.last = 0;
    m.msg.mmap = 0;
    m.msg.nf = 0;
    m.msg.mf = 0;

    m.new_port.id = port->id.id;
    m.new_port.pid = port->id.pid;
    m.new_port.type = NXT_PROCESS_APP;
    m.new_port.max_size = 16 * 1024;
    m.new_port.max_share = 64 * 1024;

    nxt_socket_msg_oob_init(&oob, fds);

    res = nxt_unit_port_send(ctx, dst, &m, sizeof(m), &oob);

    return (res == sizeof(m)) ? NXT_UNIT_OK : NXT_UNIT_ERROR;
}


nxt_inline void nxt_unit_port_use(nxt_unit_port_t *port)
{
    nxt_unit_port_impl_t  *port_impl;

    port_impl = nxt_container_of(port, nxt_unit_port_impl_t, port);

    nxt_atomic_fetch_add(&port_impl->use_count, 1);
}


nxt_inline void nxt_unit_port_release(nxt_unit_port_t *port)
{
    long                  c;
    nxt_unit_port_impl_t  *port_impl;

    port_impl = nxt_container_of(port, nxt_unit_port_impl_t, port);

    c = nxt_atomic_fetch_add(&port_impl->use_count, -1);

    if (c == 1) {
        nxt_unit_debug(NULL, "destroy port{%d,%d} in_fd %d out_fd %d",
                       (int) port->id.pid, (int) port->id.id,
                       port->in_fd, port->out_fd);

        nxt_unit_process_release(port_impl->process);

        if (port->in_fd != -1) {
            nxt_unit_close(port->in_fd);

            port->in_fd = -1;
        }

        if (port->out_fd != -1) {
            nxt_unit_close(port->out_fd);

            port->out_fd = -1;
        }

        if (port_impl->queue != NULL) {
            munmap(port_impl->queue, (port->id.id == NXT_UNIT_SHARED_PORT_ID)
                                     ? sizeof(nxt_app_queue_t)
                                     : sizeof(nxt_port_queue_t));
        }

        nxt_unit_free(NULL, port_impl);
    }
}


static nxt_unit_port_t *
nxt_unit_add_port(nxt_unit_ctx_t *ctx, nxt_unit_port_t *port, void *queue)
{
    int                   rc, ready;
    nxt_unit_impl_t       *lib;
    nxt_unit_port_t       *old_port;
    nxt_unit_process_t    *process;
    nxt_unit_port_impl_t  *new_port, *old_port_impl;

    lib = nxt_container_of(ctx->unit, nxt_unit_impl_t, unit);

    pthread_mutex_lock(&lib->mutex);

    old_port = nxt_unit_port_hash_find(&lib->ports, &port->id, 0);

    if (nxt_slow_path(old_port != NULL)) {
        nxt_unit_debug(ctx, "add_port: duplicate port{%d,%d} "
                            "in_fd %d out_fd %d queue %p",
                            port->id.pid, port->id.id,
                            port->in_fd, port->out_fd, queue);

        if (old_port->data == NULL) {
            old_port->data = port->data;
            port->data = NULL;
        }

        if (old_port->in_fd == -1) {
            old_port->in_fd = port->in_fd;
            port->in_fd = -1;
        }

        if (port->in_fd != -1) {
            nxt_unit_close(port->in_fd);
            port->in_fd = -1;
        }

        if (old_port->out_fd == -1) {
            old_port->out_fd = port->out_fd;
            port->out_fd = -1;
        }

        if (port->out_fd != -1) {
            nxt_unit_close(port->out_fd);
            port->out_fd = -1;
        }

        *port = *old_port;

        old_port_impl = nxt_container_of(old_port, nxt_unit_port_impl_t, port);

        if (old_port_impl->queue == NULL) {
            old_port_impl->queue = queue;
        }

        ready = (port->in_fd != -1 || port->out_fd != -1);

        /*
         * Port can be market as 'ready' only after callbacks.add_port() call.
         * Otherwise, request may try to use the port before callback.
         */
        if (lib->callbacks.add_port == NULL && ready) {
            old_port_impl->ready = ready;

            nxt_unit_process_awaiting_req(ctx, &old_port_impl->awaiting_req);
        }

        pthread_mutex_unlock(&lib->mutex);

        if (lib->callbacks.add_port != NULL && ready) {
            /*
             * Hold an extra reference across the callback so a concurrent
             * nxt_unit_port_release() cannot destroy the port and close its
             * fds while the callback inspects port->in_fd/out_fd.  Balanced
             * by the release below (net use_count change is zero).
             */
            nxt_unit_port_use(old_port);

            lib->callbacks.add_port(ctx, old_port);

            pthread_mutex_lock(&lib->mutex);

            old_port_impl->ready = ready;

            nxt_unit_process_awaiting_req(ctx, &old_port_impl->awaiting_req);

            pthread_mutex_unlock(&lib->mutex);

            nxt_unit_port_release(old_port);
        }

        return old_port;
    }

    new_port = NULL;
    ready = 0;

    nxt_unit_debug(ctx, "add_port: port{%d,%d} in_fd %d out_fd %d queue %p",
                   port->id.pid, port->id.id,
                   port->in_fd, port->out_fd, queue);

    process = nxt_unit_process_get(ctx, port->id.pid);
    if (nxt_slow_path(process == NULL)) {
        goto unlock;
    }

    if (port->id.id != NXT_UNIT_SHARED_PORT_ID
        && port->id.id >= process->next_port_id)
    {
        process->next_port_id = port->id.id + 1;
    }

    new_port = nxt_unit_malloc(ctx, sizeof(nxt_unit_port_impl_t));
    if (nxt_slow_path(new_port == NULL)) {
        nxt_unit_alert(ctx, "add_port: %d,%d malloc() failed",
                       port->id.pid, port->id.id);

        goto unlock;
    }

    new_port->port = *port;

    rc = nxt_unit_port_hash_add(&lib->ports, &new_port->port);
    if (nxt_slow_path(rc != NXT_UNIT_OK)) {
        nxt_unit_alert(ctx, "add_port: %d,%d hash_add failed",
                       port->id.pid, port->id.id);

        nxt_unit_free(ctx, new_port);

        new_port = NULL;

        goto unlock;
    }

    nxt_queue_insert_tail(&process->ports, &new_port->link);

    new_port->use_count = 2;
    new_port->process = process;
    new_port->queue = queue;
    new_port->from_socket = 0;
    new_port->socket_rbuf = NULL;

    nxt_queue_init(&new_port->awaiting_req);

    ready = (port->in_fd != -1 || port->out_fd != -1);

    if (lib->callbacks.add_port == NULL) {
        new_port->ready = ready;

    } else {
        new_port->ready = 0;
    }

    process = NULL;

unlock:

    pthread_mutex_unlock(&lib->mutex);

    if (nxt_slow_path(process != NULL)) {
        nxt_unit_process_release(process);
    }

    if (lib->callbacks.add_port != NULL && new_port != NULL && ready) {
        /*
         * Hold an extra reference across the callback so a concurrent
         * nxt_unit_port_release() cannot destroy the port and close its fds
         * while the callback inspects port->in_fd/out_fd.  Balanced by the
         * release below (net use_count change is zero).
         */
        nxt_unit_port_use(&new_port->port);

        lib->callbacks.add_port(ctx, &new_port->port);

        pthread_mutex_lock(&lib->mutex);

        new_port->ready = 1;

        nxt_unit_process_awaiting_req(ctx, &new_port->awaiting_req);

        pthread_mutex_unlock(&lib->mutex);

        nxt_unit_port_release(&new_port->port);
    }

    return (new_port == NULL) ? NULL : &new_port->port;
}


/*
 * Gives the requests that wait for a port back to their contexts.  The
 * caller holds lib->mutex.  A context that quits or is freed takes its
 * requests off the list with the mutex held (nxt_unit_ctx_unpark_req()).
 * So each request here and its context are valid until the unlock.
 */

static void
nxt_unit_process_awaiting_req(nxt_unit_ctx_t *ctx, nxt_queue_t *awaiting_req)
{
    nxt_unit_ctx_impl_t           *ctx_impl;
    nxt_unit_request_info_impl_t  *req_impl;

    nxt_queue_each(req_impl, awaiting_req,
                   nxt_unit_request_info_impl_t, port_wait_link)
    {
        nxt_queue_remove(&req_impl->port_wait_link);
        req_impl->port_wait = 0;

        ctx_impl = nxt_container_of(req_impl->req.ctx, nxt_unit_ctx_impl_t,
                                    ctx);

        pthread_mutex_lock(&ctx_impl->mutex);

        nxt_queue_insert_tail(&ctx_impl->ready_req,
                              &req_impl->port_wait_link);

        pthread_mutex_unlock(&ctx_impl->mutex);

        nxt_atomic_fetch_add(&ctx_impl->wait_items, -1);

        nxt_unit_awake_ctx(ctx, ctx_impl);

    } nxt_queue_loop;
}


/*
 * Takes the requests of a context off the lists of the ports that they
 * wait for.  The caller ends these requests, or frees them with the context.
 * A request that stayed on a list was used when its port came.
 */

static void
nxt_unit_ctx_unpark_req(nxt_unit_impl_t *lib, nxt_unit_ctx_impl_t *ctx_impl)
{
    nxt_unit_request_info_impl_t  *req_impl;

    pthread_mutex_lock(&lib->mutex);
    pthread_mutex_lock(&ctx_impl->mutex);

    nxt_queue_each(req_impl, &ctx_impl->active_req,
                   nxt_unit_request_info_impl_t, link)
    {
        if (req_impl->port_wait) {
            nxt_queue_remove(&req_impl->port_wait_link);
            req_impl->port_wait = 0;

            nxt_atomic_fetch_add(&ctx_impl->wait_items, -1);
        }

    } nxt_queue_loop;

    pthread_mutex_unlock(&ctx_impl->mutex);
    pthread_mutex_unlock(&lib->mutex);
}


/*
 * The router refused a GET_PORT (nxt_router_get_port_refuse()): the port
 * is gone.  The port that nxt_unit_request_check_response_port() added has
 * no descriptor and never gets one.  Remove it, so a later request asks
 * again, and hand its parked requests back to their contexts.  There
 * nxt_unit_process_ready_req() finds the port not ready and releases them.
 * No reply can reach the router through that port, and the request in the
 * router went away with it.
 */

static void
nxt_unit_process_port_refused(nxt_unit_ctx_t *ctx,
    nxt_unit_recv_msg_t *recv_msg)
{
    nxt_unit_impl_t          *lib;
    nxt_unit_port_t          *port;
    nxt_unit_port_id_t       port_id;
    nxt_unit_port_impl_t     *port_impl;
    nxt_port_msg_get_port_t  refused;

    lib = nxt_container_of(ctx->unit, nxt_unit_impl_t, unit);

    memcpy(&refused, recv_msg->start, sizeof(refused));

    nxt_unit_port_id_init(&port_id, refused.pid, refused.id);

    pthread_mutex_lock(&lib->mutex);

    port = nxt_unit_port_hash_find(&lib->ports, &port_id, 0);

    if (port == NULL) {
        pthread_mutex_unlock(&lib->mutex);

        nxt_unit_debug(ctx, "port_refused: port{%d,%d} not found",
                       (int) port_id.pid, (int) port_id.id);
        return;
    }

    port_impl = nxt_container_of(port, nxt_unit_port_impl_t, port);

    if (port_impl->ready) {
        /* Not the port this answer is about. */
        pthread_mutex_unlock(&lib->mutex);

        nxt_unit_port_release(port);

        return;
    }

    (void) nxt_unit_port_hash_find(&lib->ports, &port_id, 1);

    nxt_queue_remove(&port_impl->link);

    nxt_unit_process_awaiting_req(ctx, &port_impl->awaiting_req);

    pthread_mutex_unlock(&lib->mutex);

    nxt_unit_warn(ctx, "port{%d,%d} refused by the router, its requests "
                  "are dropped", (int) port_id.pid, (int) port_id.id);

    /* The reference of the lookup above, then the one of the hash. */
    nxt_unit_port_release(port);
    nxt_unit_port_release(port);
}


static void
nxt_unit_remove_port(nxt_unit_impl_t *lib, nxt_unit_ctx_t *ctx,
    nxt_unit_port_id_t *port_id)
{
    nxt_unit_port_t       *port;
    nxt_unit_port_impl_t  *port_impl;

    pthread_mutex_lock(&lib->mutex);

    port = nxt_unit_remove_port_unsafe(lib, port_id);

    if (nxt_fast_path(port != NULL)) {
        port_impl = nxt_container_of(port, nxt_unit_port_impl_t, port);

        nxt_queue_remove(&port_impl->link);
    }

    pthread_mutex_unlock(&lib->mutex);

    if (lib->callbacks.remove_port != NULL && port != NULL) {
        lib->callbacks.remove_port(&lib->unit, ctx, port);
    }

    if (nxt_fast_path(port != NULL)) {
        nxt_unit_port_release(port);
    }
}


static nxt_unit_port_t *
nxt_unit_remove_port_unsafe(nxt_unit_impl_t *lib, nxt_unit_port_id_t *port_id)
{
    nxt_unit_port_t  *port;

    port = nxt_unit_port_hash_find(&lib->ports, port_id, 1);
    if (nxt_slow_path(port == NULL)) {
        nxt_unit_debug(NULL, "remove_port: port{%d,%d} not found",
                       (int) port_id->pid, (int) port_id->id);

        return NULL;
    }

    nxt_unit_debug(NULL, "remove_port: port{%d,%d}, fds %d,%d, data %p",
                   (int) port_id->pid, (int) port_id->id,
                   port->in_fd, port->out_fd, port->data);

    return port;
}


static void
nxt_unit_remove_pid(nxt_unit_impl_t *lib, pid_t pid)
{
    nxt_unit_process_t  *process;

    pthread_mutex_lock(&lib->mutex);

    process = nxt_unit_process_find(lib, pid, 1);
    if (nxt_slow_path(process == NULL)) {
        nxt_unit_debug(NULL, "remove_pid: process %d not found", (int) pid);

        pthread_mutex_unlock(&lib->mutex);

        return;
    }

    nxt_unit_remove_process(lib, process);

    if (lib->callbacks.remove_pid != NULL) {
        lib->callbacks.remove_pid(&lib->unit, pid);
    }
}


static void
nxt_unit_remove_process(nxt_unit_impl_t *lib, nxt_unit_process_t *process)
{
    nxt_queue_t           ports;
    nxt_unit_port_impl_t  *port;

    nxt_queue_init(&ports);

    nxt_queue_add(&ports, &process->ports);

    nxt_queue_each(port, &ports, nxt_unit_port_impl_t, link) {

        nxt_unit_remove_port_unsafe(lib, &port->port.id);

    } nxt_queue_loop;

    pthread_mutex_unlock(&lib->mutex);

    nxt_queue_each(port, &ports, nxt_unit_port_impl_t, link) {

        nxt_queue_remove(&port->link);

        if (lib->callbacks.remove_port != NULL) {
            lib->callbacks.remove_port(&lib->unit, NULL, &port->port);
        }

        nxt_unit_port_release(&port->port);

    } nxt_queue_loop;

    nxt_unit_process_release(process);
}


static void
nxt_unit_quit(nxt_unit_ctx_t *ctx, uint8_t quit_param)
{
    nxt_bool_t                    skip_graceful_broadcast, quit;
    nxt_unit_impl_t               *lib;
    nxt_unit_ctx_impl_t           *ctx_impl;
    nxt_unit_callbacks_t          *cb;
    nxt_unit_request_info_t       *req;
    nxt_unit_request_info_impl_t  *req_impl;


    lib = nxt_container_of(ctx->unit, nxt_unit_impl_t, unit);
    ctx_impl = nxt_container_of(ctx, nxt_unit_ctx_impl_t, ctx);

    nxt_unit_debug(ctx, "quit: %d/%d/%d", (int) quit_param, ctx_impl->ready,
                   ctx_impl->online);

    if (nxt_slow_path(!ctx_impl->online)) {
        return;
    }

    skip_graceful_broadcast = quit_param == NXT_QUIT_GRACEFUL
                              && !ctx_impl->ready;

    cb = &lib->callbacks;

    if (nxt_fast_path(ctx_impl->ready)) {
        ctx_impl->ready = 0;

        if (cb->remove_port != NULL) {
            cb->remove_port(&lib->unit, ctx, lib->shared_port);
        }
    }

    if (quit_param == NXT_QUIT_GRACEFUL) {
        pthread_mutex_lock(&ctx_impl->mutex);

        quit = ctx_impl->online
               && nxt_queue_is_empty(&ctx_impl->active_req)
               && nxt_queue_is_empty(&ctx_impl->pending_rbuf)
               && nxt_atomic_load(&ctx_impl->wait_items) == 0
               && nxt_atomic_load(&ctx_impl->claimed) == 0
               && ctx_impl->detached == NXT_UNIT_DETACHED_NONE;

    } else {
        pthread_mutex_lock(&ctx_impl->mutex);

        quit = ctx_impl->online;
        ctx_impl->quit_param = NXT_QUIT_GRACEFUL;
    }

    /*
     * Threads that end requests can be here at the same time.  Only one of
     * them takes the context offline.
     */
    if (quit) {
        ctx_impl->online = 0;
    }

    pthread_mutex_unlock(&ctx_impl->mutex);

    if (quit) {
        if (cb->quit != NULL) {
            cb->quit(ctx);
        }

        nxt_unit_ctx_unpark_req(lib, ctx_impl);

        nxt_queue_each(req_impl, &ctx_impl->active_req,
                       nxt_unit_request_info_impl_t, link)
        {
            req = &req_impl->req;

            nxt_unit_req_warn(req, "active request on ctx quit");

            if (cb->close_handler) {
                nxt_unit_req_debug(req, "close_handler");

                /* The application sees the request from here on. */
                nxt_unit_request_unhold(req);

                cb->close_handler(req);

            } else {
                nxt_unit_request_done(req, NXT_UNIT_ERROR);
            }

        } nxt_queue_loop;

        if (nxt_fast_path(ctx_impl->read_port != NULL)) {
            nxt_unit_remove_port(lib, ctx, &ctx_impl->read_port->id);
        }
    }

    if (ctx != &lib->main_ctx.ctx || skip_graceful_broadcast) {
        return;
    }

    pthread_mutex_lock(&lib->mutex);

    nxt_queue_each(ctx_impl, &lib->contexts, nxt_unit_ctx_impl_t, link) {

        if (ctx == &ctx_impl->ctx
            || ctx_impl->read_port == NULL
            || ctx_impl->read_port->out_fd == -1)
        {
            continue;
        }

        nxt_unit_send_quit(ctx, ctx_impl, quit_param);

    } nxt_queue_loop;

    pthread_mutex_unlock(&lib->mutex);
}


/*
 * A QUIT carries quit_param, so it is data, not a nudge, and must not be
 * lost.  It is still sent with MSG_DONTWAIT: the broadcast holds lib->mutex,
 * and a context that stopped reading must not hang the sender (issue 663).
 * A port with a queue keeps the QUIT in the queue and only its READ_QUEUE
 * nudge can be dropped.  The QUIT is put in "quit_pending" before the send
 * and taken back only when the send succeeds whole.  When the datagram is
 * dropped, the socket of the target is full, so the target has unread
 * messages and will run nxt_unit_process_msg(), which checks quit_pending
 * after each message.  Setting it before the send closes the window where
 * the target drains its socket between a failed send and a late store and goes back to
 * poll() with the QUIT never delivered.  If the target takes the pending
 * QUIT and also reads the datagram, the second nxt_unit_quit() is harmless:
 * it returns early once the context is offline, and a repeated graceful
 * quit neither re-removes the port nor re-broadcasts.  A full queue or any
 * other send failure leaves the QUIT pending too.  There is no retry loop,
 * so nothing spins while the target is busy.
 */

static void
nxt_unit_send_quit(nxt_unit_ctx_t *ctx, nxt_unit_ctx_impl_t *target,
    uint8_t quit_param)
{
    ssize_t            res;
    nxt_bool_t         owned;
    nxt_atomic_uint_t  set;
    nxt_unit_impl_t    *lib;

    struct {
        nxt_port_msg_t  msg;
        uint8_t         quit_param;
    } nxt_packed m;

    lib = nxt_container_of(ctx->unit, nxt_unit_impl_t, unit);

    memset(&m.msg, 0, sizeof(nxt_port_msg_t));

    m.msg.pid = lib->pid;
    m.msg.type = _NXT_PORT_MSG_QUIT;
    m.quit_param = quit_param;

    set = (nxt_atomic_uint_t) quit_param + 1;

    /* A normal quit overrides a pending graceful one. */
    if (quit_param == NXT_QUIT_NORMAL) {
        target->quit_pending = set;
        owned = 1;

    } else {
        owned = nxt_atomic_cmp_set(&target->quit_pending, 0, set);
    }

    res = nxt_unit_port_send_impl(ctx, target->read_port, &m, sizeof(m), NULL,
                                  1, NULL, MSG_DONTWAIT);
    if (nxt_fast_path(res == (ssize_t) sizeof(m))) {
        if (owned) {
            /* Delivered; take it back unless the target took it already. */
            (void) nxt_atomic_cmp_set(&target->quit_pending, set, 0);
        }

        return;
    }

    nxt_unit_debug(ctx, "quit: port{%d,%d} not sent (%d), quit %d pending",
                   (int) target->read_port->id.pid,
                   (int) target->read_port->id.id, (int) res,
                   (int) quit_param);
}


static void
nxt_unit_take_quit(nxt_unit_ctx_t *ctx, nxt_atomic_uint_t pending)
{
    nxt_unit_ctx_impl_t  *ctx_impl;

    ctx_impl = nxt_container_of(ctx, nxt_unit_ctx_impl_t, ctx);

    if (nxt_atomic_cmp_set(&ctx_impl->quit_pending, pending, 0)) {
        nxt_unit_debug(ctx, "quit: pending quit %d", (int) pending - 1);

        nxt_unit_quit(ctx, (uint8_t) (pending - 1));
    }
}


static int
nxt_unit_get_port(nxt_unit_ctx_t *ctx, nxt_unit_port_id_t *port_id)
{
    ssize_t              res;
    nxt_unit_impl_t      *lib;
    nxt_unit_ctx_impl_t  *ctx_impl;

    struct {
        nxt_port_msg_t               msg;
        nxt_port_msg_get_port_ext_t  get_port;
    } m;

    lib = nxt_container_of(ctx->unit, nxt_unit_impl_t, unit);
    ctx_impl = nxt_container_of(ctx, nxt_unit_ctx_impl_t, ctx);

    memset(&m.msg, 0, sizeof(nxt_port_msg_t));

    m.msg.pid = lib->pid;
    m.msg.reply_port = ctx_impl->read_port->id.id;
    m.msg.type = _NXT_PORT_MSG_GET_PORT;

    m.get_port.port.id = port_id->id;
    m.get_port.port.pid = port_id->pid;
    m.get_port.flags = NXT_PORT_GET_PORT_ANSWER_REFUSAL;

    nxt_unit_debug(ctx, "get_port: %d %d", (int) port_id->pid,
                   (int) port_id->id);

    res = nxt_unit_port_send(ctx, lib->router_port, &m, sizeof(m), NULL);
    if (nxt_slow_path(res != sizeof(m))) {
        return NXT_UNIT_ERROR;
    }

    return NXT_UNIT_OK;
}


/*
 * Sends a message of no request (stream 0).  The messages of a request go
 * through nxt_unit_req_send().
 */

static ssize_t
nxt_unit_port_send(nxt_unit_ctx_t *ctx, nxt_unit_port_t *port,
    const void *buf, size_t buf_size, const nxt_send_oob_t *oob)
{
    const nxt_port_msg_t  *pm;

    pm = buf;

    return nxt_unit_port_send_impl(ctx, port, buf, buf_size, oob,
                                   buf_size >= sizeof(nxt_port_msg_t)
                                   && pm->stream == 0, NULL, 0);
}


/*
 * Sends a message of a request to the router.
 *
 * A router engine port has a shared memory queue and a socket, and all
 * processes of an application write to it.  A message that goes to the
 * socket puts only a READ_SOCKET marker into the queue.  The marker does not
 * tell who sent it.  For each marker, the router reads the next datagram,
 * and that datagram can be from another process
 * (nxt_port_queue_read_handler()).  Thus a datagram can be read before a
 * queue message that its sender sent earlier.  A datagram is never read
 * after a queue message that its sender sent later.
 *
 * So once a message of a request has gone into the queue, the later
 * messages of the request go into the queue too, and the router gets them
 * in the order they were sent.  The data of such a request is in shared
 * memory, sent as a 28-byte message, or fits a queue item
 * (nxt_unit_get_outgoing_buf()).  If a message does not fit, the request
 * first waits until the router has taken its queue messages
 * (nxt_unit_req_queue_drain()), then moves to the socket for good.  If the
 * wait fails, the request ends with an error on the socket and sends
 * nothing more (nxt_unit_req_send_error()).
 *
 * A request moves to the queue with its first message that fits there, if
 * the last shared memory allocation of this process worked, so that the data
 * that follows will likely fit there too.  A request with a plain buffer over
 * NXT_UNIT_QUEUE_PLAIN_SIZE bytes, or a websocket, stays on the socket
 * (NXT_UNIT_REQ_SOCKET).  The last message of a request can always go into
 * the queue, as nothing follows it.
 *
 * The acknowledgement goes to the socket, so every request sends at least
 * one datagram, as in 1.37.0.  A marker whose datagram never came (a
 * sendmsg() that failed after the marker, or a process killed between the
 * two) leaves the router one datagram behind for good.  The datagrams of
 * later requests keep it moving.  Without them, it would stop at the marker.
 */

static ssize_t
nxt_unit_req_send(nxt_unit_request_info_t *req, const void *buf,
    size_t buf_size)
{
    int                           queue;
    ssize_t                       res;
    nxt_unit_impl_t               *lib;
    nxt_nncq_atomic_t             pos;
    nxt_port_queue_t              *port_queue;
    const nxt_port_msg_t          *pm;
    nxt_unit_port_impl_t          *port_impl;
    nxt_unit_request_info_impl_t  *req_impl;

    lib = nxt_container_of(req->unit, nxt_unit_impl_t, unit);
    port_impl = nxt_container_of(req->response_port, nxt_unit_port_impl_t,
                                 port);
    req_impl = nxt_container_of(req, nxt_unit_request_info_impl_t, req);

    if (nxt_slow_path(req_impl->queue_state == NXT_UNIT_REQ_FAILED)) {
        return -1;
    }

    pm = buf;
    port_queue = port_impl->queue;

    queue = (port_queue != NULL
             && buf_size <= NXT_PORT_QUEUE_MSG_SIZE
             && buf_size >= sizeof(nxt_port_msg_t)
             && pm->type != _NXT_PORT_MSG_REQ_HEADERS_ACK
             && (pm->last
                 || req_impl->queue_state == NXT_UNIT_REQ_QUEUED
                 || (req_impl->queue_state == NXT_UNIT_REQ_UNQUEUED
                     && nxt_atomic_load(&lib->shm) == NXT_UNIT_SHM_OK)));

    if (!queue && req_impl->queue_state == NXT_UNIT_REQ_QUEUED) {
        if (nxt_slow_path(nxt_unit_req_queue_drain(req) != NXT_UNIT_OK)) {
            nxt_unit_req_send_error(req);
            return -1;
        }

        req_impl->queue_state = NXT_UNIT_REQ_SOCKET;
    }

    pos = 0;

    res = nxt_unit_port_send_impl(req->ctx, req->response_port, buf,
                                  buf_size, NULL, queue, &pos, 0);

    /* The request is in the queue only if its message is. */
    if (queue && res >= 0) {
        req_impl->queue_pos = pos;

        if (req_impl->queue_state == NXT_UNIT_REQ_UNQUEUED) {
            req_impl->queue_state = NXT_UNIT_REQ_QUEUED;
        }
    }

    return res;
}


/*
 * Waits until the router has taken the last message that "req" put into
 * the queue of its port.  The router takes no queue item while it waits for
 * the datagram of a READ_SOCKET marker (nxt_port_queue_read_handler()).  So
 * once the queue head has passed that item, every marker before it has its
 * datagram, and a datagram sent now is read after the items of the request.
 * Items that other processes put in later do not matter.  The router takes
 * queue items as fast as it runs, not as fast as clients read: the wait is
 * short, unless the router is stuck at a marker before the item whose
 * datagram has not come.  Then it ends with an error after
 * NXT_UNIT_DRAIN_TIMEOUT.
 */

static int
nxt_unit_req_queue_drain(nxt_unit_request_info_t *req)
{
    int                           i;
    uint64_t                      deadline;
    struct timespec               ts;
    nxt_port_queue_t              *port_queue;
    nxt_unit_port_impl_t          *port_impl;
    nxt_unit_request_info_impl_t  *req_impl;

    port_impl = nxt_container_of(req->response_port, nxt_unit_port_impl_t,
                                 port);
    req_impl = nxt_container_of(req, nxt_unit_request_info_impl_t, req);

    port_queue = port_impl->queue;
    deadline = 0;

    for (i = 0; ; i++) {
        if (nxt_port_queue_taken(port_queue, req_impl->queue_pos)) {
            return NXT_UNIT_OK;
        }

        if (i < NXT_UNIT_DRAIN_YIELDS) {
            nxt_sched_yield();
            continue;
        }

        if (deadline == 0) {
            deadline = nxt_unit_detached_now() + NXT_UNIT_DRAIN_TIMEOUT;

        } else if (nxt_unit_detached_now() >= deadline) {
            break;
        }

        ts.tv_sec = 0;
        ts.tv_nsec = 100000;

        (void) nanosleep(&ts, NULL);
    }

    nxt_unit_req_alert(req, "the router has not taken the queue messages "
                       "of the request");

    return NXT_UNIT_ERROR;
}


/*
 * Ends a request whose drain failed.  The request cannot send its message:
 * a datagram sent now could be read before the queue items of the request.
 * In the queue, its error would wait behind the marker that stops the
 * router.  If that marker never gets its datagram, only the datagram of a
 * later request would move the router on.  So the error goes to the socket
 * now, with its marker: the router reads it for the first marker that waits
 * and ends the request.  If the router has not sent the response header
 * yet, the client gets a 503.  If it has, the router closes the connection,
 * and the client gets a truncated response (nxt_http_request_error()).  The
 * error can come before the queue items of the request.  The router then
 * finds no handler for the stream and drops them (nxt_port_rpc_handler()),
 * as for a request it has cancelled.  The request sends nothing more, so the
 * error is its last message.
 */

static void
nxt_unit_req_send_error(nxt_unit_request_info_t *req)
{
    nxt_port_msg_t                msg;
    nxt_unit_impl_t               *lib;
    nxt_unit_request_info_impl_t  *req_impl;

    lib = nxt_container_of(req->unit, nxt_unit_impl_t, unit);
    req_impl = nxt_container_of(req, nxt_unit_request_info_impl_t, req);

    req_impl->queue_state = NXT_UNIT_REQ_FAILED;

    memset(&msg, 0, sizeof(nxt_port_msg_t));

    msg.stream = req_impl->stream;
    msg.pid = lib->pid;
    msg.type = _NXT_PORT_MSG_RPC_ERROR;
    msg.last = 1;

    (void) nxt_unit_port_send_impl(req->ctx, req->response_port, &msg,
                                   sizeof(msg), NULL, 0, NULL, 0);
}


/*
 * The send flags of the port_send callback call in progress on this thread.
 * The callback signature is ABI and has no flags argument, so a callback that
 * honours non-blocking wake-ups (the Go adapter) asks for them with
 * nxt_unit_port_send_flags().  Callbacks that never ask keep the old blocking
 * behaviour.
 */
static __thread int  nxt_unit_cb_send_flags;


int
nxt_unit_port_send_flags(nxt_unit_ctx_t *ctx)
{
    (void) ctx;

    return nxt_unit_cb_send_flags;
}


static ssize_t
nxt_unit_port_send_cb(nxt_unit_ctx_t *ctx, nxt_unit_port_t *port,
    const void *buf, size_t buf_size, const void *oob, size_t oob_size,
    int flags)
{
    int              saved;
    ssize_t          ret;
    nxt_unit_impl_t  *lib;

    lib = nxt_container_of(ctx->unit, nxt_unit_impl_t, unit);

    saved = nxt_unit_cb_send_flags;
    nxt_unit_cb_send_flags = flags;

    ret = lib->callbacks.port_send(ctx, port, buf, buf_size, oob, oob_size);

    nxt_unit_cb_send_flags = saved;

    return ret;
}


static ssize_t
nxt_unit_port_send_impl(nxt_unit_ctx_t *ctx, nxt_unit_port_t *port,
    const void *buf, size_t buf_size, const nxt_send_oob_t *oob, int queue,
    nxt_nncq_atomic_t *pos, int flags)
{
    int                   notify;
    uint8_t               mark[1 + sizeof(pid_t)];
    ssize_t               ret;
    nxt_int_t             rc;
    nxt_port_msg_t        msg;
    nxt_unit_impl_t       *lib;
    nxt_nncq_atomic_t     qpos;
    nxt_unit_port_impl_t  *port_impl;

    lib = nxt_container_of(ctx->unit, nxt_unit_impl_t, unit);

    port_impl = nxt_container_of(port, nxt_unit_port_impl_t, port);

    if (queue && port_impl->queue != NULL && (oob == NULL || oob->size == 0)
        && buf_size <= NXT_PORT_QUEUE_MSG_SIZE
        && buf_size >= sizeof(nxt_port_msg_t))
    {
        rc = nxt_port_queue_send_pos(port_impl->queue, buf, buf_size,
                                     &notify, &qpos);
        if (nxt_slow_path(rc != NXT_OK)) {
            nxt_unit_alert(ctx, "port_send: port %d,%d queue overflow",
                           (int) port->id.pid, (int) port->id.id);

            return -1;
        }

        if (pos != NULL) {
            *pos = qpos;
        }

        nxt_unit_debug(ctx, "port{%d,%d} enqueue %d notify %d",
                       (int) port->id.pid, (int) port->id.id,
                       (int) buf_size, notify);

        if (notify) {
            memcpy(&msg, buf, sizeof(nxt_port_msg_t));

            msg.type = _NXT_PORT_MSG_READ_QUEUE;

            if (lib->callbacks.port_send == NULL) {
                ret = nxt_unit_sendmsg(ctx, port, port->out_fd, &msg,
                                       sizeof(nxt_port_msg_t), NULL, flags);

                nxt_unit_debug(ctx, "port{%d,%d} send %d read_queue",
                               (int) port->id.pid, (int) port->id.id,
                               (int) ret);

            } else {
                ret = nxt_unit_port_send_cb(ctx, port, &msg,
                                            sizeof(nxt_port_msg_t), NULL, 0,
                                            flags);

                nxt_unit_debug(ctx, "port{%d,%d} sendcb %d read_queue",
                               (int) port->id.pid, (int) port->id.id,
                               (int) ret);
            }

        }

        return buf_size;
    }

    if (port_impl->queue != NULL) {
        /*
         * The mark for another process carries the pid of the sender, so the
         * router can tell the marks of a process that has exited.
         */
        mark[0] = _NXT_PORT_MSG_READ_SOCKET;
        memcpy(mark + 1, &lib->pid, sizeof(pid_t));

        rc = nxt_port_queue_send(port_impl->queue, mark,
                                 (lib->pid_mark && port->id.pid != lib->pid)
                                     ? sizeof(mark) : 1,
                                 &notify);
        if (nxt_slow_path(rc != NXT_OK)) {
            nxt_unit_alert(ctx, "port_send: port %d,%d queue overflow",
                           (int) port->id.pid, (int) port->id.id);

            return -1;
        }

        nxt_unit_debug(ctx, "port{%d,%d} enqueue 1 read_socket notify %d",
                       (int) port->id.pid, (int) port->id.id, notify);

        /*
         * The READ_SOCKET marker is in the queue, so the datagram must
         * follow it: a dropped one would leave the reader one datagram
         * behind for good.  Never send it non-blocking.
         */
        flags = 0;
    }

    if (lib->callbacks.port_send != NULL) {
        ret = nxt_unit_port_send_cb(ctx, port, buf, buf_size,
                                    oob != NULL ? oob->buf : NULL,
                                    oob != NULL ? oob->size : 0, flags);

        nxt_unit_debug(ctx, "port{%d,%d} sendcb %d",
                       (int) port->id.pid, (int) port->id.id,
                       (int) ret);

    } else {
        ret = nxt_unit_sendmsg(ctx, port, port->out_fd, buf, buf_size, oob,
                               flags);

        nxt_unit_debug(ctx, "port{%d,%d} sendmsg %d",
                       (int) port->id.pid, (int) port->id.id,
                       (int) ret);
    }

    return ret;
}


static ssize_t
nxt_unit_sendmsg(nxt_unit_ctx_t *ctx, nxt_unit_port_t *port, int fd,
    const void *buf, size_t buf_size, const nxt_send_oob_t *oob, int flags)
{
    int                  err;
    ssize_t              n;
    struct iovec         iov[1];
    nxt_unit_impl_t      *lib;
    nxt_unit_ctx_impl_t  *ctx_impl;

    iov[0].iov_base = (void *) buf;
    iov[0].iov_len = buf_size;

retry:

    n = nxt_sendmsg(fd, iov, 1, oob, flags);

    if (nxt_slow_path(n == -1)) {
        err = errno;

        if (err == EINTR) {
            goto retry;
        }

        /*
         * A wake-up that cannot be delivered over a full socket is not a lost
         * wake-up: this is a datagram socket, so a full send buffer means
         * unread datagrams are already queued at the peer, whose poll() then
         * returns without the nudge.  If the wake-up went through the port
         * queue, only its READ_QUEUE notification is dropped: the message
         * stays in the queue, and nxt_unit_ctx_port_recv() reads the queue
         * before the socket on each call.  A caller that asked for a
         * non-blocking send (a wake-up from nxt_unit_unpark_rbufs()) must not
         * hang on that, so EAGAIN ends here with a debug line.  macOS and the
         * BSDs report a full datagram socket with ENOBUFS instead, so that
         * ends here too for such a send.
         */
        if ((flags & MSG_DONTWAIT) != 0
            && (err == NXT_EAGAIN || err == ENOBUFS))
        {
            nxt_unit_debug(ctx, "sendmsg(%d, %d): peer already has readable "
                           "data, non-blocking wake-up dropped",
                           fd, (int) buf_size);

            return 0;
        }

        /*
         * Severity is conditional on the context's lifecycle state:
         *
         *   - online (steady state OR deferred graceful drain): the
         *     peer should still be reachable, sendmsg failure
         *     indicates a real problem -> nxt_unit_alert.
         *   - !online (nxt_unit_quit() has flipped the context out of
         *     service): the peer is going away by design, so
         *     EPIPE/ECONNRESET-class errors are expected and would
         *     otherwise spam the log -> warn.
         *
         * Note: ctx_impl->quit_param is NOT a "shutdown in progress"
         * flag.  It is initialised to NXT_QUIT_GRACEFUL in
         * nxt_unit_ctx_init() as the default
         * "intended quit semantics" for the context, and is
         * re-asserted to GRACEFUL inside nxt_unit_quit's NORMAL branch
         * for broadcast purposes -- so it is GRACEFUL at steady state
         * too and cannot be used to distinguish steady state from
         * shutdown.  The unambiguous flag is ctx_impl->online.
         */
        lib = nxt_container_of(ctx->unit, nxt_unit_impl_t, unit);
        ctx_impl = nxt_container_of(ctx, nxt_unit_ctx_impl_t, ctx);

        /*
         * A router engine port whose peer has already closed is not an
         * application fault even while online: the router closes an
         * engine's port pair when a "listen_threads" decrease retires
         * that engine (nxt_router_thread_exit_handler()), and it does
         * not tell the applications that still hold a copy of the port,
         * so a response to a request that engine had handed out fails:
         * with ECONNREFUSED on the SOCK_DGRAM pairs used on Linux
         * (src/nxt_socketpair.c), with EPIPE or ECONNRESET on a stream
         * pair.  The request was abandoned on the router side already;
         * say so at warn level.
         *
         * That reasoning covers only the per-engine ports learned through
         * NEW_PORT/GET_PORT.  The main router port, the shared port and
         * the readiness descriptor have no such lifecycle: a broken one
         * of those is a real problem and keeps the alert, because for
         * some of its messages this log line is the only visible signal
         * (nxt_unit_mmap_release() ignores nxt_unit_send_shm_ack()'s
         * return value).
         */
        if (ctx_impl->online
            && !(port != NULL
                 && port != lib->router_port
                 && port != lib->shared_port
                 && (err == ECONNREFUSED || err == EPIPE
                     || err == ECONNRESET)))
        {
            nxt_unit_alert(ctx, "sendmsg(%d, %d) failed: %s (%d)",
                           fd, (int) buf_size, strerror(err), err);

        } else {
            nxt_unit_warn(ctx, "sendmsg(%d, %d) failed: %s (%d)",
                          fd, (int) buf_size, strerror(err), err);
        }

        /* Logging may change it, and a caller looks at it. */
        errno = err;

    } else {
        nxt_unit_debug(ctx, "sendmsg(%d, %d, %d): %d", fd, (int) buf_size,
                       (oob != NULL ? (int) oob->size : 0), (int) n);
    }

    return n;
}


/*
 * Waits until "fd" is readable, or until the router is gone.  Only the router
 * holds the read end of its port, so when it exits, for any reason, the write
 * end hangs up in every process and thread, and stays so.
 */

static int
nxt_unit_router_poll(nxt_unit_ctx_t *ctx, int fd, int router_fd)
{
    struct pollfd  fds[2];

    fds[0].fd = fd;
    fds[0].events = POLLIN;
    fds[0].revents = 0;

    fds[1].fd = router_fd;
    fds[1].events = 0;
    fds[1].revents = 0;

    if (poll(fds, 2, -1) == -1) {
        return (errno == EINTR) ? NXT_UNIT_AGAIN : NXT_UNIT_ERROR;
    }

    /* The messages sent before the router exited come first. */

    if (fds[0].revents != 0) {
        return NXT_UNIT_OK;
    }

    nxt_unit_debug(ctx, "the router is gone, revents %04X", fds[1].revents);

    return NXT_UNIT_ERROR;
}


static int
nxt_unit_ctx_port_recv(nxt_unit_ctx_t *ctx, nxt_unit_port_t *port,
    nxt_unit_read_buf_t *rbuf)
{
    return nxt_unit_ctx_port_wait(ctx, port, rbuf, -1);
}


/* With "router_fd" set, returns NXT_UNIT_ERROR also when the router is gone. */

static int
nxt_unit_ctx_port_wait(nxt_unit_ctx_t *ctx, nxt_unit_port_t *port,
    nxt_unit_read_buf_t *rbuf, int router_fd)
{
    int                   res, read;
    nxt_unit_impl_t       *lib;
    nxt_unit_ctx_impl_t   *ctx_impl;
    nxt_unit_port_impl_t  *port_impl;

    ctx_impl = nxt_container_of(ctx, nxt_unit_ctx_impl_t, ctx);
    port_impl = nxt_container_of(port, nxt_unit_port_impl_t, port);

    read = 0;

retry:

    if (port_impl->from_socket > 0) {
        if (port_impl->socket_rbuf != NULL
            && port_impl->socket_rbuf->size > 0)
        {
            port_impl->from_socket--;

            nxt_unit_rbuf_cpy(rbuf, port_impl->socket_rbuf);

            /*
             * The suspend buffer is not recycled through
             * nxt_unit_read_buf_get(), so clear its control data along with
             * its payload: descriptors named there now belong to rbuf, and
             * a leftover oob.size would offer them again.
             */
            port_impl->socket_rbuf->size = 0;
            nxt_socket_msg_oob_reset(&port_impl->socket_rbuf->oob);

            nxt_unit_debug(ctx, "port{%d,%d} use suspended message %d",
                           (int) port->id.pid, (int) port->id.id,
                           (int) rbuf->size);

            return NXT_UNIT_OK;
        }

    } else {
        res = nxt_unit_port_queue_recv(port, rbuf);

        if (res == NXT_UNIT_OK) {
            if (nxt_unit_is_read_socket(rbuf)) {
                port_impl->from_socket++;

                nxt_unit_debug(ctx, "port{%d,%d} dequeue 1 read_socket %d",
                               (int) port->id.pid, (int) port->id.id,
                               port_impl->from_socket);

                goto retry;
            }

            nxt_unit_debug(ctx, "port{%d,%d} dequeue %d",
                           (int) port->id.pid, (int) port->id.id,
                           (int) rbuf->size);

            return NXT_UNIT_OK;
        }
    }

    if (read) {
        return NXT_UNIT_AGAIN;
    }

    lib = nxt_container_of(ctx->unit, nxt_unit_impl_t, unit);

    /*
     * The messages of an application with its own port_recv() need not come
     * through "in_fd": poll() could miss them.
     */
    if (nxt_slow_path(router_fd != -1 && port->in_fd != -1
                      && lib->callbacks.port_recv == NULL))
    {
        res = nxt_unit_router_poll(ctx, port->in_fd, router_fd);
        if (res != NXT_UNIT_OK) {
            return res;
        }

    } else if (nxt_slow_path(ctx_impl->detached_retries > 0
                             && port->in_fd != -1))
    {
        res = nxt_unit_detached_poll(ctx, port->in_fd);
        if (res != NXT_UNIT_OK) {
            return res;
        }
    }

    res = nxt_unit_port_recv(ctx, port, rbuf);
    if (nxt_slow_path(res == NXT_UNIT_ERROR)) {
        return NXT_UNIT_ERROR;
    }

    read = 1;

    if (nxt_unit_is_read_queue(rbuf)) {
        nxt_unit_debug(ctx, "port{%d,%d} recv %d read_queue",
                       (int) port->id.pid, (int) port->id.id, (int) rbuf->size);

        goto retry;
    }

    nxt_unit_debug(ctx, "port{%d,%d} recvmsg %d",
                   (int) port->id.pid, (int) port->id.id,
                   (int) rbuf->size);

    if (res == NXT_UNIT_AGAIN) {
        return NXT_UNIT_AGAIN;
    }

    if (port_impl->from_socket > 0) {
        port_impl->from_socket--;

        return NXT_UNIT_OK;
    }

    /*
     * A QUIT with no READ_SOCKET mark ahead of it was not sent through
     * the queue, and no mark comes for it later.  The prototype writes a
     * QUIT to the bare socket of a worker whose queue it has not mapped
     * yet.  That worker has not sent PROCESS_READY.  A suspended QUIT
     * keeps the worker alive until SIGTERM.  A QUIT needs no order with
     * the queued messages, so act on it now.
     */
    if (nxt_unit_is_socket_quit(rbuf)) {
        nxt_unit_debug(ctx, "port{%d,%d} recv %d quit",
                       (int) port->id.pid, (int) port->id.id,
                       (int) rbuf->size);

        return NXT_UNIT_OK;
    }

    nxt_unit_debug(ctx, "port{%d,%d} suspend message %d",
                   (int) port->id.pid, (int) port->id.id,
                   (int) rbuf->size);

    if (port_impl->socket_rbuf == NULL) {
        port_impl->socket_rbuf = nxt_unit_read_buf_get(ctx);

        if (nxt_slow_path(port_impl->socket_rbuf == NULL)) {
            return NXT_UNIT_ERROR;
        }

        port_impl->socket_rbuf->size = 0;
    }

    if (port_impl->socket_rbuf->size > 0) {
        nxt_unit_alert(ctx, "too many port socket messages");

        return NXT_UNIT_ERROR;
    }

    nxt_unit_rbuf_cpy(port_impl->socket_rbuf, rbuf);

    nxt_socket_msg_oob_reset(&rbuf->oob);

    goto retry;
}


nxt_inline void
nxt_unit_rbuf_cpy(nxt_unit_read_buf_t *dst, nxt_unit_read_buf_t *src)
{
    memcpy(dst->buf, src->buf, src->size);
    dst->size = src->size;
    dst->oob.size = src->oob.size;
    dst->oob.truncated = src->oob.truncated;
    memcpy(dst->oob.buf, src->oob.buf, src->oob.size);
}


static int
nxt_unit_shared_port_recv(nxt_unit_ctx_t *ctx, nxt_unit_port_t *port,
    nxt_unit_read_buf_t *rbuf)
{
    int                   res;
    nxt_unit_ctx_impl_t   *ctx_impl;
    nxt_unit_port_impl_t  *port_impl;

    ctx_impl = nxt_container_of(ctx, nxt_unit_ctx_impl_t, ctx);
    port_impl = nxt_container_of(port, nxt_unit_port_impl_t, port);

retry:

    res = nxt_unit_app_queue_recv(ctx, port, rbuf);

    if (res == NXT_UNIT_OK) {
        return NXT_UNIT_OK;
    }

    if (res == NXT_UNIT_AGAIN) {

        /*
         * Bound the wait while a detached finish retry is pending, as
         * nxt_unit_ctx_port_recv() does.  Then the caller returns to its
         * loop and retries.  Without this, the caller blocks here until a
         * request comes.
         */

        if (nxt_slow_path(ctx_impl->detached_retries > 0
                          && port->in_fd != -1))
        {
            res = nxt_unit_detached_poll(ctx, port->in_fd);
            if (res != NXT_UNIT_OK) {
                return res;
            }
        }

        res = nxt_unit_port_recv(ctx, port, rbuf);
        if (nxt_slow_path(res == NXT_UNIT_ERROR)) {
            return NXT_UNIT_ERROR;
        }

        /*
         * A READ_QUEUE is a doorbell, not a message: consume it and
         * "goto retry" to re-check the queue.  A request enqueued without
         * a doorbell (position at or beyond depth_bound) is still found
         * here, by this or another worker woken by an earlier doorbell.
         * Clearing the legacy "notified" flag only matters for an older
         * router.
         */
        if (nxt_unit_is_read_queue(rbuf)) {
            nxt_app_queue_notification_received(port_impl->queue);

            nxt_unit_debug(ctx, "port{%d,%d} recv %d read_queue",
                           (int) port->id.pid, (int) port->id.id, (int) rbuf->size);

            goto retry;
        }
    }

    return res;
}


static int
nxt_unit_port_recv(nxt_unit_ctx_t *ctx, nxt_unit_port_t *port,
    nxt_unit_read_buf_t *rbuf)
{
    int              fd, err;
    size_t           oob_size;
    struct iovec     iov[1];
    nxt_unit_impl_t  *lib;

    lib = nxt_container_of(ctx->unit, nxt_unit_impl_t, unit);

    if (lib->callbacks.port_recv != NULL) {
        oob_size = sizeof(rbuf->oob.buf);

        rbuf->size = lib->callbacks.port_recv(ctx, port,
                                              rbuf->buf, sizeof(rbuf->buf),
                                              rbuf->oob.buf, &oob_size);

        nxt_unit_debug(ctx, "port{%d,%d} recvcb %d",
                       (int) port->id.pid, (int) port->id.id, (int) rbuf->size);

        if (nxt_slow_path(rbuf->size < 0)) {
            return NXT_UNIT_ERROR;
        }

        /*
         * oob_size is in/out: it goes in as the capacity of rbuf->oob.buf
         * and is expected to come back as the length of the control data
         * actually received.  A callback that reports "no message" without
         * assigning it leaves the capacity in place, and the control bytes
         * of the previous message are still in this recycled buffer: they
         * would then be parsed as a fresh SCM_RIGHTS and their descriptors
         * closed a second time, hitting a live port fd or, once the number
         * has been reused, an unrelated one.  Control data is only ever
         * carried by a message, so accept it only alongside one, and never
         * beyond the buffer.
         */
        if (nxt_slow_path(oob_size > sizeof(rbuf->oob.buf))) {
            nxt_unit_alert(ctx, "port{%d,%d} recvcb reported %d control bytes "
                           "for a %d byte buffer", (int) port->id.pid,
                           (int) port->id.id, (int) oob_size,
                           (int) sizeof(rbuf->oob.buf));

            oob_size = 0;
        }

        if (nxt_slow_path(rbuf->size == 0)) {
            oob_size = 0;
        }

        rbuf->oob.size = oob_size;
        /*
         * The callback reports a length, not msg_flags, so a truncation
         * cannot be carried across as such: a wrapper that sees MSG_CTRUNC
         * reports a read error instead, and the rbuf->size < 0 arm above
         * returns before any control data is parsed (go/port.go does exactly
         * this).  Nothing can therefore be inferred about truncation here;
         * clear the flag so that a previous message's MSG_CTRUNC, left in
         * this recycled buffer, cannot be read as this one's.
         */
        rbuf->oob.truncated = 0;

        return NXT_UNIT_OK;
    }

    iov[0].iov_base = rbuf->buf;
    iov[0].iov_len = sizeof(rbuf->buf);

    fd = port->in_fd;

retry:

    rbuf->size = nxt_recvmsg(fd, iov, 1, &rbuf->oob);

    if (nxt_slow_path(rbuf->size == -1)) {
        err = errno;

        /*
         * nxt_recvmsg() assigns oob.size only when recvmsg() succeeded, so
         * clear it here to keep "size 0 implies no control data" holding on
         * every exit of this function rather than by inspection of callers.
         */
        nxt_socket_msg_oob_reset(&rbuf->oob);

        if (err == EINTR) {
            goto retry;
        }

        if (err == EAGAIN) {
            nxt_unit_debug(ctx, "recvmsg(%d) failed: %s (%d)",
                           fd, strerror(err), err);

            return NXT_UNIT_AGAIN;
        }

        nxt_unit_alert(ctx, "recvmsg(%d) failed: %s (%d)",
                       fd, strerror(err), err);

        return NXT_UNIT_ERROR;
    }

    nxt_unit_debug(ctx, "recvmsg(%d): %d", fd, (int) rbuf->size);

    return NXT_UNIT_OK;
}


static int
nxt_unit_port_queue_recv(nxt_unit_port_t *port, nxt_unit_read_buf_t *rbuf)
{
    nxt_unit_port_impl_t  *port_impl;

    port_impl = nxt_container_of(port, nxt_unit_port_impl_t, port);

    rbuf->size = nxt_port_queue_recv(port_impl->queue, rbuf->buf);

    return (rbuf->size == -1) ? NXT_UNIT_AGAIN : NXT_UNIT_OK;
}


static int
nxt_unit_app_queue_recv(nxt_unit_ctx_t *ctx, nxt_unit_port_t *port,
    nxt_unit_read_buf_t *rbuf)
{
    nxt_bool_t            claimed;
    nxt_atomic_uint_t     count;
    uint32_t              cookie;
    nxt_app_queue_t       *queue;
    nxt_unit_impl_t       *lib;
    nxt_unit_ctx_impl_t   *ctx_impl;
    nxt_unit_port_impl_t  *port_impl;

    port_impl = nxt_container_of(port, nxt_unit_port_impl_t, port);
    queue = port_impl->queue;
    rbuf->claimed = 0;

retry:

    rbuf->size = nxt_app_queue_recv_claim(queue, rbuf->buf, &cookie,
                                          &claimed);

    nxt_unit_debug(NULL, "app_queue_recv: %d", (int) rbuf->size);

    if (rbuf->size >= (ssize_t) sizeof(nxt_port_msg_t)) {
        if (claimed) {
            NXT_USDT(queue__dequeue, cookie,
                     ((nxt_port_msg_t *) rbuf->buf)->stream);

            lib = nxt_container_of(ctx->unit, nxt_unit_impl_t, unit);

            if (lib->request_limit != 0) {
                ctx_impl = nxt_container_of(ctx, nxt_unit_ctx_impl_t, ctx);

                /*
                 * Another thread can use the context.  When request_count
                 * reaches the limit, one that ends a request can quit the
                 * context at once.  So hold off a quit first, until this
                 * request is in active_req.
                 */
                nxt_atomic_fetch_add(&ctx_impl->claimed, 1);
                rbuf->claimed = 1;

                count = nxt_atomic_fetch_add(&lib->request_count, 1) + 1;

                if (nxt_slow_path(count >= lib->request_limit)) {
                    nxt_unit_debug(ctx, "request limit reached");

                    /*
                     * A QUIT sent now to the thread that reads the port of
                     * this context can overtake this request.  With
                     * run_shared, nxt_unit_claim_done() quits after it.
                     */
                    if (!ctx_impl->run_shared || ctx != &lib->main_ctx.ctx) {
                        nxt_unit_send_quit(ctx, &lib->main_ctx,
                                           NXT_QUIT_GRACEFUL);
                    }
                }
            }

            return NXT_UNIT_OK;
        }

        nxt_unit_debug(NULL, "app_queue_recv: message cancelled");

        goto retry;
    }

    return (rbuf->size == -1) ? NXT_UNIT_AGAIN : NXT_UNIT_OK;
}


/*
 * Diagnostic table of recent close() sites.  A close is stamped with a
 * monotonic ticket and stored at "ticket % size"; the failure path finds
 * the prior closer of an fd by scanning the whole table for the
 * highest-ticket record that matches.
 *
 * Records are two-phase.  A record is published as in-flight BEFORE
 * calling close(): in a concurrent double close the loser can hit EBADF
 * and scan the table before the winner has returned from the kernel, so a
 * post-close stamp would leave exactly the racing case unattributed.  A
 * close that succeeds then commits its record; one that fails with EBADF
 * retracts it before scanning, while other errors (EINTR, EIO) commit it,
 * since Linux releases the descriptor on those too (slot locks are only
 * ever held for a few instructions, so all sites spin).  The scan trusts only committed records to name the
 * "prior closer": an in-flight record may belong to a concurrent close
 * that is itself about to fail, and competing on ticket would let one
 * loser name another loser instead of the real earlier close.  In-flight
 * records are instead reported as a concurrent close attempt, which also
 * covers the not-yet-committed winner.  The scan skips the caller's own
 * ticket as a second line of defense behind the retraction.
 *
 * Readers deliberately do NOT trust the shared ticket as a "published head":
 * the writer advances the ticket to choose its slot before it has populated
 * that slot, so a slot can momentarily still hold its previous occupant's
 * (valid-looking) record.  Selecting by max ticket sidesteps that window --
 * a not-yet-repopulated slot carries an old ticket and loses to the real
 * prior close.  Each slot's lock (nxt_atomic_try_lock = acquire barrier,
 * nxt_atomic_release = release barrier) then guarantees a reader samples a
 * whole record rather than a torn one.  A slot found locked is spun on,
 * not skipped: the holder may be the actual closer of the fd committing
 * its record, and no thread ever holds a slot lock for more than a few
 * instructions or takes another lock while holding one, so the spin is
 * short and cannot deadlock.
 */
#define NXT_UNIT_CLOSE_LOG_SIZE  256

typedef struct {
    nxt_atomic_t  lock;
    uintptr_t     ticket;
    int           fd;
    int           line;
    int           committed;
    const char    *from;
} nxt_unit_close_rec_t;

static nxt_unit_close_rec_t  nxt_unit_close_log[NXT_UNIT_CLOSE_LOG_SIZE];
static nxt_atomic_t          nxt_unit_close_ticket;


int
nxt_unit_close_impl(int fd, const char *from, int line)
{
    int                   res, err, published;
    int                   prior_found, prior_line, infl_found, infl_line;
    long                  i;
    uintptr_t             pos, prior_best, infl_best;
    const char            *prior_from, *infl_from;
    nxt_unit_close_rec_t  *own, *rec;

    /*
     * The macro always passes __func__, but a NULL here would both hit
     * "%s" in the alert and collide with from == NULL marking an empty
     * ring slot, silently publishing an invisible record.
     */
    if (nxt_slow_path(from == NULL)) {
        from = "unknown";
    }

    pos = nxt_atomic_fetch_add(&nxt_unit_close_ticket, 1);
    own = &nxt_unit_close_log[pos & (NXT_UNIT_CLOSE_LOG_SIZE - 1)];

    /*
     * Spin rather than try once: a slot briefly held by a scanner must
     * not cause a successful close to go unrecorded.
     */
    while (!nxt_atomic_try_lock(&own->lock)) {
        nxt_cpu_pause();
    }

    /*
     * A thread preempted between taking its ticket and locking the
     * slot can find the slot already recycled by newer closes; do
     * not overwrite a newer record with a stale one (serial-number
     * ticket comparison, see the scan below).
     */
    if (nxt_fast_path(own->from == NULL
                      || (intptr_t) (pos - own->ticket) > 0))
    {
        own->ticket = pos;
        own->fd = fd;
        own->line = line;
        own->committed = 0;
        own->from = from;

        published = 1;

    } else {
        published = 0;
    }

    nxt_atomic_release(&own->lock);

    res = close(fd);

    if (nxt_slow_path(res == -1)) {
        err = errno;

        /*
         * An EBADF close did not release any descriptor, so it is not a
         * prior closer: retract the record, or a later failure on a
         * reused fd number would misattribute it.  On any other error
         * (EINTR, EIO) Linux has still released the descriptor (POSIX
         * leaves it unspecified), so commit the record instead --
         * retracting would erase the only trace of a close that did
         * happen.  The slot may already have been recycled by a later
         * close; the ticket says whether it is still ours.
         */
        if (published) {
            while (!nxt_atomic_try_lock(&own->lock)) {
                nxt_cpu_pause();
            }

            if (own->ticket == pos) {
                if (err == EBADF) {
                    own->from = NULL;

                } else {
                    own->committed = 1;
                }
            }

            nxt_atomic_release(&own->lock);
        }

        /*
         * Name the most recent committed prior closer of this fd, and any
         * concurrent in-flight close attempt, if still on record.
         */
        prior_found = 0;
        prior_best = 0;
        prior_from = NULL;
        prior_line = 0;

        infl_found = 0;
        infl_best = 0;
        infl_from = NULL;
        infl_line = 0;

        for (i = 0; i < NXT_UNIT_CLOSE_LOG_SIZE; i++) {
            rec = &nxt_unit_close_log[i];

            /*
             * Spin rather than skip: a locked slot may be the actual
             * closer of this fd committing its record.
             */
            while (!nxt_atomic_try_lock(&rec->lock)) {
                nxt_cpu_pause();
            }

            /*
             * Serial-number comparisons: tickets wrap on 32-bit platforms,
             * and slots recycle every NXT_UNIT_CLOSE_LOG_SIZE closes, so
             * live tickets are always far closer than the wrap distance.
             */
            if (rec->from != NULL && rec->fd == fd && rec->ticket != pos) {

                if (rec->committed) {
                    if (!prior_found
                        || (intptr_t) (rec->ticket - prior_best) > 0)
                    {
                        prior_found = 1;
                        prior_best = rec->ticket;
                        prior_from = rec->from;
                        prior_line = rec->line;
                    }

                } else if (!infl_found
                           || (intptr_t) (rec->ticket - infl_best) > 0)
                {
                    infl_found = 1;
                    infl_best = rec->ticket;
                    infl_from = rec->from;
                    infl_line = rec->line;
                }
            }

            nxt_atomic_release(&rec->lock);
        }

        if (prior_found && infl_found) {
            nxt_unit_alert(NULL, "close(%d) failed at %s:%d: %s (%d); "
                           "fd previously closed at %s:%d; "
                           "concurrent close attempt at %s:%d",
                           fd, from, line, strerror(err), err,
                           prior_from, prior_line, infl_from, infl_line);

        } else if (prior_found) {
            nxt_unit_alert(NULL, "close(%d) failed at %s:%d: %s (%d); "
                           "fd previously closed at %s:%d",
                           fd, from, line, strerror(err), err,
                           prior_from, prior_line);

        } else if (infl_found) {
            nxt_unit_alert(NULL, "close(%d) failed at %s:%d: %s (%d); "
                           "concurrent close attempt at %s:%d",
                           fd, from, line, strerror(err), err,
                           infl_from, infl_line);

        } else {
            nxt_unit_alert(NULL, "close(%d) failed at %s:%d: %s (%d); "
                           "no recent close of this fd on record",
                           fd, from, line, strerror(err), err);
        }

        errno = err;

    } else {
        /*
         * Commit own record: only a completed successful close may be
         * named as a "prior closer" by the failure path.  The slot may
         * already have been recycled by a later close; the ticket says
         * whether it is still ours.
         */
        if (nxt_fast_path(published)) {
            while (!nxt_atomic_try_lock(&own->lock)) {
                nxt_cpu_pause();
            }

            if (own->ticket == pos) {
                own->committed = 1;
            }

            nxt_atomic_release(&own->lock);
        }

        nxt_unit_debug(NULL, "close(%d) at %s:%d: %d", fd, from, line, res);
    }

    return res;
}


static int
nxt_unit_fd_blocking(int fd)
{
    int  nb;

    nb = 0;

    if (nxt_slow_path(ioctl(fd, FIONBIO, &nb) == -1)) {
        nxt_unit_alert(NULL, "ioctl(%d, FIONBIO, 0) failed: %s (%d)",
                       fd, strerror(errno), errno);

        return NXT_UNIT_ERROR;
    }

    return NXT_UNIT_OK;
}


static nxt_int_t
nxt_unit_port_hash_test(nxt_lvlhsh_query_t *lhq, void *data)
{
    nxt_unit_port_t          *port;
    nxt_unit_port_hash_id_t  *port_id;

    port = data;
    port_id = (nxt_unit_port_hash_id_t *) lhq->key.start;

    if (lhq->key.length == sizeof(nxt_unit_port_hash_id_t)
        && port_id->pid == port->id.pid
        && port_id->id == port->id.id)
    {
        return NXT_OK;
    }

    return NXT_DECLINED;
}


static const nxt_lvlhsh_proto_t  lvlhsh_ports_proto  nxt_aligned(64) = {
    NXT_LVLHSH_DEFAULT,
    nxt_unit_port_hash_test,
    nxt_unit_lvlhsh_alloc,
    nxt_unit_lvlhsh_free,
};


static inline void
nxt_unit_port_hash_lhq(nxt_lvlhsh_query_t *lhq,
    nxt_unit_port_hash_id_t *port_hash_id,
    nxt_unit_port_id_t *port_id)
{
    port_hash_id->pid = port_id->pid;
    port_hash_id->id = port_id->id;

    if (nxt_fast_path(port_id->hash != 0)) {
        lhq->key_hash = port_id->hash;

    } else {
        lhq->key_hash = nxt_murmur_hash2(port_hash_id, sizeof(*port_hash_id));

        port_id->hash = lhq->key_hash;

        nxt_unit_debug(NULL, "calculate hash for port_id (%d, %d): %04X",
                       (int) port_id->pid, (int) port_id->id,
                       (int) port_id->hash);
    }

    lhq->key.length = sizeof(nxt_unit_port_hash_id_t);
    lhq->key.start = (u_char *) port_hash_id;
    lhq->proto = &lvlhsh_ports_proto;
    lhq->pool = NULL;
}


static int
nxt_unit_port_hash_add(nxt_lvlhsh_t *port_hash, nxt_unit_port_t *port)
{
    nxt_int_t                res;
    nxt_lvlhsh_query_t       lhq;
    nxt_unit_port_hash_id_t  port_hash_id;

    nxt_unit_port_hash_lhq(&lhq, &port_hash_id, &port->id);
    lhq.replace = 0;
    lhq.value = port;

    res = nxt_lvlhsh_insert(port_hash, &lhq);

    switch (res) {

    case NXT_OK:
        return NXT_UNIT_OK;

    default:
        return NXT_UNIT_ERROR;
    }
}


static nxt_unit_port_t *
nxt_unit_port_hash_find(nxt_lvlhsh_t *port_hash, nxt_unit_port_id_t *port_id,
    int remove)
{
    nxt_int_t                res;
    nxt_lvlhsh_query_t       lhq;
    nxt_unit_port_hash_id_t  port_hash_id;

    nxt_unit_port_hash_lhq(&lhq, &port_hash_id, port_id);

    if (remove) {
        res = nxt_lvlhsh_delete(port_hash, &lhq);

    } else {
        res = nxt_lvlhsh_find(port_hash, &lhq);
    }

    switch (res) {

    case NXT_OK:
        if (!remove) {
            nxt_unit_port_use(lhq.value);
        }

        return lhq.value;

    default:
        return NULL;
    }
}


static nxt_int_t
nxt_unit_request_hash_test(nxt_lvlhsh_query_t *lhq, void *data)
{
    return NXT_OK;
}


static const nxt_lvlhsh_proto_t  lvlhsh_requests_proto  nxt_aligned(64) = {
    NXT_LVLHSH_DEFAULT,
    nxt_unit_request_hash_test,
    nxt_unit_lvlhsh_alloc,
    nxt_unit_lvlhsh_free,
};


static int
nxt_unit_request_hash_add(nxt_unit_ctx_t *ctx,
    nxt_unit_request_info_t *req)
{
    uint32_t                      *stream;
    nxt_int_t                     res;
    nxt_lvlhsh_query_t            lhq;
    nxt_unit_ctx_impl_t           *ctx_impl;
    nxt_unit_request_info_impl_t  *req_impl;

    req_impl = nxt_container_of(req, nxt_unit_request_info_impl_t, req);
    if (req_impl->in_hash) {
        return NXT_UNIT_OK;
    }

    stream = &req_impl->stream;

    lhq.key_hash = nxt_murmur_hash2(stream, sizeof(*stream));
    lhq.key.length = sizeof(*stream);
    lhq.key.start = (u_char *) stream;
    lhq.proto = &lvlhsh_requests_proto;
    lhq.pool = NULL;
    lhq.replace = 0;
    lhq.value = req_impl;

    ctx_impl = nxt_container_of(ctx, nxt_unit_ctx_impl_t, ctx);

    pthread_mutex_lock(&ctx_impl->mutex);

    res = nxt_lvlhsh_insert(&ctx_impl->requests, &lhq);

    pthread_mutex_unlock(&ctx_impl->mutex);

    switch (res) {

    case NXT_OK:
        req_impl->in_hash = 1;
        return NXT_UNIT_OK;

    default:
        return NXT_UNIT_ERROR;
    }
}


static nxt_unit_request_info_t *
nxt_unit_request_hash_find(nxt_unit_ctx_t *ctx, uint32_t stream, int remove)
{
    nxt_int_t                     res;
    nxt_lvlhsh_query_t            lhq;
    nxt_unit_ctx_impl_t           *ctx_impl;
    nxt_unit_request_info_impl_t  *req_impl;

    lhq.key_hash = nxt_murmur_hash2(&stream, sizeof(stream));
    lhq.key.length = sizeof(stream);
    lhq.key.start = (u_char *) &stream;
    lhq.proto = &lvlhsh_requests_proto;
    lhq.pool = NULL;

    ctx_impl = nxt_container_of(ctx, nxt_unit_ctx_impl_t, ctx);

    pthread_mutex_lock(&ctx_impl->mutex);

    if (remove) {
        res = nxt_lvlhsh_delete(&ctx_impl->requests, &lhq);

    } else {
        res = nxt_lvlhsh_find(&ctx_impl->requests, &lhq);
    }

    pthread_mutex_unlock(&ctx_impl->mutex);

    switch (res) {

    case NXT_OK:
        req_impl = nxt_container_of(lhq.value, nxt_unit_request_info_impl_t,
                                    req);
        if (remove) {
            req_impl->in_hash = 0;
        }

        return lhq.value;

    default:
        return NULL;
    }
}


void
nxt_unit_log(nxt_unit_ctx_t *ctx, int level, const char *fmt, ...)
{
    int              log_fd, n;
    char             msg[NXT_MAX_ERROR_STR], *p, *end;
    pid_t            pid;
    va_list          ap;
    nxt_unit_impl_t  *lib;

    if (nxt_fast_path(ctx != NULL)) {
        lib = nxt_container_of(ctx->unit, nxt_unit_impl_t, unit);

        pid = lib->pid;
        log_fd = lib->log_fd;

    } else {
        pid = nxt_unit_pid;
        log_fd = STDERR_FILENO;
    }

    p = msg;
    end = p + sizeof(msg) - 1;

    p = nxt_unit_snprint_prefix(p, end, pid, level);

    va_start(ap, fmt);
    p += vsnprintf(p, end - p, fmt, ap);
    va_end(ap);

    if (nxt_slow_path(p > end)) {
        memcpy(end - 5, "[...]", 5);
        p = end;
    }

    *p++ = '\n';

    n = write(log_fd, msg, p - msg);
    if (nxt_slow_path(n < 0)) {
        fprintf(stderr, "Failed to write log: %.*s", (int) (p - msg), msg);
    }
}


void
nxt_unit_req_log(nxt_unit_request_info_t *req, int level, const char *fmt, ...)
{
    int                           log_fd, n;
    char                          msg[NXT_MAX_ERROR_STR], *p, *end;
    pid_t                         pid;
    va_list                       ap;
    nxt_unit_impl_t               *lib;
    nxt_unit_request_info_impl_t  *req_impl;

    if (nxt_fast_path(req != NULL)) {
        lib = nxt_container_of(req->ctx->unit, nxt_unit_impl_t, unit);

        pid = lib->pid;
        log_fd = lib->log_fd;

    } else {
        pid = nxt_unit_pid;
        log_fd = STDERR_FILENO;
    }

    p = msg;
    end = p + sizeof(msg) - 1;

    p = nxt_unit_snprint_prefix(p, end, pid, level);

    if (nxt_fast_path(req != NULL)) {
        req_impl = nxt_container_of(req, nxt_unit_request_info_impl_t, req);

        p += snprintf(p, end - p, "#%"PRIu32": ", req_impl->stream);
    }

    va_start(ap, fmt);
    p += vsnprintf(p, end - p, fmt, ap);
    va_end(ap);

    if (nxt_slow_path(p > end)) {
        memcpy(end - 5, "[...]", 5);
        p = end;
    }

    *p++ = '\n';

    n = write(log_fd, msg, p - msg);
    if (nxt_slow_path(n < 0)) {
        fprintf(stderr, "Failed to write log: %.*s", (int) (p - msg), msg);
    }
}


static const char * nxt_unit_log_levels[] = {
    "alert",
    "error",
    "warn",
    "notice",
    "info",
    "debug",
};


static char *
nxt_unit_snprint_prefix(char *p, char *end, pid_t pid, int level)
{
    struct tm        tm;
    struct timespec  ts;

    (void) clock_gettime(CLOCK_REALTIME, &ts);

#if (NXT_HAVE_LOCALTIME_R)
    (void) localtime_r(&ts.tv_sec, &tm);
#else
    tm = *localtime(&ts.tv_sec);
#endif

#if (NXT_DEBUG)
    p += snprintf(p, end - p,
                  "%4d/%02d/%02d %02d:%02d:%02d.%03d ",
                  tm.tm_year + 1900, tm.tm_mon + 1, tm.tm_mday,
                  tm.tm_hour, tm.tm_min, tm.tm_sec,
                  (int) ts.tv_nsec / 1000000);
#else
    p += snprintf(p, end - p,
                  "%4d/%02d/%02d %02d:%02d:%02d ",
                  tm.tm_year + 1900, tm.tm_mon + 1, tm.tm_mday,
                  tm.tm_hour, tm.tm_min, tm.tm_sec);
#endif

    p += snprintf(p, end - p,
                  "[%s] %d#%"PRIu64" [unit] ", nxt_unit_log_levels[level],
                  (int) pid,
                  (uint64_t) (uintptr_t) nxt_thread_get_tid());

    return p;
}


static void *
nxt_unit_lvlhsh_alloc(void *data, size_t size)
{
    int   err;
    void  *p;

    err = posix_memalign(&p, size, size);

    if (nxt_fast_path(err == 0)) {
        nxt_unit_debug(NULL, "posix_memalign(%d, %d): %p",
                       (int) size, (int) size, p);
        return p;
    }

    nxt_unit_alert(NULL, "posix_memalign(%d, %d) failed: %s (%d)",
                   (int) size, (int) size, strerror(err), err);
    return NULL;
}


static void
nxt_unit_lvlhsh_free(void *data, void *p)
{
    nxt_unit_free(NULL, p);
}


void *
nxt_unit_malloc(nxt_unit_ctx_t *ctx, size_t size)
{
    void  *p;

    p = malloc(size);

    if (nxt_fast_path(p != NULL)) {
#if (NXT_DEBUG_ALLOC)
        nxt_unit_debug(ctx, "malloc(%d): %p", (int) size, p);
#endif

    } else {
        nxt_unit_alert(ctx, "malloc(%d) failed: %s (%d)",
                       (int) size, strerror(errno), errno);
    }

    return p;
}


void
nxt_unit_free(nxt_unit_ctx_t *ctx, void *p)
{
#if (NXT_DEBUG_ALLOC)
    nxt_unit_debug(ctx, "free(%p)", p);
#endif

    free(p);
}


static int
nxt_unit_memcasecmp(const void *p1, const void *p2, size_t length)
{
    u_char        c1, c2;
    nxt_int_t     n;
    const u_char  *s1, *s2;

    s1 = p1;
    s2 = p2;

    while (length-- != 0) {
        c1 = *s1++;
        c2 = *s2++;

        /* Equal bytes need no case folding. */

        if (c1 != c2) {
            c1 = nxt_lowcase(c1);
            c2 = nxt_lowcase(c2);

            n = c1 - c2;

            if (n != 0) {
                return n;
            }
        }
    }

    return 0;
}


#if (NXT_TESTS)

/* Lets the C tests compare nxt_unit_memcasecmp() with the old loop. */

int
nxt_unit_test_memcasecmp(const void *p1, const void *p2, size_t length)
{
    return nxt_unit_memcasecmp(p1, p2, length);
}

#endif
