/*
 * Copyright (C) F5, Inc.
 */

/*
 * Regression test for control-data truncation on a port socket
 * (src/nxt_socket_msg.h, src/nxt_socket_msg.c).
 *
 * recvmsg() sets MSG_CTRUNC when it could not deliver all of the control
 * data the sender attached.  The case that matters here is an SCM_RIGHTS the
 * kernel discards while delivering everything else -- the payload and, on
 * Linux, the SCM_CREDENTIALS the receiver's SO_PASSCRED asks for.  In
 * production that happens under descriptor pressure: scm_detach_fds() cannot
 * install the descriptors and drops the whole cmsg.
 *
 * Nothing used to look at msg_flags, so what reached a handler was a message
 * that passed every check it makes -- right size, right type, kernel-validated
 * sender -- and simply had fd[0] == -1.  NEW_PORT, MMAP and CHANGE_FILE each
 * take some fd-less path from there.
 *
 * The truncation is driven directly rather than through RLIMIT_NOFILE: the
 * receive buffer's length is the other input to the same kernel decision, and
 * unlike a descriptor limit it is deterministic and leaves the rest of the
 * test process alone.  What is asserted is the contract every receive path
 * shares, that nxt_socket_msg_oob_get() and nxt_socket_msg_oob_get_fds()
 * refuse a truncated control block -- and that they refuse it after reporting
 * whatever descriptors did arrive, since the caller can only close what it
 * has been told about.
 */

#include <nxt_main.h>
#include <nxt_port.h>
#include <nxt_port_queue.h>
#include <nxt_runtime.h>
#include <nxt_socket_msg.h>
#include "nxt_tests.h"

#include <fcntl.h>


#define NXT_CTRUNC_TEST_FD_MAX  1024

/*
 * The control space the receiver has to keep for the credential cmsg before
 * the SCM_RIGHTS can begin.  Zero where the platform passes no credential.
 */
#if (NXT_CRED_USECMSG)
#define NXT_CTRUNC_TEST_CRED_SPACE  CMSG_SPACE(sizeof(nxt_socket_cred_t))
#else
#define NXT_CTRUNC_TEST_CRED_SPACE  0
#endif


static nxt_uint_t
nxt_port_ctrunc_test_fd_count(void)
{
    int         fd;
    nxt_uint_t  n;

    n = 0;

    for (fd = 0; fd < NXT_CTRUNC_TEST_FD_MAX; fd++) {
        if (nxt_test_fd_is_open(fd)) {
            n++;
        }
    }

    return n;
}


/*
 * Send one message carrying two descriptors, and receive it with a control
 * buffer of exactly "controllen" bytes, filling "oob" the way nxt_recvmsg()
 * would.  A short buffer is what makes the kernel drop the SCM_RIGHTS and
 * raise MSG_CTRUNC.
 */
static nxt_int_t
nxt_port_ctrunc_test_exchange(nxt_thread_t *thr, nxt_socket_t *pair,
    size_t controllen, nxt_recv_oob_t *oob, ssize_t *received)
{
    int             fds[2];
    u_char          payload;
    ssize_t         n;
    nxt_send_oob_t  send_oob;
    struct iovec    iov[1];
    struct msghdr   msg;

    fds[0] = open("/dev/null", O_RDONLY);
    fds[1] = open("/dev/null", O_RDONLY);

    if (fds[0] == -1 || fds[1] == -1) {
        nxt_log_alert(thr->log, "port ctrunc test failed to open /dev/null");
        goto fail;
    }

    nxt_socket_msg_oob_init(&send_oob, fds);

    payload = 0x5A;

    iov[0].iov_base = &payload;
    iov[0].iov_len = sizeof(payload);

    n = nxt_sendmsg(pair[1], iov, 1, &send_oob, 0);

    if (n != (ssize_t) sizeof(payload)) {
        nxt_log_alert(thr->log, "port ctrunc test sendmsg failed %E",
                      nxt_errno);
        goto fail;
    }

    /*
     * sendmsg() duplicated the descriptors into the socket; this end has no
     * further use for them, and leaving them open would hide a leak on the
     * receiving side behind a constant offset.
     */
    (void) close(fds[0]);
    (void) close(fds[1]);

    fds[0] = -1;
    fds[1] = -1;

    payload = 0;

    iov[0].iov_base = &payload;
    iov[0].iov_len = sizeof(payload);

    nxt_memzero(oob, sizeof(nxt_recv_oob_t));

    msg.msg_name = NULL;
    msg.msg_namelen = 0;
    msg.msg_iov = iov;
    msg.msg_iovlen = 1;
    msg.msg_control = oob->buf;
    msg.msg_controllen = controllen;
    msg.msg_flags = 0;

    n = recvmsg(pair[0], &msg, 0);

    if (n != (ssize_t) sizeof(payload) || payload != 0x5A) {
        nxt_log_alert(thr->log, "port ctrunc test recvmsg failed %z %E",
                      n, nxt_errno);
        return NXT_ERROR;
    }

    oob->size = msg.msg_controllen;
    oob->truncated = (msg.msg_flags & MSG_CTRUNC) != 0;

    *received = n;

    return NXT_OK;

fail:

    if (fds[0] != -1) {
        (void) close(fds[0]);
    }

    if (fds[1] != -1) {
        (void) close(fds[1]);
    }

    return NXT_ERROR;
}


static void
nxt_port_ctrunc_test_close_fds(nxt_fd_t *fd)
{
    nxt_uint_t  i;

    for (i = 0; i < 2; i++) {
        if (fd[i] != -1) {
            (void) close(fd[i]);
            fd[i] = -1;
        }
    }
}


/*
 * Do "controllen" bytes of control buffer hold the two descriptors that were
 * sent, and does the kernel say so?
 *
 * Returns NXT_OK when MSG_CTRUNC came back, NXT_DECLINED when the exchange
 * worked and the flag did not, and NXT_ERROR when the probe itself could not
 * run -- a caller that cannot tell those apart reports a kernel property it
 * never observed.  "used" and "flags" carry what was seen, for the log.
 *
 * Only SCM_RIGHTS is used, so this is the same on every platform that has any
 * of it at all.
 */

