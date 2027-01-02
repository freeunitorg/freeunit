
/*
 * Copyright (C) F5, Inc.
 */

/*
 * Regression test for descriptor ownership on the callbacks.port_recv()
 * path of libunit (src/nxt_unit.c).
 *
 * The callback's oob_size argument is in/out: libunit passes the capacity
 * of its control buffer in and reads the length of the control data
 * actually received back out.  A callback that reports "no message"
 * without assigning it (go/port.go used to do exactly that on io.EOF and
 * on an unknown port) leaves the capacity behind, and libunit would then
 * parse the control data of the *previous* message -- still present in the
 * recycled read buffer -- as a fresh SCM_RIGHTS and close its descriptors
 * a second time.  Observed in CI as
 *
 *   close(N) failed at nxt_unit_port_release: Bad file descriptor;
 *   fd previously closed at nxt_unit_process_msg
 *
 * with the more dangerous variant silent: once the number has been reused,
 * the replay closes a live, unrelated descriptor and nothing is logged.
 *
 * Only the public libunit API is used.  A second context is allocated so
 * that nxt_unit_send_port() hands the test, through its own
 * callbacks.port_send(), the descriptors of that context's read port and
 * of its port queue.  Owning the queue lets the test play the router:
 * enqueue the READ_SOCKET notification, then answer the resulting socket
 * read from callbacks.port_recv().
 */

#include "nxt_main.h"
#include "nxt_socket_msg.h"
#include "nxt_port.h"
#include "nxt_port_memory_int.h"
#include "nxt_port_queue.h"
#include "nxt_app_queue.h"
#include "nxt_unit.h"

#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/wait.h>

#if (NXT_HAVE_MEMFD_CREATE && NXT_HAVE_LINUX_MEMFD_H)
#include <linux/memfd.h>
#endif


static int   nxt_port_recv_test_failures;
static int   nxt_port_recv_test_step;
static int   nxt_port_recv_test_block;
static int   nxt_port_recv_test_quit_done;
static int   nxt_port_recv_test_quit_calls;
static int   nxt_port_recv_test_shared_queue_fd = -1;
static int   nxt_port_recv_test_sock_fd = -1;
static int   nxt_port_recv_test_queue_fd = -1;
static int   nxt_port_recv_test_ctx_queue_fd = -1;
static int   nxt_port_recv_test_ctx_out_fd = -1;
static int   nxt_port_recv_test_shm_acks;
static int   nxt_port_recv_test_read_out_fd = -1;
static void  *nxt_port_recv_test_ctx_queue;

static struct {
    nxt_port_msg_t           msg;
    nxt_port_msg_new_port_t  new_port;
} nxt_packed nxt_port_recv_test_msg;


static void
nxt_port_recv_test_assert(int cond, const char *name)
{
    if (cond) {
        printf("port_recv test: %-42s passed\n", name);

    } else {
        printf("port_recv test: %-42s FAILED\n", name);

        nxt_port_recv_test_failures++;
    }
}


static void
nxt_port_recv_test_handler(nxt_unit_request_info_t *req)
{
}


/*
 * The quit callback of an embedder such as Node.js releases the context
 * at once.  That can free it when the libunit call returns.
 */
static void
nxt_port_recv_test_quit(nxt_unit_ctx_t *ctx)
{
    nxt_port_recv_test_quit_calls++;

    if (nxt_port_recv_test_quit_done) {
        nxt_unit_done(ctx);
    }
}


static void
nxt_port_recv_test_shm_ack(nxt_unit_ctx_t *ctx)
{
    nxt_port_recv_test_shm_acks++;
}


/*
 * Captures the read port socket and queue of the context being announced to
 * the router.  libunit closes the queue descriptor as soon as the
 * announcement is sent, so keep private duplicates.
 */
static ssize_t
nxt_port_recv_test_send(nxt_unit_ctx_t *ctx, nxt_unit_port_t *port,
    const void *buf, size_t buf_size, const void *oob, size_t oob_size)
{
    int             fds[2];
    size_t          size;
    struct msghdr   msg = { 0 };
    struct cmsghdr  *cmsg;

    if (oob_size == 0 || nxt_port_recv_test_ctx_queue_fd != -1) {
        return buf_size;
    }

    msg.msg_control = (void *) oob;
    msg.msg_controllen = oob_size;

    for (cmsg = CMSG_FIRSTHDR(&msg);
         cmsg != NULL;
         cmsg = NXT_CMSG_NXTHDR(&msg, cmsg))
    {
        size = cmsg->cmsg_len - CMSG_LEN(0);

        if (cmsg->cmsg_level == SOL_SOCKET
            && cmsg->cmsg_type == SCM_RIGHTS
            && size == 2 * sizeof(int))
        {
            memcpy(fds, CMSG_DATA(cmsg), sizeof(fds));

            nxt_port_recv_test_ctx_out_fd = dup(fds[0]);
            nxt_port_recv_test_ctx_queue_fd = dup(fds[1]);
        }
    }

    return buf_size;
}


/*
 * First call delivers a NEW_PORT message carrying two descriptors, leaving
 * their SCM_RIGHTS in libunit's read buffer.  Every later call reproduces
 * the shape of a callback that received nothing: return 0 and leave
 * *oob_size at the capacity libunit passed in.
 */
static ssize_t
nxt_port_recv_test_recv(nxt_unit_ctx_t *ctx, nxt_unit_port_t *port, void *buf,
    size_t buf_size, void *oob, size_t *oob_size)
{
    int             fds[2];
    struct cmsghdr  *cmsg;

    if (nxt_port_recv_test_block) {
        /* A real blocking read, as libunit does without this callback. */
        *oob_size = 0;

        return read(port->in_fd, buf, buf_size);
    }

    if (nxt_port_recv_test_step++ > 0) {
        return 0;
    }

    memset(&nxt_port_recv_test_msg, 0, sizeof(nxt_port_recv_test_msg));

    nxt_port_recv_test_msg.msg.stream = 1;
    nxt_port_recv_test_msg.msg.pid = getpid();
    nxt_port_recv_test_msg.msg.type = _NXT_PORT_MSG_NEW_PORT;
    nxt_port_recv_test_msg.msg.last = 1;

    nxt_port_recv_test_msg.new_port.id = 7;
    nxt_port_recv_test_msg.new_port.pid = getpid();
    nxt_port_recv_test_msg.new_port.max_size = 16 * 1024;
    nxt_port_recv_test_msg.new_port.max_share = 64 * 1024;
    nxt_port_recv_test_msg.new_port.type = NXT_PROCESS_APP;

    memcpy(buf, &nxt_port_recv_test_msg, sizeof(nxt_port_recv_test_msg));

    fds[0] = nxt_port_recv_test_sock_fd;
    fds[1] = nxt_port_recv_test_queue_fd;

    cmsg = oob;
    memset(cmsg, 0, sizeof(struct cmsghdr));

    cmsg->cmsg_len = CMSG_LEN(2 * sizeof(int));
    cmsg->cmsg_level = SOL_SOCKET;
    cmsg->cmsg_type = SCM_RIGHTS;

    memcpy(CMSG_DATA(cmsg), fds, sizeof(fds));

    *oob_size = CMSG_SPACE(2 * sizeof(int));

    return sizeof(nxt_port_recv_test_msg);
}


