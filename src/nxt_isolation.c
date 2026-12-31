/*
 * Copyright (C) NGINX, Inc.
 */

#include <nxt_main.h>
#include <nxt_application.h>
#include <nxt_process.h>
#include <nxt_isolation.h>
#include <nxt_cgroup.h>

#if (NXT_HAVE_MNTENT_H)
#include <mntent.h>
#endif

#if (NXT_HAVE_ISOLATION_ROOTFS)
#include <sys/file.h>

/* The time in ns to wait for the lock on the rootfs, and between two tries. */
#define NXT_ISOLATION_LOCK_TIMEOUT  50000000
#define NXT_ISOLATION_LOCK_DELAY    500000
#endif


static nxt_int_t nxt_isolation_set(nxt_task_t *task,
    nxt_conf_value_t *isolation, nxt_process_t *process);

#if (NXT_HAVE_CGROUP)
static nxt_int_t nxt_isolation_set_cgroup(nxt_task_t *task,
    nxt_conf_value_t *isolation, nxt_process_t *process);
#endif

#if (NXT_HAVE_LINUX_NS)
static nxt_int_t nxt_isolation_set_namespaces(nxt_task_t *task,
    nxt_conf_value_t *isolation, nxt_process_t *process);
static nxt_int_t nxt_isolation_clone_flags(nxt_task_t *task,
    nxt_conf_value_t *namespaces, nxt_clone_t *clone);
#endif

#if (NXT_HAVE_CLONE_NEWUSER)
static nxt_int_t nxt_isolation_set_creds(nxt_task_t *task,
    nxt_conf_value_t *isolation, nxt_process_t *process);
static nxt_int_t nxt_isolation_credential_map(nxt_task_t *task,
    nxt_mp_t *mem_pool, nxt_conf_value_t *map_array,
    nxt_clone_credential_map_t *map);
static nxt_int_t nxt_isolation_vldt_creds(nxt_task_t *task,
    nxt_process_t *process);
#endif

#if (NXT_HAVE_ISOLATION_ROOTFS)
static nxt_int_t nxt_isolation_set_rootfs(nxt_task_t *task,
    nxt_conf_value_t *isolation, nxt_process_t *process);
static nxt_int_t nxt_isolation_set_automount(nxt_task_t *task,
    nxt_conf_value_t *isolation, nxt_process_t *process);
static nxt_int_t nxt_isolation_set_mounts(nxt_task_t *task,
    nxt_process_t *process, nxt_str_t *app_type);
static nxt_int_t nxt_isolation_set_lang_mounts(nxt_task_t *task,
    nxt_process_t *process, nxt_array_t *syspaths);
static int nxt_cdecl nxt_isolation_mount_compare(const void *v1,
    const void *v2);
#if (NXT_HAVE_CLONE_NEWNS)
static nxt_bool_t nxt_isolation_has_mounts(nxt_process_t *process);
static nxt_err_t nxt_isolation_test_mount_ns(nxt_task_t *task);
#endif
static void nxt_isolation_unmount_all(nxt_task_t *task, nxt_process_t *process);
static int nxt_isolation_lock_rootfs(nxt_task_t *task, nxt_process_t *process,
    int rootfs_fd);
static void nxt_isolation_unmount_dst(nxt_task_t *task, int rootfs_fd,
    const u_char *dst, const u_char *rel);
static nxt_int_t nxt_isolation_mount_dst_open(nxt_task_t *task, int rootfs_fd,
    const u_char *dst, const u_char *rel, nxt_bool_t create, int *fdp);

#if (NXT_HAVE_LINUX_PIVOT_ROOT) && (NXT_HAVE_CLONE_NEWNS)
static nxt_int_t nxt_isolation_pivot_root(nxt_task_t *task, const char *rootfs);
static nxt_int_t nxt_isolation_make_private_mount(nxt_task_t *task,
    const char *rootfs);
nxt_inline int nxt_pivot_root(const char *new_root, const char *old_root);
#endif

static nxt_int_t nxt_isolation_chroot(nxt_task_t *task, const char *path);
#endif

#if (NXT_HAVE_PR_SET_NO_NEW_PRIVS)
static nxt_int_t nxt_isolation_set_new_privs(nxt_task_t *task,
    nxt_conf_value_t *isolation, nxt_process_t *process);
#endif

static nxt_bool_t nxt_isolation_is_own_user(nxt_process_t *process,
    nxt_str_t *user);
static nxt_bool_t nxt_isolation_is_own_group(nxt_process_t *process,
    nxt_str_t *group);


nxt_int_t
nxt_isolation_main_prefork(nxt_task_t *task, nxt_process_t *process,
    nxt_mp_t *mp)
{
    nxt_int_t              cap_setid;
    nxt_int_t              ret;
    nxt_runtime_t          *rt;
    nxt_common_app_conf_t  *app_conf;

    rt = task->thread->runtime;
    app_conf = process->data.app;
    cap_setid = rt->capabilities.setid;

#if (NXT_HAVE_PR_SET_NO_NEW_PRIVS)
    process->isolation.new_privs = 1;
#endif

    if (app_conf->isolation != NULL) {
        ret = nxt_isolation_set(task, app_conf->isolation, process);
        if (nxt_slow_path(ret != NXT_OK)) {
            return ret;
        }
    }

#if (NXT_HAVE_CLONE_NEWUSER)
    if (nxt_is_clone_flag_set(process->isolation.clone.flags, NEWUSER)) {
        cap_setid = 1;
    }
#endif

    if (cap_setid) {
        ret = nxt_process_creds_set(task, process, &app_conf->user,
                                    &app_conf->group);

        if (nxt_slow_path(ret != NXT_OK)) {
            return ret;
        }

    } else {
        /*
         * Without CAP_SETUID and CAP_SETGID the application runs as the
         * user of unitd.  That is the user unitd runs as, which is not
         * the default "user" (the --user option or the build default)
         * when unitd is started as another user, for example as the
         * runAsUser of a Kubernetes pod.  Naming either one is accepted.
         */

        if (!nxt_str_eq(&app_conf->user, (u_char *) rt->user_cred.user,
                        nxt_strlen(rt->user_cred.user))
            && !nxt_isolation_is_own_user(process, &app_conf->user))
        {
            nxt_alert(task, "cannot set user \"%V\" for app \"%V\": "
                      "missing capabilities", &app_conf->user, &app_conf->name);

            return NXT_ERROR;
        }

        if (app_conf->group.length > 0
            && !nxt_str_eq(&app_conf->group, (u_char *) rt->group,
                           nxt_strlen(rt->group))
            && !nxt_isolation_is_own_group(process, &app_conf->group))
        {
            nxt_alert(task, "cannot set group \"%V\" for app \"%V\": "
                            "missing capabilities", &app_conf->group,
                            &app_conf->name);

            return NXT_ERROR;
        }
    }

#if (NXT_HAVE_ISOLATION_ROOTFS)
    if (process->isolation.rootfs != NULL) {
        nxt_uid_t  uid;
        nxt_int_t  has_mnt;

        ret = nxt_isolation_set_mounts(task, process, &app_conf->type);
        if (nxt_slow_path(ret != NXT_OK)) {
            return ret;
        }

#if (NXT_HAVE_CLONE_NEWNS)
        has_mnt = nxt_is_clone_flag_set(process->isolation.clone.flags, NEWNS)
                  && !process->isolation.automount_ns;
#else
        has_mnt = 0;
#endif

        /* Without CAP_SETUID the application keeps the user of unitd. */
        uid = (process->user_cred != NULL) ? process->user_cred->uid
                                           : nxt_euid;

        if (uid == 0 && !has_mnt) {
            nxt_log(task, NXT_LOG_WARN,
                    "setting user \"root\" with \"rootfs\" is unsafe without "
                    "\"mount\" namespace isolation");
        }
    }
#endif

#if (NXT_HAVE_CLONE_NEWUSER)
    ret = nxt_isolation_vldt_creds(task, process);
    if (nxt_slow_path(ret != NXT_OK)) {
        return ret;
    }
#endif

    return NXT_OK;
}


