
/*
 * Copyright (C) Igor Sysoev
 * Copyright (C) NGINX, Inc.
 */

#include <nxt_main.h>
#include <nxt_usdt.h>

#include <nxt_application.h>
#include <nxt_app_queue.h>
#include <nxt_port_queue.h>
#include <nxt_cgroup.h>

#if (NXT_HAVE_LINUX_NS)
#include <nxt_clone.h>
#endif

#include <signal.h>

#if (NXT_HAVE_PR_SET_NO_NEW_PRIVS)
#include <sys/prctl.h>
#endif


#if (NXT_HAVE_LINUX_NS) && (NXT_HAVE_CLONE_NEWPID)
#define nxt_is_pid_isolated(process)                                          \
    nxt_is_clone_flag_set(process->isolation.clone.flags, NEWPID)
#else
#define nxt_is_pid_isolated(process)                                          \
    (0)
#endif


#if (NXT_HAVE_LINUX_NS)
static nxt_int_t nxt_process_pipe_timer(nxt_fd_t fd, short event);
static void nxt_process_fd_close(nxt_fd_t *fd);
static void nxt_process_pipe_close(nxt_fd_t *pp);
static nxt_int_t nxt_process_recv_status(const nxt_fd_t *gc_pipe);
static void nxt_process_send_status(const nxt_fd_t *gc_pipe, int8_t status);
static nxt_pid_t nxt_process_recv_pid(const nxt_fd_t *pid_pipe);
static void nxt_process_send_pid(const nxt_fd_t *pid_pipe, nxt_pid_t pid);
static nxt_int_t nxt_process_unshare(nxt_task_t *task, nxt_process_t *process,
    nxt_fd_t *pid_pipe, nxt_fd_t *gc_pipe, nxt_bool_t use_pidns,
    nxt_bool_t use_cgroup);
static nxt_int_t nxt_process_init_pipes(nxt_task_t *task,
    const nxt_process_t *process, nxt_fd_t *pid_pipe, nxt_fd_t *gc_pipe,
    nxt_bool_t *use_pidns, nxt_bool_t *use_cgroup);
#endif

static nxt_pid_t nxt_process_create(nxt_task_t *task, nxt_process_t *process);
static nxt_int_t nxt_process_do_start(nxt_task_t *task, nxt_process_t *process);
static nxt_int_t nxt_process_whoami(nxt_task_t *task, nxt_process_t *process);
static nxt_int_t nxt_process_setup(nxt_task_t *task, nxt_process_t *process);
static nxt_int_t nxt_process_child_fixup(nxt_task_t *task,
    nxt_process_t *process);
static void nxt_process_whoami_ok(nxt_task_t *task, nxt_port_recv_msg_t *msg,
    void *data);
static void nxt_process_whoami_error(nxt_task_t *task, nxt_port_recv_msg_t *msg,
    void *data);
static void nxt_process_whoami_timeout(nxt_task_t *task, void *obj,
    void *data);
static nxt_int_t nxt_process_send_created(nxt_task_t *task,
    nxt_process_t *process);
static nxt_int_t nxt_process_send_ready(nxt_task_t *task,
    nxt_process_t *process);
static void nxt_process_created_ok(nxt_task_t *task, nxt_port_recv_msg_t *msg,
    void *data);
static void nxt_process_created_error(nxt_task_t *task,
    nxt_port_recv_msg_t *msg, void *data);


/* A cached process pid. */
nxt_pid_t  nxt_pid;

/* An original parent process pid. */
nxt_pid_t  nxt_ppid;

/* A cached process effective uid */
nxt_uid_t  nxt_euid;

/* A cached process effective gid */
nxt_gid_t  nxt_egid;

uint8_t  nxt_proc_keep_matrix[NXT_PROCESS_MAX][NXT_PROCESS_MAX] = {
    { 1, 1, 1, 1, 1, 1 },
    { 1, 0, 0, 0, 0, 0 },
    { 1, 0, 0, 1, 0, 0 },
    { 1, 0, 1, 1, 1, 1 },
    { 1, 0, 0, 1, 0, 0 },
    { 1, 0, 0, 1, 0, 0 },
};

uint8_t  nxt_proc_send_matrix[NXT_PROCESS_MAX][NXT_PROCESS_MAX] = {
    { 1, 1, 1, 1, 1, 1 },
    { 1, 0, 0, 0, 0, 0 },
    { 1, 0, 0, 1, 0, 0 },
    { 1, 0, 1, 1, 1, 1 },
    { 1, 0, 0, 0, 0, 0 },
    { 1, 0, 0, 0, 0, 0 },
};

uint8_t  nxt_proc_remove_notify_matrix[NXT_PROCESS_MAX][NXT_PROCESS_MAX] = {
    { 0, 0, 0, 0, 0, 0 },
    { 0, 0, 0, 0, 0, 0 },
    { 0, 0, 0, 1, 0, 0 },
    { 0, 0, 1, 0, 1, 1 },
    { 0, 0, 0, 1, 0, 0 },
    { 1, 0, 0, 1, 0, 0 },
};


/*
 * Main answers WHOAMI at once.  If it had no free descriptor for the port of
 * a worker, it has lost the message, and it has no other way to the worker.
 */
#define NXT_PROCESS_WHOAMI_TIMEOUT  10000

static nxt_timer_t  nxt_process_whoami_timer;


static const nxt_port_handlers_t  nxt_process_whoami_port_handlers = {
    .quit         = nxt_signal_quit_handler,
    .rpc_ready    = nxt_port_rpc_handler,
    .rpc_error    = nxt_port_rpc_handler,
};


nxt_process_t *
nxt_process_new(nxt_runtime_t *rt)
{
    nxt_process_t  *process;

    process = nxt_mp_zalloc(rt->mem_pool, sizeof(nxt_process_t)
                            + sizeof(nxt_process_init_t));

    if (nxt_slow_path(process == NULL)) {
        return NULL;
    }

    nxt_queue_init(&process->ports);

    nxt_thread_mutex_create(&process->incoming.mutex);

    process->use_count = 1;

    nxt_queue_init(&process->children);

    return process;
}


void
nxt_process_use(nxt_task_t *task, nxt_process_t *process, int i)
{
    nxt_int_t          use_count;
    nxt_bool_t         released;
    nxt_runtime_t      *rt;
    nxt_atomic_uint_t  c;

    rt = task->thread->runtime;

    /*
     * A drop that leaves at least one reference takes no lock.  The
     * compare-and-swap never stores zero, so the count still reaches zero
     * only under rt->processes_mutex, in the critical section below that
     * unlinks the process.  A lookup that finds the process under the mutex
     * therefore still sees a count of one or more, as before.  The
     * compare-and-swap is a full barrier: the accesses of this thread to
     * the process happen before the teardown that the last drop starts.
     */

    if (i < 0) {
        c = nxt_atomic_load(&process->use_count);

        while ((nxt_atomic_int_t) c > -i) {
            if (nxt_atomic_cmp_set(&process->use_count, c, c + i)) {
                return;
            }

            c = nxt_atomic_load(&process->use_count);
        }
    }

    /*
     * The count is mutated from every engine thread.  Every change other
     * than the drop above is serialized on rt->processes_mutex: a lock-free
     * drop to zero would let a lookup take a reference on a process whose
     * teardown has already started.  Dropping to zero therefore unlinks the
     * process from rt->processes while the mutex is still held, which makes
     * {find, ref} and {unref to zero, unlink} mutually exclusive.  The
     * teardown itself runs after the unlock -- it takes other locks and must
     * not nest.
     *
     * This makes rt->processes_mutex reachable from any nxt_port_use()
     * that drops a last port reference, including callers that already hold
     * app->mutex (nxt_router.c).  rt->processes_mutex must therefore stay a
     * leaf: nothing may take another lock while holding it.  It is one today
     * only because the single outward call made while holding it,
     * nxt_runtime_process_add() -> nxt_runtime_port_add() -> nxt_port_use(),
     * passes a positive delta and so cannot reach nxt_port_release() and
     * back into this function.  A -1 reached under this mutex would
     * self-deadlock the calling thread.
     */

    nxt_thread_mutex_lock(&rt->processes_mutex);

    use_count = (nxt_int_t) (nxt_atomic_fetch_add(&process->use_count, i) + i);

    /*
     * A second drop to zero is not detectable from use_count or registered
     * -- a resurrect-then-release leaves both exactly as the first teardown
     * left them -- so it is latched here instead.  This has to act rather
     * than assert: nxt_assert() compiles to nothing in a non-debug build,
     * and the second release is worse than a double free.  On rt->main_engine
     * it tears the process down while the first teardown is still queued; off
     * it, it posts process->free_work a second time, and
     * nxt_locked_work_queue_add() then self-links the item so that the
     * engine draining it spins forever.
     */

    released = process->released;

    if (use_count == 0 && !released) {
        process->released = 1;

        nxt_runtime_process_unlink_locked(rt, process);
    }

    nxt_thread_mutex_unlock(&rt->processes_mutex);

    if (use_count == 0) {
        if (nxt_slow_path(released)) {
            nxt_assert(!released);

            nxt_alert(task, "process %PI dropped to zero twice, leaking it "
                      "rather than tearing it down again", process->pid);

            return;
        }

        nxt_runtime_process_release(task, rt, process);
    }
}


nxt_int_t
nxt_process_init_start(nxt_task_t *task, nxt_process_init_t init)
{
    nxt_int_t           ret;
    nxt_runtime_t       *rt;
    nxt_process_t       *process;
    nxt_process_init_t  *pinit;

    rt = task->thread->runtime;

    process = nxt_process_new(rt);
    if (nxt_slow_path(process == NULL)) {
        return NXT_ERROR;
    }

    process->parent_port = rt->port_by_type[rt->type];

    process->name = init.name;
    process->user_cred = &rt->user_cred;

    pinit = nxt_process_init(process);
    *pinit = init;

    ret = nxt_process_start(task, process);
    if (nxt_slow_path(ret == NXT_ERROR)) {
        nxt_process_use(task, process, -1);
    }

    return ret;
}


