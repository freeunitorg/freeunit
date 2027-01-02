
/*
 * Copyright (C) Max Romanov
 * Copyright (C) Igor Sysoev
 * Copyright (C) Valentin V. Bartenev
 * Copyright (C) NGINX, Inc.
 */

#include <nxt_main.h>
#include <nxt_runtime.h>
#include <nxt_main_process.h>
#include <nxt_router.h>
#include <nxt_http.h>
#include <nxt_application.h>
#include <nxt_unit.h>
#include <nxt_port_memory_int.h>
#include <nxt_isolation.h>

#include <glob.h>

#if (NXT_HAVE_PR_SET_NO_NEW_PRIVS)
#include <sys/prctl.h>
#endif


#ifdef WCOREDUMP
#define NXT_WCOREDUMP(s) WCOREDUMP(s)
#else
#define NXT_WCOREDUMP(s) 0
#endif


typedef struct {
    nxt_app_type_t  type;
    nxt_str_t       name;
    nxt_str_t       version;
    nxt_str_t       file;
    nxt_array_t     *mounts;
} nxt_module_t;


/* A module that the parent got from a discovery child. */

typedef struct {
    nxt_conf_value_t  *obj;
    nxt_app_type_t    type;
    nxt_str_t         version;
    nxt_str_t         file;
} nxt_discovery_record_t;


/*
 * The parent accepts at most NXT_DISCOVERY_RECORD_MAX bytes from a
 * discovery child.  Its buffer has one byte more, to see a longer text.
 * A child that skipped its module, and logged why, sends an empty array.
 * The limit is above the usual pipe size: the parent reads while the child
 * writes, so the text does not have to fit in the pipe.
 */
#define NXT_DISCOVERY_RECORD_MAX  (256 * 1024)


static nxt_int_t nxt_discovery_start(nxt_task_t *task,
    nxt_process_data_t *data);
static nxt_buf_t *nxt_discovery_modules(nxt_task_t *task, const char *path);
static nxt_int_t nxt_discovery_fork(nxt_task_t *task, nxt_mp_t *mp,
    nxt_array_t *records, const char *name, u_char *buf);
static nxt_int_t nxt_discovery_add(nxt_task_t *task, nxt_array_t *records,
    nxt_conf_value_t *obj, const char *name);
static void nxt_discovery_child(nxt_task_t *task, nxt_fd_t fd,
    const char *name);
static nxt_buf_t *nxt_discovery_json(nxt_task_t *task, nxt_mp_t *mp,
    nxt_array_t *modules);
static nxt_int_t nxt_discovery_module(nxt_task_t *task, nxt_mp_t *mp,
    nxt_array_t *modules, const char *name);
static void nxt_discovery_completion_handler(nxt_task_t *task, void *obj,
    void *data);
static void nxt_discovery_quit(nxt_task_t *task, nxt_port_recv_msg_t *msg,
    void *data);
static nxt_app_module_t *nxt_app_module_load(nxt_task_t *task,
    const char *name);
static nxt_int_t nxt_proto_setup(nxt_task_t *task, nxt_process_t *process);
static nxt_int_t nxt_proto_start(nxt_task_t *task, nxt_process_data_t *data);
static nxt_int_t nxt_app_setup(nxt_task_t *task, nxt_process_t *process);
static nxt_int_t nxt_app_set_environment(nxt_conf_value_t *environment);
static void nxt_proto_start_process_handler(nxt_task_t *task,
    nxt_port_recv_msg_t *msg);
static void nxt_proto_quit_handler(nxt_task_t *task, nxt_port_recv_msg_t *msg);
static void nxt_proto_process_created_handler(nxt_task_t *task,
    nxt_port_recv_msg_t *msg);
static void nxt_proto_quit_children(nxt_task_t *task);
static void nxt_proto_report_child_pid(nxt_task_t *task,
    nxt_process_t *process, nxt_uint_t level);
static void nxt_proto_kill_silent(nxt_task_t *task, void *obj, void *data);
static void nxt_proto_child_quit_handler(nxt_task_t *task,
    nxt_port_recv_msg_t *msg);
static void nxt_proto_child_quit(nxt_process_t *process, nxt_msec_t quit_time,
    nxt_msec_t now);
static void nxt_proto_quit_expire(nxt_task_t *task, void *obj, void *data);
static nxt_process_t *nxt_proto_process_find(nxt_task_t *task, nxt_pid_t pid);
static void nxt_proto_process_add(nxt_task_t *task, nxt_process_t *process);
static nxt_process_t *nxt_proto_process_remove(nxt_task_t *task, nxt_pid_t pid);
static u_char *nxt_cstr_dup(nxt_mp_t *mp, u_char *dst, u_char *src);
static void nxt_proto_signal_handler(nxt_task_t *task, void *obj, void *data);
static void nxt_proto_sigterm_handler(nxt_task_t *task, void *obj, void *data);
static void nxt_proto_sigchld_handler(nxt_task_t *task, void *obj, void *data);
static void nxt_app_new_port_handler(nxt_task_t *task,
    nxt_port_recv_msg_t *msg);


nxt_str_t  nxt_server = nxt_string(NXT_SERVER);


static uint32_t  compat[] = {
    NXT_VERNUM, NXT_DEBUG,
};


static nxt_lvlhsh_t           nxt_proto_processes;
static nxt_queue_t            nxt_proto_children;
static nxt_bool_t             nxt_proto_exiting;

/*
 * The prototype's own deadline on a quit; see nxt_proto_quit_children().
 * File scope, so its node can never outlive its storage and
 * nxt_timer_disable() is never owed.
 */
static nxt_timer_t            nxt_proto_kill_timer;

/* The "quit_timeout" of the children; see nxt_proto_child_quit(). */
static nxt_timer_t            nxt_proto_quit_timer;

static nxt_app_module_t       *nxt_app;
static nxt_common_app_conf_t  *nxt_app_conf;


#if (NXT_TESTS)
/* Counts what nxt_app_gate_handler() does, for src/test/nxt_app_gate_test.c. */
static nxt_uint_t  nxt_app_test_gate_msgs_accepted;
static nxt_uint_t  nxt_app_test_gate_msgs_refused;
#endif


/*
 * The prototype and discovery processes get a copy of the main port socket,
 * so any process that holds one -- an application worker among them -- can
 * write to their ports.  NEW_PORT and REMOVE_PID change the record of another
 * process, and only the main process sends them here: main announces ports to
 * these processes and, per nxt_proc_remove_notify_matrix, is the one that
 * reports a death to the prototype (the discovery process is sent none at
 * all).  Gate both types on the kernel-validated sender (SCM_CREDENTIALS where
 * the platform gives it, else the header pid), so a worker cannot forge one to
 * corrupt the process records -- as nxt_main_gate_handler() does for the main
 * port.
 *
 * The credential the kernel writes is relative to the receiver's pid
 * namespace, so the comparison has two arms, exactly as
 * nxt_proto_start_process_sender_ok() does below for START_PROCESS:
 *
 *  - Sharing main's namespace, main is an ordinary visible process and the
 *    credential is its global pid, which is what rt->port_by_type[] is keyed
 *    on.
 *
 *  - Under "isolation": {"namespaces": {"pid": true}} the prototype is the
 *    init of its own namespace (nxt_process.c) and main lives in an ancestor
 *    of it, so main has no pid there: the kernel translates its credential to
 *    0 (pid_vnr() returns 0 outside the receiver's namespace).  Comparing
 *    against main's global pid would then refuse every legitimate NEW_PORT and
 *    REMOVE_PID -- so an isolated prototype would never clear a dead router's
 *    ports or process record.  The prototype's workers are forked inside this
 *    namespace and present a non-zero namespace-local pid, so a credential of
 *    0 is what "from outside this namespace" looks like and a worker can never
 *    present it; that set is main and the router, both trusted core processes
 *    (nxt_proc_keep_matrix[] keeps only those two in a worker), and neither a
 *    forged REMOVE_PID from a worker nor a NEW_PORT it fabricates gets in.
 */

static void
nxt_app_gate_handler(nxt_task_t *task, nxt_port_recv_msg_t *msg)
{
    nxt_bool_t     from_main;
    nxt_pid_t      sender;
    nxt_port_t     *main_port;
    nxt_runtime_t  *rt;

    rt = task->thread->runtime;
    sender = nxt_recv_msg_cmsg_pid(msg);

    if (rt->is_pid_isolated) {
        from_main = (sender == 0);

    } else {
        main_port = rt->port_by_type[NXT_PROCESS_MAIN];
        from_main = (main_port != NULL && sender == main_port->pid);
    }

    if (nxt_slow_path(!from_main)) {
        nxt_alert(task, "process %PI sent message type %uD; refused: only the "
                  "main process may send it here", sender,
                  (uint32_t) msg->port_msg.type);

#if (NXT_TESTS)
        nxt_app_test_gate_msgs_refused++;
#endif

        nxt_port_recv_msg_close_fds(msg);
        return;
    }

#if (NXT_TESTS)
    nxt_app_test_gate_msgs_accepted++;
#endif

    if (msg->port_msg.type == _NXT_PORT_MSG_REMOVE_PID) {
        nxt_port_remove_pid_handler(task, msg);
        return;
    }

    nxt_app_new_port_handler(task, msg);
}


static const nxt_port_handlers_t  nxt_discovery_process_port_handlers = {
    .quit         = nxt_signal_quit_handler,
    .new_port     = nxt_app_gate_handler,
    .change_file  = nxt_port_change_log_file_handler,
    .mmap         = nxt_port_mmap_handler,
    .data         = nxt_port_data_handler,
    .remove_pid   = nxt_app_gate_handler,
    .rpc_ready    = nxt_port_rpc_handler,
    .rpc_error    = nxt_port_rpc_handler,
};


const nxt_sig_event_t  nxt_prototype_signals[] = {
    nxt_event_signal(SIGHUP,  nxt_proto_signal_handler),
    nxt_event_signal(SIGINT,  nxt_proto_sigterm_handler),
    nxt_event_signal(SIGQUIT, nxt_proto_sigterm_handler),
    nxt_event_signal(SIGTERM, nxt_proto_sigterm_handler),
    nxt_event_signal(SIGCHLD, nxt_proto_sigchld_handler),
    nxt_event_signal_end,
};


static const nxt_port_handlers_t  nxt_proto_process_port_handlers = {
    .quit            = nxt_proto_quit_handler,
    .change_file     = nxt_port_change_log_file_handler,
    .new_port        = nxt_app_gate_handler,
    .process_created = nxt_proto_process_created_handler,
    .process_ready   = nxt_port_process_ready_handler,
    .remove_pid      = nxt_app_gate_handler,
    .start_process   = nxt_proto_start_process_handler,
    .rpc_ready       = nxt_port_rpc_handler,
    .rpc_error       = nxt_port_rpc_handler,
#if (NXT_USE_CMSG_PID)
    .new_port_refused = nxt_port_new_port_refused_handler,
#endif
    .child_quit      = nxt_proto_child_quit_handler,
};