/*
 * Two names can have the same uid or gid, so the name is looked up and the
 * number is compared.
 */

static nxt_bool_t
nxt_isolation_is_own_user(nxt_process_t *process, nxt_str_t *user)
{
    char           *name;
    struct passwd  *pwd;

    name = nxt_str_cstrz(process->mem_pool, user);
    if (nxt_slow_path(name == NULL)) {
        return 0;
    }

    pwd = getpwnam(name);

    return (pwd != NULL && pwd->pw_uid == nxt_euid);
}


static nxt_bool_t
nxt_isolation_is_own_group(nxt_process_t *process, nxt_str_t *group)
{
    char          *name;
    struct group  *grp;

    name = nxt_str_cstrz(process->mem_pool, group);
    if (nxt_slow_path(name == NULL)) {
        return 0;
    }

    grp = getgrnam(name);

    return (grp != NULL && grp->gr_gid == nxt_egid);
}


static nxt_int_t
nxt_isolation_set(nxt_task_t *task, nxt_conf_value_t *isolation,
    nxt_process_t *process)
{
#if (NXT_HAVE_CGROUP)
    if (nxt_slow_path(nxt_isolation_set_cgroup(task, isolation, process)
                      != NXT_OK))
    {
        return NXT_ERROR;
    }
#endif

#if (NXT_HAVE_LINUX_NS)
    if (nxt_slow_path(nxt_isolation_set_namespaces(task, isolation, process)
                      != NXT_OK))
    {
        return NXT_ERROR;
    }
#endif

#if (NXT_HAVE_CLONE_NEWUSER)
    if (nxt_slow_path(nxt_isolation_set_creds(task, isolation, process)
                      != NXT_OK))
    {
        return NXT_ERROR;
    }
#endif

#if (NXT_HAVE_ISOLATION_ROOTFS)
    if (nxt_slow_path(nxt_isolation_set_rootfs(task, isolation, process)
                      != NXT_OK))
    {
        return NXT_ERROR;
    }

    if (nxt_slow_path(nxt_isolation_set_automount(task, isolation, process)
                      != NXT_OK))
    {
        return NXT_ERROR;
    }
#endif

#if (NXT_HAVE_PR_SET_NO_NEW_PRIVS)
    if (nxt_slow_path(nxt_isolation_set_new_privs(task, isolation, process)
                      != NXT_OK))
    {
        return NXT_ERROR;
    }
#endif

    return NXT_OK;
}


#if (NXT_HAVE_CGROUP)

static nxt_int_t
nxt_isolation_set_cgroup(nxt_task_t *task, nxt_conf_value_t *isolation,
    nxt_process_t *process)
{
    nxt_str_t         str;
    nxt_conf_value_t  *obj;

    static const nxt_str_t  cgname = nxt_string("cgroup");
    static const nxt_str_t  path = nxt_string("path");

    obj = nxt_conf_get_object_member(isolation, &cgname, NULL);
    if (obj == NULL) {
        return NXT_OK;
    }

    obj = nxt_conf_get_object_member(obj, &path, NULL);
    if (obj == NULL) {
        return NXT_ERROR;
    }

    nxt_conf_get_string(obj, &str);
    process->isolation.cgroup.path = nxt_mp_alloc(process->mem_pool,
                                                  str.length + 1);
    nxt_memcpy(process->isolation.cgroup.path, str.start, str.length);
    process->isolation.cgroup.path[str.length] = '\0';

    process->isolation.cgroup_cleanup = nxt_cgroup_cleanup;

    return NXT_OK;
}

#endif


#if (NXT_HAVE_LINUX_NS)

static nxt_int_t
nxt_isolation_set_namespaces(nxt_task_t *task, nxt_conf_value_t *isolation,
    nxt_process_t *process)
{
    nxt_int_t         ret;
    nxt_conf_value_t  *obj;

    static const nxt_str_t  nsname = nxt_string("namespaces");

    obj = nxt_conf_get_object_member(isolation, &nsname, NULL);
    if (obj != NULL) {
        ret = nxt_isolation_clone_flags(task, obj, &process->isolation.clone);
        if (nxt_slow_path(ret != NXT_OK)) {
            return NXT_ERROR;
        }
    }

    return NXT_OK;
}

#endif


#if (NXT_HAVE_CLONE_NEWUSER)

static nxt_int_t
nxt_isolation_set_creds(nxt_task_t *task, nxt_conf_value_t *isolation,
    nxt_process_t *process)
{
    nxt_int_t         ret;
    nxt_clone_t       *clone;
    nxt_conf_value_t  *array;

    static const nxt_str_t uidname = nxt_string("uidmap");
    static const nxt_str_t gidname = nxt_string("gidmap");

    clone = &process->isolation.clone;

    array = nxt_conf_get_object_member(isolation, &uidname, NULL);
    if (array != NULL) {
        ret = nxt_isolation_credential_map(task, process->mem_pool, array,
                                           &clone->uidmap);

        if (nxt_slow_path(ret != NXT_OK)) {
            return NXT_ERROR;
        }
    }

    array = nxt_conf_get_object_member(isolation, &gidname, NULL);
    if (array != NULL) {
        ret = nxt_isolation_credential_map(task, process->mem_pool, array,
                                           &clone->gidmap);

        if (nxt_slow_path(ret != NXT_OK)) {
            return NXT_ERROR;
        }
    }

    return NXT_OK;
}


static nxt_int_t
nxt_isolation_credential_map(nxt_task_t *task, nxt_mp_t *mp,
    nxt_conf_value_t *map_array, nxt_clone_credential_map_t *map)
{
    nxt_int_t         ret;
    nxt_uint_t        i;
    nxt_conf_value_t  *obj;

    static const nxt_conf_map_t  nxt_clone_map_entry_conf[] = {
        {
            nxt_string("container"),
            NXT_CONF_MAP_INT64,
            offsetof(nxt_clone_map_entry_t, container),
        },

        {
            nxt_string("host"),
            NXT_CONF_MAP_INT64,
            offsetof(nxt_clone_map_entry_t, host),
        },

        {
            nxt_string("size"),
            NXT_CONF_MAP_INT64,
            offsetof(nxt_clone_map_entry_t, size),
        },
    };

    map->size = nxt_conf_array_elements_count(map_array);

    if (map->size == 0) {
        return NXT_OK;
    }

    map->map = nxt_mp_alloc(mp, map->size * sizeof(nxt_clone_map_entry_t));
    if (nxt_slow_path(map->map == NULL)) {
        return NXT_ERROR;
    }

    for (i = 0; i < map->size; i++) {
        obj = nxt_conf_get_array_element(map_array, i);

        ret = nxt_conf_map_object(mp, obj, nxt_clone_map_entry_conf,
                                  nxt_nitems(nxt_clone_map_entry_conf),
                                  map->map + i);
        if (nxt_slow_path(ret != NXT_OK)) {
            nxt_alert(task, "clone map entry map error");
            return NXT_ERROR;
        }
    }

    return NXT_OK;
}


