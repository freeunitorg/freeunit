
/*
 * Copyright (C) Igor Sysoev
 * Copyright (C) NGINX, Inc.
 */

#ifndef _NXT_PROCESS_H_INCLUDED_
#define _NXT_PROCESS_H_INCLUDED_

#if (NXT_HAVE_LINUX_NS)
#include <unistd.h>
#include <nxt_clone.h>
#endif


typedef pid_t            nxt_pid_t;


typedef struct nxt_common_app_conf_s nxt_common_app_conf_t;


typedef struct {
    nxt_runtime_t              *rt;
} nxt_discovery_init_t;


typedef struct {
    nxt_str_t                  conf;
#if (NXT_TLS)
    nxt_array_t                *certs;
#endif
#if (NXT_HAVE_NJS)
    nxt_array_t                *scripts;
#endif
} nxt_controller_init_t;


typedef union {
    void                       *discovery;
    nxt_controller_init_t      controller;
    void                       *router;
    nxt_common_app_conf_t      *app;
} nxt_process_data_t;


typedef enum {
    NXT_PROCESS_STATE_CREATING = 0,
    NXT_PROCESS_STATE_CREATED,
    NXT_PROCESS_STATE_READY,
} nxt_process_state_t;


typedef struct nxt_port_mmap_s  nxt_port_mmap_t;
typedef struct nxt_process_s    nxt_process_t;
typedef struct nxt_cgroup_s     nxt_cgroup_t;
typedef void (*nxt_isolation_cleanup_t)(nxt_task_t *task,
    nxt_process_t *process);
typedef void (*nxt_cgroup_cleanup_t)(nxt_task_t *task,
    const nxt_process_t *process);


typedef struct {
    nxt_thread_mutex_t  mutex;
    uint32_t            size;
    uint32_t            cap;
    nxt_port_mmap_t     *elts;
} nxt_port_mmaps_t;


typedef struct {
    uint8_t             language_deps;      /* 1-bit */
    uint8_t             tmpfs;              /* 1-bit */
    uint8_t             procfs;             /* 1-bit */
} nxt_process_automount_t;


struct nxt_cgroup_s {
    char  *path;
    /*
     * Resolved cgroup directory cached by nxt_cgroup_proc_add() so
     * nxt_cgroup_cleanup() does not need to re-resolve via
     * /proc/<pid>/cgroup after the child has already exited (which
     * would fail with ENOENT and leak cgroup directories).
     */
    char  *resolved_path;
};


typedef struct {
    u_char                   *rootfs;
    nxt_process_automount_t  automount;
    nxt_array_t              *mounts;     /* of nxt_mount_t */

    nxt_isolation_cleanup_t  cleanup;

    nxt_cgroup_cleanup_t     cgroup_cleanup;
#if (NXT_HAVE_CGROUP)
    nxt_cgroup_t             cgroup;
#endif

#if (NXT_HAVE_LINUX_NS)
    nxt_clone_t              clone;
#endif

#if (NXT_HAVE_CLONE_NEWNS)
    /* CLONE_NEWNS is set for the mounts only: the root is a chroot(). */
    uint8_t                  automount_ns;  /* 1 bit */
#endif

#if (NXT_HAVE_PR_SET_NO_NEW_PRIVS)
    uint8_t                  new_privs;   /* 1 bit */
#endif
} nxt_process_isolation_t;


struct nxt_process_s {
    nxt_pid_t                pid;
    nxt_queue_t              ports;      /* of nxt_port_t.link */
    nxt_process_state_t      state;
    nxt_bool_t               registered;

    /*
     * Changed only by atomic operations.  It reaches zero only under
     * rt->processes_mutex; see nxt_process_use().
     */
    nxt_atomic_t             use_count;

    /*
     * Latched, under rt->processes_mutex, when use_count reaches zero.  A
     * second drop to zero is not detectable from use_count or registered --
     * a resurrect-then-release leaves both at their post-teardown values --
     * so nxt_process_use() tests this and refuses the second teardown.
     */
    nxt_bool_t               released;

    /*
     * Latched when the start has failed and the process was killed for it:
     * a PROCESS_READY could not be acted upon, or its port could not be sent
     * (nxt_port_process_ready_handler()), or the router could not take the
     * port (nxt_port_new_port_refused_handler()).  A retransmitted
     * PROCESS_READY must not re-enter that arm and signal a pid that has
     * already been killed -- and, once reaped, may name an unrelated
     * process.
     *
     * The state cannot carry this, because the process is left at CREATED.
     * Set only where the sender of these messages can be authenticated
     * (NXT_USE_CMSG_PID); elsewhere those arms are not reachable, so
     * nothing ever latches it.
     */
    nxt_bool_t               start_failed;