static nxt_int_t
nxt_port_ctrunc_test_probe(size_t controllen, size_t *used, int *flags)
{
    int             fd[2], received;
    char            buf, *data, *limit;
    size_t          i;
    ssize_t         n;
    nxt_int_t       ret;
    nxt_socket_t    pair[2];
    struct iovec    iov;
    struct msghdr   msg;
    struct cmsghdr  *cmsg;
    union {
        struct cmsghdr  align;
        char            buf[CMSG_SPACE(2 * sizeof(int))];
    } send_control;
    union {
        struct cmsghdr  align;
        char            buf[CMSG_SPACE(2 * sizeof(int))];
    } recv_control;

    *used = 0;
    *flags = 0;

    if (nxt_slow_path(controllen > sizeof(recv_control.buf))) {
        return NXT_ERROR;
    }

    if (nxt_slow_path(socketpair(AF_UNIX, SOCK_STREAM, 0, pair) != 0)) {
        return NXT_ERROR;
    }

    if (nxt_slow_path(pipe(fd) != 0)) {
        close(pair[0]);
        close(pair[1]);

        return NXT_ERROR;
    }

    buf = 'x';
    iov.iov_base = &buf;
    iov.iov_len = 1;

    nxt_memzero(&msg, sizeof(struct msghdr));
    nxt_memzero(&send_control, sizeof(send_control));

    msg.msg_iov = &iov;
    msg.msg_iovlen = 1;
    msg.msg_control = send_control.buf;
    msg.msg_controllen = sizeof(send_control.buf);

    cmsg = CMSG_FIRSTHDR(&msg);
    cmsg->cmsg_level = SOL_SOCKET;
    cmsg->cmsg_type = SCM_RIGHTS;
    cmsg->cmsg_len = CMSG_LEN(2 * sizeof(int));
    nxt_memcpy(CMSG_DATA(cmsg), fd, 2 * sizeof(int));

    ret = NXT_ERROR;

    if (nxt_fast_path(sendmsg(pair[0], &msg, 0) == 1)) {

        nxt_memzero(&msg, sizeof(struct msghdr));
        nxt_memzero(&recv_control, sizeof(recv_control));

        iov.iov_base = &buf;
        iov.iov_len = 1;
        msg.msg_iov = &iov;
        msg.msg_iovlen = 1;
        msg.msg_control = recv_control.buf;
        msg.msg_controllen = controllen;

        n = recvmsg(pair[1], &msg, 0);

        if (nxt_fast_path(n == 1)) {

            /*
             * Everything below walks what the kernel returned, and the reason
             * this probe exists is that the layer underneath may not be one.
             * Nothing here trusts a length it did not bound first: a
             * msg_controllen larger than the buffer that was offered, or a
             * cmsg_len reaching past it, would otherwise walk off the union
             * and close whatever integer it found there.
             */

            if (msg.msg_controllen > controllen) {
                msg.msg_controllen = controllen;
            }

            *used = msg.msg_controllen;
            *flags = msg.msg_flags;

            ret = (msg.msg_flags & MSG_CTRUNC) ? NXT_OK : NXT_DECLINED;

            limit = recv_control.buf + msg.msg_controllen;

            for (cmsg = CMSG_FIRSTHDR(&msg);
                 cmsg != NULL;
                 cmsg = NXT_CMSG_NXTHDR(&msg, cmsg))
            {
                if (cmsg->cmsg_level != SOL_SOCKET
                    || cmsg->cmsg_type != SCM_RIGHTS)
                {
                    continue;
                }

                /*
                 * Whatever did fit was installed and belongs to this process
                 * now; leaving it open would move the descriptor count the
                 * cases this gates are measuring.  Standard streams are never
                 * what was sent, so a 0, 1 or 2 here is a misread rather than
                 * a descriptor to close.
                 */

                data = (char *) CMSG_DATA(cmsg);

                for (i = 0; data + i + sizeof(int) <= limit
                            && CMSG_LEN(i + sizeof(int)) <= cmsg->cmsg_len;
                     i += sizeof(int))
                {
                    nxt_memcpy(&received, data + i, sizeof(int));

                    if (received > STDERR_FILENO) {
                        close(received);
                    }
                }
            }
        }
    }

    close(fd[0]);
    close(fd[1]);
    close(pair[0]);
    close(pair[1]);

    return ret;
}


/*
 * The regression itself: a control buffer that holds the credential but not
 * the SCM_RIGHTS.  Everything a handler inspects is intact and the message is
 * one descriptor short, which is exactly the shape the kernel delivers under
 * descriptor pressure.  Before the fix both accessors returned NXT_OK here.
 */
static nxt_int_t
nxt_port_ctrunc_test_truncated(nxt_thread_t *thr, nxt_socket_t *pair,
    size_t controllen, const char *name)
{
    ssize_t         n;
    nxt_int_t       ret;
    nxt_pid_t       pid;
    nxt_uint_t      before, after;
    nxt_fd_t        fd[2], fd2[2];
    nxt_recv_oob_t  oob;

    before = nxt_port_ctrunc_test_fd_count();

    if (nxt_port_ctrunc_test_exchange(thr, pair, controllen, &oob, &n)
        != NXT_OK)
    {
        return NXT_ERROR;
    }

    if (!oob.truncated) {
        nxt_log_alert(thr->log, "port ctrunc test: %s did not truncate "
                      "(controllen %uz, received %uz)",
                      name, controllen, oob.size);
        return NXT_ERROR;
    }

    fd[0] = -1;
    fd[1] = -1;

    /*
     * The two accessors are checked against the same received control block,
     * so both see the identical descriptor numbers; they are closed once, at
     * the end, rather than after each call.
     */
    ret = nxt_socket_msg_oob_get_fds(&oob, fd);

    if (ret != NXT_ERROR) {
        nxt_log_alert(thr->log, "port ctrunc test: %s: oob_get_fds accepted "
                      "a truncated control block (fd %d)", name, fd[0]);

        nxt_port_ctrunc_test_close_fds(fd);

        return NXT_ERROR;
    }

    fd2[0] = -1;
    fd2[1] = -1;
    pid = -1;

    ret = nxt_socket_msg_oob_get(&oob, fd2, &pid);

    if (ret != NXT_ERROR) {
        nxt_log_alert(thr->log, "port ctrunc test: %s: oob_get accepted a "
                      "truncated control block (fd %d, pid %PI)",
                      name, fd2[0], pid);

        nxt_port_ctrunc_test_close_fds(fd);

        return NXT_ERROR;
    }

    if (fd2[0] != fd[0] || fd2[1] != fd[1]) {
        nxt_log_alert(thr->log, "port ctrunc test: %s: the two accessors "
                      "reported different descriptors (%d %d vs %d %d)",
                      name, fd[0], fd[1], fd2[0], fd2[1]);

        nxt_port_ctrunc_test_close_fds(fd);

        return NXT_ERROR;
    }

    /*
     * Whatever the kernel did install has to come back in fd[] even though
     * the call failed, or nothing can close it.
     */
    nxt_port_ctrunc_test_close_fds(fd);

    after = nxt_port_ctrunc_test_fd_count();

    if (after != before) {
        nxt_log_alert(thr->log, "port ctrunc test: %s leaked %d descriptors",
                      name, (int) (after - before));
        return NXT_ERROR;
    }

    return NXT_OK;
}


