/*
 * Copyright (C) FreeUnit contributors.
 */

/*
 * The sender checks of main for the messages that act as root for another
 * process.  Main accepts these types only from these senders:
 *
 *   CONF_STORE                                    the controller
 *   CERT_STORE, CERT_DELETE (with TLS)            the controller
 *   SCRIPT_STORE, SCRIPT_DELETE (with njs)        the controller
 *   CERT_GET (with TLS), SCRIPT_GET (with njs)    the router
 *   SOCKET, SOCKET_UNLINK, ACCESS_LOG             the router
 *   MODULES                                       the discovery process
 *
 * The test sends each type through the handler table of the main port from
 * main itself, the controller, the router, a prototype, a worker and a pid
 * that main does not know.  A wrong sender sends twice: with its own pid in
 * the header, and with the pid of the right sender there.  Main must read
 * the pid that the kernel gives, where the platform gives one.
 *
 * A refused message must be logged with one alert, must close its two
 * descriptors, must get no answer, and must do nothing.  The one difference
 * is SOCKET from an unknown pid, which has no alert.
 *
 * The right sender sends the same message.  It is one that main cannot carry
 * out: the state directories are not set, and the paths are in a directory
 * that is not there.  So main answers RPC_ERROR, and that answer shows that
 * the message passed the check.  SOCKET_UNLINK has no answer, but the file
 * is gone.
 *
 * When the controller becomes a separate program, main has to know it in
 * another way than by the pid of its child.  Whatever replaces this check,
 * the senders in the table that are refused must stay refused.
 */

#include <nxt_main.h>
#include <nxt_port.h>
#include <nxt_runtime.h>
#include <nxt_main_process.h>
#include <nxt_event_engine.h>
#include "nxt_tests.h"


/* The senders, by offset from the pid of this process. */
enum {
    NXT_MAIN_SENDER_MAIN = 0,
    NXT_MAIN_SENDER_CONTROLLER,
    NXT_MAIN_SENDER_ROUTER,
    NXT_MAIN_SENDER_PROTO,
    NXT_MAIN_SENDER_APP,
    NXT_MAIN_SENDER_UNKNOWN,
    NXT_MAIN_SENDER_MAX,
    /* No process of the fixture is the discovery process. */
    NXT_MAIN_SENDER_DISCOVERY = NXT_MAIN_SENDER_MAX,
};


/* What the message holds. */
enum {
    NXT_MAIN_SENDER_NAME = 0,
    NXT_MAIN_SENDER_PATH,
    NXT_MAIN_SENDER_SOCKADDR,
    NXT_MAIN_SENDER_SOCKFILE,
};


typedef struct {
    nxt_uint_t   type;
    nxt_uint_t   allowed;
    nxt_uint_t   body;
    const char   *name;
    /* The alert for a wrong sender, and for a pid with no port, or NULL. */
    const char   *alert;
    const char   *unknown;
} nxt_main_sender_case_t;


typedef struct {
    nxt_thread_t    *thr;
    nxt_task_t      *task;
    nxt_mp_t        *mp;
    nxt_runtime_t   *rt;
    nxt_port_t      *ports[NXT_MAIN_SENDER_MAX];
    nxt_port_t      *main_port;
    nxt_sockaddr_t  *bad_sa;
    nxt_sockaddr_t  *file_sa;
    char            *file;
    char            *bad_path;
} nxt_main_sender_ctx_t;


