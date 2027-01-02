/*
 * Copyright (C) NGINX, Inc.
 */

#ifndef _NXT_ISOLATION_H_INCLUDED_
#define _NXT_ISOLATION_H_INCLUDED_


nxt_int_t nxt_isolation_main_prefork(nxt_task_t *task, nxt_process_t *process,
    nxt_mp_t *mp);

#if (NXT_HAVE_ISOLATION_ROOTFS)
nxt_int_t nxt_isolation_prepare_rootfs(nxt_task_t *task,
    nxt_process_t *process);
nxt_int_t nxt_isolation_change_root(nxt_task_t *task, nxt_process_t *process);

/*
 * Return TRUE if the absolute, NUL-free path normalizes to "/" once "." and
 * ".." components are collapsed (".." is clamped at root, matching what the
 * kernel does at chroot/pivot_root time).  Such a path silently defeats rootfs
 * isolation -- chroot("/") is a no-op -- so callers reject it.  Caller ensures
 * the path begins with '/' and contains no embedded NUL.
 */
nxt_inline nxt_bool_t
nxt_rootfs_resolves_to_root(const u_char *path, size_t length)
{
    size_t  i, comp_len, depth;

    depth = 0;

    for (i = 1; i < length; ) {

        comp_len = 0;
        while (i < length && path[i] != '/') {
            comp_len++;
            i++;
        }

        if (comp_len == 2 && path[i - 2] == '.' && path[i - 1] == '.') {
            if (depth > 0) {
                depth--;
            }

        } else if (comp_len != 0
                   && !(comp_len == 1 && path[i - 1] == '.'))
        {
            depth++;
        }

        if (i < length) {
            i++;
        }
    }

    return depth == 0;
}

#if (NXT_TESTS)
/* The mount destination walk, for the mount destination test. */
nxt_int_t nxt_isolation_test_mount_dst_open(nxt_task_t *task, int rootfs_fd,
    const char *rel, nxt_bool_t create, nxt_bool_t fallback,
    nxt_bool_t *openat2_used, int *fdp);
/* The unmount in the main process, for the same test. */
void nxt_isolation_test_unmount_all(nxt_task_t *task, nxt_process_t *process);
#endif
#endif

#endif /* _NXT_ISOLATION_H_INCLUDED_ */