static const nxt_port_handlers_t  nxt_app_process_port_handlers = {
    .quit         = nxt_signal_quit_handler,
    .rpc_ready    = nxt_port_rpc_handler,
    .rpc_error    = nxt_port_rpc_handler,
};


const nxt_process_init_t  nxt_discovery_process = {
    .name           = "discovery",
    .type           = NXT_PROCESS_DISCOVERY,
    .prefork        = NULL,
    .restart        = 0,
    .setup          = nxt_process_core_setup,
    .start          = nxt_discovery_start,
    .port_handlers  = &nxt_discovery_process_port_handlers,
    .signals        = nxt_discovery_signals,
};


const nxt_process_init_t  nxt_proto_process = {
    .type           = NXT_PROCESS_PROTOTYPE,
    .prefork        = nxt_isolation_main_prefork,
    .restart        = 0,
    .setup          = nxt_proto_setup,
    .start          = nxt_proto_start,
    .port_handlers  = &nxt_proto_process_port_handlers,
    .signals        = nxt_prototype_signals,
};


const nxt_process_init_t  nxt_app_process = {
    .type           = NXT_PROCESS_APP,
    .setup          = nxt_app_setup,
    .start          = NULL,
    .prefork        = NULL,
    .restart        = 0,
    .port_handlers  = &nxt_app_process_port_handlers,
    .signals        = nxt_process_signals,
};


/*
 * nxt_port_new_port_handler() hands the queue descriptor of a newly created
 * port to its caller, because only the caller knows whether this process
 * maps port queues.  Neither the discovery nor the prototype process does,
 * so both used the base handler directly and kept every queue descriptor
 * their peer sent open for the life of the process.
 */

static void
nxt_app_new_port_handler(nxt_task_t *task, nxt_port_recv_msg_t *msg)
{
    nxt_port_new_port_handler(task, msg);

    nxt_port_recv_msg_close_fds(msg);
}


#if (NXT_TESTS)

/*
 * Let src/test/nxt_app_gate_test.c drive a message through the real prototype
 * or discovery port handler table, as nxt_port_handler() does, so the test
 * exercises nxt_app_gate_handler() together with the wiring that routes
 * NEW_PORT and REMOVE_PID through it, and reads the counters the gate keeps.
 */

void
nxt_app_test_run_proto_port_handler(nxt_task_t *task, nxt_port_recv_msg_t *msg)
{
    nxt_port_handler_t  handler;

    handler = ((const nxt_port_handler_t *)
               &nxt_proto_process_port_handlers)[msg->port_msg.type];

    handler(task, msg);
}


void
nxt_app_test_run_discovery_port_handler(nxt_task_t *task,
    nxt_port_recv_msg_t *msg)
{
    nxt_port_handler_t  handler;

    handler = ((const nxt_port_handler_t *)
               &nxt_discovery_process_port_handlers)[msg->port_msg.type];

    handler(task, msg);
}


nxt_uint_t
nxt_app_test_gate_accepted(void)
{
    return nxt_app_test_gate_msgs_accepted;
}


nxt_uint_t
nxt_app_test_gate_refused(void)
{
    return nxt_app_test_gate_msgs_refused;
}

#endif


static nxt_int_t
nxt_discovery_start(nxt_task_t *task, nxt_process_data_t *data)
{
    uint32_t       stream;
    nxt_buf_t      *b;
    nxt_int_t      ret;
    nxt_port_t     *main_port, *discovery_port;
    nxt_runtime_t  *rt;

    nxt_log(task, NXT_LOG_INFO, "discovery started");

    rt = task->thread->runtime;

    b = nxt_discovery_modules(task, rt->modules);
    if (nxt_slow_path(b == NULL)) {
        return NXT_ERROR;
    }

    main_port = rt->port_by_type[NXT_PROCESS_MAIN];
    discovery_port = rt->port_by_type[NXT_PROCESS_DISCOVERY];

    stream = nxt_port_rpc_register_handler(task, discovery_port,
                                           nxt_discovery_quit,
                                           nxt_discovery_quit,
                                           main_port->pid, NULL);

    if (nxt_slow_path(stream == 0)) {
        return NXT_ERROR;
    }

    ret = nxt_port_socket_write(task, main_port, NXT_PORT_MSG_MODULES, -1,
                                stream, discovery_port->id, b);

    if (nxt_slow_path(ret != NXT_OK)) {
        nxt_port_rpc_cancel(task, discovery_port, stream);
        return NXT_ERROR;
    }

    return NXT_OK;
}


static nxt_buf_t *
nxt_discovery_modules(nxt_task_t *task, const char *path)
{
    char                    *name;
    size_t                  size;
    u_char                  *buf;
    glob_t                  glb;
    nxt_mp_t                *mp;
    nxt_buf_t               *b;
    nxt_int_t               ret;
    nxt_uint_t              i, n;
    nxt_array_t             *records;
    nxt_conf_value_t        *root;
    nxt_discovery_record_t  *rec;

    b = NULL;

    mp = nxt_mp_create(1024, 128, 256, 32);
    if (mp == NULL) {
        return b;
    }

    buf = nxt_malloc(NXT_DISCOVERY_RECORD_MAX + 1);
    if (nxt_slow_path(buf == NULL)) {
        nxt_mp_destroy(mp);
        return b;
    }

    ret = glob(path, 0, NULL, &glb);

    n = glb.gl_pathc;

    if (ret != 0) {
        nxt_log(task, NXT_LOG_NOTICE,
                "no modules matching: \"%s\" found", path);
        n = 0;
    }

    records = nxt_array_create(mp, n, sizeof(nxt_discovery_record_t));
    if (records == NULL) {
        goto fail;
    }

    for (i = 0; i < n; i++) {
        name = glb.gl_pathv[i];

        ret = nxt_discovery_fork(task, mp, records, name, buf);
        if (ret != NXT_OK) {
            goto fail;
        }
    }

    rec = records->elts;
    n = records->nelts;

    root = nxt_conf_create_array(mp, n);
    if (nxt_slow_path(root == NULL)) {
        goto fail;
    }

    for (i = 0; i < n; i++) {
        nxt_conf_set_element(root, i, rec[i].obj);
    }

    size = nxt_conf_json_length(root, NULL);

    b = nxt_buf_mem_alloc(mp, size, 0);
    if (b == NULL) {
        goto fail;
    }

    b->completion_handler = nxt_discovery_completion_handler;

    b->mem.free = nxt_conf_json_print(b->mem.free, root, NULL);

fail:

    /*
     * This is the success path too -- b is NULL only if one of the allocations
     * above failed.  Say so: the caller turns a NULL into NXT_ERROR, and the
     * main process then starts the controller and the router with no language
     * modules registered, so without a line here the only symptom an operator
     * sees is every application type reported as "not found".
     */
    if (nxt_slow_path(b == NULL)) {
        nxt_alert(task, "discovery failed to build the module list");
        nxt_mp_destroy(mp);
    }

    nxt_free(buf);

    globfree(&glb);

    return b;
}


static nxt_buf_t *
nxt_discovery_json(nxt_task_t *task, nxt_mp_t *mp, nxt_array_t *modules)
{
    size_t            size;
    nxt_str_t         str;
    nxt_buf_t         *b;
    nxt_uint_t        i, n, j;
    nxt_array_t       *mounts;
    nxt_module_t      *module;
    nxt_fs_mount_t    *mnt;
    nxt_conf_value_t  *root, *obj, *array, *mount;

    static const nxt_str_t  type_str = nxt_string("type");
    static const nxt_str_t  name_str = nxt_string("name");
    static const nxt_str_t  version_str = nxt_string("version");
    static const nxt_str_t  file_str = nxt_string("file");
    static const nxt_str_t  mounts_str = nxt_string("mounts");
    static const nxt_str_t  src_str = nxt_string("src");
    static const nxt_str_t  dst_str = nxt_string("dst");
    static const nxt_str_t  flags_str = nxt_string("flags");
    static const nxt_str_t  data_str = nxt_string("data");

    b = NULL;

    module = modules->elts;
    n = modules->nelts;

    /*
     * The main process parses this message as JSON, so build it through
     * nxt_conf, which escapes every string.  Formatted with "%s", a double
     * quote or a backslash in a module path or a mount source broke the
     * parse, and the main process then started with no language modules
     * at all and nothing above debug level in the log to say why.
     */
    root = nxt_conf_create_array(mp, n);
    if (nxt_slow_path(root == NULL)) {
        goto fail;
    }

    for (i = 0; i < n; i++) {
        nxt_debug(task, "module: %d %V %V",
                  module[i].type, &module[i].version, &module[i].file);

        obj = nxt_conf_create_object(mp, 5);
        if (nxt_slow_path(obj == NULL)) {
            goto fail;
        }

        nxt_conf_set_member_integer(obj, &type_str, module[i].type, 0);
        nxt_conf_set_member_string(obj, &name_str, &module[i].name, 1);
        nxt_conf_set_member_string(obj, &version_str, &module[i].version, 2);
        nxt_conf_set_member_string(obj, &file_str, &module[i].file, 3);

        mounts = module[i].mounts;
        mnt = mounts->elts;

        array = nxt_conf_create_array(mp, mounts->nelts);
        if (nxt_slow_path(array == NULL)) {
            goto fail;
        }

        for (j = 0; j < mounts->nelts; j++) {
            mount = nxt_conf_create_object(mp, 6);
            if (nxt_slow_path(mount == NULL)) {
                goto fail;
            }

            str.start = mnt[j].src;
            str.length = nxt_strlen(mnt[j].src);
            nxt_conf_set_member_string(mount, &src_str, &str, 0);

            str.start = mnt[j].dst;
            str.length = nxt_strlen(mnt[j].dst);
            nxt_conf_set_member_string(mount, &dst_str, &str, 1);

            str.start = mnt[j].name;
            str.length = nxt_strlen(mnt[j].name);
            nxt_conf_set_member_string(mount, &name_str, &str, 2);

            nxt_conf_set_member_integer(mount, &type_str, mnt[j].type, 3);
            nxt_conf_set_member_integer(mount, &flags_str, mnt[j].flags, 4);

            str.start = (mnt[j].data == NULL) ? (u_char *) "" : mnt[j].data;
            str.length = nxt_strlen(str.start);
            nxt_conf_set_member_string(mount, &data_str, &str, 5);

            nxt_conf_set_element(array, j, mount);
        }

        nxt_conf_set_member(obj, &mounts_str, array, 4);
        nxt_conf_set_element(root, i, obj);
    }

    size = nxt_conf_json_length(root, NULL);

    b = nxt_buf_mem_alloc(mp, size, 0);
    if (b == NULL) {
        goto fail;
    }

    b->mem.free = nxt_conf_json_print(b->mem.free, root, NULL);

fail:

    return b;
}