nxt_int_t
nxt_process_start(nxt_task_t *task, nxt_process_t *process)
{
    nxt_mp_t            *tmp_mp;
    nxt_int_t           ret;
    nxt_pid_t           pid;
    nxt_port_t          *port;
    nxt_process_init_t  *init;

    init = nxt_process_init(process);

    port = nxt_port_new(task, 0, 0, init->type);
    if (nxt_slow_path(port == NULL)) {
        return NXT_ERROR;
    }

    nxt_process_port_add(task, process, port);

    ret = nxt_port_socket_init(task, port, 0);
    if (nxt_slow_path(ret != NXT_OK)) {
        goto free_port;
    }

    tmp_mp = nxt_mp_create(1024, 128, 256, 32);
    if (nxt_slow_path(tmp_mp == NULL)) {
        ret = NXT_ERROR;

        goto close_port;
    }

    if (init->prefork) {
        ret = init->prefork(task, process, tmp_mp);
        if (nxt_slow_path(ret != NXT_OK)) {
            goto free_mempool;
        }
    }

    pid = nxt_process_create(task, process);

    switch (pid) {

    case -1:
        ret = NXT_ERROR;
        break;

    case 0:
        /* The child process: return to the event engine work queue loop. */

        nxt_process_use(task, process, -1);

        ret = NXT_AGAIN;
        break;

    default:
        /* The parent process created a new process. */

        nxt_process_use(task, process, -1);

        nxt_port_read_close(port);
        nxt_port_write_enable(task, port);

        ret = NXT_OK;
        break;
    }

free_mempool:

    nxt_mp_destroy(tmp_mp);

close_port:

    if (nxt_slow_path(ret == NXT_ERROR)) {
        nxt_port_close(task, port);
    }

free_port:

    nxt_port_use(task, port, -1);

    return ret;
}


static nxt_int_t
nxt_process_child_fixup(nxt_task_t *task, nxt_process_t *process)
{
    nxt_port_t          *port;
    nxt_process_t       *p;
    nxt_runtime_t       *rt;
    nxt_process_init_t  *init;
    nxt_process_type_t  ptype;

    init = nxt_process_init(process);

    nxt_ppid = nxt_pid;

    nxt_pid = getpid();

    process->pid = nxt_pid;
    process->isolated_pid = nxt_pid;

    /* Clean inherited cached thread tid. */
    task->thread->tid = 0;

    ptype = init->type;

    nxt_port_reset_next_id();

    nxt_event_engine_thread_adopt(task->thread->engine);
    task->thread->engine->inherited = 1;

    rt = task->thread->runtime;

    /*
     * main creates the control listen socket before it forks.  Only the
     * controller accepts connections on it.  Close it in every other
     * child.  main keeps it for a restart of the controller.
     */
    if (ptype != NXT_PROCESS_CONTROLLER
        && rt->controller_socket != NULL
        && rt->controller_socket->socket != -1)
    {
        nxt_socket_close(task, rt->controller_socket->socket);
        rt->controller_socket->socket = -1;
    }

    /*
     * Remove not ready processes.
     *
     * These walks hand unreferenced processes to nxt_process_close_ports(),
     * which takes its own +1/-1 -- the shape that made nxt_port_remove_pid()
     * a double release once the refcount became cross-thread.  It is safe
     * here for a different reason than everywhere else, and not because of
     * the refcount: this runs immediately after fork() in the child, which
     * is single-threaded by definition, so no other thread exists to have
     * dropped the last reference.  nxt_runtime_process_each() iterating
     * rt->processes without the mutex is safe for the same reason.
     *
     * The other half of that, now that nxt_process_use() locks
     * rt->processes_mutex: the mutex is inherited across fork() and would be
     * held forever in the child if any other thread of the parent held it at
     * the call.  None can -- only main and prototype fork, both take the
     * mutex on their single event engine, and their thread-pool threads
     * never touch it.
     */
    nxt_runtime_process_each(rt, p) {

        if (nxt_proc_keep_matrix[ptype][nxt_process_type(p)] == 0
            && p->pid != nxt_ppid) /* Always keep parent's port. */
        {
            nxt_debug(task, "remove not required process %PI", p->pid);

            nxt_process_close_ports(task, p);

            continue;
        }

        if (p->state != NXT_PROCESS_STATE_READY) {
            nxt_debug(task, "remove not ready process %PI", p->pid);

            nxt_process_close_ports(task, p);

            continue;
        }

        nxt_port_mmaps_destroy(&p->incoming, 0);

        nxt_process_port_each(p, port) {
            nxt_port_child_reset(task, port);
        } nxt_process_port_loop;

    } nxt_runtime_process_loop;

    if (init->siblings != NULL) {
        nxt_queue_each(p, init->siblings, nxt_process_t, link) {

            nxt_debug(task, "remove sibling process %PI", p->pid);

            nxt_process_close_ports(task, p);

        } nxt_queue_loop;
    }

    return NXT_OK;
}


#if (NXT_HAVE_LINUX_NS)

/*
 * SIGTERM and SIGINT stay blocked during the wait.  The event engine of main
 * reads them afterwards.  Main has no handler for them here: if they were
 * unblocked, the signal would kill main and leave its processes behind, or,
 * when main is PID 1, the kernel would drop it and Unit would not stop.
 */
static nxt_int_t
nxt_process_pipe_timer(nxt_fd_t fd, short event)
{
    int            ret;
    struct pollfd  pfd;

    pfd.fd = fd;
    pfd.events = event;

    ret = poll(&pfd, 1, 5000);
    if (ret <= 0 || (ret == 1 && pfd.revents & POLLERR)) {
        return NXT_ERROR;
    }

    return NXT_OK;
}


#if (NXT_TESTS)

/* For src/test/nxt_process_use_test.c. */
nxt_int_t
nxt_process_test_pipe_timer(nxt_fd_t fd, short event)
{
    return nxt_process_pipe_timer(fd, event);
}

#endif


static void
nxt_process_fd_close(nxt_fd_t *fd)
{
    if (*fd != -1) {
        close(*fd);
        *fd = -1;
    }
}


static void
nxt_process_pipe_close(nxt_fd_t *pp)
{
    /* A pipe that nxt_process_init_pipes() did not create is -1. */

    nxt_process_fd_close(&pp[0]);
    nxt_process_fd_close(&pp[1]);
}


static nxt_int_t
nxt_process_recv_status(const nxt_fd_t *gc_pipe)
{
    int8_t   status = -1;
    ssize_t  ret;

    ret = nxt_process_pipe_timer(gc_pipe[0], POLLIN);
    if (ret == NXT_OK) {
        read(gc_pipe[0], &status, sizeof(int8_t));
    }

    return status;
}


static void
nxt_process_send_status(const nxt_fd_t *gc_pipe, int8_t status)
{
    /*
     * The parent keeps its read end open until nxt_process_pipe_close().
     * So this write does not get EPIPE when the child has exited.
     */
    if (gc_pipe[1] != -1) {
        write(gc_pipe[1], &status, sizeof(int8_t));
    }
}


static nxt_pid_t
nxt_process_recv_pid(const nxt_fd_t *pid_pipe)
{
    ssize_t    ret;
    nxt_pid_t  pid;

    close(pid_pipe[1]);

    pid = -1;

    ret = nxt_process_pipe_timer(pid_pipe[0], POLLIN);
    if (ret == NXT_OK) {
        ret = read(pid_pipe[0], &pid, sizeof(nxt_pid_t));

        if (ret <= 0) {
            pid = -1;
        }
    }

    close(pid_pipe[0]);

    return pid;
}


static void
nxt_process_send_pid(const nxt_fd_t *pid_pipe, nxt_pid_t pid)
{
    nxt_int_t  ret;

    close(pid_pipe[0]);

    ret = nxt_process_pipe_timer(pid_pipe[1], POLLOUT);
    if (ret == NXT_OK) {
        write(pid_pipe[1], &pid, sizeof(nxt_pid_t));
    }

    close(pid_pipe[1]);
}


static nxt_int_t
nxt_process_unshare(nxt_task_t *task, nxt_process_t *process,
                    nxt_fd_t *pid_pipe, nxt_fd_t *gc_pipe,
                    nxt_bool_t use_pidns, nxt_bool_t use_cgroup)
{
    int        ret;
    nxt_pid_t  pid;

    /*
     * The child only reads gc_pipe.  Without its own write end, a read
     * gets end of file when the parent exits.
     */
    nxt_process_fd_close(&gc_pipe[1]);

    if (use_cgroup) {
        /*
         * Wait until the parent has moved this process into its cgroup.
         * A new cgroup namespace is rooted at the cgroup of the process
         * at unshare() time.  A process from the fork(2) below starts in
         * the cgroup of this process.
         */
        if (nxt_process_recv_status(gc_pipe) != 0) {
            goto fail;
        }
    }

    /*
     * Unshare all flags in one call.  With CLONE_NEWUSER, the kernel checks
     * the other flags with the credentials from before the call.  A second
     * unshare() after CLONE_NEWUSER uses the new credentials and can fail
     * with EPERM, for example in the unprivileged_userns AppArmor profile
     * of Ubuntu 24.04.
     */
    if (process->isolation.clone.flags != 0) {
        ret = unshare(process->isolation.clone.flags);
        if (nxt_slow_path(ret == -1)) {
            nxt_alert(task, "unshare() failed for %s %E", process->name,
                      nxt_errno);
            goto fail;
        }
    }

    if (use_pidns) {
        /*
         * PID namespace requested. Employ a double fork(2) technique
         * so that the prototype process will be placed into the new
         * namespace and end up with PID 1 (as before with clone).
         */
        pid = fork();
        if (nxt_slow_path(pid < 0)) {
            nxt_alert(task, "fork() failed for %s %E", process->name,
                      nxt_errno);
            goto fail;

        } else if (pid > 0) {
            nxt_process_pipe_close(gc_pipe);
            nxt_process_send_pid(pid_pipe, pid);

            _exit(EXIT_SUCCESS);
        }

        nxt_process_pipe_close(pid_pipe);

        /* Wait until the parent has the pid of this process. */

        if (nxt_process_recv_status(gc_pipe) != 0) {
            goto fail;
        }
    }

    nxt_process_pipe_close(gc_pipe);

    return NXT_OK;

fail:

    nxt_process_pipe_close(gc_pipe);
    nxt_process_pipe_close(pid_pipe);

    return NXT_ERROR;
}