static int
nxt_port_recv_test_shm(size_t size)
{
    int   fd;
#if (NXT_HAVE_MEMFD_CREATE || NXT_HAVE_SHM_OPEN)
    char  name[64];

    snprintf(name, sizeof(name), NXT_SHM_PREFIX "unit.test.%d", (int) getpid());
#endif

    /*
     * Mirror nxt_unit_shm_open()'s backend ladder, including its syscall form
     * of memfd_create(): auto/shmem probes SYS_memfd_create, so a libc without
     * the wrapper still sets NXT_HAVE_MEMFD_CREATE and this file has to link.
     */

#if (NXT_HAVE_MEMFD_CREATE)

    fd = syscall(SYS_memfd_create, name, MFD_CLOEXEC);
    if (fd == -1) {
        perror("memfd_create");
        return -1;
    }

#elif (NXT_HAVE_SHM_OPEN_ANON)

    fd = shm_open(SHM_ANON, O_RDWR, 0600);
    if (fd == -1) {
        perror("shm_open(SHM_ANON)");
        return -1;
    }

#elif (NXT_HAVE_SHM_OPEN)

    shm_unlink(name);

    fd = shm_open(name, O_CREAT | O_EXCL | O_RDWR, 0600);
    if (fd == -1) {
        perror("shm_open");
        return -1;
    }

    shm_unlink(name);

#else

    (void) size;

    printf("port_recv test: no shared memory backend, skipped\n");
    return -1;

#endif

    if (ftruncate(fd, size) == -1) {
        perror("ftruncate");
        close(fd);
        return -1;
    }

    return fd;
}


static void
nxt_port_recv_test_notify(void)
{
    int      notify;
    uint8_t  type;

    type = _NXT_PORT_MSG_READ_SOCKET;

    (void) nxt_port_queue_send(nxt_port_recv_test_ctx_queue, &type, 1,
                               &notify);
}


#if (NXT_TESTS)
static void
nxt_port_recv_test_detached_single_fail(nxt_unit_ctx_t *ctx)
{
    int  rc;

    /*
     * Case A: FINISH send fails once, next retry in read loop succeeds,
     * detached flag clears to 0, and worker keeps serving.
     */
    nxt_unit_test_ctx_set_ready(ctx, 1);
    nxt_unit_test_send_detached_failures(0);
    nxt_unit_test_ctx_set_detached(ctx, 1);

    nxt_port_recv_test_assert(
        nxt_unit_test_ctx_detached(ctx) == 1
        && nxt_unit_test_ctx_detached_retries(ctx) == 0,
        "detached initial state is running");

    /* Inject single FINISH send failure. */
    nxt_unit_test_send_detached_failures(1);

    /* Simulate request handler return calling nxt_unit_ctx_detached_done. */
    nxt_unit_test_ctx_detached_done(ctx);

    nxt_port_recv_test_assert(
        nxt_unit_test_ctx_detached(ctx) == 1
        && nxt_unit_test_ctx_detached_retries(ctx) == 1,
        "failed finish send schedules retry");

    nxt_port_recv_test_assert(
        nxt_unit_test_ctx_online(ctx) == 1
        && nxt_unit_test_ctx_ready(ctx) == 1,
        "worker remains online and ready during retry");

    /* Simulate read loop retry. Subsequent send succeeds. */
    rc = nxt_unit_test_ctx_detached_retry(ctx);

    nxt_port_recv_test_assert(
        rc == NXT_UNIT_OK
        && nxt_unit_test_ctx_detached(ctx) == 0
        && nxt_unit_test_ctx_detached_retries(ctx) == 0
        && nxt_unit_test_ctx_online(ctx) == 1,
        "retry settles detached = 0 and keeps serving");

    /*
     * Case B: Graceful QUIT arrives while detached work is running.
     * Quit is held off because detached == 1, and only honoured once
     * the retry succeeds.
     */
    nxt_unit_test_ctx_set_ready(ctx, 1);
    nxt_unit_test_send_detached_failures(0);
    nxt_unit_test_ctx_set_detached(ctx, 1);

    /* Graceful quit arrives while worker is detached. */
    nxt_unit_test_ctx_quit_graceful(ctx);

    nxt_port_recv_test_assert(
        nxt_unit_test_ctx_ready(ctx) == 0
        && nxt_unit_test_ctx_online(ctx) == 1,
        "graceful quit deferred while detached is running");

    /* Inject single FINISH send failure on request handler return. */
    nxt_unit_test_send_detached_failures(1);
    nxt_unit_test_ctx_detached_done(ctx);

    nxt_port_recv_test_assert(
        nxt_unit_test_ctx_detached(ctx) == 1
        && nxt_unit_test_ctx_detached_retries(ctx) == 1
        && nxt_unit_test_ctx_online(ctx) == 1,
        "graceful quit remains deferred while finish retry is pending");

    /*
     * Retry succeeds: detached clears and the deferred graceful quit is
     * honoured.
     */
    rc = nxt_unit_test_ctx_detached_retry(ctx);

    nxt_port_recv_test_assert(
        rc == NXT_UNIT_OK
        && nxt_unit_test_ctx_detached(ctx) == 0
        && nxt_unit_test_ctx_detached_retries(ctx) == 0
        && nxt_unit_test_ctx_online(ctx) == 0,
        "retry settles detached = 0 and honours deferred graceful quit");
}