    nxt_port_mmaps_t         incoming;


    nxt_pid_t                isolated_pid;

    /*
     * The pid of this process inside the pid namespace of the prototype
     * that forked it.  Only main sets it, from the WHOAMI header; 0 means
     * "no name".  ->pid stays the global key.  See REMOVE_CHILD_PID in
     * src/nxt_main_process.c.
     */
    nxt_pid_t                parent_ns_pid;

    /*
     * The stderr of this worker is the "stderr" file of its application, not
     * the main log.  nxt_app_set_logs() sets it in the worker when it has
     * opened the file, and main gets it with WHOAMI.
     */
    nxt_bool_t               own_stderr;

    /*
     * The start stream that was announced to the router with the port.  A
     * refusal of the port has to name it, because the pid alone can belong to
     * a newer process.  The router keeps it too, for child_quit.
     */
    uint32_t                 announced_stream;

    /*
     * Main has reaped this process.  The record stays while a port of it
     * is held, so a message that it sent before it exited can still be
     * read.
     */
    nxt_bool_t               reaped;

    /* The router has asked it to exit, see nxt_port_replace_sender(). */
    nxt_bool_t               replaced;

    /*
     * Whether and when the process was first told to quit.  The prototype
     * also notes that it was killed for not exiting, see
     * nxt_proto_child_quit(), and the router what is still to be sent, see
     * nxt_router_app_quit_again().
     */
    nxt_msec_t               quit_time;
    uint8_t                  quit_sent;      /* 1 bit */
    uint8_t                  quit_killed;    /* 1 bit */
    uint8_t                  quit_unsent;    /* 1 bit */

    /*
     * The shared queue that an application process reads, as in
     * nxt_request_rpc_data_t.queue_number.  0: none.
     */
    uint32_t                 queue_number;

    /* The prototype that the router had when the process registered, or 0. */
    nxt_pid_t                proto_pid;

    const char               *name;
    nxt_port_t               *parent_port;

    /*
     * The start request this process was forked to satisfy: ->stream is the
     * initiator's RPC stream, and ->stream_pid/->stream_port address the port
     * that RPC is registered on.  A creator that can be left holding the only
     * armed handler for a child records all three -- the prototype does, in
     * nxt_proto_start_process_handler() -- so that a child which dies before
     * anything else can report it still gets answered.
     */
    uint32_t                 stream;
    nxt_pid_t                stream_pid;
    nxt_port_id_t            stream_port;

    nxt_mp_t                 *mem_pool;
    nxt_credential_t         *user_cred;

    nxt_queue_t              children;   /* of nxt_process_t.link */
    nxt_queue_link_t         link;       /* for nxt_process_t.children */

    /*
     * Used only by nxt_runtime_process_release() to hand the teardown to
     * rt->main_engine, at which point the process is unlinked with use_count
     * 0 and nothing else can reach it.  Embedded rather than allocated so
     * that deferring the free cannot itself fail.
     */
    nxt_work_t               free_work;

    nxt_process_data_t       data;

    nxt_process_isolation_t  isolation;
};


typedef nxt_int_t (*nxt_process_prefork_t)(nxt_task_t *task,
    nxt_process_t *process, nxt_mp_t *mp);
typedef nxt_int_t (*nxt_process_postfork_t)(nxt_task_t *task,
    nxt_process_t *process, nxt_mp_t *mp);
typedef nxt_int_t (*nxt_process_setup_t)(nxt_task_t *task,
    nxt_process_t *process);
typedef nxt_int_t (*nxt_process_start_t)(nxt_task_t *task,
    nxt_process_data_t *data);


typedef struct {
    const char                 *name;
    nxt_process_type_t         type;

    nxt_process_prefork_t      prefork;

    nxt_process_setup_t        setup;
    nxt_process_start_t        start;

    uint8_t                    restart; /* 1-bit */

    const nxt_port_handlers_t  *port_handlers;
    const nxt_sig_event_t      *signals;

    nxt_queue_t                *siblings;
} nxt_process_init_t;


extern uint8_t  nxt_proc_keep_matrix[NXT_PROCESS_MAX][NXT_PROCESS_MAX];
extern uint8_t  nxt_proc_send_matrix[NXT_PROCESS_MAX][NXT_PROCESS_MAX];
extern uint8_t  nxt_proc_remove_notify_matrix[NXT_PROCESS_MAX][NXT_PROCESS_MAX];

