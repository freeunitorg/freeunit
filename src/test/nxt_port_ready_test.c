/*
 * Copyright (C) F5, Inc.
 */

/*
 * Regression test for descriptor ownership in
 * nxt_port_process_ready_handler() (src/nxt_process.c).
 *
 * PROCESS_READY normally carries the queue descriptor of the process that
 * announces itself, and the handler hands it to that process's port.  A
 * message naming a pid the runtime does not know took an early return that
 * closed nothing, and a repeated READY re-ran the mapping and dropped the
 * previous one -- both leak a descriptor of the receiver, which is the
 * main or the prototype process.  The dispatcher does not reclaim fds once
 * the handler returns (see nxt_port_recv_msg_close_fds()), so a peer that
 * attaches descriptors to forged messages can exhaust a privileged
 * process's descriptor table.
 *
 * A message can carry two descriptors regardless of how many its type
 * normally uses, so the test attaches both and expects both back.
 *
 * The handler also authenticates the sender against the isolated_pid of
 * the process the message names, wherever the platform hands the receiver
 * a kernel-validated pid (NXT_USE_CMSG_PID).  The fixture models a
 * pid-isolated process -- pid and isolated_pid deliberately differ -- so
 * that the cases below can tell the two apart: a credential equal to the
 * global pid has to be refused just like a foreign one.
 *
 * The last case covers what the handler does with process->stream, the start
 * RPC the initiator armed: it is retired when the announcement that answers
 * that RPC has gone out, and kept when it has not.  See issue #271.
 */

#include <nxt_main.h>
#include <nxt_port.h>
#include <nxt_port_queue.h>
#include <nxt_runtime.h>
#include <nxt_event_engine.h>
#include "nxt_tests.h"

#include <fcntl.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <signal.h>

#if (NXT_HAVE_MEMFD_CREATE && NXT_HAVE_LINUX_MEMFD_H)
#include <linux/memfd.h>
#endif
#if (NXT_HAVE_MEMFD_CREATE)
#include <sys/syscall.h>
#endif


static nxt_int_t
nxt_port_ready_test_case(nxt_thread_t *thr, nxt_task_t *task,
    nxt_port_recv_msg_t *msg, const char *name)
{
    nxt_fd_t  fd0, fd1;

    fd0 = open("/dev/null", O_RDONLY);
    fd1 = open("/dev/null", O_RDONLY);

    if (fd0 == -1 || fd1 == -1) {
        nxt_log_alert(thr->log, "port ready test failed to open /dev/null");
        goto fail;
    }

    msg->fd[0] = fd0;
    msg->fd[1] = fd1;

    nxt_port_process_ready_handler(task, msg);

    if (nxt_test_fd_is_open(fd0)
        || nxt_test_fd_is_open(fd1))
    {
        nxt_log_alert(thr->log, "port ready test: %s leaked a descriptor",
                      name);
        goto fail;   /* closes only what is still open */
    }

    if (msg->fd[0] != -1 || msg->fd[1] != -1) {
        nxt_log_alert(thr->log, "port ready test: %s left fds in the message",
                      name);
        return NXT_ERROR;
    }

    return NXT_OK;

fail:

    /*
     * Close only what the handler left open: the descriptors it consumed
     * are gone already, and closing them again could reach an unrelated
     * descriptor that reused the number.
     */
    if (fd0 != -1 && nxt_test_fd_is_open(fd0)) {
        (void) close(fd0);
    }

    if (fd1 != -1 && nxt_test_fd_is_open(fd1)) {
        (void) close(fd1);
    }

    return NXT_ERROR;
}


#if (NXT_USE_CMSG_PID)

/*
 * A PROCESS_READY whose kernel-validated sender pid does not match the
 * isolated_pid of the process it names has to be refused outright: the
 * descriptors it carries are closed, the process keeps the state it had,
 * and the port keeps the queue it had.
 *
 * The message carries a mappable queue descriptor wherever one can be
 * made, so that a handler without the gate is caught installing it rather
 * than merely caught failing to map it -- which is what a /dev/null
 * descriptor would produce, and would pass these checks on a queue that is
 * already installed.
 */
static nxt_int_t
nxt_port_ready_test_reject(nxt_thread_t *thr, nxt_task_t *task,
    nxt_port_recv_msg_t *msg, nxt_process_t *process, nxt_port_t *port,
    nxt_pid_t cmsg_pid, const char *name)
{
    void                 *prev_queue;
    nxt_fd_t             fd0, fd1, prev_fd;
    nxt_pid_t            saved_cmsg_pid;
    nxt_process_state_t  prev_state;

#if (NXT_HAVE_MEMFD_CREATE)
    fd0 = syscall(SYS_memfd_create, "nxt_port_ready_test", MFD_CLOEXEC);

    if (fd0 != -1 && ftruncate(fd0, sizeof(nxt_port_queue_t)) == -1) {
        (void) close(fd0);
        fd0 = -1;
    }
#else
    fd0 = open("/dev/null", O_RDONLY);
#endif

    fd1 = open("/dev/null", O_RDONLY);

    if (fd0 == -1 || fd1 == -1) {
        nxt_log_alert(thr->log, "port ready test: %s failed to open the "
                      "descriptors", name);
        goto fail;
    }

    prev_state = process->state;
    prev_queue = port->queue;
    prev_fd = port->queue_fd;

    saved_cmsg_pid = msg->cmsg_pid;
    msg->cmsg_pid = cmsg_pid;

    msg->fd[0] = fd0;
    msg->fd[1] = fd1;

    nxt_port_process_ready_handler(task, msg);

    msg->cmsg_pid = saved_cmsg_pid;

    /*
     * The state and the queue are checked before the descriptors: a
     * handler that accepted the message owns fd0 through the port, and
     * the cleanup below would close it a second time.
     */
    if (process->state != prev_state) {
        nxt_log_alert(thr->log, "port ready test: %s changed the process "
                      "state", name);
        return NXT_ERROR;
    }

    if (port->queue != prev_queue || port->queue_fd != prev_fd) {
        nxt_log_alert(thr->log, "port ready test: %s replaced the queue",
                      name);
        return NXT_ERROR;
    }

    if (msg->fd[0] != -1 || msg->fd[1] != -1) {
        nxt_log_alert(thr->log, "port ready test: %s left fds in the message",
                      name);
        return NXT_ERROR;
    }

    if (nxt_test_fd_is_open(fd0)
        || nxt_test_fd_is_open(fd1))
    {
        nxt_log_alert(thr->log, "port ready test: %s leaked a descriptor",
                      name);
        goto fail;   /* closes only what is still open */
    }

    return NXT_OK;

fail:

    if (fd0 != -1 && nxt_test_fd_is_open(fd0)) {
        (void) close(fd0);
    }

    if (fd1 != -1 && nxt_test_fd_is_open(fd1)) {
        (void) close(fd1);
    }

    return NXT_ERROR;
}

#endif


#if (NXT_HAVE_MEMFD_CREATE)

/*
 * The size check in nxt_port_queue_mmap() (src/nxt_port.c) refuses only an
 * object shorter than the queue, and both edges of that rule are load
 * bearing.
 *
 * An object of exactly sizeof(nxt_port_queue_t) is what both producers ask
 * for -- nxt_shm_open() in the runtime and nxt_unit_shm_open() in libunit
 * -- so the comparison has to be "<": a "<=" would refuse every queue.
 *
 * A longer object is accepted on purpose.  A shm object is rounded up to a
 * page on some systems and the queue is not a whole number of pages, so
 * tightening the check to equality would refuse every legitimate queue
 * there and stall application port setup.  Only the first
 * sizeof(nxt_port_queue_t) bytes are mapped either way.
 *
 * Both cases touch the last item of the mapping the way
 * nxt_port_queue_send() would.  That probe is not a SIGBUS check: every page
 * of an accepted mapping is at least partially file-backed here, and a
 * partial page at EOF is zero-filled, so no size the helper accepts can
 * fault there.  What it catches is the helper handing back a short or
 * garbage mapping -- and it fixes the shape of the access, so that a future
 * change to what gets mapped is exercised rather than merely returned.  The
 * teeth of these two cases are the NULL checks above it.
 */
static nxt_int_t
nxt_port_ready_test_queue_size(nxt_thread_t *thr, nxt_task_t *task,
    size_t file_size, const char *name)
{
    void                       *mem;
    nxt_fd_t                   fd;
    volatile nxt_port_queue_t  *queue;

    fd = syscall(SYS_memfd_create, "nxt_port_ready_test", MFD_CLOEXEC);
    if (fd == -1) {
        nxt_log_alert(thr->log, "port ready test failed to create the queue");
        return NXT_ERROR;
    }

    if (ftruncate(fd, file_size) == -1) {
        nxt_log_alert(thr->log, "port ready test failed to size the queue");
        (void) close(fd);
        return NXT_ERROR;
    }

    mem = nxt_port_queue_mmap(task, fd, sizeof(nxt_port_queue_t));

    /* The mapping does not keep the descriptor. */
    (void) close(fd);

    if (mem == NULL) {
        nxt_log_alert(thr->log, "port ready test: %s queue was refused", name);
        return NXT_ERROR;
    }

    queue = mem;
    queue->items[NXT_PORT_QUEUE_SIZE - 1].size = 0;

    nxt_mem_munmap(mem, sizeof(nxt_port_queue_t));

    return NXT_OK;
}