static nxt_int_t
nxt_isolation_vldt_creds(nxt_task_t *task, nxt_process_t *process)
{
    nxt_int_t         ret;
    nxt_clone_t       *clone;
    nxt_credential_t  *creds;

    clone = &process->isolation.clone;
    creds = process->user_cred;

    if (clone->uidmap.size == 0 && clone->gidmap.size == 0) {
        return NXT_OK;
    }

    if (!nxt_is_clone_flag_set(clone->flags, NEWUSER)) {
        if (nxt_slow_path(clone->uidmap.size > 0)) {
            nxt_log(task, NXT_LOG_ERR, "\"uidmap\" is set but "
                    "\"isolation.namespaces.credential\" is false or unset");

            return NXT_ERROR;
        }

        if (nxt_slow_path(clone->gidmap.size > 0)) {
            nxt_log(task, NXT_LOG_ERR, "\"gidmap\" is set but "
                    "\"isolation.namespaces.credential\" is false or unset");

            return NXT_ERROR;
        }

        return NXT_OK;
    }

    ret = nxt_clone_vldt_credential_uidmap(task, &clone->uidmap, creds);
    if (nxt_slow_path(ret != NXT_OK)) {
        return NXT_ERROR;
    }

    return nxt_clone_vldt_credential_gidmap(task, &clone->gidmap, creds);
}

#endif


#if (NXT_HAVE_LINUX_NS)

static nxt_int_t
nxt_isolation_clone_flags(nxt_task_t *task, nxt_conf_value_t *namespaces,
    nxt_clone_t *clone)
{
    uint32_t          index;
    nxt_str_t         name;
    nxt_int_t         flag;
    nxt_conf_value_t  *value;

    index = 0;

    for ( ;; ) {
        value = nxt_conf_next_object_member(namespaces, &name, &index);

        if (value == NULL) {
            break;
        }

        flag = 0;

#if (NXT_HAVE_CLONE_NEWUSER)
        if (nxt_str_eq(&name, "credential", 10)) {
            flag = CLONE_NEWUSER;
        }
#endif

#if (NXT_HAVE_CLONE_NEWPID)
        if (nxt_str_eq(&name, "pid", 3)) {
            flag = CLONE_NEWPID;
        }
#endif

#if (NXT_HAVE_CLONE_NEWNET)
        if (nxt_str_eq(&name, "network", 7)) {
            flag = CLONE_NEWNET;
        }
#endif

#if (NXT_HAVE_CLONE_NEWUTS)
        if (nxt_str_eq(&name, "uname", 5)) {
            flag = CLONE_NEWUTS;
        }
#endif

#if (NXT_HAVE_CLONE_NEWNS)
        if (nxt_str_eq(&name, "mount", 5)) {
            flag = CLONE_NEWNS;
        }
#endif

#if (NXT_HAVE_CLONE_NEWCGROUP)
        if (nxt_str_eq(&name, "cgroup", 6)) {
            flag = CLONE_NEWCGROUP;
        }
#endif

        if (!flag) {
            nxt_alert(task, "unknown namespace flag: \"%V\"", &name);
            return NXT_ERROR;
        }

        if (nxt_conf_get_boolean(value)) {
            clone->flags |= flag;
        }
    }

    return NXT_OK;
}

#endif


#if (NXT_HAVE_ISOLATION_ROOTFS)

/*
 * Return TRUE if the absolute, NUL-free path normalizes to "/" once "." and
 * ".." components are collapsed (".." clamped at root, like the kernel at
 * chroot/pivot_root).  Mirrors nxt_conf_validation.c; duplicated rather than
 * shared so the validator stays the only cross-TU entry point for rootfs
 * syntax.  Defense in depth: config validation already rejects these.
 */
static nxt_bool_t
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


static nxt_int_t
nxt_isolation_set_rootfs(nxt_task_t *task, nxt_conf_value_t *isolation,
    nxt_process_t *process)
{
    nxt_str_t         str;
    nxt_conf_value_t  *obj;

    static const nxt_str_t  rootfs_name = nxt_string("rootfs");

    obj = nxt_conf_get_object_member(isolation, &rootfs_name, NULL);
    if (obj != NULL) {
        nxt_conf_get_string(obj, &str);

        while (str.length > 1 && str.start[str.length - 1] == '/') {
            str.length--;
        }

        if (nxt_slow_path(str.length <= 1 || str.start[0] != '/')) {
            nxt_log(task, NXT_LOG_ERR, "rootfs requires an absolute path other "
                    "than \"/\" but given \"%V\"", &str);

            return NXT_ERROR;
        }

        if (nxt_slow_path(memchr(str.start, '\0', str.length) != NULL)) {
            nxt_log(task, NXT_LOG_ERR, "rootfs contains an embedded NUL but "
                    "given \"%V\"", &str);

            return NXT_ERROR;
        }

        if (nxt_slow_path(nxt_rootfs_resolves_to_root(str.start, str.length))) {
            nxt_log(task, NXT_LOG_ERR, "rootfs resolves to \"/\" but given "
                    "\"%V\"", &str);

            return NXT_ERROR;
        }

        process->isolation.rootfs = nxt_mp_alloc(process->mem_pool,
                                                 str.length + 1);

        if (nxt_slow_path(process->isolation.rootfs == NULL)) {
            return NXT_ERROR;
        }

        nxt_memcpy(process->isolation.rootfs, str.start, str.length);

        process->isolation.rootfs[str.length] = '\0';
    }

    return NXT_OK;
}


static nxt_int_t
nxt_isolation_set_automount(nxt_task_t *task, nxt_conf_value_t *isolation,
    nxt_process_t *process)
{
    nxt_conf_value_t         *conf, *value;
    nxt_process_automount_t  *automount;

    static const nxt_str_t  automount_name = nxt_string("automount");
    static const nxt_str_t  langdeps_name = nxt_string("language_deps");
    static const nxt_str_t  tmp_name = nxt_string("tmpfs");
    static const nxt_str_t  proc_name = nxt_string("procfs");

    automount = &process->isolation.automount;

    automount->language_deps = 1;
    automount->tmpfs = 1;
    automount->procfs = 1;

    conf = nxt_conf_get_object_member(isolation, &automount_name, NULL);
    if (conf != NULL) {
        value = nxt_conf_get_object_member(conf, &langdeps_name, NULL);
        if (value != NULL) {
            automount->language_deps = nxt_conf_get_boolean(value);
        }

        value = nxt_conf_get_object_member(conf, &tmp_name, NULL);
        if (value != NULL) {
            automount->tmpfs = nxt_conf_get_boolean(value);
        }

        value = nxt_conf_get_object_member(conf, &proc_name, NULL);
        if (value != NULL) {
            automount->procfs = nxt_conf_get_boolean(value);
        }
    }

    return NXT_OK;
}