/*
 * Loads one module in a child process.  On musl, dlclose() does not unload
 * a library, and musl loads a DT_NEEDED name only once: a library that is
 * already loaded under the same file name is used again.  glibc does the
 * same with a library that it does not unload (DF_1_NODELETE).  So in one
 * process, a module that is loaded second can bind to the library of the
 * first one, and its relocation fails.  An example is php85.unit.so after
 * php84.unit.so on Alpine Linux: both need "libphp.so".
 *
 * Returns NXT_ERROR only when an allocation in this process fails.  A
 * module that does not load is logged and skipped.
 */

static nxt_int_t
nxt_discovery_fork(nxt_task_t *task, nxt_mp_t *mp, nxt_array_t *records,
    const char *name, u_char *buf)
{
    int               status, code;
    size_t            size;
    ssize_t           n;
    nxt_fd_t          fd[2];
    nxt_err_t         err;
    nxt_pid_t         pid, ret;
    nxt_bool_t        exited, large;
    struct pollfd     pfd;
    nxt_conf_value_t  *root, *obj;

    /* Both ends do not block: see the reads below. */

    if (nxt_pipe_create(task, fd, 1, 1) != NXT_OK) {
        nxt_alert(task, "module \"%s\" is skipped", name);
        return NXT_OK;
    }

    pid = fork();

    if (pid == -1) {
        nxt_alert(task, "fork() failed %E, module \"%s\" is skipped",
                  nxt_errno, name);
        nxt_pipe_close(task, fd);
        return NXT_OK;
    }

    if (pid == 0) {
        nxt_fd_close(fd[0]);
        nxt_discovery_child(task, fd[1], name);
    }

    nxt_fd_close(fd[1]);

    /*
     * Read the text while the child runs: the text can be larger than the
     * pipe, and then the child waits for these reads.  Stop at the end of
     * file, or when the child has exited and the pipe is empty: a process
     * that the module forked can still hold the pipe open, so the end of
     * file can be late.  The SIGCHLD handler of this process does not reap,
     * so reap here.
     */

    size = 0;
    exited = 0;
    large = 0;

    for ( ;; ) {
        n = read(fd[0], buf + size, NXT_DISCOVERY_RECORD_MAX + 1 - size);

        if (n > 0) {
            size += n;

            if (size <= NXT_DISCOVERY_RECORD_MAX) {
                continue;
            }

            nxt_alert(task, "discovery child %PI of module \"%s\" sent "
                      "more than %uz bytes, the module is skipped",
                      pid, name, (size_t) NXT_DISCOVERY_RECORD_MAX);

            /* The child can still wait to write more: stop it. */

            if (!exited) {
                (void) kill(pid, SIGKILL);
            }

            large = 1;
            break;
        }

        if (n == 0) {
            break;
        }

        err = nxt_errno;

        if (err == NXT_EINTR) {
            continue;
        }

        if (err != NXT_EAGAIN) {
            nxt_alert(task, "read() from discovery child %PI of module "
                      "\"%s\" failed %E", pid, name, err);
            size = 0;
            break;
        }

        if (exited) {
            break;
        }

        ret = waitpid(pid, &status, WNOHANG);

        if (ret == pid) {
            /* Read once more: the pipe can still hold the end of the text. */
            exited = 1;
            continue;
        }

        if (ret == -1 && nxt_errno != NXT_EINTR) {
            nxt_alert(task, "waitpid(%PI) failed %E, module \"%s\" is skipped",
                      pid, nxt_errno, name);
            nxt_fd_close(fd[0]);
            return NXT_OK;
        }

        pfd.fd = fd[0];
        pfd.events = POLLIN;
        pfd.revents = 0;

        (void) poll(&pfd, 1, 100);
    }

    while (!exited) {
        ret = waitpid(pid, &status, 0);

        if (ret == pid) {
            exited = 1;

        } else if (nxt_errno != NXT_EINTR) {
            nxt_alert(task, "waitpid(%PI) failed %E, module \"%s\" is skipped",
                      pid, nxt_errno, name);
            nxt_fd_close(fd[0]);
            return NXT_OK;
        }
    }

    nxt_fd_close(fd[0]);

    /* The event engine does not run here, so update the time of the log. */

    nxt_thread_time_update(task->thread);

    if (large) {
        return NXT_OK;
    }

    if (WIFSIGNALED(status)) {
        nxt_alert(task, "discovery child %PI of module \"%s\" was killed by "
                  "signal %d, the module is skipped",
                  pid, name, WTERMSIG(status));
        return NXT_OK;
    }

    code = WIFEXITED(status) ? WEXITSTATUS(status) : -1;

    if (code != 0) {
        nxt_alert(task, "discovery child %PI of module \"%s\" exited with "
                  "code %d, the module is skipped", pid, name, code);
        return NXT_OK;
    }

    /*
     * The child sends an array of one module, or an empty array when it
     * skipped the module and logged why.  It sends nothing if code of the
     * module called exit(0).
     */

    root = nxt_conf_json_parse(mp, buf, buf + size, NULL);
    obj = NULL;

    if (root != NULL && nxt_conf_type(root) == NXT_CONF_ARRAY) {
        switch (nxt_conf_array_elements_count(root)) {

        case 0:
            return NXT_OK;

        case 1:
            obj = nxt_conf_get_array_element(root, 0);
            break;
        }
    }

    if (obj == NULL || nxt_conf_type(obj) != NXT_CONF_OBJECT) {
        nxt_alert(task, "discovery child %PI of module \"%s\" exited with "
                  "code 0 and sent %uz bytes that are not a module, "
                  "the module is skipped", pid, name, size);
        return NXT_OK;
    }

    return nxt_discovery_add(task, records, obj, name);
}


/*
 * Adds the module object "obj" to "records".  Skips it when it has no valid
 * type, name, version or file, and when "records" has a module of the same
 * type and version: the first file in glob order wins, as before.  Returns
 * NXT_ERROR only when the allocation fails.
 */

static nxt_int_t
nxt_discovery_add(nxt_task_t *task, nxt_array_t *records,
    nxt_conf_value_t *obj, const char *name)
{
    nxt_str_t               str[4];
    nxt_uint_t              i, k;
    nxt_app_type_t          type;
    nxt_conf_value_t        *value;
    nxt_discovery_record_t  *rec;

    static const nxt_str_t  members[4] = {
        nxt_string("type"), nxt_string("name"),
        nxt_string("version"), nxt_string("file"),
    };

    type = NXT_APP_UNKNOWN;

    for (k = 0; k < 4; k++) {
        value = nxt_conf_get_object_member(obj, &members[k], NULL);

        if (value == NULL
            || nxt_conf_type(value)
               != ((k == 0) ? NXT_CONF_INTEGER : NXT_CONF_STRING))
        {
            nxt_alert(task, "the record of module \"%s\" has no valid \"%V\", "
                      "the module is skipped", name, &members[k]);
            return NXT_OK;
        }

        if (k == 0) {
            type = (nxt_app_type_t) nxt_conf_get_number(value);

        } else {
            nxt_conf_get_string(value, &str[k]);
        }
    }

    rec = records->elts;

    for (i = 0; i < records->nelts; i++) {
        if (rec[i].type == type && nxt_strstr_eq(&rec[i].version, &str[2])) {
            nxt_log(task, NXT_LOG_NOTICE,
                    "ignoring %s module with the same "
                    "application language version %V %V as in %V",
                    name, &str[1], &str[2], &rec[i].file);

            return NXT_OK;
        }
    }

    rec = nxt_array_add(records);
    if (nxt_slow_path(rec == NULL)) {
        return NXT_ERROR;
    }

    rec->obj = obj;
    rec->type = type;
    rec->version = str[2];
    rec->file = str[3];

    return NXT_OK;
}


/*
 * Runs in the discovery child.  The child uses no port.  It writes a JSON
 * array with the object of its module, or an empty array, to "fd" and calls
 * _exit(), so no atexit() handler and no library destructor of the parent
 * runs.
 */

static void
nxt_discovery_child(nxt_task_t *task, nxt_fd_t fd, const char *name)
{
    u_char         *p;
    size_t         size;
    ssize_t        n;
    nxt_mp_t       *mp;
    nxt_err_t      err;
    nxt_buf_t      *b;
    nxt_array_t    *modules;
    struct pollfd  pfd;

    nxt_pid = getpid();
    task->thread->tid = 0;

    nxt_thread_time_update(task->thread);

    mp = nxt_mp_create(1024, 128, 256, 32);
    if (nxt_slow_path(mp == NULL)) {
        _exit(1);
    }

    modules = nxt_array_create(mp, 1, sizeof(nxt_module_t));

    if (nxt_slow_path(modules == NULL
                      || nxt_discovery_module(task, mp, modules, name)
                         != NXT_OK))
    {
        _exit(1);
    }

    /*
     * nxt_discovery_module() logs why it skips a module.  The text is then
     * an empty array.
     */

    b = nxt_discovery_json(task, mp, modules);
    if (nxt_slow_path(b == NULL)) {
        _exit(1);
    }

    /*
     * The pipe does not block, and the text can be larger than the pipe:
     * the parent reads while this child runs.
     */

    p = b->mem.pos;
    size = b->mem.free - b->mem.pos;

    while (size != 0) {
        n = write(fd, p, size);

        if (n > 0) {
            p += n;
            size -= n;
            continue;
        }

        err = (n == -1) ? nxt_errno : 0;

        if (err == NXT_EINTR) {
            continue;
        }

        if (err != NXT_EAGAIN) {
            nxt_alert(task, "write() of module \"%s\" failed %E", name, err);
            _exit(1);
        }

        pfd.fd = fd;
        pfd.events = POLLOUT;
        pfd.revents = 0;

        (void) poll(&pfd, 1, -1);
    }

    _exit(0);
}


