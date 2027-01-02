
/*
 * Copyright (C) Igor Sysoev
 * Copyright (C) NGINX, Inc.
 */

#include <nxt_main.h>
#include <nxt_socket_msg.h>
#include <nxt_port_queue.h>
#include <nxt_port_memory_int.h>
#include <nxt_usdt.h>


/*
 * port->socket_msg: the one socket message that was read ahead of its
 * READ_SOCKET marker.  It is kept until the marker arrives, or until the
 * next such message takes its place.  dropped_after counts the datagrams
 * refused after it; their markers come after its marker.  A negative
 * port->from_socket counts the markers of messages that are done with.
 * The counts of marks by sender are here too, so that nxt_port_t keeps its
 * layout: see nxt_port_read_orphaned().  So is the timer that looks again at
 * a sender that REMOVE_PID came for while its process still existed.
 */
typedef struct {
    nxt_port_recv_msg_t  msg;
    nxt_int_t            dropped_after;

    nxt_array_t          *senders;    /* of nxt_port_mark_sender_t */
    /* Set when a socket message was not counted: then no mark is given up. */
    nxt_bool_t           lost;

    nxt_port_t           *port;
    nxt_timer_t          timer;
    nxt_msec_t           delay;
    nxt_bool_t           watching;    /* the timer holds a port reference */
} nxt_port_suspended_msg_t;


#define NXT_PORT_MAX_ENQUEUE_BUF_SIZE \
          (int) (NXT_PORT_QUEUE_MSG_SIZE - sizeof(nxt_port_msg_t))


/*
 * The first and the last delay a paced retry waits, in milliseconds.  The
 * first is short because most shortages are: the common case is one failed
 * send and then a retry that works, and a millisecond costs that case
 * nothing measurable.  The cap is what a shortage that lasts settles at, and
 * is the retry latency this trades for not spinning -- see the comment on
 * nxt_port_retry_later().
 */
#define NXT_PORT_RETRY_MIN_DELAY  1
#define NXT_PORT_RETRY_MAX_DELAY  32

/* The delay of nxt_port_socket_flush() in a shortage, in nanoseconds. */
#define NXT_PORT_FLUSH_DELAY      1000000


static uint8_t nxt_port_enqueue_buf(nxt_task_t *task, nxt_port_msg_t *pm,
    void *qbuf, nxt_buf_t *b);
static nxt_int_t nxt_port_socket_send(nxt_task_t *task, nxt_port_t *port,
    nxt_uint_t type, nxt_fd_t fd, nxt_fd_t fd2, uint32_t stream,
    nxt_port_id_t reply_port, nxt_buf_t *b, nxt_bool_t skip_backlogged);
static nxt_int_t nxt_port_msg_chk_insert(nxt_task_t *task, nxt_port_t *port,
    nxt_port_send_msg_t *msg, nxt_bool_t skip_backlogged);
static nxt_port_send_msg_t *nxt_port_msg_alloc(const nxt_port_send_msg_t *m);
static nxt_port_send_msg_t *nxt_port_msg_reserve(const nxt_port_send_msg_t *m);
static nxt_int_t nxt_port_msg_dup_fds(nxt_port_send_msg_t *msg);
static void nxt_port_drop_ahead(nxt_port_t *port);
static nxt_int_t nxt_port_write_msgs(nxt_task_t *task, void *obj,
    void *data, nxt_bool_t *send_failed);
static void nxt_port_write_handler(nxt_task_t *task, void *obj, void *data);
static nxt_port_send_msg_t *nxt_port_msg_first(nxt_port_t *port);
nxt_inline nxt_bool_t nxt_port_msg_has_fd(const nxt_port_send_msg_t *msg);
nxt_inline void nxt_port_msg_fd_uncount_locked(nxt_port_t *port,
    nxt_port_send_msg_t *msg);
static void nxt_port_msg_fd_uncount(nxt_port_t *port,
    nxt_port_send_msg_t *msg);
nxt_inline void nxt_port_msg_close_fd(nxt_port_send_msg_t *msg);
nxt_inline void nxt_port_close_fds(nxt_fd_t *fd);
static nxt_buf_t *nxt_port_buf_completion(nxt_task_t *task,
    nxt_port_t *port, nxt_buf_t *b, size_t sent, nxt_bool_t mmap_mode);
static nxt_bool_t nxt_port_is_closed_app(nxt_port_t *port);
static nxt_bool_t nxt_port_queue_closed(nxt_port_t *port);
static nxt_bool_t nxt_port_can_rearm(nxt_port_t *port);
static void nxt_port_unwatch(nxt_task_t *task, nxt_port_t *port);
static nxt_port_send_msg_t *nxt_port_msg_insert_tail(nxt_port_t *port,
    nxt_port_send_msg_t *msg);
static void nxt_port_read_handler(nxt_task_t *task, void *obj, void *data);
static void nxt_port_queue_read_handler(nxt_task_t *task, void *obj,
    void *data);
static void nxt_port_read_msg_process(nxt_task_t *task, nxt_port_t *port,
    nxt_port_recv_msg_t *msg);
static nxt_buf_t *nxt_port_buf_alloc(nxt_port_t *port);
static void nxt_port_buf_free(nxt_port_t *port, nxt_buf_t *b);
static void nxt_port_frag_unaccount(nxt_port_t *port,
    nxt_port_recv_msg_t *fmsg);
static void nxt_port_frag_evict(nxt_task_t *task, nxt_port_t *port,
    nxt_port_recv_msg_t *msg);
static void nxt_port_frag_drop(nxt_task_t *task, nxt_port_t *port,
    nxt_port_recv_msg_t *fmsg, nxt_bool_t in_hash);
static void nxt_port_frag_bufs_release(nxt_task_t *task, nxt_port_t *port,
    nxt_buf_t *b);
static nxt_int_t nxt_port_announce(nxt_task_t *task, nxt_port_t *port);
static void nxt_port_rearm_now(nxt_task_t *task, nxt_port_t *port);
static void nxt_port_retry_later(nxt_task_t *task, nxt_port_t *port);
static void nxt_port_retry_handler(nxt_task_t *task, void *obj, void *data);
static void nxt_port_rearm_work_handler(nxt_task_t *task, void *obj,
    void *data);
static void nxt_port_error_handler(nxt_task_t *task, void *obj, void *data);


#define NXT_PORT_RESERVED_MSGS  16

/* See nxt_port_msg_reserve(). */
static nxt_port_send_msg_t  nxt_port_reserved_msgs[NXT_PORT_RESERVED_MSGS];
static nxt_atomic_t         nxt_port_reserved_busy[NXT_PORT_RESERVED_MSGS];

#if (NXT_TESTS)
static nxt_uint_t  nxt_port_test_msg_alloc_failure_count;

nxt_uint_t  nxt_port_test_broadcasts;

nxt_uint_t  nxt_port_test_write_dispatches;


void
nxt_port_test_msg_alloc_failures(nxt_uint_t failures)
{
    nxt_port_test_msg_alloc_failure_count = failures;
}


/*
 * Public wrapper that lets src/test/nxt_port_fail_test.c invoke the
 * static nxt_port_error_handler() directly with a synthesised port
 * and queued message — used to verify that the "queued, then write
 * failed" cleanup matches the ordering the cert/script/socket reply
 * paths now mirror after the audit fix (close fd first, queue buffer
 * completion second).  Pass NULL for `data` so use_delta does not
 * decrement for the "obj == data" case — the test owns the port
 * reference and releases it explicitly.
 */
void
nxt_port_test_run_error_handler(nxt_task_t *task, nxt_port_t *port)
{
    nxt_port_error_handler(task, &port->socket, NULL);
}


/*
 * Public wrapper that lets src/test/nxt_port_fd_test.c invoke the static
 * nxt_port_read_msg_process() directly with a synthesised port and message
 * -- used to verify the tail close of whatever a dispatch leaves in
 * msg->fd[], and the close in the last-fragment merge that runs before
 * msg->fd[0] is overwritten by the assembled message's own descriptors
 * (freeunitorg/freeunit#342, "port: close the descriptors a handler does
 * not take").
 */
void
nxt_port_test_run_read_msg_process(nxt_task_t *task, nxt_port_t *port,
    nxt_port_recv_msg_t *msg)
{
    nxt_port_read_msg_process(task, port, msg);
}

#endif


nxt_int_t
nxt_port_socket_init(nxt_task_t *task, nxt_port_t *port, size_t max_size)
{
    nxt_int_t     sndbuf, rcvbuf, size;
    nxt_socket_t  snd, rcv;

    port->socket.task = task;

    port->pair[0] = -1;
    port->pair[1] = -1;

    if (nxt_slow_path(nxt_socketpair_create(task, port->pair) != NXT_OK)) {
        goto socketpair_fail;
    }

    snd = port->pair[1];

    sndbuf = nxt_socket_getsockopt(task, snd, SOL_SOCKET, SO_SNDBUF);
    if (nxt_slow_path(sndbuf < 0)) {
        goto getsockopt_fail;
    }

    rcv = port->pair[0];

    rcvbuf = nxt_socket_getsockopt(task, rcv, SOL_SOCKET, SO_RCVBUF);
    if (nxt_slow_path(rcvbuf < 0)) {
        goto getsockopt_fail;
    }

    if (max_size == 0) {
        max_size = 16 * 1024;
    }

    if ((size_t) sndbuf < max_size) {
        /*
         * On Unix domain sockets
         *   Linux uses 224K on both send and receive directions;
         *   FreeBSD, MacOSX, NetBSD, and OpenBSD use 2K buffer size
         *   on send direction and 4K buffer size on receive direction;
         *   Solaris uses 16K on send direction and 5K on receive direction.
         */
        (void) nxt_socket_setsockopt(task, snd, SOL_SOCKET, SO_SNDBUF,
                                     max_size);

        sndbuf = nxt_socket_getsockopt(task, snd, SOL_SOCKET, SO_SNDBUF);
        if (nxt_slow_path(sndbuf < 0)) {
            goto getsockopt_fail;
        }

        size = sndbuf * 4;

        if (rcvbuf < size) {
            (void) nxt_socket_setsockopt(task, rcv, SOL_SOCKET, SO_RCVBUF,
                                         size);

            rcvbuf = nxt_socket_getsockopt(task, rcv, SOL_SOCKET, SO_RCVBUF);
            if (nxt_slow_path(rcvbuf < 0)) {
                goto getsockopt_fail;
            }
        }
    }

    port->max_size = nxt_min(max_size, (size_t) sndbuf);
    port->max_share = (64 * 1024);

    return NXT_OK;

getsockopt_fail:

    nxt_socket_close(task, port->pair[0]);
    nxt_socket_close(task, port->pair[1]);

socketpair_fail:

    /* nxt_port_release() must not close the numbers again. */
    port->pair[0] = -1;
    port->pair[1] = -1;

    return NXT_ERROR;
}


void
nxt_port_write_enable(nxt_task_t *task, nxt_port_t *port)
{
    port->socket.fd = port->pair[1];
    port->socket.log = &nxt_main_log;
    port->socket.write_ready = 1;

    port->engine = task->thread->engine;

    port->socket.write_work_queue = &port->engine->fast_work_queue;
    port->socket.write_handler = nxt_port_write_handler;
    port->socket.error_handler = nxt_port_error_handler;
}


void
nxt_port_write_close(nxt_port_t *port)
{
    /*
     * The descriptor closed here never has an event, and so has nothing to
     * remove: the write end of a port before nxt_port_write_enable(), or of
     * the process's own port, which is only read.
     */
    nxt_socket_close(port->socket.task, port->pair[1]);
    port->pair[1] = -1;
}


nxt_inline nxt_bool_t
nxt_port_msg_is_reserved(const nxt_port_send_msg_t *msg)
{
    /* Addresses as integers: a message from the heap is another object. */
    return (uintptr_t) msg - (uintptr_t) nxt_port_reserved_msgs
           < sizeof(nxt_port_reserved_msgs);
}


static void
nxt_port_release_send_msg(nxt_port_send_msg_t *msg)
{
    if (msg->allocated) {

        if (nxt_slow_path(nxt_port_msg_is_reserved(msg))) {
            nxt_atomic_store_release(&nxt_port_reserved_busy[
                                          msg - nxt_port_reserved_msgs], 0);
            return;
        }

        nxt_free(msg);
    }
}


/*
 * Give up on a message that nxt_port_write_msgs() is dropping.  Complete
 * what it still owns.
 *
 * This applies only to a message not yet in port->messages, msg->link.next
 * == NULL: the caller's stack copy from the nxt_port_msg_chk_insert()
 * NXT_DECLINED branch.  It cannot double-complete, because the
 * nxt_port_error_handler() the caller raises next completes only what the
 * queue holds, and this message was never in it.
 *
 * nxt_port_socket_write2() answers NXT_OK on the paths that still reach
 * here, on purpose.  Callers that ignore the return rely on the port to
 * finish what they handed it, such as the START_PROCESS deadline in
 * src/nxt_router_app.c; skipping this call would orphan those buffers instead.
 * The inline first fragment of a send to a dead peer no longer comes this
 * way: nothing of it was consumed, so it is reported and stays the
 * caller's.
 *
 * Close descriptors first, then complete buffers -- the order
 * nxt_port_error_handler() uses.
 */

static void
nxt_port_msg_drop(nxt_task_t *task, nxt_port_send_msg_t *msg)
{
    nxt_buf_t         *b, *next;
    nxt_work_queue_t  *wq;

    nxt_port_msg_close_fd(msg);

    wq = &task->thread->engine->fast_work_queue;

    for (b = msg->buf; b != NULL; b = next) {
        next = b->next;
        b->next = NULL;

        if (nxt_buf_is_sync(b)) {
            continue;
        }

        nxt_work_queue_add(wq, b->completion_handler, task, b, b->parent);
    }

    msg->buf = NULL;

    nxt_port_release_send_msg(msg);
}


nxt_int_t
nxt_port_socket_write2(nxt_task_t *task, nxt_port_t *port, nxt_uint_t type,
    nxt_fd_t fd, nxt_fd_t fd2, uint32_t stream, nxt_port_id_t reply_port,
    nxt_buf_t *b)
{
    return nxt_port_socket_send(task, port, type, fd, fd2, stream, reply_port,
                                b, 0);
}


/*
 * Send a READ_QUEUE doorbell unless the port is backlogged: the socket
 * buffer is full or earlier messages still wait in port->messages.  Then the
 * peer has unread doorbells and this one is redundant.  The test and the
 * send decision share one port->write_mutex critical section, in
 * nxt_port_msg_chk_insert().  A skipped doorbell is not queued and answers
 * NXT_DONE.
 */

nxt_int_t
nxt_port_socket_doorbell(nxt_task_t *task, nxt_port_t *port, uint32_t stream,
    nxt_port_id_t reply_port)
{
    return nxt_port_socket_send(task, port, NXT_PORT_MSG_READ_QUEUE, -1, -1,
                                stream, reply_port, NULL, 1);
}


