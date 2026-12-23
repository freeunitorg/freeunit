
/*
 * Copyright (C) FreeUnit Community
 */

#include <nxt_main.h>
#include <nxt_runtime.h>
#include <nxt_conf.h>
#include <nxt_core_module.h>

#include <glob.h>


static const uint32_t  nxt_tls_module_compat[] = NXT_TLS_LIB_COMPAT;

static const nxt_core_module_type_t  nxt_tls_module_type = {
    .kind = "TLS module",
    .symbol = "nxt_tls_module",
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
    int                  ret;
    glob_t               glb;
    nxt_str_t            dir;
    const char           *name;
    nxt_runtime_t        *rt;
    nxt_file_name_str_t  pattern;
    const nxt_tls_lib_t  *lib;

    rt = task->thread->runtime;

    /* rt->modules is the pattern that finds the language modules. */
    dir.start = (u_char *) rt->modules;
    dir.length = nxt_strlen(rt->modules) - nxt_length("*.unit.so");

    name = (rt->tls_module != NULL) ? rt->tls_module : "*";

    if (nxt_slow_path(nxt_file_name_create(rt->mem_pool, &pattern,
                                           "%V%s.tls.so%Z", &dir, name)
                      != NXT_OK))
    {
        return NULL;
    }

    if (rt->tls_module != NULL) {
        /* --tls-module NAME: this file and no other. */
        return nxt_core_module_open(task, (char *) pattern.start,
                                    &nxt_tls_module_type);
    }

    ret = glob((char *) pattern.start, 0, NULL, &glb);

    if (ret != 0) {
        nxt_alert(task, "no TLS module: %s \"%FN\"",
                  (ret == GLOB_NOMATCH) ? "no accessible file matches"
                                        : "cannot search for",
                  pattern.start);
        return NULL;
    }

    lib = NULL;

    if (glb.gl_pathc > 1) {
        nxt_alert(task, "no TLS module is loaded: more than one file "
                  "matches \"%FN\": \"%s\" and \"%s\"; choose one with "
                  "--tls-module NAME", pattern.start,
                  glb.gl_pathv[0], glb.gl_pathv[1]);

    } else {
        lib = nxt_core_module_open(task, glb.gl_pathv[0],
                                   &nxt_tls_module_type);
    }

    globfree(&glb);

    return lib;
}