static nxt_int_t
nxt_discovery_module(nxt_task_t *task, nxt_mp_t *mp, nxt_array_t *modules,
    const char *name)
{
    void                  *dl;
    nxt_str_t             version;
    nxt_int_t             ret;
    nxt_uint_t            j;
    nxt_array_t           *mounts;
    nxt_module_t          *module;
    nxt_app_type_t        type;
    nxt_fs_mount_t        *to;
    nxt_app_module_t      *app;
    const nxt_fs_mount_t  *from;

    /*
     * Only memory allocation failure should return NXT_ERROR.
     * Any module processing errors are ignored.
     */
    ret = NXT_ERROR;

    dl = dlopen(name, RTLD_GLOBAL | RTLD_NOW);

    if (dl == NULL) {
        nxt_alert(task, "dlopen(\"%s\"), failed: \"%s\"", name, dlerror());
        return NXT_OK;
    }

    app = dlsym(dl, "nxt_app_module");

    if (app != NULL) {
        nxt_log(task, NXT_LOG_NOTICE, "module: %V %s \"%s\"",
                &app->type, app->version, name);

        if (app->compat_length != sizeof(compat)
            || memcmp(app->compat, compat, sizeof(compat)) != 0)
        {
            nxt_log(task, NXT_LOG_NOTICE, "incompatible module %s", name);

            goto done;
        }

        type = nxt_app_parse_type(app->type.start, app->type.length);

        if (type == NXT_APP_UNKNOWN) {
            nxt_log(task, NXT_LOG_NOTICE, "unknown module type %V", &app->type);

            goto done;
        }

        version.start = (u_char *) app->version;
        version.length = nxt_strlen(app->version);

        module = nxt_array_add(modules);
        if (module == NULL) {
            goto fail;
        }

        module->type = type;

        nxt_str_dup(mp, &module->version, &version);
        if (module->version.start == NULL) {
            goto fail;
        }

        nxt_str_dup(mp, &module->name, &app->type);
        if (module->name.start == NULL) {
            goto fail;
        }

        module->file.length = nxt_strlen(name);

        module->file.start = nxt_mp_alloc(mp, module->file.length);
        if (module->file.start == NULL) {
            goto fail;
        }

        nxt_memcpy(module->file.start, name, module->file.length);

        module->mounts = nxt_array_create(mp, app->nmounts,
                                          sizeof(nxt_fs_mount_t));

        if (nxt_slow_path(module->mounts == NULL)) {
            goto fail;
        }

        mounts = module->mounts;

        for (j = 0; j < app->nmounts; j++) {
            from = &app->mounts[j];
            to = nxt_array_zero_add(mounts);
            if (nxt_slow_path(to == NULL)) {
                goto fail;
            }

            to->src = nxt_cstr_dup(mp, to->src, from->src);
            if (nxt_slow_path(to->src == NULL)) {
                goto fail;
            }

            to->dst = nxt_cstr_dup(mp, to->dst, from->dst);
            if (nxt_slow_path(to->dst == NULL)) {
                goto fail;
            }

            to->name = nxt_cstr_dup(mp, to->name, from->name);
            if (nxt_slow_path(to->name == NULL)) {
                goto fail;
            }

            to->type = from->type;

            if (from->data != NULL) {
                to->data = nxt_cstr_dup(mp, to->data, from->data);
                if (nxt_slow_path(to->data == NULL)) {
                    goto fail;
                }
            }

            to->flags = from->flags;
        }

    } else {
        nxt_alert(task, "dlsym(\"%s\"), failed: \"%s\"", name, dlerror());
    }

done:

    ret = NXT_OK;

fail:

    if (dlclose(dl) != 0) {
        nxt_alert(task, "dlclose(\"%s\"), failed: \"%s\"", name, dlerror());
    }

    return ret;
}


static void
nxt_discovery_completion_handler(nxt_task_t *task, void *obj, void *data)
{
    nxt_mp_t   *mp;
    nxt_buf_t  *b;

    b = obj;
    mp = b->data;

    nxt_mp_destroy(mp);
}


static void
nxt_discovery_quit(nxt_task_t *task, nxt_port_recv_msg_t *msg, void *data)
{
    nxt_signal_quit_handler(task, msg);
}


static nxt_int_t
nxt_proto_setup(nxt_task_t *task, nxt_process_t *process)
{
    nxt_int_t              ret;
    nxt_app_lang_module_t  *lang;
    nxt_common_app_conf_t  *app_conf;

    app_conf = process->data.app;

    /* The module and the workers need only a counter of their own. */

    if (nxt_slow_path(nxt_port_rpc_unshare() != NXT_OK)) {
        nxt_alert(task, "cannot make the stream counter private");
        return NXT_ERROR;
    }

    nxt_queue_init(&nxt_proto_children);

    nxt_app_conf = app_conf;

    lang = nxt_app_lang_module(task->thread->runtime, &app_conf->type);
    if (nxt_slow_path(lang == NULL)) {
        nxt_alert(task, "unknown application type: \"%V\"", &app_conf->type);
        return NXT_ERROR;
    }

    nxt_app = lang->module;

    if (nxt_app == NULL) {
        nxt_debug(task, "application language module: %s \"%s\"",
                  lang->version, lang->file);

        nxt_app = nxt_app_module_load(task, lang->file);
        if (nxt_slow_path(nxt_app == NULL)) {
            return NXT_ERROR;
        }
    }

    if (nxt_slow_path(setenv(NXT_UNIT_PID_MARK_ENV, "1", 1) != 0)) {
        nxt_alert(task, "setenv("NXT_UNIT_PID_MARK_ENV") failed %E",
                  nxt_errno);
        return NXT_ERROR;
    }

    if (nxt_slow_path(nxt_app_set_environment(app_conf->environment)
                      != NXT_OK))
    {
        nxt_alert(task, "failed to set environment");
        return NXT_ERROR;
    }

    if (nxt_app->setup != NULL) {
        ret = nxt_app->setup(task, process, app_conf);
        if (nxt_slow_path(ret != NXT_OK)) {
            return ret;
        }
    }

#if (NXT_HAVE_ISOLATION_ROOTFS)
    if (process->isolation.rootfs != NULL) {
        if (process->isolation.mounts != NULL) {
            ret = nxt_isolation_prepare_rootfs(task, process);
            if (nxt_slow_path(ret != NXT_OK)) {
                return ret;
            }
        }

        ret = nxt_isolation_change_root(task, process);
        if (nxt_slow_path(ret != NXT_OK)) {
            return NXT_ERROR;
        }
    }
#endif

    if (app_conf->working_directory != NULL
        && app_conf->working_directory[0] != 0)
    {
        ret = chdir(app_conf->working_directory);

        if (nxt_slow_path(ret != 0)) {
            nxt_log(task, NXT_LOG_WARN, "chdir(%s) failed %E",
                    app_conf->working_directory, nxt_errno);

            return NXT_ERROR;
        }
    }

    process->state = NXT_PROCESS_STATE_CREATED;

    return NXT_OK;
}


static nxt_int_t
nxt_proto_start(nxt_task_t *task, nxt_process_data_t *data)
{
    nxt_debug(task, "prototype waiting for clone messages");

    return NXT_OK;
}


#if (NXT_USE_CMSG_PID)

/*
 * Is the kernel-validated sender of this START_PROCESS allowed to make the
 * prototype fork a worker?
 *
 * Only the router ever sends one (nxt_router_start_app_process_handler(),
 * src/nxt_router.c:469, and nxt_router_app_prefork(), :3379), but every
 * worker the prototype forks inherits the write end of the prototype's own
 * port socket -- nxt_proc_keep_matrix[] does not list it, and
 * nxt_process_close_ports() keeps the parent's port unconditionally -- and
 * nxt_port_handler() dispatches on the wire type alone.  So without this
 * test one compromised worker can spend the prototype's process budget, and,
 * once #268 has the prototype answer for a child that dies, drive the
 * router's start bookkeeping from the inside.
 *
 * The test has two arms because the prototype has two pid views of the
 * router, and the credential the kernel writes is always relative to the
 * receiver's pid namespace:
 *
 *  - Sharing main's namespace, the router is an ordinary visible process and
 *    the credential is its global pid, which is what the inherited
 *    rt->port_by_type[NXT_PROCESS_ROUTER] is keyed on.  This is the same
 *    whitelist nxt_main_start_process_handler() applies
 *    (src/nxt_main_process.c:532).
 *
 *  - Under "isolation": {"namespaces": {"pid": true}} the prototype is the
 *    init of its own namespace (nxt_process.c:765) and the router lives in
 *    an ancestor of it, so the router has no pid there at all: the kernel
 *    translates an untranslatable sender to 0 (pid_vnr() returns 0 outside
 *    the receiver's namespace; measured, not assumed).  Comparing against
 *    the router's global pid would then refuse every legitimate start.  A
 *    credential of 0 is therefore what "from outside this namespace" looks
 *    like, and it is exactly the set the prototype does not fork: its
 *    workers are forked with no clone flags of their own
 *    (nxt_proto_start_process_handler() leaves process->isolation zeroed),
 *    so each of them is inside this namespace and presents a non-zero
 *    namespace-local pid.  What this arm authenticates is therefore a
 *    namespace boundary, not an identity: it admits every holder of the
 *    write end that sits outside this namespace.  By construction that is
 *    main and the router (nxt_proc_keep_matrix[] keeps only those two in a
 *    worker, and nxt_proc_send_matrix[] lets the prototype answer only
 *    those two); main is trusted and does not send START_PROCESS.  A worker
 *    that passes its inherited port out of the namespace over SCM_RIGHTS
 *    turns an accomplice into an admitted sender, which needs a second
 *    foothold and is the limit of what a credential can decide here.
 *
 * The reply addressing at "failed:" is deliberately left keyed on
 * msg->port_msg.pid: the runtime port hash is keyed on the global pid, which
 * in the isolated arm is precisely the number the credential cannot supply.
 * That is why a refused message is not answered at all -- answering it would
 * let the forger name any port and stream it likes and have the prototype
 * cancel somebody else's RPC.  A forgery strands nothing: the router never
 * armed an RPC for a message it did not send.  A genuine start refused by
 * the router-port-is-NULL branch would be a different matter -- the router's
 * RPC is keyed on the prototype (nxt_port_rpc_ex_set_peer(), src/nxt_router.c),
 * so it would stay armed until the prototype dies -- but that branch is
 * reachable only once the router is already gone, and a restarted router
 * cannot address a pre-existing prototype at all: nxt_port_send_new_port()
 * announces a newcomer outward and never announces existing peers to it.
 */
static nxt_bool_t
nxt_proto_start_process_sender_ok(nxt_task_t *task, nxt_runtime_t *rt,
    nxt_port_recv_msg_t *msg)
{
    nxt_port_t  *router_port;

    if (rt->is_pid_isolated) {
        return nxt_recv_msg_cmsg_pid(msg) == 0;
    }

    router_port = rt->port_by_type[NXT_PROCESS_ROUTER];

    if (nxt_slow_path(router_port == NULL)) {
        nxt_alert(task, "router port not found");
        return 0;
    }

    return nxt_recv_msg_cmsg_pid(msg) == router_port->pid;
}

#endif


