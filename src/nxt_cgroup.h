/*
 * Copyright (C) Andrew Clayton
 * Copyright (C) F5, Inc.
 */

#ifndef _NXT_CGROUP_H_INCLUDED_
#define _NXT_CGROUP_H_INCLUDED_


nxt_int_t nxt_cgroup_make_procs_path(char *cgprocs, size_t len);
nxt_int_t nxt_cgroup_proc_add(nxt_task_t *task, nxt_process_t *process,
    nxt_pid_t pid);
void nxt_cgroup_cleanup(nxt_task_t *task, const nxt_process_t *process);

NXT_EXPORT nxt_uint_t nxt_cgroup_cpu_max_parse(const u_char *p, size_t len);
NXT_EXPORT void nxt_cgroup_mountinfo_unescape(char *s);
NXT_EXPORT const char *nxt_cgroup_relative_path(const char *cgroup,
    const char *root);
NXT_EXPORT nxt_int_t nxt_cgroup_mountinfo_parse(char *line, char **root,
    char **mnt);
NXT_EXPORT nxt_uint_t nxt_cgroup_cpu_limit_walk(char *dir, size_t base,
    nxt_uint_t (*reader)(const char *dir, void *data), void *data);
#if (NXT_LINUX)
NXT_EXPORT nxt_int_t nxt_cgroup_mountinfo_find(FILE *fp, const char *cgroup,
    char *dir, size_t size, size_t *base);
#endif


#endif /* _NXT_CGROUP_H_INCLUDED_ */