/*
 * The control case: a buffer of the size every production receive path uses.
 * A message Unit can send never truncates against it, so the accessors accept
 * it and hand back both descriptors -- which is what makes the case above an
 * assertion about truncation rather than about the buffer being short.
 */
static nxt_int_t
nxt_port_ctrunc_test_intact(nxt_thread_t *thr, nxt_socket_t *pair)
{
    ssize_t         n;
    nxt_int_t       ret;
    nxt_pid_t       pid;
    nxt_uint_t      before, after;
    nxt_fd_t        fd[2];
    nxt_recv_oob_t  oob;

    before = nxt_port_ctrunc_test_fd_count();

    if (nxt_port_ctrunc_test_exchange(thr, pair, NXT_OOB_RECV_SIZE, &oob, &n)
        != NXT_OK)
    {
        return NXT_ERROR;
    }

    if (oob.truncated) {
        nxt_log_alert(thr->log, "port ctrunc test: a %uz byte control buffer "
                      "truncated a two descriptor message",
                      (size_t) NXT_OOB_RECV_SIZE);
        return NXT_ERROR;
    }

    fd[0] = -1;
    fd[1] = -1;
    pid = -1;

    ret = nxt_socket_msg_oob_get(&oob, fd, &pid);

    if (ret != NXT_OK || fd[0] == -1 || fd[1] == -1) {
        nxt_log_alert(thr->log, "port ctrunc test: intact message refused "
                      "(ret %i, fd %d %d)", ret, fd[0], fd[1]);

        nxt_port_ctrunc_test_close_fds(fd);

        return NXT_ERROR;
    }

#if (NXT_CRED_USECMSG)
    if (pid != getpid()) {
        nxt_log_alert(thr->log, "port ctrunc test: intact message carried "
                      "pid %PI, expected %PI", pid, (nxt_pid_t) getpid());

        nxt_port_ctrunc_test_close_fds(fd);

        return NXT_ERROR;
    }
#endif

    nxt_port_ctrunc_test_close_fds(fd);

    after = nxt_port_ctrunc_test_fd_count();

    if (after != before) {
        nxt_log_alert(thr->log, "port ctrunc test: intact case leaked %d "
                      "descriptors", (int) (after - before));
        return NXT_ERROR;
    }

    return NXT_OK;
}


/*
 * The accessor contract on its own, with no kernel behaviour in it: take a
 * control block the kernel delivered whole, mark it truncated, and require
 * the same refusal.  This is what holds everywhere -- the cases above depend
 * on how a particular kernel divides a short control buffer, and xnu does not
 * divide it the same way -- and it is also the exact shape the accessors see
 * in production, since a real truncation can deliver every descriptor it was
 * asked for and still raise MSG_CTRUNC.
 */
static nxt_int_t
nxt_port_ctrunc_test_marked(nxt_thread_t *thr, nxt_socket_t *pair)
{
    ssize_t         n;
    nxt_int_t       ret;
    nxt_pid_t       pid;
    nxt_uint_t      before, after;
    nxt_fd_t        fd[2];
    nxt_recv_oob_t  oob;

    before = nxt_port_ctrunc_test_fd_count();

    if (nxt_port_ctrunc_test_exchange(thr, pair, NXT_OOB_RECV_SIZE, &oob, &n)
        != NXT_OK)
    {
        return NXT_ERROR;
    }

    if (oob.truncated) {
        nxt_log_alert(thr->log, "port ctrunc test: a full size control "
                      "buffer truncated a two descriptor message");
        return NXT_ERROR;
    }

    oob.truncated = 1;

    fd[0] = -1;
    fd[1] = -1;
    pid = -1;

    ret = nxt_socket_msg_oob_get(&oob, fd, &pid);

    if (ret != NXT_ERROR) {
        nxt_log_alert(thr->log, "port ctrunc test: oob_get accepted a block "
                      "marked truncated (fd %d %d)", fd[0], fd[1]);

        nxt_port_ctrunc_test_close_fds(fd);

        return NXT_ERROR;
    }

    /*
     * Every descriptor the block carries still has to be reported, or the
     * caller that is about to drop the message cannot close them.
     */
    if (fd[0] == -1 || fd[1] == -1) {
        nxt_log_alert(thr->log, "port ctrunc test: a block marked truncated "
                      "withheld its descriptors (fd %d %d)", fd[0], fd[1]);

        nxt_port_ctrunc_test_close_fds(fd);

        return NXT_ERROR;
    }

    nxt_port_ctrunc_test_close_fds(fd);

    after = nxt_port_ctrunc_test_fd_count();

    if (after != before) {
        nxt_log_alert(thr->log, "port ctrunc test: marked case leaked %d "
                      "descriptors", (int) (after - before));
        return NXT_ERROR;
    }

    return NXT_OK;
}


/*
 * Linux only, deliberately narrower than NXT_CRED_USECMSG.  This fixture
 * manufactures a message the receiver must refuse by relying on the
 * credential being *enforced but not attached*: nxt_socket_msg_oob_get()
 * fails a control block that carries no credential, and with SO_PASSCRED off
 * this socketpair the kernel adds none.  Where the credential travels as
 * SCM_CREDS instead (FreeBSD), nxt_socket_msg_oob_init() attaches one itself,
 * so the same call produces a perfectly valid message and the refusal this
 * fixture is built on never happens.  The truncation cases above cover those
 * platforms; this one needs Linux semantics to construct its input at all.
 */

#if (NXT_HAVE_UCRED)

static nxt_uint_t  nxt_port_ctrunc_test_delivered;
static nxt_uint_t  nxt_port_ctrunc_test_enables;


static void
nxt_port_ctrunc_test_quit_handler(nxt_task_t *task, nxt_port_recv_msg_t *msg)
{
    nxt_port_ctrunc_test_delivered++;
}


static const nxt_port_handlers_t  nxt_port_ctrunc_test_handlers = {
    .quit = nxt_port_ctrunc_test_quit_handler,
};


static void
nxt_port_ctrunc_test_enable_read_stub(nxt_event_engine_t *engine,
    nxt_fd_event_t *ev)
{
    /*
     * The fixture engine polls nothing.  Count the calls, and leave the
     * event active as a real engine does.  A drain that ends with EAGAIN
     * must not re-arm an active read event: on epoll that costs an
     * epoll_ctl() call per drain.
     */

    nxt_port_ctrunc_test_enables++;

    ev->read = NXT_EVENT_ACTIVE;
}


/*
 * Send one message over "fd" with a control block the receiver will refuse.
 * "with_fd" attaches a descriptor, so that the refusal happens after the
 * descriptor has been delivered -- the shape a truncation has.
 */