static void
nxt_proto_start_process_handler(nxt_task_t *task, nxt_port_recv_msg_t *msg)
{
    u_char              *p;
    nxt_int_t           ret;
    nxt_port_t          *port;
    nxt_runtime_t       *rt;
    nxt_process_t       *process;
    nxt_process_init_t  *init;

    rt = task->thread->runtime;

#if (NXT_USE_CMSG_PID)
    /*
     * Before anything is allocated or forked, and without a reply: see
     * nxt_proto_start_process_sender_ok().  The descriptors are closed here
     * because this handler owns whatever the message carried -- the port
     * read loop does not reclaim them (src/nxt_port_socket.c:1381).  The
     * router's own START_PROCESS to a prototype carries none (both fds are
     * -1 at src/nxt_router.c:469 and :3379; the shared port and queue only
     * travel in the one it sends main), so this is for what a forger
     * attaches, not for anything a legitimate message brings.
     */
    if (nxt_slow_path(!nxt_proto_start_process_sender_ok(task, rt, msg))) {
        nxt_alert(task, "process %PI cannot start processes",
                  nxt_recv_msg_cmsg_pid(msg));

        nxt_port_recv_msg_close_fds(msg);

        return;
    }
#endif

    /*
     * A prototype that got QUIT only waits for its workers to exit.  The
     * router can still send START_PROCESS at that point.  On shutdown main
     * sends QUIT to the prototype directly.  The prototype reports the exit
     * of a worker to the router.  The router starts a replacement before
     * its own QUIT arrives.  A worker forked now gets no QUIT from anyone.
     * The prototype waits for that worker, so Unit does not exit.  Refuse
     * the start.  The reply fails the RPC of the router and gives the slot
     * back.
     */
    if (nxt_slow_path(nxt_proto_exiting)) {
        nxt_debug(task, "prototype is exiting, start process refused");

        nxt_port_recv_msg_close_fds(msg);

        goto failed;
    }

    process = nxt_process_new(rt);
    if (nxt_slow_path(process == NULL)) {
        goto failed;
    }

    process->mem_pool = nxt_mp_create(1024, 128, 256, 32);
    if (nxt_slow_path(process->mem_pool == NULL)) {
        nxt_process_use(task, process, -1);
        goto failed;
    }

    process->parent_port = rt->port_by_type[NXT_PROCESS_PROTOTYPE];

    init = nxt_process_init(process);
    *init = nxt_app_process;

    process->name = nxt_mp_alloc(process->mem_pool, nxt_app_conf->name.length
                                 + sizeof("\"\" application") + 1);

    if (nxt_slow_path(process->name == NULL)) {
        nxt_process_use(task, process, -1);

        goto failed;
    }

    init->start = nxt_app->start;

    init->name = (const char *) nxt_app_conf->name.start;

    p = (u_char *) process->name;
    *p++ = '"';
    p = nxt_cpymem(p, nxt_app_conf->name.start, nxt_app_conf->name.length);
    p = nxt_cpymem(p, "\" application", 13);
    *p = '\0';

    process->user_cred = &rt->user_cred;

    process->data.app = nxt_app_conf;

    /*
     * Remember who to answer, not just which stream: the RPC is registered on
     * the initiator's port, and by the time this child is reaped the message
     * that named it is long gone.  nxt_proto_child_exited() is then the only
     * thing left that can report a child which died before it was announced.
     */
    process->stream = msg->port_msg.stream;
    process->stream_pid = msg->port_msg.pid;
    process->stream_port = msg->port_msg.reply_port;

    init->siblings = &nxt_proto_children;

    ret = nxt_process_start(task, process);
    if (nxt_slow_path(ret == NXT_ERROR)) {
        nxt_process_use(task, process, -1);

        goto failed;
    }

    nxt_proto_process_add(task, process);

    return;

failed:

    port = nxt_runtime_port_find(rt, msg->port_msg.pid,
                                 msg->port_msg.reply_port);

    if (nxt_fast_path(port != NULL)) {
        nxt_port_socket_write(task, port, NXT_PORT_MSG_RPC_ERROR,
                              -1, msg->port_msg.stream, 0, NULL);
    }
}


#if (NXT_TESTS)

void
nxt_proto_test_run_start_process_handler(nxt_task_t *task,
    nxt_port_recv_msg_t *msg)
{
    nxt_proto_start_process_handler(task, msg);
}


void
nxt_proto_test_set_exiting(nxt_bool_t exiting)
{
    nxt_proto_exiting = exiting;
}

#endif


static void
nxt_proto_quit_handler(nxt_task_t *task, nxt_port_recv_msg_t *msg)
{
    uint8_t        quit_mode;
    nxt_runtime_t  *rt;

    /*
     * The QUIT message from main carries a single nxt_port_quit_mode_t
     * byte (see nxt_runtime_quit_buf()).  Forward it to the children
     * unchanged so a graceful quit reaches every libunit context, not
     * only the ports main contacts directly.  An empty body (legacy
     * senders, or an allocation failure on the sender side) and any
     * value other than the two defined ones normalise to
     * NXT_PORT_QUIT_NORMAL, so a malformed sender cannot propagate a
     * bogus byte through the whole worker pool.
     */
    quit_mode = NXT_PORT_QUIT_NORMAL;

    if (msg->buf != NULL && nxt_buf_mem_used_size(&msg->buf->mem) >= 1
        && msg->buf->mem.pos[0] == NXT_PORT_QUIT_GRACEFUL)
    {
        quit_mode = NXT_PORT_QUIT_GRACEFUL;
    }

    nxt_debug(task, "prototype quit handler (quit_mode=%d)", quit_mode);

    rt = task->thread->runtime;
    rt->quit_mode = quit_mode;

    nxt_proto_quit_children(task);

    nxt_proto_exiting = 1;

    if (nxt_queue_is_empty(&nxt_proto_children)) {
        nxt_process_quit(task, 0);
    }
}


/*
 * Tell every worker to go, and wait for the SIGCHLD of each: only when
 * nxt_proto_children is empty does nxt_proto_sigchld_handler() run
 * nxt_process_quit() for the prototype itself.
 *
 * A port message is how a worker is told, and a worker that has never sent
 * PROCESS_READY is not reading its port yet.  That alone does not lose the
 * message: the QUIT sits in the socket, and a module worker still inside the
 * module's own start function reads it the moment nxt_unit_init() starts
 * reading -- which is why an application that merely takes its time to start
 * shuts down cleanly, and has to keep doing so.
 *
 * What is lost is the QUIT to a worker that will never read that port at
 * all: a "type": "external" one exec'd the user's binary out of
 * nxt_app_setup() before any of ours ran, and a module worker whose start
 * function never returns is no better.  Such a worker outlives the request
 * that asked for it and the prototype waits on it for good, so the pair
 * survives every drain there is, including unitd's own exit.  Measured with
 * an external application running /bin/sleep and a "limits":
 * {"start_timeout"} that gives up on it: five rejected configuration PUTs
 * left five prototypes and five workers alive, and replacing the
 * configuration did not collect them either.
 *
 * The two are the same worker until one of them announces itself, and
 * nothing here can tell them apart -- that is precisely the question
 * "start_timeout" exists to answer.  So the QUIT goes to every worker as it
 * always did, and where the application declared a bound, the prototype arms
 * one of its own: SIGKILL for whatever is still silent when it expires, in
 * nxt_proto_kill_silent().
 *
 * That deadline is strictly later than the router's, and by a whole
 * "start_timeout": it is armed here, and this runs on a QUIT the router only
 * sends once it has itself given up on the application.  A worker that would
 * have announced itself within the bound the user asked for therefore gets
 * that whole bound over again before anything is signalled.
 *
 * With no "start_timeout" this deadline is not armed.  "quit_timeout" bounds
 * every child, also one that has not announced itself; its default is not
 * shorter than "start_timeout".  See nxt_proto_child_quit().
 */

static void
nxt_proto_quit_children(nxt_task_t *task)
{
    nxt_bool_t          silent;
    nxt_msec_t          now;
    nxt_port_t          *port;
    nxt_process_t       *process;
    nxt_runtime_t       *rt;
    nxt_event_engine_t  *engine;

    rt = task->thread->runtime;

    silent = 0;

    nxt_queue_each(process, &nxt_proto_children, nxt_process_t, link) {

        if (nxt_slow_path(process->state != NXT_PROCESS_STATE_READY)) {
            silent = 1;
        }

        port = nxt_process_port_first(process);

        /*
         * The router stops its own workers before it quits the prototype.
         * A worker can exit before the prototype handles its SIGCHLD.
         * The QUIT to that worker then fails with EPIPE.
         * nxt_socketpair_send_ex() logs this failure at info for a QUIT.
         */
        nxt_runtime_port_send_quit(task, rt, port);

        /* Also if the QUIT could not be sent: nothing else ends the child. */
        now = nxt_process_quit_clock(task);
        nxt_proto_child_quit(process, now, now);
    }
    nxt_queue_loop;

    nxt_proto_quit_expire(task, NULL, NULL);

    if (!silent || nxt_app_conf == NULL || nxt_app_conf->start_timeout == 0) {
        return;
    }

    engine = task->thread->engine;

    nxt_proto_kill_timer.bias = NXT_TIMER_DEFAULT_BIAS;
    nxt_proto_kill_timer.work_queue = &engine->fast_work_queue;
    nxt_proto_kill_timer.handler = nxt_proto_kill_silent;
    nxt_proto_kill_timer.task = &engine->task;
    nxt_proto_kill_timer.log = nxt_proto_kill_timer.task->log;

    nxt_timer_add(engine, &nxt_proto_kill_timer, nxt_app_conf->start_timeout);

    nxt_debug(task, "app \"%V\" quit deadline %M ms for a worker that has not "
                    "announced itself",
              &nxt_app_conf->name, nxt_app_conf->start_timeout);
}


/*
 * The prototype's deadline expired: a worker it told to quit has still not
 * announced itself, so it never read that QUIT and never will.
 *
 * Signal it, which is possible precisely because it never announced itself:
 * the prototype forked it and knows its pid, where the router only ever
 * learns one from PROCESS_READY.  SIGKILL, not SIGTERM, because what such a
 * worker does with a catchable signal is the user's binary's business and one
 * that ignores SIGTERM is the case this exists for; nothing is lost, because
 * a worker that has not announced itself holds no port anyone can reach, no
 * mapped queue (nxt_port_process_ready_handler() maps it at PROCESS_READY)
 * and no request.
 *
 * Read process->isolated_pid, not ->pid: under "isolation": {"namespaces":
 * {"pid": true}} nxt_proto_process_created_handler() rewrites ->pid to the
 * global pid and only ->isolated_pid stays valid in this namespace.  It is
 * the number waitpid() reports in nxt_proto_sigchld_handler(), and the one
 * nxt_port_process_ready_handler() signals for the same reason.
 */

static void
nxt_proto_kill_silent(nxt_task_t *task, void *obj, void *data)
{
    nxt_process_t  *process;

    nxt_queue_each(process, &nxt_proto_children, nxt_process_t, link) {

        if (process->state == NXT_PROCESS_STATE_READY) {
            continue;
        }

        nxt_log(task, NXT_LOG_INFO,
                "app process %PI neither announced itself nor acted on the "
                "quit it was sent within \"start_timeout\"; killing it",
                process->isolated_pid);

        if (nxt_fast_path(process->isolated_pid > 0)
            && kill(process->isolated_pid, SIGKILL) == -1)
        {
            /*
             * ESRCH is ordinary: the worker may already have exited with its
             * SIGCHLD still pending, and that SIGCHLD drains it.
             */
            nxt_log(task, (nxt_errno == ESRCH) ? NXT_LOG_INFO : NXT_LOG_ALERT,
                    "kill(%PI, SIGKILL) failed for an app process that never "
                    "announced itself %E",
                    process->isolated_pid, nxt_errno);
        }
    }
    nxt_queue_loop;
}


/*
 * The router tells an idle process, or one that it replaces, to quit without
 * the prototype.  This message starts the deadline for it.  The process can
 * have exited already, or belong to an older prototype, which has had a QUIT
 * itself and so has started the deadline of all its children.
 */