static nxt_int_t
nxt_port_ready_test_queue_sizes(nxt_thread_t *thr, nxt_task_t *task)
{
    size_t  rounded;

    if (nxt_slow_path(nxt_port_ready_test_queue_size(thr, task,
                                                     sizeof(nxt_port_queue_t),
                                                     "an exact-size")
                      != NXT_OK))
    {
        return NXT_ERROR;
    }

    rounded = nxt_align_size(sizeof(nxt_port_queue_t), nxt_pagesize);

    return nxt_port_ready_test_queue_size(thr, task, rounded,
                                          "a page-rounded");
}


/*
 * Hand the handler a mappable descriptor and check that the port takes it
 * over: the queue is installed, whatever the port held before is released,
 * and the second descriptor of the message is closed.
 */
static nxt_int_t
nxt_port_ready_test_queue(nxt_thread_t *thr, nxt_task_t *task,
    nxt_port_recv_msg_t *msg, nxt_port_t *port, const char *name)
{
    void      *prev_queue;
    nxt_fd_t  fd, spare, prev_fd;

    /*
     * The syscall form, as nxt_unit_shm_open() and nxt_unit_port_recv_test.c
     * use: auto/shmem probes SYS_memfd_create, so a libc without the wrapper
     * still defines NXT_HAVE_MEMFD_CREATE and this file has to link.
     */
    fd = syscall(SYS_memfd_create, "nxt_port_ready_test", MFD_CLOEXEC);
    spare = open("/dev/null", O_RDONLY);

    if (fd == -1 || spare == -1) {
        nxt_log_alert(thr->log, "port ready test failed to create the queue");
        goto fail;
    }

    if (ftruncate(fd, sizeof(nxt_port_queue_t)) == -1) {
        nxt_log_alert(thr->log, "port ready test failed to size the queue");
        goto fail;
    }

    prev_fd = port->queue_fd;
    prev_queue = port->queue;

    msg->fd[0] = fd;
    msg->fd[1] = spare;

    nxt_port_process_ready_handler(task, msg);

    if (port->queue_fd != fd || port->queue == NULL
        || port->queue == MAP_FAILED)
    {
        nxt_log_alert(thr->log, "port ready test: %s did not install the "
                      "queue", name);
        return NXT_ERROR;
    }

    if (msg->fd[0] != -1 || msg->fd[1] != -1) {
        nxt_log_alert(thr->log, "port ready test: %s left fds in the message",
                      name);
        return NXT_ERROR;
    }

    if (nxt_test_fd_is_open(spare)) {
        nxt_log_alert(thr->log, "port ready test: %s leaked the spare "
                      "descriptor", name);
        return NXT_ERROR;
    }

    if (prev_queue != NULL && nxt_test_fd_is_open(prev_fd)) {
        nxt_log_alert(thr->log, "port ready test: %s did not release the "
                      "previous queue", name);
        return NXT_ERROR;
    }

    return NXT_OK;

fail:

    if (fd != -1) {
        (void) close(fd);
    }

    if (spare != -1) {
        (void) close(spare);
    }

    return NXT_ERROR;
}


/*
 * Hand the handler a descriptor too short for the queue.  mmap() succeeds
 * on it, so nothing fails until the first access past the object's last
 * page, which raises SIGBUS in the process that mapped it -- main or the
 * prototype.  The handler has to refuse the descriptor and keep the queue
 * it already had.
 */
static nxt_int_t
nxt_port_ready_test_short_queue(nxt_thread_t *thr, nxt_task_t *task,
    nxt_port_recv_msg_t *msg, nxt_port_t *port)
{
    void                       *prev_queue;
    nxt_fd_t                   fd, prev_fd;
    volatile nxt_port_queue_t  *queue;

    fd = syscall(SYS_memfd_create, "nxt_port_ready_test", MFD_CLOEXEC);
    if (fd == -1) {
        nxt_log_alert(thr->log, "port ready test failed to create the queue");
        return NXT_ERROR;
    }

    /*
     * One page: mmap() of the whole queue over it succeeds, and every byte
     * beyond it faults.
     */
    if (ftruncate(fd, nxt_pagesize) == -1) {
        nxt_log_alert(thr->log, "port ready test failed to size the queue");
        (void) close(fd);
        return NXT_ERROR;
    }

    prev_fd = port->queue_fd;
    prev_queue = port->queue;

    msg->fd[0] = fd;
    msg->fd[1] = -1;

    nxt_port_test_broadcasts = 0;

    nxt_port_process_ready_handler(task, msg);

    /*
     * The positive half of the broadcast assertion in the queueless case:
     * refusing a replacement is not a failed start, so this message still
     * reaches the announcement.  Without this, "not broadcast" there would
     * pass on a handler that never broadcasts at all.
     */
    if (nxt_port_test_broadcasts == 0) {
        nxt_log_alert(thr->log, "port ready test: a kept queue was not "
                      "broadcast");
        return NXT_ERROR;
    }

    if (port->queue != prev_queue || port->queue_fd != prev_fd) {
        nxt_log_alert(thr->log, "port ready test: short queue replaced the "
                      "installed one");
        return NXT_ERROR;
    }

    if (msg->fd[0] != -1 || nxt_test_fd_is_open(fd)) {
        nxt_log_alert(thr->log, "port ready test: short queue leaked its "
                      "descriptor");
        return NXT_ERROR;
    }

    /*
     * Touch the last item of the queue the port holds, the way
     * nxt_port_queue_send() would, to prove the mapping the port kept is
     * backed all the way to its end.  The check above already catches a
     * handler that installs the short mapping, and catches it before this
     * access, which on such a handler takes SIGBUS and kills the test
     * binary -- verified by moving this access ahead of the check.
     */
    queue = port->queue;
    queue->items[NXT_PORT_QUEUE_SIZE - 1].size = 0;

    return NXT_OK;
}

/*
 * The same wedge reached without any mmap failure: an authenticated
 * PROCESS_READY for an application worker that carries no descriptor at all.
 *
 * At the receiver's RLIMIT_NOFILE the kernel delivers the payload and the
 * SCM_CREDENTIALS while discarding SCM_RIGHTS and setting MSG_CTRUNC, which
 * nothing in the receive path inspects -- so the handler sees a message that
 * passes the sender gate with fd[0] == -1.  Only libunit attaches a queue to
 * PROCESS_READY and it always does, so for an NXT_PROCESS_APP port this can
 * never be legitimate; the core processes that do send fd -1 announce to main
 * and are not APP.
 *
 * The fd is injected directly rather than by exhausting descriptors: the
 * kernel path is the motivation, and reproducing it would make the test
 * depend on the receiver's rlimit rather than on the handler's decision.
 */
static nxt_int_t
nxt_port_ready_test_no_queue_fd(nxt_thread_t *thr, nxt_task_t *task,
    nxt_port_recv_msg_t *msg, nxt_process_t *process, nxt_port_t *port)
{
    int    status;
    pid_t  child, reaped;

    if (nxt_slow_path(port->queue != NULL
                      || port->type != NXT_PROCESS_APP))
    {
        nxt_log_alert(thr->log, "port ready test: the no-queue-fd case needs "
                      "an app port with no queue");
        return NXT_ERROR;
    }

    child = fork();
    if (child == -1) {
        nxt_log_alert(thr->log, "port ready test failed to fork the kill "
                      "target");
        return NXT_ERROR;
    }

    if (child == 0) {
        for ( ;; ) {
            pause();
        }

        _exit(0);
    }

    process->isolated_pid = child;
    process->start_failed = 0;
    process->state = NXT_PROCESS_STATE_CREATING;

#if (NXT_USE_CMSG_PID)
    msg->cmsg_pid = child;
#endif

    /* What a truncated control block leaves behind. */
    msg->fd[0] = -1;
    msg->fd[1] = -1;

    nxt_port_test_broadcasts = 0;

    nxt_port_process_ready_handler(task, msg);

#if (NXT_USE_CMSG_PID)

    if (nxt_port_test_broadcasts != 0 || port->queue != NULL) {
        nxt_log_alert(thr->log, "port ready test: a READY with no queue "
                      "descriptor was broadcast anyway");
        goto fail;
    }

    if (process->state == NXT_PROCESS_STATE_READY || !process->start_failed) {
        nxt_log_alert(thr->log, "port ready test: a READY with no queue "
                      "descriptor still marked the process ready");
        goto fail;
    }

    if (waitpid(child, &status, 0) != child) {
        nxt_log_alert(thr->log, "port ready test failed to reap the kill "
                      "target");
        return NXT_ERROR;
    }

    if (!WIFSIGNALED(status) || WTERMSIG(status) != SIGKILL) {
        nxt_log_alert(thr->log, "port ready test: the worker that announced "
                      "no queue did not die of SIGKILL (status %d)", status);
        return NXT_ERROR;
    }

#else

    if (process->state != NXT_PROCESS_STATE_READY) {
        nxt_log_alert(thr->log, "port ready test: a platform with no sender "
                      "credential did not keep the announcing behaviour");
        goto fail;
    }

    (void) kill(child, SIGKILL);

    if (waitpid(child, &status, 0) != child) {
        nxt_log_alert(thr->log, "port ready test failed to reap the kill "
                      "target");
        return NXT_ERROR;
    }

#endif

    (void) reaped;

    return NXT_OK;

fail:

    (void) kill(child, SIGKILL);
    (void) waitpid(child, &status, 0);

    return NXT_ERROR;
}


