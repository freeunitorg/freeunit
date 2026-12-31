
/*
 * Copyright (C) FreeUnit Community
 */

#include <nxt_main.h>
#include <nxt_runtime.h>
#include <nxt_conf.h>
#include <nxt_core_module.h>


static const uint32_t  nxt_tls_module_compat[] = NXT_TLS_LIB_COMPAT;

static const nxt_core_module_type_t  nxt_tls_module_type = {
    .kind = "TLS module",
    .symbol = "nxt_tls_module",
    .prefix = "",
    .suffix = ".tls.so",
    .hint = "; choose one with --tls-module NAME",
    .version = NXT_TLS_LIB_VERSION,
    .compat_length = sizeof(nxt_tls_module_compat),
    .compat = nxt_tls_module_compat,
};

nxt_core_module_table_assert(nxt_tls_lib_t);


/*
 * Loads the TLS module of the modules directory.
 * Returns NULL, with an alert that says why, if there is no usable module:
 * the process runs on without TLS then.
 */
const nxt_tls_lib_t *
nxt_tls_module_load(nxt_task_t *task)
{
    /* --tls-module NAME: this file and no other. */
    return nxt_core_module_load(task, &nxt_tls_module_type,
                                task->thread->runtime->tls_module);
}