static nxt_int_t
nxt_process_init_pipes(nxt_task_t *task, const nxt_process_t *process,
                       nxt_fd_t *pid_pipe, nxt_fd_t *gc_pipe,
                       nxt_bool_t *use_pidns, nxt_bool_t *use_cgroup)
{
    int  ret;

    pid_pipe[0] = pid_pipe[1] = -1;
    gc_pipe[0] = gc_pipe[1] = -1;

    *use_pidns = 0;
    *use_cgroup = 0;

#if (NXT_HAVE_CLONE_NEWPID)
    *use_pidns = nxt_is_pid_isolated(process);
#endif

#if (NXT_HAVE_CGROUP)
    *use_cgroup = (process->isolation.cgroup.path != NULL);
#endif

    if (!*use_pidns && !*use_cgroup) {
        return NXT_OK;
    }

    /*
     * gc_pipe carries status bytes from the parent to the new process.
     * With a cgroup path, the parent sends 0 after it has moved the child
     * into the cgroup.  The child waits for it before unshare() and before
     * the pid isolation fork(2).  With pid isolation, the parent sends 0
     * after it has read the pid of the grandchild from pid_pipe.  The
     * grandchild waits for it.  -1, end of file or a timeout make the
     * process exit.
     */
    ret = nxt_pipe_create(task, gc_pipe, 0, 0);
    if (nxt_slow_path(ret == NXT_ERROR)) {
        return NXT_ERROR;
    }

    if (!*use_pidns) {
        return NXT_OK;
    }

    ret = nxt_pipe_create(task, pid_pipe, 0, 0);
    if (nxt_slow_path(ret == NXT_ERROR)) {
        nxt_process_pipe_close(gc_pipe);
        return NXT_ERROR;
    }

#if (NXT_HAVE_PR_SET_CHILD_SUBREAPER)
    ret = prctl(PR_SET_CHILD_SUBREAPER, 1, 0, 0, 0);
    if (nxt_slow_path(ret == -1)) {
        nxt_alert(task, "prctl(PR_SET_CHILD_SUBREAPER) failed for %s %E",
                  process->name, nxt_errno);
    }
#endif

    return NXT_OK;
}

#endif /* NXT_HAVE_LINUX_NS */


static nxt_pid_t
nxt_process_create(nxt_task_t *task, nxt_process_t *process)
{
    nxt_int_t      ret;
    nxt_pid_t      pid;
    nxt_runtime_t  *rt;

#if (NXT_HAVE_LINUX_NS)
    nxt_fd_t       pid_pipe[2], gc_pipe[2];
    nxt_bool_t     use_pidns, use_cgroup;

    ret = nxt_process_init_pipes(task, process, pid_pipe, gc_pipe,
                                 &use_pidns, &use_cgroup);
    if (ret == NXT_ERROR) {
        return -1;
    }
#endif

    pid = fork();
    if (nxt_slow_path(pid < 0)) {
        nxt_alert(task, "fork() failed for %s %E", process->name, nxt_errno);

#if (NXT_HAVE_LINUX_NS)
        nxt_process_pipe_close(gc_pipe);
        nxt_process_pipe_close(pid_pipe);
#endif

        return pid;
    }

    if (pid == 0) {
        /* Child. */

#if (NXT_HAVE_LINUX_NS)
        ret = nxt_process_unshare(task, process, pid_pipe, gc_pipe,
                                  use_pidns, use_cgroup);
        if (ret == NXT_ERROR) {
            _exit(EXIT_FAILURE);
        }
#endif

        ret = nxt_process_child_fixup(task, process);
        if (nxt_slow_path(ret != NXT_OK)) {
            nxt_process_quit(task, 1);
            return -1;
        }

        ret = nxt_process_setup(task, process);
        if (nxt_slow_path(ret != NXT_OK)) {
            nxt_process_quit(task, 1);
        }

        /*
         * Explicitly return 0 to notice the caller function this is the child.
         * The caller must return to the event engine work queue loop.
         */
        return 0;
    }

    /* Parent. */

    nxt_debug(task, "fork(%s): %PI", process->name, pid);

#if (NXT_HAVE_CGROUP)
    /*
     * Move the child into its cgroup by the pid from fork().  The child
     * waits for the status byte below before unshare() and before the pid
     * isolation fork(2).  So a new cgroup namespace is rooted at this
     * cgroup, and the grandchild starts in it.
     */
    ret = nxt_cgroup_proc_add(task, process, pid);
    if (nxt_slow_path(ret != NXT_OK)) {
        nxt_alert(task, "cgroup: failed to add process %s to %s %E",
                  process->name, process->isolation.cgroup.path, nxt_errno);
        nxt_cgroup_cleanup(task, process);

#if (NXT_HAVE_LINUX_NS)
        /* The child waits for the status byte.  -1 makes it exit. */

        nxt_process_send_status(gc_pipe, -1);
        nxt_process_pipe_close(gc_pipe);
        nxt_process_pipe_close(pid_pipe);
#else
        kill(pid, SIGTERM);
#endif

        return -1;
    }
#endif

#if (NXT_HAVE_LINUX_NS)
    if (use_cgroup) {
        nxt_process_send_status(gc_pipe, 0);
    }

    if (use_pidns) {
        pid = nxt_process_recv_pid(pid_pipe);
        nxt_process_send_status(gc_pipe, (pid == -1) ? -1 : 0);
    }

    nxt_process_pipe_close(gc_pipe);

    if (pid == -1) {
#if (NXT_HAVE_CGROUP)
        if (use_cgroup) {
            /*
             * The child can still be in the cgroup.  Then rmdir() fails
             * and the directory stays.
             */
            nxt_cgroup_cleanup(task, process);
        }
#endif
        return pid;
    }
#endif

    /* The global pid of the child, also with pid isolation. */
    NXT_USDT(process__spawn, pid);

    process->pid = pid;
    process->isolated_pid = pid;

    rt = task->thread->runtime;

    if (rt->is_pid_isolated) {
        /*
         * Do not register process in runtime with isolated pid.
         * Only global pid can be the key to avoid clash.
         */
        nxt_assert(!nxt_queue_is_empty(&process->ports));

        nxt_port_use(task, nxt_process_port_first(process), 1);

    } else {
        nxt_runtime_process_add(task, process);
    }

    return pid;
}


static nxt_int_t
nxt_process_setup(nxt_task_t *task, nxt_process_t *process)
{
    nxt_int_t                    ret;
    nxt_thread_t                 *thread;
    nxt_runtime_t                *rt;
    nxt_process_init_t           *init;
    nxt_event_engine_t           *engine;
    const nxt_event_interface_t  *interface;

    init = nxt_process_init(process);

    nxt_debug(task, "%s setup", process->name);

    nxt_process_title(task, "unit: %s", process->name);

    thread = task->thread;
    rt     = thread->runtime;

    if (process->parent_port == rt->port_by_type[NXT_PROCESS_PROTOTYPE]) {
        nxt_app_set_logs(process);
    }

    nxt_random_init(&thread->random);

    rt->type = init->type;

    if (init->type == NXT_PROCESS_ROUTER
        || init->type == NXT_PROCESS_CONTROLLER)
    {
        (void) nxt_process_nofile_raise(task);
    }

    engine = thread->engine;

    /* Update inherited main process event engine and signals processing. */
    engine->signals->sigev = init->signals;

    interface = nxt_service_get(rt->services, "engine", rt->engine);
    if (nxt_slow_path(interface == NULL)) {
        return NXT_ERROR;
    }

    if (nxt_event_engine_change(engine, interface, rt->batch) != NXT_OK) {
        return NXT_ERROR;
    }

    ret = nxt_runtime_thread_pool_create(thread, rt, rt->auxiliary_threads,
                                         60000 * 1000000LL);
    if (nxt_slow_path(ret != NXT_OK)) {
        return NXT_ERROR;
    }

    nxt_port_read_close(process->parent_port);
    nxt_port_write_enable(task, process->parent_port);

    /*
     * If the parent process is already isolated, rt->pid_isolation is already
     * set to 1 at this point.
     */
    if (nxt_is_pid_isolated(process)) {
        rt->is_pid_isolated = 1;
    }

    if (rt->is_pid_isolated
        || process->parent_port != rt->port_by_type[NXT_PROCESS_MAIN])
    {
        ret = nxt_process_whoami(task, process);

    } else {
        ret = nxt_process_do_start(task, process);
    }

    return ret;
}


/*
 * The router holds the listen sockets and all client connections.  The
 * controller holds the control connections.  A container often starts
 * unitd with a soft RLIMIT_NOFILE of 1024 and a much higher hard limit.
 * At 1024 the router cannot accept more connections.  So these two
 * processes raise their soft limit to the hard limit.
 *
 * The new soft limit is not more than NXT_PROCESS_NOFILE_MAX, the
 * default fs.nr_open of Linux.  The hard limit can be unlimited or much
 * higher, and code that loops over each descriptor number up to the limit
 * then becomes slow.  A soft limit that is already higher stays as it is.
 * On macOS the limit is not more than OPEN_MAX.  The macOS manual page
 * asks for min(OPEN_MAX, rlim_max).  macOS 10.15 and older refuse a soft
 * limit above kern.maxfilesperproc.  Newer versions use at most
 * kern.maxfilesperproc.
 *
 * Main does not raise its limit.  So the discovery, prototype,
 * application and store processes that come from main keep the limit that
 * unitd started with.  Application code that uses select() and FD_SETSIZE
 * stays safe, and nxt_main_store_close_fds() loops to the same limit as
 * before.
 */