static const nxt_main_sender_case_t  nxt_main_sender_cases[] = {
    { _NXT_PORT_MSG_CONF_STORE, NXT_MAIN_SENDER_CONTROLLER,
      NXT_MAIN_SENDER_NAME, "CONF_STORE",
      "cannot store conf", "cannot store conf" },
#if (NXT_TLS)
    { _NXT_PORT_MSG_CERT_STORE, NXT_MAIN_SENDER_CONTROLLER,
      NXT_MAIN_SENDER_NAME, "CERT_STORE",
      "cannot store certificates", "cannot store certificates" },
    { _NXT_PORT_MSG_CERT_DELETE, NXT_MAIN_SENDER_CONTROLLER,
      NXT_MAIN_SENDER_NAME, "CERT_DELETE",
      "cannot delete certificates", "cannot delete certificates" },
    { _NXT_PORT_MSG_CERT_GET, NXT_MAIN_SENDER_ROUTER,
      NXT_MAIN_SENDER_NAME, "CERT_GET",
      "cannot read certificates", "process port not found" },
#endif
#if (NXT_HAVE_NJS)
    { _NXT_PORT_MSG_SCRIPT_STORE, NXT_MAIN_SENDER_CONTROLLER,
      NXT_MAIN_SENDER_NAME, "SCRIPT_STORE",
      "cannot store scripts", "cannot store scripts" },
    { _NXT_PORT_MSG_SCRIPT_DELETE, NXT_MAIN_SENDER_CONTROLLER,
      NXT_MAIN_SENDER_NAME, "SCRIPT_DELETE",
      "cannot delete scripts", "cannot delete scripts" },
    { _NXT_PORT_MSG_SCRIPT_GET, NXT_MAIN_SENDER_ROUTER,
      NXT_MAIN_SENDER_NAME, "SCRIPT_GET",
      "cannot read scripts", "process port not found" },
#endif
    { _NXT_PORT_MSG_ACCESS_LOG, NXT_MAIN_SENDER_ROUTER,
      NXT_MAIN_SENDER_PATH, "ACCESS_LOG",
      "cannot open access log", "cannot open access log" },
#if (NXT_HAVE_UNIX_DOMAIN)
    { _NXT_PORT_MSG_SOCKET, NXT_MAIN_SENDER_ROUTER,
      NXT_MAIN_SENDER_SOCKADDR, "SOCKET",
      "cannot create listener sockets", NULL },
    { _NXT_PORT_MSG_SOCKET_UNLINK, NXT_MAIN_SENDER_ROUTER,
      NXT_MAIN_SENDER_SOCKFILE, "SOCKET_UNLINK",
      "cannot unlink listener sockets", "cannot unlink listener sockets" },
#endif
    { _NXT_PORT_MSG_MODULES, NXT_MAIN_SENDER_DISCOVERY,
      NXT_MAIN_SENDER_NAME, "MODULES",
      "cannot send modules", "cannot send modules" },
};


static const char  *nxt_main_sender_names[] = {
    "main", "the controller", "the router", "a prototype", "a worker",
    "an unknown process",
};


static nxt_uint_t         nxt_main_sender_alerts;
static nxt_log_handler_t  nxt_main_sender_next_handler;
/* The last alert. */
static u_char             nxt_main_sender_alert[NXT_MAX_ERROR_STR + 1];


/* Counts the alerts, keeps the last one, and logs as before. */

static void nxt_cdecl
nxt_main_sender_log(nxt_uint_t level, nxt_log_t *log, const char *fmt, ...)
{
    u_char   *p;
    va_list  args;
    u_char   msg[NXT_MAX_ERROR_STR];

    va_start(args, fmt);
    p = nxt_vsprintf(msg, msg + sizeof(msg), fmt, args);
    va_end(args);

    if (level == NXT_LOG_ALERT) {
        nxt_main_sender_alerts++;

        nxt_memcpy(nxt_main_sender_alert, msg, p - msg);
        nxt_main_sender_alert[p - msg] = '\0';
    }

    nxt_main_sender_next_handler(level, log, "%*s", (size_t) (p - msg), msg);
}


/* The number of answers on all ports, and the last one. */

static nxt_uint_t
nxt_main_sender_replies(nxt_main_sender_ctx_t *ctx,
    nxt_port_send_msg_t **last)
{
    nxt_uint_t        i, n;
    nxt_port_t        *port;
    nxt_queue_link_t  *link;

    n = 0;
    *last = NULL;

    for (i = 0; i < NXT_MAIN_SENDER_MAX; i++) {
        port = ctx->ports[i];

        if (port == NULL) {
            continue;
        }

        for (link = nxt_queue_first(&port->messages);
             link != nxt_queue_tail(&port->messages);
             link = nxt_queue_next(link))
        {
            n++;
            *last = nxt_queue_link_data(link, nxt_port_send_msg_t, link);
        }
    }

    return n;
}