/*
 * Issue #231: a first PROCESS_READY whose queue cannot be mapped.
 *
 * This is a different arm from nxt_port_ready_test_short_queue() above,
 * and the distinction is the whole point.  That case runs after a queue
 * has been installed, so the handler keeps the working mapping and the
 * process stays ready -- refusing a replacement is not a failed start.
 * Here the port has no queue at all, so there is nothing to fall back to:
 * the worker is unreachable on this port forever, and the start has to
 * fail rather than be marked ready.
 *
 * The kill target is a real forked child, never nxt_pid + N.  The suite
 * runs as root in CI, so a made-up pid is a live process on the machine;
 * only the pid fork() returned is known to be ours to signal.
 */
static nxt_int_t
nxt_port_ready_test_queueless(nxt_thread_t *thr, nxt_task_t *task,
    nxt_port_recv_msg_t *msg, nxt_process_t *process, nxt_port_t *port)
{
    int        status;
    pid_t      child, reaped;
    nxt_fd_t   fd;
    nxt_uint_t i;

    if (nxt_slow_path(port->queue != NULL)) {
        nxt_log_alert(thr->log, "port ready test: the queueless case needs a "
                      "port with no queue");
        return NXT_ERROR;
    }

    /*
     * A child that only waits to be killed.  _exit() rather than return so
     * that a child which somehow escapes pause() cannot run the rest of the
     * test suite as a second process.
     */
    child = fork();
    if (child == -1) {
        nxt_log_alert(thr->log, "port ready test failed to fork the kill "
                      "target");
        return NXT_ERROR;
    }

    if (child == 0) {
        for ( ;; ) {
            pause();
        }

        _exit(0);
    }

    process->isolated_pid = child;

#if (NXT_USE_CMSG_PID)
    /* The sender gate compares against isolated_pid, which is now the child. */
    msg->cmsg_pid = child;
#endif

    fd = syscall(SYS_memfd_create, "nxt_port_ready_test", MFD_CLOEXEC);
    if (fd == -1) {
        nxt_log_alert(thr->log, "port ready test failed to create the queue");
        goto fail;
    }

    /* One page: every byte past it faults, so the mapping must be refused. */
    if (ftruncate(fd, nxt_pagesize) == -1) {
        nxt_log_alert(thr->log, "port ready test failed to size the queue");
        (void) close(fd);
        goto fail;
    }

    msg->fd[0] = fd;
    msg->fd[1] = -1;

    nxt_port_test_broadcasts = 0;

    nxt_port_process_ready_handler(task, msg);

    if (msg->fd[0] != -1 || nxt_test_fd_is_open(fd)) {
        nxt_log_alert(thr->log, "port ready test: the refused queue leaked "
                      "its descriptor");
        goto fail;
    }

    if (port->queue != NULL || port->queue_fd != -1) {
        nxt_log_alert(thr->log, "port ready test: a refused queue was "
                      "installed anyway");
        goto fail;
    }

#if (NXT_USE_CMSG_PID)

    /*
     * Never announce a port nothing can be delivered on: every peer would
     * hold the same unreachable copy, and a QUIT could never arrive.  The
     * kept-queue case above is what stops this passing vacuously.
     */
    if (nxt_port_test_broadcasts != 0) {
        nxt_log_alert(thr->log, "port ready test: a refused queue was "
                      "broadcast anyway");
        goto fail;
    }

    /*
     * Not ready: nothing about this worker ever became usable, and the
     * prototype's SIGCHLD notifies the others for any state but CREATING,
     * so leaving it at CREATED still reaches the start's failure.
     */
    if (process->state == NXT_PROCESS_STATE_READY) {
        nxt_log_alert(thr->log, "port ready test: a refused queue still "
                      "marked the process ready");
        goto fail;
    }

    if (!process->start_failed) {
        nxt_log_alert(thr->log, "port ready test: a refused queue did not "
                      "mark the start as failed");
        goto fail;
    }

    /*
     * The fixture enters at CREATING, as a worker whose WHOAMI has not been
     * handled yet would.  Killing it while it is still CREATING would leave
     * the prototype's SIGCHLD silent (nxt_application.c:907) and the start
     * pending -- the wedge, reached by a different road.
     */
    if (process->state != NXT_PROCESS_STATE_CREATED) {
        nxt_log_alert(thr->log, "port ready test: a refused queue left the "
                      "process at CREATING, so nothing will notify its death");
        goto fail;
    }

    /*
     * Polled rather than blocking: a handler that never signalled would
     * otherwise hang the suite instead of failing it.
     */
    for (i = 0; i < 100; i++) {
        reaped = waitpid(child, &status, WNOHANG);

        if (reaped == child) {
            break;
        }

        if (reaped == -1) {
            nxt_log_alert(thr->log, "port ready test: waitpid() failed %E",
                          nxt_errno);
            goto fail;
        }

        nxt_nanosleep(10 * 1000000);   /* 10ms, so at most a second. */
    }

    if (reaped != child) {
        nxt_log_alert(thr->log, "port ready test: the process whose queue "
                      "was refused was not killed");
        goto fail;
    }

    if (!WIFSIGNALED(status) || WTERMSIG(status) != SIGKILL) {
        nxt_log_alert(thr->log, "port ready test: the killed process did not "
                      "die of SIGKILL (status %d)", status);
        return NXT_ERROR;
    }

    /*
     * The latch, tested for what it is actually for.  A retransmitted
     * PROCESS_READY must not signal a second time: the first pid has been
     * reaped and may by now name an unrelated process.  Pointing
     * isolated_pid at a second, live child makes that concrete -- without
     * the latch the handler re-enters the failure arm and kills it, so the
     * child's survival is the assertion.  Re-checking the first pid would
     * prove nothing, since it is already dead.
     */
    child = fork();
    if (child == -1) {
        nxt_log_alert(thr->log, "port ready test failed to fork the second "
                      "kill target");
        return NXT_ERROR;
    }

    if (child == 0) {
        for ( ;; ) {
            pause();
        }

        _exit(0);
    }

    process->isolated_pid = child;
    msg->cmsg_pid = child;

    fd = syscall(SYS_memfd_create, "nxt_port_ready_test", MFD_CLOEXEC);
    if (fd == -1 || ftruncate(fd, nxt_pagesize) == -1) {
        nxt_log_alert(thr->log, "port ready test failed to re-create the "
                      "queue");
        if (fd != -1) {
            (void) close(fd);
        }
        goto fail;
    }

    msg->fd[0] = fd;
    msg->fd[1] = -1;

    nxt_port_process_ready_handler(task, msg);

    if (msg->fd[0] != -1 || nxt_test_fd_is_open(fd)) {
        nxt_log_alert(thr->log, "port ready test: the retransmitted READY "
                      "leaked its descriptor");
        goto fail;
    }

    if (process->state == NXT_PROCESS_STATE_READY) {
        nxt_log_alert(thr->log, "port ready test: the retransmitted READY "
                      "marked the process ready");
        goto fail;
    }

    /*
     * Still running: the latch refused the arm before it reached the kill.
     *
     * SIGKILL is delivered asynchronously, so a single WNOHANG poll here
     * would race a handler that did signal and read as "survived" -- the
     * assertion has to give a kill time to land before concluding none
     * happened.  Verified by removing the latch check: without this window
     * the mutation passes, with it the child is reaped and the test fails.
     */
    for (i = 0; i < 20; i++) {
        reaped = waitpid(child, &status, WNOHANG);

        if (reaped != 0) {
            nxt_log_alert(thr->log, "port ready test: a retransmitted READY "
                          "killed again");
            return NXT_ERROR;
        }

        nxt_nanosleep(10 * 1000000);   /* 10ms, so 200ms in total. */
    }

    (void) kill(child, SIGKILL);
    (void) waitpid(child, &status, 0);

#else

    /*
     * With no kernel-validated sender pid the start cannot be failed
     * safely, so the handler keeps the pre-#231 behaviour and announces the
     * process on a port that cannot be reached.  Asserting that here is what
     * keeps the guard honest: a change that quietly enabled the destructive
     * arm on an unauthenticated platform fails this.
     */
    (void) i;
    (void) reaped;

    if (process->state != NXT_PROCESS_STATE_READY
        || nxt_port_test_broadcasts == 0)
    {
        nxt_log_alert(thr->log, "port ready test: a platform with no sender "
                      "credential did not keep the announcing behaviour");
        goto fail;
    }

    if (process->start_failed) {
        nxt_log_alert(thr->log, "port ready test: a platform with no sender "
                      "credential latched a failed start");
        goto fail;
    }

    /* Nothing signalled it, so the child is ours to clean up. */
    (void) kill(child, SIGKILL);

    if (waitpid(child, &status, 0) != child) {
        nxt_log_alert(thr->log, "port ready test failed to reap the kill "
                      "target");
        return NXT_ERROR;
    }

#endif

    return NXT_OK;

fail:

    (void) kill(child, SIGKILL);
    (void) waitpid(child, &status, 0);

    return NXT_ERROR;
}