static nxt_int_t
nxt_port_socket_send(nxt_task_t *task, nxt_port_t *port, nxt_uint_t type,
    nxt_fd_t fd, nxt_fd_t fd2, uint32_t stream, nxt_port_id_t reply_port,
    nxt_buf_t *b, nxt_bool_t skip_backlogged)
{
    int                  notify;
    uint8_t              qmsg_size;
    nxt_int_t            res;
    nxt_bool_t           enqueued, send_failed, can_enqueue;
    nxt_port_send_msg_t  msg;
    struct {
        nxt_port_msg_t   pm;
        uint8_t          buf[NXT_PORT_MAX_ENQUEUE_BUF_SIZE];
    } qmsg;

    enqueued = 0;
    send_failed = 0;

    msg.link.next = NULL;
    msg.link.prev = NULL;

    msg.buf = b;
    msg.share = 0;
    msg.fd[0] = fd;
    msg.fd[1] = fd2;
    msg.close_fd = (type & NXT_PORT_MSG_CLOSE_FD) != 0;
    msg.allocated = 0;

    /*
     * Set the flag here, from the type the caller asked for.  The shared
     * queue branch below can change the socket message into a READ_QUEUE
     * wake-up, and nxt_port_msg_chk_insert() copies the message.  The flag
     * is written once, before the message is published under
     * port->write_mutex.  Only the sender reads it, after that.  So the
     * flag needs no lock of its own.
     */
    msg.peer_may_be_gone = ((type & NXT_PORT_MSG_MASK) == _NXT_PORT_MSG_QUIT);

    /*
     * Set port->quit_sent before the QUIT can reach the shared queue.
     * A wake-up that is already pending then covers the QUIT as well.
     */
    if (msg.peer_may_be_gone) {
        (void) nxt_atomic_cmp_set(&port->quit_sent, 0, 1);
    }

    msg.port_msg.stream = stream;
    msg.port_msg.pid = nxt_pid;
    msg.port_msg.reply_port = reply_port;
    msg.port_msg.type = type & NXT_PORT_MSG_MASK;
    msg.port_msg.last = (type & NXT_PORT_MSG_LAST) != 0;
    msg.port_msg.mmap = 0;
    msg.port_msg.nf = 0;
    msg.port_msg.mf = 0;

    if (port->queue != NULL && type != _NXT_PORT_MSG_READ_QUEUE) {

        /*
         * Empty message, or a single non-chained buffer that either fits
         * the shared-queue slot or is a port mmap.  Chained and oversized
         * non-mmap buffers take the socket path instead.
         */
        can_enqueue = (b == NULL
                       || (b->next == NULL
                           && (nxt_buf_mem_used_size(&b->mem)
                                   <= NXT_PORT_MAX_ENQUEUE_BUF_SIZE
                               || nxt_buf_is_port_mmap(b))));

        /*
         * A QUIT goes into the shared queue like any other message.
         * A worker that is still in nxt_unit_init() holds only one socket
         * message with no queue marker ("too many port socket messages").
         * A QUIT on the socket would be a second one.  So the wake-up for
         * a QUIT is a plain READ_QUEUE.  msg.peer_may_be_gone, set above,
         * still marks it as a QUIT.  A failed wake-up to a worker that is
         * gone is then logged at info.
         */
        if (fd == -1 && can_enqueue) {
            qmsg.pm = msg.port_msg;

            qmsg_size = sizeof(qmsg.pm);

            if (b != NULL) {
                qmsg_size += nxt_port_enqueue_buf(task, &qmsg.pm, qmsg.buf, b);
            }

            res = nxt_port_queue_send(port->queue, &qmsg, qmsg_size, &notify);

            nxt_debug(task, "port{%d,%d} %d: enqueue %d notify %d, %d",
                      (int) port->pid, (int) port->id, port->socket.fd,
                      (int) qmsg_size, notify, res);

            if (nxt_slow_path(res == NXT_ERROR)) {
                goto queue_broken;
            }

            if (b != NULL && nxt_fast_path(res == NXT_OK)) {
                b->mem.pos = b->mem.free;

                if (qmsg.pm.mmap) {
                    b->is_port_mmap_sent = 1;
                    nxt_port_mmap_buf_sent(port, b);
                }

                nxt_work_queue_add(&task->thread->engine->fast_work_queue,
                                   b->completion_handler, task, b, b->parent);
            }

            if (notify == 0) {
                if (res == NXT_OK) {
                    NXT_USDT(port__send, stream, type & NXT_PORT_MSG_MASK);
                }

                return res;
            }

            /*
             * The payload is in the shared queue and its completion is
             * already queued: b belongs to the port from here on, whatever
             * becomes of the wake-up below.
             */
            enqueued = 1;

            msg.port_msg.type = _NXT_PORT_MSG_READ_QUEUE;
            msg.buf = NULL;

        } else {
            qmsg.buf[0] = _NXT_PORT_MSG_READ_SOCKET;

            res = nxt_port_queue_send(port->queue, qmsg.buf, 1, &notify);

            nxt_debug(task, "port{%d,%d} %d: enqueue 1 notify %d, %d",
                      (int) port->pid, (int) port->id, port->socket.fd,
                      notify, res);

            if (nxt_slow_path(res == NXT_ERROR)) {
                goto queue_broken;
            }

            if (nxt_slow_path(res == NXT_AGAIN)) {
                return NXT_AGAIN;
            }
        }
    }

    res = nxt_port_msg_chk_insert(task, port, &msg, skip_backlogged);
    if (nxt_fast_path(res == NXT_DECLINED)) {
        /*
         * Inline, with this stack copy: the answer is whether the port took
         * the message, not whether the call ran.  On NXT_ERROR nothing of it
         * was consumed, so the caller still owns fd, fd2 and b -- the
         * contract in src/nxt_port.h, and the same state this function
         * already answers for the allocation failure above.
         */
        res = nxt_port_write_msgs(task, &port->socket, &msg, &send_failed);
    }

    if (nxt_slow_path(res != NXT_OK && enqueued)) {
        /*
         * Only the wake-up failed.  The buffer already went into the shared
         * queue above, with its completion queued, so answering anything
         * but NXT_OK would hand back a buffer this function no longer owns
         * -- and a caller that cleans up after a failed write would
         * complete it a second time.  nxt_runtime_port_send_quit()
         * (src/nxt_runtime.c) is such a caller.
         *
         * The message sits in the queue, but nothing told the peer to look.
         * nxt_port_queue_send() raises "notify" only on the 0-to-1
         * transition (src/nxt_port_queue.h), so later enqueues on this port
         * stay silent while this item keeps nitems above zero.
         *
         * After EAGAIN the peer still gets it.  That errno means the socket
         * holds data the peer has not read, and nxt_port_queue_read_handler()
         * drains the ring before it reads the socket, so the next read pass
         * takes this item too.
         *
         * ENOBUFS and ENOMEM promise nothing: nxt_socketpair_send() maps
         * both to NXT_AGAIN as well (src/nxt_socketpair.c), and they mean
         * the system could not allocate for the call, not that the peer
         * owes this port a read.
         *
         * So record that a marker is owed and re-arm.  nxt_port_announce()
         * sends it from the stack with no allocation, either here on this
         * port's own engine or from the item nxt_port_rearm() posts.
         *
         * Unless the send failed outright.  Then it did not hit a transient
         * condition: nxt_socketpair_send() answers NXT_AGAIN for EAGAIN,
         * ENOBUFS and ENOMEM and retries EINTR, so everything that reaches
         * here is an error that will not get better -- a dead peer
         * routinely, and EMSGSIZE or EBADF otherwise.  Every one of them
         * ends this port: the marker can never be delivered, and re-arming
         * the write event only brings this function back to fail the same
         * send, leaving another queued error handler each pass while the
         * event stays armed on a port that is about to be freed.
         */

        if (nxt_fast_path(!send_failed)) {
            nxt_atomic_fetch_add(&port->announce, 1);

            nxt_port_rearm(task, port);
        }

        res = NXT_OK;
    }

    /*
     * Only an accepted message fires.  The queue branch can turn msg into
     * a READ_QUEUE marker, so the probe takes the arguments of the call.
     */
    if (res == NXT_OK) {
        NXT_USDT(port__send, stream, type & NXT_PORT_MSG_MASK);
    }

    return res;

queue_broken:

    /*
     * The peer broke the shared queue and nxt_nncq.h gave up on it.
     * Nothing of the message was consumed, so the caller still owns fd,
     * fd2 and b, as after a send to a dead peer.  Later messages meet the
     * same bounded retries: the queue cannot be dropped from a port that
     * other engines send on.
     */

    nxt_alert(task, "port{%d,%d} %d: shared queue is broken; "
              "message type %d stream #%uD refused",
              (int) port->pid, (int) port->id, port->socket.fd,
              (int) msg.port_msg.type, stream);

    return NXT_ERROR;
}


static uint8_t
nxt_port_enqueue_buf(nxt_task_t *task, nxt_port_msg_t *pm, void *qbuf,
    nxt_buf_t *b)
{
    ssize_t                  size;
    nxt_port_mmap_msg_t      *mm;
    nxt_port_mmap_header_t   *hdr;
    nxt_port_mmap_handler_t  *mmap_handler;

    size = nxt_buf_mem_used_size(&b->mem);

    if (size <= NXT_PORT_MAX_ENQUEUE_BUF_SIZE) {
        nxt_memcpy(qbuf, b->mem.pos, size);

        return size;
    }

    mmap_handler = b->parent;
    hdr = mmap_handler->hdr;
    mm = qbuf;

    mm->mmap_id = hdr->id;
    mm->chunk_id = nxt_port_mmap_chunk_id(hdr, b->mem.pos);
    mm->size = nxt_buf_mem_used_size(&b->mem);

    pm->mmap = 1;

    nxt_debug(task, "mmap_msg={%D, %D, %D}", mm->mmap_id, mm->chunk_id,
              mm->size);

    return sizeof(nxt_port_mmap_msg_t);
}


static nxt_int_t
nxt_port_msg_chk_insert(nxt_task_t *task, nxt_port_t *port,
    nxt_port_send_msg_t *msg, nxt_bool_t skip_backlogged)
{
    nxt_int_t   res;
    nxt_bool_t  has_fd, over_bound;

    has_fd = nxt_port_msg_has_fd(msg);
    over_bound = 0;

    nxt_thread_mutex_lock(&port->write_mutex);

    if (nxt_fast_path(port->socket.write_ready
                      && nxt_queue_is_empty(&port->messages)))
    {
        res = NXT_DECLINED;

    } else if (nxt_slow_path(nxt_port_queue_closed(port))) {
        /* The port is closed, a new message would only hold it. */
        res = NXT_ERROR;

    } else if (skip_backlogged) {
        /* Backlogged: see nxt_port_socket_doorbell(). */
        res = NXT_DONE;

    } else if (nxt_slow_path(has_fd
                             && port->fd_messages >= NXT_PORT_MAX_FD_MSGS))
    {
        /*
         * Refuse rather than drop.  NXT_ERROR from here says nothing of the
         * message was consumed and it is still the caller's -- the same
         * answer this function already gives when nxt_port_msg_alloc()
         * fails, and the contract in src/nxt_port.h -- so every caller that
         * sends a descriptor already has cleanup for it.
         *
         * Logged once per stall, not once per refusal: see ->fd_refusing.
         */

        over_bound = !port->fd_refusing;
        port->fd_refusing = 1;
        res = NXT_ERROR;

    } else {
        msg = nxt_port_msg_alloc(msg);

        /*
         * A port without a descriptor is closed.  It would keep a static
         * message, because nxt_port_close() has given them back already.
         */
        if (nxt_slow_path(msg != NULL && port->pair[1] == -1
                          && nxt_port_msg_is_reserved(msg)))
        {
            nxt_port_release_send_msg(msg);
            msg = NULL;
        }

        if (nxt_fast_path(msg != NULL)) {
            nxt_queue_insert_tail(&port->messages, &msg->link);

            if (has_fd) {
                port->fd_messages++;
                port->fd_refusing = 0;
            }

            nxt_port_use(task, port, 1);
            res = NXT_OK;

        } else {
            res = NXT_ERROR;
        }
    }

    nxt_thread_mutex_unlock(&port->write_mutex);

    if (nxt_slow_path(over_bound)) {
        nxt_alert(task, "port{%d,%d} %d: %d queued messages already hold a "
                  "descriptor, refusing to queue another",
                  (int) port->pid, (int) port->id, port->socket.fd,
                  NXT_PORT_MAX_FD_MSGS);
    }

    return res;
}


static nxt_port_send_msg_t *
nxt_port_msg_alloc(const nxt_port_send_msg_t *m)
{
    nxt_port_send_msg_t  *msg;

#if (NXT_TESTS)
    if (nxt_slow_path(nxt_port_test_msg_alloc_failure_count != 0)) {
        nxt_port_test_msg_alloc_failure_count--;
        return nxt_port_msg_reserve(m);
    }
#endif

    msg = nxt_malloc(sizeof(nxt_port_send_msg_t));
    if (nxt_slow_path(msg == NULL)) {
        return nxt_port_msg_reserve(m);
    }

    *msg = *m;

    msg->allocated = 1;

    /*
     * A queued message must own the descriptors it names.
     *
     * The caller's copy borrows them: NEW_PORT names another port's pair[1]
     * and queue_fd, START_PROCESS the application's shared port.  The
     * sendmsg() that puts them into SCM_RIGHTS runs later, from
     * nxt_port_write_msgs(), and by then the owner may have closed them --
     * nxt_port_close() (src/nxt_port.c) does when a port goes away -- and
     * the kernel may have given the numbers to something else.  The deferred
     * send would then fail with EBADF, or hand the peer whatever descriptor
     * now sits at that number.
     *
     * So duplicate them here, and mark the copy as owning what it sends.
     * From here on the send path closes them the way it closes any owned
     * descriptor: after the send in nxt_port_write_msgs(), or from
     * nxt_port_error_handler() and nxt_port_socket_cancel() when the message
     * is dropped instead.  The originals stay with their owner.
     *
     * The dup holds the descriptor until the message goes out, so a peer
     * that stops reading holds this side's descriptor table open in
     * proportion to what it was sent.  That is what NXT_PORT_MAX_FD_MSGS
     * bounds; the callers of this function check it before they get here.
     */

    if (!msg->close_fd && nxt_slow_path(nxt_port_msg_dup_fds(msg) != NXT_OK)) {
        nxt_free(msg);
        return NULL;
    }

    return msg;
}


/*
 * An answer that ends an RPC must not depend on free memory: if it is lost,
 * the peer waits for ever.  An answer without a buffer and a descriptor fits
 * in one of a few static messages.  Any thread can take or release one.
 */

static nxt_port_send_msg_t *
nxt_port_msg_reserve(const nxt_port_send_msg_t *m)
{
    nxt_uint_t           i;
    nxt_port_send_msg_t  *msg;

    if ((m->port_msg.type != _NXT_PORT_MSG_RPC_ERROR
         && m->port_msg.type != _NXT_PORT_MSG_RPC_READY)
        || m->buf != NULL || nxt_port_msg_has_fd(m))
    {
        return NULL;
    }

    for (i = 0; i < NXT_PORT_RESERVED_MSGS; i++) {

        if (nxt_atomic_cmp_set(&nxt_port_reserved_busy[i], 0, 1)) {
            msg = &nxt_port_reserved_msgs[i];

            *msg = *m;
            msg->allocated = 1;

            return msg;
        }
    }

    return NULL;
}


/*
 * Nothing sends the messages of a closed port any more.  The static ones are
 * given back.  A process also inherits them with the port at fork(): it gives
 * them back if it closes that port, and nxt_port_child_reset() does if it
 * keeps the port.
 *
 * An application port in the router is not closed here, because another engine
 * can be writing to it.  It has a queue, so it does not take a static message.
 * The port of the controller, the other one that the router answers, is closed
 * on the engine that sends its messages, so none of them is being sent now.
 */

void
nxt_port_release_reserved_msgs(nxt_task_t *task, nxt_port_t *port)
{
    int                  use_delta;
    nxt_port_send_msg_t  *msg;

    use_delta = 0;

    nxt_thread_mutex_lock(&port->write_mutex);

    nxt_queue_each(msg, &port->messages, nxt_port_send_msg_t, link) {

        /* A forked child has its own copies of the descriptors. */

        if (nxt_port_msg_is_reserved(msg)
            || (port->engine != NULL && port->engine->inherited))
        {
            nxt_port_msg_fd_uncount_locked(port, msg);
            nxt_port_msg_close_fd(msg);
            nxt_queue_remove(&msg->link);
            use_delta--;

            nxt_port_release_send_msg(msg);
        }

    } nxt_queue_loop;

    nxt_thread_mutex_unlock(&port->write_mutex);

    if (use_delta != 0) {
        nxt_port_use(task, port, use_delta);
    }
}


/*
 * Move the descriptor of an application port in the router to pair[0], see
 * nxt_port_close().  It is done under the mutex, so no message is queued after
 * it: the two functions that queue one test pair[1] under the same mutex.
 * Messages that wait already are not touched: the process can be alive, and
 * an armed write event still sends them.  With nothing to send, the event is
 * disabled here; otherwise nxt_port_write_msgs() does it after the last one.
 */

void
nxt_port_close_app(nxt_task_t *task, nxt_port_t *port)
{
    nxt_bool_t  idle;

    nxt_thread_mutex_lock(&port->write_mutex);

    port->pair[0] = port->pair[1];
    port->pair[1] = -1;

    idle = nxt_queue_is_empty(&port->messages);

    nxt_thread_mutex_unlock(&port->write_mutex);

    if (idle) {
        nxt_port_unwatch(task, port);
    }
}


/*
 * For a thread that does not run on port->engine: the descriptor is changed
 * there, under the mutex.
 */

nxt_bool_t
nxt_port_is_closed(nxt_port_t *port)
{
    nxt_bool_t  closed;

    nxt_thread_mutex_lock(&port->write_mutex);

    closed = (port->pair[1] == -1);

    nxt_thread_mutex_unlock(&port->write_mutex);

    return closed;
}