#define NXT_PROCESS_NOFILE_MAX  1048576


#if (NXT_TESTS)

static nxt_err_t  nxt_process_test_nofile_err;


/*
 * Let src/test/nxt_process_nofile_test.c make setrlimit() fail.  A
 * non-zero value is the error that the next calls report.
 */
void
nxt_process_test_nofile_failure(nxt_err_t err)
{
    nxt_process_test_nofile_err = err;
}

#endif


rlim_t
nxt_process_nofile_target(rlim_t cur, rlim_t max)
{
    rlim_t  target;

    target = nxt_min(max, (rlim_t) NXT_PROCESS_NOFILE_MAX);

#if (NXT_MACOSX) && defined(OPEN_MAX)
    target = nxt_min(target, (rlim_t) OPEN_MAX);
#endif

    return nxt_max(cur, target);
}


/*
 * Returns NXT_OK when the soft limit was raised, NXT_DECLINED when it
 * stays as it is, and NXT_ERROR when getrlimit() or setrlimit() failed.
 * A failure is logged, and the process continues with the old limit.
 */
nxt_int_t
nxt_process_nofile_raise(nxt_task_t *task)
{
    int            ret;
    rlim_t         old;
    struct rlimit  rlim;

    if (getrlimit(RLIMIT_NOFILE, &rlim) != 0) {
        nxt_log(task, NXT_LOG_WARN, "getrlimit(RLIMIT_NOFILE) failed %E",
                nxt_errno);
        return NXT_ERROR;
    }

    old = rlim.rlim_cur;
    rlim.rlim_cur = nxt_process_nofile_target(old, rlim.rlim_max);

    if (rlim.rlim_cur == old) {
        nxt_debug(task, "RLIMIT_NOFILE soft limit stays %uL, hard limit %uL",
                  (uint64_t) old, (uint64_t) rlim.rlim_max);
        return NXT_DECLINED;
    }

#if (NXT_TESTS)
    if (nxt_process_test_nofile_err != 0) {
        nxt_set_errno(nxt_process_test_nofile_err);
        ret = -1;

    } else {
        ret = setrlimit(RLIMIT_NOFILE, &rlim);
    }
#else
    ret = setrlimit(RLIMIT_NOFILE, &rlim);
#endif

    if (ret != 0) {
        nxt_log(task, NXT_LOG_WARN,
                "setrlimit(RLIMIT_NOFILE) failed to raise the soft limit "
                "from %uL to %uL %E", (uint64_t) old,
                (uint64_t) rlim.rlim_cur, nxt_errno);
        return NXT_ERROR;
    }

    nxt_debug(task, "RLIMIT_NOFILE soft limit raised from %uL to %uL",
              (uint64_t) old, (uint64_t) rlim.rlim_cur);

    return NXT_OK;
}


static nxt_int_t
nxt_process_do_start(nxt_task_t *task, nxt_process_t *process)
{
    nxt_int_t           ret;
    nxt_port_t          *port;
    nxt_process_init_t  *init;

    nxt_runtime_process_add(task, process);

    init = nxt_process_init(process);
    port = nxt_process_port_first(process);

    nxt_port_enable(task, port, init->port_handlers);

    /*
     * A QUIT that came before the WHOAMI reply has started the exit, and the
     * event loop ends it.  An application does not return to the event loop,
     * so it must not start.
     */
    if (nxt_slow_path(task->thread->engine->shutdown)) {
        nxt_debug(task, "%s is exiting, not started", process->name);
        return NXT_OK;
    }

    ret = init->setup(task, process);
    if (nxt_slow_path(ret != NXT_OK)) {
        return NXT_ERROR;
    }

    switch (process->state) {

    case NXT_PROCESS_STATE_CREATED:
        ret = nxt_process_send_created(task, process);
        break;

    case NXT_PROCESS_STATE_READY:
        ret = nxt_process_send_ready(task, process);

        if (nxt_slow_path(ret != NXT_OK)) {
            break;
        }

        ret = init->start(task, &process->data);

        nxt_port_write_close(port);

        break;

    default:
        nxt_assert(0);
    }

    if (nxt_slow_path(ret != NXT_OK)) {
        nxt_alert(task, "%s failed to start", process->name);
    }

    return ret;
}


#if (NXT_TESTS)

/* For src/test/nxt_process_use_test.c. */
nxt_int_t
nxt_process_test_do_start(nxt_task_t *task, nxt_process_t *process)
{
    return nxt_process_do_start(task, process);
}

#endif


static nxt_int_t
nxt_process_whoami(nxt_task_t *task, nxt_process_t *process)
{
    uint32_t               stream;
    nxt_fd_t               fd;
    nxt_buf_t              *buf;
    nxt_int_t              ret;
    nxt_port_t             *my_port, *main_port;
    nxt_runtime_t          *rt;
    nxt_event_engine_t     *engine;
    nxt_port_msg_whoami_t  whoami;

    rt = task->thread->runtime;

    my_port = nxt_process_port_first(process);
    main_port = rt->port_by_type[NXT_PROCESS_MAIN];

    nxt_assert(my_port != NULL && main_port != NULL);

    nxt_port_enable(task, my_port, &nxt_process_whoami_port_handlers);

    buf = nxt_buf_mem_alloc(main_port->mem_pool, sizeof(whoami), 0);
    if (nxt_slow_path(buf == NULL)) {
        return NXT_ERROR;
    }

    nxt_memzero(&whoami, sizeof(whoami));
    whoami.ppid = nxt_ppid;
    whoami.own_stderr = process->own_stderr;

    buf->mem.free = nxt_cpymem(buf->mem.free, &whoami, sizeof(whoami));

    stream = nxt_port_rpc_register_handler(task, my_port,
                                           nxt_process_whoami_ok,
                                           nxt_process_whoami_error,
                                           main_port->pid, process);
    if (nxt_slow_path(stream == 0)) {
        nxt_mp_free(main_port->mem_pool, buf);

        return NXT_ERROR;
    }

    fd = (process->parent_port != main_port) ? my_port->pair[1] : -1;

    ret = nxt_port_socket_write(task, main_port, NXT_PORT_MSG_WHOAMI,
                                fd, stream, my_port->id, buf);

    if (nxt_slow_path(ret != NXT_OK)) {
        nxt_alert(task, "%s failed to send WHOAMI message", process->name);
        nxt_port_rpc_cancel(task, my_port, stream);
        nxt_mp_free(main_port->mem_pool, buf);

        return NXT_ERROR;
    }

    if (fd != -1) {
        engine = task->thread->engine;

        nxt_process_whoami_timer.bias = NXT_TIMER_DEFAULT_BIAS;
        nxt_process_whoami_timer.work_queue = &engine->fast_work_queue;
        nxt_process_whoami_timer.handler = nxt_process_whoami_timeout;
        nxt_process_whoami_timer.task = &engine->task;
        nxt_process_whoami_timer.log = engine->task.log;

        nxt_timer_add(engine, &nxt_process_whoami_timer,
                      NXT_PROCESS_WHOAMI_TIMEOUT);
    }

    return NXT_OK;
}


static void
nxt_process_whoami_timeout(nxt_task_t *task, void *obj, void *data)
{
    /* The parent sees the exit and ends the start with an error. */

    nxt_alert(task, "no answer to WHOAMI in %d ms, exiting",
              NXT_PROCESS_WHOAMI_TIMEOUT);

    nxt_process_quit(task, 1);
}


static void
nxt_process_whoami_ok(nxt_task_t *task, nxt_port_recv_msg_t *msg, void *data)
{
    nxt_int_t      ret;
    nxt_pid_t      pid, isolated_pid;
    nxt_buf_t      *buf;
    nxt_port_t     *port;
    nxt_process_t  *process;
    nxt_runtime_t  *rt;

    process = data;

    if (nxt_process_whoami_timer.enabled) {
        nxt_timer_disable(task->thread->engine, &nxt_process_whoami_timer);
    }

    buf = msg->buf;

    nxt_assert(nxt_buf_used_size(buf) == sizeof(nxt_pid_t));

    nxt_memcpy(&pid, buf->mem.pos, sizeof(nxt_pid_t));

    isolated_pid = nxt_pid;

    if (isolated_pid != pid) {
        nxt_pid = pid;
        process->pid = pid;

        nxt_process_port_each(process, port) {
            port->pid = pid;
        } nxt_process_port_loop;
    }

    rt = task->thread->runtime;

    if (process->parent_port != rt->port_by_type[NXT_PROCESS_MAIN]) {
        port = process->parent_port;

        ret = nxt_port_socket_write(task, port, NXT_PORT_MSG_PROCESS_CREATED,
                                    -1, 0, 0, NULL);

        /*
         * The application starts below and does not return to the engine,
         * so a message which waits on the port has to leave now.  Without
         * the message the parent does not know of the start.
         */
        if (nxt_slow_path(ret != NXT_OK
                          || nxt_port_socket_flush(task, port) != NXT_OK))
        {
            nxt_process_quit(task, 1);
            return;
        }

        nxt_log(task, NXT_LOG_INFO, "%s started", process->name);
    }

    if (nxt_slow_path(nxt_process_do_start(task, process) != NXT_OK)) {
        nxt_process_quit(task, 1);
    }
}