static void
nxt_port_recv_test_detached_retry_budget(nxt_unit_ctx_t *ctx)
{
    int  rc;

    /*
     * A request handler that returns while the FINISH edge is pending sends
     * it again, but must not reset the retry budget.  Otherwise a worker
     * that serves traffic never reaches the give-up.
     *
     * Three injected failures: the handler return, one read-loop retry, and
     * a second handler return that must leave the count at 2, not 1.  The
     * fourth attempt succeeds and clears both.
     */
    nxt_unit_test_ctx_set_ready(ctx, 1);
    nxt_unit_test_ctx_set_detached(ctx, 1);
    nxt_unit_test_ctx_set_detached_retries(ctx, 0);
    nxt_unit_test_send_detached_failures(3);

    nxt_unit_test_ctx_detached_done(ctx);

    nxt_port_recv_test_assert(
        nxt_unit_test_ctx_detached(ctx) == 1
        && nxt_unit_test_ctx_detached_retries(ctx) == 1,
        "failed finish send arms the retry budget");

    rc = nxt_unit_test_ctx_detached_retry(ctx);

    nxt_port_recv_test_assert(
        rc == NXT_UNIT_OK
        && nxt_unit_test_ctx_detached_retries(ctx) == 2,
        "read loop spends one retry");

    /* A request handler returns while the FINISH is still pending. */
    nxt_unit_test_ctx_detached_done(ctx);

    nxt_port_recv_test_assert(
        nxt_unit_test_ctx_detached(ctx) == 1
        && nxt_unit_test_ctx_detached_retries(ctx) == 2,
        "handler return does not reset the retry budget");

    rc = nxt_unit_test_ctx_detached_retry(ctx);

    nxt_port_recv_test_assert(
        rc == NXT_UNIT_OK
        && nxt_unit_test_ctx_detached(ctx) == 0
        && nxt_unit_test_ctx_detached_retries(ctx) == 0
        && nxt_unit_test_ctx_online(ctx) == 1,
        "the next successful retry clears the state");
}


static void
nxt_port_recv_test_child_wait(pid_t pid, const char *name)
{
    int  status;

    if (pid == -1) {
        perror("fork");
        nxt_port_recv_test_failures++;
        return;
    }

    if (waitpid(pid, &status, 0) == -1) {
        perror("waitpid");
        nxt_port_recv_test_failures++;
        return;
    }

    if (!WIFEXITED(status)) {
        printf("port_recv test: child killed by signal %d\n",
               WIFSIGNALED(status) ? WTERMSIG(status) : -1);

    } else if (WEXITSTATUS(status) != 0) {
        printf("port_recv test: child exit %d\n", WEXITSTATUS(status));
    }

    nxt_port_recv_test_assert(WIFEXITED(status) && WEXITSTATUS(status) == 0,
                              name);
}


static void
nxt_port_recv_test_detached_start_give_up(nxt_unit_ctx_t *ctx)
{
    pid_t  pid;

    /*
     * The START edge is retried inside the request handler, because the read
     * loop does not run until the handler returns.  In a child process: the
     * give-up quits the worker.
     */
    pid = fork();

    if (pid == 0) {
        nxt_unit_test_ctx_set_ready(ctx, 1);
        nxt_unit_test_ctx_set_detached(ctx, 0);

        /* Seven failures: the eighth and last attempt succeeds. */
        nxt_unit_test_send_detached_failures(7);
        nxt_unit_test_ctx_detached_start(ctx);

        if (nxt_unit_test_ctx_detached(ctx) != 1
            || nxt_unit_test_ctx_detached_unreported(ctx) != 0)
        {
            _exit(1);
        }

        nxt_unit_test_ctx_set_detached(ctx, 0);

        /* Eight failures: the worker is not marked detached. */
        nxt_unit_test_send_detached_failures(8);
        nxt_unit_test_ctx_detached_start(ctx);

        if (nxt_unit_test_ctx_detached(ctx) != 0
            || nxt_unit_test_ctx_detached_unreported(ctx) != 1
            || nxt_unit_test_ctx_online(ctx) != 1)
        {
            _exit(2);
        }

        /* The handler returns: the worker retires, without a FINISH. */
        nxt_unit_test_send_detached_failures(1);
        nxt_unit_test_ctx_detached_done(ctx);

        if (nxt_unit_test_ctx_online(ctx) != 0
            || nxt_unit_test_ctx_detached_unreported(ctx) != 0)
        {
            _exit(3);
        }

        _exit(0);
    }

    nxt_port_recv_test_child_wait(pid,
        "failed start send is retried in place, then retires the worker");
}


static void
nxt_port_recv_test_detached_idle_retry(nxt_unit_ctx_t *ctx, uint8_t ready,
    const char *name)
{
    pid_t            pid;
    nxt_app_queue_t  *q;

    /*
     * A FINISH retry must not wait for traffic.  The read loop runs on an
     * idle worker: its waits must expire, so the retries reach the give-up.
     * Reads block, so an unbounded wait lasts until SIGALRM kills the child.
     * A ready context waits in poll() on both ports; a context that is not
     * ready waits on its read port only.
     */
    pid = fork();

    if (pid == 0) {
        nxt_port_recv_test_block = 1;

        /* An empty shared queue, as the router leaves it. */
        q = mmap(NULL, sizeof(nxt_app_queue_t), PROT_READ | PROT_WRITE,
                 MAP_SHARED, nxt_port_recv_test_shared_queue_fd, 0);
        if (q == MAP_FAILED) {
            _exit(4);
        }

        nxt_app_queue_init(q);

        nxt_unit_test_ctx_set_ready(ctx, ready);
        nxt_unit_test_ctx_set_detached(ctx, 1);
        nxt_unit_test_ctx_set_detached_retries(ctx, 0);
        nxt_unit_test_send_detached_failures(20);

        nxt_unit_test_ctx_detached_done(ctx);

        if (nxt_unit_test_ctx_detached_retries(ctx) != 1) {
            _exit(1);
        }

        alarm(5);

        (void) nxt_unit_run(ctx);

        if (nxt_unit_test_ctx_online(ctx) != 0
            || nxt_unit_test_ctx_detached_retries(ctx) != 11)
        {
            _exit(2);
        }

        _exit(0);
    }

    nxt_port_recv_test_child_wait(pid, name);
}


static void
nxt_port_recv_test_deferred_quit_read(nxt_unit_ctx_t *ctx, int run_ctx,
    const char *name)
{
    int    rc;
    pid_t  pid;

    /*
     * A graceful QUIT that arrives while the worker is detached is deferred.
     * The retry that delivers the FINISH edge then completes it, which takes
     * the context offline and removes its read port.  The read loop must
     * return at once: a receive on the removed port waits for a message the
     * router will never send, so an unbounded wait lasts until SIGALRM kills
     * the child.  Both read loops run the retry, so check both.
     */

    pid = fork();

    if (pid == 0) {
        nxt_port_recv_test_block = 1;

        nxt_unit_test_ctx_set_ready(ctx, 1);
        nxt_unit_test_ctx_set_detached(ctx, 1);
        nxt_unit_test_ctx_set_detached_retries(ctx, 0);

        nxt_unit_test_ctx_quit_graceful(ctx);

        if (nxt_unit_test_ctx_ready(ctx) != 0
            || nxt_unit_test_ctx_online(ctx) != 1)
        {
            _exit(1);
        }

        /* One failure: the handler return arms the retry, the retry sends. */
        nxt_unit_test_send_detached_failures(1);
        nxt_unit_test_ctx_detached_done(ctx);

        if (nxt_unit_test_ctx_detached(ctx) != 1
            || nxt_unit_test_ctx_detached_retries(ctx) != 1)
        {
            _exit(2);
        }

        alarm(5);

        rc = run_ctx ? nxt_unit_run_ctx(ctx) : nxt_unit_run(ctx);

        if (rc != NXT_UNIT_OK
            || nxt_unit_test_ctx_online(ctx) != 0
            || nxt_unit_test_ctx_detached(ctx) != 0
            || nxt_unit_test_ctx_detached_retries(ctx) != 0)
        {
            _exit(3);
        }

        _exit(0);
    }

    nxt_port_recv_test_child_wait(pid, name);
}