static void
nxt_proto_child_quit_handler(nxt_task_t *task, nxt_port_recv_msg_t *msg)
{
    nxt_msec_t              now;
    nxt_process_t           *process;
    nxt_port_child_quit_t   quit;

    nxt_port_recv_msg_close_fds(msg);

#if (NXT_USE_CMSG_PID)
    if (nxt_slow_path(!nxt_proto_start_process_sender_ok(task,
                                                    task->thread->runtime,
                                                    msg)))
    {
        nxt_alert(task, "process %PI cannot set a quit deadline",
                  nxt_recv_msg_cmsg_pid(msg));
        return;
    }
#endif

    if (nxt_slow_path(nxt_buf_used_size(msg->buf) != sizeof(quit)
                      || msg->port_msg.stream == 0))
    {
        nxt_alert(task, "bad quit deadline message; ignored");
        return;
    }

    nxt_memcpy(&quit, msg->buf->mem.pos, sizeof(quit));

    /* One clock for all processes: a time in the future is wrong. */

    now = nxt_process_quit_clock(task);

    quit.time = now - nxt_process_quit_elapsed(now, quit.time);

    nxt_queue_each(process, &nxt_proto_children, nxt_process_t, link) {

        if (process->pid == quit.pid
            && process->announced_stream == msg->port_msg.stream)
        {
            nxt_proto_child_quit(process, quit.time, now);
            nxt_proto_quit_expire(task, NULL, NULL);
            return;
        }
    }
    nxt_queue_loop;

    nxt_debug(task, "app process %PI was told to quit and is not here",
              quit.pid);
}


/*
 * A process that was told to quit may finish its work, but it must exit
 * within "limits": {"quit_timeout"}: until then it counts against
 * "processes": {"max"}, and it can keep the prototype and unitd from exiting.
 * The time counts from the first QUIT, whatever the process does.  The caller
 * then starts the timer with nxt_proto_quit_expire().
 *
 * The prototype keeps the time, because it is the parent: until it has reaped
 * the process, the pid cannot belong to another one.  And it still does so
 * when the router has restarted or forgotten the application.
 */

static void
nxt_proto_child_quit(nxt_process_t *process, nxt_msec_t quit_time,
    nxt_msec_t now)
{
    if (nxt_app_conf == NULL || nxt_app_conf->quit_timeout == 0) {
        return;
    }

    /* A report of the router can be about an earlier QUIT. */

    if (process->quit_sent
        && nxt_process_quit_elapsed(now, quit_time)
           <= nxt_process_quit_elapsed(now, process->quit_time))
    {
        return;
    }

    process->quit_sent = 1;
    process->quit_time = quit_time;
}


/* Kill the processes whose time is up, and wait for the next one. */

static void
nxt_proto_quit_expire(nxt_task_t *task, void *obj, void *data)
{
    nxt_msec_t          now, timeout, elapsed, next;
    nxt_process_t       *process;
    nxt_event_engine_t  *engine;

    if (nxt_app_conf == NULL) {
        return;
    }

    engine = task->thread->engine;
    timeout = nxt_app_conf->quit_timeout;
    next = 0;

    /*
     * The time of the engine is older.  A timer that it ends too early only
     * comes here once more.
     */
    now = nxt_process_quit_clock(task);

    nxt_queue_each(process, &nxt_proto_children, nxt_process_t, link) {

        if (!process->quit_sent || process->quit_killed) {
            continue;
        }

        elapsed = nxt_process_quit_elapsed(now, process->quit_time);

        if (elapsed < timeout) {
            elapsed = timeout - elapsed;
            next = (next == 0) ? elapsed : nxt_min(next, elapsed);
            continue;
        }

        process->quit_killed = 1;

        nxt_log(task, NXT_LOG_WARN, "app \"%V\" process %PI has not exited "
                "%M ms after it was told to quit (\"limits\": "
                "{\"quit_timeout\"}); killing it",
                &nxt_app_conf->name, process->pid, timeout);

        /* ->isolated_pid, see nxt_proto_kill_silent(). */

        if (nxt_fast_path(process->isolated_pid > 0)
            && kill(process->isolated_pid, SIGKILL) == -1)
        {
            nxt_log(task, (nxt_errno == ESRCH) ? NXT_LOG_INFO : NXT_LOG_ALERT,
                    "kill(%PI, SIGKILL) failed %E", process->isolated_pid,
                    nxt_errno);
        }
    }
    nxt_queue_loop;

    if (next == 0) {
        return;
    }

    nxt_proto_quit_timer.work_queue = &engine->fast_work_queue;
    nxt_proto_quit_timer.handler = nxt_proto_quit_expire;
    nxt_proto_quit_timer.task = &engine->task;
    nxt_proto_quit_timer.log = engine->task.log;

    nxt_timer_add(engine, &nxt_proto_quit_timer, next);
}


static void
nxt_proto_process_created_handler(nxt_task_t *task, nxt_port_recv_msg_t *msg)
{
    nxt_pid_t      isolated_pid, pid;
    nxt_process_t  *process;

    isolated_pid = nxt_recv_msg_cmsg_pid(msg);

    process = nxt_proto_process_find(task, isolated_pid);
    if (nxt_slow_path(process == NULL)) {
        return;
    }

    process->state = NXT_PROCESS_STATE_CREATED;

    pid = msg->port_msg.pid;

    if (process->pid != pid) {
        nxt_debug(task, "app process %PI (aka %PI) is created", isolated_pid,
                  pid);

        process->pid = pid;

    } else {
        nxt_debug(task, "app process %PI is created", isolated_pid);
    }

    if (!process->registered) {
        nxt_assert(!nxt_queue_is_empty(&process->ports));

        nxt_runtime_process_add(task, process);

        nxt_port_use(task, nxt_process_port_first(process), -1);
    }
}


static void
nxt_proto_signal_handler(nxt_task_t *task, void *obj, void *data)
{
    nxt_trace(task, "signal signo:%d (%s) received, ignored",
              (int) (uintptr_t) obj, data);
}


static void
nxt_proto_sigterm_handler(nxt_task_t *task, void *obj, void *data)
{
    nxt_trace(task, "signal signo:%d (%s) received",
              (int) (uintptr_t) obj, data);

    /*
     * A direct signal to the prototype is not the user-initiated
     * lifecycle path (that goes main -> NXT_PORT_MSG_QUIT -> the
     * message handler above): treat it as fast exit so children drop
     * in-flight work rather than wait on a drain nobody requested.
     */
    task->thread->runtime->quit_mode = NXT_PORT_QUIT_NORMAL;

    nxt_proto_quit_children(task);

    nxt_proto_exiting = 1;

    if (nxt_queue_is_empty(&nxt_proto_children)) {
        nxt_process_quit(task, 0);
    }
}


static void
nxt_proto_sigchld_handler(nxt_task_t *task, void *obj, void *data)
{
    int            status;
    nxt_err_t      err;
    nxt_pid_t      pid;
    nxt_port_t     *port;
    nxt_process_t  *process;
    nxt_runtime_t  *rt;

    rt = task->thread->runtime;

    nxt_debug(task, "proto sigchld handler signo:%d (%s)",
              (int) (uintptr_t) obj, data);

    for ( ;; ) {
        pid = waitpid(-1, &status, WNOHANG);

        if (pid == -1) {

            switch (err = nxt_errno) {

            case NXT_ECHILD:
                return;

            case NXT_EINTR:
                continue;

            default:
                nxt_alert(task, "waitpid() failed: %E", err);
                return;
            }
        }

        nxt_debug(task, "waitpid(): %PI", pid);

        if (pid == 0) {
            return;
        }

        process = nxt_proto_process_remove(task, pid);

        if (WTERMSIG(status)) {
            if (rt->is_pid_isolated) {
                nxt_alert(task, "app process %PI (isolated %PI) "
                                "exited on signal %d%s",
                          process != NULL ? process->pid : 0,
                          pid, WTERMSIG(status),
                          NXT_WCOREDUMP(status) ? " (core dumped)" : "");

            } else {
                nxt_alert(task, "app process %PI exited on signal %d%s",
                          pid, WTERMSIG(status),
                          NXT_WCOREDUMP(status) ? " (core dumped)" : "");
            }

        } else {
            if (rt->is_pid_isolated) {
                nxt_trace(task, "app process %PI (isolated %PI) "
                                "exited with code %d",
                          process != NULL ? process->pid : 0,
                          pid, WEXITSTATUS(status));

            } else {
                nxt_trace(task, "app process %PI exited with code %d",
                          pid, WEXITSTATUS(status));
            }
        }

        if (process == NULL) {
            continue;
        }

        if (process->registered) {
            port = NULL;

        } else {
            nxt_assert(!nxt_queue_is_empty(&process->ports));

            port = nxt_process_port_first(process);
        }

        nxt_proto_child_exited(task, process);

        nxt_process_close_ports(task, process);

        if (port != NULL) {
            nxt_port_use(task, port, -1);
        }

        if (nxt_proto_exiting && nxt_queue_is_empty(&nxt_proto_children)) {
            nxt_process_quit(task, 0);
            return;
        }
    }
}