static nxt_int_t
nxt_isolation_set_mounts(nxt_task_t *task, nxt_process_t *process,
    nxt_str_t *app_type)
{
    nxt_int_t              ret, cap_chroot;
    nxt_runtime_t          *rt;
    nxt_app_lang_module_t  *lang;
#if (NXT_HAVE_CLONE_NEWNS)
    nxt_err_t              err;
#endif

    rt = task->thread->runtime;
    cap_chroot = rt->capabilities.chroot;
    lang = nxt_app_lang_module(rt, app_type);

    nxt_assert(lang != NULL);

#if (NXT_HAVE_CLONE_NEWUSER)
    if (nxt_is_clone_flag_set(process->isolation.clone.flags, NEWUSER)) {
        cap_chroot = 1;
    }
#endif

    if (!cap_chroot) {
        nxt_log(task, NXT_LOG_ERR, "The \"rootfs\" field requires privileges");
        return NXT_ERROR;
    }

    ret = nxt_isolation_set_lang_mounts(task, process, lang->mounts);
    if (nxt_slow_path(ret != NXT_OK)) {
        return NXT_ERROR;
    }

    process->isolation.cleanup = nxt_isolation_unmount_all;

#if (NXT_HAVE_CLONE_NEWNS)
    /*
     * The mounts of a rootfs are always made in a mount namespace of the
     * prototype, also when the configuration asks for none.  The kernel
     * removes them when the last process of the application exits.  So the
     * main process, which is root, never unmounts in a directory that the
     * application user can write, and a new prototype never mounts over the
     * mounts of an old one.
     *
     * Without "mount" in "namespaces" the root is still changed by chroot().
     *
     * The host can refuse the namespace and allow the mounts, for example
     * with user.max_mnt_namespaces=0 or "RestrictNamespaces=" of systemd.
     * Up to 1.37.3 the application started there, so the mounts are then
     * made in the namespace of the main process, as before, with a warning.
     * This is deprecated: 1.38 is to refuse the start.
     *
     * The main process follows no symlink when it unmounts them: the
     * application user can point one at a mount of the host.  So a mount
     * behind a symlink of the rootfs, such as "tmp -> var/tmp", stays then.
     */
    if (!nxt_is_clone_flag_set(process->isolation.clone.flags, NEWNS)
        && nxt_isolation_has_mounts(process))
    {
        err = nxt_isolation_test_mount_ns(task);

        if (nxt_fast_path(err == 0)) {
            process->isolation.clone.flags |= CLONE_NEWNS;
            process->isolation.automount_ns = 1;

        } else {
            nxt_log(task, NXT_LOG_WARN, "the host refuses a mount namespace "
                    "for %s %E.  Its mounts, such as /tmp, are made on the "
                    "host, and applications with the same \"rootfs\" share "
                    "them.  This is deprecated: Unit 1.38 will not start the "
                    "application.  Allow unshare(CLONE_NEWNS), or turn off "
                    "\"procfs\", \"tmpfs\" and \"language_deps\" in "
                    "\"automount\"", process->name, err);
        }
    }
#endif

    return NXT_OK;
}


#if (NXT_HAVE_CLONE_NEWNS)

/*
 * Whether nxt_isolation_prepare_rootfs() has a destination to mount.  Like
 * that function, it skips a host path that does not exist: an application
 * without mounts must start without the right to call unshare().
 */

static nxt_bool_t
nxt_isolation_has_mounts(nxt_process_t *process)
{
    size_t          i, n;
    struct stat     st;
    nxt_fs_mount_t  *mnt;

    n = process->isolation.mounts->nelts;
    mnt = process->isolation.mounts->elts;

    for (i = 0; i < n; i++) {
        if (mnt[i].deps && !process->isolation.automount.language_deps) {
            continue;
        }

        if (mnt[i].type == NXT_FS_BIND
            && stat((const char *) mnt[i].src, &st) != 0)
        {
            continue;
        }

        return 1;
    }

    return 0;
}


/*
 * Try the two calls that a mount namespace for the mounts needs, in a child
 * process, so that the main process stays where it is.  Returns 0 or the
 * error.  A seccomp filter can also kill the child.
 */

static nxt_err_t
nxt_isolation_test_mount_ns(nxt_task_t *task)
{
    int        status;
    nxt_pid_t  pid, ret;

    pid = fork();

    if (nxt_slow_path(pid == -1)) {
        nxt_alert(task, "fork() failed %E", nxt_errno);
        return 0;
    }

    if (pid == 0) {
        if (unshare(CLONE_NEWNS) != 0
            || mount("", "/", "", MS_REC | MS_SLAVE, "") != 0)
        {
            _exit(nxt_errno);
        }

        _exit(0);
    }

    do {
        ret = waitpid(pid, &status, 0);
    } while (ret == -1 && nxt_errno == EINTR);

    if (nxt_slow_path(ret != pid || !WIFEXITED(status))) {
        return EPERM;
    }

    return WEXITSTATUS(status);
}

#endif


static nxt_int_t
nxt_isolation_set_lang_mounts(nxt_task_t *task, nxt_process_t *process,
    nxt_array_t *lang_mounts)
{
    u_char          *p;
    size_t          i, n, rootfs_len, len;
    nxt_mp_t        *mp;
    nxt_array_t     *mounts;
    const u_char    *rootfs;
    nxt_fs_mount_t  *mnt, *lang_mnt;

    mp = process->mem_pool;

    /* copy to init mem pool */
    mounts = nxt_array_copy(mp, NULL, lang_mounts);
    if (mounts == NULL) {
        return NXT_ERROR;
    }

    n = mounts->nelts;
    mnt = mounts->elts;
    lang_mnt = lang_mounts->elts;

    rootfs = process->isolation.rootfs;
    rootfs_len = nxt_strlen(rootfs);

    for (i = 0; i < n; i++) {
        len = nxt_strlen(lang_mnt[i].dst);

        mnt[i].dst = nxt_mp_alloc(mp, rootfs_len + len + 1);
        if (nxt_slow_path(mnt[i].dst == NULL)) {
            return NXT_ERROR;
        }

        p = nxt_cpymem(mnt[i].dst, rootfs, rootfs_len);
        p = nxt_cpymem(p, lang_mnt[i].dst, len);
        *p = '\0';
    }

    if (process->isolation.automount.tmpfs) {
        mnt = nxt_array_add(mounts);
        if (nxt_slow_path(mnt == NULL)) {
            return NXT_ERROR;
        }

        mnt->src = (u_char *) "tmpfs";
        mnt->name = (u_char *) "tmpfs";
        mnt->type = NXT_FS_TMP;
        mnt->flags = (NXT_FS_FLAGS_NOSUID
                      | NXT_FS_FLAGS_NODEV
                      | NXT_FS_FLAGS_NOEXEC);
        mnt->data = (u_char *) "size=1m,mode=1777";
        mnt->builtin = 1;
        mnt->deps = 0;

        mnt->dst = nxt_mp_nget(mp, rootfs_len + nxt_length("/tmp") + 1);
        if (nxt_slow_path(mnt->dst == NULL)) {
            return NXT_ERROR;
        }

        p = nxt_cpymem(mnt->dst, rootfs, rootfs_len);
        p = nxt_cpymem(p, "/tmp", 4);
        *p = '\0';
    }

    if (process->isolation.automount.procfs) {
        mnt = nxt_array_add(mounts);
        if (nxt_slow_path(mnt == NULL)) {
            return NXT_ERROR;
        }

        mnt->name = (u_char *) "proc";
        mnt->type = NXT_FS_PROC;
        mnt->src = (u_char *) "none";
        mnt->dst = nxt_mp_nget(mp, rootfs_len + nxt_length("/proc") + 1);
        if (nxt_slow_path(mnt->dst == NULL)) {
            return NXT_ERROR;
        }

        p = nxt_cpymem(mnt->dst, rootfs, rootfs_len);
        p = nxt_cpymem(p, "/proc", 5);
        *p = '\0';

        mnt->data = (u_char *) "";
        mnt->flags = NXT_FS_FLAGS_NOEXEC | NXT_FS_FLAGS_NOSUID;
        mnt->builtin = 1;
        mnt->deps = 0;
    }

    qsort(mounts->elts, mounts->nelts, sizeof(nxt_fs_mount_t),
          nxt_isolation_mount_compare);

    process->isolation.mounts = mounts;

    return NXT_OK;
}