/*
 * Runs the error handler, which drops the messages, if any wait for an event
 * that does not come.  It runs on port->engine.  A second drop queued before
 * the first one runs has its own reference and finds no messages.
 */

void
nxt_port_drop_waiting(nxt_task_t *task, nxt_port_t *port)
{
    if (nxt_port_msg_first(port) != NULL) {
        nxt_port_inc_use(port);

        nxt_work_queue_add(&task->thread->engine->fast_work_queue,
                           nxt_port_error_handler,
                           &task->thread->engine->task, &port->socket,
                           &port->socket);
    }
}


/*
 * Close a port of a process that has exited.  Nothing can read the messages
 * that wait for an application port, and each of them holds the port, so
 * nxt_port_error_handler() drops them.
 *
 * The write event is disabled first, also on a port that was closed before,
 * see nxt_port_unwatch().  The drop is a work item, because a write handler
 * can already be queued before it.
 */

void
nxt_port_close_exited(nxt_task_t *task, nxt_port_t *port)
{
    if (port->main_app_port == NULL) {
        nxt_port_close(task, port);
        return;
    }

    nxt_port_unwatch(task, port);

    nxt_port_close(task, port);

    /* Nobody reads the shared queue, so a retry must not send the marker. */
    nxt_atomic_store(&port->announce, 0);

    nxt_port_drop_waiting(task, port);
}


/*
 * Disable the write event of an application port that is closed or is about
 * to be.  Another process can hold the socket, so closing the descriptor alone
 * does not take it out of the event set.  The retry timer keeps the port until
 * the poll has applied the change, also a change of an earlier disable that
 * is not applied yet: nxt_port_release() would cancel it.  With eventport a
 * queued handler leaves the event inactive, so the state does not tell, see
 * nxt_port_close().  It runs on port->engine.
 */

static void
nxt_port_unwatch(nxt_task_t *task, nxt_port_t *port)
{
    nxt_bool_t          queued;
    nxt_event_engine_t  *engine;

    engine = port->engine;

    if (engine == NULL) {
        return;
    }

#if (NXT_HAVE_EVENTPORT)
    queued = 1;
#else
    queued = 0;
#endif

    if (nxt_fd_event_is_active(port->socket.write)) {
        nxt_fd_event_disable_write(engine, &port->socket);

    } else if (!port->socket.changing && !queued) {
        return;
    }

    if (port->retry_timer.enabled) {
        return;
    }

    port->retry_timer.work_queue = &engine->fast_work_queue;
    port->retry_timer.handler = nxt_port_retry_handler;
    port->retry_timer.task = &engine->task;
    port->retry_timer.log = engine->task.log;

    nxt_port_inc_use(port);

    nxt_timer_add(engine, &port->retry_timer, NXT_PORT_RETRY_MIN_DELAY);
}


/* Call it with port->write_mutex held. */

static nxt_bool_t
nxt_port_is_closed_app(nxt_port_t *port)
{
    return port->main_app_port != NULL && port->pair[1] == -1;
}


/*
 * A closed port which this process writes, so that nothing new is queued on
 * it.  An application's port keeps its descriptor and its shared queue until
 * it is released, so an inline send and an item for that queue still go out.
 */

static nxt_bool_t
nxt_port_queue_closed(nxt_port_t *port)
{
    return port->pair[1] == -1
           && (port->main_app_port != NULL
               || port->socket.write_handler != NULL);
}


/*
 * A closed port of a live application keeps its descriptor in pair[0], and
 * what it has accepted before is still sent.  It runs on port->engine.
 */

static nxt_bool_t
nxt_port_can_rearm(nxt_port_t *port)
{
    if (port->pair[1] != -1) {
        return 1;
    }

    if (port->main_app_port == NULL || port->pair[0] == -1) {
        return 0;
    }

    return nxt_atomic_load(&port->announce) != 0
           || nxt_port_msg_first(port) != NULL;
}


/*
 * Replace a borrowed fd[0]/fd[1] with duplicates the message owns.  On
 * failure nothing is changed: a first duplicate is closed again, so the
 * caller keeps exactly its originals.
 */

static nxt_int_t
nxt_port_msg_dup_fds(nxt_port_send_msg_t *msg)
{
    nxt_fd_t  fd0, fd1;

    if (msg->fd[0] == -1 && msg->fd[1] == -1) {
        return NXT_OK;
    }

    fd0 = -1;
    fd1 = -1;

    if (msg->fd[0] != -1) {
        fd0 = fcntl(msg->fd[0], F_DUPFD_CLOEXEC, 0);
        if (nxt_slow_path(fd0 == -1)) {
            nxt_thread_log_alert("dup(%FD) failed %E", msg->fd[0], nxt_errno);
            return NXT_ERROR;
        }
    }

    if (msg->fd[1] != -1) {
        fd1 = fcntl(msg->fd[1], F_DUPFD_CLOEXEC, 0);
        if (nxt_slow_path(fd1 == -1)) {
            nxt_thread_log_alert("dup(%FD) failed %E", msg->fd[1], nxt_errno);

            if (fd0 != -1) {
                nxt_fd_close(fd0);
            }

            return NXT_ERROR;
        }
    }

    msg->fd[0] = fd0;
    msg->fd[1] = fd1;
    msg->close_fd = 1;

    return NXT_OK;
}


/*
 * Disable, not block.  Blocking leaves the descriptor registered and only
 * has the poller ignore what it reports; in edge-triggered mode that report
 * is then lost, and the enable that later re-arms a blocked event touches
 * the registration not at all.  That is fine after EAGAIN, where the
 * socket is full and the peer's next read raises a fresh edge.  After a
 * send that failed for want of kernel memory it is not: the socket stayed
 * writable, no edge is coming, and the message queued for a later attempt
 * would wait on an event that never fires.  Disabling drops the
 * registration, so the re-arm adds it back and the poller re-checks
 * readiness on the spot (#392).
 *
 * The cost is one epoll_ctl() here and one on the next EAGAIN, both off
 * the inline path.  Only the event-loop pass of nxt_port_write_msgs() --
 * data == NULL, the queue drained -- asks for this, and that pass runs on
 * port->engine, where nxt_port_post() calls the handler directly: the
 * post that allocates, and whose failure would skip this, is not reached
 * from here.
 *
 * Both tests below are repeated from the caller: the descriptor, because a
 * port can be closed while this item is in flight and nxt_port_write_close()
 * leaves socket.fd at the number it had, so the disable would go out on a
 * closed or already reused descriptor (see nxt_port_rearm_now()); the event
 * state, because nxt_fd_event_disable_write() carries no guard of its own,
 * unlike the nxt_fd_event_block_write() this replaced, and an EV_DISABLE on
 * a kqueue knote that was never added is ENOENT.
 */

static void
nxt_port_fd_disable_write(nxt_task_t *task, nxt_port_t *port, void *data)
{
    nxt_bool_t  closed;

    nxt_thread_mutex_lock(&port->write_mutex);

    closed = nxt_port_is_closed_app(port);

    nxt_thread_mutex_unlock(&port->write_mutex);

    if (closed) {
        nxt_port_unwatch(task, port);
        return;
    }

    if (port->pair[1] == -1 || !nxt_fd_event_is_active(port->socket.write)) {
        return;
    }

    nxt_fd_event_disable_write(task->thread->engine, &port->socket);
}


/*
 * Tell the peer the shared queue has something in it, when the marker that
 * should have said so could not be written.
 *
 * The marker is a bare header with no buffer and no descriptor, so it goes out
 * from the stack with one sendmsg() and allocates nothing -- which is the
 * point, because this runs after an allocation failure.  The flag is cleared
 * only once the marker has left: a peer that reads one drains the whole ring,
 * so anything enqueued in between is covered by the same marker.
 *
 * Return values:
 *
 * NXT_AGAIN indicates the kernel rejected the marker due to insufficient
 * memory; the caller must delay the next attempt.  NXT_OK indicates the
 * port owes nothing, the marker was sent, or the write returned EAGAIN.
 * After EAGAIN, the socket buffer is full, so the next read by the peer
 * triggers a write event.  The caller has asked nxt_port_can_rearm(), so
 * socket.fd is open, also when only pair[0] keeps it.  NXT_ERROR indicates
 * an unrecoverable socket error.  In that case, the function transfers
 * queued messages to nxt_port_error_handler(), and the caller must neither
 * enable the write event nor schedule a retry.
 */

static nxt_int_t
nxt_port_announce(nxt_task_t *task, nxt_port_t *port)
{
    ssize_t         n;
    nxt_fd_t        fd[2];
    struct iovec    iov;
    nxt_port_msg_t  msg;

    if (nxt_atomic_load(&port->announce) == 0) {
        return NXT_OK;
    }

    /* nxt_socketpair_send() reads both, whether or not it sends them. */

    fd[0] = -1;
    fd[1] = -1;

    nxt_memzero(&msg, sizeof(nxt_port_msg_t));

    msg.type = _NXT_PORT_MSG_READ_QUEUE;
    msg.pid = nxt_pid;
    msg.last = 1;

    iov.iov_base = &msg;
    iov.iov_len = sizeof(nxt_port_msg_t);

    n = nxt_socketpair_send(&port->socket, fd, &iov, 1);

    if (n == (ssize_t) sizeof(nxt_port_msg_t)) {
        nxt_atomic_fetch_add(&port->announce, -1);

        /*
         * The shortage is over, as after a queued send that went out.  This
         * runs on port->engine, from nxt_port_rearm_now(), so the reset
         * keeps the ownership rule the one in nxt_port_write_msgs() keeps.
         */

        port->retry_delay = 0;

        nxt_debug(task, "port{%d,%d} %d: queue announced", (int) port->pid,
                  (int) port->id, port->socket.fd);

        return NXT_OK;
    }

    /*
     * port->socket.error is this send's and not a stale one:
     * nxt_socketpair_send() writes the field on every outcome.
     */

    if (n == NXT_AGAIN) {
        return (port->socket.error == NXT_EAGAIN) ? NXT_OK : NXT_AGAIN;
    }

    /*
     * If the peer closed the socket or an unrecoverable error occurred,
     * do not schedule a retry.  Delaying retries would leave the timer
     * running indefinitely without re-enabling the write event.  As a
     * result, queued messages would never reach the error handler.
     *
     * Transfer queued messages to nxt_port_error_handler() now, matching
     * the fail path in nxt_port_write_msgs().  Decrement announce by 1;
     * any leftover count on a failed port is harmless because NXT_ERROR
     * never arms the retry timer.
     */

    nxt_atomic_fetch_add(&port->announce, -1);

    nxt_port_inc_use(port);

    nxt_work_queue_add(&task->thread->engine->fast_work_queue,
                       nxt_port_error_handler, task, &port->socket,
                       &port->socket);

    return NXT_ERROR;
}


/*
 * The work itself, on port->engine and touching neither the flag nor the
 * reference count: both belong to whoever posted, and a caller already on
 * this engine posts nothing.
 *
 * The descriptor is checked because a port can be closed while an item is in
 * flight: nxt_port_write_close() sets pair[1] to -1 but leaves socket.fd at
 * the number it had, so enabling would register that number -- possibly
 * somebody else's by then -- against this port's handlers.  Every close runs
 * on port->engine, which is this thread, so the read is stable.
 */

static void
nxt_port_rearm_now(nxt_task_t *task, nxt_port_t *port)
{
    nxt_int_t  ret;

    if (!nxt_port_can_rearm(port)) {
        return;
    }

    /*
     * A paced retry already owes this port both the enable and the marker:
     * the timer ends here.  Enabling now would bring the write handler back
     * on a socket that stayed writable, which is the spin the timer is there
     * to stop, and it would also leave the event active under the timer, so
     * the timer's own enable could not force a fresh readiness check.  The
     * new message waits at most the current delay, as a paced retry does.
     */

    if (port->retry_timer.enabled) {
        return;
    }

    /*
     * A marker that could not be written is the second way this port can
     * spin: nxt_port_announce() clears ->announce only on a send that fully
     * succeeded, and an enabled event brings the write handler straight
     * back, which finds nothing to send, disables the event, and re-arms on
     * the owed marker again.  Pacing it here rather than at that caller
     * covers every one of them, since this is the only place the marker is
     * ever attempted.  The marker goes first so that a failed one leaves
     * the event down, instead of an enable that the retry takes back in the
     * same pass -- two epoll_ctl() calls that cancel out.  If sending the
     * marker fails permanently, nxt_port_announce() hands the port to
     * nxt_port_error_handler(), and there is nothing left to arm.
     */

    ret = nxt_port_announce(task, port);

    if (nxt_slow_path(ret != NXT_OK)) {
        if (ret == NXT_AGAIN) {
            nxt_port_retry_later(task, port);
        }

        return;
    }

    nxt_fd_event_enable_write(task->thread->engine, &port->socket);
}


/*
 * Arm the retry instead of making it now.
 *
 * The event is disabled and a timer re-arms it after a delay.  What that
 * buys is in the comment on ->retry_timer in src/nxt_port.h; what it costs
 * is retry latency, up to NXT_PORT_RETRY_MAX_DELAY once a shortage has
 * lasted long enough for the delay to reach the cap.  That is a deliberate
 * loss of immediacy on a path #393 made immediate on purpose, and the trade
 * is against burning a core in a tight retry loop at the one moment the
 * machine has nothing to spare.
 *
 * Disabling, rather than blocking, for the reason given above
 * nxt_port_fd_disable_write(): a registration left in place reports nothing
 * more on a socket that never stopped being writable, so the re-arm has to
 * add it back.  That function also carries the test for a caller that has
 * disabled the event already.
 *
 * Callable on port->engine only.  Both callers are there: the drained pass
 * of nxt_port_write_msgs() runs on the port's own engine, and
 * nxt_port_rearm_now() is what nxt_port_rearm() posts to it.  That is what
 * makes the timer safe without a lock.
 */

static void
nxt_port_retry_later(nxt_task_t *task, nxt_port_t *port)
{
    nxt_event_engine_t  *engine;

    if (port->retry_timer.enabled || !nxt_port_can_rearm(port)) {
        return;
    }

    engine = port->engine;

    /*
     * Not nxt_port_fd_disable_write(): for a closed application port it
     * would arm the timer itself.
     */
    if (nxt_fd_event_is_active(port->socket.write)) {
        nxt_fd_event_disable_write(engine, &port->socket);
    }

    port->retry_delay = (port->retry_delay == 0)
                        ? NXT_PORT_RETRY_MIN_DELAY
                        : nxt_min(port->retry_delay * 2,
                                  NXT_PORT_RETRY_MAX_DELAY);

    port->retry_timer.work_queue = &engine->fast_work_queue;
    port->retry_timer.handler = nxt_port_retry_handler;
    port->retry_timer.task = &engine->task;
    port->retry_timer.log = engine->task.log;

    /*
     * The reference is what keeps the port -- and the timer, which lives in
     * it -- alive until the handler runs.  It is also the whole of the close
     * handling: an armed timer cannot be cancelled from another engine, and
     * cancelling it here would leave nxt_timer_handler() with a pointer into
     * a pool this drop had just released.  So nothing cancels it.  The timer
     * fires within the cap whatever became of the port, asks
     * nxt_port_can_rearm() about a closed one, and drops this reference.
     *
     * The one case this does not cover is an engine that is freed with the
     * timer still in its tree: the handler never runs, and the port leaks
     * with this reference.  That is a leak, not a use-after-free, and an
     * engine is freed only when its thread exits (a router thread that a
     * lower "listen_threads" removed) or when the process does.
     */

    nxt_port_inc_use(port);

    nxt_timer_add(engine, &port->retry_timer, port->retry_delay);

    nxt_debug(task, "port{%d,%d} %d: retry in %M ms", (int) port->pid,
              (int) port->id, port->socket.fd, port->retry_delay);
}


static void
nxt_port_retry_handler(nxt_task_t *task, void *obj, void *data)
{
    nxt_port_t  *port;

    port = nxt_timer_data(obj, nxt_port_t, retry_timer);

    nxt_port_rearm_now(task, port);

    /*
     * Last, because nxt_port_rearm_now() may have armed the timer again --
     * on its own reference, which is why this one can be the last without
     * taking the timer down with it.
     */

    nxt_port_use(task, port, -1);
}


/*
 * Clear ->rearm_pending before the work, not after: a poster that arrives
 * while this runs then posts again rather than dropping the re-arm, and
 * enabling the same write event twice costs nothing.  The reverse order can
 * lose one, because a poster that sees the flag set cannot know whether the
 * enable it skipped has happened yet.
 *
 * Only this handler clears it, and only because the post that queued this
 * item set it.  The flag counts posts, not re-arms.
 */

