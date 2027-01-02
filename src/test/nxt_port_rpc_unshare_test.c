/*
 * Copyright (C) FreeUnit contributors.
 */

/*
 * Regression test: the prototype and its workers must not share the router's
 * RPC stream counter.  nxt_port_rpc_init() maps the counter MAP_SHARED, and
 * the prototype inherited that mapping, so a stream number in the prototype
 * and its workers reused the router's numbers.  nxt_proto_setup() calls
 * nxt_port_rpc_unshare() to replace the page with a private copy.
 *
 * The test first proves that the inherited mapping is shared: a forked child
 * writes to it and the parent sees the write.  It then runs the prototype's
 * real setup, which must keep the current counter and leave a mapping that a
 * forked child cannot change.  A no-op nxt_port_rpc_unshare() or a removed
 * call in nxt_proto_setup() leaves the page shared and fails the second
 * child.
 */

#include <nxt_main.h>
#include <nxt_port_rpc.h>
#include <nxt_runtime.h>
#include <nxt_application.h>
#include <nxt_main_process.h>
#include "nxt_tests.h"


/*
 * Fork a child that writes "value" to the stream counter.  Sets "seen" when
 * the write is visible in this process afterwards, and restores the previous
 * counter.
 */

static nxt_int_t
nxt_port_rpc_unshare_test_child_write(nxt_thread_t *thr, uint32_t value,
    nxt_bool_t *seen)
{
    int       status;
    pid_t     child;
    uint32_t  old;

    old = nxt_port_rpc_test_stream_ident();

    child = fork();

    if (child == -1) {
        nxt_log_error(NXT_LOG_NOTICE, thr->log,
                      "port rpc unshare test: fork() failed %E", nxt_errno);
        return NXT_ERROR;
    }

    if (child == 0) {
        (void) nxt_port_rpc_test_set_stream_ident(value);
        _exit(0);
    }

    while (waitpid(child, &status, 0) != child) {
        if (nxt_errno != NXT_EINTR) {
            nxt_log_error(NXT_LOG_NOTICE, thr->log,
                          "port rpc unshare test: waitpid() failed %E",
                          nxt_errno);
            return NXT_ERROR;
        }
    }

    if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) {
        nxt_log_error(NXT_LOG_NOTICE, thr->log,
                      "port rpc unshare test: the child exited abnormally");
        return NXT_ERROR;
    }

    *seen = (nxt_port_rpc_test_stream_ident() == value);

    (void) nxt_port_rpc_test_set_stream_ident(old);

    return NXT_OK;
}


static int
nxt_port_rpc_unshare_test_child(void *data)
{
    nxt_app_lang_module_t   lang;
    nxt_array_t             languages;
    nxt_bool_t              seen;
    nxt_common_app_conf_t   app_conf;
    nxt_int_t               ret;
    nxt_process_t           process;
    nxt_runtime_t           rt;
    nxt_task_t              *task;
    nxt_thread_t            *thr;
    nxt_runtime_t           *saved_rt;
    uint32_t                saved, value;

    thr = nxt_thread();
    task = thr->task;
    task->thread = thr;

    if (nxt_port_rpc_init() != NXT_OK) {
        nxt_log_error(NXT_LOG_NOTICE, thr->log,
                      "port rpc unshare test: nxt_port_rpc_init() failed");
        return 2;
    }

    saved = nxt_port_rpc_test_stream_ident();
    value = saved + 1;

    if (nxt_port_rpc_unshare_test_child_write(thr, value, &seen) != NXT_OK) {
        return 3;
    }

    if (!seen) {
        nxt_log_error(NXT_LOG_NOTICE, thr->log,
                      "port rpc unshare test: the counter was not shared "
                      "before the setup");
        return 4;
    }

    nxt_memzero(&rt, sizeof(nxt_runtime_t));
    nxt_memzero(&languages, sizeof(nxt_array_t));
    nxt_memzero(&lang, sizeof(nxt_app_lang_module_t));
    nxt_memzero(&process, sizeof(nxt_process_t));
    nxt_memzero(&app_conf, sizeof(nxt_common_app_conf_t));

    lang.type = NXT_APP_EXTERNAL;
    lang.version = (u_char *) "";
    lang.module = &nxt_external_module;

    languages.elts = &lang;
    languages.nelts = 1;
    languages.size = sizeof(nxt_app_lang_module_t);
    languages.nalloc = 1;

    rt.languages = &languages;

    nxt_str_set(&app_conf.type, "external");
    process.data.app = &app_conf;

    /* A value of its own: the setup must keep it, not the initial one. */

    (void) nxt_port_rpc_test_set_stream_ident(0x13572468u);
    saved = nxt_port_rpc_test_stream_ident();
    value = saved + 1;

    saved_rt = thr->runtime;
    thr->runtime = &rt;

    ret = nxt_proto_process.setup(task, &process);

    thr->runtime = saved_rt;

    if (ret != NXT_OK) {
        nxt_log_error(NXT_LOG_NOTICE, thr->log,
                      "port rpc unshare test: proto setup failed (%d)", ret);
        return 5;
    }

    if (nxt_port_rpc_test_stream_ident() != saved) {
        nxt_log_error(NXT_LOG_NOTICE, thr->log,
                      "port rpc unshare test: the setup changed the stream "
                      "counter from %uD to %uD", saved,
                      nxt_port_rpc_test_stream_ident());
        return 6;
    }

    if (nxt_port_rpc_unshare_test_child_write(thr, value, &seen) != NXT_OK) {
        return 7;
    }

    if (seen) {
        nxt_log_error(NXT_LOG_NOTICE, thr->log,
                      "port rpc unshare test: the stream counter is still "
                      "shared after the setup");
        return 8;
    }

    return 0;
}


nxt_int_t
nxt_port_rpc_unshare_test(nxt_thread_t *thr)
{
    int  rc;

    nxt_thread_time_update(thr);
    nxt_log_error(NXT_LOG_NOTICE, thr->log,
                  "port rpc unshare test started");

    rc = nxt_test_in_child(thr, "port rpc unshare test",
                           nxt_port_rpc_unshare_test_child, NULL);

    NXT_TEST_CHECK(thr->log, rc == 0,
                   "port rpc unshare test failed at step %d", rc);

    nxt_log_error(NXT_LOG_NOTICE, thr->log, "port rpc unshare test passed");

    return NXT_OK;
}