static int nxt_cdecl
nxt_isolation_mount_compare(const void *v1, const void *v2)
{
    const nxt_fs_mount_t  *mnt1, *mnt2;
    ssize_t               len1, len2;

    mnt1 = v1;
    mnt2 = v2;

    /*
     * Sort by fs type first (PROC > TMP > BIND in enum order) so that
     * procfs mounts before tmpfs before bind/lang-deps.  Empirically
     * this ordering avoids a flaky ENOENT on the procfs mount that
     * shows up on CI runners (freeunitorg/freeunit#60) when a sibling
     * tmpfs is mounted first inside the same rootfs.  The kernel-side
     * root cause is not fully diagnosed; until it is, this fixed order
     * keeps test_go_isolation_rootfs_automount_tmpfs deterministic.
     */
    if (mnt1->type != mnt2->type) {
        return (int) mnt2->type - (int) mnt1->type;
    }

    len1 = nxt_strlen(mnt1->dst);
    len2 = nxt_strlen(mnt2->dst);

    if (len1 < len2) {
        return -1;
    }

    if (len1 > len2) {
        return 1;
    }

    return memcmp(mnt1->dst, mnt2->dst, len1);
}


void
nxt_isolation_unmount_all(nxt_task_t *task, nxt_process_t *process)
{
    int                      rootfs_fd, lock_fd;
    size_t                   n, rootfs_len;
    nxt_array_t              *mounts;
    const u_char             *rootfs_path;
    nxt_fs_mount_t           *mnt;
    nxt_process_automount_t  *automount;

    nxt_debug(task, "unmount all (%s)", process->name);

#if (NXT_HAVE_CLONE_NEWNS)
    /*
     * The mounts were made in the mount namespace of the prototype, see
     * nxt_isolation_set_mounts().  The kernel removed them with the last
     * process in that namespace, and they were never in the namespace of
     * the main process.  The walk below is for systems without mount
     * namespaces and for a host that refuses them.
     */
    if (nxt_is_clone_flag_set(process->isolation.clone.flags, NEWNS)) {
        return;
    }
#endif

    /*
     * This runs as root in the main process, after the prototype exited,
     * and the prototype may have failed before it mounted a destination
     * because the path goes through a symlink.  The rootfs can be writable
     * by the application user, so unmounting by path could detach a host
     * mount the symlink points at.  Walk each destination as
     * nxt_isolation_prepare_rootfs() did and unmount the directory found.
     */
    rootfs_path = process->isolation.rootfs;
    rootfs_len = nxt_strlen(rootfs_path);

#if defined(O_PATH)
    rootfs_fd = open((const char *) rootfs_path,
                     O_PATH | O_DIRECTORY | O_CLOEXEC);
#else
    rootfs_fd = open((const char *) rootfs_path,
                     O_RDONLY | O_DIRECTORY | O_CLOEXEC);
#endif
    if (nxt_slow_path(rootfs_fd == -1)) {
        nxt_alert(task, "open rootfs(%s) %E", rootfs_path, nxt_errno);
        return;
    }

    lock_fd = nxt_isolation_lock_rootfs(task, process, rootfs_fd);

    automount = &process->isolation.automount;
    mounts = process->isolation.mounts;
    n = mounts->nelts;
    mnt = mounts->elts;

    while (n > 0) {
        n--;

        if (mnt[n].deps && !automount->language_deps) {
            continue;
        }

        /* nxt_isolation_prepare_rootfs() refuses any other destination. */
        if (nxt_slow_path(nxt_strlen(mnt[n].dst) <= rootfs_len
                          || memcmp(mnt[n].dst, rootfs_path, rootfs_len) != 0
                          || mnt[n].dst[rootfs_len] != '/'))
        {
            continue;
        }

        nxt_isolation_unmount_dst(task, rootfs_fd, mnt[n].dst,
                                  mnt[n].dst + rootfs_len + 1);
    }

    if (lock_fd != -1) {
        close(lock_fd);
    }

    close(rootfs_fd);
}


/*
 * After a restart the new prototype can mount in the rootfs while the main
 * process unmounts the mounts of the old one, at the same directories.  The
 * new prototype opens a directory and then mounts on it, and an unmount
 * between the two makes mount() fail with ENOENT.  An unmount that runs at
 * the same time as a mount can also take both mounts.  So each side does its
 * work under a lock on the rootfs directory.  Then either the old mounts are
 * gone first, or the new ones are on top, and one of each stays.
 *
 * Every user who can read the directory can lock it, too, and this runs in
 * the main process, so do not wait for long.  Without the lock both sides
 * work as described above.
 *
 * Returns the fd that holds the lock, or -1.  No lock is needed in a mount
 * namespace, because the main process unmounts nothing then, and without a
 * destination to mount.
 */

static int
nxt_isolation_lock_rootfs(nxt_task_t *task, nxt_process_t *process,
    int rootfs_fd)
{
    int                   fd;
    nxt_err_t             err;
    nxt_monotonic_time_t  now, start;

#if (NXT_HAVE_CLONE_NEWNS)
    if (nxt_is_clone_flag_set(process->isolation.clone.flags, NEWNS)
        || !nxt_isolation_has_mounts(process))
    {
        return -1;
    }
#endif

    /* flock() does not work with an O_PATH fd. */
    fd = openat(rootfs_fd, ".", O_RDONLY | O_DIRECTORY | O_CLOEXEC);

    if (nxt_slow_path(fd == -1)) {
        nxt_log(task, NXT_LOG_WARN, "open rootfs(%s) for the lock %E",
                process->isolation.rootfs, nxt_errno);
        return -1;
    }

    nxt_monotonic_time(&start);

    for ( ;; ) {
        if (nxt_fast_path(flock(fd, LOCK_EX | LOCK_NB) == 0)) {
            return fd;
        }

        err = nxt_errno;

        /* EWOULDBLOCK of flock() is EAGAIN on every system with a rootfs. */
        if (err != NXT_EAGAIN && err != NXT_EINTR) {
            break;
        }

        nxt_monotonic_time(&now);

        if (now.monotonic - start.monotonic >= NXT_ISOLATION_LOCK_TIMEOUT) {
            break;
        }

        nxt_nanosleep(NXT_ISOLATION_LOCK_DELAY);
    }

    nxt_log(task, NXT_LOG_WARN, "flock(rootfs %s) %E",
            process->isolation.rootfs, err);

    close(fd);

    return -1;
}


/*
 * Unmount the mount at the destination dst, relative path rel.  The walk
 * follows no symlink and does not return the rootfs, so a symlink that the
 * application user put in the rootfs cannot send the unmount to another
 * mount or to the rootfs.
 */

static void
nxt_isolation_unmount_dst(nxt_task_t *task, int rootfs_fd, const u_char *dst,
    const u_char *rel)
{
    int        fd;
    nxt_int_t  ret;

    ret = nxt_isolation_mount_dst_open(task, rootfs_fd, dst, rel, 0, &fd);
    if (ret != NXT_OK) {
        return;
    }

    nxt_fs_unmount_fd(dst, fd);

    close(fd);
}


#if (NXT_HAVE_OPENAT2)
static nxt_bool_t  nxt_isolation_no_openat2;
#endif


/*
 * Open the mount destination rel, a path relative to rootfs_fd, as a
 * directory.  Create each missing component with mkdirat() against its
 * parent fd.  mkdirat() does not follow a symlink in the last component,
 * so no directory is ever created outside the rootfs.  With openat2() each
 * prefix is resolved from rootfs_fd with RESOLVE_BENEATH: relative in-tree
 * links such as "lib -> usr/lib" still work; absolute links and links that
 * leave the rootfs fail with EXDEV.  Without openat2() a symlinked
 * component is refused.
 *
 * The returned O_PATH fd pins the directory inode, not its name: the
 * directory can still be renamed after resolution.  This is a known limit
 * of fd walks.
 *
 * Without "create" nothing is created, and a missing component returns
 * NXT_DECLINED with no alert: nxt_isolation_unmount_dst() opens what may
 * have been mounted.  Also, no symlink is followed, in the rootfs or out of
 * it: the unmount runs as root, after the application user had time to
 * change the rootfs.
 *
 * The result is never the rootfs.  A link such as "tmp -> ." gives a new
 * fd for the rootfs, so the check compares st_dev and st_ino.
 */