static nxt_int_t
nxt_port_ctrunc_test_send_bad(nxt_thread_t *thr, nxt_socket_t fd,
    nxt_port_msg_t *port_msg)
{
    int             fds[2];
    ssize_t         n;
    nxt_send_oob_t  oob;
    struct iovec    iov[1];

    fds[0] = open("/dev/null", O_RDONLY);
    fds[1] = -1;

    if (fds[0] == -1) {
        nxt_log_alert(thr->log, "port ctrunc test failed to open /dev/null");
        return NXT_ERROR;
    }

    nxt_socket_msg_oob_init(&oob, fds);

    iov[0].iov_base = port_msg;
    iov[0].iov_len = sizeof(nxt_port_msg_t);

    n = nxt_sendmsg(fd, iov, 1, &oob, 0);

    (void) close(fds[0]);

    if (n != (ssize_t) sizeof(nxt_port_msg_t)) {
        nxt_log_alert(thr->log, "port ctrunc test sendmsg failed %E",
                      nxt_errno);
        return NXT_ERROR;
    }

    return NXT_OK;
}


/*
 * The control message: no control data at all, which nxt_socket_msg_oob_get()
 * accepts on any platform, so the handler dispatches it.
 */
static nxt_int_t
nxt_port_ctrunc_test_send_good(nxt_thread_t *thr, nxt_socket_t fd,
    nxt_port_msg_t *port_msg)
{
    ssize_t       n;
    struct iovec  iov[1];

    iov[0].iov_base = port_msg;
    iov[0].iov_len = sizeof(nxt_port_msg_t);

    n = nxt_sendmsg(fd, iov, 1, NULL, 0);

    if (n != (ssize_t) sizeof(nxt_port_msg_t)) {
        nxt_log_alert(thr->log, "port ctrunc test sendmsg failed %E",
                      nxt_errno);
        return NXT_ERROR;
    }

    return NXT_OK;
}


/*
 * Announce a socket message on the queue the way nxt_port_socket_send() does.
 * Without the READ_SOCKET marker the handler has port->from_socket == 0 and
 * suspends the socket message instead of processing it, which is a different
 * path from the one under test.
 */
static nxt_int_t
nxt_port_ctrunc_test_notify(nxt_thread_t *thr, nxt_port_queue_t *queue)
{
    int     notify;
    uint8_t qmsg;

    qmsg = _NXT_PORT_MSG_READ_SOCKET;

    if (nxt_port_queue_send(queue, &qmsg, 1, &notify) != NXT_OK) {
        nxt_log_alert(thr->log, "port ctrunc test failed to queue a "
                      "read_socket marker");
        return NXT_ERROR;
    }

    return NXT_OK;
}


/*
 * Put a whole message on the queue, the way nxt_port_socket_write2() does for
 * an enqueueable one, and report what it decided about the wakeup.  "notify"
 * is the crux of the stranding case: nxt_port_queue_send() clears it when
 * nitems is already non-zero, on the understanding that a reader is awake and
 * will come back round for this message.
 */
static nxt_int_t
nxt_port_ctrunc_test_enqueue(nxt_thread_t *thr, nxt_port_queue_t *queue,
    nxt_port_msg_t *port_msg, int *notify)
{
    if (nxt_port_queue_send(queue, port_msg, sizeof(nxt_port_msg_t), notify)
        != NXT_OK)
    {
        nxt_log_alert(thr->log, "port ctrunc test failed to enqueue a "
                      "queue message");
        return NXT_ERROR;
    }

    return NXT_OK;
}


/*
 * The queue-backed read path drops a refused message rather than failing the
 * port, and has to give back everything the iteration took before it does.
 *
 * queue->nitems is the one that bites: it is incremented on entry and read by
 * nxt_port_queue_send() in every *other* process holding this port, which
 * skips the socket notification while it is non-zero because a reader is
 * supposed to be awake.  A bare return therefore left the counter raised
 * forever, and the port was never woken for a queue-only message again --
 * one refused datagram costing the port every message after it.  The buffer
 * and the READ_SOCKET marker leaked on the same path.
 *
 * The refusal is driven by a control block the accessor rejects for a reason
 * that needs no kernel cooperation: SO_PASSCRED is left off this socketpair,
 * so the SCM_CREDENTIALS that nxt_socket_msg_oob_get() insists on never
 * arrives, and the message is refused after its descriptor was delivered --
 * the same shape, and the same cleanup path, as a truncation.  Driving an
 * actual MSG_CTRUNC here would mean exhausting the test process's descriptor
 * table, which is neither deterministic nor confined to this test.
 */
