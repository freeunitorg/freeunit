
/*
 * Copyright (C) FreeUnit Community
 */

#include <nxt_router.h>
#include <nxt_http.h>
#include <nxt_upstream.h>
#include <nxt_runtime.h>
#include <nxt_core_module.h>


static const uint32_t  nxt_http_module_compat[] = NXT_HTTP_PROTO_LIB_COMPAT;

static const nxt_core_module_type_t  nxt_http_module_type = {
    .kind = "HTTP/1 module",
    .symbol = "nxt_http_proto_module",
    .prefix = "http1",
    .suffix = ".proto.so",
    .hint = "",
    .version = NXT_HTTP_PROTO_LIB_VERSION,
    .compat_length = sizeof(nxt_http_module_compat),
    .compat = nxt_http_module_compat,
};

nxt_core_module_table_assert(nxt_http_proto_lib_t);


const nxt_http_proto_lib_t *
nxt_http_module_load(nxt_task_t *task)
{
    return nxt_core_module_load(task, &nxt_http_module_type, NULL);
}