/*
 * Report a reaped child of the prototype.  Every child is forked to satisfy a
 * START_PROCESS request, and that request has an RPC handler armed on the
 * initiator's port; something has to retire it when the child dies or the
 * initiator waits forever.  This closes the case where the child dies.
 *
 * The case where the *prototype* dies part-way through an on-demand start is
 * closed elsewhere and no longer belongs on this list:
 * nxt_router_start_app_process_handler() keys that RPC on the prototype
 * (nxt_port_rpc_ex_set_peer(), src/nxt_router.c), so the REMOVE_PID for the
 * prototype reaches nxt_port_rpc_remove_peer() and fails the start, releasing
 * the app->pending_processes slot with it.
 *
 * What that leaves is this function's case alone: a child that dies before
 * PROCESS_CREATED, which no REMOVE_PID describes, because until the handshake
 * completes the prototype does not necessarily know a globally valid pid for
 * it.
 *
 * A child that got as far as PROCESS_CREATED is reported by REMOVE_PID, which
 * carries ->stream: nxt_router_remove_pid_handler() turns a stream-bearing
 * REMOVE_PID into an RPC error.  A child still in the CREATING state cannot be
 * announced that way.  The pid is the whole content of REMOVE_PID, and until
 * the PROCESS_CREATED exchange completes the prototype does not necessarily
 * know a globally valid one: under pid isolation ->pid is still the
 * namespace-local pid nxt_process_create() got from fork(), and the global pid
 * only arrives with PROCESS_CREATED (see nxt_proto_process_created_handler()
 * and 900828cc, which is why such a process is deliberately kept out of the
 * global pid hash).  Broadcasting that pid would ask every receiver to remove
 * whatever unrelated process happens to hold it.
 *
 * So the gate stays exactly as it was, and the CREATING case is answered
 * directly instead: an RPC error to the port the start request came from,
 * addressed by ->stream_pid/->stream_port rather than by any pid of the dead
 * child.  It is the same message nxt_proto_start_process_handler() sends when
 * the fork itself fails.
 *
 * Answering the initiator is not the whole job, though, because the initiator
 * is not the only process left holding the child.  A worker that got as far as
 * WHOAMI made main create a process record and a port for it, with main's end
 * of the worker's port socket in it (nxt_main_process_whoami_handler()), and
 * linked that record into the prototype's ->children.  REMOVE_PID is what
 * retires it -- nxt_proc_remove_notify_matrix pairs a dying APP with MAIN --
 * so a CREATING child that is only answered on the RPC leaves main holding a
 * record and an fd until the prototype itself exits.  Before this whole fix
 * that leak was capped by the wedge: the application stopped starting
 * processes, so at most one could leak.  Now that the start RPC is retired and
 * requests retry, a worker that keeps dying in that window costs main one
 * record and one descriptor per attempt, without bound.
 *
 * The pid problem is the same one the gate exists for, so the answer is the
 * same test the rest of the code already uses for "is this pid a usable global
 * key": rt->is_pid_isolated, which nxt_process_create() consults to decide
 * whether a forked child may go into the runtime hash at all.  When it is
 * clear, the prototype shares main's pid namespace, ->pid is the fork() return
 * in that namespace, and it is by construction the same number main read from
 * SCM_CREDENTIALS on the WHOAMI message -- so REMOVE_PID is safe.  The
 * notification is deliberately made after ->stream has been cleared, so it
 * carries no stream: the initiator has already been answered directly, and a
 * stream-bearing REMOVE_PID would make nxt_router_remove_pid_handler() fail
 * the same RPC a second time.
 *
 * Ordering is not a race even though the two messages come from two processes:
 * the worker's WHOAMI and the prototype's REMOVE_PID are both written to the
 * single write end of main's port socketpair, inherited by every descendant,
 * so they share one kernel queue.  The worker's WHOAMI write completes before
 * it exits, and the prototype writes only after waitpid() has reaped it.  If
 * the WHOAMI never reached the socket it died with the worker, and main has no
 * record to retire.
 *
 * When rt->is_pid_isolated is set there is no safe pid to send: ->pid is the
 * namespace-local one, and the global pid main and the router keyed their
 * records on cannot be derived from it here.  Sending it anyway would ask
 * every receiver to remove whatever unrelated process holds that number -- and
 * a prototype's namespace-local counter climbs with each worker it forks, so
 * it walks into the range the daemon's own pids occupy.  Removing a live
 * sibling's ports drops requests, which is worse than the leak, so no
 * REMOVE_PID is sent there.
 *
 * So the report goes to main alone, as REMOVE_CHILD_PID carrying the
 * namespace-local pid.  Main holds both names -- the global pid from
 * SCM_CREDENTIALS and the local one from the WHOAMI header -- and resolves
 * the report among the sender's own children only.  It then tells the router
 * by the global pid, so the router sees what a REMOVE_PID would have given it.
 */

void
nxt_proto_child_exited(nxt_task_t *task, nxt_process_t *process)
{
    nxt_int_t      ret;
    nxt_uint_t     level;
    nxt_port_t     *port;
    nxt_runtime_t  *rt;

    if (process->state != NXT_PROCESS_STATE_CREATING) {
        nxt_port_remove_notify_others(task, process);

        return;
    }

    rt = task->thread->runtime;

    /*
     * A CREATING child whose initiator is already gone is the expected shape
     * of a teardown rather than an anomaly of one, and the record leak noted
     * below is moot once the prototype itself is on its way out.
     */
    level = nxt_proto_exiting ? NXT_LOG_WARN : NXT_LOG_ALERT;

    if (process->stream != 0) {
        port = nxt_runtime_port_find(rt, process->stream_pid,
                                     process->stream_port);

        if (nxt_slow_path(port == NULL)) {
            if (rt->is_pid_isolated) {
                nxt_log(task, level, "app process (isolated %PI) died before "
                        "it was created and its start initiator %PI port %d "
                        "is gone (stream %uD)", process->isolated_pid,
                        process->stream_pid, (int) process->stream_port,
                        process->stream);

            } else {
                nxt_log(task, level, "app process %PI died before it was "
                        "created and its start initiator %PI port %d is gone "
                        "(stream %uD)", process->pid, process->stream_pid,
                        (int) process->stream_port, process->stream);
            }

            /* Nothing can carry the answer; do not leave it armed. */
            process->stream = 0;

        } else {
            ret = nxt_port_socket_write(task, port, NXT_PORT_MSG_RPC_ERROR,
                                        -1, process->stream, 0, NULL);

            /*
             * One answer per start request: nxt_port_rpc_handler() drops a
             * stream it no longer knows, but the identifiers come from a
             * shared counter and are reused, so a second error for a retired
             * stream could land on somebody else's RPC.  So ->stream is
             * cleared only once the answer has actually been written or
             * queued, which is what makes the REMOVE_PID below streamless.
             *
             * The write fails if the peer has died, or if there is no memory
             * and all messages of nxt_port_msg_reserve() are in use.  Neither
             * leaves a message behind.  Then ->stream is kept, the REMOVE_PID
             * carries it, and nxt_router_remove_pid_handler() turns it into
             * the same RPC error.  That is a second chance, not a guarantee:
             * the REMOVE_PID can fail the same way, and then only
             * "limits.start_timeout" ends the start.  The alert below makes
             * this case visible.
             */
            if (nxt_fast_path(ret == NXT_OK)) {
                process->stream = 0;

            } else if (rt->is_pid_isolated) {
                nxt_log(task, level, "app process (isolated %PI) died before "
                        "it was created and could not be reported to its "
                        "start initiator %PI port %d (stream %uD)",
                        process->isolated_pid, process->stream_pid,
                        (int) process->stream_port, process->stream);

            } else {
                nxt_log(task, level, "app process %PI died before it was "
                        "created and could not be reported to its start "
                        "initiator %PI port %d (stream %uD); the REMOVE_PID "
                        "that follows carries the report unless it cannot be "
                        "allocated either", process->pid, process->stream_pid,
                        (int) process->stream_port, process->stream);
            }
        }
    }

    /*
     * Under pid isolation the direct answer is the only vehicle: ->pid is the
     * namespace-local one, so no REMOVE_PID may be sent for this child at
     * all.  If that answer could not be written above, the start RPC is left
     * armed until the prototype dies (nxt_port_rpc_remove_peer()) or
     * "limits": {"start_timeout"} expires.  The record leak is tracked in
     * #310.
     */

    if (nxt_slow_path(rt->is_pid_isolated)) {
        nxt_debug(task, "app process (isolated %PI) died before it was "
                  "created", process->isolated_pid);

        nxt_proto_report_child_pid(task, process, level);

        /* No REMOVE_PID will carry it; do not leave it armed. */
        process->stream = 0;

        return;
    }

    nxt_port_remove_notify_others(task, process);
}


/*
 * Tell main that a child of this prototype died, by its namespace-local pid.
 * The message carries no stream: only the router turns one into an RPC error,
 * and this goes to main alone.
 *
 * Ordering: the worker's WHOAMI and this message go to the same write end of
 * main's port socketpair, and this runs only after waitpid() reaped the
 * worker, so main reads the WHOAMI first.  This holds because main's port has
 * no shared-memory queue.
 */

static void
nxt_proto_report_child_pid(nxt_task_t *task, nxt_process_t *process,
    nxt_uint_t level)
{
    nxt_buf_t      *buf;
    nxt_port_t     *main_port;
    nxt_runtime_t  *rt;

    rt = task->thread->runtime;

    main_port = rt->port_by_type[NXT_PROCESS_MAIN];
    if (nxt_slow_path(main_port == NULL)) {
        goto fail;
    }

    buf = nxt_buf_mem_ts_alloc(task, task->thread->engine->mem_pool,
                               sizeof(nxt_pid_t));
    if (nxt_slow_path(buf == NULL)) {
        goto fail;
    }

    buf->mem.free = nxt_cpymem(buf->mem.free, &process->isolated_pid,
                               sizeof(nxt_pid_t));

    if (nxt_fast_path(nxt_port_socket_write(task, main_port,
                                            NXT_PORT_MSG_REMOVE_CHILD_PID,
                                            -1, 0, 0, buf)
                      == NXT_OK))
    {
        return;
    }

    /* Still ours: the port layer takes the buffer only on NXT_OK. */

    nxt_work_queue_add(&task->thread->engine->fast_work_queue,
                       buf->completion_handler, task, buf, buf->parent);

fail:

    /* Main then keeps the record until this prototype exits (#310). */

    nxt_log(task, level, "app process (isolated %PI) died before it was "
            "created and could not be reported to the main process",
            process->isolated_pid);
}


static nxt_app_module_t *
nxt_app_module_load(nxt_task_t *task, const char *name)
{
    char              *err;
    void              *dl;
    nxt_app_module_t  *app;

    dl = dlopen(name, RTLD_GLOBAL | RTLD_LAZY);

    if (nxt_slow_path(dl == NULL)) {
        err = dlerror();
        nxt_alert(task, "dlopen(\"%s\") failed: \"%s\"",
                  name, err != NULL ? err : "(null)");
        return NULL;
    }

    app = dlsym(dl, "nxt_app_module");

    if (nxt_slow_path(app == NULL)) {
        err = dlerror();
        nxt_alert(task, "dlsym(\"%s\", \"nxt_app_module\") failed: \"%s\"",
                  name, err != NULL ? err : "(null)");

        if (dlclose(dl) != 0) {
            err = dlerror();
            nxt_alert(task, "dlclose(\"%s\") failed: \"%s\"",
                      name, err != NULL ? err : "(null)");
        }
    }

    return app;
}


static nxt_int_t
nxt_app_set_environment(nxt_conf_value_t *environment)
{
    char              *env, *p;
    uint32_t          next;
    nxt_str_t         name, value;
    nxt_conf_value_t  *value_obj;

    if (environment != NULL) {
        next = 0;

        for ( ;; ) {
            value_obj = nxt_conf_next_object_member(environment, &name, &next);
            if (value_obj == NULL) {
                break;
            }

            nxt_conf_get_string(value_obj, &value);

            env = nxt_malloc(name.length + value.length + 2);
            if (nxt_slow_path(env == NULL)) {
                return NXT_ERROR;
            }

            p = nxt_cpymem(env, name.start, name.length);
            *p++ = '=';
            p = nxt_cpymem(p, value.start, value.length);
            *p = '\0';

            if (nxt_slow_path(putenv(env) != 0)) {
                return NXT_ERROR;
            }
        }
    }

    return NXT_OK;
}