static void
nxt_port_recv_test_deferred_quit_port_msg(nxt_unit_ctx_t *ctx,
    const char *name)
{
    int    rc;
    pid_t  pid;

    /*
     * An embedder that drives its own event loop never enters a libunit
     * read loop.  So nxt_unit_process_port_msg() is the only wake-up that
     * can run the retry.  Without it, the FINISH edge is never sent again,
     * and the router holds the worker detached.  Here the retry completes
     * a deferred graceful quit, which removes the read port.  So the call
     * must also report "no message" and must not receive.  The alarm
     * catches a wait for a message that the router will never send.
     */

    pid = fork();

    if (pid == 0) {
        nxt_port_recv_test_block = 1;

        nxt_unit_test_ctx_set_ready(ctx, 1);
        nxt_unit_test_ctx_set_detached(ctx, 1);
        nxt_unit_test_ctx_set_detached_retries(ctx, 0);

        nxt_unit_test_ctx_quit_graceful(ctx);

        /* One failure: the handler return arms the retry, the retry sends. */
        nxt_unit_test_send_detached_failures(1);
        nxt_unit_test_ctx_detached_done(ctx);

        if (nxt_unit_test_ctx_detached(ctx) != 1
            || nxt_unit_test_ctx_detached_retries(ctx) != 1)
        {
            _exit(1);
        }

        alarm(5);

        rc = nxt_unit_process_port_msg(ctx,
                                       nxt_unit_test_ctx_read_port(ctx));

        if (rc != NXT_UNIT_AGAIN
            || nxt_unit_test_ctx_online(ctx) != 0
            || nxt_unit_test_ctx_detached(ctx) != 0
            || nxt_unit_test_ctx_detached_retries(ctx) != 0)
        {
            _exit(2);
        }

        _exit(0);
    }

    nxt_port_recv_test_child_wait(pid, name);
}


/*
 * The clock of nxt_unit_detached_now(), in milliseconds, through a test
 * hook.  The retries are paced with a deadline on that clock, so the
 * test measures them with the same clock.
 */

static long
nxt_port_recv_test_ms(uint64_t from, uint64_t to)
{
    return (long) (to - from);
}


static void
nxt_port_recv_test_port_msg_retry_pending(nxt_unit_ctx_t *ctx,
    const char *name)
{
    int              rc;
    long             call_ms, max_ms;
    pid_t            pid;
    uint64_t         end, start, t0, t1;
    unsigned int     calls, max_call;

    /*
     * A retry that fails again leaves the context online with the FINISH
     * still pending.  Nothing else wakes the embedder: its read port stays
     * quiet until unrelated traffic arrives.  The call must report
     * NXT_UNIT_OK, because an embedder calls again on that code.  It must
     * not report NXT_UNIT_AGAIN, which stops the embedder and leaves the
     * worker detached.  The call must not wait for the backoff either,
     * because that would freeze the embedder's event loop.  Each call
     * returns at once, and a deadline paces the retries.  Reads block, so
     * the alarm catches a wait for a message.  The slowest call catches a
     * bounded wait.  The elapsed time catches retries that spin through the
     * budget instead of pacing it.
     */

    pid = fork();

    if (pid == 0) {
        nxt_port_recv_test_block = 1;

        nxt_unit_test_ctx_set_ready(ctx, 1);
        nxt_unit_test_ctx_set_detached(ctx, 1);
        nxt_unit_test_ctx_set_detached_retries(ctx, 0);
        nxt_unit_test_send_detached_failures(20);

        nxt_unit_test_ctx_detached_done(ctx);

        if (nxt_unit_test_ctx_detached_retries(ctx) != 1) {
            _exit(1);
        }

        alarm(10);

        max_ms = 0;
        max_call = 0;

        start = nxt_unit_test_detached_now();

        for (calls = 1; calls <= 10000000; calls++) {
            t0 = nxt_unit_test_detached_now();

            rc = nxt_unit_process_port_msg(ctx,
                                           nxt_unit_test_ctx_read_port(ctx));

            t1 = nxt_unit_test_detached_now();

            call_ms = nxt_port_recv_test_ms(t0, t1);

            if (call_ms > max_ms) {
                max_ms = call_ms;
                max_call = calls;
            }

            if (rc != NXT_UNIT_OK) {
                break;
            }
        }

        end = nxt_unit_test_detached_now();

        /*
         * Each call reports "call me again" until the tenth retry reaches
         * the give-up.  The give-up closes the worker instead of leaving it
         * detached for good.
         */

        if (rc != NXT_UNIT_ERROR || calls <= 10) {
            _exit(2);
        }

        if (nxt_unit_test_ctx_online(ctx) != 0
            || nxt_unit_test_ctx_detached_retries(ctx) != 11)
        {
            _exit(3);
        }

        if (nxt_port_recv_test_ms(start, end) < 100) {
            _exit(4);
        }

        /*
         * The last backoff steps are 256 ms.  A wait that long is a block.
         * A loaded runner can stall one call for less, so report the value
         * and where it happened: the log of the next failure says whether it
         * was a block or a blip, and whether it came early or late.
         */

        if (max_ms >= 50) {
            fprintf(stderr,
                    "port_recv test: %s: slowest call %ld ms at call %u of %u\n",
                    name, max_ms, max_call, calls);

            _exit(5);
        }

        _exit(0);
    }

    nxt_port_recv_test_child_wait(pid, name);
}


/* A segment the router would hand over, from this process to itself. */

static int
nxt_port_recv_test_segment(nxt_unit_ctx_t *ctx, uint32_t id)
{
    int                     fd;
    nxt_port_msg_t          msg;
    nxt_port_mmap_header_t  *hdr;

    fd = nxt_port_recv_test_shm(PORT_MMAP_SIZE);
    if (fd == -1) {
        return NXT_UNIT_ERROR;
    }

    hdr = mmap(NULL, PORT_MMAP_SIZE, PROT_READ | PROT_WRITE, MAP_SHARED,
               fd, 0);
    if (hdr == MAP_FAILED) {
        perror("mmap");
        close(fd);
        return NXT_UNIT_ERROR;
    }

    hdr->id = id;
    hdr->src_pid = getpid();
    hdr->dst_pid = getpid();

    munmap(hdr, PORT_MMAP_SIZE);

    memset(&msg, 0, sizeof(msg));

    msg.pid = getpid();
    msg.type = _NXT_PORT_MSG_MMAP;
    msg.last = 1;

    return nxt_unit_test_process_msg(ctx, &msg, sizeof(msg), fd);
}