static nxt_int_t
nxt_port_ctrunc_test_queue(nxt_thread_t *thr)
{
    nxt_mp_t                  *mp;
    int                        notify;
    nxt_int_t                  ret;
    nxt_uint_t                 i;
    nxt_port_t                *port;
    nxt_task_t                *task;
    nxt_runtime_t             *rt, *saved_rt;
    nxt_port_msg_t             port_msg;
    nxt_port_queue_t          *queue;
    nxt_event_engine_t        *engine, *saved_engine;
    nxt_uint_t                 enables;
    nxt_nncq_atomic_t          nitems;

    task = thr->task;
    task->thread = thr;

    port = NULL;
    queue = MAP_FAILED;
    ret = NXT_ERROR;

    mp = nxt_mp_create(1024, 128, 256, 32);
    if (nxt_slow_path(mp == NULL)) {
        return NXT_ERROR;
    }

    rt = nxt_mp_zalloc(mp, sizeof(nxt_runtime_t));
    engine = nxt_mp_zalloc(mp, sizeof(nxt_event_engine_t));

    if (nxt_slow_path(rt == NULL || engine == NULL)) {
        nxt_mp_destroy(mp);
        return NXT_ERROR;
    }

    rt->mem_pool = mp;

    if (nxt_slow_path(nxt_thread_mutex_create(&rt->processes_mutex) != NXT_OK))
    {
        nxt_mp_destroy(mp);
        return NXT_ERROR;
    }

    saved_rt = thr->runtime;
    saved_engine = thr->engine;

    thr->runtime = rt;
    thr->engine = engine;

    engine->event.enable_read = nxt_port_ctrunc_test_enable_read_stub;

    port = nxt_port_new(task, 0, nxt_pid, NXT_PROCESS_APP);
    if (nxt_slow_path(port == NULL)) {
        goto done;
    }

    /*
     * Plain socketpair(), not nxt_socketpair_create(): the missing
     * SO_PASSCRED is what makes the receiver refuse the message.  The
     * non-blocking mode that nxt_socketpair_create() also sets is not
     * optional, though -- the read loop ends by receiving EAGAIN, so a
     * blocking descriptor parks the handler in recvmsg() for good.
     */
    if (nxt_slow_path(socketpair(AF_UNIX, SOCK_DGRAM, 0, port->pair) != 0)) {
        nxt_log_alert(thr->log, "port ctrunc test: socketpair failed %E",
                      nxt_errno);
        goto done;
    }

    if (nxt_slow_path(nxt_socket_nonblocking(task, port->pair[0]) != NXT_OK
                      || nxt_socket_nonblocking(task, port->pair[1]) != NXT_OK))
    {
        goto done;
    }

    port->max_size = 1024;

    /*
     * nxt_socketpair_recv() logs through ev->task; the event facility would
     * have set it when the port was created against a real engine.
     */
    port->socket.task = task;

    queue = mmap(NULL, sizeof(nxt_port_queue_t), PROT_READ | PROT_WRITE,
                 MAP_SHARED | MAP_ANON, -1, 0);

    if (nxt_slow_path(queue == MAP_FAILED)) {
        nxt_log_alert(thr->log, "port ctrunc test failed to map a queue");
        goto done;
    }

    nxt_port_queue_init(queue);

    port->queue = queue;

    nxt_port_enable(task, port, &nxt_port_ctrunc_test_handlers);
    nxt_port_read_enable(task, port);

    if (nxt_slow_path(port->socket.read_handler == NULL)) {
        nxt_log_alert(thr->log, "port ctrunc test: no queue read handler");
        goto done;
    }

    nitems = nxt_atomic_load(&queue->nitems);

    nxt_memzero(&port_msg, sizeof(nxt_port_msg_t));
    port_msg.type = _NXT_PORT_MSG_QUIT;
    port_msg.last = 1;

    if (nxt_slow_path(nxt_port_ctrunc_test_send_bad(thr, port->pair[1],
                                                    &port_msg) != NXT_OK))
    {
        goto done;
    }

    if (nxt_slow_path(nxt_port_ctrunc_test_notify(thr, queue) != NXT_OK)) {
        goto done;
    }

    /* What the event facility would have set. */
    port->socket.read_ready = 1;

    nxt_port_ctrunc_test_delivered = 0;

    enables = nxt_port_ctrunc_test_enables;

    port->socket.read_handler(task, &port->socket, NULL);

    if (nxt_port_ctrunc_test_enables != enables) {
        nxt_log_alert(thr->log, "port ctrunc test: drain 1 re-armed "
                      "an active read event");
        goto done;
    }

    if (nxt_port_ctrunc_test_delivered != 0) {
        nxt_log_alert(thr->log, "port ctrunc test: a message with an "
                      "unusable control block was delivered");
        goto done;
    }

    if (nxt_atomic_load(&queue->nitems) != nitems) {
        nxt_log_alert(thr->log, "port ctrunc test: a refused message left "
                      "queue->nitems at %uD, was %uD; the port would never "
                      "be notified again",
                      (uint32_t) nxt_atomic_load(&queue->nitems),
                      (uint32_t) nitems);
        goto done;
    }

    if (port->from_socket != 0) {
        nxt_log_alert(thr->log, "port ctrunc test: a refused message left "
                      "from_socket at %d", (int) port->from_socket);
        goto done;
    }

    /*
     * A refused wake-up has no marker.  Counted as a message, it took the
     * marker of the next one.
     */
    port_msg.type = _NXT_PORT_MSG_READ_QUEUE;

    if (nxt_slow_path(nxt_port_ctrunc_test_send_bad(thr, port->pair[1],
                                                    &port_msg) != NXT_OK))
    {
        goto done;
    }

    port_msg.type = _NXT_PORT_MSG_QUIT;

    port->socket.read_ready = 1;
    port->socket.read_handler(task, &port->socket, NULL);

    if (port->from_socket != 0) {
        nxt_log_alert(thr->log, "port ctrunc test: a refused wake-up set "
                      "from_socket to %d", (int) port->from_socket);
        goto done;
    }

    /*
     * The point of the counter: the very next message still has to arrive.
     */
    if (nxt_slow_path(nxt_port_ctrunc_test_send_good(thr, port->pair[1],
                                                     &port_msg) != NXT_OK))
    {
        goto done;
    }

    if (nxt_slow_path(nxt_port_ctrunc_test_notify(thr, queue) != NXT_OK)) {
        goto done;
    }

    port->socket.read_ready = 1;

    enables = nxt_port_ctrunc_test_enables;

    port->socket.read_handler(task, &port->socket, NULL);

    if (nxt_port_ctrunc_test_enables != enables) {
        nxt_log_alert(thr->log, "port ctrunc test: drain 2 re-armed "
                      "an active read event");
        goto done;
    }

    if (nxt_port_ctrunc_test_delivered != 1) {
        nxt_log_alert(thr->log, "port ctrunc test: the message after a "
                      "refused one was not delivered");
        goto done;
    }

    /*
     * The case the counter alone does not cover: a message queued inside the
     * window, after the READ_SOCKET marker but before this handler gets to
     * the datagram it announces.
     *
     * Its sender sees nitems already raised and so asks for no wakeup -- the
     * assertion below -- because a reader is supposed to be awake and about to
     * drain the queue.  That reader is this invocation.  If the refusal path
     * returns instead of carrying on round the loop, nothing is left to
     * collect the message and nothing will be scheduled to: it is stranded
     * with the counter correct and the port quiet.  Restoring nitems is
     * necessary and not sufficient.
     */

    nxt_port_ctrunc_test_delivered = 0;

    if (nxt_slow_path(nxt_port_ctrunc_test_send_bad(thr, port->pair[1],
                                                    &port_msg) != NXT_OK))
    {
        goto done;
    }

    if (nxt_slow_path(nxt_port_ctrunc_test_notify(thr, queue) != NXT_OK)) {
        goto done;
    }

    if (nxt_slow_path(nxt_port_ctrunc_test_enqueue(thr, queue, &port_msg,
                                                   &notify) != NXT_OK))
    {
        goto done;
    }

    if (notify != 0) {
        nxt_log_alert(thr->log, "port ctrunc test: the queued message asked "
                      "for a wakeup, so it is not the stranding case");
        goto done;
    }

    port->socket.read_ready = 1;

    enables = nxt_port_ctrunc_test_enables;

    port->socket.read_handler(task, &port->socket, NULL);

    if (nxt_port_ctrunc_test_enables != enables) {
        nxt_log_alert(thr->log, "port ctrunc test: drain 3 re-armed "
                      "an active read event");
        goto done;
    }

    if (nxt_port_ctrunc_test_delivered != 1) {
        nxt_log_alert(thr->log, "port ctrunc test: a message queued behind a "
                      "refused one was stranded");
        goto done;
    }

    if (nxt_atomic_load(&queue->nitems) != nitems) {
        nxt_log_alert(thr->log, "port ctrunc test: draining past a refused "
                      "message left queue->nitems at %uD, was %uD",
                      (uint32_t) nxt_atomic_load(&queue->nitems),
                      (uint32_t) nitems);
        goto done;
    }

    /*
     * Two messages with no marker, then two with one.  The second message
     * read ahead was dropped, and after it every second message of the port.
     * Now all are delivered but the last, which waits for a marker.
     */
    nxt_port_ctrunc_test_delivered = 0;

    for (i = 0; i < 4; i++) {
        if (nxt_slow_path(nxt_port_ctrunc_test_send_good(thr, port->pair[1],
                                                         &port_msg) != NXT_OK))
        {
            goto done;
        }

        if (i >= 2
            && nxt_slow_path(nxt_port_ctrunc_test_notify(thr, queue) != NXT_OK))
        {
            goto done;
        }

        port->socket.read_ready = 1;
        port->socket.read_handler(task, &port->socket, NULL);
    }

    if (nxt_port_ctrunc_test_delivered != 3) {
        nxt_log_alert(thr->log, "port ctrunc test: %ui of 3 messages "
                      "delivered after two with no marker",
                      nxt_port_ctrunc_test_delivered);
        goto done;
    }

    ret = NXT_OK;

done:

    /*
     * The port carries its own memory pool and a use count, and its pool
     * cleanup asserts that both descriptors are already gone -- so it has to
     * be taken down through nxt_port_close(), not with close() on the pair,
     * and then released by dropping the reference nxt_port_new() took.  The
     * queue is detached first: it is this fixture's mapping, unmapped below,
     * and nxt_port_close() would otherwise release it as its own.
     */
    if (port != NULL) {
        port->queue = NULL;

        nxt_port_close(task, port);
        nxt_port_use(task, port, -1);
    }

    if (queue != MAP_FAILED) {
        (void) munmap(queue, sizeof(nxt_port_queue_t));
    }

    thr->runtime = saved_rt;
    thr->engine = saved_engine;

    nxt_thread_mutex_destroy(&rt->processes_mutex);
    nxt_mp_destroy(mp);

    return ret;
}