/* SOCKET_UNLINK removes this file: it is that of a listener of main. */

static nxt_int_t
nxt_main_sender_file(nxt_main_sender_ctx_t *ctx)
{
    nxt_fd_t             fd;
    nxt_listen_socket_t  *ls;

    fd = open(ctx->file, O_WRONLY | O_CREAT, 0600);

    NXT_TEST_CHECK(ctx->thr->log, fd != -1,
                   "main sender gate test: open(\"%s\") failed %E", ctx->file,
                   nxt_errno);

    (void) close(fd);

    if (ctx->rt->listen_sockets->nelts == 0) {
        ls = nxt_array_zero_add(ctx->rt->listen_sockets);

        NXT_TEST_CHECK(ctx->thr->log, ls != NULL,
                       "main sender gate test: no listener");

        ls->sockaddr = ctx->file_sa;
    }

    return NXT_OK;
}


static void
nxt_main_sender_send(nxt_main_sender_ctx_t *ctx,
    const nxt_main_sender_case_t *c, nxt_uint_t sender, nxt_uint_t header,
    nxt_fd_t fd[2])
{
    u_char               *body;
    size_t               size;
    nxt_buf_t            b;
    nxt_port_recv_msg_t  msg;

    switch (c->body) {

    case NXT_MAIN_SENDER_PATH:
        body = (u_char *) ctx->bad_path;
        size = nxt_strlen(ctx->bad_path) + 1;
        break;

    case NXT_MAIN_SENDER_SOCKADDR:
        body = (u_char *) ctx->bad_sa;
        size = nxt_sockaddr_size(ctx->bad_sa);
        break;

    case NXT_MAIN_SENDER_SOCKFILE:
        body = (u_char *) ctx->file_sa;
        size = nxt_sockaddr_size(ctx->file_sa);
        break;

    default:
        body = (u_char *) "name";
        size = 5;
        break;
    }

    nxt_memzero(&b, sizeof(nxt_buf_t));

    b.mem.start = body;
    b.mem.pos = body;
    b.mem.free = body + size;
    b.mem.end = body + size;

    nxt_memzero(&msg, sizeof(nxt_port_recv_msg_t));

    msg.buf = &b;
    msg.port = ctx->main_port;
    msg.fd[0] = fd[0];
    msg.fd[1] = fd[1];
    msg.port_msg.type = c->type;
    msg.port_msg.pid = nxt_pid + (nxt_pid_t) header;
    msg.port_msg.stream = 0x1234;
#if (NXT_USE_CMSG_PID)
    msg.cmsg_pid = nxt_pid + (nxt_pid_t) sender;
#endif

    nxt_main_test_run_port_handler(ctx->task, &msg);

    fd[0] = msg.fd[0];
    fd[1] = msg.fd[1];
}