static void
nxt_port_rearm_work_handler(nxt_task_t *task, void *obj, void *data)
{
    nxt_port_t  *port;

    port = obj;

    nxt_atomic_fetch_add(&port->rearm_pending, -1);

    nxt_port_rearm_now(task, port);

    /*
     * The reference the post took.  It runs on port->engine, so this drop
     * takes the on-engine branch of nxt_port_use() and releases the port only
     * if nobody else holds it -- the same discipline nxt_port_post() uses.
     */

    nxt_port_use(task, port, -1);
}


/*
 * Re-arm the write event, and announce the queue if a marker is owed.
 *
 * On port->engine both are immediate.  From another engine they have to be
 * posted, and nxt_port_post() would allocate the item -- which fails exactly
 * when this is needed, since the write that brought us here ran out of memory
 * too.  So the port carries its own item, and ->rearm_pending keeps it off the
 * engine's queue twice: linking one item as its own successor would spin
 * nxt_locked_work_queue_add() forever.
 */

void
nxt_port_rearm(nxt_task_t *task, nxt_port_t *port)
{
    if (task->thread->engine == port->engine) {
        nxt_port_rearm_now(task, port);

        return;
    }

    if (!nxt_atomic_cmp_set(&port->rearm_pending, 0, 1)) {
        return;
    }

    nxt_atomic_fetch_add(&port->use_count, 1);

    port->rearm_work.handler = nxt_port_rearm_work_handler;
    port->rearm_work.task = &port->engine->task;
    port->rearm_work.obj = port;
    port->rearm_work.data = NULL;
    port->rearm_work.next = NULL;

    nxt_event_engine_post(port->engine, &port->rearm_work);
}


/*
 * Write what the port has and report whether an inline message was taken.
 *
 * The event loop never sets the port socket's own ->data, so data != NULL
 * marks the inline call from nxt_port_socket_write2(), with "msg" as that
 * caller's stack copy.  Only then does the return value matter -- a queued
 * message belongs to the port either way, with nobody left to tell.
 *
 * NXT_ERROR means the message was neither sent nor queued, and nothing of
 * it was consumed.  See the ownership contract this promises the caller in
 * the comment above the inline call in nxt_port_socket_write2().
 *
 * Two exits answer NXT_ERROR, both for a first fragment sent inline: an
 * EAGAIN with the message not queued, for lack of memory or because the port
 * was closed meanwhile, and a send that fails outright, which routinely
 * means the peer is gone.
 *
 * "send_failed" separates them for the one caller that has to tell them
 * apart, and is set on that second exit alone.  It says what it tests: the
 * sendmsg() failed with something nxt_socketpair_send() does not retry, of
 * which a dead peer is the routine case.  Such a port arms nothing -- it
 * owes no queue marker, and re-arming its write event only schedules the
 * same failing send again.
 *
 * The other three exits that raise the error handler -- a short write, and
 * two allocation failures after a fragment has gone out -- leave a socket
 * that still works, so they keep re-arming on an owed marker.  The handler
 * itself does not decide this either way: it drains the port's queued
 * messages and drops one reference, and closes nothing.
 */

static nxt_int_t
nxt_port_write_msgs(nxt_task_t *task, void *obj, void *data,
    nxt_bool_t *send_failed)
{
    int                     use_delta;
    size_t                  plain_size;
    ssize_t                 n;
    nxt_int_t               ret;
    uint32_t                mmsg_buf[3 * NXT_IOBUF_MAX * 10];
    nxt_bool_t              failed, block_write, enable_write, retry_later;
    nxt_port_t              *port;
    struct iovec            iov[NXT_IOBUF_MAX * 10];
    nxt_work_queue_t        *wq;
    nxt_port_method_t       m;
    nxt_port_send_msg_t     *msg, *qmsg;
    nxt_sendbuf_coalesce_t  sb;

    port = nxt_container_of(obj, nxt_port_t, socket);

    ret = NXT_OK;
    failed = 0;
    block_write = 0;
    enable_write = 0;
    retry_later = 0;
    use_delta = 0;

    wq = &task->thread->engine->fast_work_queue;

#if (NXT_TESTS)
    if (data == NULL) {
        nxt_port_test_write_dispatches++;
    }
#endif

    do {
        if (data) {
            msg = data;

        } else {
            msg = nxt_port_msg_first(port);

            if (msg == NULL) {
                block_write = 1;
                goto cleanup;
            }
        }

next_fragment:

        iov[0].iov_base = &msg->port_msg;
        iov[0].iov_len = sizeof(nxt_port_msg_t);

        sb.buf = msg->buf;
        sb.iobuf = &iov[1];
        sb.nmax = NXT_IOBUF_MAX - 1;
        sb.sync = 0;
        sb.last = 0;
        sb.size = 0;
        sb.limit = port->max_size;

        sb.limit_reached = 0;
        sb.nmax_reached = 0;

        m = nxt_port_mmap_get_method(task, port, msg->buf);

        if (m == NXT_PORT_METHOD_MMAP) {
            sb.limit = (1ULL << 31) - 1;
            sb.nmax = nxt_min(NXT_IOBUF_MAX * 10 - 1,
                              port->max_size / PORT_MMAP_MIN_SIZE);
        }

        sb.limit -= iov[0].iov_len;

        nxt_sendbuf_mem_coalesce(task, &sb);

        plain_size = sb.size;

        /*
         * Send through mmap enabled only when payload
         * is bigger than PORT_MMAP_MIN_SIZE.  The bit is per fragment: a
         * fragment sent plain after one sent through mmap must not carry
         * it, or the receiver reads its payload as mmap records.
         */
        msg->port_msg.mmap = 0;

        if (m == NXT_PORT_METHOD_MMAP && plain_size > PORT_MMAP_MIN_SIZE) {
            nxt_port_mmap_write(task, port, msg, &sb, mmsg_buf);

        } else {
            m = NXT_PORT_METHOD_PLAIN;
        }

        msg->port_msg.last |= sb.last;
        msg->port_msg.mf = sb.limit_reached || sb.nmax_reached;

        n = nxt_socketpair_send_ex(&port->socket, msg->fd, iov, sb.niov + 1,
                                   msg->peer_may_be_gone
                                   || nxt_atomic_load(&port->quit_sent) != 0);

        if (n > 0) {
            /*
             * The shortage, if there was one, is over: start the next one
             * from the short delay again rather than from wherever the last
             * one left off.  On the drained pass alone, because that is the
             * one that runs on port->engine, and ->retry_delay is owned by
             * that engine.  An inline send is a poor signal anyway: it can
             * come from any thread at any moment, including between two
             * retries that are both about to fail.
             */

            if (data == NULL) {
                port->retry_delay = 0;
            }

            if (nxt_slow_path((size_t) n != sb.size + iov[0].iov_len)) {
                nxt_alert(task, "port %d: short write: %z instead of %uz",
                          port->socket.fd, n, sb.size + iov[0].iov_len);
                goto fail;
            }

            nxt_port_msg_fd_uncount(port, msg);

            nxt_port_msg_close_fd(msg);

            msg->buf = nxt_port_buf_completion(task, port, msg->buf, plain_size,
                                               m == NXT_PORT_METHOD_MMAP);

            if (msg->buf != NULL) {
                nxt_debug(task, "port %d: frag stream #%uD", port->socket.fd,
                          msg->port_msg.stream);

                /*
                 * A file descriptor is sent only
                 * in the first message of a stream.
                 */
                msg->fd[0] = -1;
                msg->fd[1] = -1;
                msg->share += n;
                msg->port_msg.nf = 1;

                if (msg->share >= port->max_share) {
                    msg->share = 0;

                    if (msg->link.next != NULL) {
                        nxt_thread_mutex_lock(&port->write_mutex);

                        nxt_queue_remove(&msg->link);
                        nxt_queue_insert_tail(&port->messages, &msg->link);

                        nxt_thread_mutex_unlock(&port->write_mutex);

                    } else {
                        qmsg = nxt_port_msg_insert_tail(port, msg);
                        if (nxt_slow_path(qmsg == NULL)) {
                            nxt_port_msg_drop(task, msg);

                            goto fail;
                        }

                        msg = qmsg;

                        /*
                         * Only the inline call gets here: a message from
                         * the queue has msg->link.next set.  The rest of
                         * the message now waits in port->messages, and only
                         * the write handler sends it.  The socket did not
                         * return EAGAIN, so no edge from the peer will bring
                         * that handler back if the event is not armed: a
                         * disabled event has no write interest, and with
                         * EPOLLET a socket that stays writable gives no
                         * later edge.
                         * Without a re-arm, a message bigger than
                         * port->max_share stops after its first fragments,
                         * and every later message on the port waits behind
                         * it.
                         *
                         * Re-arm even if the event looks active.  The write
                         * handler can be on port->engine now, between
                         * finding the queue empty and disabling the event;
                         * the test of the event state below would then see
                         * it active and skip the re-arm, and the disable
                         * would strand the rest of the message.
                         * nxt_port_rearm() posts to port->engine, so the
                         * re-arm runs after that disable.  On port->engine
                         * itself no handler can run in between, and the
                         * re-arm of an active event costs one epoll_ctl().
                         */

                        enable_write = 1;

                        break;
                    }

                } else {
                    goto next_fragment;
                }

            } else {
                if (msg->link.next != NULL) {
                    nxt_thread_mutex_lock(&port->write_mutex);

                    nxt_queue_remove(&msg->link);
                    msg->link.next = NULL;

                    nxt_thread_mutex_unlock(&port->write_mutex);

                    use_delta--;
                }

                nxt_port_release_send_msg(msg);
            }

            if (data != NULL) {
                goto cleanup;
            }

        } else {
            /*
             * A send that failed outright -- routinely a dead peer, but
             * nxt_socketpair_send() retries or defers everything except a
             * non-recoverable errno, so this covers all of them.  Nothing of
             * the message was consumed -- nxt_socketpair_send() sent no
             * bytes and no descriptor, and nxt_port_msg_close_fd() runs only
             * after a successful send -- so an inline first fragment is
             * still whole and still the caller's.  Saying so is what lets
             * the caller stop waiting for a reply that is not coming.
             *
             * Once a fragment has gone out the message is no longer whole,
             * and a queued message has no caller to tell, so both keep the
             * old treatment: the port owns them, and nxt_port_msg_drop()
             * finishes them.
             */

            if (nxt_slow_path(n == NXT_ERROR)) {
                failed = 1;

                if (msg->link.next == NULL) {
                    if (data != NULL && msg->port_msg.nf == 0) {
                        ret = NXT_ERROR;

                    } else {
                        nxt_port_msg_drop(task, msg);
                    }
                }

                goto fail;
            }

            /*
             * NXT_AGAIN.  After EAGAIN the socket is full, and the peer's
             * next read raises the edge that brings this handler back.
             * After ENOBUFS or ENOMEM it is not full: the kernel could not
             * allocate for the call, and no edge is coming.  This pass
             * finds the event active, and an active edge-triggered event
             * is never re-added, so a retry must force a readiness re-check.
             *
             * The retry is paced rather than attempted on the spot.  The
             * socket is writable, so an immediate re-check fails again
             * while the memory shortage lasts (#407).  Instead,
             * nxt_port_retry_later() disables the event and sets a timer
             * to re-enable it.  Because it handles the event disable directly,
             * block_write is not set here.
             */

            if (data == NULL && port->socket.error != NXT_EAGAIN) {
                retry_later = 1;
            }

            if (msg->link.next == NULL) {
                qmsg = nxt_port_msg_insert_tail(port, msg);
                if (nxt_slow_path(qmsg == NULL)) {
                    /*
                     * EAGAIN, then the message was not queued for a later
                     * attempt: no memory, or a closed port.  The socket is
                     * alive and nothing of the
                     * message was consumed: nxt_socketpair_send() sent no
                     * bytes and no descriptor, and nxt_port_msg_close_fd()
                     * runs only after a successful send.  So an inline
                     * caller can be told, and can act on it: keep its stream
                     * armed, or complete its own payload.
                     *
                     * This applies only to the first fragment.  Once a
                     * fragment has gone out, ->nf is set, the descriptor is
                     * closed, and the sent buffers are completed, so the
                     * port owns the cleanup, not the caller.
                     */

                    if (data != NULL && msg->port_msg.nf == 0) {
                        ret = NXT_ERROR;

                        /*
                         * Leave the loop the ordinary way instead of raising
                         * the error handler, and re-arm.  The socket is
                         * alive.  nxt_socketpair_send() set write_ready to
                         * 0, so from here on nxt_port_msg_chk_insert()
                         * queues what other threads send, and only the
                         * write handler sends it.  Without a re-arm, that
                         * work would wait for a writable event that never
                         * comes.  Re-arm even if the event looks active,
                         * for the reason given below.
                         */

                        enable_write = 1;

                        break;
                    }

                    nxt_port_msg_drop(task, msg);

                    goto fail;
                }

                msg = qmsg;

                /*
                 * Only the inline call gets here: a message from the queue
                 * has msg->link.next set.  The message now waits in
                 * port->messages, and only the write handler sends it.
                 *
                 * EAGAIN does not keep the write event armed.
                 * nxt_socketpair_send() sets only write_ready to 0; it does
                 * not change the event state.  The edge that comes when the
                 * peer reads reaches the handler only while the event has
                 * write interest.  nxt_port_fd_disable_write() removes that
                 * interest, and with EPOLLET a later readiness gives no
                 * edge.  After ENOBUFS or ENOMEM the socket is not full, and
                 * no edge comes at all.
                 *
                 * So re-arm even if the event looks active, as on the
                 * max_share exit above.  The write handler can be on
                 * port->engine now, between finding the queue empty and
                 * disabling the event; the test of the event state below
                 * would then see it active and skip the re-arm, and the
                 * disable would strand the message.  nxt_port_rearm() posts
                 * to port->engine, so the re-arm runs after that disable.
                 *
                 * Leave the loop here, and do not read write_ready again:
                 * the poller on port->engine can set it again, and the
                 * next pass of an inline call would send "data" again.
                 */

                enable_write = 1;

                break;
            }
        }

    } while (port->socket.write_ready);

    if (nxt_fd_event_is_disabled(port->socket.write)) {
        enable_write = 1;
    }

    goto cleanup;

fail:

    use_delta++;

    nxt_work_queue_add(wq, nxt_port_error_handler, task, &port->socket,
                       &port->socket);

cleanup:

    if (block_write && nxt_fd_event_is_active(port->socket.write)) {
        nxt_port_post(task, port, nxt_port_fd_disable_write, NULL);
    }

    /*
     * Not on a port whose send failed outright: the event-loop pass and the
     * inline one both reach this through "fail:", and neither has anything
     * to gain from arming a socket that has just refused to carry a message.
     *
     * A paced retry answers for the owed marker as well -- the timer ends in
     * nxt_port_rearm_now(), which sends it -- and arming both would put the
     * write event back up at once and undo the pacing.  Otherwise an owed
     * marker is a reason to come back even when the event needs no arming,
     * since the re-arm handler is the only place that attempts it.
     */

    if (!failed) {
        if (retry_later) {
            nxt_port_retry_later(task, port);

        } else if (enable_write || nxt_atomic_load(&port->announce) != 0) {
            nxt_port_rearm(task, port);
        }
    }

    if (use_delta != 0) {
        nxt_port_use(task, port, use_delta);
    }

    if (send_failed != NULL) {
        *send_failed = failed;
    }

    return ret;
}


static void
nxt_port_write_handler(nxt_task_t *task, void *obj, void *data)
{
    nxt_port_t  *port;

    port = nxt_container_of(obj, nxt_port_t, socket);

    /*
     * The handler was queued when the port was closed, and the number of the
     * descriptor can be another socket by now.  What waits is dropped, as
     * after a failed write.  An application's port keeps its descriptor until
     * it is released.
     */
    if (port->pair[1] == -1 && port->main_app_port == NULL) {
        nxt_port_unwatch(task, port);
        nxt_port_drop_waiting(task, port);

        return;
    }

    (void) nxt_port_write_msgs(task, obj, data, NULL);
}


/*
 * For a port that a forked child keeps.  The messages that wait there are the
 * parent's, and the parent sends them.  The event is in the parent's set, so
 * its state is wrong for the set that the child makes.  The child starts with
 * an idle port, and its engine is still marked as inherited here.
 */

void
nxt_port_child_reset(nxt_task_t *task, nxt_port_t *port)
{
    if (port->engine == NULL || port->pair[1] == -1) {
        return;
    }

    nxt_port_release_reserved_msgs(task, port);

    nxt_atomic_store(&port->announce, 0);

    (void) nxt_fd_event_forget(port->engine, &port->socket);

    /* A port which the parent reads is only written here. */
    port->socket.read_ready = 0;

    nxt_port_write_enable(task, port);
}