static void
nxt_process_whoami_error(nxt_task_t *task, nxt_port_recv_msg_t *msg, void *data)
{
    nxt_process_t  *process;

    process = data;

    if (nxt_process_whoami_timer.enabled) {
        nxt_timer_disable(task->thread->engine, &nxt_process_whoami_timer);
    }

    /*
     * Main refused the message and logged why, or main is gone.  The
     * process cannot run without the reply.
     */

    nxt_alert(task, "%s: WHOAMI failed, exiting", process->name);

    nxt_process_quit(task, 1);
}


static nxt_int_t
nxt_process_send_created(nxt_task_t *task, nxt_process_t *process)
{
    uint32_t            stream;
    nxt_int_t           ret;
    nxt_port_t          *my_port, *main_port;
    nxt_runtime_t       *rt;

    nxt_assert(process->state == NXT_PROCESS_STATE_CREATED);

    rt = task->thread->runtime;

    my_port = nxt_process_port_first(process);
    main_port = rt->port_by_type[NXT_PROCESS_MAIN];

    nxt_assert(my_port != NULL && main_port != NULL);

    stream = nxt_port_rpc_register_handler(task, my_port,
                                           nxt_process_created_ok,
                                           nxt_process_created_error,
                                           main_port->pid, process);

    if (nxt_slow_path(stream == 0)) {
        return NXT_ERROR;
    }

    ret = nxt_port_socket_write(task, main_port, NXT_PORT_MSG_PROCESS_CREATED,
                                -1, stream, my_port->id, NULL);

    if (nxt_slow_path(ret != NXT_OK)) {
        nxt_alert(task, "%s failed to send CREATED message", process->name);
        nxt_port_rpc_cancel(task, my_port, stream);
        return NXT_ERROR;
    }

    nxt_debug(task, "%s created", process->name);

    return NXT_OK;
}


static void
nxt_process_created_ok(nxt_task_t *task, nxt_port_recv_msg_t *msg, void *data)
{
    nxt_int_t           ret;
    nxt_process_t       *process;
    nxt_process_init_t  *init;

    process = data;

    process->state = NXT_PROCESS_STATE_READY;

    init = nxt_process_init(process);

    ret = nxt_process_apply_creds(task, process);

    if (nxt_slow_path(ret == NXT_DECLINED)) {
        /*
         * capset() is filtered and nxt_capability_still_held() found
         * this process carrying capabilities because of it, or could
         * not establish that it is not.  Only a prototype reaches
         * nxt_process_created_ok(): the core processes set
         * NXT_PROCESS_STATE_READY in nxt_process_core_setup() and never
         * send PROCESS_CREATED, and an application worker never sends
         * one either, because nxt_app_setup() returns init->start()
         * directly and that call does not come back with NXT_OK.  The
         * entire remaining job of a prototype is to fork workers that
         * would inherit those sets.  Refuse the start
         * instead, and say which syscall and which consequence, so the
         * operator's next step is to allow capset() rather than to
         * hunt for a broken application.
         *
         * The refusal is visible: this exits nonzero, main's SIGCHLD
         * reaper notifies the router with the start's stream still
         * attached (main clears ->stream only once the NEW_PORT that
         * answers the start has gone out, and a prototype that died
         * here never sent the PROCESS_READY that would have caused
         * one), the router turns that REMOVE_PID into an RPC error for
         * the start attempt, and the requests waiting on the application
         * are answered 503 rather than left to time out.
         */

        nxt_alert(task, "%s refused to start: capset() is denied, so the "
                  "capabilities this process holds cannot be dropped and "
                  "would be inherited by application code", process->name);

        goto fail;
    }

    if (nxt_slow_path(ret != NXT_OK)) {
        goto fail;
    }

    nxt_log(task, NXT_LOG_INFO, "%s started", process->name);

    ret = nxt_process_send_ready(task, process);
    if (nxt_slow_path(ret != NXT_OK)) {
        goto fail;
    }

    ret = init->start(task, &process->data);

    if (nxt_process_type(process) != NXT_PROCESS_PROTOTYPE) {
        nxt_port_write_close(nxt_process_port_first(process));
    }

    if (nxt_fast_path(ret == NXT_OK)) {
        return;
    }

fail:
    nxt_process_quit(task, 1);
}


static void
nxt_process_created_error(nxt_task_t *task, nxt_port_recv_msg_t *msg,
    void *data)
{
    nxt_process_t       *process;
    nxt_process_init_t  *init;

    process = data;
    init = nxt_process_init(process);

    nxt_alert(task, "%s failed to start", init->name);

    nxt_process_quit(task, 1);
}


nxt_int_t
nxt_process_core_setup(nxt_task_t *task, nxt_process_t *process)
{
    nxt_int_t  ret;

    ret = nxt_process_apply_creds(task, process);

    /*
     * NXT_DECLINED -- capset() filtered, capabilities still held -- is
     * warn-and-continue here, unlike on the nxt_process_created_ok()
     * path.  This is the router, the controller and discovery: they run
     * no application code, so there is nothing to inherit what they
     * keep, and refusing costs far more than it buys.  Router and
     * controller declare .restart = 1 and nxt_main_process_sigchld_
     * handler() re-forks them immediately and without backoff, so a
     * filter that denies every attempt would spin a respawn loop
     * instead of reporting anything; discovery's row in
     * nxt_proc_remove_notify_matrix is all zeroes and it is the main
     * process's only startup action, so its death would leave unitd up
     * with no modules, no control socket and no error.
     * nxt_capability_drop() has already logged the warning.
     */

    if (nxt_slow_path(ret != NXT_OK && ret != NXT_DECLINED)) {
        return NXT_ERROR;
    }

    process->state = NXT_PROCESS_STATE_READY;

    return NXT_OK;
}


nxt_int_t
nxt_process_creds_set(nxt_task_t *task, nxt_process_t *process, nxt_str_t *user,
    nxt_str_t *group)
{
    char  *str;

    process->user_cred = nxt_mp_zalloc(process->mem_pool,
                                       sizeof(nxt_credential_t));

    if (nxt_slow_path(process->user_cred == NULL)) {
        return NXT_ERROR;
    }

    str = nxt_mp_zalloc(process->mem_pool, user->length + 1);
    if (nxt_slow_path(str == NULL)) {
        return NXT_ERROR;
    }

    nxt_memcpy(str, user->start, user->length);
    str[user->length] = '\0';

    process->user_cred->user = str;

    if (group->start != NULL) {
        str = nxt_mp_zalloc(process->mem_pool, group->length + 1);
        if (nxt_slow_path(str == NULL)) {
            return NXT_ERROR;
        }

        nxt_memcpy(str, group->start, group->length);
        str[group->length] = '\0';

    } else {
        str = NULL;
    }

    return nxt_credential_get(task, process->mem_pool, process->user_cred, str);
}


nxt_int_t
nxt_process_apply_creds(nxt_task_t *task, nxt_process_t *process)
{
    nxt_int_t      ret, cap_setid;
    nxt_runtime_t  *rt;

    rt = task->thread->runtime;

    cap_setid = rt->capabilities.setid;

#if (NXT_HAVE_LINUX_NS && NXT_HAVE_CLONE_NEWUSER)
    if (!cap_setid
        && nxt_is_clone_flag_set(process->isolation.clone.flags, NEWUSER))
    {
        cap_setid = 1;
    }
#endif

    if (cap_setid) {
        ret = nxt_credential_setgids(task, process->user_cred);
        if (nxt_slow_path(ret != NXT_OK)) {
            return NXT_ERROR;
        }

        ret = nxt_credential_setuid(task, process->user_cred);
        if (nxt_slow_path(ret != NXT_OK)) {
            return NXT_ERROR;
        }
    }

#if (NXT_HAVE_PR_SET_NO_NEW_PRIVS)
    if (nxt_slow_path(process->isolation.new_privs == 0
                      && prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0) != 0))
    {
        nxt_alert(task, "failed to set no_new_privs %E", nxt_errno);
        return NXT_ERROR;
    }
#endif

    /*
     * Last: nothing after this point in any child needs a capability,
     * and everything before it might.  PR_SET_NO_NEW_PRIVS above stops
     * this process *gaining* privilege across execve(); it does not
     * take away what the process already carries, and fork() copies
     * every capability set verbatim, so a unitd that was granted
     * capabilities would otherwise pass them straight to application
     * code.  Main never calls apply_creds() and so never drops -- it
     * binds listeners on every reconfiguration.
     *
     * Its NXT_DECLINED -- a filtered capset(), sets still full -- is
     * passed through rather than folded into either NXT_OK or
     * NXT_ERROR, because the two callers answer it differently: see
     * nxt_process_created_ok() and nxt_process_core_setup().
     */

    return nxt_capability_drop(task);
}


static nxt_int_t
nxt_process_send_ready(nxt_task_t *task, nxt_process_t *process)
{
    nxt_int_t  ret;

    ret = nxt_port_socket_write(task, process->parent_port,
                                NXT_PORT_MSG_PROCESS_READY,
                                -1, process->stream, 0, NULL);

    if (nxt_slow_path(ret != NXT_OK)) {
        nxt_alert(task, "%s failed to send READY message", process->name);
        return NXT_ERROR;
    }

    nxt_debug(task, "%s sent ready", process->name);

    return NXT_OK;
}


/*
 * Linux glibc 2.2 posix_spawn() is implemented via fork()/execve().
 * Linux glibc 2.4 posix_spawn() without file actions and spawn
 * attributes uses vfork()/execve().
 *
 * On FreeBSD 8.0 posix_spawn() is implemented via vfork()/execve().
 *
 * Solaris 10:
 *   In the Solaris 10 OS, posix_spawn() is currently implemented using
 *   private-to-libc vfork(), execve(), and exit() functions.  They are
 *   identical to regular vfork(), execve(), and exit() in functionality,
 *   but they are not exported from libc and therefore don't cause the
 *   deadlock-in-the-dynamic-linker problem that any multithreaded code
 *   outside of libc that calls vfork() can cause.
 *
 * On MacOSX 10.5 (Leoprad) and NetBSD 6.0 posix_spawn() is implemented
 * as syscall.
 */

