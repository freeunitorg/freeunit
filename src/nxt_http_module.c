
/*
 * Copyright (C) FreeUnit Community
 */

#include <nxt_router.h>
#include <nxt_http.h>
#include <nxt_upstream.h>
#include <nxt_runtime.h>
#include <nxt_core_module.h>

#include <glob.h>


static const uint32_t  nxt_http_module_compat[] = NXT_HTTP_PROTO_LIB_COMPAT;

static const nxt_core_module_type_t  nxt_http_module_type = {
    .kind = "HTTP/1 module",
    .symbol = "nxt_http_proto_module",
    .version = NXT_HTTP_PROTO_LIB_VERSION,
    .compat_length = sizeof(nxt_http_module_compat),
    .compat = nxt_http_module_compat,
};

nxt_core_module_table_assert(nxt_http_proto_lib_t);


const nxt_http_proto_lib_t *
nxt_http_module_load(nxt_task_t *task)
{
    int                         ret;
    glob_t                      glb;
    nxt_str_t                   dir;
    nxt_runtime_t               *rt;
    nxt_file_name_str_t         pattern;
    const nxt_http_proto_lib_t  *lib;

    rt = task->thread->runtime;

    /* rt->modules is the pattern that finds the language modules. */
    dir.start = (u_char *) rt->modules;
    dir.length = nxt_strlen(rt->modules) - nxt_length("*.unit.so");

    if (nxt_slow_path(nxt_file_name_create(rt->mem_pool, &pattern,
                                           "%Vhttp1*.proto.so%Z", &dir)
                      != NXT_OK))
    {
        return NULL;
    }

    ret = glob((char *) pattern.start, 0, NULL, &glb);

    if (ret != 0) {
        nxt_alert(task, "no HTTP/1 module: %s \"%FN\"",
                  (ret == GLOB_NOMATCH) ? "no accessible file matches"
                                        : "cannot search for",
                  pattern.start);
        return NULL;
    }

    lib = NULL;

    if (glb.gl_pathc > 1) {
        nxt_alert(task, "no HTTP/1 module is loaded: more than one file "
                  "matches \"%FN\": \"%s\" and \"%s\"", pattern.start,
                  glb.gl_pathv[0], glb.gl_pathv[1]);

    } else {
        lib = nxt_core_module_open(task, glb.gl_pathv[0],
                                   &nxt_http_module_type);
    }

    globfree(&glb);

    return lib;
}