static nxt_int_t
nxt_main_sender_refused(nxt_main_sender_ctx_t *ctx,
    const nxt_main_sender_case_t *c, nxt_uint_t sender, nxt_uint_t header)
{
    nxt_fd_t             fd[2], sent[2];
    nxt_bool_t           closed;
    const char           *alert, *from, *forged;
    nxt_uint_t           replies;
    nxt_port_send_msg_t  *last;

    from = nxt_main_sender_names[sender];
    forged = (header != sender) ? ", with another pid in the header," : "";
    alert = (sender == NXT_MAIN_SENDER_UNKNOWN) ? c->unknown : c->alert;

    replies = nxt_main_sender_replies(ctx, &last);

    sent[0] = open("/dev/null", O_RDONLY);
    sent[1] = open("/dev/null", O_RDONLY);

    NXT_TEST_CHECK(ctx->thr->log, sent[0] != -1 && sent[1] != -1,
                   "main sender gate test: open(\"/dev/null\") failed %E",
                   nxt_errno);

    fd[0] = sent[0];
    fd[1] = sent[1];

    nxt_main_sender_alerts = 0;
    nxt_main_sender_alert[0] = '\0';

    nxt_main_sender_send(ctx, c, sender, header, fd);

    closed = 1;

    if (nxt_test_fd_is_open(sent[0])) {
        (void) close(sent[0]);
        closed = 0;
    }

    if (nxt_test_fd_is_open(sent[1])) {
        (void) close(sent[1]);
        closed = 0;
    }

    /* The log line is checked first: the test fails there without a gate. */

    if (alert != NULL) {
        NXT_TEST_CHECK(ctx->thr->log,
                       nxt_main_sender_alerts == 1
                       && strstr((char *) nxt_main_sender_alert, alert)
                          != NULL,
                       "main sender gate test: %s from %s%s got %ui alerts, "
                       "the last is \"%s\"; expected one with \"%s\"",
                       c->name, from, forged, nxt_main_sender_alerts,
                       nxt_main_sender_alert, alert);

    } else {
        NXT_TEST_CHECK(ctx->thr->log, nxt_main_sender_alerts == 0,
                       "main sender gate test: %s from %s%s got an alert: "
                       "\"%s\"", c->name, from, forged,
                       nxt_main_sender_alert);
    }

    NXT_TEST_CHECK(ctx->thr->log, closed && fd[0] == -1 && fd[1] == -1,
                   "main sender gate test: %s from %s%s kept a descriptor",
                   c->name, from, forged);

    NXT_TEST_CHECK(ctx->thr->log,
                   nxt_main_sender_replies(ctx, &last) == replies,
                   "main sender gate test: %s from %s%s got an answer",
                   c->name, from, forged);

    NXT_TEST_CHECK(ctx->thr->log, nxt_main_test_store_pid() == 0,
                   "main sender gate test: %s from %s%s started a store",
                   c->name, from, forged);

    NXT_TEST_CHECK(ctx->thr->log, access(ctx->file, F_OK) == 0,
                   "main sender gate test: %s from %s%s removed \"%s\"",
                   c->name, from, forged, ctx->file);

    return NXT_OK;
}


static nxt_int_t
nxt_main_sender_accepted(nxt_main_sender_ctx_t *ctx,
    const nxt_main_sender_case_t *c)
{
    nxt_fd_t             fd[2];
    nxt_uint_t           replies, count;
    nxt_port_send_msg_t  *last;

    replies = nxt_main_sender_replies(ctx, &last);

    fd[0] = -1;
    fd[1] = -1;

    nxt_main_sender_alert[0] = '\0';

    nxt_main_sender_send(ctx, c, c->allowed, c->allowed, fd);

    NXT_TEST_CHECK(ctx->thr->log,
                   strstr((char *) nxt_main_sender_alert, c->alert) == NULL,
                   "main sender gate test: %s from %s was refused",
                   c->name, nxt_main_sender_names[c->allowed]);

    count = nxt_main_sender_replies(ctx, &last);

    if (c->body == NXT_MAIN_SENDER_SOCKFILE) {
        NXT_TEST_CHECK(ctx->thr->log,
                       count == replies && access(ctx->file, F_OK) != 0,
                       "main sender gate test: %s from %s did not remove "
                       "\"%s\"", c->name, nxt_main_sender_names[c->allowed],
                       ctx->file);

        return nxt_main_sender_file(ctx);
    }

    /* The answer is on the port of the sender, for the stream of the call. */

    NXT_TEST_CHECK(ctx->thr->log, count == replies + 1,
                   "main sender gate test: %s from %s got %ui answers, "
                   "expected 1", c->name, nxt_main_sender_names[c->allowed],
                   count - replies);

    last = nxt_queue_link_data(
                    nxt_queue_last(&ctx->ports[c->allowed]->messages),
                    nxt_port_send_msg_t, link);

    NXT_TEST_CHECK(ctx->thr->log,
                   last->port_msg.type == _NXT_PORT_MSG_RPC_ERROR
                   && last->port_msg.stream == 0x1234,
                   "main sender gate test: %s from %s was answered with type "
                   "%d for stream %uD", c->name,
                   nxt_main_sender_names[c->allowed],
                   (int) last->port_msg.type, last->port_msg.stream);

    return NXT_OK;
}