#endif


/*
 * Require that the announcement the handler just made is on the router's
 * port and carries "expect" as its stream, then drain both peer ports so the
 * next case starts from empty queues.
 *
 * The stream is what these cases are about: it is the number the router
 * matches against its registered start RPCs, so announcing the wrong one
 * answers nobody while looking, from every other angle, like a success.
 *
 * "expect" may be NXT_PORT_READY_TEST_NO_MSG to require that the router was
 * not announced to at all, or NXT_PORT_READY_TEST_ANY to make no
 * requirement and only report, through *got, whether it was -- which is what
 * the mixed-outcome case below needs, since which of the two peers a single
 * armed allocation failure lands on is hash order, not something this test
 * fixes.
 */

#define NXT_PORT_READY_TEST_NO_MSG  ((uint32_t) -1)
#define NXT_PORT_READY_TEST_ANY     ((uint32_t) -2)

static nxt_int_t
nxt_port_ready_test_announced(nxt_thread_t *thr, nxt_task_t *task,
    nxt_port_t *router_port, nxt_port_t *other_port, uint32_t expect,
    nxt_bool_t *got, const char *name)
{
    nxt_int_t            ret;
    nxt_uint_t           n;
    nxt_queue_link_t     *link;
    nxt_port_send_msg_t  *sent;

    ret = NXT_OK;
    sent = NULL;
    n = 0;

    for (link = nxt_queue_first(&router_port->messages);
         link != nxt_queue_tail(&router_port->messages);
         link = nxt_queue_next(link))
    {
        n++;
        sent = nxt_queue_link_data(link, nxt_port_send_msg_t, link);
    }

    if (got != NULL) {
        *got = (n != 0);
    }

    if (expect == NXT_PORT_READY_TEST_ANY) {
        /* Reported, not required. */

    } else if (expect == NXT_PORT_READY_TEST_NO_MSG) {
        if (nxt_slow_path(n != 0)) {
            nxt_log_alert(thr->log, "port ready test: %s announced the port "
                          "to the router anyway", name);
            ret = NXT_ERROR;
        }

    } else if (nxt_slow_path(n != 1)) {
        nxt_log_alert(thr->log, "port ready test: %s left %ui announcements "
                      "on the router port (expected 1)", name, n);
        ret = NXT_ERROR;

    } else if (nxt_slow_path(sent->port_msg.stream != expect)) {
        nxt_log_alert(thr->log, "port ready test: %s announced the port on "
                      "stream #%uD, but the start it answers is stream #%uD "
                      "-- the router matches its registrations on that "
                      "number, so this answers nobody", name,
                      sent->port_msg.stream, expect);
        ret = NXT_ERROR;
    }

    nxt_port_test_run_error_handler(task, router_port);

    if (other_port != NULL) {
        nxt_port_test_run_error_handler(task, other_port);
    }

    return ret;
}


#if (NXT_USE_CMSG_PID)

/*
 * The router refuses the port of the process, whose start stream is already
 * cleared.  "child" is the process that has to be killed for it.
 */
static nxt_int_t
nxt_port_ready_test_refused(nxt_thread_t *thr, nxt_task_t *task,
    nxt_process_t *process, nxt_port_t *router_port, nxt_port_t *main_port,
    uint32_t stream, pid_t child)
{
    int                  status;
    nxt_buf_t            buf;
    nxt_pid_t            pid;
    nxt_port_recv_msg_t  msg;

    pid = process->pid;

    nxt_memzero(&buf, sizeof(nxt_buf_t));
    buf.mem.pos = (u_char *) &pid;
    buf.mem.free = buf.mem.pos + sizeof(nxt_pid_t);

    nxt_memzero(&msg, sizeof(nxt_port_recv_msg_t));
    msg.port_msg.stream = stream;
    msg.fd[0] = -1;
    msg.fd[1] = -1;
    msg.buf = &buf;

    /* Another process cannot do it. */

    msg.cmsg_pid = router_port->pid + 1;

    nxt_port_new_port_refused_handler(task, &msg);

    if (process->start_failed || process->stream != 0) {
        nxt_log_alert(thr->log, "port ready test: a foreign refusal failed "
                      "the start");
        return NXT_ERROR;
    }

    /* The process has already gone: the router gets the error. */

    msg.cmsg_pid = router_port->pid;
    pid = process->pid + 100;

    nxt_port_new_port_refused_handler(task, &msg);

    if (nxt_port_ready_test_announced(thr, task, router_port, main_port,
                                      stream, NULL, "a refusal for a process "
                                      "that is gone")
        != NXT_OK)
    {
        return NXT_ERROR;
    }

    /* The same, and a new process, announced as well, has its pid. */

    pid = process->pid;
    process->announced_stream = stream + 1;

    nxt_port_new_port_refused_handler(task, &msg);

    if (process->start_failed || process->stream != 0) {
        nxt_log_alert(thr->log, "port ready test: a refusal failed the start "
                      "of a new process with the same pid");
        return NXT_ERROR;
    }

    if (nxt_port_ready_test_announced(thr, task, router_port, main_port,
                                      stream, NULL, "a refusal for a reused "
                                      "pid")
        != NXT_OK)
    {
        return NXT_ERROR;
    }

    /* It has exited, but its structure is still here. */

    process->announced_stream = stream;

    nxt_port_remove_notify_others(task, process);

    (void) nxt_port_ready_test_announced(thr, task, router_port, main_port,
                                         NXT_PORT_READY_TEST_ANY, NULL,
                                         "an exit");

    nxt_port_new_port_refused_handler(task, &msg);

    if (process->start_failed || process->stream != 0) {
        nxt_log_alert(thr->log, "port ready test: a refusal failed the start "
                      "of a process that has exited");
        return NXT_ERROR;
    }

    if (nxt_port_ready_test_announced(thr, task, router_port, main_port,
                                      stream, NULL, "a refusal for a process "
                                      "that has exited")
        != NXT_OK)
    {
        return NXT_ERROR;
    }

    process->announced_stream = stream;

    nxt_port_new_port_refused_handler(task, &msg);

    if (!process->start_failed || process->stream != stream) {
        nxt_log_alert(thr->log, "port ready test: a refused port did not "
                      "fail the start");
        return NXT_ERROR;
    }

    if (waitpid(child, &status, 0) != child
        || !WIFSIGNALED(status) || WTERMSIG(status) != SIGKILL)
    {
        nxt_log_alert(thr->log, "port ready test: the process of a refused "
                      "port was not killed");
        return NXT_ERROR;
    }

    return NXT_OK;
}


static void
nxt_port_ready_test_rpc_handler(nxt_task_t *task, nxt_port_recv_msg_t *msg,
    void *data)
{
    nxt_uint_t  *errors = data;

    if (msg->port_msg.type == _NXT_PORT_MSG_RPC_ERROR
        && msg->size == 0 && msg->cancelled == 0 && msg->port_msg.mmap == 0)
    {
        (*errors)++;
    }
}


/*
 * The router cannot send a refusal: the start ends with an error.  There is no
 * memory, or the router has closed the port.
 */

