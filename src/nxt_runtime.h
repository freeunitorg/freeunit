
/*
 * Copyright (C) Igor Sysoev
 * Copyright (C) Valentin V. Bartenev
 * Copyright (C) NGINX, Inc.
 */

#ifndef _NXT_RUNTIME_H_INCLUDED_
#define _NXT_RUNTIME_H_INCLUDED_


typedef void (*nxt_runtime_cont_t)(nxt_task_t *task, nxt_uint_t status);


struct nxt_runtime_s {
    nxt_mp_t               *mem_pool;

    nxt_array_t            *inherited_sockets;  /* of nxt_listen_socket_t */
    nxt_array_t            *listen_sockets;     /* of nxt_listen_socket_t */

    nxt_array_t            *services;           /* of nxt_service_t */
    nxt_array_t            *languages;          /* of nxt_app_lang_module_t */
    void                   *data;

    nxt_runtime_cont_t     start;

    nxt_str_t              hostname;

    nxt_file_name_t        *pid_file;

#if (NXT_TLS)
    const nxt_tls_lib_t    *tls;
#endif

    nxt_array_t            *thread_pools;       /* of nxt_thread_pool_t */
    nxt_runtime_cont_t     continuation;

    nxt_process_t          *mprocess;
    size_t                 nprocesses;
    nxt_thread_mutex_t     processes_mutex;
    nxt_lvlhsh_t           processes;           /* of nxt_process_t */

    nxt_port_t             *port_by_type[NXT_PROCESS_MAX];
    nxt_lvlhsh_t           ports;               /* of nxt_port_t */

    nxt_list_t             *log_files;          /* of nxt_file_t */

    uint32_t               last_engine_id;

    nxt_process_type_t     type;

    nxt_timer_t            timer;

    uint8_t                daemon;
    uint8_t                batch;
    uint8_t                status;
    uint8_t                is_pid_isolated;
    /* See nxt_port_quit_mode_t in nxt_port.h. */
    uint8_t                quit_mode;

    const char             *engine;
    uint32_t               engine_connections;
    uint32_t               auxiliary_threads;
    nxt_credential_t       user_cred;
    nxt_capabilities_t     capabilities;
    const char             *group;
    const char             *pid;
    const char             *log;
    const char             *modules;
    const char             *state;
    const char             *ver;
    const char             *ver_tmp;
    const char             *conf;
    const char             *conf_tmp;
    const char             *tmp;
    const char             *control;           /* NULL with "--control none" */
    const char             *config_file;       /* "--config", or NULL */
    nxt_str_t              config_text;        /* its JSON, read at start */

    mode_t                 control_mode;
    const char             *control_user;
    const char             *control_group;
    nxt_uid_t              control_uid;        /* resolved, or -1 */
    nxt_gid_t              control_gid;        /* resolved, or -1 */

    const char             *status_addr;
    mode_t                 status_mode;
    const char             *status_user;
    const char             *status_group;
    nxt_uid_t              status_uid;         /* resolved, or -1 */
    nxt_gid_t              status_gid;         /* resolved, or -1 */

    nxt_str_t              certs;
    nxt_str_t              scripts;

    nxt_queue_t            engines;            /* of nxt_event_engine_t */

    /*
     * The engine that owns this runtime, recorded when it is created.  The
     * router adds worker engines to the queue above, so "the runtime's own
     * engine" cannot be derived from it, and rt->port_by_type[rt->type] is
     * cleared during shutdown while worker engines are still running.
     */
    nxt_event_engine_t     *main_engine;

    nxt_sockaddr_t         *controller_listen;
    nxt_listen_socket_t    *controller_socket;

    /* The read-only status socket, NULL unless "--status" is given. */
    nxt_sockaddr_t         *status_listen;
    nxt_listen_socket_t    *status_socket;
};


typedef nxt_int_t (*nxt_module_init_t)(nxt_thread_t *thr, nxt_runtime_t *rt);


nxt_int_t nxt_runtime_create(nxt_task_t *task);
void nxt_runtime_quit(nxt_task_t *task, nxt_uint_t status);

nxt_int_t nxt_runtime_thread_pool_create(nxt_thread_t *thr, nxt_runtime_t *rt,
    nxt_uint_t max_threads, nxt_nsec_t timeout);