nxt_pid_t
nxt_process_execute(nxt_task_t *task, char *name, char **argv, char **envp)
{
    nxt_pid_t  pid;

    nxt_debug(task, "posix_spawn(\"%s\")", name);

    if (posix_spawn(&pid, name, NULL, NULL, argv, envp) != 0) {
        nxt_alert(task, "posix_spawn(\"%s\") failed %E", name, nxt_errno);
        return -1;
    }

    return pid;
}


nxt_int_t
nxt_process_daemon(nxt_task_t *task)
{
    nxt_fd_t      fd;
    nxt_pid_t     pid;
    const char    *msg;

    fd = -1;

    /*
     * fork() followed by a parent process's exit() detaches a child process
     * from an init script or terminal shell process which has started the
     * parent process and allows the child process to run in background.
     */

    pid = fork();

    switch (pid) {

    case -1:
        msg = "fork() failed %E";
        goto fail;

    case 0:
        /* A child. */
        break;

    default:
        /* A parent. */
        nxt_debug(task, "fork(): %PI", pid);
        exit(0);
        nxt_unreachable();
    }

    nxt_pid = getpid();

    /* Clean inherited cached thread tid. */
    task->thread->tid = 0;

    nxt_debug(task, "daemon");

    /* Detach from controlling terminal. */

    if (setsid() == -1) {
        nxt_alert(task, "setsid() failed %E", nxt_errno);
        return NXT_ERROR;
    }

    /*
     * Set a sefe umask to give at most 755/644 permissions on
     * directories/files.
     */
    umask(0022);

    /* Redirect STDIN and STDOUT to the "/dev/null". */

    fd = open("/dev/null", O_RDWR);
    if (fd == -1) {
        msg = "open(\"/dev/null\") failed %E";
        goto fail;
    }

    if (dup2(fd, STDIN_FILENO) == -1) {
        msg = "dup2(\"/dev/null\", STDIN) failed %E";
        goto fail;
    }

    if (dup2(fd, STDOUT_FILENO) == -1) {
        msg = "dup2(\"/dev/null\", STDOUT) failed %E";
        goto fail;
    }

    if (fd > STDERR_FILENO) {
        nxt_fd_close(fd);
    }

    return NXT_OK;

fail:

    nxt_alert(task, msg, nxt_errno);

    if (fd != -1) {
        nxt_fd_close(fd);
    }

    return NXT_ERROR;
}


void
nxt_nanosleep(nxt_nsec_t ns)
{
    struct timespec  ts;

    ts.tv_sec = ns / 1000000000;
    ts.tv_nsec = ns % 1000000000;

    (void) nanosleep(&ts, NULL);
}


/*
 * The only way a port is linked into a process's port list.  ->process,
 * ->link and the reference the port holds on the process are set together
 * here and dropped together by nxt_port_release(), so they cannot diverge
 * (#425).  A port that is already paired is refused rather than linked a
 * second time, in every build: a second insert corrupts the list, and an
 * nxt_assert() would compile out of a release build.
 */

void
nxt_process_port_add(nxt_task_t *task, nxt_process_t *process, nxt_port_t *port)
{
    /*
     * A double add is a bug: trap it in a debug build, refuse it in any.
     * link.next reads as "already linked" only because a port is never
     * linked again after nxt_port_release() unlinks it: in a release build
     * nxt_queue_remove() does not clear the link.
     */
    nxt_assert(port->process == NULL && port->link.next == NULL);

    if (nxt_slow_path(port->process != NULL || port->link.next != NULL)) {
        nxt_alert(task, "port %p %d:%d is already paired with a process",
                  port, port->pid, port->id);
        return;
    }

    port->process = process;
    nxt_queue_insert_tail(&process->ports, &port->link);

    nxt_process_use(task, process, 1);
}


nxt_process_type_t
nxt_process_type(nxt_process_t *process)
{
    return nxt_queue_is_empty(&process->ports) ? 0 :
        (nxt_process_port_first(process))->type;
}


/*
 * The caller must hold a reference to the process.  Closing the ports drops
 * the reference each of them holds, so this takes one of its own to survive
 * the loop -- but on a process that has already reached zero that same pair
 * is a fresh 0 -> 1 -> 0 transition, which runs the teardown a second time.
 */

void
nxt_process_close_ports(nxt_task_t *task, nxt_process_t *process)
{
    nxt_port_t  *port, *main_port;

    nxt_process_use(task, process, 1);

    main_port = NULL;

    nxt_process_port_each(process, port) {

        /*
         * Close the main port of an application process last.  The router
         * counts each open port of the process as a reader of the shared
         * queue, and it decides whether to start a replacement when the
         * main port closes.  The runtime holds the main port until
         * nxt_runtime_port_remove() below.
         */

        if (port->main_app_port == port) {
            main_port = port;
            continue;
        }

        nxt_port_close_exited(task, port);

        nxt_runtime_port_remove(task, port);

    } nxt_process_port_loop;

    if (main_port != NULL) {
        nxt_port_close_exited(task, main_port);
        nxt_runtime_port_remove(task, main_port);
    }

    nxt_process_use(task, process, -1);
}


void
nxt_process_quit(nxt_task_t *task, nxt_uint_t exit_status)
{
    nxt_queue_t          *listen;
    nxt_queue_link_t     *link, *next;
    nxt_listen_event_t   *lev;

    nxt_debug(task, "close listen connections");

    listen = &task->thread->engine->listen_connections;

    for (link = nxt_queue_first(listen);
         link != nxt_queue_tail(listen);
         link = next)
    {
        next = nxt_queue_next(link);
        lev = nxt_queue_link_data(link, nxt_listen_event_t, link);
        nxt_queue_remove(link);

        nxt_fd_event_close(task->thread->engine, &lev->socket);
    }

    nxt_runtime_quit(task, exit_status);
}


#if (NXT_USE_CMSG_PID)
static nxt_bool_t nxt_port_router_exited(nxt_runtime_t *rt);
static void nxt_port_kill_unstarted(nxt_task_t *task, nxt_process_t *process);
#endif


/*
 * Announce a port to every peer the send matrix pairs it with, carrying
 * "stream" so that the announcement doubles as the reply to the start RPC
 * the initiator armed.
 *
 * Returns NXT_OK when the announcement that answers that RPC was accepted
 * for delivery, so that the caller can read it as "the start has been
 * answered".
 *
 * That is the announcement addressed to the router, and only that one.  The
 * router owns the registration for every start: it registers the RPC on its
 * own port and then sends START_PROCESS elsewhere -- to main when a
 * prototype has to be forked and to the prototype when a worker has, but the
 * handler is armed on the router port in both cases
 * (nxt_router_start_app_process_handler() registers on the router port it
 * was called with, src/nxt_router.c:5069 and :459;
 * nxt_router_app_prefork() on rt->port_by_type[NXT_PROCESS_ROUTER],
 * src/nxt_router.c:3365).  Main forks the prototype but never owns the RPC
 * for it.  nxt_router_new_port_handler() then feeds a stream-bearing
 * NEW_PORT to nxt_port_rpc_handler() (src/nxt_router.c:788-791), which is
 * what retires the registration.  NXT_OK here means the announcement was
 * queued for the router, not that the router acted on it: a router that has
 * no free descriptor or cannot map the queue of the port refuses the port,
 * see nxt_port_new_port_refused_handler().
 *
 * Aggregating every peer instead would be wrong in the direction that costs
 * correctness: when the prototype announces a worker it writes to main as
 * well as to the router, and a failure to main with the router's write
 * accepted would keep a stream the router has already retired -- exactly the
 * wrapped-counter hazard the caller clears it to avoid.  A failed write to
 * any other peer is logged and does not change the answer; it is a delivery
 * problem for that peer, not evidence about the start.
 *
 * With no router peer at all there is nothing to report on and NXT_OK is the
 * honest answer: an initiator that is not in this runtime has no
 * registration here to keep alive for.  That is the boot-time shape, where
 * main announces the core processes with stream 0 and clearing is a no-op.
 */

/* TODO join with process_ready and move to nxt_main_process.c */
nxt_inline nxt_int_t
nxt_port_send_new_port(nxt_task_t *task, nxt_runtime_t *rt,
    nxt_port_t *new_port, uint32_t stream)
{
    nxt_int_t      ret;
    nxt_port_t     *port;
    nxt_process_t  *process;

#if (NXT_TESTS)
    nxt_port_test_broadcasts++;
#endif

    nxt_debug(task, "new port %d for process %PI",
              new_port->pair[1], new_port->pid);

    ret = NXT_OK;

    nxt_runtime_process_each(rt, process) {

        if (process->pid == new_port->pid || process->pid == nxt_pid
            || nxt_queue_is_empty(&process->ports))
        {
            continue;
        }

        port = nxt_process_port_first(process);

        /*
         * The process has exited, but its record can stay with a message that
         * was not sent.  An exited router must not decide about a start: a
         * new one can be here too.
         */
        if (port->pair[1] == -1) {
            continue;
        }

        if (nxt_proc_send_matrix[port->type][new_port->type]) {
            if (nxt_slow_path(nxt_port_send_port(task, port, new_port, stream)
                              != NXT_OK))
            {
                if (port->type == NXT_PROCESS_ROUTER) {
                    ret = NXT_ERROR;

                } else {
                    nxt_log(task, NXT_LOG_WARN, "failed to announce the port "
                            "of process %PI to process %PI", new_port->pid,
                            port->pid);
                }
            }
        }

    } nxt_runtime_process_loop;

    return ret;
}