static nxt_int_t
nxt_isolation_mount_dst_open(nxt_task_t *task, int rootfs_fd,
    const u_char *dst, const u_char *rel, nxt_bool_t create, int *fdp)
{
    int        fd, parent, flags;
    nxt_int_t  ret;
#if (NXT_HAVE_OPENAT2)
    int        tries;
#endif
    char         *path, *p, *comp, save;
    size_t       len;
    nxt_err_t    err;
    struct stat  st, rootfs_st;
#if (NXT_HAVE_OPENAT2)
    struct open_how  how;
#endif

#if defined(O_PATH)
    flags = O_PATH | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC;
#else
    flags = O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC;
#endif

    /*
     * A module path such as "//usr/lib" leaves a '/' at the start of rel.
     * openat2() with RESOLVE_BENEATH refuses an absolute path.
     */
    while (*rel == '/') {
        rel++;
    }

    len = nxt_strlen(rel);

    path = nxt_malloc(len + 1);
    if (nxt_slow_path(path == NULL)) {
        return NXT_ERROR;
    }

    nxt_memcpy(path, rel, len + 1);

    parent = rootfs_fd;
    p = path;
    ret = NXT_ERROR;

    for ( ;; ) {
        while (*p == '/') {
            p++;
        }

        if (*p == '\0') {
            break;
        }

        comp = p;

        while (*p != '\0' && *p != '/') {
            p++;
        }

        save = *p;
        *p = '\0';

        /*
         * A module path from the build (for example sys.path) can contain
         * "." or "..".  Without openat2() ".." would climb out of the rootfs.
         */
        if (nxt_slow_path(nxt_strcmp(comp, ".") == 0
                          || nxt_strcmp(comp, "..") == 0))
        {
            nxt_alert(task, "mount destination %s: component \"%s\" "
                      "is not allowed", dst, comp);
            goto fail;
        }

        if (create
            && mkdirat(parent, comp, 0777) != 0
            && nxt_errno != EEXIST)
        {
            nxt_alert(task, "mount destination %s: mkdirat(\"%s\") %E",
                      dst, comp, nxt_errno);
            goto fail;
        }

        fd = -1;

#if (NXT_HAVE_OPENAT2)
        if (!nxt_isolation_no_openat2) {
            nxt_memzero(&how, sizeof(how));
            how.flags = O_PATH | O_DIRECTORY | O_CLOEXEC;
            how.resolve = RESOLVE_BENEATH | RESOLVE_NO_MAGICLINKS;

            if (!create) {
                how.resolve |= RESOLVE_NO_SYMLINKS;
            }

            /*
             * Resolve the full prefix from rootfs_fd, not comp from parent.
             * From parent, an in-tree link such as "usr/lib64 -> ../lib"
             * fails.  A rename race can only cause ENOENT, not an escape.
             *
             * With RESOLVE_BENEATH the kernel returns EAGAIN when a rename
             * or a mount occurs on the system during a ".." lookup.  Try
             * again a small number of times.
             */
            for (tries = 3; tries > 0; tries--) {
                fd = syscall(SYS_openat2, rootfs_fd, path, &how, sizeof(how));

                if (fd != -1 || nxt_errno != EAGAIN) {
                    break;
                }
            }

            if (fd == -1) {
                err = nxt_errno;

                if (err == ENOENT) {
                    if (!create) {
                        ret = NXT_DECLINED;
                        goto fail;
                    }

                    nxt_alert(task, "mount destination %s: component \"%s\" "
                              "cannot be resolved beneath rootfs", dst, comp);
                    goto fail;
                }

                /* RESOLVE_NO_SYMLINKS gives ELOOP for a symlink. */
                if (!create && (err == ELOOP || err == ENOTDIR)) {
                    nxt_alert(task, "mount destination %s: component \"%s\" "
                              "is a symlink or not a directory", dst, comp);
                    goto fail;
                }

                /*
                 * ENOSYS: openat2() is Linux 5.6+.  EPERM: a seccomp
                 * profile or gVisor denies the syscall.  EINVAL: the
                 * kernel does not know a resolve flag.  The fallback
                 * below is stricter, so it is safe in all three cases.
                 */
                if (err != ENOSYS && err != EPERM && err != EINVAL) {
                    nxt_alert(task, "mount destination %s: component \"%s\" "
                              "escapes rootfs or is not a directory: %E",
                              dst, comp, err);
                    goto fail;
                }

                nxt_isolation_no_openat2 = 1;

                /* Logged once per prototype start. */
                nxt_log(task, NXT_LOG_WARN,
                        "openat2() is not supported by the running kernel; "
                        "rootfs mount destinations must not contain "
                        "symlinks");
            }
        }
#endif

        if (fd == -1) {
            fd = openat(parent, comp, flags);

            if (fd == -1) {
                err = nxt_errno;

                if (err == ENOENT && !create) {
                    ret = NXT_DECLINED;
                    goto fail;
                }

                /*
                 * Linux returns ENOTDIR for a symlink opened with
                 * O_NOFOLLOW | O_DIRECTORY.  POSIX allows ELOOP, and
                 * other systems can return it.
                 */
                if (err == ENOTDIR || err == ELOOP) {
                    nxt_alert(task, "mount destination %s: component \"%s\" "
                              "is a symlink or not a directory", dst, comp);

                } else {
                    nxt_alert(task, "mount destination %s: openat(\"%s\") %E",
                              dst, comp, err);
                }

                goto fail;
            }
        }

        *p = save;

        if (parent != rootfs_fd) {
            close(parent);
        }

        parent = fd;
    }

    nxt_free(path);

    if (nxt_slow_path(fstat(rootfs_fd, &rootfs_st) != 0
                      || fstat(parent, &st) != 0))
    {
        nxt_alert(task, "mount destination %s: fstat() %E", dst, nxt_errno);
        goto fail_rootfs;
    }

    if (nxt_slow_path(st.st_dev == rootfs_st.st_dev
                      && st.st_ino == rootfs_st.st_ino))
    {
        nxt_alert(task, "mount destination %s is the rootfs", dst);
        goto fail_rootfs;
    }

    *fdp = parent;

    return NXT_OK;

fail:

    if (parent != rootfs_fd) {
        close(parent);
    }

    nxt_free(path);

    return ret;

fail_rootfs:

    if (parent != rootfs_fd) {
        close(parent);
    }

    return NXT_ERROR;
}


#if (NXT_TESTS)

/*
 * Lets src/test/nxt_isolation_mount_dst_test.c run the walk above.  When
 * create is not set, the walk is the one of the unmount.  When fallback is
 * set, the walk does not call openat2().  It takes the O_NOFOLLOW branch,
 * as after ENOSYS, EPERM or EINVAL.  *openat2_used is set when the walk did
 * not switch to that branch.
 */

nxt_int_t
nxt_isolation_test_mount_dst_open(nxt_task_t *task, int rootfs_fd,
    const char *rel, nxt_bool_t create, nxt_bool_t fallback,
    nxt_bool_t *openat2_used, int *fdp)
{
    nxt_int_t  ret;

#if (NXT_HAVE_OPENAT2)
    nxt_isolation_no_openat2 = fallback;
#endif

    ret = nxt_isolation_mount_dst_open(task, rootfs_fd, (const u_char *) rel,
                                       (const u_char *) rel, create, fdp);

#if (NXT_HAVE_OPENAT2)
    *openat2_used = !nxt_isolation_no_openat2;
#else
    *openat2_used = 0;
#endif

    return ret;
}