void nxt_runtime_process_add(nxt_task_t *task, nxt_process_t *process);
void nxt_runtime_process_remove(nxt_runtime_t *rt, nxt_process_t *process);
void nxt_runtime_process_unlink_locked(nxt_runtime_t *rt,
    nxt_process_t *process);

nxt_process_t *nxt_runtime_process_find(nxt_runtime_t *rt, nxt_pid_t pid);
nxt_process_t *nxt_runtime_process_ref(nxt_runtime_t *rt, nxt_pid_t pid);

nxt_process_t *nxt_runtime_process_first(nxt_runtime_t *rt,
    nxt_lvlhsh_each_t *lhe);

void nxt_runtime_process_release(nxt_task_t *task, nxt_runtime_t *rt,
    nxt_process_t *process);

#define nxt_runtime_process_next(rt, lhe)                                     \
    nxt_lvlhsh_each(&rt->processes, lhe)

nxt_port_t *nxt_runtime_process_port_create(nxt_task_t *task, nxt_runtime_t *rt,
    nxt_pid_t pid, nxt_port_id_t id, nxt_process_type_t type);

void nxt_runtime_port_remove(nxt_task_t *task, nxt_port_t *port);
void nxt_runtime_stop_app_processes(nxt_task_t *task, nxt_runtime_t *rt);
void nxt_runtime_port_send_quit(nxt_task_t *task, nxt_runtime_t *rt,
    nxt_port_t *port);

NXT_EXPORT nxt_port_t *nxt_runtime_port_find(nxt_runtime_t *rt, nxt_pid_t pid,
    nxt_port_id_t port_id);


/* STUB */
nxt_listen_socket_t *nxt_runtime_controller_socket(nxt_task_t *task,
    nxt_runtime_t *rt, nxt_sockaddr_t *sa);
nxt_int_t nxt_controller_config_load(nxt_task_t *task, nxt_runtime_t *rt);

/*
 * The exit status of a controller that cannot run the "--config" file.
 * Main ends unitd on it instead of restarting the controller, which would
 * read the same file.
 */
#define NXT_CONTROLLER_EXIT_CONFIG  2

nxt_bool_t nxt_controller_peer_allowed(nxt_uid_t uid, nxt_gid_t gid,
    const nxt_gid_t *groups, nxt_uint_t ngroups, nxt_uid_t euid,
    nxt_uid_t ctl_uid, nxt_gid_t ctl_gid);
nxt_listen_socket_t *nxt_runtime_listen_socket_add(nxt_runtime_t *rt,
    nxt_sockaddr_t *sa);
#if (NXT_HAVE_UNIX_DOMAIN)
void nxt_runtime_listen_sockets_unlink(nxt_runtime_t *rt);
#endif
nxt_int_t nxt_runtime_listen_sockets_create(nxt_task_t *task,
    nxt_runtime_t *rt);
nxt_int_t nxt_runtime_listen_sockets_enable(nxt_task_t *task,
    nxt_runtime_t *rt);

/* STUB */
void nxt_cdecl nxt_log_time_handler(nxt_uint_t level, nxt_log_t *log,
    const char *fmt, ...);

void nxt_stream_connection_init(nxt_task_t *task, void *obj, void *data);

nxt_int_t nxt_http_register_variables(void);
#if (NXT_HAVE_NJS)
void nxt_http_register_js_proto(nxt_js_conf_t *jcf);
#endif


#define nxt_runtime_process_each(rt, process)                                 \
    do {                                                                      \
        nxt_lvlhsh_each_t  _lhe;                                              \
        nxt_process_t      *_nxt;                                             \
                                                                              \
        for (process = nxt_runtime_process_first(rt, &_lhe);                  \
             process != NULL;                                                 \
             process = _nxt) {                                                \
                                                                              \
            _nxt = nxt_runtime_process_next(rt, &_lhe);                       \

#define nxt_runtime_process_loop                                              \
        }                                                                     \
    } while(0)


extern nxt_module_init_t  nxt_init_modules[];
extern nxt_uint_t         nxt_init_modules_n;


#if (NXT_TESTS)
/* The idle-connection close pass, for the idle close dispatch test. */
void nxt_runtime_test_close_idle_connections(nxt_event_engine_t *engine);
#endif


#endif /* _NXT_RUNTIME_H_INCLIDED_ */