static nxt_int_t
nxt_port_ready_test_refuse(nxt_thread_t *thr, nxt_task_t *task,
    nxt_port_t *router_port, nxt_port_t *main_port, nxt_bool_t closed)
{
    nxt_fd_t                 fd;
    nxt_buf_t                buf;
    nxt_int_t                ret;
    nxt_uint_t               errors;
    nxt_port_recv_msg_t      msg;
    nxt_port_msg_new_port_t  new_port_msg;

    errors = 0;

    nxt_memzero(&new_port_msg, sizeof(nxt_port_msg_new_port_t));
    new_port_msg.pid = main_port->pid + 100;
    new_port_msg.type = NXT_PROCESS_APP;

    nxt_memzero(&buf, sizeof(nxt_buf_t));
    buf.mem.pos = (u_char *) &new_port_msg;
    buf.mem.free = buf.mem.pos + sizeof(nxt_port_msg_new_port_t);

    /* A message with truncated control data has no size yet. */
    nxt_memset(&msg, 0xAA, sizeof(nxt_port_recv_msg_t));
    nxt_memzero(&msg.port_msg, sizeof(nxt_port_msg_t));
    msg.port = router_port;
    msg.port_msg.type = _NXT_PORT_MSG_NEW_PORT;
    msg.fd[0] = -1;
    msg.fd[1] = -1;
    msg.buf = &buf;

    /* An RPC needs a port that can be read.  Nothing reads this one. */
    router_port->pair[0] = 0;

    msg.port_msg.stream = nxt_port_rpc_register_handler(task, router_port,
                                              nxt_port_ready_test_rpc_handler,
                                              nxt_port_ready_test_rpc_handler,
                                              -1, &errors);

    router_port->pair[0] = -1;

    if (msg.port_msg.stream == 0) {
        return NXT_ERROR;
    }

    (void) nxt_port_hash_add(&thr->runtime->ports, main_port);

    fd = main_port->pair[1];

    if (closed) {
        main_port->pair[1] = -1;

    } else {
        nxt_port_test_msg_alloc_failures(1);
    }

    /* A sender that is not main or a prototype ends nothing. */

    (void) nxt_port_hash_add(&thr->runtime->ports, router_port);

    msg.cmsg_pid = router_port->pid;
    ret = nxt_port_refuse_new_port(task, &msg);

    (void) nxt_port_hash_remove(&thr->runtime->ports, router_port);

    if (ret != NXT_ERROR || errors != 0) {
        nxt_log_alert(thr->log, "port ready test: a forged port ended a "
                      "start");
        ret = NXT_ERROR;
        goto done;
    }

    msg.cmsg_pid = main_port->pid;
    ret = nxt_port_refuse_new_port(task, &msg);

    if (ret != NXT_OK || errors != 1
        || !nxt_queue_is_empty(&main_port->messages))
    {
        nxt_log_alert(thr->log, "port ready test: a refusal that was not "
                      "sent%s did not end the start",
                      closed ? " to a closed port" : "");
        ret = NXT_ERROR;
    }

done:

    main_port->pair[1] = fd;
    nxt_port_test_msg_alloc_failures(0);
    (void) nxt_port_hash_remove(&thr->runtime->ports, main_port);
    nxt_port_rpc_cancel(task, router_port, msg.port_msg.stream);

    return ret;
}

#endif


/*
 * Issue #271: process->stream is the start RPC the initiator armed, and the
 * handler has to retire it exactly when that RPC has been answered -- which
 * is when the NEW_PORT announcement carrying the stream has gone out, not
 * when the READY state has been set.
 *
 * The two are not the same moment.  The state is set first and the
 * announcement is written afterwards, so a READY whose announcement fails
 * leaves the initiator with no reply at all; the only thing that can still
 * fail its RPC is the stream in the REMOVE_PID this process's death will
 * send (src/nxt_router.c:1148-1153).  Clearing on the state -- which is
 * what nxt_main_process_sigchld_handler() used to do -- throws that away.
 * Keeping it forever is the other error the issue names: stream numbers come
 * from one counter that every request draws on, so after a wrap an ordinary
 * exit retires somebody else's live RPC.
 *
 * The fixture is a process announcing itself with no queue descriptor, on a
 * prototype port: that is a real shape (only libunit attaches a queue, and
 * the core processes that announce to main do not), and it keeps the
 * announcement free of descriptors, so the peer's queued message can be
 * drained without closing a descriptor another port owns.
 *
 * The peer is a router, because nxt_proc_send_matrix[] pairs ROUTER with
 * PROTOTYPE; without a peer the announcement would have nothing to fail on
 * and both cases would pass vacuously.  Its port has no socket and is not
 * write-ready, so nxt_port_socket_write2() queues rather than writes, and
 * nxt_port_test_msg_alloc_failures() can fail that queueing on demand.
 */
