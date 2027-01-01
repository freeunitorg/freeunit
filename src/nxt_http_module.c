
/*
 * Copyright (C) FreeUnit Community
 */

#include <nxt_router.h>
#include <nxt_http.h>
#include <nxt_upstream.h>
#include <nxt_runtime.h>
#include <nxt_core_module.h>


static const uint32_t  nxt_http_module_compat[] = NXT_HTTP_PROTO_LIB_COMPAT;

/* The kind and the prefix are different for every protocol. */
static const nxt_core_module_type_t  nxt_http_module_type = {
    .symbol = "nxt_http_proto_module",
    .suffix = ".proto.so",
    .hint = "",
    .version = NXT_HTTP_PROTO_LIB_VERSION,
    .compat_length = sizeof(nxt_http_module_compat),
    .compat = nxt_http_module_compat,
};

nxt_core_module_table_assert(nxt_http_proto_lib_t);


const nxt_http_proto_lib_t *
nxt_http_module_load(nxt_task_t *task, const char *file, const char *kind)
{
    nxt_core_module_type_t  type;

    type = nxt_http_module_type;
    type.kind = kind;
    type.prefix = file;

    return nxt_core_module_load(task, &type, NULL);
}