static nxt_int_t
nxt_main_sender_run(nxt_main_sender_ctx_t *ctx)
{
    nxt_uint_t                    i, sender;
    const nxt_main_sender_case_t  *c;

    for (i = 0; i < nxt_nitems(nxt_main_sender_cases); i++) {
        c = &nxt_main_sender_cases[i];

        for (sender = 0; sender < NXT_MAIN_SENDER_MAX; sender++) {

            if (sender == c->allowed) {
                if (nxt_main_sender_accepted(ctx, c) != NXT_OK) {
                    return NXT_ERROR;
                }

                continue;
            }

            if (nxt_main_sender_refused(ctx, c, sender, sender) != NXT_OK) {
                return NXT_ERROR;
            }

#if (NXT_USE_CMSG_PID)
            if (c->allowed < NXT_MAIN_SENDER_MAX
                && nxt_main_sender_refused(ctx, c, sender, c->allowed)
                   != NXT_OK)
            {
                return NXT_ERROR;
            }
#endif
        }
    }

    return NXT_OK;
}


static nxt_int_t
nxt_main_sender_fixture(nxt_main_sender_ctx_t *ctx, const char *dir)
{
    u_char      *p, *end;
    size_t      size;
    nxt_str_t   addr;
    nxt_port_t  *port;
    nxt_uint_t  i;

    static const nxt_process_type_t  types[] = {
        NXT_PROCESS_MAIN, NXT_PROCESS_CONTROLLER, NXT_PROCESS_ROUTER,
        NXT_PROCESS_PROTOTYPE, NXT_PROCESS_APP,
    };

    for (i = 0; i < nxt_nitems(types); i++) {
        port = nxt_runtime_process_port_create(ctx->task, ctx->rt,
                                               nxt_pid + (nxt_pid_t) i, 0,
                                               types[i]);
        if (nxt_slow_path(port == NULL)) {
            return NXT_ERROR;
        }

        /* An answer stays in port->messages: write_ready is not set. */
        port->pair[0] = -1;
        port->pair[1] = -1;
        port->socket.fd = -1;

        ctx->ports[i] = port;
        ctx->rt->port_by_type[types[i]] = port;
    }

    ctx->main_port = ctx->ports[NXT_MAIN_SENDER_MAIN];

    size = nxt_strlen(dir) + nxt_length("unix:/missing/file") + 1;

    ctx->file = nxt_mp_alloc(ctx->mp, size);
    ctx->bad_path = nxt_mp_alloc(ctx->mp, size);
    addr.start = nxt_mp_alloc(ctx->mp, size);

    if (nxt_slow_path(ctx->file == NULL || ctx->bad_path == NULL
                      || addr.start == NULL))
    {
        return NXT_ERROR;
    }

    p = (u_char *) ctx->file;
    (void) nxt_sprintf(p, p + size, "%s/file%Z", dir);

    p = (u_char *) ctx->bad_path;
    (void) nxt_sprintf(p, p + size, "%s/missing/file%Z", dir);

    end = nxt_sprintf(addr.start, addr.start + size, "unix:%s", ctx->file);
    addr.length = end - addr.start;

    ctx->file_sa = nxt_sockaddr_parse(ctx->mp, &addr);
    if (nxt_slow_path(ctx->file_sa == NULL)) {
        return NXT_ERROR;
    }

    end = nxt_sprintf(addr.start, addr.start + size, "unix:%s", ctx->bad_path);
    addr.length = end - addr.start;

    ctx->bad_sa = nxt_sockaddr_parse(ctx->mp, &addr);
    if (nxt_slow_path(ctx->bad_sa == NULL)) {
        return NXT_ERROR;
    }

    ctx->file_sa->type = SOCK_STREAM;
    ctx->bad_sa->type = SOCK_STREAM;

    return nxt_main_sender_file(ctx);
}