void
nxt_isolation_test_unmount_all(nxt_task_t *task, nxt_process_t *process)
{
    nxt_isolation_unmount_all(task, process);
}

#endif


nxt_int_t
nxt_isolation_prepare_rootfs(nxt_task_t *task, nxt_process_t *process)
{
    int                      rootfs_fd, lock_fd, mnt_dst_fd;
    u_char                   *mounted;
    size_t                   i, n, rootfs_len;
    nxt_int_t                ret;
    struct stat              st;
    nxt_array_t              *mounts;
    const u_char             *dst, *rootfs_path;
    nxt_fs_mount_t           *mnt;
    nxt_process_automount_t  *automount;

    automount = &process->isolation.automount;
    mounts = process->isolation.mounts;

    n = mounts->nelts;
    mnt = mounts->elts;

#if (NXT_HAVE_CLONE_NEWNS)
    /*
     * unshare(CLONE_NEWNS) copies the host mount tree *and* its propagation
     * type.  On a systemd host "/" (and "/tmp", where a rootfs often lives) is
     * MS_SHARED, so the new namespace starts as a peer of the host and the
     * mounts below would propagate out to it.  pivot_root() only severs
     * propagation later (nxt_isolation_pivot_root), so during this loop a
     * concurrent host-side umount2(<rootfs>/proc) from the previous worker
     * generation's teardown races our mount of the same path, yielding a
     * transient "mount(...proc...) ENOENT" and a respawn storm
     * (freeunitorg/freeunit#83).
     *
     * Detach the whole namespace from the host peer group *before* mounting.
     * MS_PRIVATE (not MS_SLAVE) is required: a slave still receives propagation
     * from its former master, so a host umount would propagate back in.
     *
     * A namespace that is only for the mounts (automount_ns) is a slave.
     * The application is in a chroot() and saw, before it had a namespace,
     * what the host mounted and unmounted later below the rootfs.  As a
     * slave it still does, when the host mounts are shared.  A slave sends
     * nothing to the host: no mount below, and no unmount of a copy of a
     * host directory, reaches the host.
     */
    if (nxt_is_clone_flag_set(process->isolation.clone.flags, NEWNS)) {
        unsigned long  type;

        type = process->isolation.automount_ns ? MS_SLAVE : MS_PRIVATE;

        if (nxt_slow_path(mount("", "/", "", MS_REC | type, "") != 0)) {
            nxt_alert(task, "mount(\"/\", MS_REC|%s) %E",
                      process->isolation.automount_ns ? "MS_SLAVE"
                                                      : "MS_PRIVATE",
                      nxt_errno);
            return NXT_ERROR;
        }
    }
#endif

    /*
     * Mount destinations live under a rootfs that may be writable by the
     * application user.  nxt_isolation_mount_dst_open() creates them
     * without following symlinks and returns an fd.  On Linux the mount
     * targets that fd, not the path.
     */
    rootfs_path = process->isolation.rootfs;
    rootfs_len = nxt_strlen(rootfs_path);

    /*
     * The rootfs is operator config.  It must exist: a missing rootfs is
     * refused, not created as root.
     */
#if defined(O_PATH)
    rootfs_fd = open((const char *) rootfs_path,
                     O_PATH | O_DIRECTORY | O_CLOEXEC);
#else
    rootfs_fd = open((const char *) rootfs_path,
                     O_RDONLY | O_DIRECTORY | O_CLOEXEC);
#endif
    if (nxt_slow_path(rootfs_fd == -1)) {
        nxt_alert(task, "open rootfs(%s) %E", rootfs_path, nxt_errno);
        return NXT_ERROR;
    }

    /*
     * mounted[i] is set when this call has mounted mnt[i].  The undo path
     * unmounts only those.  One extra byte, because n can be 0.
     */
    mounted = nxt_zalloc(n + 1);
    if (nxt_slow_path(mounted == NULL)) {
        close(rootfs_fd);
        return NXT_ERROR;
    }

    lock_fd = nxt_isolation_lock_rootfs(task, process, rootfs_fd);

    for (i = 0; i < n; i++) {
        dst = mnt[i].dst;

        if (mnt[i].deps && !automount->language_deps) {
            continue;
        }

        if (nxt_slow_path(mnt[i].type == NXT_FS_BIND
                          && stat((const char *) mnt[i].src, &st) != 0))
        {
            nxt_log(task, NXT_LOG_WARN, "host path not found: %s", mnt[i].src);
            continue;
        }

        /*
         * nxt_isolation_set_lang_mounts() builds every destination as
         * rootfs + module path.  A module path from the build (for example
         * sys.path) can be relative, so check that it starts with '/'.
         */
        nxt_assert(memcmp(dst, rootfs_path, rootfs_len) == 0);

        if (nxt_slow_path(dst[rootfs_len] != '/')) {
            nxt_alert(task, "mount destination %s is not an absolute path "
                      "under rootfs %s", dst, rootfs_path);
            goto undo;
        }

        ret = nxt_isolation_mount_dst_open(task, rootfs_fd, dst,
                                           dst + rootfs_len + 1, 1,
                                           &mnt_dst_fd);
        if (nxt_slow_path(ret != NXT_OK)) {
            goto undo;
        }

        ret = nxt_fs_mount(task, &mnt[i], mnt_dst_fd);

        close(mnt_dst_fd);

        if (nxt_slow_path(ret != NXT_OK)) {
            goto undo;
        }

        mounted[i] = 1;
    }

    ret = NXT_OK;

    goto done;

undo:

    /*
     * Unmount only the destinations that this call mounted.  A skipped or
     * failed destination is not mounted, and its path can go through a
     * symlink.  The walk is the one of nxt_isolation_unmount_all().
     */
    n = i;

#if (NXT_HAVE_CLONE_NEWNS)
    /* This process exits now, and the kernel removes its mount namespace. */
    if (nxt_is_clone_flag_set(process->isolation.clone.flags, NEWNS)) {
        n = 0;
    }
#endif

    for (i = 0; i < n; i++) {
        if (mounted[i]) {
            nxt_isolation_unmount_dst(task, rootfs_fd, mnt[i].dst,
                                      mnt[i].dst + rootfs_len + 1);
        }
    }

    ret = NXT_ERROR;

done:

    if (lock_fd != -1) {
        close(lock_fd);
    }

    nxt_free(mounted);
    close(rootfs_fd);

    return ret;
}


#if (NXT_HAVE_LINUX_PIVOT_ROOT) && (NXT_HAVE_CLONE_NEWNS)

nxt_int_t
nxt_isolation_change_root(nxt_task_t *task, nxt_process_t *process)
{
    char       *rootfs;
    nxt_int_t  ret;

    rootfs = (char *) process->isolation.rootfs;

    nxt_debug(task, "change root: %s", rootfs);

    if (nxt_is_clone_flag_set(process->isolation.clone.flags, NEWNS)
        && !process->isolation.automount_ns)
    {
        ret = nxt_isolation_pivot_root(task, rootfs);

    } else {
        ret = nxt_isolation_chroot(task, rootfs);
    }

    if (nxt_fast_path(ret == NXT_OK)) {
        if (nxt_slow_path(chdir("/") < 0)) {
            nxt_alert(task, "chdir(\"/\") %E", nxt_errno);
            return NXT_ERROR;
        }
    }

    return ret;
}


/*
 * pivot_root(2) can only be safely used with containers, otherwise it can
 * umount(2) the global root filesystem and screw up the machine.
 */