nxt_int_t
nxt_app_set_logs(nxt_process_t *worker)
{
    nxt_int_t              ret;
    nxt_file_t             file;
    nxt_task_t             *task;
    nxt_thread_t           *thr;
    nxt_process_t          *process;
    nxt_runtime_t          *rt;
    nxt_common_app_conf_t  *app_conf;

    thr = nxt_thread();

    task = thr->task;

    rt = task->thread->runtime;
    if (!rt->daemon) {
        return NXT_OK;
    }

    process = rt->port_by_type[NXT_PROCESS_PROTOTYPE]->process;
    app_conf = process->data.app;

    if (app_conf->stdout_log != NULL) {
        nxt_memzero(&file, sizeof(nxt_file_t));
        file.log_level = 1;
        file.name = (u_char *) app_conf->stdout_log;
        ret = nxt_file_open(task, &file, O_WRONLY | O_APPEND, O_CREAT, 0666);
        if (ret == NXT_ERROR) {
            return NXT_ERROR;
        }

        nxt_file_stdout(&file);
        nxt_file_close(task, &file);
    }

    if (app_conf->stderr_log != NULL) {
        nxt_memzero(&file, sizeof(nxt_file_t));
        file.log_level = 1;
        file.name = (u_char *) app_conf->stderr_log;
        ret = nxt_file_open(task, &file, O_WRONLY | O_APPEND, O_CREAT, 0666);
        if (ret == NXT_ERROR) {
            return NXT_ERROR;
        }

        ret = nxt_file_stderr(&file);
        nxt_file_close(task, &file);

        worker->own_stderr = (ret == NXT_OK);
    }

    return NXT_OK;
}


static u_char *
nxt_cstr_dup(nxt_mp_t *mp, u_char *dst, u_char *src)
{
    u_char  *p;
    size_t  len;

    len = nxt_strlen(src);

    if (dst == NULL) {
        dst = nxt_mp_alloc(mp, len + 1);
        if (nxt_slow_path(dst == NULL)) {
            return NULL;
        }
    }

    p = nxt_cpymem(dst, src, len);
    *p = '\0';

    return dst;
}


static nxt_int_t
nxt_app_setup(nxt_task_t *task, nxt_process_t *process)
{
    nxt_process_init_t  *init;

    process->state = NXT_PROCESS_STATE_CREATED;

    init = nxt_process_init(process);

    /*
     * The process inherits the pool memory that the prototype keeps for
     * reuse, more with each process that it forked before.  The application
     * does not need these blocks, but they take slots in its heap, and with
     * musl it may then map and unmap memory again and again.
     */
    nxt_mp_cluster_cache_drain();

    return init->start(task, &process->data);
}


nxt_app_lang_module_t *
nxt_app_lang_module(nxt_runtime_t *rt, nxt_str_t *name)
{
    u_char                 *p, *end, *version;
    size_t                 version_length;
    nxt_uint_t             i, n;
    nxt_app_type_t         type;
    nxt_app_lang_module_t  *lang;

    end = name->start + name->length;
    version = end;

    for (p = name->start; p < end; p++) {
        if (*p == ' ') {
            version = p + 1;
            break;
        }

        if (*p >= '0' && *p <= '9') {
            version = p;
            break;
        }
    }

    type = nxt_app_parse_type(name->start, p - name->start);

    if (type == NXT_APP_UNKNOWN) {
        return NULL;
    }

    version_length = end - version;

    lang = rt->languages->elts;
    n = rt->languages->nelts;

    for (i = 0; i < n; i++) {

        /*
         * Versions are sorted in descending order
         * so first match chooses the highest version.
         */

        if (lang[i].type == type
            && nxt_strvers_match(lang[i].version, version, version_length))
        {
            return &lang[i];
        }
    }

    return NULL;
}


nxt_app_type_t
nxt_app_parse_type(u_char *p, size_t length)
{
    nxt_str_t str;

    str.length = length;
    str.start = p;

    if (nxt_str_eq(&str, "external", 8) || nxt_str_eq(&str, "go", 2)) {
        return NXT_APP_EXTERNAL;

    } else if (nxt_str_eq(&str, "python", 6)) {
        return NXT_APP_PYTHON;

    } else if (nxt_str_eq(&str, "php", 3)) {
        return NXT_APP_PHP;

    } else if (nxt_str_eq(&str, "perl", 4)) {
        return NXT_APP_PERL;

    } else if (nxt_str_eq(&str, "ruby", 4)) {
        return NXT_APP_RUBY;

    } else if (nxt_str_eq(&str, "java", 4)) {
        return NXT_APP_JAVA;

    } else if (nxt_str_eq(&str, "wasm-wasi-component", 19)) {
        return NXT_APP_WASM_WC;

    } else if (nxt_str_eq(&str, "wasm", 4)) {
        return NXT_APP_WASM;
    }

    return NXT_APP_UNKNOWN;
}


/*
 * Attributes of the worker threads of a language module.  "stack_size" is the
 * "thread_stack_size" option, 0 if it is not set.  Returns 0 or an errno code.
 *
 * Without the option the stack is as large as the soft RLIMIT_STACK, up to
 * NXT_APP_THREAD_STACK_MAX.  glibc does the same with its own default, but
 * musl ignores the limit and gives 128K.  That is too small for a JVM, which
 * keeps about 100K of it as guard zones, and for the C recursion of Python.
 * The cap is for systems where the limit is much larger than the default of
 * a thread, such as FreeBSD.  A larger default of the system is kept.
 */

#define NXT_APP_THREAD_STACK_MAX  (8 * 1024 * 1024)


int
nxt_app_thread_attr_init(pthread_attr_t *attr, size_t stack_size)
{
    int            err;
    size_t         size;
    struct rlimit  rlim;

    err = pthread_attr_init(attr);
    if (nxt_slow_path(err != 0)) {
        return err;
    }

    if (stack_size != 0) {
        return pthread_attr_setstacksize(attr, stack_size);
    }

    err = pthread_attr_getstacksize(attr, &size);
    if (nxt_slow_path(err != 0)) {
        return err;
    }

    if (nxt_slow_path(getrlimit(RLIMIT_STACK, &rlim) != 0)) {
        return 0;
    }

    /* RLIM_INFINITY is larger than the cap. */

    stack_size = nxt_min(rlim.rlim_cur, (rlim_t) NXT_APP_THREAD_STACK_MAX);
    stack_size -= stack_size % nxt_pagesize;

    if (stack_size <= size) {
        return 0;
    }

    return pthread_attr_setstacksize(attr, stack_size);
}


nxt_int_t
nxt_unit_default_init(nxt_task_t *task, nxt_unit_init_t *init,
    nxt_common_app_conf_t *conf)
{
    nxt_port_t     *my_port, *proto_port, *router_port;
    nxt_runtime_t  *rt;

    nxt_memzero(init, sizeof(nxt_unit_init_t));

    rt = task->thread->runtime;

    proto_port = rt->port_by_type[NXT_PROCESS_PROTOTYPE];
    if (nxt_slow_path(proto_port == NULL)) {
        return NXT_ERROR;
    }

    router_port = rt->port_by_type[NXT_PROCESS_ROUTER];
    if (nxt_slow_path(router_port == NULL)) {
        return NXT_ERROR;
    }

    my_port = nxt_runtime_port_find(rt, nxt_pid, 0);
    if (nxt_slow_path(my_port == NULL)) {
        return NXT_ERROR;
    }

    init->ready_port.id.pid = proto_port->pid;
    init->ready_port.id.id = proto_port->id;
    init->ready_port.in_fd = -1;
    init->ready_port.out_fd = proto_port->pair[1];

    init->ready_stream = my_port->process->stream;

    init->router_port.id.pid = router_port->pid;
    init->router_port.id.id = router_port->id;
    init->router_port.in_fd = -1;
    init->router_port.out_fd = router_port->pair[1];

    init->read_port.id.pid = my_port->pid;
    init->read_port.id.id = my_port->id;
    init->read_port.in_fd = my_port->pair[0];
    init->read_port.out_fd = my_port->pair[1];

    init->shared_port_fd = conf->shared_port_fd;
    init->shared_queue_fd = conf->shared_queue_fd;

    init->log_fd = 2;

    init->shm_limit = conf->shm_limit;
    init->request_limit = conf->request_limit;

    return NXT_OK;
}


static nxt_int_t
nxt_proto_lvlhsh_isolated_pid_test(nxt_lvlhsh_query_t *lhq, void *data)
{
    nxt_pid_t      *qpid;
    nxt_process_t  *process;

    process = data;
    qpid = (nxt_pid_t *) lhq->key.start;

    if (*qpid == process->isolated_pid) {
        return NXT_OK;
    }

    return NXT_DECLINED;
}


static const nxt_lvlhsh_proto_t  lvlhsh_processes_proto  nxt_aligned(64) = {
    NXT_LVLHSH_DEFAULT,
    nxt_proto_lvlhsh_isolated_pid_test,
    nxt_lvlhsh_alloc,
    nxt_lvlhsh_free,
};


nxt_inline void
nxt_proto_process_lhq_pid(nxt_lvlhsh_query_t *lhq, nxt_pid_t *pid)
{
    lhq->key_hash = nxt_murmur_hash2(pid, sizeof(nxt_pid_t));
    lhq->key.length = sizeof(nxt_pid_t);
    lhq->key.start = (u_char *) pid;
    lhq->proto = &lvlhsh_processes_proto;
}


static void
nxt_proto_process_add(nxt_task_t *task, nxt_process_t *process)
{
    nxt_runtime_t       *rt;
    nxt_lvlhsh_query_t  lhq;

    rt = task->thread->runtime;

    nxt_proto_process_lhq_pid(&lhq, &process->isolated_pid);

    lhq.replace = 0;
    lhq.value = process;
    lhq.pool = rt->mem_pool;

    switch (nxt_lvlhsh_insert(&nxt_proto_processes, &lhq)) {

    case NXT_OK:
        nxt_debug(task, "process (isolated %PI) added", process->isolated_pid);

        nxt_queue_insert_tail(&nxt_proto_children, &process->link);
        break;

    default:
        nxt_alert(task, "process (isolated %PI) failed to add",
                  process->isolated_pid);
        break;
    }
}


static nxt_process_t *
nxt_proto_process_remove(nxt_task_t *task, nxt_pid_t pid)
{
    nxt_runtime_t       *rt;
    nxt_process_t       *process;
    nxt_lvlhsh_query_t  lhq;

    nxt_proto_process_lhq_pid(&lhq, &pid);

    rt = task->thread->runtime;

    lhq.pool = rt->mem_pool;

    switch (nxt_lvlhsh_delete(&nxt_proto_processes, &lhq)) {

    case NXT_OK:
        nxt_debug(task, "process (isolated %PI) removed", pid);

        process = lhq.value;

        nxt_process_unlink(process);

        break;

    default:
        nxt_debug(task, "process (isolated %PI) remove failed", pid);
        process = NULL;
        break;
    }

    return process;
}


static nxt_process_t *
nxt_proto_process_find(nxt_task_t *task, nxt_pid_t pid)
{
    nxt_process_t       *process;
    nxt_lvlhsh_query_t  lhq;

    nxt_proto_process_lhq_pid(&lhq, &pid);

    if (nxt_lvlhsh_find(&nxt_proto_processes, &lhq) == NXT_OK) {
        process = lhq.value;

    } else {
        nxt_debug(task, "process (isolated %PI) not found", pid);

        process = NULL;
    }

    return process;
}