/*
 * The main port of a process answers a request with truncated control data with
 * an error.  The port of a router thread must not: the answer needs rt->ports,
 * which only the main thread may read.
 *
 * A worker that has lost a segment of shared memory gets a graceful QUIT, on
 * any port of the router: the main thread sends it.
 */

static nxt_int_t
nxt_port_ctrunc_test_answer(nxt_thread_t *thr, nxt_port_id_t id,
    uint8_t type, uint8_t answer)
{
    char                *control;
    size_t              size;
    ssize_t             n;
    nxt_mp_t            *mp;
    nxt_int_t           ret;
    nxt_port_t          *port, *reply;
    nxt_task_t          *task;
    struct iovec        iov;
    struct msghdr       mh;
    nxt_runtime_t       *rt, *saved_rt;
    nxt_port_msg_t      port_msg;
    nxt_process_t       *process;
    struct cmsghdr      *cmsg;
    nxt_event_engine_t  *engine, *saved_engine;

    struct {
        nxt_port_msg_t  msg;
        uint8_t         mode;
    } nxt_packed got;

    static const int    fds[3] = { 0, 0, 0 };

    task = thr->task;
    reply = NULL;
    ret = NXT_ERROR;

    mp = nxt_mp_create(1024, 128, 256, 32);
    if (nxt_slow_path(mp == NULL)) {
        return NXT_ERROR;
    }

    size = CMSG_SPACE(sizeof(fds));

    rt = nxt_mp_zalloc(mp, sizeof(nxt_runtime_t));
    engine = nxt_mp_zalloc(mp, sizeof(nxt_event_engine_t));
    control = nxt_mp_zalloc(mp, size);
    process = nxt_mp_zalloc(mp, sizeof(nxt_process_t));

    if (nxt_slow_path(rt == NULL || engine == NULL || control == NULL
                      || process == NULL))
    {
        nxt_mp_destroy(mp);
        return NXT_ERROR;
    }

    saved_rt = thr->runtime;
    saved_engine = thr->engine;

    thr->runtime = rt;
    thr->engine = engine;

    engine->event.enable_read = nxt_port_ctrunc_test_enable_read_stub;
    engine->mem_pool = mp;

    nxt_work_queue_cache_create(&engine->work_queue_cache, 0);
    engine->fast_work_queue.cache = &engine->work_queue_cache;

    port = nxt_port_new(task, id, nxt_pid, NXT_PROCESS_ROUTER);
    if (nxt_slow_path(port == NULL)) {
        goto done;
    }

    reply = nxt_port_new(task, id == 0, nxt_pid, NXT_PROCESS_APP);
    if (nxt_slow_path(reply == NULL)) {
        goto done;
    }

    if (nxt_slow_path(nxt_port_socket_init(task, port, 1024) != NXT_OK
                      || nxt_port_socket_init(task, reply, 1024) != NXT_OK
                      || nxt_port_hash_add(&rt->ports, reply) != NXT_OK))
    {
        goto done;
    }

    nxt_port_write_enable(task, reply);
    nxt_port_enable(task, port, &nxt_port_ctrunc_test_handlers);

    rt->port_by_type[NXT_PROCESS_ROUTER] = port;
    reply->process = process;

    nxt_memzero(&port_msg, sizeof(nxt_port_msg_t));
    port_msg.type = type;
    port_msg.pid = nxt_pid;
    port_msg.reply_port = reply->id;
    port_msg.stream = 1;
    port_msg.last = 1;

    iov.iov_base = &port_msg;
    iov.iov_len = sizeof(nxt_port_msg_t);

    nxt_memzero(&mh, sizeof(struct msghdr));
    mh.msg_iov = &iov;
    mh.msg_iovlen = 1;
    mh.msg_control = control;
    mh.msg_controllen = size;

    cmsg = CMSG_FIRSTHDR(&mh);
    cmsg->cmsg_level = SOL_SOCKET;
    cmsg->cmsg_type = SCM_RIGHTS;
    cmsg->cmsg_len = CMSG_LEN(sizeof(fds));
    nxt_memcpy(CMSG_DATA(cmsg), fds, sizeof(fds));

    if (nxt_slow_path(sendmsg(port->pair[1], &mh, 0)
                      != (ssize_t) sizeof(nxt_port_msg_t)))
    {
        nxt_log_alert(thr->log, "port ctrunc test sendmsg failed %E",
                      nxt_errno);
        goto done;
    }

    port->socket.read_ready = 1;
    port->socket.read_handler(task, &port->socket, NULL);

    n = recv(reply->pair[0], &got, sizeof(got), MSG_DONTWAIT);

    if ((n > 0) != (answer != _NXT_PORT_MSG_DATA)
        || (n > 0 && got.msg.type != answer)
        || (answer == _NXT_PORT_MSG_QUIT
            && (n != (ssize_t) sizeof(got)
                || got.mode != NXT_PORT_QUIT_GRACEFUL)))
    {
        nxt_log_alert(thr->log, "port ctrunc test: a cut message of type %d "
                      "to port %d: %z bytes of answer, expected type %d",
                      (int) type, (int) id, n, (int) answer);
        goto done;
    }

    ret = NXT_OK;

done:

    if (reply != NULL) {
        reply->process = NULL;

        (void) nxt_port_hash_remove(&rt->ports, reply);

        nxt_port_close(task, reply);
        nxt_port_use(task, reply, -1);
    }

    if (port != NULL) {
        nxt_port_close(task, port);
        nxt_port_use(task, port, -1);
    }

    nxt_work_queue_cache_destroy(&engine->work_queue_cache);

    thr->runtime = saved_rt;
    thr->engine = saved_engine;

    nxt_mp_destroy(mp);

    return ret;
}