static nxt_int_t
nxt_isolation_pivot_root(nxt_task_t *task, const char *path)
{
    /*
     * This implementation makes use of a kernel trick that works for ages
     * and now documented in Linux kernel 5.
     * https://lore.kernel.org/linux-man/87r24piwhm.fsf@x220.int.ebiederm.org/T/
     */

    if (nxt_slow_path(mount("", "/", "", MS_SLAVE|MS_REC, "") != 0)) {
        nxt_alert(task, "mount(\"/\", MS_SLAVE|MS_REC) failed: %E", nxt_errno);
        return NXT_ERROR;
    }

    if (nxt_slow_path(nxt_isolation_make_private_mount(task, path) != NXT_OK)) {
        return NXT_ERROR;
    }

    if (nxt_slow_path(mount(path, path, "bind", MS_BIND|MS_REC, "") != 0)) {
        nxt_alert(task, "error bind mounting rootfs %E", nxt_errno);
        return NXT_ERROR;
    }

    if (nxt_slow_path(chdir(path) != 0)) {
        nxt_alert(task, "failed to chdir(%s) %E", path, nxt_errno);
        return NXT_ERROR;
    }

    if (nxt_slow_path(nxt_pivot_root(".", ".") != 0)) {
        nxt_alert(task, "failed to pivot_root %E", nxt_errno);
        return NXT_ERROR;
    }

    /*
     * Demote the oldroot mount to avoid unmounts getting propagated to
     * the host.
     */
    if (nxt_slow_path(mount("", ".", "", MS_SLAVE | MS_REC, NULL) != 0)) {
        nxt_alert(task, "failed to bind mount rootfs %E", nxt_errno);
        return NXT_ERROR;
    }

    if (nxt_slow_path(umount2(".", MNT_DETACH) != 0)) {
        nxt_alert(task, "failed to umount old root directory %E", nxt_errno);
        return NXT_ERROR;
    }

    return NXT_OK;
}


static nxt_int_t
nxt_isolation_make_private_mount(nxt_task_t *task, const char *rootfs)
{
    void           *p;
    char           *parent_mnt;
    FILE           *procfile;
    u_char         **mounts;
    size_t         len;
    uint8_t        *shared;
    nxt_int_t      ret, index, nmounts, nfilled;
    struct mntent  *ent;

    static const char  *mount_path = "/proc/self/mounts";

    ret = NXT_ERROR;
    ent = NULL;
    shared = NULL;
    procfile = NULL;
    parent_mnt = NULL;

    nfilled = 0;
    nmounts = 256;

    mounts = nxt_malloc(nmounts * sizeof(uintptr_t));
    if (nxt_slow_path(mounts == NULL)) {
        goto fail;
    }

    shared = nxt_malloc(nmounts);
    if (nxt_slow_path(shared == NULL)) {
        goto fail;
    }

    procfile = setmntent(mount_path, "r");
    if (nxt_slow_path(procfile == NULL)) {
        nxt_alert(task, "failed to open %s %E", mount_path, nxt_errno);

        goto fail;
    }

    index = 0;

again:

    for ( ; index < nmounts; index++) {
        ent = getmntent(procfile);
        if (ent == NULL) {
            nmounts = index;
            break;
        }

        mounts[index] = (u_char *) strdup(ent->mnt_dir);
        if (nxt_slow_path(mounts[index] == NULL)) {
            goto fail;
        }

        nfilled = index + 1;
        shared[index] = hasmntopt(ent, "shared") != NULL;
    }

    if (ent != NULL) {
        /* there are still entries to be read */

        nmounts *= 2;

        p = nxt_realloc(mounts, nmounts * sizeof(uintptr_t));
        if (nxt_slow_path(p == NULL)) {
            goto fail;
        }

        mounts = p;

        p = nxt_realloc(shared, nmounts);
        if (nxt_slow_path(p == NULL)) {
            goto fail;
        }

        shared = p;

        goto again;
    }

    for (index = 0; index < nmounts; index++) {
        if (nxt_strcmp(mounts[index], rootfs) == 0) {
            parent_mnt = (char *) rootfs;
            break;
        }
    }

    if (parent_mnt == NULL) {
        len = nxt_strlen(rootfs);

        parent_mnt = nxt_malloc(len + 1);
        if (parent_mnt == NULL) {
            goto fail;
        }

        nxt_memcpy(parent_mnt, rootfs, len);
        parent_mnt[len] = '\0';

        if (parent_mnt[len - 1] == '/') {
            parent_mnt[len - 1] = '\0';
            len--;
        }

        for ( ;; ) {
            for (index = 0; index < nmounts; index++) {
                if (nxt_strcmp(mounts[index], parent_mnt) == 0) {
                    goto found;
                }
            }

            if (len == 1 && parent_mnt[0] == '/') {
                nxt_alert(task, "parent mount not found");
                goto fail;
            }

            /* parent dir */
            while (parent_mnt[len - 1] != '/' && len > 0) {
                len--;
            }

            if (nxt_slow_path(len == 0)) {
                nxt_alert(task, "parent mount not found");
                goto fail;
            }

            if (len == 1) {
                parent_mnt[len] = '\0';     /* / */
            } else {
                parent_mnt[len - 1] = '\0'; /* /<path> */
            }
        }
    }

found:

    if (shared[index]) {
        if (nxt_slow_path(mount("", parent_mnt, "", MS_PRIVATE, "") != 0)) {
            nxt_alert(task, "mount(\"\", \"%s\", MS_PRIVATE) %E", parent_mnt,
                      nxt_errno);

            goto fail;
        }
    }

    ret = NXT_OK;

fail:

    if (procfile != NULL) {
        endmntent(procfile);
    }

    if (mounts != NULL) {
        for (index = 0; index < nfilled; index++) {
            nxt_free(mounts[index]);
        }

        nxt_free(mounts);
    }

    if (shared != NULL) {
        nxt_free(shared);
    }

    if (parent_mnt != NULL && parent_mnt != rootfs) {
        nxt_free(parent_mnt);
    }

    return ret;
}


nxt_inline int
nxt_pivot_root(const char *new_root, const char *old_root)
{
    return syscall(SYS_pivot_root, new_root, old_root);
}


#else /* !(NXT_HAVE_LINUX_PIVOT_ROOT) || !(NXT_HAVE_CLONE_NEWNS) */


nxt_int_t
nxt_isolation_change_root(nxt_task_t *task, nxt_process_t *process)
{
    char       *rootfs;

    rootfs = (char *) process->isolation.rootfs;

    nxt_debug(task, "change root: %s", rootfs);

    if (nxt_fast_path(nxt_isolation_chroot(task, rootfs) == NXT_OK)) {
        if (nxt_slow_path(chdir("/") < 0)) {
            nxt_alert(task, "chdir(\"/\") %E", nxt_errno);
            return NXT_ERROR;
        }

        return NXT_OK;
    }

    return NXT_ERROR;
}

#endif


static nxt_int_t
nxt_isolation_chroot(nxt_task_t *task, const char *path)
{
    if (nxt_slow_path(chroot(path) < 0)) {
        nxt_alert(task, "chroot(%s) %E", path, nxt_errno);
        return NXT_ERROR;
    }

    return NXT_OK;
}

#endif /* NXT_HAVE_ISOLATION_ROOTFS */


#if (NXT_HAVE_PR_SET_NO_NEW_PRIVS)

static nxt_int_t
nxt_isolation_set_new_privs(nxt_task_t *task, nxt_conf_value_t *isolation,
    nxt_process_t *process)
{
    nxt_conf_value_t  *obj;

    static const nxt_str_t  new_privs_name = nxt_string("new_privs");

    obj = nxt_conf_get_object_member(isolation, &new_privs_name, NULL);
    if (obj != NULL) {
        process->isolation.new_privs = nxt_conf_get_boolean(obj);
    }

    return NXT_OK;
}

#endif