/* TODO move to nxt_main_process.c */
void
nxt_port_process_ready_handler(nxt_task_t *task, nxt_port_recv_msg_t *msg)
{
    void           *mem;
    uint32_t       stream;
    nxt_port_t     *port;
    nxt_process_t  *process;
    nxt_runtime_t  *rt;

    rt = task->thread->runtime;

    /* Unreferenced: main and prototype processes run a single engine. */

    /*
     * The lookup stays on msg->port_msg.pid: it is the key of the runtime
     * hash.  The kernel-validated sender PID cannot replace it, because the
     * prototype installs this handler too, and there SCM_CREDENTIALS
     * carries the namespace-local pid of a pid-isolated worker while the
     * hash is keyed on the global one (see nxt_proto_process_created_handler(),
     * which uses the two as distinct values, and nxt_process_create()
     * refusing to register an isolated pid).  It authenticates the resolved
     * process instead, right below.
     */
    process = nxt_runtime_process_find(rt, msg->port_msg.pid);
    if (nxt_slow_path(process == NULL)) {
        nxt_port_recv_msg_close_fds(msg);
        return;
    }

#if (NXT_USE_CMSG_PID)
    /*
     * Authenticate the sender before anything else is read or written: the
     * port socket of the main or the prototype process is duplicated into
     * every child (nxt_proc_keep_matrix[]), the wire pid in the message is
     * chosen by the sender, and the handler below re-points the named
     * process's port at the queue this message carries.  Without this gate
     * any worker can announce a sibling and hand the receiver a shared
     * memory queue of its own making.
     *
     * The credential is compared against process->isolated_pid, and only
     * against it.  isolated_pid is by construction the pid of the process
     * as the receiver sees it -- the fork() return value in
     * nxt_process_create(), left alone when nxt_proto_process_created_handler()
     * rewrites process->pid to the global pid of a pid-isolated worker.
     * Accepting process->pid as well would be a bypass: inside a pid
     * namespace another task whose namespace-local pid happens to equal the
     * victim's global pid would pass, and a compromised worker can fork
     * towards such a collision.
     *
     * A non-positive isolated_pid means the record was not created by a
     * fork() in this process -- nxt_runtime_process_get() only fills
     * ->pid -- so there is nothing to authenticate against and no
     * legitimate PROCESS_READY to lose: a worker announces itself to its
     * parent prototype, and main's own children are all forked by main.
     * Reject rather than compare, so that a cmsg_pid of 0 or the -1 that
     * the shared-memory queue path leaves in place (see
     * nxt_port_queue_read_handler()) cannot match by accident.
     */
    if (nxt_slow_path(process->isolated_pid <= 0
                      || nxt_recv_msg_cmsg_pid(msg) != process->isolated_pid))
    {
        nxt_alert(task, "process %PI sent PROCESS_READY claiming process %PI",
                  nxt_recv_msg_cmsg_pid(msg), msg->port_msg.pid);
        nxt_port_recv_msg_close_fds(msg);
        return;
    }
#endif

    /*
     * A repeated PROCESS_READY from the authenticated owner is not
     * rejected: on ucred and cmsgcred platforms the gate above has already
     * turned a forged repeat into a rejection, and a genuine one has to
     * keep working -- the process may legitimately re-announce a new queue,
     * and refusing it would strand the process on the mapping it has.  It
     * replaces the mapping instead, as it did before this check existed,
     * and the previous mapping is released below rather than leaked.
     * nxt_assert() is not used because it compiles out in release builds,
     * leaving no diagnostic at all.
     */
    if (nxt_slow_path(process->state == NXT_PROCESS_STATE_READY)) {
        nxt_log(task, NXT_LOG_WARN, "repeated PROCESS_READY claiming "
                "process %PI", msg->port_msg.pid);
    }

    /*
     * Every guard here rejects before the state is set: a message that is
     * not acted upon must leave no trace.  Marking a process ready and only
     * then rejecting it would make the next, legitimate PROCESS_READY trip
     * the guard above -- and, before the start stream was tied to the
     * announcement at the tail of this handler, would have let
     * nxt_main_process_sigchld_handler() clear the start stream of a process
     * that never finished starting, dropping the REMOVE_PID that cancels the
     * pending start RPC.
     */
    if (nxt_slow_path(nxt_queue_is_empty(&process->ports))) {
        nxt_log(task, NXT_LOG_WARN, "PROCESS_READY claiming process %PI, "
                "which has no ports", msg->port_msg.pid);
        nxt_port_recv_msg_close_fds(msg);
        return;
    }

    /*
     * The start already failed and the process was killed for it.  Acting on
     * a retransmission would signal that pid a second time, and once it has
     * been reaped the pid may name an unrelated process.
     */
    if (nxt_slow_path(process->start_failed)) {
        nxt_log(task, NXT_LOG_WARN, "PROCESS_READY claiming process %PI, "
                "whose start has already failed", msg->port_msg.pid);
        nxt_port_recv_msg_close_fds(msg);
        return;
    }

    port = nxt_process_port_first(process);

    if (msg->fd[0] != -1) {
        mem = nxt_port_queue_mmap(task, msg->fd[0], sizeof(nxt_port_queue_t));

        if (nxt_fast_path(mem != NULL)) {
            /*
             * Release what a previous PROCESS_READY installed, so that
             * replacing the queue does not leak the old mapping and its
             * descriptor.  The size follows nxt_port_close() -- an app
             * queue is mapped for the port with the reserved id.
             */
            if (port->queue_fd != -1) {
                nxt_fd_close(port->queue_fd);
                port->queue_fd = -1;
            }

            if (port->queue != NULL) {
                nxt_mem_munmap(port->queue,
                               (port->id == (nxt_port_id_t) -1)
                                   ? sizeof(nxt_app_queue_t)
                                   : sizeof(nxt_port_queue_t));
                port->queue = NULL;
            }

            port->queue_fd = msg->fd[0];
            port->queue = mem;

            /* The port owns the descriptor now. */
            msg->fd[0] = -1;

        } else if (port->queue != NULL) {
            nxt_log(task, NXT_LOG_WARN, "process %PI ready: cannot map "
                    "the replacement queue, keeping the current one",
                    msg->port_msg.pid);
        }
    }

    /*
     * One test for both ways an application worker can end up with no queue:
     * a descriptor that could not be mapped, and no descriptor at all.
     *
     * The second is not hypothetical.  Only libunit attaches a queue to
     * PROCESS_READY, and it always does (nxt_unit.c:1050) -- the processes
     * that legitimately send fd -1 are the core ones, which announce to main
     * and are not NXT_PROCESS_APP.  But at the receiver's RLIMIT_NOFILE the
     * kernel delivers the payload and the credential while discarding
     * SCM_RIGHTS and setting MSG_CTRUNC, which nothing here inspects, so an
     * authenticated READY can arrive with its descriptor silently gone.
     * Treating that as ready would broadcast the same unreachable port that
     * issue #231 is about, by a different road.
     *
     * A queueless APP port is therefore a failed start either way, and the
     * distinction that matters is not how the descriptor was lost but that
     * the worker cannot be reached on it: no fallback to the socket exists,
     * because a libunit process only delivers a socket message after
     * dequeuing the READ_SOCKET marker that nxt_port_socket_write2() emits
     * under port->queue != NULL.  A queueless sender never emits the marker,
     * its messages are suspended undelivered, and the second one fails the
     * worker with "too many port socket messages".
     *
     * A repeated READY whose replacement mapping failed keeps the queue it
     * has and is not a failed start -- it is excluded here by port->queue.
     */

    if (port->queue == NULL && port->type == NXT_PROCESS_APP) {
#if (NXT_USE_CMSG_PID)
        /*
         * The whole arm, not only the kill, is confined to the
         * platforms that authenticate the sender.  Every step of it
         * is destructive -- it refuses the announcement, strands the
         * process at CREATED and signals it -- and none of that is
         * safe to do on a message that cannot be attributed.
         *
         * Acting on an unauthenticated message would also be worse
         * than the bug it fixes: without the kill below there is
         * nothing to reap the worker, so the prototype never sends
         * the REMOVE_PID that fails the start, and the latch refuses
         * every retransmission -- a start pending forever rather
         * than one that fails. Elsewhere the old behaviour stands
         * until NEW_PORT and PROCESS_READY carry provenance
         * everywhere; that is issue #223.
         */

        nxt_alert(task, "process %PI ready: cannot map the queue; "
                  "failing the start", msg->port_msg.pid);

        /*
         * The tail below is not reached, so close what the sender
         * attached here instead: the descriptor that could not be
         * mapped, and fd[1], which this handler never uses.
         */
        nxt_port_recv_msg_close_fds(msg);

        /*
         * A retransmitted PROCESS_READY must not signal again: the
         * pid has been killed and, once reaped, may name an
         * unrelated process.  The state cannot carry this, because
         * the process has to stay at CREATED.
         */
        process->start_failed = 1;

        /*
         * The kill only fails the start if somebody notices the
         * death, and the prototype's SIGCHLD handler notifies the
         * others for any state but CREATING
         * (nxt_application.c:907).
         *
         * The record is normally CREATED by then: the worker sends
         * PROCESS_CREATED first (nxt_process.c:918) and the
         * prototype sets the state when it handles it
         * (nxt_application.c:769).  Both messages travel the same
         * socketpair, so READY cannot overtake CREATED: if that write
         * hits EAGAIN, the worker waits in nxt_port_socket_flush()
         * before it enters init->start.  It can however be LOST if
         * the write fails, for lack of memory, and libunit sends
         * READY regardless.  The record is then still CREATING here.
         *
         * Advancing it is what guarantees the REMOVE_PID that
         * carries the start stream; leaving it at CREATING would
         * kill the worker and still leave the start pending, which
         * is the wedge this arm exists to end.
         *
         * CREATED, not READY: it never became usable.  The start
         * stream survives either way -- this arm returns above the
         * announcement at the tail of this handler, which is the
         * only thing that clears it -- so the REMOVE_PID this
         * guarantees still carries it.
         */
        if (process->state == NXT_PROCESS_STATE_CREATING) {
            process->state = NXT_PROCESS_STATE_CREATED;
        }

        /*
         * The process is left at CREATED because nothing about it
         * ever became ready, and that costs the release nothing:
         * an app worker announces itself to the prototype, whose
         * SIGCHLD handler notifies the others whenever the state is
         * anything but CREATING (nxt_application.c:907), so CREATED
         * and READY travel the same path.  The stream that REMOVE_PID
         * carries -- the one the router turns into the start's
         * RPC_ERROR -- was set by the prototype when it forked the
         * worker (nxt_application.c:672) and is untouched here.
         */
        nxt_port_kill_unstarted(task, process);

        return;
#else
        /*
         * See above: with no kernel-validated sender pid the start
         * cannot be failed safely, so the announcement stands and
         * the port stays unreachable.  This is issue #231 as it was.
         */
        nxt_alert(task, "process %PI ready: cannot map the queue; "
                  "the process cannot be reached on this port",
                  msg->port_msg.pid);
#endif
    }

    /*
     * Set below the mapping, not above it: a PROCESS_READY that cannot be
     * acted upon must leave the process at CREATED (see the failure arm).
     * Core processes -- router, controller, prototype -- send fd -1 and skip
     * the block entirely, so they become READY here as they always did.
     */
    process->state = NXT_PROCESS_STATE_READY;

    nxt_debug(task, "process %PI ready", msg->port_msg.pid);

    /*
     * Close whatever the sender attached and the port did not take over:
     * fd[1] is never used here, and fd[0] survives a failed mapping.
     */
    nxt_port_recv_msg_close_fds(msg);

    /*
     * Retire the start stream, but only once the announcement that answers
     * it has actually gone out.
     *
     * ->stream is the RPC the initiator armed for this start.  While it is
     * set, nxt_port_remove_notify_others() puts it into the REMOVE_PID that
     * reports this process's death, and nxt_router_remove_pid_handler()
     * turns a stream-bearing REMOVE_PID into an RPC_ERROR
     * (src/nxt_router.c).  That is the right fallback for a start
     * that never completed, and a liability afterwards: stream identifiers
     * come from one 32-bit counter (nxt_stream_ident, src/nxt_port_rpc.c,
     * bumped in nxt_port_rpc_register_handler_ex()) that every request also
     * draws on (nxt_router_process_http_request()), so once it wraps, an
     * ordinary worker exit would fail whatever live RPC has inherited the
     * number.  The reachable collision set is small -- the retype lands on
     * the router's main port, which holds start, prefork, listen-socket and
     * access-log registrations, while request RPCs live on the worker
     * threads' engine ports -- but it is not empty.
     *
     * Zeroing on the READY state alone is what this deliberately is not.
     * The state is set above and the announcement is sent here, and in
     * between the start RPC has not been retired by anything -- so a
     * PROCESS_READY whose NEW_PORT could not be written would lose both the
     * reply and the REMOVE_PID fallback, and leave the initiator waiting
     * forever.  That is the wedge issue #231 is about, re-entered through a
     * corner.  Keyed on the send instead, the stream survives exactly the
     * cases that still need it.  See issue #271.
     *
     * nxt_main_process_sigchld_handler() used to do this, later and on the
     * state; it no longer needs to, and main gets the same treatment here
     * because it runs the same handler for its own children.
     *
     * The stream announced is process->stream, the value this process itself
     * registered when it forked the child (nxt_main_start_process_handler()
     * and nxt_proto_start_process_handler()), not the one the message
     * carries.  A child echoes the stream it inherited across the fork
     * (nxt_process_send_ready(), src/nxt_process.c:1203), so for a healthy
     * child the two are the same number -- but the wire field is written by
     * the sender, and the sender gate above authenticates who sent the
     * message, not what it says.  A child that named a different stream, or
     * zero, would otherwise have the announcement carry a number no
     * registration is waiting on while this cleared the one that is: the
     * router would never retire the real start, and the REMOVE_PID that is
     * the remaining fallback would carry nothing.  Announcing the registered
     * value and clearing that same value keeps the reply and the fallback
     * describing one start.
     *
     * A mismatch is logged rather than refused.  Refusing would strand the
     * start the receiver knows about, which is the failure this is avoiding;
     * announcing the authoritative stream answers it correctly and leaves a
     * record that a child sent something it should not have.
     */
    stream = process->stream;

    if (nxt_slow_path(msg->port_msg.stream != stream)) {
        nxt_log(task, NXT_LOG_WARN, "process %PI sent PROCESS_READY naming "
                "start stream #%uD, but it was started for stream #%uD; "
                "answering the latter", msg->port_msg.pid,
                msg->port_msg.stream, stream);
    }

    if (nxt_fast_path(nxt_port_send_new_port(task, rt, port, stream)
                      == NXT_OK))
    {
        if (stream != 0) {
            process->announced_stream = stream;
        }

        process->stream = 0;
        return;
    }

#if (NXT_USE_CMSG_PID)
    /*
     * The router does not know this process, so nothing else ends it.  Its
     * death ends the start.  A process without a start stream is not killed:
     * it is a core process, or it has already started.  If the router has
     * exited, no start waits, and the process gets a QUIT.
     */
    if (stream != 0 && !nxt_port_router_exited(rt)) {
        nxt_alert(task, "process %PI ready: cannot send its port to the "
                  "router; failing the start", process->pid);

        process->start_failed = 1;

        nxt_port_kill_unstarted(task, process);
    }
#endif
}