#endif /* NXT_HAVE_UCRED */


/*
 * NXT_CMSG_NXTHDR() must return a last header that the kernel truncated.
 * When the kernel cuts SCM_RIGHTS to one descriptor, the control data ends
 * right after that descriptor.  The padding to the next alignment boundary
 * is not there.  CMSG_NXTHDR() of glibc before 2.37 (unpatched) requires
 * that padding.  Thus it skipped the header, and the descriptor leaked
 * (https://github.com/freeunitorg/freeunit/issues/766).
 *
 * The case builds the buffer by hand, so it needs no kernel truncation.
 * Thus it also runs where the kernel driven cases are skipped, for example
 * under qemu-user.  Without the fix, it fails only where the C library has
 * the old check: glibc before 2.37 (unpatched), for example on Ubuntu 22.04
 * and CentOS 6.  With a patched glibc, it passes without the fix too.  The
 * old check is also written out below.  It shows that the buffer is the one
 * that the old check rejects.
 *
 * "type" and "size" give the type and the data length of the first header.
 * The second header is the truncated SCM_RIGHTS.  On Linux, the kernel puts
 * the credential header before SCM_RIGHTS.
 */

static nxt_int_t
nxt_port_ctrunc_test_nxthdr(nxt_thread_t *thr, int type, size_t size)
{
    size_t          off;
    u_char          *end;
    struct msghdr   msg;
    struct cmsghdr  *first, *second, *next;

    union {
        struct cmsghdr  cm;
        u_char          buf[NXT_CTRUNC_TEST_CRED_SPACE
                            + CMSG_SPACE(sizeof(int)) * 2];
    } ctl;

    off = CMSG_SPACE(size);

    if (off + CMSG_SPACE(sizeof(int)) > sizeof(ctl.buf)) {
        nxt_log_alert(thr->log, "port ctrunc test: the first header of "
                      "type %d does not fit the buffer", type);
        return NXT_ERROR;
    }

    nxt_memzero(&ctl, sizeof(ctl));
    nxt_memzero(&msg, sizeof(struct msghdr));

    msg.msg_control = ctl.buf;

    first = (struct cmsghdr *) ctl.buf;
    first->cmsg_level = SOL_SOCKET;
    first->cmsg_type = type;
    first->cmsg_len = CMSG_LEN(size);

    second = (struct cmsghdr *) (ctl.buf + off);
    second->cmsg_level = SOL_SOCKET;
    second->cmsg_type = SCM_RIGHTS;
    second->cmsg_len = CMSG_LEN(sizeof(int));

    /* The control data ends at the descriptor, before the padding. */
    msg.msg_controllen = off + CMSG_LEN(sizeof(int));
    end = ctl.buf + msg.msg_controllen;

    if ((size_t) CMSG_SPACE(sizeof(int)) != (size_t) CMSG_LEN(sizeof(int))) {
        /*
         * This is the check of the next header in __cmsg_nxthdr() of glibc
         * before 2.37 (unpatched).  The header and its padding must be in
         * the buffer.  CMSG_ALIGN() is not portable, so CMSG_SPACE() gives
         * the length with the padding.
         */

        if ((u_char *) (second + 1) <= end
            && (u_char *) second + CMSG_SPACE(sizeof(int)) <= end)
        {
            nxt_log_alert(thr->log, "port ctrunc test: the buffer is not "
                          "the shape that the old glibc check rejects");
            return NXT_ERROR;
        }
    }

    next = NXT_CMSG_NXTHDR(&msg, first);

    if (next != second) {
        nxt_log_alert(thr->log, "port ctrunc test: NXT_CMSG_NXTHDR() did "
                      "not return the truncated last header (first header "
                      "type %d)", type);
        return NXT_ERROR;
    }

    if (NXT_CMSG_NXTHDR(&msg, second) != NULL) {
        nxt_log_alert(thr->log, "port ctrunc test: NXT_CMSG_NXTHDR() "
                      "returned a header after the last one (first header "
                      "type %d)", type);
        return NXT_ERROR;
    }

#if (defined(__GLIBC__))
    /*
     * A cmsg_len shorter than a header is not walked.  Only the glibc walk
     * of NXT_CMSG_NXTHDR() checks it.  CMSG_NXTHDR() of other C libraries,
     * for example musl, does not.  The callers check it before the walk.
     */

    first->cmsg_len = sizeof(struct cmsghdr) - 1;

    next = NXT_CMSG_NXTHDR(&msg, first);

    first->cmsg_len = CMSG_LEN(size);

    if (next != NULL) {
        nxt_log_alert(thr->log, "port ctrunc test: NXT_CMSG_NXTHDR() walked "
                      "a header shorter than struct cmsghdr (first header "
                      "type %d)", type);
        return NXT_ERROR;
    }
#endif

    /* A cmsg_len longer than the buffer is not walked. */

    first->cmsg_len = msg.msg_controllen + 1;

    next = NXT_CMSG_NXTHDR(&msg, first);

    first->cmsg_len = CMSG_LEN(size);

    if (next != NULL) {
        nxt_log_alert(thr->log, "port ctrunc test: NXT_CMSG_NXTHDR() walked "
                      "a header longer than the buffer (first header type "
                      "%d)", type);
        return NXT_ERROR;
    }

    /* A next header that does not fit is not returned. */

    msg.msg_controllen = off + sizeof(struct cmsghdr) - 1;

    if (NXT_CMSG_NXTHDR(&msg, first) != NULL) {
        nxt_log_alert(thr->log, "port ctrunc test: NXT_CMSG_NXTHDR() "
                      "returned a partial header (first header type %d)",
                      type);
        return NXT_ERROR;
    }

    return NXT_OK;
}