/*
 * Sends the messages that wait on the port, and waits for room in the socket
 * if there is none.  It is for a process that leaves its event loop for good:
 * nothing sends them after that.  It runs on port->engine.  The peer must not
 * wait for this process in its turn.
 */

nxt_int_t
nxt_port_socket_flush(nxt_task_t *task, nxt_port_t *port)
{
    int            n;
    nxt_bool_t     failed;
    struct pollfd  pfd;

    while (nxt_port_msg_first(port) != NULL) {

        pfd.fd = port->socket.fd;
        pfd.events = POLLOUT;
        pfd.revents = 0;

        n = poll(&pfd, 1, -1);

        if (nxt_slow_path(n == -1)) {
            if (nxt_errno == NXT_EINTR) {
                continue;
            }

            nxt_alert(task, "poll(%d) failed %E", port->socket.fd, nxt_errno);
            return NXT_ERROR;
        }

        port->socket.write_ready = 1;

        (void) nxt_port_write_msgs(task, &port->socket, NULL, &failed);

        if (nxt_slow_path(failed)) {
            /* The error handler drops the messages, if it still runs. */
            return NXT_ERROR;
        }

        if (port->socket.error != 0 && port->socket.error != NXT_EAGAIN) {
            /* poll() does not see that the kernel has no memory. */
            nxt_nanosleep(NXT_PORT_FLUSH_DELAY);
        }
    }

    return NXT_OK;
}


nxt_port_msg_cancel_t
nxt_port_socket_cancel(nxt_task_t *task, nxt_port_t *port, nxt_uint_t type,
    uint32_t stream, nxt_port_id_t reply_port, nxt_buf_t *b)
{
    nxt_buf_t              *buf, *next;
    nxt_work_queue_t       *wq;
    nxt_port_send_msg_t    *msg, *found;
    nxt_port_msg_cancel_t  ret;

    found = NULL;
    ret = NXT_PORT_MSG_NOT_FOUND;

    nxt_thread_mutex_lock(&port->write_mutex);

    nxt_queue_each(msg, &port->messages, nxt_port_send_msg_t, link) {

        if (msg->port_msg.stream != stream
            || msg->port_msg.type != (type & NXT_PORT_MSG_MASK)
            || msg->port_msg.reply_port != reply_port)
        {
            continue;
        }

        if (b != NULL && msg->buf != b) {
            continue;
        }

        /*
         * nxt_port_write_handler() sets nf on the message once it has sent a
         * fragment, and clears msg->fd[] at the same time: from then on the
         * peer is reading a stream this message must finish.
         */

        if (msg->port_msg.nf) {
            ret = NXT_PORT_MSG_STARTED;
            break;
        }

        nxt_port_msg_fd_uncount_locked(port, msg);

        nxt_queue_remove(&msg->link);
        msg->link.next = NULL;

        found = msg;
        ret = NXT_PORT_MSG_CANCELLED;

        break;

    } nxt_queue_loop;

    nxt_thread_mutex_unlock(&port->write_mutex);

    if (found == NULL) {
        return ret;
    }

    /*
     * Outside the mutex from here: a completion handler may reach arbitrary
     * router code, and nxt_port_use() can destroy the port.
     */

    buf = found->buf;
    found->buf = NULL;

    nxt_port_msg_close_fd(found);

    nxt_port_release_send_msg(found);

    wq = &task->thread->engine->fast_work_queue;

    while (buf != NULL) {
        next = buf->next;
        buf->next = NULL;

        if (!nxt_buf_is_sync(buf)) {
            nxt_work_queue_add(wq, buf->completion_handler, task, buf,
                               buf->parent);
        }

        buf = next;
    }

    /* The reference nxt_port_msg_chk_insert() took for the queued message. */

    nxt_port_use(task, port, -1);

    return ret;
}


static nxt_port_send_msg_t *
nxt_port_msg_first(nxt_port_t *port)
{
    nxt_queue_link_t     *lnk;
    nxt_port_send_msg_t  *msg;

    nxt_thread_mutex_lock(&port->write_mutex);

    lnk = nxt_queue_first(&port->messages);

    if (lnk == nxt_queue_tail(&port->messages)) {
        msg = NULL;

    } else {
        msg = nxt_queue_link_data(lnk, nxt_port_send_msg_t, link);
    }

    nxt_thread_mutex_unlock(&port->write_mutex);

    return msg;
}


nxt_inline nxt_bool_t
nxt_port_msg_has_fd(const nxt_port_send_msg_t *msg)
{
    return msg->fd[0] != -1 || msg->fd[1] != -1;
}


/*
 * Stop counting a queued message against NXT_PORT_MAX_FD_MSGS.
 *
 * The count follows one invariant: an entry of port->messages is counted
 * exactly while it carries a descriptor.  So this runs at the two moments
 * that end it -- the message leaves the queue, or it is still queued but has
 * just had its descriptors sent -- and must run before whatever clears
 * msg->fd[], since that is what it reads.  msg->link.next is the queue's own
 * "is it in the list" marker, which keeps the inline stack copy in
 * nxt_port_socket_write2() out of the count.
 *
 * The _locked form is for the callers that already hold port->write_mutex.
 */

nxt_inline void
nxt_port_msg_fd_uncount_locked(nxt_port_t *port, nxt_port_send_msg_t *msg)
{
    /*
     * The count is never below zero by the invariant, so the test on it
     * only guards against a bug elsewhere.  It is cheap, and a wrap is
     * worse than the leak the bound fixes: at UINT32_MAX the port would
     * refuse every descriptor for the rest of its life.
     */

    if (msg->link.next != NULL && nxt_port_msg_has_fd(msg)
        && nxt_fast_path(port->fd_messages != 0))
    {
        port->fd_messages--;
    }
}


/*
 * The test before the lock only spares the mutex for the common message
 * with no descriptor.  It is repeated under the lock, because
 * nxt_port_socket_cancel() can take the same message out of the queue, and
 * uncount it, between the two.
 */

static void
nxt_port_msg_fd_uncount(nxt_port_t *port, nxt_port_send_msg_t *msg)
{
    if (msg->link.next == NULL || !nxt_port_msg_has_fd(msg)) {
        return;
    }

    nxt_thread_mutex_lock(&port->write_mutex);

    nxt_port_msg_fd_uncount_locked(port, msg);

    nxt_thread_mutex_unlock(&port->write_mutex);
}


nxt_inline void
nxt_port_msg_close_fd(nxt_port_send_msg_t *msg)
{
    if (!msg->close_fd) {
        return;
    }

    nxt_port_close_fds(msg->fd);
}


nxt_inline void
nxt_port_close_fds(nxt_fd_t *fd)
{
    if (fd[0] != -1) {
        nxt_fd_close(fd[0]);
        fd[0] = -1;
    }

    if (fd[1] != -1) {
        nxt_fd_close(fd[1]);
        fd[1] = -1;
    }
}


static nxt_buf_t *
nxt_port_buf_completion(nxt_task_t *task, nxt_port_t *port, nxt_buf_t *b,
    size_t sent, nxt_bool_t mmap_mode)
{
    size_t            size;
    nxt_buf_t         *next;
    nxt_work_queue_t  *wq;

    wq = &task->thread->engine->fast_work_queue;

    while (b != NULL) {

        nxt_prefetch(b->next);

        if (!nxt_buf_is_sync(b)) {

            size = nxt_buf_used_size(b);

            if (size != 0) {

                if (sent == 0) {
                    break;
                }

                if (nxt_buf_is_port_mmap(b) && mmap_mode) {
                    /*
                     * buffer has been sent to other side which is now
                     * responsible for shared memory bucket release
                     */
                    b->is_port_mmap_sent = 1;
                }

                if (sent < size) {

                    if (nxt_buf_is_mem(b)) {
                        b->mem.pos += sent;
                    }

                    if (nxt_buf_is_file(b)) {
                        b->file_pos += sent;
                    }

                    if (b->is_port_mmap_sent) {
                        nxt_port_mmap_buf_sent(port, b);
                    }

                    break;
                }

                /* b->mem.free is NULL in file-only buffer. */
                b->mem.pos = b->mem.free;

                if (nxt_buf_is_file(b)) {
                    b->file_pos = b->file_end;
                }

                if (b->is_port_mmap_sent) {
                    nxt_port_mmap_buf_sent(port, b);
                }

                sent -= size;
            }
        }

        nxt_work_queue_add(wq, b->completion_handler, task, b, b->parent);

        next = b->next;
        b->next = NULL;
        b = next;
    }

    return b;
}


/*
 * The bound applies here as well: this is the other way a descriptor-carrying
 * message enters port->messages, when an inline first fragment hits EAGAIN and
 * has to be held for a later attempt.  Answering NULL is what an allocation
 * failure already answers, and nxt_port_write_msgs() turns both into the same
 * "nothing was consumed" NXT_ERROR for a first fragment.
 */

static nxt_port_send_msg_t *
nxt_port_msg_insert_tail(nxt_port_t *port, nxt_port_send_msg_t *msg)
{
    nxt_bool_t  has_fd, log;

    has_fd = nxt_port_msg_has_fd(msg);

    nxt_thread_mutex_lock(&port->write_mutex);

    if (nxt_slow_path(nxt_port_queue_closed(port))) {
        nxt_thread_mutex_unlock(&port->write_mutex);

        return NULL;
    }

    if (nxt_slow_path(has_fd && port->fd_messages >= NXT_PORT_MAX_FD_MSGS)) {
        log = !port->fd_refusing;
        port->fd_refusing = 1;

        nxt_thread_mutex_unlock(&port->write_mutex);

        if (log) {
            nxt_thread_log_alert("port{%d,%d}: %d queued messages already "
                                 "hold a descriptor, refusing to queue "
                                 "another", (int) port->pid, (int) port->id,
                                 NXT_PORT_MAX_FD_MSGS);
        }

        return NULL;
    }

    if (msg->allocated == 0) {
        msg = nxt_port_msg_alloc(msg);

        if (nxt_slow_path(msg == NULL)) {
            nxt_thread_mutex_unlock(&port->write_mutex);

            return NULL;
        }
    }

    nxt_queue_insert_tail(&port->messages, &msg->link);

    if (has_fd) {
        port->fd_messages++;
        port->fd_refusing = 0;
    }

    /*
     * The reference of the message, under the mutex: the port can be closed
     * right after it, and nxt_port_error_handler() drops this reference.
     */
    nxt_port_inc_use(port);

    nxt_thread_mutex_unlock(&port->write_mutex);

    return msg;
}


void
nxt_port_read_enable(nxt_task_t *task, nxt_port_t *port)
{
    port->socket.fd = port->pair[0];
    port->socket.log = &nxt_main_log;

    port->engine = task->thread->engine;

    port->socket.read_work_queue = &port->engine->fast_work_queue;
    port->socket.read_handler = port->queue != NULL
                                ? nxt_port_queue_read_handler
                                : nxt_port_read_handler;
    port->socket.error_handler = nxt_port_error_handler;

    nxt_fd_event_enable_read(port->engine, &port->socket);
}


void
nxt_port_read_close(nxt_port_t *port)
{
    /*
     * The descriptor closed here never has an event of this engine's set: the
     * read end of a port which is only written, or of one before it is
     * enabled, or in a child which has made its own set.
     */
    port->socket.read_ready = 0;
    port->socket.read = NXT_EVENT_INACTIVE;
    nxt_socket_close(port->socket.task, port->pair[0]);
    port->pair[0] = -1;
}


/*
 * Handles now every message that is already in the queue or the socket of
 * the port, on the engine that reads it.  The engine may not have seen the
 * socket event yet, so the socket is read until EAGAIN.  One limit: the read
 * stops at a READ_SOCKET mark whose socket message has not come yet, and the
 * queue messages behind that mark wait for it.  A port that does not read
 * yet, or no longer reads, is left alone.  Call it only from work
 * posted to that engine, never from a handler of the same port: there it
 * would handle the next messages before the current one is done.
 */

void
nxt_port_read_pending(nxt_task_t *task, nxt_port_t *port)
{
    nxt_assert(port->engine == task->thread->engine);

    if (port->socket.read_handler == NULL
        || port->pair[0] == -1
        || !nxt_fd_event_is_active(port->socket.read))
    {
        return;
    }

    port->socket.read_ready = 1;

    port->socket.read_handler(task, &port->socket, NULL);
}


/*
 * A sender puts a READ_SOCKET mark into the queue and then writes the socket.
 * A mark of libunit carries the pid of the sender, so the port counts the
 * marks of each sender against its socket messages.  When a sender has exited,
 * a mark of it above that count has no message to wait for.
 */

typedef struct {
    nxt_pid_t  pid;            /* 0 for a free slot */
    int32_t    balance;        /* marks minus socket messages */
    uint8_t    exited;         /* REMOVE_PID came */
    uint8_t    gone;           /* and then no such process */
} nxt_port_mark_sender_t;


/* The first and the last delay before an exited sender is looked at again. */
#define NXT_PORT_MARK_MIN_DELAY  100
#define NXT_PORT_MARK_MAX_DELAY  10000


static void
nxt_port_mark_timer(nxt_task_t *task, void *obj, void *data)
{
    nxt_port_t                *port;
    nxt_port_suspended_msg_t  *smsg;

    smsg = nxt_timer_data(obj, nxt_port_suspended_msg_t, timer);
    port = smsg->port;

    smsg->watching = 0;

    /* It can arm the timer again. */
    nxt_port_read_pending(task, port);

    nxt_port_use(task, port, -1);
}


/*
 * Reads the port again later.  A process that REMOVE_PID came for may still
 * exist, and nothing wakes the reader when it goes: no second REMOVE_PID
 * comes, and a sender that dies between its mark and its socket message
 * leaves "nitems" above 0, so no writer sends a wakeup after it.
 */

static void
nxt_port_mark_watch(nxt_task_t *task, nxt_port_t *port)
{
    nxt_event_engine_t        *engine;
    nxt_port_suspended_msg_t  *smsg;

    smsg = port->socket_msg;

    if (smsg->watching) {
        return;
    }

    engine = task->thread->engine;

    smsg->delay = (smsg->delay == 0)
                  ? NXT_PORT_MARK_MIN_DELAY
                  : nxt_min(smsg->delay * 2, NXT_PORT_MARK_MAX_DELAY);

    smsg->port = port;
    smsg->watching = 1;

    smsg->timer.bias = NXT_TIMER_DEFAULT_BIAS;
    smsg->timer.work_queue = &engine->fast_work_queue;
    smsg->timer.handler = nxt_port_mark_timer;
    smsg->timer.task = &engine->task;
    smsg->timer.log = engine->task.log;

    nxt_port_use(task, port, 1);

    nxt_timer_add(engine, &smsg->timer, smsg->delay);
}


/*
 * The engine of the port has ended with its timers: drops the reference that
 * an armed timer holds.
 */

void
nxt_port_mark_unwatch(nxt_task_t *task, nxt_port_t *port)
{
    nxt_port_suspended_msg_t  *smsg;

    smsg = port->socket_msg;

    if (smsg != NULL && smsg->watching) {
        smsg->watching = 0;
        nxt_timer_disable(task->thread->engine, &smsg->timer);
        nxt_port_use(task, port, -1);
    }
}


/*
 * The pids come from the application processes, so the table has a limit.
 * A sender over it is not counted, see nxt_port_mark_count().
 */
#define NXT_PORT_MARK_MAX_SENDERS  4096


/* Returns the slot of the sender, taking a free one if it has none. */

static nxt_port_mark_sender_t *
nxt_port_mark_slot(nxt_port_t *port, nxt_pid_t pid)
{
    nxt_uint_t                i;
    nxt_port_mark_sender_t    *sender, *unused;
    nxt_port_suspended_msg_t  *smsg;

    smsg = port->socket_msg;

    if (nxt_slow_path(smsg == NULL)) {
        smsg = nxt_mp_zalloc(port->mem_pool, sizeof(nxt_port_suspended_msg_t));
        if (nxt_slow_path(smsg == NULL)) {
            return NULL;
        }

        port->socket_msg = smsg;
    }

    if (nxt_slow_path(smsg->senders == NULL)) {
        smsg->senders = nxt_array_create(port->mem_pool, 8,
                                         sizeof(nxt_port_mark_sender_t));
        if (nxt_slow_path(smsg->senders == NULL)) {
            return NULL;
        }
    }

    unused = NULL;
    sender = smsg->senders->elts;

    for (i = 0; i < smsg->senders->nelts; i++) {
        if (sender[i].pid == pid) {
            return &sender[i];
        }

        if (sender[i].pid == 0) {
            unused = &sender[i];
        }
    }

    if (unused == NULL) {
        if (nxt_slow_path(smsg->senders->nelts >= NXT_PORT_MARK_MAX_SENDERS)) {
            return NULL;
        }

        unused = nxt_array_add(smsg->senders);
        if (nxt_slow_path(unused == NULL)) {
            return NULL;
        }
    }

    unused->pid = pid;
    unused->balance = 0;
    unused->exited = 0;
    unused->gone = 0;

    return unused;
}