#if (NXT_USE_CMSG_PID)

/*
 * Whether the router has exited.  Either its port has been removed, or the
 * last write to the port has failed for this reason.  A new router has a new
 * port.
 */

static nxt_bool_t
nxt_port_router_exited(nxt_runtime_t *rt)
{
    nxt_port_t  *port;

    port = rt->port_by_type[NXT_PROCESS_ROUTER];

    if (port == NULL) {
        return 1;
    }

    switch (port->socket.error) {

    case NXT_EPIPE:
    case NXT_ECONNRESET:
    case NXT_ECONNREFUSED:
    case NXT_ENOTCONN:
        return 1;

    default:
        return 0;
    }
}


/*
 * Kills a child whose start has failed.  The REMOVE_PID that reports its
 * death carries process->stream, and the router ends the start with an error.
 */

static void
nxt_port_kill_unstarted(nxt_task_t *task, nxt_process_t *process)
{
    /*
     * isolated_pid is the pid as this process sees it.  Inside a pid
     * namespace it differs from the global one.  kill(0) would signal the
     * whole process group of the caller.
     */
    if (nxt_slow_path(process->isolated_pid <= 0)) {
        return;
    }

    if (kill(process->isolated_pid, SIGKILL) == -1) {
        /*
         * ESRCH is ordinary here: the process may already have exited with
         * a SIGCHLD still pending.
         */
        nxt_log(task, (nxt_errno == ESRCH) ? NXT_LOG_INFO : NXT_LOG_ALERT,
                "kill(%PI, SIGKILL) failed for a process whose start "
                "failed %E", process->isolated_pid, nxt_errno);
    }
}


/*
 * The router could not take the port of a child that this process, main or a
 * prototype, started.  The child runs, but no request can reach it.  It is
 * killed, and its death ends the start.  An error alone would end the start,
 * too, but the child would stay, and the router would start one more process
 * for each request.
 */

void
nxt_port_new_port_refused_handler(nxt_task_t *task, nxt_port_recv_msg_t *msg)
{
    nxt_pid_t           pid;
    nxt_port_t          *router_port;
    nxt_process_t       *process;
    nxt_runtime_t       *rt;
    nxt_process_type_t  type;

    nxt_port_recv_msg_close_fds(msg);

    rt = task->thread->runtime;
    router_port = rt->port_by_type[NXT_PROCESS_ROUTER];

    /*
     * The router has the pid 0 for a prototype in a pid namespace, see
     * nxt_proto_start_process_sender_ok().
     */
    if (nxt_slow_path(router_port == NULL
                      || nxt_recv_msg_cmsg_pid(msg)
                         != (rt->is_pid_isolated ? 0 : router_port->pid)
                      || msg->port_msg.stream == 0
                      || nxt_buf_used_size(msg->buf) != sizeof(pid)))
    {
        nxt_alert(task, "process %PI sent a bad new port refusal; ignored",
                  nxt_recv_msg_cmsg_pid(msg));
        return;
    }

    nxt_memcpy(&pid, msg->buf->mem.pos, sizeof(pid));

    process = nxt_runtime_process_find(rt, pid);

    if (process == NULL
        || process->announced_stream != msg->port_msg.stream)
    {
        /*
         * It has exited, and its REMOVE_PID had no stream.  A process that
         * was announced with another stream is a new one with the same pid.
         * Streams are 32-bit and wrap, but a late refusal cannot meet the same
         * number again: the router sends refusals and start requests to this
         * process over one socket, so the refusal is read before any start
         * that the router requested after it.
         */

        (void) nxt_port_socket_write(task, router_port, NXT_PORT_MSG_RPC_ERROR,
                                     -1, msg->port_msg.stream, 0, NULL);
        return;
    }

    type = nxt_process_type(process);

    if (nxt_slow_path(type != NXT_PROCESS_PROTOTYPE
                      && type != NXT_PROCESS_APP))
    {
        nxt_alert(task, "the router refused the port of process %PI, which is "
                  "not an application process; ignored", pid);
        return;
    }

    if (process->start_failed) {
        /* It has been killed, and the log says why. */
        return;
    }

    nxt_alert(task, "the router could not take the port of process %PI; "
              "failing the start", pid);

    /* nxt_port_process_ready_handler() cleared it. */
    process->stream = msg->port_msg.stream;
    process->start_failed = 1;

    nxt_port_kill_unstarted(task, process);
}

#endif
