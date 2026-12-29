
/*
 * Copyright (C) Max Romanov
 * Copyright (C) NGINX, Inc.
 */

#ifndef _NXT_PORT_MEMORY_H_INCLUDED_
#define _NXT_PORT_MEMORY_H_INCLUDED_


#define PORT_MMAP_MIN_SIZE (3 * sizeof(uint32_t))

typedef struct nxt_port_mmap_header_s nxt_port_mmap_header_t;
typedef struct nxt_port_mmap_handler_s nxt_port_mmap_handler_t;

void nxt_port_mmaps_destroy(nxt_port_mmaps_t *port_mmaps, nxt_bool_t free_elts);

/*
 * Allocates nxt_but_t structure from task's thread engine mem_pool, assigns
 * this buf 'mem' pointers to first available shared mem bucket(s). 'size'
 * used as a hint to acquire several successive buckets if possible.
 */
nxt_buf_t *
nxt_port_mmap_get_buf(nxt_task_t *task, nxt_port_mmaps_t *mmaps, size_t size);

nxt_int_t nxt_port_mmap_increase_buf(nxt_task_t *task, nxt_port_mmaps_t *mmaps,
    nxt_buf_t *b, size_t size, size_t min_size);

/*
 * The process of "port" has "b" and releases its chunks.  "b" must not be
 * completed yet.
 */
void nxt_port_mmap_buf_sent(nxt_port_t *port, nxt_buf_t *b);

/* The first chunk of "b" was not released, nor taken for another buffer. */
nxt_bool_t nxt_port_mmap_buf_held(nxt_buf_t *b);

/*
 * A descriptor of the outgoing segment for process "pid", which the caller
 * closes, or -1.  After -1 the descriptor of the segment itself can be sent,
 * and nxt_port_mmaps_reclaim() skips the segment.  Call it under the mutex
 * of the segments.
 */
nxt_fd_t nxt_port_mmap_fd_dup(nxt_task_t *task,
    nxt_port_mmap_handler_t *mmap_handler, nxt_pid_t pid);

/*
 * Process "pid" does not exist, and no child of it has the segment mapped.
 * Where the second part cannot be known, the result is 0, see
 * nxt_port_mmap_fd_dup().
 */
nxt_bool_t nxt_port_mmap_holder_gone(nxt_port_mmap_handler_t *mmap_handler,
    nxt_pid_t pid);

/* Releases the chunks that processes which died still have. */
void nxt_port_mmaps_reclaim(nxt_task_t *task, nxt_port_mmaps_t *mmaps);

nxt_port_mmap_handler_t *
nxt_port_incoming_port_mmap(nxt_task_t *task, nxt_process_t *process,
    nxt_fd_t fd);

void
nxt_port_mmap_write(nxt_task_t *task, nxt_port_t *port,
    nxt_port_send_msg_t *msg, nxt_sendbuf_coalesce_t *sb, void *mmsg_buf);

void
nxt_port_mmap_read(nxt_task_t *task, nxt_port_recv_msg_t *msg);

enum nxt_port_method_e {
    NXT_PORT_METHOD_ANY = 0,
    NXT_PORT_METHOD_PLAIN,
    NXT_PORT_METHOD_MMAP
};

typedef enum nxt_port_method_e nxt_port_method_t;

nxt_port_method_t
nxt_port_mmap_get_method(nxt_task_t *task, nxt_port_t *port, nxt_buf_t *b);

nxt_int_t nxt_shm_open(nxt_task_t *task, size_t size);
nxt_int_t nxt_shm_read(nxt_task_t *task, nxt_fd_t fd, void *dst,
    size_t size);

void nxt_process_broadcast_shm_ack(nxt_task_t *task, nxt_process_t *process);

#if (NXT_TESTS)
/* The segment array growth and the segment creation, for the limit test. */
nxt_port_mmap_t *nxt_port_test_mmap_at(nxt_port_mmaps_t *mmaps, uint32_t i);
nxt_port_mmap_handler_t *nxt_port_test_new_port_mmap(nxt_task_t *task,
    nxt_port_mmaps_t *mmaps, nxt_int_t n);
#endif

#endif /* _NXT_PORT_MEMORY_H_INCLUDED_ */