static void
nxt_port_mark_count(nxt_port_t *port, nxt_pid_t pid, int32_t n)
{
    nxt_port_mark_sender_t    *sender;
    nxt_port_suspended_msg_t  *smsg;

    sender = nxt_port_mark_slot(port, pid);

    if (nxt_slow_path(sender == NULL)) {
        /*
         * A mark that is not counted only leaves it in the queue.  A message
         * that is not counted can make a live mark look like an orphan.
         */
        smsg = port->socket_msg;

        if (n < 0 && smsg != NULL) {
            smsg->lost = 1;
        }

        return;
    }

    sender->balance += n;

    if (sender->balance == 0 && !sender->exited) {
        sender->pid = 0;
    }
}


/*
 * Looks for a mark of a sender that REMOVE_PID came for and that has no
 * message yet.  REMOVE_PID is not enough to give the mark up: it comes also
 * for the live workers of a prototype that died, and they can still send.
 * So the process must be gone.
 *
 * Call it before the socket is read to EAGAIN, not after: a process seen
 * gone here sends nothing that this read could miss.
 *
 * NXT_OK: such a process is gone.  NXT_AGAIN: it still exists, so look
 * again later.  NXT_DECLINED: no such mark.
 */

static nxt_int_t
nxt_port_mark_check(nxt_port_t *port)
{
    nxt_int_t                 ret;
    nxt_uint_t                i;
    nxt_port_mark_sender_t    *sender;
    nxt_port_suspended_msg_t  *smsg;

    smsg = port->socket_msg;

    if (smsg == NULL || smsg->senders == NULL || smsg->lost) {
        return NXT_DECLINED;
    }

    ret = NXT_DECLINED;
    sender = smsg->senders->elts;

    for (i = 0; i < smsg->senders->nelts; i++) {
        if (!sender[i].exited || sender[i].balance <= 0) {
            continue;
        }

        if (sender[i].gone
            || (kill(sender[i].pid, 0) == -1 && nxt_errno == ESRCH))
        {
            sender[i].gone = 1;
            return NXT_OK;
        }

        ret = NXT_AGAIN;
    }

    return ret;
}


/*
 * Gives up one mark of a gone sender.  Call it only when the reader waits
 * at a mark and the socket has nothing.
 */

static void
nxt_port_mark_orphan(nxt_task_t *task, nxt_port_t *port)
{
    nxt_uint_t                i;
    nxt_port_mark_sender_t    *sender;
    nxt_port_suspended_msg_t  *smsg;

    smsg = port->socket_msg;

    if (smsg == NULL || smsg->senders == NULL || smsg->lost) {
        return;
    }

    sender = smsg->senders->elts;

    for (i = 0; i < smsg->senders->nelts; i++) {
        if (sender[i].gone && sender[i].balance > 0) {
            nxt_log(task, NXT_LOG_INFO, "port{%d,%d} %d: no message for a "
                    "queue mark of process %PI", (int) port->pid,
                    (int) port->id, port->socket.fd, sender[i].pid);

            sender[i].balance--;
            port->from_socket--;

            return;
        }
    }
}


/*
 * Call it when the queue is empty.  Forgets the senders that have exited and,
 * when no socket message is owed, all the others.  An exited sender whose
 * process still exists is kept, since it can still leave a mark.  So is one
 * seen gone only now: its mark can have come after the queue was read.
 */

static void
nxt_port_mark_reap(nxt_task_t *task, nxt_port_t *port)
{
    nxt_uint_t                i;
    nxt_bool_t                watch;
    nxt_port_mark_sender_t    *sender;
    nxt_port_suspended_msg_t  *smsg;

    smsg = port->socket_msg;

    if (smsg == NULL || smsg->senders == NULL || port->from_socket > 0) {
        return;
    }

    watch = 0;
    sender = smsg->senders->elts;

    for (i = 0; i < smsg->senders->nelts; i++) {
        if (sender[i].exited && !sender[i].gone) {
            if (kill(sender[i].pid, 0) == -1 && nxt_errno == ESRCH) {
                sender[i].gone = 1;
            }

            if (port->from_socket == 0) {
                sender[i].balance = 0;
            }

            watch = 1;

        } else if (sender[i].exited || port->from_socket == 0) {
            sender[i].pid = 0;
            sender[i].balance = 0;
            sender[i].exited = 0;
            sender[i].gone = 0;
        }
    }

    if (port->from_socket == 0) {
        smsg->lost = 0;
    }

    if (watch) {
        nxt_port_mark_watch(task, port);

    } else {
        smsg->delay = 0;
    }
}


/*
 * nxt_port_read_pending() for use after the application process "pid" has
 * exited.  The reader does not wait at a mark of that process for a socket
 * message that cannot come, here or in a later read.  Marks of other senders
 * are left alone.
 */

void
nxt_port_read_orphaned(nxt_task_t *task, nxt_port_t *port, nxt_pid_t pid)
{
    nxt_port_mark_sender_t  *sender;

    sender = nxt_port_mark_slot(port, pid);

    if (nxt_fast_path(sender != NULL)) {
        sender->exited = 1;
    }

    nxt_port_read_pending(task, port);
}


/*
 * Report a message whose control data could not be taken, on the way to
 * dropping it.
 *
 * Truncation is called out separately because it is the case a reader of the
 * log cannot otherwise infer: the payload and, on Linux, the kernel
 * credential arrived intact, and only the SCM_RIGHTS was cut -- so what a
 * handler would see is a well-formed, authenticated message whose descriptor
 * is -1.  The message is named by type and stream, which is what ties the
 * loss to the start, mmap or port hand-off that will not complete.
 *
 * "n" is the payload length recvmsg() returned; below sizeof(nxt_port_msg_t)
 * there is no header to name the message by.
 */

static void
nxt_port_oob_error_alert(nxt_task_t *task, nxt_port_t *port,
    nxt_recv_oob_t *oob, nxt_port_recv_msg_t *msg, ssize_t n)
{
    if (nxt_fast_path(!oob->truncated)) {
        nxt_alert(task, "failed to get oob data from %d", port->socket.fd);

        return;
    }

    if (n >= (ssize_t) sizeof(nxt_port_msg_t)) {
        nxt_alert(task, "port{%d,%d} %d: control data truncated on message "
                        "type %d stream #%uD; message dropped",
                  (int) port->pid, (int) port->id, port->socket.fd,
                  (int) msg->port_msg.type, msg->port_msg.stream);

    } else {
        nxt_alert(task, "port{%d,%d} %d: control data truncated on a %z byte "
                        "message; message dropped",
                  (int) port->pid, (int) port->id, port->socket.fd, n);
    }
}


/*
 * Ends the RPC of a message that is dropped because its descriptors did not
 * fit in the descriptor table of this process.  Otherwise the RPC never ends,
 * and an operation that waits for it blocks all the operations after it.
 *
 * A lost reply is handled as an error reply.  A lost request is answered with
 * an error.  The kernel delivers the credentials before the descriptors, so
 * the sender is known.  A lost port of a new process is refused, and that ends
 * the process.  A worker that has lost its shared memory or the port of one of
 * its threads is replaced.
 */

static void
nxt_port_truncated_msg_error(nxt_task_t *task, nxt_port_t *port,
    nxt_recv_oob_t *oob, nxt_port_recv_msg_t *msg, nxt_buf_t *b, ssize_t n)
{
    nxt_buf_t            buf;
    nxt_port_t           *reply_port;
    nxt_port_recv_msg_t  err;

    if (!oob->truncated || n < (ssize_t) sizeof(nxt_port_msg_t)) {
        return;
    }

    if (msg->port_msg.type == _NXT_PORT_MSG_MMAP) {
        /* Workers send it to the ports of the router threads, too. */
        nxt_port_replace_sender(task, msg);
        return;
    }

    /*
     * Not on a port of a router thread.  It gets no RPC_READY, no NEW_PORT and
     * no requests.  Its DATA is a response, which nobody waits to have
     * answered.  And rt->ports has no lock: only the main thread may read it.
     */
    if (nxt_slow_path(port->id != 0)) {
        return;
    }

    switch (msg->port_msg.type) {

    case _NXT_PORT_MSG_RPC_READY:
        nxt_memzero(&buf, sizeof(nxt_buf_t));

        err = *msg;

        err.fd[0] = -1;
        err.fd[1] = -1;
        err.buf = &buf;
        err.size = 0;
        err.cancelled = 0;
        err.u.data = NULL;

        err.port_msg.type = _NXT_PORT_MSG_RPC_ERROR;
        err.port_msg.last = 1;
        err.port_msg.mmap = 0;
        err.port_msg.nf = 0;
        err.port_msg.mf = 0;

        port->handler(task, &err);

        break;

    case _NXT_PORT_MSG_DATA:
    case _NXT_PORT_MSG_START_PROCESS:
    case _NXT_PORT_MSG_CONF_STORE:
    case _NXT_PORT_MSG_CERT_STORE:
    case _NXT_PORT_MSG_SCRIPT_STORE:
        reply_port = nxt_runtime_port_find(task->thread->runtime,
                                           nxt_recv_msg_cmsg_pid(msg),
                                           msg->port_msg.reply_port);

        if (nxt_fast_path(reply_port != NULL)) {
            (void) nxt_port_socket_write(task, reply_port,
                                         NXT_PORT_MSG_RPC_ERROR, -1,
                                         msg->port_msg.stream, 0, NULL);
        }

        break;

    case _NXT_PORT_MSG_NEW_PORT:
        b->mem.free = b->mem.pos + n - sizeof(nxt_port_msg_t);
        msg->buf = b;

        /*
         * An error means that the message is not from main or a prototype,
         * or that the sender is unknown.  Such a message must not end a start.
         * A worker sends the ports of its threads itself, with no stream.
         */

        if (nxt_port_refuse_new_port(task, msg) != NXT_OK
            && msg->port_msg.stream == 0)
        {
            nxt_port_replace_sender(task, msg);
        }

        break;

    default:
        break;
    }
}


static void
nxt_port_read_handler(nxt_task_t *task, void *obj, void *data)
{
    ssize_t              n;
    nxt_buf_t            *b;
    nxt_int_t            ret;
    nxt_port_t           *port;
    nxt_recv_oob_t       oob;
    nxt_port_recv_msg_t  msg;
    struct iovec         iov[2];

    port = msg.port = nxt_container_of(obj, nxt_port_t, socket);

    nxt_assert(port->engine == task->thread->engine);

    for ( ;; ) {
        b = nxt_port_buf_alloc(port);

        if (nxt_slow_path(b == NULL)) {
            /*
             * Buffer pool exhausted (transient OOM on port mem_pool).
             * Falling through would dereference b->mem.pos and crash;
             * disarm the read event and route through the orderly
             * error path instead.  No timer infrastructure exists for
             * ports, so there is no way to re-arm the read later:
             * terminal teardown via nxt_port_error_handler is the
             * strict improvement over the NULL dereference.
             */
            nxt_alert(task, "port{%d,%d} %d: buf alloc failed; "
                            "disabling read",
                      (int) port->pid, (int) port->id, port->socket.fd);
            nxt_fd_event_block_read(task->thread->engine, &port->socket);
            goto fail;
        }

        /* Guards against a future regression emptying the branch above. */
        nxt_assert(b != NULL);

        iov[0].iov_base = &msg.port_msg;
        iov[0].iov_len = sizeof(nxt_port_msg_t);

        iov[1].iov_base = b->mem.pos;
        iov[1].iov_len = port->max_size;

        n = nxt_socketpair_recv(&port->socket, iov, 2, &oob);

        if (n > 0) {
            msg.fd[0] = -1;
            msg.fd[1] = -1;

#if (NXT_USE_CMSG_PID)
            /*
             * Fail safe: a message without SCM_CREDENTIALS must never
             * be attributed to a valid sender PID.
             */
            msg.cmsg_pid = -1;
#endif

            ret = nxt_socket_msg_oob_get(&oob, msg.fd,
                                         nxt_recv_msg_cmsg_pid_ref(&msg));
            if (nxt_slow_path(ret != NXT_OK)) {
                nxt_port_oob_error_alert(task, port, &oob, &msg, n);
                nxt_port_truncated_msg_error(task, port, &oob, &msg, b, n);

                /*
                 * Whatever part of the SCM_RIGHTS did arrive is in msg.fd;
                 * the dispatcher does not reclaim descriptors once a message
                 * is refused here, so close them before dropping it.
                 */
                nxt_port_close_fds(msg.fd);

                /*
                 * Only this message is wrong, not the port: drop it and read
                 * on, as nxt_port_queue_read_handler() does.
                 */
                nxt_port_buf_free(port, b);

                if (port->socket.read_ready) {
                    continue;
                }

                return;
            }

            msg.buf = b;
            msg.size = n;

            nxt_port_read_msg_process(task, port, &msg);

            /*
             * To disable instant completion or buffer re-usage,
             * handler should reset 'msg.buf'.
             */
            if (msg.buf == b) {
                nxt_port_buf_free(port, b);
            }

            if (port->socket.read_ready) {
                continue;
            }

            return;
        }

        if (n == NXT_AGAIN) {
            nxt_port_buf_free(port, b);

            /* See the comment in nxt_port_queue_read_handler(). */
            if (!nxt_fd_event_is_active(port->socket.read)) {
                nxt_fd_event_enable_read(task->thread->engine, &port->socket);
            }

            return;
        }

        nxt_port_buf_free(port, b);

fail:
        /* n == 0 || error  */
        nxt_work_queue_add(&task->thread->engine->fast_work_queue,
                           nxt_port_error_handler, task, &port->socket, NULL);
        return;
    }
}


static void
nxt_port_drop_ahead(nxt_port_t *port)
{
    nxt_port_recv_msg_t  *smsg;

    smsg = port->socket_msg;

    if (smsg != NULL && smsg->size != 0) {
        ((nxt_port_suspended_msg_t *) smsg)->dropped_after++;

    } else {
        port->from_socket--;
    }
}


