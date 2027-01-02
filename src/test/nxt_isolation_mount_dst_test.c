/*
 * Copyright (C) FreeUnit
 */

/*
 * The mount destination walk in src/nxt_isolation.c has two branches.  With
 * openat2() it resolves each prefix beneath the rootfs.  Without openat2()
 * it opens each component with O_NOFOLLOW and refuses a symlink.  Every CI
 * kernel has openat2(), so the Python isolation tests run only the first
 * branch.  This test runs each case twice: once as unitd runs it, and once
 * with the second branch forced through nxt_isolation_test_mount_dst_open().
 *
 * The walk of the unmount creates nothing, never calls openat2() and refuses
 * each symlink.  Only a system without mount namespaces unmounts, so Linux
 * runs this walk only here.  No walk returns the rootfs.
 *
 * The walk needs no privileges, so the test runs as any user.  The last
 * check runs nxt_isolation_prepare_rootfs() for a host path that appears
 * after unitd has found nothing to mount.
 *
 * The rootfs of each case:
 *
 *   decoy/                     outside the rootfs, must stay empty
 *   r/usr -> ../decoy          a link out of the rootfs
 *   r/a/esc -> ../../decoy     the same link one level down
 *   r/real/lib/
 *   r/lib -> real/lib          a link inside the rootfs
 *   r/self -> .                a link to the rootfs
 */

#include <nxt_main.h>
#include <nxt_application.h>
#include <nxt_process.h>
#include <nxt_isolation.h>
#include "nxt_tests.h"

#include <dirent.h>
#include <ftw.h>
#if !(NXT_HAVE_CLONE_NEWNS)
#include <sys/file.h>
#endif


typedef struct {
    const char  *name;
    const char  *rel;
    /* The directory that the walk opens, relative to the rootfs. */
    const char  *opened;
    /* The component that the walk refuses. */
    const char  *comp;
    /* Only openat2() resolves the destination. */
    nxt_bool_t  openat2_only;
    /* The walk of the mount, not of the unmount. */
    nxt_bool_t  create;
    /* openat2() resolves the destination to the rootfs. */
    nxt_bool_t  rootfs;
} nxt_isolation_mount_dst_case_t;


typedef struct {
    const nxt_isolation_mount_dst_case_t  *tc;
    nxt_bool_t                            fallback;
    nxt_bool_t                            have_openat2;
    nxt_log_t                             *log;
    const char                            *tmpdir;
    u_char                                msg[NXT_MAX_ERROR_STR];
} nxt_isolation_mount_dst_ctx_t;


static const nxt_isolation_mount_dst_case_t  nxt_mount_dst_cases[] = {
    { "symlink out of rootfs", "usr/lib/python3.12", NULL, "usr", 0, 1, 0 },
    { "symlink out of rootfs below a directory", "a/esc/lib", NULL, "esc",
      0, 1, 0 },
    { "symlink inside rootfs", "lib/x", "real/lib/x", "lib", 1, 1, 0 },
    { "symlink to the rootfs", "self", NULL, "self", 0, 1, 1 },
    { "no symlink", "a/b/c", "a/b/c", NULL, 0, 1, 0 },
    { "unmount, symlink inside rootfs", "lib", NULL, "lib", 0, 0, 0 },
    { "unmount, symlink to the rootfs", "self", NULL, "self", 0, 0, 0 },
    { "unmount, no symlink", "real/lib", "real/lib", NULL, 0, 0, 0 },
};


static void nxt_cdecl
nxt_isolation_mount_dst_test_log_handler(nxt_uint_t level, nxt_log_t *log,
    const char *fmt, ...)
{
    u_char                         *p, *end;
    va_list                        args;
    nxt_isolation_mount_dst_ctx_t  *ctx;

    ctx = log->ctx;

    p = ctx->msg;
    end = ctx->msg + sizeof(ctx->msg) - 1;

    va_start(args, fmt);
    p = nxt_vsprintf(p, end, fmt, args);
    va_end(args);

    *p = '\0';
}