nxt_int_t
nxt_port_ctrunc_test(nxt_thread_t *thr)
{
    nxt_int_t      ret;
    nxt_task_t     *task;
    nxt_bool_t     reported;
    nxt_socket_t   pair[2];

    reported = 1;

    nxt_thread_time_update(thr);
    nxt_log_error(NXT_LOG_NOTICE, thr->log, "port ctrunc test started");

    if (nxt_port_ctrunc_test_nxthdr(thr, SCM_RIGHTS, sizeof(int)) != NXT_OK) {
        return NXT_ERROR;
    }

#if (NXT_CRED_USECMSG)
    if (nxt_port_ctrunc_test_nxthdr(thr, NXT_CRED_CMSGTYPE,
                                    sizeof(nxt_socket_cred_t))
        != NXT_OK)
    {
        return NXT_ERROR;
    }
#endif

    task = thr->task;
    task->thread = thr;

    /*
     * nxt_socketpair_create() rather than socketpair(): SO_PASSCRED is what
     * puts a credential cmsg ahead of the SCM_RIGHTS, and so what lets a
     * buffer sized for the credential alone reproduce the production shape --
     * a fully authenticated message with its descriptor missing.
     */
    if (nxt_socketpair_create(task, pair) != NXT_OK) {
        nxt_log_alert(thr->log, "port ctrunc test: socketpair failed");
        return NXT_ERROR;
    }

    ret = nxt_port_ctrunc_test_intact(thr, pair);

    if (ret == NXT_OK) {
        ret = nxt_port_ctrunc_test_marked(thr, pair);
    }

    /*
     * The two cases below assert how the kernel itself divides a control
     * buffer that is too small.  They are two different decisions: with no
     * room for any descriptor it drops the whole SCM_RIGHTS cmsg, and with
     * room for one of two it installs what fits.  Both must raise MSG_CTRUNC
     * for the cases to mean anything, and not every layer does -- xnu
     * externalizes the rights before it measures, and qemu-user's cmsg
     * translation reproduces neither kernel.  Nothing in the code under test
     * acts on a truncation that was not reported, so where the flag does not
     * come back there is nothing to prove and asserting it anyway fails for
     * the environment rather than for the code.
     *
     * Probe both shapes rather than one: a layer that mistranslates the
     * budget for the second decision need not mistranslate the first, and a
     * predicate narrower than what it gates would let a case through to fail
     * for the environment again.
     */
    if (ret == NXT_OK) {
        nxt_int_t  drop, partial;
        size_t     drop_used, partial_used;
        int        drop_flags, partial_flags;

        drop = nxt_port_ctrunc_test_probe(CMSG_LEN(0), &drop_used,
                                          &drop_flags);
        partial = nxt_port_ctrunc_test_probe(CMSG_LEN(0) + sizeof(int),
                                             &partial_used, &partial_flags);

        if (drop == NXT_ERROR || partial == NXT_ERROR) {
            nxt_log_alert(thr->log, "port ctrunc test: the MSG_CTRUNC probe "
                          "could not run, so the kernel driven cases cannot "
                          "be decided either way");
            ret = NXT_ERROR;
            goto done;
        }

        if (drop != NXT_OK || partial != NXT_OK) {
            nxt_log_error(NXT_LOG_NOTICE, thr->log, "port ctrunc test: "
                          "kernel driven truncation cases skipped -- this "
                          "kernel does not report MSG_CTRUNC (no room: used "
                          "%uz flags 0x%04Xd; one of two: used %uz flags "
                          "0x%04Xd)", drop_used, (unsigned) drop_flags,
                          partial_used, (unsigned) partial_flags);
            reported = 0;
            goto done;
        }
    }

#if (NXT_MACOSX)
    /*
     * On xnu the "credential kept, SCM_RIGHTS dropped" case finds 2 more
     * descriptors open after the truncated receive.  The leak checks below
     * would fail for the kernel, not for the code under test.
     */
    if (ret == NXT_OK) {
        nxt_log_error(NXT_LOG_NOTICE, thr->log, "port ctrunc test: "
                      "kernel driven truncation cases skipped on macOS");
        goto done;
    }
#endif

    if (ret == NXT_OK) {
        ret = nxt_port_ctrunc_test_truncated(thr, pair,
                                  NXT_CTRUNC_TEST_CRED_SPACE + CMSG_LEN(0),
                                  "credential kept, SCM_RIGHTS dropped");
    }

    if (ret == NXT_OK) {
        /*
         * The other side of the same kernel decision: room for one descriptor
         * where two were sent.  scm_detach_fds() installs what fits and still
         * raises MSG_CTRUNC, so the accessors have to report the partial
         * descriptor and refuse the message, or it leaks.
         *
         * The length is CMSG_LEN(0) + sizeof(int), not CMSG_SPACE(sizeof(int)):
         * cmsg padding rounds a one-descriptor payload up to the same space
         * two occupy, so a CMSG_SPACE-derived budget delivers both and does
         * not truncate at all.
         */
        ret = nxt_port_ctrunc_test_truncated(thr, pair,
                                  NXT_CTRUNC_TEST_CRED_SPACE
                                  + CMSG_LEN(0) + sizeof(int),
                                  "one of two descriptors delivered");
    }

done:

    nxt_socket_close(task, pair[0]);
    nxt_socket_close(task, pair[1]);

    (void) reported;

#if (NXT_HAVE_UCRED)

    if (ret == NXT_OK) {
        ret = nxt_port_ctrunc_test_queue(thr);
    }

    /* The cases below need the kernel to report the truncation. */

    if (ret == NXT_OK && reported) {
        ret = nxt_port_ctrunc_test_answer(thr, 0, _NXT_PORT_MSG_DATA,
                                          _NXT_PORT_MSG_RPC_ERROR);
    }

    if (ret == NXT_OK && reported) {
        /* DATA as the answer stands for no answer. */
        ret = nxt_port_ctrunc_test_answer(thr, 1, _NXT_PORT_MSG_DATA,
                                          _NXT_PORT_MSG_DATA);
    }

    if (ret == NXT_OK && reported) {
        ret = nxt_port_ctrunc_test_answer(thr, 1, _NXT_PORT_MSG_MMAP,
                                          _NXT_PORT_MSG_QUIT);
    }

#else

    nxt_log_error(NXT_LOG_NOTICE, thr->log, "port ctrunc test: queue read "
                  "path case skipped without SCM_CREDENTIALS");

#endif

    if (ret != NXT_OK) {
        return NXT_ERROR;
    }

    nxt_log_error(NXT_LOG_NOTICE, thr->log, "port ctrunc test passed");

    return NXT_OK;
}