static void
nxt_port_queue_read_handler(nxt_task_t *task, void *obj, void *data)
{
    ssize_t              n;
    nxt_buf_t            *b;
    nxt_int_t            ret;
    nxt_port_t           *port;
    struct iovec         iov[2];
    nxt_recv_oob_t       oob;
    nxt_port_queue_t     *queue;
    nxt_port_recv_msg_t  msg, *smsg, older;
    nxt_pid_t            pid;
    uint8_t              qmsg[NXT_PORT_QUEUE_MSG_SIZE];

    port = nxt_container_of(obj, nxt_port_t, socket);
    msg.port = port;

    nxt_assert(port->engine == task->thread->engine);

    queue = port->queue;
    nxt_atomic_fetch_add(&queue->nitems, 1);

    for ( ;; ) {

        /*
         * Fail safe: messages dequeued from the shared memory queue carry
         * neither file descriptors nor socket credentials.  Reset both up
         * front so a queue message can never be seen carrying an fd or a
         * sender PID left over from a socket message processed on a previous
         * loop iteration.  The fd reset matters for the reject paths in the
         * privileged handlers: they call nxt_port_recv_msg_close_fds(), which
         * would otherwise close a stale descriptor in this process.  The
         * socket and suspended-message paths overwrite these fields below.
         */
        msg.fd[0] = -1;
        msg.fd[1] = -1;
#if (NXT_USE_CMSG_PID)
        msg.cmsg_pid = -1;
#endif

        if (port->from_socket <= 0) {
            n = nxt_port_queue_recv(queue, qmsg);

            if (n < 0 && !port->socket.read_ready) {
                nxt_port_queue_idle(queue);

                n = nxt_port_queue_recv(queue, qmsg);
                if (n < 0) {
                    nxt_port_mark_reap(task, port);
                    return;
                }

                nxt_atomic_fetch_add(&queue->nitems, 1);
            }

            /* A mark of libunit has the pid of the sender after the type. */
            if ((n == 1 || n == 1 + (ssize_t) sizeof(nxt_pid_t))
                && qmsg[0] == _NXT_PORT_MSG_READ_SOCKET)
            {
                if (n != 1) {
                    nxt_memcpy(&pid, qmsg + 1, sizeof(nxt_pid_t));
                    nxt_port_mark_count(port, pid, 1);
                }

                /*
                 * While from_socket is negative, the marker is that of a
                 * socket message that was read ahead of it and dropped:
                 * it only brings from_socket back to 0, so the handler does
                 * not wait on the socket for a message that is gone.
                 */
                port->from_socket++;

                nxt_debug(task, "port{%d,%d} %d: dequeue 1 read_socket %d",
                          (int) port->pid, (int) port->id, port->socket.fd,
                          port->from_socket);

                continue;
            }

            nxt_debug(task, "port{%d,%d} %d: dequeue %d",
                      (int) port->pid, (int) port->id, port->socket.fd,
                      (int) n);

        } else {
            if ((smsg = port->socket_msg) != NULL && smsg->size != 0) {
                msg.port_msg = smsg->port_msg;
                b = smsg->buf;
                n = smsg->size;
                msg.fd[0] = smsg->fd[0];
                msg.fd[1] = smsg->fd[1];

#if (NXT_USE_CMSG_PID)
                msg.cmsg_pid = smsg->cmsg_pid;
#endif

                smsg->size = 0;

                port->from_socket--;

                /* The markers of the messages dropped after it are next. */
                port->from_socket -=
                    ((nxt_port_suspended_msg_t *) smsg)->dropped_after;
                ((nxt_port_suspended_msg_t *) smsg)->dropped_after = 0;

                nxt_debug(task, "port{%d,%d} %d: use suspended message %d",
                          (int) port->pid, (int) port->id, port->socket.fd,
                          (int) n);

                goto process;
            }

            n = -1;
        }

        if (n < 0 && !port->socket.read_ready) {
            ret = (port->from_socket > 0) ? nxt_port_mark_check(port)
                                          : NXT_DECLINED;

            if (ret == NXT_AGAIN) {
                /* Look again when a writer comes, or else on a timer. */
                nxt_port_mark_watch(task, port);
                nxt_port_queue_idle(queue);
                return;
            }

            if (ret == NXT_DECLINED) {
                /* Items can wait behind the mark: keep them in "nitems". */
                nxt_atomic_fetch_add(&queue->nitems, -1);
                return;
            }

            /* Read the socket to EAGAIN before the mark is given up. */
            port->socket.read_ready = 1;
        }

        b = nxt_port_buf_alloc(port);

        if (nxt_slow_path(b == NULL)) {
            /*
             * Buffer pool exhausted (transient OOM on port mem_pool).
             * Falling through would dereference b->mem.pos in either
             * the dequeue memcpy or the iov[1] recv branch.  Disarm
             * the read event, decrement the queue counter, and route
             * through the orderly error handler; terminal teardown is
             * the strict improvement over the NULL dereference.
             */
            nxt_alert(task, "port{%d,%d} %d: buf alloc failed; "
                            "disabling read",
                      (int) port->pid, (int) port->id, port->socket.fd);
            nxt_fd_event_block_read(task->thread->engine, &port->socket);
            nxt_atomic_fetch_add(&queue->nitems, -1);
            nxt_work_queue_add(&task->thread->engine->fast_work_queue,
                               nxt_port_error_handler, task, &port->socket,
                               NULL);
            return;
        }

        /* Guards against a future regression emptying the branch above. */
        nxt_assert(b != NULL);

        if (n >= (ssize_t) sizeof(nxt_port_msg_t)) {
            nxt_memcpy(&msg.port_msg, qmsg, sizeof(nxt_port_msg_t));

            if (n > (ssize_t) sizeof(nxt_port_msg_t)) {
                nxt_memcpy(b->mem.pos, qmsg + sizeof(nxt_port_msg_t),
                           n - sizeof(nxt_port_msg_t));
            }

        } else {
            iov[0].iov_base = &msg.port_msg;
            iov[0].iov_len = sizeof(nxt_port_msg_t);

            iov[1].iov_base = b->mem.pos;
            iov[1].iov_len = port->max_size;

            n = nxt_socketpair_recv(&port->socket, iov, 2, &oob);

            /* A wake-up has no mark, all other messages of libunit do. */
            if (n >= (ssize_t) sizeof(nxt_port_msg_t)
                && msg.port_msg.type != _NXT_PORT_MSG_READ_QUEUE
                && msg.port_msg.pid != nxt_pid)
            {
                nxt_port_mark_count(port, msg.port_msg.pid, -1);
            }

            if (n > 0) {
                msg.fd[0] = -1;
                msg.fd[1] = -1;

#if (NXT_USE_CMSG_PID)
                /* Fail safe, see nxt_port_read_handler(). */
                msg.cmsg_pid = -1;
#endif

                ret = nxt_socket_msg_oob_get(&oob, msg.fd,
                                             nxt_recv_msg_cmsg_pid_ref(&msg));
                if (nxt_slow_path(ret != NXT_OK)) {
                    nxt_port_oob_error_alert(task, port, &oob, &msg, n);
                    nxt_port_truncated_msg_error(task, port, &oob, &msg, b, n);

                    /* See nxt_port_read_handler(). */
                    nxt_port_close_fds(msg.fd);

                    /*
                     * Unwind what this iteration took, then keep draining.
                     * Returning bare -- which is what this site did -- strands
                     * the buffer and the READ_SOCKET marker this read was
                     * consuming, and it strands whatever was queued behind
                     * them: queue->nitems is non-zero for the whole
                     * invocation, which is precisely how nxt_port_queue_send()
                     * decides a reader is already awake and skips the socket
                     * notification.  A message enqueued in that window is
                     * therefore never announced, and returning here means
                     * nobody ever comes back for it -- one refused datagram
                     * costing the port every message queued behind it.
                     *
                     * nitems is deliberately not decremented here.  The
                     * handler holds exactly one nitems credit for the whole
                     * invocation, and whichever exit it finally takes releases
                     * it -- the empty-queue check above, or the loop's own
                     * termination.  Decrementing here as well as there would
                     * give back one credit twice.
                     */
                    if (n == (ssize_t) sizeof(nxt_port_msg_t)
                        && msg.port_msg.type == _NXT_PORT_MSG_READ_QUEUE)
                    {
                        /* A wake-up has no marker, so count none. */

                    } else if (port->from_socket > 0) {
                        port->from_socket--;

                    } else {
                        /* Ahead of its marker: see nxt_port_suspended_msg_t. */
                        nxt_port_drop_ahead(port);
                    }

                    nxt_port_buf_free(port, b);

                    continue;
                }
            }

            if (n == (ssize_t) sizeof(nxt_port_msg_t)
                && msg.port_msg.type == _NXT_PORT_MSG_READ_QUEUE)
            {
                /*
                 * A wake-up marker carries no payload and needs no
                 * descriptor, but the sender chooses the type byte and
                 * SCM_RIGHTS is already attached by the time it is read.
                 * This exit never reaches nxt_port_read_msg_process(), so
                 * the close at its tail cannot cover it.
                 */
                nxt_port_close_fds(msg.fd);

                nxt_port_buf_free(port, b);

                nxt_debug(task, "port{%d,%d} %d: recv %d read_queue",
                          (int) port->pid, (int) port->id, port->socket.fd,
                          (int) n);

                continue;
            }

            nxt_debug(task, "port{%d,%d} %d: recvmsg %d",
                      (int) port->pid, (int) port->id, port->socket.fd,
                      (int) n);

            if (n > 0) {
                if (port->from_socket <= 0) {
                    nxt_debug(task, "port{%d,%d} %d: suspend message %d",
                              (int) port->pid, (int) port->id, port->socket.fd,
                              (int) n);

                    smsg = port->socket_msg;
                    older.size = 0;

                    if (nxt_slow_path(smsg == NULL)) {
                        smsg = nxt_mp_zalloc(port->mem_pool,
                                          sizeof(nxt_port_suspended_msg_t));

                        if (nxt_slow_path(smsg == NULL)) {
                            nxt_alert(task, "port{%d,%d} %d: suspend message "
                                            "failed",
                                      (int) port->pid, (int) port->id,
                                      port->socket.fd);

                            /*
                             * Drop the message and keep draining, as the
                             * OOB error above does.  A bare return kept the
                             * nitems credit, so no later queue message was
                             * announced on the socket and the port stalled;
                             * it also leaked the buffer.
                             */
                            nxt_port_close_fds(msg.fd);
                            nxt_port_buf_free(port, b);
                            nxt_port_drop_ahead(port);

                            continue;
                        }

                        port->socket_msg = smsg;

                    } else if (nxt_slow_path(smsg->size != 0)) {
                        /*
                         * A second message ahead of its marker.  A sender
                         * that puts the marker first cannot cause it.  The
                         * queue is empty, so the older message waits for
                         * nothing: handle it now, as if its marker had come,
                         * and keep the new one.  A dropped message would
                         * leave its marker count to a later, honest one.
                         */
                        older = *smsg;

                        port->from_socket -= 1 +
                            ((nxt_port_suspended_msg_t *) smsg)->dropped_after;
                        ((nxt_port_suspended_msg_t *) smsg)->dropped_after = 0;
                    }

                    smsg->port_msg = msg.port_msg;
                    smsg->buf = b;
                    smsg->size = n;
                    smsg->fd[0] = msg.fd[0];
                    smsg->fd[1] = msg.fd[1];

#if (NXT_USE_CMSG_PID)
                    smsg->cmsg_pid = msg.cmsg_pid;
#endif

                    if (nxt_slow_path(older.size != 0)) {
                        msg = older;
                        msg.port = port;
                        b = older.buf;
                        n = older.size;

                        goto process;
                    }

                    continue;
                }

                port->from_socket--;
            }
        }

    process:

        if (n > 0) {
            msg.buf = b;
            msg.size = n;

            nxt_port_read_msg_process(task, port, &msg);

            /*
             * To disable instant completion or buffer re-usage,
             * handler should reset 'msg.buf'.
             */
            if (msg.buf == b) {
                nxt_port_buf_free(port, b);
            }

            continue;
        }

        if (n == NXT_AGAIN) {
            nxt_port_buf_free(port, b);

            /*
             * An active read event stays registered, so EAGAIN needs no
             * re-arm: the next datagram raises a new event.  On epoll the
             * enable is an EPOLL_CTL_MOD even when the event is active, and
             * this point is reached once per drain of the port.  Enable only
             * an event that is not active.
             */
            if (!nxt_fd_event_is_active(port->socket.read)) {
                nxt_fd_event_enable_read(task->thread->engine, &port->socket);
            }

            if (port->from_socket > 0) {
                nxt_port_mark_orphan(task, port);
            }

            continue;
        }

        /* n == 0 || n == NXT_ERROR */

        /*
         * Give back the nitems credit and the buffer, as the other exits do.
         * With the credit kept, a sender would not announce its messages.
         */
        nxt_atomic_fetch_add(&queue->nitems, -1);
        nxt_port_buf_free(port, b);

        nxt_work_queue_add(&task->thread->engine->fast_work_queue,
                           nxt_port_error_handler, task, &port->socket, NULL);
        return;
    }
}


typedef struct {
    uint32_t  stream;
    uint32_t  pid;
} nxt_port_frag_key_t;


static nxt_int_t
nxt_port_lvlhsh_frag_test(nxt_lvlhsh_query_t *lhq, void *data)
{
    nxt_port_recv_msg_t  *fmsg;
    nxt_port_frag_key_t  *frag_key;

    fmsg = data;
    frag_key = (nxt_port_frag_key_t *) lhq->key.start;

    if (lhq->key.length == sizeof(nxt_port_frag_key_t)
        && frag_key->stream == fmsg->port_msg.stream
        && frag_key->pid == (uint32_t) fmsg->port_msg.pid)
    {
        return NXT_OK;
    }

    return NXT_DECLINED;
}


static void *
nxt_port_lvlhsh_frag_alloc(void *ctx, size_t size)
{
    return nxt_mp_align(ctx, size, size);
}


static void
nxt_port_lvlhsh_frag_free(void *ctx, void *p)
{
    nxt_mp_free(ctx, p);
}


static const nxt_lvlhsh_proto_t  lvlhsh_frag_proto  nxt_aligned(64) = {
    NXT_LVLHSH_DEFAULT,
    nxt_port_lvlhsh_frag_test,
    nxt_port_lvlhsh_frag_alloc,
    nxt_port_lvlhsh_frag_free,
};


/*
 * An upper bound on what nxt_port_mmap_read() allocates for each record:
 * nxt_buf_mem_ts_alloc() takes the memory part of an nxt_buf_t followed by
 * its thread-safe completion state, a work item and an engine pointer.
 */
#define NXT_PORT_FRAG_MMAP_BUF_COST                                           \
    (sizeof(nxt_buf_t) + sizeof(nxt_work_t) + sizeof(void *))


/*
 * What a fragment kept for reassembly costs the receiver: the whole buffer
 * it came in, port->max_size, however little of it carries.  Counting the
 * payload alone let a stream of empty fragments hold buffers without limit.
 * An mmap fragment also keeps a buffer per record, and a record may name
 * no bytes at all: a max_size fragment of empty records is some 1,300
 * buffers, so each of them is charged too.
 */
static size_t
nxt_port_frag_cost(nxt_port_t *port, nxt_port_recv_msg_t *msg)
{
    size_t     cost;
    nxt_buf_t  *b;

    cost = nxt_max(msg->size, port->max_size);

    if (msg->port_msg.mmap) {
        for (b = msg->buf; b != NULL; b = b->next) {
            cost += NXT_PORT_FRAG_MMAP_BUF_COST;
        }
    }

    return cost;
}


static nxt_port_recv_msg_t *
nxt_port_frag_start(nxt_task_t *task, nxt_port_t *port,
    nxt_port_recv_msg_t *msg)
{
    size_t               cost;
    nxt_int_t            res;
    nxt_lvlhsh_query_t   lhq;
    nxt_port_recv_msg_t  *fmsg;
    nxt_port_frag_key_t  frag_key;

    nxt_debug(task, "start frag stream #%uD", msg->port_msg.stream);

    if (nxt_slow_path(port->frag_streams >= NXT_PORT_FRAG_STREAMS_MAX)) {
        nxt_port_frag_evict(task, port, msg);
    }

    cost = nxt_port_frag_cost(port, msg);

    if (nxt_slow_path(msg->size > NXT_PORT_FRAG_SIZE_MAX
                      || cost > NXT_PORT_FRAG_TOTAL_MAX - port->frag_size))
    {
        nxt_alert(task, "port %d: fragmented message #%uD from pid %PI "
                  "exceeds the reassembly limit, dropped", port->socket.fd,
                  msg->port_msg.stream, msg->port_msg.pid);
        return NULL;
    }

    fmsg = nxt_mp_alloc(port->mem_pool, sizeof(nxt_port_recv_msg_t));

    if (nxt_slow_path(fmsg == NULL)) {
        return NULL;
    }

    *fmsg = *msg;

    frag_key.stream = fmsg->port_msg.stream;
    frag_key.pid = fmsg->port_msg.pid;

    lhq.key_hash = nxt_murmur_hash2(&frag_key, sizeof(nxt_port_frag_key_t));
    lhq.key.length = sizeof(nxt_port_frag_key_t);
    lhq.key.start = (u_char *) &frag_key;
    lhq.proto = &lvlhsh_frag_proto;
    lhq.replace = 0;
    lhq.value = fmsg;
    lhq.pool = port->mem_pool;

    res = nxt_lvlhsh_insert(&port->frags, &lhq);

    switch (res) {

    case NXT_OK:
        fmsg->frag_held = cost;

        port->frag_streams++;
        port->frag_size += cost;

        nxt_queue_insert_tail(&port->frag_queue, &fmsg->frag_link);

        return fmsg;

    case NXT_DECLINED:
        nxt_log(task, NXT_LOG_WARN, "duplicate frag stream #%uD",
                fmsg->port_msg.stream);
        nxt_mp_free(port->mem_pool, fmsg);

        return NULL;

    default:
        nxt_log(task, NXT_LOG_WARN, "failed to add frag stream #%uD",
                fmsg->port_msg.stream);

        nxt_mp_free(port->mem_pool, fmsg);

        return NULL;

    }
}