static void
nxt_port_recv_test_port_msg_repark(nxt_unit_ctx_t *ctx, int run_once,
    const char *name)
{
    int                  rc;
    u_char               buf[sizeof(nxt_port_msg_t)
                             + 2 * sizeof(nxt_port_mmap_msg_t)];
    pid_t                pid;
    nxt_unit_ctx_t       *ctx2;
    nxt_port_msg_t       msg;
    nxt_port_mmap_msg_t  rec[2];

    /*
     * A message of "ctx2" parks on segment 9, and its second record is in
     * segment 10.  Segment 9 comes to the main context, which puts the
     * message back to the pending messages of "ctx2" and the wake-up into
     * the read port queue of "ctx2".  The call reads the wake-up, and the
     * pending message parks again, on segment 10.  A message was read, so
     * more can wait in the queue: the call must report NXT_UNIT_OK.  It
     * reported the NXT_UNIT_AGAIN of the pending message, which makes an
     * embedder stop.  The next call finds the queue empty and reports
     * NXT_UNIT_AGAIN.  nxt_unit_run_once() waits for a message, so it gets
     * no second call.  The alarm catches a wait.
     *
     * The context of main() is offline after its empty read, and the
     * queues are shared with the children, so a new context is used.
     */

    pid = fork();

    if (pid == 0) {
        ctx2 = nxt_unit_ctx_alloc(ctx, NULL);
        if (ctx2 == NULL) {
            _exit(6);
        }

        nxt_unit_test_ctx_set_ready(ctx2, 1);

        memset(&msg, 0, sizeof(msg));

        msg.stream = 7;
        msg.pid = getpid();
        msg.type = _NXT_PORT_MSG_RPC_READY;
        msg.last = 1;
        msg.mmap = 1;

        rec[0].mmap_id = 9;
        rec[0].chunk_id = 0;
        rec[0].size = 100;

        rec[1].mmap_id = 10;
        rec[1].chunk_id = 0;
        rec[1].size = 100;

        memcpy(buf, &msg, sizeof(msg));
        memcpy(buf + sizeof(msg), rec, sizeof(rec));

        (void) nxt_unit_test_process_msg(ctx2, buf, sizeof(buf), -1);

        if (nxt_unit_test_parked_rbufs(ctx2) != 1) {
            _exit(1);
        }

        if (nxt_port_recv_test_segment(ctx, 9) != NXT_UNIT_OK
            || nxt_unit_test_parked_rbufs(ctx2) != 0)
        {
            _exit(2);
        }

        alarm(5);

        if (run_once) {
            rc = nxt_unit_run_once(ctx2);

        } else {
            rc = nxt_unit_process_port_msg(ctx2,
                                           nxt_unit_test_ctx_read_port(ctx2));
        }

        if (rc != NXT_UNIT_OK) {
            fprintf(stderr, "port_recv test: %s: %d after a message was read\n",
                    name, rc);

            _exit(3);
        }

        if (nxt_unit_test_parked_rbufs(ctx2) != 1) {
            _exit(4);
        }

        if (!run_once
            && nxt_unit_process_port_msg(ctx2,
                                         nxt_unit_test_ctx_read_port(ctx2))
               != NXT_UNIT_AGAIN)
        {
            _exit(5);
        }

        _exit(0);
    }

    nxt_port_recv_test_child_wait(pid, name);
}


static void
nxt_port_recv_test_ms_sleep(int ms)
{
    struct timespec  ts;

    ts.tv_sec = ms / 1000;
    ts.tv_nsec = (ms % 1000) * 1000000L;

    (void) nanosleep(&ts, NULL);
}


static void
nxt_port_recv_test_port_msg_retry_timeout(nxt_unit_ctx_t *ctx,
    const char *name)
{
    int           rc, timeout;
    pid_t         pid;
    uint64_t      end, start;
    unsigned int  calls;

    /*
     * An embedder calls again on NXT_UNIT_OK.  If it calls at once each
     * time, its loop spins through the backoff until the deadline.  So
     * nxt_unit_detached_retry_timeout() gives the delay to the deadline.
     * An embedder that waits for that delay must still reach each retry
     * and the give-up, with few calls.  The alarm catches a wait for a
     * message.
     */

    pid = fork();

    if (pid == 0) {
        nxt_port_recv_test_block = 1;

        nxt_unit_test_ctx_set_ready(ctx, 1);
        nxt_unit_test_ctx_set_detached(ctx, 1);
        nxt_unit_test_ctx_set_detached_retries(ctx, 0);
        nxt_unit_test_send_detached_failures(20);

        /* No retry is pending. */

        if (nxt_unit_detached_retry_timeout(ctx) != -1) {
            _exit(1);
        }

        nxt_unit_test_ctx_detached_done(ctx);

        /* The first retry is due at once. */

        if (nxt_unit_test_ctx_detached_retries(ctx) != 1
            || nxt_unit_detached_retry_timeout(ctx) != 0)
        {
            _exit(2);
        }

        alarm(10);

        /* The retry fails, and the call finds no message. */

        rc = nxt_unit_process_port_msg(ctx,
                                       nxt_unit_test_ctx_read_port(ctx));

        timeout = nxt_unit_detached_retry_timeout(ctx);

        if (rc != NXT_UNIT_OK || timeout <= 0 || timeout > 256) {
            _exit(3);
        }

        /* After the deadline, the next retry is due at once. */

        nxt_port_recv_test_ms_sleep(timeout + 1);

        if (nxt_unit_detached_retry_timeout(ctx) != 0) {
            _exit(4);
        }

        start = nxt_unit_test_detached_now();

        for (calls = 1; calls <= 10000000; calls++) {
            rc = nxt_unit_process_port_msg(ctx,
                                           nxt_unit_test_ctx_read_port(ctx));
            if (rc != NXT_UNIT_OK) {
                break;
            }

            timeout = nxt_unit_detached_retry_timeout(ctx);

            if (timeout > 0) {
                nxt_port_recv_test_ms_sleep(timeout);
            }
        }

        end = nxt_unit_test_detached_now();

        if (rc != NXT_UNIT_ERROR || nxt_unit_test_ctx_online(ctx) != 0) {
            _exit(5);
        }

        /* The give-up leaves nothing pending. */

        if (nxt_unit_detached_retry_timeout(ctx) != -1) {
            _exit(6);
        }

        /* The embedder waited: few calls, and the backoff still paced. */

        if (calls > 30 || nxt_port_recv_test_ms(start, end) < 500) {
            _exit(7);
        }

        _exit(0);
    }

    nxt_port_recv_test_child_wait(pid, name);
}