static nxt_int_t
nxt_port_ready_test_stream(nxt_thread_t *thr, nxt_task_t *task,
    nxt_runtime_t *rt, nxt_mp_t *mp)
{
    pid_t                child;
    uint32_t             stream;
    nxt_int_t            ret;
    nxt_bool_t           router_got_it;
    nxt_port_t           *proto_port, *router_port, *main_port;
    nxt_process_t        *proto, *router, *mainp;
    nxt_event_engine_t   engine, *saved_engine;
    nxt_port_recv_msg_t  msg;
#if (NXT_USE_CMSG_PID)
    nxt_fd_t             fd;
    nxt_port_t           new_router;
#endif

    ret = NXT_ERROR;
    proto_port = NULL;
    router_port = NULL;
    main_port = NULL;
    stream = 0x21212121;

    proto = nxt_mp_zalloc(mp, sizeof(nxt_process_t));
    router = nxt_mp_zalloc(mp, sizeof(nxt_process_t));
    mainp = nxt_mp_zalloc(mp, sizeof(nxt_process_t));

    if (nxt_slow_path(proto == NULL || router == NULL || mainp == NULL)) {
        return NXT_ERROR;
    }

    /*
     * The handler kills a process that it cannot announce, so isolated_pid
     * has to be a child.  It is reaped only at the end, and until then no
     * other process can get its pid.
     */
    child = fork();
    if (child == -1) {
        nxt_log_alert(thr->log, "port ready test failed to fork the kill "
                      "target");
        return NXT_ERROR;
    }

    if (child == 0) {
        for ( ;; ) {
            pause();
        }

        _exit(0);
    }

    proto->pid = nxt_pid + 7;
    proto->isolated_pid = child;
    proto->state = NXT_PROCESS_STATE_CREATING;
    proto->stream = stream;
    nxt_queue_init(&proto->ports);

    nxt_runtime_process_add(task, proto);

    proto_port = nxt_port_new(task, 0, proto->pid, NXT_PROCESS_PROTOTYPE);
    if (nxt_slow_path(proto_port == NULL)) {
        /* proto is in rt->processes already: take it out on the way. */
        goto done;
    }

    proto_port->pair[0] = -1;
    proto_port->pair[1] = -1;
    proto_port->socket.fd = -1;

    /* The fixture's own hold on the record, as main's would be. */
    proto->use_count = 1;

    nxt_process_port_add(task, proto, proto_port);

    /*
     * A second peer, of main's type.  nxt_proc_send_matrix[] pairs MAIN with
     * everything, so the prototype announcing a child writes to main as well
     * as to the router -- and only the router's write is evidence about the
     * start.  Without this peer the two rules ("every peer succeeded" and
     * "the router succeeded") cannot be told apart.
     */
    mainp->pid = nxt_pid + 10;
    mainp->isolated_pid = nxt_pid + 10;
    mainp->state = NXT_PROCESS_STATE_READY;
    nxt_queue_init(&mainp->ports);

    nxt_runtime_process_add(task, mainp);

    main_port = nxt_port_new(task, 0, mainp->pid, NXT_PROCESS_MAIN);
    if (nxt_slow_path(main_port == NULL)) {
        goto done;
    }

    /* An open port.  Nothing is written to it: the messages are queued. */
    main_port->pair[0] = -1;
    main_port->pair[1] = dup(0);
    main_port->socket.fd = -1;

    /* The fixture's own hold on the record, as main's would be. */
    mainp->use_count = 1;

    nxt_process_port_add(task, mainp, main_port);

    router->pid = nxt_pid + 9;
    router->isolated_pid = nxt_pid + 9;
    router->state = NXT_PROCESS_STATE_READY;
    nxt_queue_init(&router->ports);

    nxt_runtime_process_add(task, router);

    router_port = nxt_port_new(task, 0, router->pid, NXT_PROCESS_ROUTER);
    if (nxt_slow_path(router_port == NULL)) {
        goto done;
    }

    router_port->pair[0] = -1;
    router_port->pair[1] = dup(0);
    router_port->socket.fd = -1;

    /* The fixture's own hold on the record, as main's would be. */
    router->use_count = 1;

    nxt_process_port_add(task, router, router_port);

    if (nxt_slow_path(main_port->pair[1] == -1
                      || router_port->pair[1] == -1))
    {
        nxt_log_alert(thr->log, "port ready test failed to open a descriptor");
        goto done;
    }

    /*
     * An engine only for the announcement: nxt_port_send_port() allocates
     * its buffer from task->thread->engine->mem_pool, and the queued message
     * is completed on the engine's work queue.  The rest of this file needs
     * none, so it is installed and taken away again here.
     */
    nxt_memzero(&engine, sizeof(engine));
    nxt_work_queue_cache_create(&engine.work_queue_cache, 1024);
    engine.fast_work_queue.cache = &engine.work_queue_cache;
    nxt_work_queue_name(&engine.fast_work_queue, "fast");
    engine.mem_pool = mp;

    saved_engine = thr->engine;
    thr->engine = &engine;
    rt->main_engine = &engine;

    nxt_memzero(&msg, sizeof(nxt_port_recv_msg_t));

    msg.port_msg.pid = proto->pid;
    msg.port_msg.stream = stream;
    msg.fd[0] = -1;
    msg.fd[1] = -1;
#if (NXT_USE_CMSG_PID)
    msg.cmsg_pid = proto->isolated_pid;
#endif

    /*
     * The announcement cannot be queued.  The process is ready as far as the
     * state goes, and the initiator has still not been told anything, so the
     * stream has to survive -- it is the only thing that will fail that RPC
     * when this process dies.
     */
    rt->port_by_type[NXT_PROCESS_ROUTER] = router_port;
    nxt_port_test_msg_alloc_failures(2);

    nxt_port_process_ready_handler(task, &msg);

    nxt_port_test_msg_alloc_failures(0);
    rt->port_by_type[NXT_PROCESS_ROUTER] = NULL;

    if (nxt_slow_path(nxt_port_ready_test_announced(thr, task, router_port,
                                                    main_port,
                                                    NXT_PORT_READY_TEST_NO_MSG,
                                                    NULL,
                                                    "an announcement whose "
                                                    "allocation was made to "
                                                    "fail")
                      != NXT_OK))
    {
        goto drain;
    }

    if (nxt_slow_path(proto->state != NXT_PROCESS_STATE_READY)) {
        nxt_log_alert(thr->log, "port ready test: a queueless prototype was "
                      "not marked ready");
        goto drain;
    }

    if (nxt_slow_path(proto->stream != stream)) {
        nxt_log_alert(thr->log, "port ready test: the start stream was "
                      "cleared although the announcement never went out, so "
                      "nothing is left to fail that RPC");
        goto drain;
    }

#if (NXT_USE_CMSG_PID)
    if (nxt_slow_path(!proto->start_failed)) {
        nxt_log_alert(thr->log, "port ready test: the announcement never "
                      "went out, and the process was left running");
        goto drain;
    }

    proto->start_failed = 0;
#endif

    /*
     * The same message again, with the announcement allowed through.  Now
     * the initiator has its reply -- nxt_router_new_port_handler() feeds a
     * stream-bearing NEW_PORT to nxt_port_rpc_handler() -- and the stream is
     * spent: keeping it would put it into this process's REMOVE_PID and,
     * once the counter has wrapped, fail an unrelated live RPC.
     */
    nxt_port_process_ready_handler(task, &msg);

    if (nxt_slow_path(nxt_port_ready_test_announced(thr, task, router_port,
                                                    main_port, stream, NULL,
                                                    "a healthy READY")
                      != NXT_OK))
    {
        goto drain;
    }

    if (nxt_slow_path(proto->stream != 0)) {
        nxt_log_alert(thr->log, "port ready test: the start stream survived "
                      "an announcement that answered it, so a later "
                      "REMOVE_PID would fail whatever RPC now holds that "
                      "number");
        goto drain;
    }

    /*
     * A child naming a stream of its own choosing.  The gate above
     * authenticates who sent a PROCESS_READY, not what it says, and the
     * stream field is written by the sender: a child that echoes something
     * other than the stream it was started for -- malformed, or forged by a
     * compromised worker -- must not be able to redirect the answer.
     *
     * The announcement has to carry the stream this process registered when
     * it forked the child, so the router retires the start that is really
     * pending; and clearing is then correct, because that start has been
     * answered.  Taking the wire value instead would announce a number no
     * registration waits on while clearing the one that does -- the start
     * would never be retired by the reply, and the REMOVE_PID fallback would
     * carry nothing.
     */
    proto->stream = stream;
    proto->state = NXT_PROCESS_STATE_CREATING;
    msg.port_msg.stream = 0xdeadbeef;

    nxt_port_process_ready_handler(task, &msg);

    if (nxt_slow_path(nxt_port_ready_test_announced(thr, task, router_port,
                                                    main_port, stream, NULL,
                                                    "a READY naming a foreign "
                                                    "stream")
                      != NXT_OK))
    {
        goto drain;
    }

    if (nxt_slow_path(proto->stream != 0)) {
        nxt_log_alert(thr->log, "port ready test: a READY naming a foreign "
                      "stream did not retire the start that was answered");
        goto drain;
    }

    /*
     * The same with a stream of 0, which is what a truncated or zeroed
     * message carries.  0 is the "no RPC" value everywhere else
     * (nxt_router_remove_pid_handler() returns on it), so a handler that
     * passed the wire value straight through would announce nothing
     * answerable and still count the start as replied to.
     */
    proto->stream = stream;
    proto->state = NXT_PROCESS_STATE_CREATING;
    msg.port_msg.stream = 0;

    nxt_port_process_ready_handler(task, &msg);

    if (nxt_slow_path(nxt_port_ready_test_announced(thr, task, router_port,
                                                    main_port, stream, NULL,
                                                    "a READY naming stream 0")
                      != NXT_OK))
    {
        goto drain;
    }

    if (nxt_slow_path(proto->stream != 0)) {
        nxt_log_alert(thr->log, "port ready test: a READY naming stream 0 did "
                      "not retire the start that was answered");
        goto drain;
    }

    /*
     * One peer's announcement fails and the other's succeeds.  Only the
     * router's is evidence about the start: it owns the registration for
     * every start, whether main or the prototype did the forking, and
     * nxt_router_new_port_handler() retires it on a stream-bearing NEW_PORT.
     * A failure to any other peer is a delivery problem for that peer.
     *
     * One armed allocation failure lands on whichever peer the runtime walks
     * first, and that is the order they were registered in, not the pids:
     * main is added to the fixture before the router above so that the
     * failure falls on main and the router's write goes through.  That is
     * the branch which discriminates the two implementations -- aggregating
     * every peer keeps a stream the router has already retired -- and it is
     * reached on every run; the log line below records which branch was
     * taken, so a future change to the walk order shows up as a note rather
     * than as a test that silently stopped testing anything.
     *
     * The assertion is still written as the rule for both branches, so it
     * cannot fail spuriously if that order does change.  The opposite branch
     * -- the router itself missing out -- is covered deterministically by
     * the failed-announcement case above, which arms a failure for every
     * peer.
     */
    proto->stream = stream;
    proto->state = NXT_PROCESS_STATE_CREATING;
    msg.port_msg.stream = stream;

    nxt_port_test_msg_alloc_failures(1);

    nxt_port_process_ready_handler(task, &msg);

    nxt_port_test_msg_alloc_failures(0);

    router_got_it = 0;

    if (nxt_slow_path(nxt_port_ready_test_announced(thr, task, router_port,
                                                    main_port,
                                                    NXT_PORT_READY_TEST_ANY,
                                                    &router_got_it,
                                                    "a partly failed "
                                                    "announcement")
                      != NXT_OK))
    {
        goto drain;
    }

    nxt_log_error(NXT_LOG_INFO, thr->log, "port ready test: the partly failed "
                  "announcement %s the router",
                  router_got_it ? "reached" : "missed");

    if (nxt_slow_path(router_got_it && proto->stream != 0)) {
        nxt_log_alert(thr->log, "port ready test: the router was announced to "
                      "and retired the start, but the stream was kept because "
                      "another peer's write failed -- after a counter wrap "
                      "that stream fails an unrelated RPC");
        goto drain;
    }

    if (nxt_slow_path(!router_got_it && proto->stream != stream)) {
        nxt_log_alert(thr->log, "port ready test: the router was not "
                      "announced to, so nothing retired the start, yet the "
                      "stream was cleared -- the REMOVE_PID fallback is gone");
        goto drain;
    }

    msg.port_msg.stream = stream;

#if (NXT_USE_CMSG_PID)
    /* The router has exited: the process is left to its QUIT. */

    proto->stream = stream;
    proto->state = NXT_PROCESS_STATE_CREATING;
    proto->start_failed = 0;

    rt->port_by_type[NXT_PROCESS_ROUTER] = router_port;
    router_port->socket.error = NXT_EPIPE;

    nxt_port_test_msg_alloc_failures(2);

    nxt_port_process_ready_handler(task, &msg);

    nxt_port_test_msg_alloc_failures(0);

    router_port->socket.error = 0;
    rt->port_by_type[NXT_PROCESS_ROUTER] = NULL;

    if (proto->start_failed) {
        nxt_log_alert(thr->log, "port ready test: a process was killed because "
                      "the router has exited");
        goto drain;
    }

    /* The same, but the port of the router has been removed already. */

    proto->stream = stream;
    proto->state = NXT_PROCESS_STATE_CREATING;

    nxt_port_test_msg_alloc_failures(2);

    nxt_port_process_ready_handler(task, &msg);

    nxt_port_test_msg_alloc_failures(0);

    if (proto->start_failed) {
        nxt_log_alert(thr->log, "port ready test: a process was killed because "
                      "the port of the router was removed");
        goto drain;
    }

    /* The record of the router that has exited stays beside a new router. */

    proto->stream = stream;
    proto->state = NXT_PROCESS_STATE_CREATING;

    nxt_memzero(&new_router, sizeof(nxt_port_t));
    rt->port_by_type[NXT_PROCESS_ROUTER] = &new_router;

    fd = router_port->pair[1];
    router_port->pair[1] = -1;

    nxt_port_test_msg_alloc_failures(2);

    nxt_port_process_ready_handler(task, &msg);

    nxt_port_test_msg_alloc_failures(0);

    router_port->pair[1] = fd;
    rt->port_by_type[NXT_PROCESS_ROUTER] = NULL;

    if (proto->start_failed) {
        nxt_log_alert(thr->log, "port ready test: a process was killed because "
                      "its port could not be sent to a former router");
        goto drain;
    }

    /* The child of the first case is killed.  A new one for this case. */

    (void) kill(child, SIGKILL);
    (void) waitpid(child, NULL, 0);

    child = fork();
    if (child == -1) {
        nxt_log_alert(thr->log, "port ready test failed to fork the kill "
                      "target");
        goto drain;
    }

    if (child == 0) {
        for ( ;; ) {
            pause();
        }

        _exit(0);
    }

    proto->isolated_pid = child;
    proto->start_failed = 0;
    proto->stream = 0;

    rt->port_by_type[NXT_PROCESS_ROUTER] = router_port;

    ret = nxt_port_ready_test_refused(thr, task, proto, router_port,
                                      main_port, stream, child);

    rt->port_by_type[NXT_PROCESS_ROUTER] = NULL;

    if (ret == NXT_OK) {
        child = -1;

        ret = nxt_port_ready_test_refuse(thr, task, router_port, main_port, 0);
    }

    if (ret == NXT_OK) {
        ret = nxt_port_ready_test_refuse(thr, task, router_port, main_port, 1);
    }
#else
    ret = NXT_OK;
#endif

drain:

    /*
     * A queued message is malloc'd and holds a port reference; the error
     * handler is what releases both, and it has to run while the engine it
     * was queued on is still installed.  The checker above drains after each
     * case; this catches whatever a failed case left behind.
     */
    nxt_port_test_run_error_handler(task, router_port);

    if (main_port != NULL) {
        nxt_port_test_run_error_handler(task, main_port);
    }

    thr->engine = saved_engine;
    rt->main_engine = NULL;

    nxt_work_queue_cache_destroy(&engine.work_queue_cache);

done:

    if (child != -1) {
        (void) kill(child, SIGKILL);
        (void) waitpid(child, NULL, 0);
    }

    /*
     * Each port was paired with its process by nxt_process_port_add(),
     * which took a process reference.  Dropping the port's last reference
     * with nxt_port_use() lets nxt_port_release() unlink it, drop that
     * process reference (2 -> 1, the fixture keeps its own hold) and free
     * the port's own pool (see nxt_port_new()), which the caller's
     * nxt_mp_destroy(mp) cannot reach.  proto/mainp/router come from mp and
     * are freed along with it, but nxt_runtime_process_add() put them in
     * rt->processes, a malloc'd table outside mp, and
     * nxt_runtime_process_remove() is what takes them back out.
     *
     * That add happens for each of the three only partway through the
     * function -- main_port is created before router is registered -- so
     * an early "goto done" can reach here with a process struct that is
     * non-NULL but was never added.  Removing it anyway would trip
     * nxt_runtime_process_remove()'s "process->registered != 0" assert, so
     * ->registered gates each removal alongside the NULL check.
     */
    if (main_port != NULL) {
        nxt_port_close(task, main_port);
        nxt_port_use(task, main_port, -1);
    }

    if (router_port != NULL) {
        nxt_port_close(task, router_port);
        nxt_port_use(task, router_port, -1);
    }

    if (proto_port != NULL) {
        nxt_port_close(task, proto_port);
        nxt_port_use(task, proto_port, -1);
    }

    if (mainp != NULL && mainp->registered) {
        nxt_runtime_process_remove(rt, mainp);
    }

    if (router != NULL && router->registered) {
        nxt_runtime_process_remove(rt, router);
    }

    if (proto != NULL && proto->registered) {
        nxt_runtime_process_remove(rt, proto);
    }

    return ret;
}


