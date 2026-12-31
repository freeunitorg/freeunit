
/*
 * Copyright (C) FreeUnit Community
 */

#include <nxt_main.h>
#include <nxt_core_module.h>

#include <dlfcn.h>
#include <glob.h>

#if (NXT_LINUX)
#include <link.h>
#endif


static const void *nxt_core_module_open(nxt_task_t *task, const char *file,
    const nxt_core_module_type_t *type);
#if (NXT_LINUX)
static nxt_int_t nxt_core_module_complete(nxt_task_t *task, const char *name,
    const nxt_core_module_type_t *type);
#endif
static nxt_int_t nxt_core_module_check(nxt_task_t *task, const char *file,
    const nxt_core_module_type_t *type, const nxt_core_module_head_t *head);


const void *
nxt_core_module_load(nxt_task_t *task, const nxt_core_module_type_t *type,
    const char *name)
{
    int                  ret;
    glob_t               glb;
    nxt_str_t            dir;
    const void           *table;
    nxt_runtime_t        *rt;
    nxt_file_name_str_t  pattern;

    rt = task->thread->runtime;

    /* rt->modules is the pattern that finds the language modules. */
    dir.start = (u_char *) rt->modules;
    dir.length = nxt_strlen(rt->modules) - nxt_length("*.unit.so");

    if (nxt_slow_path(nxt_file_name_create(rt->mem_pool, &pattern,
                                           "%V%s%s%s%Z", &dir,
                                           (name != NULL) ? name
                                                          : type->prefix,
                                           (name != NULL) ? "" : "*",
                                           type->suffix)
                      != NXT_OK))
    {
        return NULL;
    }

    if (name != NULL) {
        return nxt_core_module_open(task, (char *) pattern.start, type);
    }

    ret = glob((char *) pattern.start, 0, NULL, &glb);

    if (ret != 0) {
        nxt_alert(task, "no %s: %s \"%FN\"", type->kind,
                  (ret == GLOB_NOMATCH) ? "no accessible file matches"
                                        : "cannot search for",
                  pattern.start);
        return NULL;
    }

    table = NULL;

    if (glb.gl_pathc > 1) {
        nxt_alert(task, "no %s is loaded: more than one file matches "
                  "\"%FN\": \"%s\" and \"%s\"%s", type->kind, pattern.start,
                  glb.gl_pathv[0], glb.gl_pathv[1], type->hint);

    } else {
        table = nxt_core_module_open(task, glb.gl_pathv[0], type);
    }

    globfree(&glb);

    return table;
}


static const void *
nxt_core_module_open(nxt_task_t *task, const char *file,
    const nxt_core_module_type_t *type)
{
    void                          *dl;
    const nxt_core_module_head_t  *head;

#if (NXT_LINUX)
    if (nxt_slow_path(nxt_core_module_complete(task, file, type) != NXT_OK)) {
        return NULL;
    }
#endif

    dl = dlopen(file, RTLD_LOCAL | RTLD_NOW);

    if (nxt_slow_path(dl == NULL)) {
        nxt_alert(task, "failed to load %s \"%s\": %s",
                  type->kind, file, dlerror());
        return NULL;
    }

    head = dlsym(dl, type->symbol);

    if (nxt_slow_path(head == NULL)) {
        nxt_alert(task, "failed to load %s \"%s\": no \"%s\" symbol",
                  type->kind, file, type->symbol);
        goto fail;
    }

    if (nxt_slow_path(nxt_core_module_check(task, file, type, head)
                      != NXT_OK))
    {
        goto fail;
    }

    /* The module stays loaded as long as the process runs. */

    nxt_log(task, NXT_LOG_INFO, "%s \"%s\" loaded", type->kind, file);

    return head;

fail:

    (void) dlclose(dl);

    return NULL;
}


#if (NXT_LINUX)

/*
 * dlopen() maps the file and does not compare its size with the segments, so
 * a file that was cut short raises SIGBUS there, and main would start the
 * process again and again.  The file must hold every segment that is mapped,
 * and the section headers, which a linker puts at the end: they show a cut
 * that is behind the segments.  Anything else that is wrong with the file is
 * left to dlopen().
 */
static nxt_int_t
nxt_core_module_complete(nxt_task_t *task, const char *name,
    const nxt_core_module_type_t *type)
{
    ssize_t          n;
    uint64_t         end;
    nxt_uint_t       i;
    nxt_int_t        ret;
    nxt_file_t       file;
    ElfW(Ehdr)       eh;
    ElfW(Phdr)       ph;
    nxt_file_info_t  fi;

    nxt_memzero(&file, sizeof(nxt_file_t));

    file.name = (nxt_file_name_t *) name;

    ret = nxt_file_open(task, &file, NXT_FILE_RDONLY, NXT_FILE_OPEN, 0);
    if (nxt_slow_path(ret != NXT_OK)) {
        nxt_alert(task, "failed to load %s \"%s\": open() failed %E",
                  type->kind, name, file.error);
        return NXT_ERROR;
    }

    n = nxt_file_read(&file, (u_char *) &eh, sizeof(eh), 0);
    ret = nxt_file_info(&file, &fi);

    if (nxt_slow_path(n < 0 || ret != NXT_OK)) {
        nxt_file_close(task, &file);
        return NXT_ERROR;
    }

    if (n != sizeof(eh) || memcmp(eh.e_ident, ELFMAG, SELFMAG) != 0
        || eh.e_phentsize != sizeof(ph))
    {
        nxt_file_close(task, &file);
        return NXT_OK;
    }

    end = (uint64_t) eh.e_shoff + (uint64_t) eh.e_shnum * eh.e_shentsize;

    for (i = 0; i < eh.e_phnum; i++) {
        n = nxt_file_read(&file, (u_char *) &ph, sizeof(ph),
                          eh.e_phoff + i * sizeof(ph));
        if (n != sizeof(ph)) {
            break;
        }

        if (ph.p_type == PT_LOAD) {
            end = nxt_max(end, (uint64_t) ph.p_offset + ph.p_filesz);
        }
    }

    nxt_file_close(task, &file);

    if (nxt_slow_path(end > (uint64_t) nxt_file_size(&fi))) {
        nxt_alert(task, "failed to load %s \"%s\": the file is cut "
                  "short: it has %O bytes and needs %uL", type->kind, name,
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
nxt_core_module_check(nxt_task_t *task, const char *file,
    const nxt_core_module_type_t *type, const nxt_core_module_head_t *head)
{
    nxt_uint_t  i, n;

    if (nxt_slow_path(head->version != type->version)) {
        nxt_alert(task, "failed to load %s \"%s\": its table version "
                  "is %uD, unitd needs %uD", type->kind, file, head->version,
                  type->version);
        return NXT_ERROR;
    }

    if (nxt_slow_path(head->compat_length != type->compat_length)) {
        nxt_alert(task, "failed to load %s \"%s\": it was built for "
                  "another unitd: %uD bytes of compatibility data, unitd "
                  "has %uD", type->kind, file, head->compat_length,
                  type->compat_length);
        return NXT_ERROR;
    }

    n = type->compat_length / sizeof(uint32_t);

    for (i = 0; i < n; i++) {
        if (nxt_slow_path(head->compat[i] != type->compat[i])) {
            nxt_alert(task, "failed to load %s \"%s\": it was built "
                      "for another unitd: release %uD, unitd is %uD; "
                      "compatibility item %ui is %uD, unitd has %uD",
                      type->kind, file, head->compat[0], type->compat[0], i,
                      head->compat[i], type->compat[i]);
            return NXT_ERROR;
        }
    }

    return NXT_OK;
}