static void
nxt_port_recv_test_shared_quit_retry(nxt_unit_ctx_t *ctx, unsigned int fails,
    int expect, const char *name)
{
    int       rc;
    pid_t     pid;
    uint64_t  end, start;

    /*
     * The shared loop ends when nxt_unit_chk_ready() turns false.  That
     * can happen with a finish retry pending: a graceful quit deferred on
     * the detached state clears ->ready, and the request that ended the
     * detached work can be the one that reached "request_limit".  The loop
     * must run the retry before it leaves.  If not, the router holds the
     * worker detached, and the deferred quit never completes.  Nothing is
     * ready, so no read reaches the shared port.  The alarm catches a wait
     * anyway.
     */

    pid = fork();

    if (pid == 0) {
        nxt_unit_test_ctx_set_ready(ctx, 1);
        nxt_unit_test_ctx_set_detached(ctx, 1);
        nxt_unit_test_ctx_set_detached_retries(ctx, 0);

        nxt_unit_test_ctx_quit_graceful(ctx);

        if (nxt_unit_test_ctx_ready(ctx) != 0
            || nxt_unit_test_ctx_online(ctx) != 1)
        {
            _exit(1);
        }

        nxt_unit_test_send_detached_failures(fails);
        nxt_unit_test_ctx_detached_done(ctx);

        if (nxt_unit_test_ctx_detached_retries(ctx) != 1) {
            _exit(2);
        }

        alarm(5);

        start = nxt_unit_test_detached_now();

        rc = nxt_unit_run_shared(ctx);

        end = nxt_unit_test_detached_now();

        if (rc != expect || nxt_unit_test_ctx_online(ctx) != 0) {
            _exit(3);
        }

        /*
         * A retry that succeeds clears the state and completes the quit.
         * A retry that never succeeds reaches the give-up.  The give-up
         * closes the worker instead of leaving it detached.
         */

        if (expect == NXT_UNIT_OK) {
            if (nxt_unit_test_ctx_detached(ctx) != 0
                || nxt_unit_test_ctx_detached_retries(ctx) != 0)
            {
                _exit(4);
            }

        } else if (nxt_unit_test_ctx_detached_retries(ctx) != 11) {
            _exit(5);

        } else if (nxt_port_recv_test_ms(start, end) < 100) {
            /*
             * The retries use the same backoff as the read loops, about
             * 0.77 s in all.  A much shorter time means that the loop
             * spins and burns the whole budget at once.
             */

            _exit(6);
        }

        _exit(0);
    }

    nxt_port_recv_test_child_wait(pid, name);
}


static void
nxt_port_recv_test_socket_quit(nxt_unit_ctx_t *ctx, uint8_t ready,
    const char *name)
{
    pid_t            pid;
    ssize_t          n;
    nxt_app_queue_t  *q;

    struct {
        nxt_port_msg_t  msg;
        uint8_t         quit_param;
    } nxt_packed m;

    /*
     * The prototype writes a QUIT to the bare socket of a worker that has
     * not sent PROCESS_READY.  No READ_SOCKET mark is queued for that QUIT.
     * The worker must act on it.  A suspended QUIT waits for a mark that
     * never comes.  The child then waits until SIGALRM stops it.
     */
    pid = fork();

    if (pid == 0) {
        nxt_port_recv_test_block = 1;

        /* An empty shared queue, as the router leaves it. */
        q = mmap(NULL, sizeof(nxt_app_queue_t), PROT_READ | PROT_WRITE,
                 MAP_SHARED, nxt_port_recv_test_shared_queue_fd, 0);
        if (q == MAP_FAILED) {
            _exit(4);
        }

        nxt_app_queue_init(q);

        nxt_unit_test_ctx_set_ready(ctx, ready);
        nxt_unit_test_ctx_set_detached(ctx, 0);
        nxt_unit_test_ctx_set_detached_retries(ctx, 0);

        /* The message nxt_runtime_port_send_quit() writes. */
        memset(&m, 0, sizeof(m));

        m.msg.pid = getppid();
        m.msg.type = _NXT_PORT_MSG_QUIT;
        m.quit_param = NXT_PORT_QUIT_GRACEFUL;

        n = write(nxt_port_recv_test_read_out_fd, &m, sizeof(m));
        if (n != (ssize_t) sizeof(m)) {
            _exit(1);
        }

        alarm(5);

        if (nxt_unit_run(ctx) != NXT_UNIT_OK) {
            _exit(2);
        }

        if (nxt_unit_test_ctx_online(ctx) != 0) {
            _exit(3);
        }

        _exit(0);
    }

    nxt_port_recv_test_child_wait(pid, name);
}


static void
nxt_port_recv_test_socket_quit_mark(nxt_unit_ctx_t *ctx, uint8_t ready,
    const char *name)
{
    int              fd;
    pid_t            pid;
    nxt_app_queue_t  *q;

    struct {
        nxt_port_msg_t  msg;
        uint8_t         quit_param;
    } nxt_packed m;

    /*
     * The same bare QUIT, but the worker reads it when the router has
     * already queued the READ_SOCKET mark of its own socket message.  The
     * mark is for the message after the QUIT.  If the QUIT takes the mark,
     * the message is suspended, and the second read finds nothing.  The
     * router sends an MMAP this way.  Here an SHM_ACK stands for it: it has
     * a callback and needs no descriptor.
     */
    pid = fork();

    if (pid == 0) {
        nxt_port_recv_test_block = 1;
        fd = nxt_port_recv_test_ctx_out_fd;

        /* An empty shared queue, as the router leaves it. */
        q = mmap(NULL, sizeof(nxt_app_queue_t), PROT_READ | PROT_WRITE,
                 MAP_SHARED, nxt_port_recv_test_shared_queue_fd, 0);
        if (q == MAP_FAILED) {
            _exit(4);
        }

        nxt_app_queue_init(q);

        nxt_unit_test_ctx_set_ready(ctx, ready);

        /* Work in progress, so a graceful QUIT does not stop the context. */
        nxt_unit_test_ctx_set_detached(ctx, 1);
        nxt_unit_test_ctx_set_detached_retries(ctx, 0);

        memset(&m, 0, sizeof(m));

        m.msg.pid = getppid();
        m.msg.type = _NXT_PORT_MSG_QUIT;
        m.quit_param = NXT_PORT_QUIT_GRACEFUL;

        if (write(fd, &m, sizeof(m)) != (ssize_t) sizeof(m)) {
            _exit(1);
        }

        nxt_port_recv_test_notify();

        m.msg.type = _NXT_PORT_MSG_SHM_ACK;

        if (write(fd, &m.msg, sizeof(m.msg)) != (ssize_t) sizeof(m.msg)) {
            _exit(1);
        }

        alarm(5);

        if (nxt_unit_run_once(ctx) != NXT_UNIT_OK
            || nxt_unit_test_ctx_ready(ctx) != 0
            || nxt_unit_test_ctx_online(ctx) != 1
            || nxt_port_recv_test_shm_acks != 0)
        {
            _exit(2);
        }

        if (nxt_unit_run_once(ctx) != NXT_UNIT_OK
            || nxt_port_recv_test_shm_acks != 1)
        {
            _exit(3);
        }

        _exit(0);
    }

    nxt_port_recv_test_child_wait(pid, name);
}


