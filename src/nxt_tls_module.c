
/*
 * Copyright (C) FreeUnit Community
 */

#include <nxt_main.h>
#include <nxt_runtime.h>
#include <nxt_conf.h>

#include <dlfcn.h>
#include <glob.h>

#if (NXT_LINUX)
#include <link.h>
#endif


/* The table that a module exports. */
#define NXT_TLS_MODULE_SYMBOL  "nxt_tls_module"


static const nxt_tls_lib_t *nxt_tls_module_open(nxt_task_t *task,
    const char *file);
#if (NXT_LINUX)
static nxt_int_t nxt_tls_module_complete(nxt_task_t *task, const char *name);
#endif
static nxt_int_t nxt_tls_module_check(nxt_task_t *task, const char *file,
    const nxt_tls_lib_t *lib);


static const uint32_t  nxt_tls_module_compat[] = NXT_TLS_LIB_COMPAT;


/*
 * Loads the TLS module of the modules directory and adds it to the services.
 * Returns NULL, with an alert that says why, if there is no usable module:
 * the process runs on without TLS then.
 */
const nxt_tls_lib_t *
nxt_tls_module_load(nxt_task_t *task)
{
    int                  ret;
    glob_t               glb;
    nxt_str_t            dir;
    nxt_runtime_t        *rt;
    nxt_service_t        service;
    nxt_file_name_str_t  pattern;
    const nxt_tls_lib_t  *lib;

    rt = task->thread->runtime;

    /* rt->modules is the pattern that finds the language modules. */
    dir.start = (u_char *) rt->modules;
    dir.length = nxt_strlen(rt->modules) - nxt_length("*.unit.so");

    if (rt->tls_module != NULL) {
        /* --tls-module NAME: this file and no other. */
        if (nxt_slow_path(nxt_file_name_create(rt->mem_pool, &pattern,
                                               "%V%s.tls.so%Z", &dir,
                                               rt->tls_module)
                          != NXT_OK))
        {
            return NULL;
        }

        lib = nxt_tls_module_open(task, (char *) pattern.start);
        if (lib == NULL) {
            return NULL;
        }

        goto add;
    }

    if (nxt_slow_path(nxt_file_name_create(rt->mem_pool, &pattern,
                                           "%V*.tls.so%Z", &dir)
                      != NXT_OK))
    {
        return NULL;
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
        lib = nxt_tls_module_open(task, glb.gl_pathv[0]);
    }

    globfree(&glb);

    if (lib == NULL) {
        return NULL;
    }

add:

    service.type = "SSL/TLS";
    service.name = "OpenSSL";
    service.service = lib;

    if (nxt_slow_path(nxt_service_add(rt->services, &service) != NXT_OK)) {
        return NULL;
    }

    return lib;
}


static const nxt_tls_lib_t *
nxt_tls_module_open(nxt_task_t *task, const char *file)
{
    void                 *dl;
    const nxt_tls_lib_t  *lib;

#if (NXT_LINUX)
    if (nxt_slow_path(nxt_tls_module_complete(task, file) != NXT_OK)) {
        return NULL;
    }
#endif

    dl = dlopen(file, RTLD_LOCAL | RTLD_NOW);

    if (nxt_slow_path(dl == NULL)) {
        nxt_alert(task, "failed to load TLS module \"%s\": %s",
                  file, dlerror());
        return NULL;
    }

    lib = dlsym(dl, NXT_TLS_MODULE_SYMBOL);

    if (nxt_slow_path(lib == NULL)) {
        nxt_alert(task, "failed to load TLS module \"%s\": no \"%s\" symbol",
                  file, NXT_TLS_MODULE_SYMBOL);
        goto fail;
    }

    if (nxt_slow_path(nxt_tls_module_check(task, file, lib) != NXT_OK)) {
        goto fail;
    }

    /* The module stays loaded as long as the process runs. */

    nxt_log(task, NXT_LOG_INFO, "TLS module \"%s\" loaded", file);

    return lib;

fail:

    (void) dlclose(dl);

    return NULL;
}


#if (NXT_LINUX)

/*
 * dlopen() maps the file and does not compare its size with the segments, so
 * a file that was cut short raises SIGBUS there, and main would start the
 * process again and again.  A linker puts the section headers at the end of
 * the file: if they are inside it, the file is not cut.  Anything else that
 * is wrong with the file is left to dlopen().
 */
static nxt_int_t
nxt_tls_module_complete(nxt_task_t *task, const char *name)
{
    ssize_t          n;
    uint64_t         end;
    nxt_int_t        ret;
    nxt_file_t       file;
    ElfW(Ehdr)       eh;
    nxt_file_info_t  fi;

    nxt_memzero(&file, sizeof(nxt_file_t));

    file.name = (nxt_file_name_t *) name;

    ret = nxt_file_open(task, &file, NXT_FILE_RDONLY, NXT_FILE_OPEN, 0);
    if (nxt_slow_path(ret != NXT_OK)) {
        nxt_alert(task, "failed to load TLS module \"%s\": open() failed %E",
                  name, file.error);
        return NXT_ERROR;
    }

    n = nxt_file_read(&file, (u_char *) &eh, sizeof(eh), 0);
    ret = nxt_file_info(&file, &fi);

    nxt_file_close(task, &file);

    if (nxt_slow_path(n < 0 || ret != NXT_OK)) {
        return NXT_ERROR;
    }

    if (n != sizeof(eh) || memcmp(eh.e_ident, ELFMAG, SELFMAG) != 0) {
        return NXT_OK;
    }

    end = (uint64_t) eh.e_shoff + (uint64_t) eh.e_shnum * eh.e_shentsize;

    if (nxt_slow_path(end > (uint64_t) nxt_file_size(&fi))) {
        nxt_alert(task, "failed to load TLS module \"%s\": the file is cut "
                  "short: it has %O bytes and needs %uL", name,
                  nxt_file_size(&fi), end);
        return NXT_ERROR;
    }

    return NXT_OK;
}

#endif


/*
 * A table of another version can be shorter than this one, so nothing after
 * "version" is read until the versions are equal.
 */
static nxt_int_t
nxt_tls_module_check(nxt_task_t *task, const char *file,
    const nxt_tls_lib_t *lib)
{
    nxt_uint_t  i, n;

    if (nxt_slow_path(lib->version != NXT_TLS_LIB_VERSION)) {
        nxt_alert(task, "failed to load TLS module \"%s\": its table version "
                  "is %uD, unitd needs %d", file, lib->version,
                  NXT_TLS_LIB_VERSION);
        return NXT_ERROR;
    }

    if (nxt_slow_path(lib->compat_length != sizeof(nxt_tls_module_compat))) {
        nxt_alert(task, "failed to load TLS module \"%s\": it was built for "
                  "another unitd: %uD bytes of compatibility data, unitd "
                  "has %uz", file, lib->compat_length,
                  sizeof(nxt_tls_module_compat));
        return NXT_ERROR;
    }

    n = nxt_nitems(nxt_tls_module_compat);

    for (i = 0; i < n; i++) {
        if (nxt_slow_path(lib->compat[i] != nxt_tls_module_compat[i])) {
            /* The first item is the release. */
            nxt_alert(task, "failed to load TLS module \"%s\": it was built "
                      "for another unitd: release %uD, unitd is %uD; "
                      "compatibility item %ui is %uD, unitd has %uD",
                      file, lib->compat[0], nxt_tls_module_compat[0], i,
                      lib->compat[i], nxt_tls_module_compat[i]);
            return NXT_ERROR;
        }
    }

    return NXT_OK;
}