nxt_int_t
nxt_port_ready_test(nxt_thread_t *thr)
{
    nxt_mp_t             *mp;
    nxt_pid_t            isolated_pid;
    nxt_task_t           *task;
    nxt_int_t            ret;
    nxt_port_t           *port, *queueless_port, *nofd_port;
    nxt_runtime_t        *rt, *saved_rt;
    nxt_process_t        *process;
#if (NXT_HAVE_MEMFD_CREATE)
    nxt_process_t        *queueless, *nofd;
#endif
    nxt_port_recv_msg_t  msg;

    nxt_thread_time_update(thr);
    nxt_log_error(NXT_LOG_NOTICE, thr->log, "port ready test started");

    task = thr->task;
    task->thread = thr;

#if (NXT_HAVE_MEMFD_CREATE)

    /*
     * The two accepted sizes, ahead of the handler fixtures and calling
     * nxt_port_queue_mmap() directly: nothing is allocated yet, and a
     * failure here names the rule that broke rather than the handler that
     * relied on it.
     */
    if (nxt_slow_path(nxt_port_ready_test_queue_sizes(thr, task) != NXT_OK)) {
        return NXT_ERROR;
    }

#endif

    /* Defined before the first goto done: the cleanup there releases them. */
    port = NULL;
    queueless_port = NULL;
    nofd_port = NULL;
    process = NULL;
#if (NXT_HAVE_MEMFD_CREATE)
    queueless = NULL;
    nofd = NULL;
#endif

    isolated_pid = nxt_pid + 3;

    mp = nxt_mp_create(1024, 128, 256, 32);
    if (nxt_slow_path(mp == NULL)) {
        return NXT_ERROR;
    }

    rt = nxt_mp_zalloc(mp, sizeof(nxt_runtime_t));
    if (nxt_slow_path(rt == NULL)) {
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
    thr->runtime = rt;

    nxt_memzero(&msg, sizeof(nxt_port_recv_msg_t));

    /*
     * A pid the runtime does not know: the lookup fails and the handler
     * has to close what the message carried.
     */
    msg.port_msg.pid = nxt_pid + 1;

    ret = nxt_port_ready_test_case(thr, task, &msg, "unknown pid");
    if (nxt_slow_path(ret != NXT_OK)) {
        goto done;
    }

    /*
     * A process that is ready already: the state check has to reject the
     * message rather than map the descriptor a second time.  The process
     * carries no ports, so reaching the mapping at all would be a bug --
     * the empty-ports guard is the second reject path covered here.
     */
    process = nxt_mp_zalloc(mp, sizeof(nxt_process_t));
    if (nxt_slow_path(process == NULL)) {
        ret = NXT_ERROR;
        goto done;
    }

    /*
     * A pid-isolated process: pid is the global pid the runtime hash is
     * keyed on, isolated_pid is the namespace-local pid the receiver reads
     * out of SCM_CREDENTIALS.  They differ on purpose -- with one value
     * every case would pass the sender gate whichever of the two it
     * compared, and the collision the gate exists to refuse could not be
     * expressed at all.
     */
    process->pid = nxt_pid + 2;
    process->isolated_pid = isolated_pid;
    process->state = NXT_PROCESS_STATE_CREATING;
    nxt_queue_init(&process->ports);

    nxt_runtime_process_add(task, process);

    msg.port_msg.pid = process->pid;
#if (NXT_USE_CMSG_PID)
    msg.cmsg_pid = process->isolated_pid;
#endif

    ret = nxt_port_ready_test_case(thr, task, &msg, "ready with no ports");
    if (nxt_slow_path(ret != NXT_OK)) {
        goto done;
    }

    /*
     * The guard has to reject before the state is set, so that a message
     * the handler refuses leaves the process as it found it.
     */
    if (nxt_slow_path(process->state == NXT_PROCESS_STATE_READY)) {
        nxt_log_alert(thr->log, "port ready test: a rejected message marked "
                      "the process ready");
        ret = NXT_ERROR;
        goto done;
    }

    /*
     * From here on the process has a port, so the empty-ports guard can no
     * longer be what refuses a message, and a refusal has to come from the
     * sender gate itself.
     */
    port = nxt_port_new(task, 1, process->pid, NXT_PROCESS_APP);
    if (nxt_slow_path(port == NULL)) {
        ret = NXT_ERROR;
        goto done;
    }

    port->pair[0] = -1;
    port->pair[1] = -1;
    port->socket.fd = -1;

    /* The fixture's own hold on the record, as main's would be. */
    process->use_count = 1;

    nxt_process_port_add(task, process, port);

#if (NXT_USE_CMSG_PID)

    /* An unrelated sender announcing somebody else's process. */
    ret = nxt_port_ready_test_reject(thr, task, &msg, process, port,
                                     nxt_pid + 4, "a foreign sender");
    if (nxt_slow_path(ret != NXT_OK)) {
        goto done;
    }

    /*
     * The global pid of the very process being announced.  Inside a pid
     * namespace it is not the pid the receiver sees for that process, and
     * another task's namespace-local pid can be made to equal it, so
     * accepting it as well would leave the gate bypassable.
     */
    ret = nxt_port_ready_test_reject(thr, task, &msg, process, port,
                                     process->pid, "the global pid");
    if (nxt_slow_path(ret != NXT_OK)) {
        goto done;
    }

    /*
     * A record the receiver never forked keeps isolated_pid 0 --
     * nxt_runtime_process_get() fills only ->pid.  There is nothing to
     * authenticate against, so the credential of 0 that a plain equality
     * test would accept has to be refused as well.
     */
    process->isolated_pid = 0;

    ret = nxt_port_ready_test_reject(thr, task, &msg, process, port, 0,
                                     "a process record nothing forked");

    process->isolated_pid = isolated_pid;

    if (nxt_slow_path(ret != NXT_OK)) {
        goto done;
    }

#endif

#if (NXT_HAVE_MEMFD_CREATE)

    /*
     * The handler takes the descriptor over and maps it, and a second
     * PROCESS_READY from the same, authenticated sender replaces that
     * mapping instead of leaking it: a process may re-announce a new queue,
     * and refusing the repeat would strand it on the mapping it has.
     */
    ret = nxt_port_ready_test_queue(thr, task, &msg, port, "first ready");
    if (nxt_slow_path(ret != NXT_OK)) {
        goto done;
    }

    ret = nxt_port_ready_test_queue(thr, task, &msg, port, "replacing ready");
    if (nxt_slow_path(ret != NXT_OK)) {
        goto done;
    }

    ret = nxt_port_ready_test_short_queue(thr, task, &msg, port);
    if (nxt_slow_path(ret != NXT_OK)) {
        goto done;
    }

    /*
     * Issue #231 needs its own fixture: the process above is ready and its
     * port has a working queue, which is exactly the case that must NOT
     * fail a start.  A fresh record, never announced, is the only way to
     * reach the first-mapping arm.
     */
    queueless = nxt_mp_zalloc(mp, sizeof(nxt_process_t));
    if (nxt_slow_path(queueless == NULL)) {
        ret = NXT_ERROR;
        goto done;
    }

    queueless->pid = nxt_pid + 5;
    queueless->state = NXT_PROCESS_STATE_CREATING;
    nxt_queue_init(&queueless->ports);

    nxt_runtime_process_add(task, queueless);

    queueless_port = nxt_port_new(task, 1, queueless->pid, NXT_PROCESS_APP);
    if (nxt_slow_path(queueless_port == NULL)) {
        ret = NXT_ERROR;
        goto done;
    }

    queueless_port->pair[0] = -1;
    queueless_port->pair[1] = -1;
    queueless_port->socket.fd = -1;

    /* The fixture's own hold on the record, as main's would be. */
    queueless->use_count = 1;

    nxt_process_port_add(task, queueless, queueless_port);

    msg.port_msg.pid = queueless->pid;

    ret = nxt_port_ready_test_queueless(thr, task, &msg, queueless,
                                        queueless_port);

    /*
     * Checked before the next case runs: its own assignment to ret would
     * otherwise overwrite this failure and the suite would report a pass.
     */
    if (nxt_slow_path(ret != NXT_OK)) {
        msg.port_msg.pid = process->pid;
        goto done;
    }

    /*
     * A second fresh record for the truncated-control case: the one above
     * has its start_failed latch set, which would refuse the message before
     * the arm under test is reached.
     */
    nofd = nxt_mp_zalloc(mp, sizeof(nxt_process_t));
    if (nxt_slow_path(nofd == NULL)) {
        ret = NXT_ERROR;
        goto done;
    }

    nofd->pid = nxt_pid + 6;
    nofd->state = NXT_PROCESS_STATE_CREATING;
    nxt_queue_init(&nofd->ports);

    nxt_runtime_process_add(task, nofd);

    nofd_port = nxt_port_new(task, 1, nofd->pid, NXT_PROCESS_APP);
    if (nxt_slow_path(nofd_port == NULL)) {
        ret = NXT_ERROR;
        goto done;
    }

    nofd_port->pair[0] = -1;
    nofd_port->pair[1] = -1;
    nofd_port->socket.fd = -1;

    /* The fixture's own hold on the record, as main's would be. */
    nofd->use_count = 1;

    nxt_process_port_add(task, nofd, nofd_port);

    msg.port_msg.pid = nofd->pid;

    ret = nxt_port_ready_test_no_queue_fd(thr, task, &msg, nofd, nofd_port);

    /* Restore the message for anything that runs after this case. */
    msg.port_msg.pid = process->pid;
#if (NXT_USE_CMSG_PID)
    msg.cmsg_pid = process->isolated_pid;
#endif

    if (nxt_slow_path(ret != NXT_OK)) {
        goto done;
    }

#if (NXT_USE_CMSG_PID)

    /*
     * The same forgery once a queue is installed and the process is ready:
     * this is the one that matters, because it is where an accepted message
     * would re-point a live port at shared memory of the sender's choosing.
     */
    ret = nxt_port_ready_test_reject(thr, task, &msg, process, port,
                                     nxt_pid + 4, "a foreign sender re-arming "
                                     "an installed queue");
    if (nxt_slow_path(ret != NXT_OK)) {
        goto done;
    }

#endif

#endif

    /*
     * Last, because it registers two more processes in the fixture runtime
     * and every case above walks that runtime when it announces a port.
     */
    ret = nxt_port_ready_test_stream(thr, task, rt, mp);
    if (nxt_slow_path(ret != NXT_OK)) {
        goto done;
    }

done:

    /*
     * The handler leaves the queue mapping and its descriptor on the port,
     * and nothing else owns them here: releasing the pool would leak both.
     * The fixture port never had a socket pair, so this only frees the queue.
     *
     * Each port was paired with its process by nxt_process_port_add(),
     * which took a process reference.  Dropping the port's last reference
     * with nxt_port_use() lets nxt_port_release() unlink it, drop that
     * process reference (2 -> 1, the fixture keeps its own hold) and free
     * the port's own pool (see nxt_port_new()), which nxt_mp_destroy(mp)
     * below cannot reach.  The process itself came from mp and is freed
     * along with it, but nxt_runtime_process_add() put it in rt->processes,
     * a malloc'd table outside mp, and nxt_runtime_process_remove() is what
     * takes it back out.
     */
    if (port != NULL) {
        nxt_port_close(task, port);
        nxt_port_use(task, port, -1);
    }

    if (queueless_port != NULL) {
        nxt_port_close(task, queueless_port);
        nxt_port_use(task, queueless_port, -1);
    }

    if (nofd_port != NULL) {
        nxt_port_close(task, nofd_port);
        nxt_port_use(task, nofd_port, -1);
    }

    /*
     * nxt_runtime_process_add() can fail to allocate its hash node and leave
     * a process unregistered, so ->registered gates each removal here too.
     */
    if (process != NULL && process->registered) {
        nxt_runtime_process_remove(rt, process);
    }

#if (NXT_HAVE_MEMFD_CREATE)

    if (queueless != NULL && queueless->registered) {
        nxt_runtime_process_remove(rt, queueless);
    }

    if (nofd != NULL && nofd->registered) {
        nxt_runtime_process_remove(rt, nofd);
    }

#endif

    thr->runtime = saved_rt;

    nxt_thread_mutex_destroy(&rt->processes_mutex);
    nxt_mp_destroy(mp);

    if (nxt_fast_path(ret == NXT_OK)) {
        nxt_thread_time_update(thr);
        nxt_log_error(NXT_LOG_NOTICE, thr->log, "port ready test passed");
    }

    return ret;
}