static void
nxt_port_recv_test_port_msg_quit(nxt_unit_ctx_t *ctx, const char *name)
{
    int              rc;
    pid_t            pid;
    ssize_t          n;
    nxt_unit_port_t  *port;

    struct {
        nxt_port_msg_t  msg;
        uint8_t         quit_param;
    } nxt_packed m;

    /*
     * A QUIT that nxt_unit_process_port_msg() processes runs the quit
     * callback.  The callback of Node.js calls nxt_unit_done().  Then the
     * reference of the call is the last one, and the return frees the
     * context.  A caller that reads ctx after that, for example with
     * nxt_unit_detached_retry_timeout(), touches freed memory.  So the call
     * must return NXT_UNIT_AGAIN, "do not call again", and the caller must
     * not use ctx or port after that.  The sanitizer catches a use after
     * the free.  The alarm catches a wait for a message.
     */

    pid = fork();

    if (pid == 0) {
        nxt_port_recv_test_block = 1;
        nxt_port_recv_test_quit_done = 1;
        nxt_port_recv_test_quit_calls = 0;

        nxt_unit_test_ctx_set_ready(ctx, 1);
        nxt_unit_test_ctx_set_detached(ctx, 0);
        nxt_unit_test_ctx_set_detached_retries(ctx, 0);

        port = nxt_unit_test_ctx_read_port(ctx);

        memset(&m, 0, sizeof(m));

        m.msg.pid = getppid();
        m.msg.type = _NXT_PORT_MSG_QUIT;
        m.quit_param = NXT_PORT_QUIT_GRACEFUL;

        n = write(nxt_port_recv_test_read_out_fd, &m, sizeof(m));
        if (n != (ssize_t) sizeof(m)) {
            _exit(1);
        }

        alarm(5);

        rc = nxt_unit_process_port_msg(ctx, port);

        /* ctx and port are freed here.  Only rc and the counter are safe. */

        if (nxt_port_recv_test_quit_calls != 1) {
            _exit(2);
        }

        if (rc != NXT_UNIT_AGAIN) {
            _exit(3);
        }

        _exit(0);
    }

    nxt_port_recv_test_child_wait(pid, name);
}


static void
nxt_port_recv_test_detached_persistent_fail(nxt_unit_ctx_t *ctx)
{
    int    i, rc, status;
    pid_t  pid;

    /*
     * Persistent send failures (>10 retries):
     * Test in a child process so that the worker teardown (via
     * nxt_unit_quit(..., NXT_QUIT_NORMAL)) does not affect the main test.
     */
    pid = fork();
    if (pid == -1) {
        perror("fork");
        nxt_port_recv_test_failures++;
        return;
    }

    if (pid == 0) {
        nxt_unit_test_ctx_set_detached(ctx, 1);

        /* Inject persistent failures for all attempts. */
        nxt_unit_test_send_detached_failures(20);

        /* Request handler return fails to send FINISH. */
        nxt_unit_test_ctx_detached_done(ctx);

        if (nxt_unit_test_ctx_detached(ctx) != 1
            || nxt_unit_test_ctx_detached_retries(ctx) != 1)
        {
            _exit(1);
        }

        /* Retries 1..9 (attempts 2..10) return OK and increment retries. */
        for (i = 1; i <= 9; i++) {
            rc = nxt_unit_test_ctx_detached_retry(ctx);
            if (rc != NXT_UNIT_OK
                || nxt_unit_test_ctx_detached(ctx) != 1
                || nxt_unit_test_ctx_detached_retries(ctx) != (i + 1)
                || nxt_unit_test_ctx_online(ctx) != 1)
            {
                _exit(2);
            }
        }

        /*
         * Retry 10 (attempt 11): retries exceed 10.
         * Give-up path executes outside request processing:
         * worker is closed (online == 0) and returns NXT_UNIT_ERROR.
         */
        rc = nxt_unit_test_ctx_detached_retry(ctx);
        if (rc != NXT_UNIT_ERROR
            || nxt_unit_test_ctx_online(ctx) != 0
            || nxt_unit_test_ctx_detached_retries(ctx) != 11)
        {
            _exit(3);
        }

        _exit(0);
    }

    if (waitpid(pid, &status, 0) == -1) {
        perror("waitpid");
        nxt_port_recv_test_failures++;
        return;
    }

    nxt_port_recv_test_assert(
        WIFEXITED(status) && WEXITSTATUS(status) == 0,
        "persistent send failures trigger give-up teardown outside request");
}


static void
nxt_port_recv_test_read_buf_fail(nxt_unit_ctx_t *ctx)
{
    pid_t  pid;

    pid = fork();

    if (pid == 0) {
        int  rc;

        nxt_unit_test_read_buf_failures(1);

        rc = nxt_unit_run_once(ctx);

        _exit(rc == NXT_UNIT_ERROR ? 0 : 1);
    }

    nxt_port_recv_test_child_wait(pid,
        "nxt_unit_run_once() handles read buffer allocation failure");
}
#endif