static int
nxt_isolation_mount_dst_test_remove(const char *path, const struct stat *st,
    int flag, struct FTW *ftw)
{
    (void) remove(path);

    return 0;
}


static nxt_bool_t
nxt_isolation_mount_dst_test_empty(int dir_fd, const char *name)
{
    int            fd;
    DIR            *dir;
    nxt_bool_t     empty;
    struct dirent  *de;

    fd = openat(dir_fd, name, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (fd == -1) {
        return 0;
    }

    dir = fdopendir(fd);
    if (dir == NULL) {
        close(fd);
        return 0;
    }

    empty = 1;

    while ((de = readdir(dir)) != NULL) {
        if (nxt_strcmp(de->d_name, ".") != 0
            && nxt_strcmp(de->d_name, "..") != 0)
        {
            empty = 0;
        }
    }

    closedir(dir);

    return empty;
}


static nxt_int_t
nxt_isolation_mount_dst_test_setup(int tmp_fd)
{
    if (mkdirat(tmp_fd, "decoy", 0777) != 0
        || mkdirat(tmp_fd, "r", 0777) != 0
        || mkdirat(tmp_fd, "r/a", 0777) != 0
        || mkdirat(tmp_fd, "r/real", 0777) != 0
        || mkdirat(tmp_fd, "r/real/lib", 0777) != 0
        || symlinkat("../decoy", tmp_fd, "r/usr") != 0
        || symlinkat("../../decoy", tmp_fd, "r/a/esc") != 0
        || symlinkat("real/lib", tmp_fd, "r/lib") != 0
        || symlinkat(".", tmp_fd, "r/self") != 0)
    {
        return NXT_ERROR;
    }

    return NXT_OK;
}


static nxt_int_t
nxt_isolation_mount_dst_test_run(nxt_isolation_mount_dst_ctx_t *ctx,
    int tmp_fd)
{
    int                                   fd, rootfs_fd;
    nxt_int_t                             ret;
    nxt_log_t                             log;
    nxt_bool_t                            openat2_used, use_openat2, refused;
    nxt_task_t                            task;
    struct stat                           st, want;
    const char                            *mode;
    const nxt_isolation_mount_dst_case_t  *tc;

    tc = ctx->tc;
    mode = ctx->fallback ? "fallback" : "default";

    NXT_TEST_CHECK(ctx->log,
                   nxt_isolation_mount_dst_test_setup(tmp_fd) == NXT_OK,
                   "mount dst test: setup in \"%s\" failed %E", ctx->tmpdir,
                   nxt_errno);

    rootfs_fd = openat(tmp_fd, "r", O_RDONLY | O_DIRECTORY | O_CLOEXEC);

    NXT_TEST_CHECK(ctx->log, rootfs_fd != -1,
                   "mount dst test: open rootfs failed %E", nxt_errno);

    log.level = NXT_LOG_ALERT;
    log.ident = 0;
    log.handler = nxt_isolation_mount_dst_test_log_handler;
    log.ctx_handler = NULL;
    log.ctx = ctx;

    nxt_memzero(&task, sizeof(task));
    task.thread = nxt_thread();
    task.log = &log;

    fd = -1;

    ret = nxt_isolation_test_mount_dst_open(&task, rootfs_fd, tc->rel,
                                            tc->create, ctx->fallback,
                                            &openat2_used, &fd);

    use_openat2 = tc->create && !ctx->fallback && ctx->have_openat2;
    refused = (tc->comp != NULL && (!tc->openat2_only || !use_openat2));

    NXT_TEST_CHECK(ctx->log, nxt_isolation_mount_dst_test_empty(tmp_fd,
                                                                "decoy"),
                   "mount dst test: %s, %s: a directory was created "
                   "outside the rootfs", tc->name, mode);

    if (refused) {
        NXT_TEST_CHECK(ctx->log, ret == NXT_ERROR,
                       "mount dst test: %s, %s: \"%s\" is not refused",
                       tc->name, mode, tc->rel);

        nxt_log_error(NXT_LOG_NOTICE, ctx->log, "mount dst test: %s, %s: %s",
                      tc->name, mode, ctx->msg);

        /*
         * Each branch has its own message.  Only Linux is checked: for a
         * symlink opened with O_NOFOLLOW, FreeBSD returns EMLINK, and the
         * fallback logs the errno instead.
         */
#if (NXT_LINUX)
        {
            u_char  want_msg[128];

            if (use_openat2 && tc->rootfs) {
                (void) nxt_sprintf(want_msg, want_msg + sizeof(want_msg),
                                   "destination %s is the rootfs%Z", tc->rel);

            } else {
                (void) nxt_sprintf(want_msg, want_msg + sizeof(want_msg),
                                   "component \"%s\" %s%Z", tc->comp,
                                   use_openat2
                                   ? "escapes rootfs or is not a directory: "
                                   : "is a symlink or not a directory");
            }

            NXT_TEST_CHECK(ctx->log,
                           strstr((char *) ctx->msg, (char *) want_msg)
                           != NULL,
                           "mount dst test: %s, %s: the log is \"%s\", "
                           "wanted \"%s\"", tc->name, mode, ctx->msg,
                           want_msg);
        }
#endif

        if (tc->opened != NULL) {
            NXT_TEST_CHECK(ctx->log,
                           fstatat(rootfs_fd, tc->opened, &st, 0) != 0,
                           "mount dst test: %s, %s: \"%s\" was created",
                           tc->name, mode, tc->opened);
        }

    } else {
        NXT_TEST_CHECK(ctx->log, ret == NXT_OK,
                       "mount dst test: %s, %s: \"%s\" is refused: %s",
                       tc->name, mode, tc->rel, ctx->msg);

        NXT_TEST_CHECK(ctx->log,
                       fstat(fd, &st) == 0
                       && fstatat(rootfs_fd, tc->opened, &want, 0) == 0
                       && st.st_dev == want.st_dev
                       && st.st_ino == want.st_ino,
                       "mount dst test: %s, %s: the walk did not open "
                       "\"%s\"", tc->name, mode, tc->opened);

        close(fd);
    }

    NXT_TEST_CHECK(ctx->log, openat2_used == use_openat2,
                   "mount dst test: %s, %s: openat2 used %d, wanted %d",
                   tc->name, mode, (int) openat2_used, (int) use_openat2);

    close(rootfs_fd);

    return NXT_OK;
}


#if !(NXT_HAVE_CLONE_NEWNS)

/*
 * Without mount namespaces, as on FreeBSD, the main process unmounts what the
 * prototype mounted.  This checks that code on real mounts, so it needs the
 * privilege to mount.  Without it the test says that it is skipped.
 */

#define NXT_UNMOUNT_TEST_ROUNDS   200
#define NXT_UNMOUNT_TEST_SKIPPED  2


/* Whether a file system is mounted at "path". */

static nxt_bool_t
nxt_isolation_unmount_test_mounted(const u_char *path)
{
    u_char       parent[512];
    struct stat  st, parent_st;

    (void) nxt_sprintf(parent, parent + sizeof(parent), "%s/..%Z", path);

    return (stat((const char *) path, &st) == 0
            && stat((const char *) parent, &parent_st) == 0
            && st.st_dev != parent_st.st_dev);
}


/* A mount that unitd did not make. */

static nxt_int_t
nxt_isolation_unmount_test_mount(nxt_task_t *task, u_char *path)
{
    int             fd;
    nxt_int_t       ret;
    nxt_fs_mount_t  mnt;

    fd = open((const char *) path, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (fd == -1) {
        return NXT_ERROR;
    }

    nxt_memzero(&mnt, sizeof(mnt));

    mnt.src = (u_char *) "tmpfs";
    mnt.dst = path;
    mnt.type = NXT_FS_TMP;
    mnt.name = (u_char *) "tmpfs";
    mnt.data = (u_char *) "";

    ret = nxt_fs_mount(task, &mnt, fd);

    close(fd);

    return ret;
}


/* Adds a mount of a tmpfs, or of the directory "src", at rootfs/rel. */

static nxt_fs_mount_t *
nxt_isolation_unmount_test_add(nxt_process_t *process, nxt_mp_t *mp,
    const char *rel, u_char *src)
{
    u_char          *dst;
    nxt_fs_mount_t  *mnt;

    mnt = nxt_array_zero_add(process->isolation.mounts);
    dst = nxt_mp_alloc(mp, 512);

    if (mnt == NULL || dst == NULL) {
        return NULL;
    }

    (void) nxt_sprintf(dst, dst + 512, "%s/%s%Z", process->isolation.rootfs,
                       rel);

    mnt->src = (src != NULL) ? src : (u_char *) "tmpfs";
    mnt->dst = dst;
    mnt->type = (src != NULL) ? NXT_FS_BIND : NXT_FS_TMP;
    mnt->name = (u_char *) "tmpfs";
    mnt->data = (u_char *) "";

    return mnt;
}


/* The number of mounts of the list that are there. */

static nxt_uint_t
nxt_isolation_unmount_test_count(nxt_process_t *process)
{
    nxt_uint_t      i, n;
    nxt_fs_mount_t  *mnt;

    mnt = process->isolation.mounts->elts;
    n = 0;

    for (i = 0; i < process->isolation.mounts->nelts; i++) {
        n += nxt_isolation_unmount_test_mounted(mnt[i].dst);
    }

    return n;
}


/* Takes away all that is mounted at the destinations of the list. */

static void
nxt_isolation_unmount_test_clean(nxt_process_t *process)
{
    nxt_uint_t      i, pass;
    nxt_fs_mount_t  *mnt;

    mnt = process->isolation.mounts->elts;

    for (pass = 0; pass < 4; pass++) {
        for (i = process->isolation.mounts->nelts; i > 0; i--) {
            if (nxt_isolation_unmount_test_mounted(mnt[i - 1].dst)) {
                nxt_fs_unmount(mnt[i - 1].dst);
            }
        }
    }
}


/* The prototype: what it changes in the list does not reach this process. */

static nxt_bool_t
nxt_isolation_unmount_test_start(nxt_task_t *task, nxt_process_t *process)
{
    int    status;
    pid_t  pid;

    pid = fork();

    if (pid == 0) {
        _exit(nxt_isolation_prepare_rootfs(task, process) != NXT_OK);
    }

    return (pid != -1 && waitpid(pid, &status, 0) == pid && status == 0);
}


/*
 * One restart: the mounts of the old prototype are there, a child mounts the
 * same ones as the new prototype does, and this process unmounts the old ones
 * as the main process does.  "shift" ns are between the two.  The child must
 * succeed, and one mount must stay at each directory.
 */

static nxt_bool_t
nxt_isolation_unmount_test_round(nxt_task_t *task, nxt_process_t *process,
    nxt_nsec_t shift)
{
    int             status;
    pid_t           pid;
    nxt_uint_t      i;
    nxt_bool_t      ok;
    nxt_fs_mount_t  *mnt;

    if (nxt_isolation_prepare_rootfs(task, process) != NXT_OK) {
        return 0;
    }

    pid = fork();

    if (pid == 0) {
        _exit(nxt_isolation_prepare_rootfs(task, process) != NXT_OK);
    }

    nxt_nanosleep(shift);

    nxt_isolation_test_unmount_all(task, process);

    ok = (pid != -1 && waitpid(pid, &status, 0) == pid && status == 0);

    mnt = process->isolation.mounts->elts;

    for (i = process->isolation.mounts->nelts; i > 0; i--) {
        ok &= nxt_isolation_unmount_test_mounted(mnt[i - 1].dst);
        nxt_fs_unmount(mnt[i - 1].dst);
        ok &= !nxt_isolation_unmount_test_mounted(mnt[i - 1].dst);
    }

    nxt_isolation_unmount_test_clean(process);

    return ok;
}


static int
nxt_isolation_unmount_test_child(void *data)
{
    int                            ret, lock_fd;
    char                           dir[256];
    u_char                         rootfs[288], other[288], path[320];
    u_char                         theirs[320], skip[320], nothing[288];
    nxt_mp_t                       *mp;
    nxt_log_t                      log;
    nxt_task_t                     task;
    nxt_uint_t                     i, failed;
    const char                     *what;
    nxt_process_t                  process;
    nxt_fs_mount_t                 *mnt;
    nxt_isolation_mount_dst_ctx_t  *ctx;

    ctx = data;

    (void) nxt_sprintf((u_char *) dir, (u_char *) dir + sizeof(dir),
                       "%s/nxt_isolation_unmount_test.XXXXXX%Z", ctx->tmpdir);

    if (mkdtemp(dir) == NULL) {
        nxt_log_alert(ctx->log, "unmount test: mkdtemp(\"%s\") failed %E",
                      dir, nxt_errno);
        return 1;
    }

    (void) nxt_sprintf(rootfs, rootfs + sizeof(rootfs), "%s/r%Z", dir);
    (void) nxt_sprintf(other, other + sizeof(other), "%s/other%Z", dir);
    (void) nxt_sprintf(theirs, theirs + sizeof(theirs), "%s/other/x%Z", dir);
    (void) nxt_sprintf(skip, skip + sizeof(skip), "%s/r/skip%Z", dir);
    (void) nxt_sprintf(path, path + sizeof(path), "%s/r/link%Z", dir);
    (void) nxt_sprintf(nothing, nothing + sizeof(nothing), "%s/nothing%Z",
                       dir);

    log.level = NXT_LOG_WARN;
    log.ident = 0;
    log.handler = nxt_isolation_mount_dst_test_log_handler;
    log.ctx_handler = NULL;
    log.ctx = ctx;

    nxt_memzero(&task, sizeof(task));
    task.thread = nxt_thread();
    task.log = &log;
    task.thread->log = &log;

    nxt_memzero(&process, sizeof(process));
    process.name = "unmount test";
    process.isolation.rootfs = rootfs;

    ret = 1;
    what = "setup";

    mp = nxt_mp_create(1024, 128, 256, 32);

    if (mp == NULL
        || mkdir((char *) rootfs, 0755) != 0
        || mkdir((char *) skip, 0755) != 0
        || mkdir((char *) other, 0755) != 0
        || mkdir((char *) theirs, 0755) != 0
        || symlink((char *) other, (char *) path) != 0)
    {
        goto done;
    }

    /* Mounts of someone else, which unitd must not unmount. */

    if (nxt_isolation_unmount_test_mount(&task, theirs) != NXT_OK
        || nxt_isolation_unmount_test_mount(&task, skip) != NXT_OK)
    {
        ret = NXT_UNMOUNT_TEST_SKIPPED;
        goto done;
    }

    /*
     * The unmount in the main process.  The prototype mounts no language
     * dependency that is turned off, here "off", and no host path that is
     * not there, here "skip".  The unmount leaves the mount of someone else
     * at "skip", and does not go through a symlink of the rootfs, where the
     * prototype mounted nothing.
     */

    what = "the unmount";

    process.isolation.mounts = nxt_array_create(mp, 8, sizeof(nxt_fs_mount_t));

    if (process.isolation.mounts == NULL
        || nxt_isolation_unmount_test_add(&process, mp, "lib", NULL) == NULL
        || nxt_isolation_unmount_test_add(&process, mp, "tmp", NULL) == NULL
        || nxt_isolation_unmount_test_add(&process, mp, "lib/site", NULL)
           == NULL
        || nxt_isolation_unmount_test_add(&process, mp, "skip", nothing)
           == NULL)
    {
        goto done;
    }

    mnt = nxt_isolation_unmount_test_add(&process, mp, "off", NULL);
    if (mnt == NULL) {
        goto done;
    }

    mnt->deps = 1;

    if (!nxt_isolation_test_check_mounts(&task, &process)
        || !nxt_isolation_unmount_test_start(&task, &process)
        || nxt_isolation_unmount_test_count(&process) != 4
        || nxt_isolation_unmount_test_mounted(mnt->dst)
        || nxt_isolation_unmount_test_add(&process, mp, "link/x", NULL)
           == NULL)
    {
        goto done;
    }

    nxt_isolation_test_unmount_all(&task, &process);

    /* "skip" and "link/x" are left, and both are mounts of someone else. */

    if (nxt_isolation_unmount_test_count(&process) != 2
        || !nxt_isolation_unmount_test_mounted(skip)
        || !nxt_isolation_unmount_test_mounted(theirs))
    {
        goto done;
    }

    /*
     * A start that fails unmounts what it mounted, and no other directory:
     * not that of a host path that is not there.
     */

    what = "the failed start";

    process.isolation.mounts = nxt_array_create(mp, 8, sizeof(nxt_fs_mount_t));

    if (process.isolation.mounts == NULL
        || nxt_isolation_unmount_test_add(&process, mp, "lib", NULL) == NULL
        || nxt_isolation_unmount_test_add(&process, mp, "skip", nothing)
           == NULL
        || nxt_isolation_unmount_test_add(&process, mp, "tmp", NULL) == NULL
        || nxt_isolation_unmount_test_add(&process, mp, "link/x", NULL)
           == NULL
        || nxt_isolation_prepare_rootfs(&task, &process) != NXT_ERROR
        || nxt_isolation_unmount_test_count(&process) != 2
        || !nxt_isolation_unmount_test_mounted(skip)
        || !nxt_isolation_unmount_test_mounted(theirs))
    {
        goto done;
    }

    process.isolation.mounts = nxt_array_create(mp, 8, sizeof(nxt_fs_mount_t));

    if (process.isolation.mounts == NULL
        || nxt_isolation_unmount_test_add(&process, mp, "lib", NULL) == NULL
        || nxt_isolation_unmount_test_add(&process, mp, "tmp", NULL) == NULL
        || nxt_isolation_unmount_test_add(&process, mp, "lib/site", NULL)
           == NULL)
    {
        goto done;
    }

    /* Someone else holds the lock: unitd says so and unmounts. */

    what = "the held lock";

    if (nxt_isolation_prepare_rootfs(&task, &process) != NXT_OK) {
        goto done;
    }

    lock_fd = open((char *) rootfs, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (lock_fd == -1 || flock(lock_fd, LOCK_EX) != 0) {
        goto done;
    }

    ctx->msg[0] = '\0';

    nxt_isolation_test_unmount_all(&task, &process);

    close(lock_fd);

    if (nxt_isolation_unmount_test_count(&process) != 0
        || strstr((char *) ctx->msg, "flock(rootfs ") == NULL)
    {
        goto done;
    }

    /* The restarts. */

    what = "the restarts";
    failed = 0;

    for (i = 0; i < NXT_UNMOUNT_TEST_ROUNDS; i++) {
        failed += !nxt_isolation_unmount_test_round(&task, &process,
                                                    (i % 40) * 10000);
    }

    nxt_log_error(NXT_LOG_NOTICE, ctx->log, "unmount test: %ui of %d "
                  "restarts lost a mount or failed", failed,
                  NXT_UNMOUNT_TEST_ROUNDS);

    /*
     * Either process can be stopped for longer than the other one waits for
     * the lock, so a small number of restarts can fail.
     */

    if (failed > NXT_UNMOUNT_TEST_ROUNDS / 50) {
        goto done;
    }

    ret = 0;

done:

    if (ret == 1) {
        nxt_log_alert(ctx->log, "unmount test failed: %s", what);
    }

    if (mp != NULL && process.isolation.mounts != NULL) {
        nxt_isolation_unmount_test_clean(&process);
    }

    /* The mounts of someone else. */

    if (nxt_isolation_unmount_test_mounted(skip)) {
        nxt_fs_unmount(skip);
    }

    if (nxt_isolation_unmount_test_mounted(theirs)) {
        nxt_fs_unmount(theirs);
    }

    (void) nftw(dir, nxt_isolation_mount_dst_test_remove, 16,
                FTW_DEPTH | FTW_PHYS | FTW_MOUNT);

    if (mp != NULL) {
        nxt_mp_destroy(mp);
    }

    return ret;
}

#endif


static int
nxt_isolation_mount_dst_test_child(void *data)
{
    int                            tmp_fd;
    char                           dir[256];
    nxt_int_t                      ret;
    nxt_isolation_mount_dst_ctx_t  *ctx;

    ctx = data;

    (void) nxt_sprintf((u_char *) dir, (u_char *) dir + sizeof(dir),
                       "%s/nxt_isolation_mount_dst_test.XXXXXX%Z",
                       ctx->tmpdir);

    if (mkdtemp(dir) == NULL) {
        nxt_log_alert(ctx->log, "mount dst test: mkdtemp(\"%s\") failed %E",
                      dir, nxt_errno);
        return 1;
    }

    tmp_fd = open(dir, O_RDONLY | O_DIRECTORY | O_CLOEXEC);

    if (tmp_fd == -1) {
        nxt_log_alert(ctx->log, "mount dst test: open(\"%s\") failed %E",
                      dir, nxt_errno);
        ret = NXT_ERROR;

    } else {
        ret = nxt_isolation_mount_dst_test_run(ctx, tmp_fd);
        close(tmp_fd);
    }

    (void) nftw(dir, nxt_isolation_mount_dst_test_remove, 16,
                FTW_DEPTH | FTW_PHYS);

    return (ret == NXT_OK) ? 0 : 1;
}


#if (NXT_HAVE_OPENAT2)

static nxt_bool_t
nxt_isolation_mount_dst_test_have_openat2(void)
{
    int              fd;
    struct open_how  how;

    nxt_memzero(&how, sizeof(how));
    how.flags = O_PATH | O_DIRECTORY | O_CLOEXEC;
    how.resolve = RESOLVE_BENEATH | RESOLVE_NO_MAGICLINKS;

    fd = syscall(SYS_openat2, AT_FDCWD, ".", &how, sizeof(how));
    if (fd == -1) {
        return 0;
    }

    close(fd);

    return 1;
}

#endif


#if (NXT_HAVE_CLONE_NEWNS)

/*
 * The main process asks for no mount namespace when no host path of the
 * mounts exists.  Then a path appears before the prototype mounts.  A mount
 * would stay on the host, so the prototype must make none, and start.
 */

static int
nxt_isolation_late_path_test_child(void *data)
{
    char                           dir[256];
    u_char                         rootfs[288], src[288], dst[320];
    nxt_mp_t                       *mp;
    nxt_log_t                      log;
    nxt_int_t                      ret;
    nxt_task_t                     task;
    nxt_bool_t                     made, has_mounts;
    struct stat                    st;
    nxt_process_t                  process;
    nxt_fs_mount_t                 *mnt;
    nxt_isolation_mount_dst_ctx_t  *ctx;

    ctx = data;

    (void) nxt_sprintf((u_char *) dir, (u_char *) dir + sizeof(dir),
                       "%s/nxt_isolation_late_path_test.XXXXXX%Z",
                       ctx->tmpdir);

    if (mkdtemp(dir) == NULL) {
        nxt_log_alert(ctx->log, "late path test: mkdtemp(\"%s\") failed %E",
                      dir, nxt_errno);
        return 1;
    }

    (void) nxt_sprintf(rootfs, rootfs + sizeof(rootfs), "%s/r%Z", dir);
    (void) nxt_sprintf(src, src + sizeof(src), "%s/src%Z", dir);
    (void) nxt_sprintf(dst, dst + sizeof(dst), "%s/r/lib%Z", dir);

    log.level = NXT_LOG_WARN;
    log.ident = 0;
    log.handler = nxt_isolation_mount_dst_test_log_handler;
    log.ctx_handler = NULL;
    log.ctx = ctx;

    nxt_memzero(&task, sizeof(task));
    task.thread = nxt_thread();
    task.log = &log;

    nxt_memzero(&process, sizeof(process));
    process.name = "late path test";
    process.isolation.rootfs = rootfs;

    ret = NXT_ERROR;
    made = 1;
    has_mounts = 1;

    mp = nxt_mp_create(1024, 128, 256, 32);

    if (mp != NULL && mkdir((char *) rootfs, 0755) == 0) {
        process.isolation.mounts = nxt_array_create(mp, 1,
                                                    sizeof(nxt_fs_mount_t));
        if (process.isolation.mounts != NULL) {
            mnt = nxt_array_zero_add(process.isolation.mounts);

            if (mnt != NULL) {
                mnt->src = src;
                mnt->dst = dst;
                mnt->name = src;
                mnt->type = NXT_FS_BIND;

                has_mounts = nxt_isolation_test_check_mounts(&task, &process);

                if (mkdir((char *) src, 0755) == 0) {
                    ret = nxt_isolation_prepare_rootfs(&task, &process);
                }

                /* The walk of the mount makes the destination. */
                made = (stat((char *) dst, &st) == 0);

                if (made) {
                    (void) umount2((char *) dst, MNT_DETACH);
                }
            }
        }
    }

    if (mp != NULL) {
        nxt_mp_destroy(mp);
    }

    (void) nftw(dir, nxt_isolation_mount_dst_test_remove, 16,
                FTW_DEPTH | FTW_PHYS);

    if (ret != NXT_OK
        || made
        || has_mounts
        || strstr((char *) ctx->msg, "host path not found") == NULL)
    {
        nxt_log_alert(ctx->log, "late path test: result %d, destination %s, "
                      "the log is \"%s\"", (int) ret,
                      made ? "made" : "not made", ctx->msg);
        return 1;
    }

    return 0;
}

#endif


nxt_int_t
nxt_isolation_mount_dst_test(nxt_thread_t *thr)
{
    nxt_uint_t                     i, fallback;
    nxt_isolation_mount_dst_ctx_t  ctx;

    nxt_thread_time_update(thr);

    nxt_memzero(&ctx, sizeof(ctx));

    ctx.log = thr->log;

    ctx.tmpdir = getenv("TMPDIR");
    if (ctx.tmpdir == NULL || ctx.tmpdir[0] != '/') {
        ctx.tmpdir = "/tmp";
    }

#if (NXT_HAVE_OPENAT2)
    ctx.have_openat2 = nxt_isolation_mount_dst_test_have_openat2();
#endif

    if (!ctx.have_openat2) {
        nxt_log_error(NXT_LOG_NOTICE, thr->log, "mount dst test: openat2() "
                      "is not available, both runs take the fallback");
    }

    for (fallback = 0; fallback <= 1; fallback++) {
        for (i = 0; i < nxt_nitems(nxt_mount_dst_cases); i++) {
            ctx.tc = &nxt_mount_dst_cases[i];
            ctx.fallback = fallback;

            if (nxt_test_in_child(thr, ctx.tc->name,
                                  nxt_isolation_mount_dst_test_child, &ctx)
                != 0)
            {
                nxt_log_alert(thr->log, "mount dst test: \"%s\" failed "
                              "with the %s branch", ctx.tc->name,
                              fallback ? "fallback" : "default");
                return NXT_ERROR;
            }
        }
    }

#if !(NXT_HAVE_CLONE_NEWNS)
    ctx.msg[0] = '\0';

    switch (nxt_test_in_child(thr, "unmount without mount namespaces",
                              nxt_isolation_unmount_test_child, &ctx))
    {
    case 0:
        break;

    case NXT_UNMOUNT_TEST_SKIPPED:
        nxt_log_error(NXT_LOG_NOTICE, thr->log, "unmount test skipped: "
                      "cannot mount");
        break;

    default:
        return NXT_ERROR;
    }
#endif

#if (NXT_HAVE_CLONE_NEWNS)
    ctx.msg[0] = '\0';

    if (nxt_test_in_child(thr, "late host path",
                          nxt_isolation_late_path_test_child, &ctx)
        != 0)
    {
        return NXT_ERROR;
    }
#endif

    nxt_log_error(NXT_LOG_NOTICE, thr->log, "mount destination test passed");

    return NXT_OK;
}