static nxt_port_recv_msg_t *
nxt_port_frag_find(nxt_task_t *task, nxt_port_t *port, nxt_port_recv_msg_t *msg)
{
    nxt_int_t            res;
    nxt_bool_t           last;
    nxt_lvlhsh_query_t   lhq;
    nxt_port_frag_key_t  frag_key;

    last = msg->port_msg.mf == 0;

    nxt_debug(task, "%s frag stream #%uD", last ? "last" : "next",
              msg->port_msg.stream);

    frag_key.stream = msg->port_msg.stream;
    frag_key.pid = msg->port_msg.pid;

    lhq.key_hash = nxt_murmur_hash2(&frag_key, sizeof(nxt_port_frag_key_t));
    lhq.key.length = sizeof(nxt_port_frag_key_t);
    lhq.key.start = (u_char *) &frag_key;
    lhq.proto = &lvlhsh_frag_proto;
    lhq.pool = port->mem_pool;

    res = last != 0 ? nxt_lvlhsh_delete(&port->frags, &lhq) :
          nxt_lvlhsh_find(&port->frags, &lhq);

    switch (res) {

    case NXT_OK:
        if (last) {
            nxt_port_frag_unaccount(port, lhq.value);
        }

        return lhq.value;

    default:
        nxt_log(task, NXT_LOG_INFO, "frag stream #%uD not found",
                frag_key.stream);

        return NULL;
    }
}


static void
nxt_port_frag_unaccount(nxt_port_t *port, nxt_port_recv_msg_t *fmsg)
{
    port->frag_streams--;
    port->frag_size -= fmsg->frag_held;

    nxt_queue_remove(&fmsg->frag_link);
}


/*
 * Makes room for the new stream in "msg" when NXT_PORT_FRAG_STREAMS_MAX are
 * open: the oldest stream is dropped as a whole.  A peer that opens streams
 * and never ends them thus cannot block reassembly for good.  To keep out a
 * message of another sender, it must open that many new streams between
 * two fragments of that message, for every message.
 */
static void
nxt_port_frag_evict(nxt_task_t *task, nxt_port_t *port,
    nxt_port_recv_msg_t *msg)
{
    nxt_port_recv_msg_t  *old;

    old = nxt_queue_link_data(nxt_queue_first(&port->frag_queue),
                              nxt_port_recv_msg_t, frag_link);

    nxt_alert(task, "port %d: %uD fragmented messages already in progress, "
              "dropping the oldest, stream #%uD from pid %PI, for stream "
              "#%uD from pid %PI", port->socket.fd, port->frag_streams,
              old->port_msg.stream, old->port_msg.pid, msg->port_msg.stream,
              msg->port_msg.pid);

    nxt_port_frag_drop(task, port, old, 1);
}


/*
 * Would appending "msg" to the stream being reassembled in "fmsg" pass a
 * limit?  The per-port total is checked only for a fragment that keeps the
 * stream open, against its "cost": the last one hands the whole message
 * over at once.  A stream and the port's total are kept under their
 * limits, so neither subtraction can wrap.
 */
static nxt_bool_t
nxt_port_frag_fits(nxt_task_t *task, nxt_port_t *port,
    nxt_port_recv_msg_t *fmsg, nxt_port_recv_msg_t *msg, size_t cost)
{
    if (nxt_slow_path(msg->size > NXT_PORT_FRAG_SIZE_MAX - fmsg->size)) {
        nxt_alert(task, "port %d: fragmented message #%uD from pid %PI "
                  "exceeds %d bytes, dropped", port->socket.fd,
                  msg->port_msg.stream, msg->port_msg.pid,
                  NXT_PORT_FRAG_SIZE_MAX);
        return 0;
    }

    if (msg->port_msg.mf != 0
        && nxt_slow_path(cost > NXT_PORT_FRAG_TOTAL_MAX - port->frag_size))
    {
        nxt_alert(task, "port %d: fragmented messages in progress exceed "
                  "%d bytes, dropping stream #%uD from pid %PI",
                  port->socket.fd, NXT_PORT_FRAG_TOTAL_MAX,
                  msg->port_msg.stream, msg->port_msg.pid);
        return 0;
    }

    return 1;
}


/*
 * Gives back the buffers of a reassembled message, each the way it came:
 * a shared memory buffer is completed, a read buffer returns to the port.
 * The fragments of one stream need not all have come the same way -- the
 * sender picks plain or mmap per fragment -- so the last fragment's mmap
 * bit does not say how to release what the earlier ones brought.
 */
static void
nxt_port_frag_bufs_release(nxt_task_t *task, nxt_port_t *port, nxt_buf_t *b)
{
    nxt_buf_t  *next;

    for ( /* void */ ; b != NULL; b = next) {
        next = b->next;
        b->next = NULL;

        if (nxt_buf_is_port_mmap(b)) {
            nxt_work_queue_add(port->socket.read_work_queue,
                               b->completion_handler, task, b, b->parent);

        } else {
            nxt_port_buf_free(port, b);
        }
    }
}


/*
 * Drops a stream that passed a limit, or the oldest one when a new stream
 * needs its place (nxt_port_frag_evict()): out of ->frags if it is still there,
 * then everything it had accumulated -- buffers, the first fragment's
 * descriptors, the stream itself.  Its later fragments find no stream and
 * are discarded by the "not found" path.
 */
static void
nxt_port_frag_drop(nxt_task_t *task, nxt_port_t *port,
    nxt_port_recv_msg_t *fmsg, nxt_bool_t in_hash)
{
    nxt_lvlhsh_query_t   lhq;
    nxt_port_frag_key_t  frag_key;

    if (in_hash) {
        frag_key.stream = fmsg->port_msg.stream;
        frag_key.pid = fmsg->port_msg.pid;

        lhq.key_hash = nxt_murmur_hash2(&frag_key,
                                        sizeof(nxt_port_frag_key_t));
        lhq.key.length = sizeof(nxt_port_frag_key_t);
        lhq.key.start = (u_char *) &frag_key;
        lhq.proto = &lvlhsh_frag_proto;
        lhq.pool = port->mem_pool;

        if (nxt_lvlhsh_delete(&port->frags, &lhq) == NXT_OK) {
            nxt_port_frag_unaccount(port, fmsg);
        }
    }

    /*
     * A stream started while cancelled holds copies only: the caller freed
     * its buffers and closed its descriptors.
     */
    if (fmsg->cancelled == 0) {
        nxt_port_frag_bufs_release(task, port, fmsg->buf);

        nxt_port_close_fds(fmsg->fd);
    }

    nxt_mp_free(port->mem_pool, fmsg);
}


/*
 * Did nxt_port_mmap_read() turn an mmap fragment into shared memory
 * buffers?  A fragment that is empty, carries only part of a record, or
 * whose first record names no segment leaves msg->buf at the read buffer
 * "orig_b", or at NULL.  Kept in a stream, the read buffer would also be
 * given back to port->free_bufs by the caller and reused for the next
 * message while the stream still held it; the sender never sends such a
 * fragment, so the fragment is refused.  msg->buf is set back to "orig_b"
 * for the caller to free.
 */
static nxt_bool_t
nxt_port_frag_mmap_valid(nxt_task_t *task, nxt_port_t *port,
    nxt_port_recv_msg_t *msg, nxt_buf_t *orig_b)
{
    if (nxt_fast_path(msg->buf != orig_b && msg->buf != NULL)) {
        return 1;
    }

    nxt_alert(task, "port %d: mmap fragment of message #%uD from pid %PI "
              "carries no shared memory buffer, dropped", port->socket.fd,
              msg->port_msg.stream, msg->port_msg.pid);

    msg->buf = orig_b;
    msg->size = 0;

    return 0;
}


static void
nxt_port_read_msg_process(nxt_task_t *task, nxt_port_t *port,
    nxt_port_recv_msg_t *msg)
{
    size_t               cost;
    nxt_buf_t            *b, *orig_b, *next;
    nxt_port_recv_msg_t  *fmsg;

    if (nxt_slow_path(msg->size < sizeof(nxt_port_msg_t))) {
        nxt_alert(task, "port %d: too small message:%uz",
                  port->socket.fd, msg->size);

        nxt_port_close_fds(msg->fd);

        return;
    }

    /* adjust size to actual buffer used size */
    msg->size -= sizeof(nxt_port_msg_t);

    b = orig_b = msg->buf;
    b->mem.free += msg->size;

    msg->cancelled = 0;

    if (nxt_slow_path(msg->port_msg.nf != 0)) {

        fmsg = nxt_port_frag_find(task, port, msg);

        if (nxt_slow_path(fmsg == NULL)) {
            goto fmsg_failed;
        }

        if (nxt_fast_path(fmsg->cancelled == 0)) {

            if (msg->port_msg.mmap) {
                nxt_port_mmap_read(task, msg);

                if (nxt_slow_path(!nxt_port_frag_mmap_valid(task, port, msg,
                                                            orig_b)))
                {
                    /* The last fragment's lookup took it out already. */
                    nxt_port_frag_drop(task, port, fmsg,
                                       msg->port_msg.mf != 0);

                    b = orig_b;

                    goto fmsg_failed;
                }
            }

            /* The last fragment is not kept, so it is not charged. */
            cost = (msg->port_msg.mf != 0) ? nxt_port_frag_cost(port, msg) : 0;

            if (nxt_slow_path(!nxt_port_frag_fits(task, port, fmsg, msg,
                                                  cost)))
            {
                /* The last fragment's lookup took the stream out already. */
                nxt_port_frag_drop(task, port, fmsg, msg->port_msg.mf != 0);

                /* This fragment's own buffers complete on the common path. */
                b = msg->buf;

                goto fmsg_failed;
            }

            nxt_buf_chain_add(&fmsg->buf, msg->buf);

            fmsg->size += msg->size;

            if (msg->port_msg.mf != 0) {
                fmsg->frag_held += cost;
                port->frag_size += cost;
            }

            msg->buf = NULL;
            b = NULL;

            if (nxt_fast_path(msg->port_msg.mf == 0)) {

                b = fmsg->buf;

                /* The last fragment: one probe for the whole message. */
                NXT_USDT(port__recv, fmsg->port_msg.stream,
                         fmsg->port_msg.type);

                port->handler(task, fmsg);

                /*
                 * The assembled message's descriptors are about to overwrite
                 * this fragment's own, which would drop them unnoticed.
                 */
                nxt_port_close_fds(msg->fd);

                msg->buf = fmsg->buf;
                msg->fd[0] = fmsg->fd[0];
                msg->fd[1] = fmsg->fd[1];

                /*
                 * To disable instant completion or buffer re-usage,
                 * handler should reset 'msg.buf'.  Whatever it leaves is
                 * released here, buffer by buffer: this fragment's own read
                 * buffer is in the chain only when it came plain, and an
                 * mmap fragment's is freed by the caller once msg->buf is
                 * restored below.
                 */
                if (msg->buf == b) {
                    nxt_port_frag_bufs_release(task, port, b);

                    msg->buf = NULL;
                }
            }
        }

        if (nxt_fast_path(msg->port_msg.mf == 0)) {
            nxt_mp_free(port->mem_pool, fmsg);
        }
    } else {
        if (nxt_slow_path(msg->port_msg.mf != 0)) {

            if (msg->port_msg.mmap && msg->cancelled == 0) {
                nxt_port_mmap_read(task, msg);

                if (nxt_slow_path(!nxt_port_frag_mmap_valid(task, port, msg,
                                                            orig_b)))
                {
                    b = orig_b;

                    goto fmsg_failed;
                }

                b = msg->buf;
            }

            fmsg = nxt_port_frag_start(task, port, msg);

            if (nxt_slow_path(fmsg == NULL)) {
                goto fmsg_failed;
            }

            fmsg->port_msg.nf = 0;
            fmsg->port_msg.mf = 0;

            if (nxt_fast_path(msg->cancelled == 0)) {
                msg->buf = NULL;
                msg->fd[0] = -1;
                msg->fd[1] = -1;
                b = NULL;

            } else {
                nxt_port_close_fds(msg->fd);
            }
        } else {
            if (nxt_fast_path(msg->cancelled == 0)) {

                if (msg->port_msg.mmap) {
                    nxt_port_mmap_read(task, msg);

                    /*
                     * A first record that gives no buffer leaves msg->buf
                     * at NULL, and many handlers read msg->buf with no
                     * check.  The handler must run: a message with the
                     * "last" bit ends its stream.  So it gets the read
                     * buffer, empty from its start, as for a message with
                     * no payload.
                     */
                    if (nxt_slow_path(msg->buf == NULL)) {
                        orig_b->mem.pos = orig_b->mem.start;
                        orig_b->mem.free = orig_b->mem.start;
                        msg->buf = orig_b;
                    }

                    b = msg->buf;
                }

                NXT_USDT(port__recv, msg->port_msg.stream, msg->port_msg.type);

                port->handler(task, msg);
            }
        }
    }

fmsg_failed:

    if (msg->port_msg.mmap && orig_b != b) {

        /*
         * To disable instant buffer completion,
         * handler should reset 'msg->buf'.
         */
        if (msg->buf == b) {
            /* complete mmap buffers */
            while (b != NULL) {
                nxt_debug(task, "complete buffer %p", b);

                nxt_work_queue_add(port->socket.read_work_queue,
                    b->completion_handler, task, b, b->parent);

                next = b->next;
                b->next = NULL;
                b = next;
            }
        }

        /* restore original buf */
        msg->buf = orig_b;
    }

    /*
     * Close whatever nothing took ownership of.  A handler that keeps a
     * descriptor sets its slot to -1, so this closes only what is genuinely
     * unclaimed, and it is idempotent for the paths that already closed.
     *
     * This sits at the tail rather than beside the handler call because the
     * paths that drop descriptors are not all handler paths: "goto
     * fmsg_failed" above skips the dispatch entirely when a fragment cannot
     * be found or started, and a middle fragment is chained into the
     * assembled message without its own fd[] being carried across.  Neither
     * runs a handler, so no per-handler close can reach them.
     *
     * The message header is attacker-chosen -- type, stream and the nf/mf
     * fragment bits are bytes off the wire, and an application holds the
     * write end of the router's main port -- so every one of those paths is
     * reachable from a compromised application, one leaked descriptor per
     * message until the table is exhausted.
     */
    nxt_port_close_fds(msg->fd);
}


static nxt_buf_t *
nxt_port_buf_alloc(nxt_port_t *port)
{
    nxt_buf_t  *b;

    if (port->free_bufs != NULL) {
        b = port->free_bufs;
        port->free_bufs = b->next;

        b->mem.pos = b->mem.start;
        b->mem.free = b->mem.start;
        b->next = NULL;
    } else {
        b = nxt_buf_mem_alloc(port->mem_pool, port->max_size, 0);
        if (nxt_slow_path(b == NULL)) {
            return NULL;
        }
    }

    return b;
}


static void
nxt_port_buf_free(nxt_port_t *port, nxt_buf_t *b)
{
    nxt_buf_chain_add(&b, port->free_bufs);
    port->free_bufs = b;
}


static void
nxt_port_error_handler(nxt_task_t *task, void *obj, void *data)
{
    int                  use_delta;
    nxt_buf_t            *b, *next;
    nxt_bool_t           closed;
    nxt_port_t           *port;
    nxt_work_queue_t     *wq;
    nxt_port_send_msg_t  *msg;

    nxt_debug(task, "port error handler %p", obj);
    /*
     * The bare TODO here historically asked for richer error context
     * (e.g. surfacing the actual socket.error to peers).  The handler
     * already drains all queued send messages, releases buffers, and
     * decrements port refcounts; richer error responses remain a
     * possible future enhancement.
     */

    port = nxt_container_of(obj, nxt_port_t, socket);

    use_delta = 0;

    if (obj == data) {
        use_delta--;
    }

    wq = &task->thread->engine->fast_work_queue;

    nxt_thread_mutex_lock(&port->write_mutex);

    nxt_queue_each(msg, &port->messages, nxt_port_send_msg_t, link) {

        nxt_port_msg_fd_uncount_locked(port, msg);

        nxt_port_msg_close_fd(msg);

        for (b = msg->buf; b != NULL; b = next) {
            next = b->next;
            b->next = NULL;

            if (nxt_buf_is_sync(b)) {
                continue;
            }

            nxt_work_queue_add(wq, b->completion_handler, task, b, b->parent);
        }

        nxt_queue_remove(&msg->link);
        use_delta--;

        nxt_port_release_send_msg(msg);

    } nxt_queue_loop;

    closed = nxt_port_is_closed_app(port);

    nxt_thread_mutex_unlock(&port->write_mutex);

    if (closed && task->thread->engine == port->engine) {
        nxt_port_unwatch(task, port);
    }

    if (use_delta != 0) {
        nxt_port_use(task, port, use_delta);
    }
}