int
main(void)
{
    int              ready[2], router[2], read[2], shared[2], sock[2];
    int              unrelated;
    nxt_unit_ctx_t   *ctx, *ctx2;
    nxt_unit_init_t  init;

    /*
     * SOCK_DGRAM, as libunit itself uses everywhere: its NXT_UNIX_SOCKET
     * selector is guarded by "#if (0 || NXT_HAVE_AF_UNIX_SOCK_SEQPACKET)",
     * so SOCK_SEQPACKET is disabled unconditionally.  The type is immaterial
     * here -- port_recv intercepts every read and these pairs are only ever
     * adopted as descriptors -- but SOCK_SEQPACKET would fail outright on
     * platforms without AF_UNIX support for it.
     */

    if (socketpair(AF_UNIX, SOCK_DGRAM, 0, ready) == -1
        || socketpair(AF_UNIX, SOCK_DGRAM, 0, router) == -1
        || socketpair(AF_UNIX, SOCK_DGRAM, 0, read) == -1
        || socketpair(AF_UNIX, SOCK_DGRAM, 0, shared) == -1
        || socketpair(AF_UNIX, SOCK_DGRAM, 0, sock) == -1)
    {
        perror("socketpair");
        return 1;
    }

    nxt_port_recv_test_sock_fd = sock[0];
    nxt_port_recv_test_read_out_fd = read[1];

    nxt_port_recv_test_queue_fd
        = nxt_port_recv_test_shm(sizeof(nxt_port_queue_t));

    if (nxt_port_recv_test_queue_fd == -1) {
        return 1;
    }

    memset(&init, 0, sizeof(init));

    init.callbacks.request_handler = nxt_port_recv_test_handler;
    init.callbacks.port_send = nxt_port_recv_test_send;
    init.callbacks.port_recv = nxt_port_recv_test_recv;
    init.callbacks.quit = nxt_port_recv_test_quit;
    init.callbacks.shm_ack_handler = nxt_port_recv_test_shm_ack;

    init.ready_port.id.pid = getpid();
    init.ready_port.id.id = 1;
    init.ready_port.in_fd = -1;
    init.ready_port.out_fd = ready[0];

    init.ready_stream = 1;

    init.router_port.id.pid = getpid();
    init.router_port.id.id = 2;
    init.router_port.in_fd = -1;
    init.router_port.out_fd = router[0];

    init.read_port.id.pid = getpid();
    init.read_port.id.id = 3;
    init.read_port.in_fd = read[0];
    init.read_port.out_fd = read[1];

    init.shared_port_fd = shared[0];
    init.shared_queue_fd = nxt_port_recv_test_shm(sizeof(nxt_app_queue_t));
    init.log_fd = STDERR_FILENO;

    if (init.shared_queue_fd == -1) {
        return 1;
    }

    nxt_port_recv_test_shared_queue_fd = dup(init.shared_queue_fd);

    ctx = nxt_unit_init(&init);
    if (ctx == NULL) {
        printf("port_recv test: nxt_unit_init() failed\n");
        return 1;
    }

    ctx2 = nxt_unit_ctx_alloc(ctx, NULL);
    if (ctx2 == NULL || nxt_port_recv_test_ctx_queue_fd == -1) {
        printf("port_recv test: nxt_unit_ctx_alloc() failed\n");
        return 1;
    }

    nxt_port_recv_test_ctx_queue = mmap(NULL, sizeof(nxt_port_queue_t),
                                        PROT_READ | PROT_WRITE, MAP_SHARED,
                                        nxt_port_recv_test_ctx_queue_fd, 0);

    if (nxt_port_recv_test_ctx_queue == MAP_FAILED) {
        perror("mmap");
        return 1;
    }

    /* Message 1: NEW_PORT.  fd[0] is adopted by the new port, fd[1] closed. */

    nxt_port_recv_test_notify();

    (void) nxt_unit_run_once(ctx2);

    nxt_port_recv_test_assert(
        fcntl(nxt_port_recv_test_sock_fd, F_GETFD) != -1,
        "new port keeps its socket");

    /*
     * fd[1] of that message was closed while it was processed, so the
     * number is free again and the next open() takes it: a replay would
     * destroy a descriptor that has nothing to do with Unit.
     */

    unrelated = open("/dev/null", O_RDONLY);

    /*
     * The point of this case is that the freed number is reused, so assert
     * that it actually was: without this the check below would also pass if
     * open() failed, or handed out some other descriptor the replay never
     * touches.
     */
    nxt_port_recv_test_assert(
        unrelated != -1 && unrelated == nxt_port_recv_test_queue_fd,
        "the freed queue fd number is reused by the next open()");

#if (NXT_TESTS)
    /* Before message 2, which ends the context. */
    nxt_port_recv_test_socket_quit_mark(ctx2, 0,
        "bare socket quit leaves the mark, context not ready");
    nxt_port_recv_test_socket_quit_mark(ctx2, 1,
        "bare socket quit leaves the mark, ready context");
#endif

    /* Message 2: nothing received, *oob_size left at the capacity. */

    nxt_port_recv_test_notify();

    (void) nxt_unit_run_once(ctx2);

    nxt_port_recv_test_assert(
        fcntl(nxt_port_recv_test_sock_fd, F_GETFD) != -1,
        "live port fd survives an empty read");

    nxt_port_recv_test_assert(
        fcntl(unrelated, F_GETFD) != -1,
        "unrelated fd survives an empty read");

#if (NXT_TESTS)
    /*
     * single_fail runs last: its Case B leaves the context offline, and
     * every other case expects it online.
     */
    nxt_port_recv_test_detached_retry_budget(ctx);
    nxt_port_recv_test_detached_start_give_up(ctx);
    nxt_port_recv_test_detached_idle_retry(ctx, 1,
        "finish retry reaches the give-up, ready and idle");
    nxt_port_recv_test_detached_idle_retry(ctx, 0,
        "finish retry reaches the give-up, not ready and idle");
    nxt_port_recv_test_detached_persistent_fail(ctx);
    nxt_port_recv_test_socket_quit(ctx, 0,
        "bare socket quit stops a context not ready");
    nxt_port_recv_test_socket_quit(ctx, 1,
        "bare socket quit stops a ready context");
    nxt_port_recv_test_port_msg_quit(ctx,
        "nxt_unit_process_port_msg() stops the caller on a quit that frees");
    nxt_port_recv_test_deferred_quit_port_msg(ctx,
        "nxt_unit_process_port_msg() runs a pending finish retry");
    nxt_port_recv_test_port_msg_retry_pending(ctx,
        "nxt_unit_process_port_msg() asks for a call back, no wait");
    nxt_port_recv_test_port_msg_repark(ctx, 0,
        "nxt_unit_process_port_msg() asks for a call after a read");
    nxt_port_recv_test_port_msg_repark(ctx, 1,
        "nxt_unit_run_once() asks for a call after a read");
    nxt_port_recv_test_port_msg_retry_timeout(ctx,
        "nxt_unit_detached_retry_timeout() paces the call back");
    nxt_port_recv_test_shared_quit_retry(ctx, 1, NXT_UNIT_OK,
        "nxt_unit_run_shared() runs a pending finish retry");
    nxt_port_recv_test_shared_quit_retry(ctx, 20, NXT_UNIT_ERROR,
        "nxt_unit_run_shared() reaches the give-up, not ready");
    nxt_port_recv_test_deferred_quit_read(ctx, 0,
        "nxt_unit_run() returns on a retry that completes a quit");
    nxt_port_recv_test_deferred_quit_read(ctx, 1,
        "nxt_unit_run_ctx() returns on a retry that completes a quit");
    nxt_port_recv_test_read_buf_fail(ctx2);
    nxt_port_recv_test_detached_single_fail(ctx);
#endif

    /*
     * Release the library.  After main() returns, no root keeps it
     * reachable, and LeakSanitizer reports it or not depending on stale
     * stack contents.
     */
    nxt_unit_done(ctx2);
    nxt_unit_done(ctx);

    if (nxt_port_recv_test_failures != 0) {
        printf("port_recv test: %d failure(s)\n",
               nxt_port_recv_test_failures);
        return 1;
    }

    printf("port_recv test: all passed\n");
    return 0;
}