nxt_int_t
nxt_main_sender_gate_test(nxt_thread_t *thr)
{
    nxt_mp_t               *mp;
    nxt_int_t              ret;
    nxt_port_t             *port;
    nxt_uint_t             i;
    const char             *tmpdir;
    nxt_runtime_t          *rt, *saved_rt;
    nxt_event_engine_t     engine, *saved_engine;
    nxt_main_sender_ctx_t  ctx;
    char                   dir[NXT_MAX_PATH_LEN];

    nxt_thread_time_update(thr);
    nxt_log_error(NXT_LOG_NOTICE, thr->log, "main sender gate test started");

    tmpdir = getenv("TMPDIR");

    /* A path of a Unix socket is short. */
    if (tmpdir == NULL || tmpdir[0] != '/' || nxt_strlen(tmpdir) > 40) {
        tmpdir = "/tmp";
    }

    (void) nxt_sprintf((u_char *) dir, (u_char *) dir + sizeof(dir),
                       "%s/nxt_main_sender.XXXXXX%Z", tmpdir);

    if (nxt_slow_path(mkdtemp(dir) == NULL)) {
        nxt_log_alert(thr->log, "main sender gate test: mkdtemp(\"%s\") "
                      "failed %E", dir, nxt_errno);
        return NXT_ERROR;
    }

    ret = NXT_ERROR;

    mp = nxt_mp_create(1024, 128, 256, 32);
    if (nxt_slow_path(mp == NULL)) {
        (void) rmdir(dir);
        return NXT_ERROR;
    }

    rt = nxt_mp_zalloc(mp, sizeof(nxt_runtime_t));

    if (nxt_slow_path(rt == NULL
                      || nxt_thread_mutex_create(&rt->processes_mutex)
                         != NXT_OK))
    {
        nxt_mp_destroy(mp);
        (void) rmdir(dir);
        return NXT_ERROR;
    }

    rt->mem_pool = mp;

    nxt_memzero(&engine, sizeof(engine));
    nxt_work_queue_cache_create(&engine.work_queue_cache, 1024);
    engine.fast_work_queue.cache = &engine.work_queue_cache;
    nxt_work_queue_name(&engine.fast_work_queue, "fast");
    engine.mem_pool = mp;

    saved_rt = thr->runtime;
    saved_engine = thr->engine;
    thr->runtime = rt;
    thr->engine = &engine;
    rt->main_engine = &engine;

    nxt_memzero(&ctx, sizeof(ctx));

    ctx.thr = thr;
    ctx.task = thr->task;
    ctx.task->thread = thr;
    ctx.mp = mp;
    ctx.rt = rt;

    rt->listen_sockets = nxt_array_create(mp, 1, sizeof(nxt_listen_socket_t));

    if (nxt_slow_path(rt->listen_sockets == NULL
                      || nxt_main_sender_fixture(&ctx, dir) != NXT_OK))
    {
        nxt_log_alert(thr->log, "main sender gate test: no fixture");
        goto done;
    }

    nxt_main_sender_next_handler = ctx.task->log->handler;
    ctx.task->log->handler = nxt_main_sender_log;

    ret = nxt_main_sender_run(&ctx);

    ctx.task->log->handler = nxt_main_sender_next_handler;

    if (ret == NXT_OK) {
        nxt_log_error(NXT_LOG_NOTICE, thr->log, "main sender gate test passed");
    }

done:

    for (i = 0; i < NXT_MAIN_SENDER_MAX; i++) {
        port = ctx.ports[i];

        if (port != NULL) {
            nxt_port_test_run_error_handler(ctx.task, port);
            nxt_port_close(ctx.task, port);
            nxt_runtime_port_remove(ctx.task, port);
        }
    }

    thr->runtime = saved_rt;
    thr->engine = saved_engine;

    nxt_work_queue_cache_destroy(&engine.work_queue_cache);

    nxt_thread_mutex_destroy(&rt->processes_mutex);

    if (ctx.file != NULL) {
        (void) unlink(ctx.file);
    }

    (void) rmdir(dir);

    nxt_mp_destroy(mp);

    return ret;
}