NXT_EXPORT nxt_pid_t nxt_process_execute(nxt_task_t *task, char *name,
    char **argv, char **envp);
NXT_EXPORT nxt_int_t nxt_process_daemon(nxt_task_t *task);
NXT_EXPORT void nxt_nanosleep(nxt_nsec_t ns);

NXT_EXPORT void nxt_process_arguments(nxt_task_t *task, char **orig_argv,
    char ***orig_envp);

#define nxt_process_init(process)                                             \
    (nxt_pointer_to(process, sizeof(nxt_process_t)))

#define nxt_process_port_remove(port)                                         \
    nxt_queue_remove(&port->link)

#define nxt_process_port_first(process)                                       \
    nxt_queue_link_data(nxt_queue_first(&process->ports), nxt_port_t, link)

/*
 * Take a process off its parent's "children" queue.  link.next == NULL means
 * "not linked", which the release build of nxt_queue_remove() does not set,
 * so it is set here.  Safe to call twice.
 */
nxt_inline void
nxt_process_unlink(nxt_process_t *process)
{
    if (process->link.next != NULL) {
        nxt_queue_remove(&process->link);
        process->link.next = NULL;
    }
}

NXT_EXPORT void nxt_process_port_add(nxt_task_t *task, nxt_process_t *process,
    nxt_port_t *port);

#define nxt_process_port_each(process, port)                                   \
    nxt_queue_each(port, &process->ports, nxt_port_t, link)

#define nxt_process_port_loop                                                 \
    nxt_queue_loop

nxt_process_t *nxt_process_new(nxt_runtime_t *rt);
nxt_msec_t nxt_process_quit_clock(nxt_task_t *task);
nxt_msec_t nxt_process_quit_elapsed(nxt_msec_t now, nxt_msec_t quit_time);
void nxt_process_use(nxt_task_t *task, nxt_process_t *process, int i);
nxt_int_t nxt_process_init_start(nxt_task_t *task, nxt_process_init_t init);
nxt_int_t nxt_process_start(nxt_task_t *task, nxt_process_t *process);
nxt_process_type_t nxt_process_type(nxt_process_t *process);

void nxt_process_use(nxt_task_t *task, nxt_process_t *process, int i);

void nxt_process_close_ports(nxt_task_t *task, nxt_process_t *process);

void nxt_process_quit(nxt_task_t *task, nxt_uint_t exit_status);
void nxt_signal_quit_handler(nxt_task_t *task, nxt_port_recv_msg_t *msg);

nxt_int_t nxt_process_core_setup(nxt_task_t *task, nxt_process_t *process);
nxt_int_t nxt_process_creds_set(nxt_task_t *task, nxt_process_t *process,
    nxt_str_t *user, nxt_str_t *group);
nxt_int_t nxt_process_apply_creds(nxt_task_t *task, nxt_process_t *process);

rlim_t nxt_process_nofile_target(rlim_t cur, rlim_t max);
nxt_int_t nxt_process_nofile_raise(nxt_task_t *task);

#if (NXT_TESTS)
nxt_int_t nxt_process_test_do_start(nxt_task_t *task, nxt_process_t *process);
void nxt_process_test_nofile_failure(nxt_err_t err);
#if (NXT_HAVE_LINUX_NS)
nxt_int_t nxt_process_test_pipe_timer(nxt_fd_t fd, short event);
#endif
#endif

#if (NXT_HAVE_SETPROCTITLE)

#define nxt_process_title(task, fmt, ...)                                     \
    setproctitle(fmt, __VA_ARGS__)

#elif (NXT_LINUX || NXT_SOLARIS || NXT_MACOSX)

#define NXT_SETPROCTITLE_ARGV  1
NXT_EXPORT void nxt_process_title(nxt_task_t *task, const char *fmt, ...);

#endif


#define nxt_sched_yield()                                                     \
    sched_yield()

/*
 * Solaris declares abort() as __NORETURN,
 * raise(SIGABRT) is mostly the same.
 */

#define nxt_abort()                                                           \
    (void) raise(SIGABRT)


NXT_EXPORT extern nxt_pid_t  nxt_pid;
NXT_EXPORT extern nxt_pid_t  nxt_ppid;
NXT_EXPORT extern nxt_uid_t  nxt_euid;
NXT_EXPORT extern nxt_gid_t  nxt_egid;
NXT_EXPORT extern char       **nxt_process_argv;
NXT_EXPORT extern char       ***nxt_process_environ;


#endif /* _NXT_PROCESS_H_INCLUDED_ */
