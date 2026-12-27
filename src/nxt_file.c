
/*
 * Copyright (C) Igor Sysoev
 * Copyright (C) NGINX, Inc.
 */

#include <nxt_main.h>


nxt_int_t
nxt_file_open(nxt_task_t *task, nxt_file_t *file, nxt_uint_t mode,
    nxt_uint_t create, nxt_file_access_t access)
{
#ifdef __CYGWIN__
    mode |= O_BINARY;
#endif

    /* O_NONBLOCK is to prevent blocking on FIFOs, special devices, etc. */
    mode |= (O_NONBLOCK | create | NXT_FILE_CLOEXEC);

    file->fd = open((char *) file->name, mode, access);

    file->error = (file->fd == -1) ? nxt_errno : 0;

#if !(defined O_CLOEXEC)
    if (file->fd != -1 && nxt_fd_cloexec(task, file->fd) != NXT_OK) {
        file->error = nxt_errno;
        (void) close(file->fd);
        file->fd = -1;
    }
#endif

#if (NXT_DEBUG)
    nxt_thread_time_update(task->thread);
#endif

    nxt_debug(task, "open(\"%FN\", 0x%uXi, 0x%uXi): %FD err:%d",
              file->name, mode, access, file->fd, file->error);

    if (file->fd != -1) {
        return NXT_OK;
    }

    if (file->log_level != 0) {
        nxt_log(task, file->log_level, "open(\"%FN\") failed %E",
                file->name, file->error);
    }

    return NXT_ERROR;
}


#if (NXT_HAVE_OPENAT2)

nxt_int_t
nxt_file_openat2(nxt_task_t *task, nxt_file_t *file, nxt_uint_t mode,
    nxt_uint_t create, nxt_file_access_t access, nxt_fd_t dfd,
    nxt_uint_t resolve)
{
    struct open_how  how;

    nxt_memzero(&how, sizeof(how));

    /* O_NONBLOCK is to prevent blocking on FIFOs, special devices, etc. */
    mode |= (O_NONBLOCK | create | NXT_FILE_CLOEXEC);

    how.flags = mode;
    how.mode = access;
    how.resolve = resolve;

    file->fd = syscall(SYS_openat2, dfd, file->name, &how, sizeof(how));

    file->error = (file->fd == -1) ? nxt_errno : 0;

#if !(defined O_CLOEXEC)
    if (file->fd != -1 && nxt_fd_cloexec(task, file->fd) != NXT_OK) {
        file->error = nxt_errno;
        (void) close(file->fd);
        file->fd = -1;
    }
#endif

#if (NXT_DEBUG)
    nxt_thread_time_update(task->thread);
#endif

    nxt_debug(task, "openat2(%FD, \"%FN\"): %FD err:%d", dfd, file->name,
              file->fd, file->error);

    if (file->fd != -1) {
        return NXT_OK;
    }

    if (file->log_level != 0) {
        nxt_log(task, file->log_level, "openat2(%FD, \"%FN\") failed %E", dfd,
                file->name, file->error);
    }

    return NXT_ERROR;
}

#endif


void
nxt_file_close(nxt_task_t *task, nxt_file_t *file)
{
    nxt_debug(task, "close(%FD)", file->fd);

    if (close(file->fd) != 0) {
        nxt_alert(task, "close(%FD, \"%FN\") failed %E",
                  file->fd, file->name, nxt_errno);
    }
}


ssize_t
nxt_file_write(nxt_file_t *file, const u_char *buf, size_t size,
    nxt_off_t offset)
{
    ssize_t  n;

    nxt_thread_debug(thr);

    n = pwrite(file->fd, buf, size, offset);

    file->error = (n < 0) ? nxt_errno : 0;

    nxt_thread_time_debug_update(thr);

    nxt_log_debug(thr->log, "pwrite(%FD, %p, %uz, %O): %z",
                  file->fd, buf, size, offset, n);

    if (nxt_fast_path(n >= 0)) {
        return n;
    }

    nxt_thread_log_alert("pwrite(%FD, \"%FN\", %p, %uz, %O) failed %E",
                         file->fd, file->name, buf, size,
                         offset, file->error);

    return NXT_ERROR;
}


ssize_t
nxt_file_read(nxt_file_t *file, u_char *buf, size_t size, nxt_off_t offset)
{
    ssize_t  n;

    nxt_thread_debug(thr);

    n = pread(file->fd, buf, size, offset);

    file->error = (n <= 0) ? nxt_errno : 0;

    nxt_thread_time_debug_update(thr);

    nxt_log_debug(thr->log, "pread(%FD, %p, %uz, %O): %z",
                  file->fd, buf, size, offset, n);

    if (nxt_fast_path(n >= 0)) {
        return n;
    }

    nxt_thread_log_alert("pread(%FD, \"%FN\", %p, %uz, %O) failed %E",
                         file->fd, file->name, buf, size,
                         offset, file->error);

    return NXT_ERROR;
}


#if (NXT_HAVE_READAHEAD)

/* FreeBSD 8.0 fcntl(F_READAHEAD, size) enables read ahead up to the size. */

void
nxt_file_read_ahead(nxt_file_t *file, nxt_off_t offset, size_t size)
{
    int     ret;
    u_char  buf;

    ret = fcntl(file->fd, F_READAHEAD, (int) size);

    nxt_thread_log_debug("fcntl(%FD, F_READAHEAD, %uz): %d",
                         file->fd, size, ret);

    if (nxt_fast_path(ret != -1)) {
        (void) nxt_file_read(file, &buf, 1, offset);
        return;
    }

    nxt_thread_log_alert("fcntl(%FD, \"%FN\", F_READAHEAD, %uz) failed %E",
                         file->fd, file->name, size, nxt_errno);
}

#elif (NXT_HAVE_POSIX_FADVISE)

/*
 * POSIX_FADV_SEQUENTIAL
 *   Linux doubles the default readahead window size of a backing device
 *   which is usually 128K.
 *
 *   FreeBSD does nothing.
 *
 * POSIX_FADV_WILLNEED
 *   Linux preloads synchronously up to 2M of specified file region in
 *   the kernel page cache.  Linux-specific readahead(2) syscall does
 *   the same.  Both operations are blocking despite posix_fadvise(2)
 *   claims the opposite.
 *
 *   FreeBSD does nothing.
 */

void
nxt_file_read_ahead(nxt_file_t *file, nxt_off_t offset, size_t size)
{
    nxt_err_t  err;

    err = posix_fadvise(file->fd, offset, size, POSIX_FADV_WILLNEED);

    nxt_thread_log_debug("posix_fadvise(%FD, \"%FN\", %O, %uz, %d): %d",
                         file->fd, file->name, offset, size,
                         POSIX_FADV_WILLNEED, err);

    if (nxt_fast_path(err == 0)) {
        return;
    }

    nxt_thread_log_alert("posix_fadvise(%FD, \"%FN\", %O, %uz, %d) failed %E",
                         file->fd, file->name, offset, size,
                         POSIX_FADV_WILLNEED, err);
}

#elif (NXT_HAVE_RDAHEAD)

/* MacOSX fcntl(F_RDAHEAD). */

void
nxt_file_read_ahead(nxt_file_t *file, nxt_off_t offset, size_t size)
{
    int     ret;
    u_char  buf;

    ret = fcntl(file->fd, F_RDAHEAD, 1);

    nxt_thread_log_debug("fcntl(%FD, F_RDAHEAD, 1): %d", file->fd, ret);

    if (nxt_fast_path(ret != -1)) {
        (void) nxt_file_read(file, &buf, 1, offset);
        return;
    }

    nxt_thread_log_alert("fcntl(%FD, \"%FN\", F_RDAHEAD, 1) failed %E",
                         file->fd, file->name, nxt_errno);
}

#else

void
nxt_file_read_ahead(nxt_file_t *file, nxt_off_t offset, size_t size)
{
    u_char  buf;

    (void) nxt_file_read(file, &buf, 1, offset);
}

#endif


nxt_int_t
nxt_file_info(nxt_file_t *file, nxt_file_info_t *fi)
{
    int  n;

    if (file->fd == NXT_FILE_INVALID) {
        n = stat((char *) file->name, fi);

        file->error = (n != 0) ? nxt_errno : 0;

        nxt_thread_log_debug("stat(\"%FN)\": %d", file->name, n);

        if (n == 0) {
            return NXT_OK;
        }

        if (file->log_level != 0) {
            nxt_thread_log_error(file->log_level, "stat(\"%FN\") failed %E",
                                 file->name, file->error);
        }

        return NXT_ERROR;

    } else {
        n = fstat(file->fd, fi);

        file->error = (n != 0) ? nxt_errno : 0;

        nxt_thread_log_debug("fstat(%FD): %d", file->fd, n);

        if (n == 0) {
            return NXT_OK;
        }

        /* Use NXT_LOG_ALERT because fstat() error on open file is strange. */

        nxt_thread_log_alert("fstat(%FD, \"%FN\") failed %E",
                             file->fd, file->name, file->error);

        return NXT_ERROR;
    }
}


nxt_int_t
nxt_file_delete(nxt_file_name_t *name)
{
    nxt_thread_log_debug("unlink(\"%FN\")", name);

    if (nxt_fast_path(unlink((char *) name) == 0)) {
        return NXT_OK;
    }

    nxt_thread_log_alert("unlink(\"%FN\") failed %E", name, nxt_errno);

    return NXT_ERROR;
}


/*
 * Resolves the user and group names with the reentrant calls.  An id stays
 * -1 when its name is NULL.  The buffer grows on ERANGE, up to 1M.
 */

#define NXT_FILE_OWNER_BUF_MAX  (1024 * 1024)


nxt_int_t
nxt_file_owner_ids(const char *owner, const char *group, uid_t *uid,
    gid_t *gid)
{
    int            err;
    long           size;
    char           *buf;
    struct group   grp, *gr;
    struct passwd  pwd, *pw;

    *uid = (uid_t) -1;
    *gid = (gid_t) -1;

    if (owner != NULL) {
        /* sysconf() returns -1 when the system has no limit. */
        size = sysconf(_SC_GETPW_R_SIZE_MAX);
        if (size <= 0) {
            size = 16384;
        }

        for ( ;; ) {
            buf = nxt_malloc(size);
            if (buf == NULL) {
                return NXT_ERROR;
            }

            err = getpwnam_r(owner, &pwd, buf, size, &pw);
            if (err != ERANGE || size >= NXT_FILE_OWNER_BUF_MAX) {
                break;
            }

            nxt_free(buf);
            size *= 2;
        }

        if (pw == NULL) {
            nxt_thread_log_alert("getpwnam_r(\"%s\", ...) failed %E %s",
                                 owner, err,
                                 err == 0 ? "(User not found)" : "");
            nxt_free(buf);
            return NXT_ERROR;
        }

        *uid = pwd.pw_uid;

        nxt_free(buf);
    }

    if (group != NULL) {
        size = sysconf(_SC_GETGR_R_SIZE_MAX);
        if (size <= 0) {
            size = 16384;
        }

        for ( ;; ) {
            buf = nxt_malloc(size);
            if (buf == NULL) {
                return NXT_ERROR;
            }

            err = getgrnam_r(group, &grp, buf, size, &gr);
            if (err != ERANGE || size >= NXT_FILE_OWNER_BUF_MAX) {
                break;
            }

            nxt_free(buf);
            size *= 2;
        }

        if (gr == NULL) {
            nxt_thread_log_alert("getgrnam_r(\"%s\", ...) failed %E %s",
                                 group, err,
                                 err == 0 ? "(Group not found)" : "");
            nxt_free(buf);
            return NXT_ERROR;
        }

        *gid = grp.gr_gid;

        nxt_free(buf);
    }

    return NXT_OK;
}


#if (NXT_HAVE_UNIX_DOMAIN)

#if defined(O_PATH)
#define NXT_FILE_DIR_FLAGS  (O_PATH | O_DIRECTORY | O_CLOEXEC)
#elif defined(O_SEARCH)
#define NXT_FILE_DIR_FLAGS  (O_SEARCH | O_DIRECTORY | O_CLOEXEC)
#else
#define NXT_FILE_DIR_FLAGS  (O_RDONLY | O_DIRECTORY | O_CLOEXEC)
#endif

#define NXT_FILE_BIND_SUFFIX  ".unit-bind"


static nxt_int_t nxt_file_socket_bind_staged(nxt_fd_t s, const char *path,
    nxt_file_access_t access, uid_t uid, gid_t gid);


/*
 * Binds a Unix socket to the path in "sa" and gives the file the mode "access"
 * and the owner "uid" and "gid".  An id of -1 stays unchanged.
 *
 * A user who can write to the directory of the path can replace the file at
 * any time, so the mode and the owner of a file in it are never changed.  If
 * there is something to change, the socket is made in a new directory that
 * only this process can write to, and the file is moved to the path when it
 * is ready.
 *
 * Without an owner to set, the socket is first bound to the path: umask() is
 * usually enough to give the mode.  A default ACL of the directory can take
 * permissions away from it.  Then the file is removed and NXT_DECLINED is
 * returned; the caller has to call again with a new socket and "staged" set.
 *
 * On NXT_ERROR, errno tells why the socket has no file.
 */

nxt_int_t
nxt_file_socket_bind(nxt_fd_t s, const struct sockaddr *sa, socklen_t socklen,
    nxt_file_access_t access, uid_t uid, gid_t gid, nxt_bool_t staged)
{
    int          ret;
    mode_t       mask;
    nxt_err_t    err;
    const char   *path;
    struct stat  st;

    path = ((const struct sockaddr_un *) sa)->sun_path;

    if (staged || uid != (uid_t) -1 || gid != (gid_t) -1) {
        return nxt_file_socket_bind_staged(s, path, access, uid, gid);
    }

    mask = umask(~access & 0777);

    ret = bind(s, sa, socklen);
    err = nxt_errno;

    (void) umask(mask);

    if (ret != 0) {
        nxt_set_errno(err);
        return NXT_ERROR;
    }

    if (lstat(path, &st) == 0 && S_ISSOCK(st.st_mode)) {
        if ((st.st_mode & 0777) == access) {
            return NXT_OK;
        }

        (void) unlink(path);
    }

    return NXT_DECLINED;
}


static nxt_int_t
nxt_file_socket_bind_staged(nxt_fd_t s, const char *path,
    nxt_file_access_t access, uid_t uid, gid_t gid)
{
    int                 parent, dir, cwd, ret;
    char                dirname[sizeof(((struct sockaddr_un *) 0)->sun_path)];
    char                tmp[sizeof(dirname) + sizeof(NXT_FILE_BIND_SUFFIX)];
    mode_t              mask;
    nxt_int_t           rc;
    nxt_err_t           err;
    nxt_bool_t          chown_file;
    const char          *base, *slash;
    struct stat         st;
    struct sockaddr_un  un;

    slash = strrchr(path, '/');

    if (slash == NULL) {
        base = path;
        (void) strcpy(dirname, ".");

    } else {
        base = slash + 1;
        (void) nxt_sprintf((u_char *) dirname,
                           (u_char *) dirname + sizeof(dirname), "%*s%Z",
                           (size_t) (slash == path ? 1 : slash - path), path);
    }

    (void) nxt_sprintf((u_char *) tmp, (u_char *) tmp + sizeof(tmp),
                       "%s" NXT_FILE_BIND_SUFFIX "%Z", base);

    rc = NXT_ERROR;
    dir = -1;
    cwd = -1;

    parent = open(dirname, NXT_FILE_DIR_FLAGS);
    if (parent == -1) {
        return NXT_ERROR;
    }

    /* A directory that an earlier start left is used again. */

    if (mkdirat(parent, tmp, 0700) != 0 && nxt_errno != NXT_EEXIST) {
        err = nxt_errno;
        nxt_thread_log_alert("mkdir(\"%s/%s\") failed %E", dirname, tmp, err);
        goto close_parent;
    }

    dir = openat(parent, tmp, NXT_FILE_DIR_FLAGS | O_NOFOLLOW);
    if (dir == -1) {
        err = nxt_errno;
        nxt_thread_log_alert("open(\"%s/%s\") failed %E", dirname, tmp, err);
        goto remove;
    }

    /* The user who can write to "parent" can put another directory here. */

    if (fstat(dir, &st) != 0 || st.st_uid != geteuid()
        || (st.st_mode & 077) != 0)
    {
        err = NXT_EACCES;
        nxt_thread_log_alert("\"%s/%s\" is not a private directory of this "
                             "process", dirname, tmp);
        goto remove;
    }

    chown_file = (uid != (uid_t) -1 || gid != (gid_t) -1);

    /* Without an owner to set, an existing file is not replaced. */

    if (!chown_file && fstatat(parent, base, &st, AT_SYMLINK_NOFOLLOW) == 0) {
        err = NXT_EADDRINUSE;
        goto remove;
    }

    (void) unlinkat(dir, base, 0);

    /*
     * The path of the directory is not safe to use, and a descriptor of it
     * can be named in bind() only through /proc on Linux.  So the socket is
     * bound with a relative name.
     */

    cwd = open(".", NXT_FILE_DIR_FLAGS);
    if (cwd == -1 || fchdir(dir) != 0) {
        err = nxt_errno;
        nxt_thread_log_alert("fchdir(\"%s/%s\") failed %E", dirname, tmp, err);
        goto remove;
    }

    nxt_memzero(&un, sizeof(struct sockaddr_un));
    un.sun_family = AF_UNIX;
    (void) strcpy(un.sun_path, base);

    mask = umask(~access & 0777);

    ret = bind(s, (struct sockaddr *) &un,
               offsetof(struct sockaddr_un, sun_path) + strlen(base) + 1);
    err = nxt_errno;

    (void) umask(mask);

    if (fchdir(cwd) != 0) {
        nxt_thread_log_alert("fchdir() back failed %E", nxt_errno);
    }

    if (ret != 0) {
        goto remove;
    }

    /*
     * The mode goes first: root without CAP_FOWNER cannot change the mode
     * of a file that it has given away.  As before, a mode that cannot be
     * set is not fatal.
     */

    if (fstatat(dir, base, &st, AT_SYMLINK_NOFOLLOW) != 0) {
        err = nxt_errno;
        nxt_thread_log_alert("stat(\"%s\") failed %E", path, err);
        goto remove;
    }

    if ((st.st_mode & 0777) != access && fchmodat(dir, base, access, 0) != 0) {
        nxt_thread_log_alert("chmod(\"%s\") failed %E", path, nxt_errno);
    }

    if (chown_file
        && fchownat(dir, base, uid, gid, AT_SYMLINK_NOFOLLOW) != 0)
    {
        err = nxt_errno;
        nxt_thread_log_alert("chown(\"%s\", %l, %l) failed %E", path,
                             uid != (uid_t) -1 ? (long) uid : -1,
                             gid != (gid_t) -1 ? (long) gid : -1, err);
        goto remove;
    }

    /*
     * linkat() does not replace a file, but Linux can refuse a link to a file
     * of another user, so rename() is used after chown().  It is also used
     * where a socket cannot have a second name.
     */

    if (!chown_file) {
        if (linkat(dir, base, parent, base, 0) == 0) {
            rc = NXT_OK;
            goto remove;
        }

        err = nxt_errno;

        if (err == NXT_EEXIST
            || fstatat(parent, base, &st, AT_SYMLINK_NOFOLLOW) == 0)
        {
            err = NXT_EADDRINUSE;
            goto remove;
        }
    }

    if (renameat(dir, base, parent, base) == 0) {
        rc = NXT_OK;

    } else {
        err = nxt_errno;
        nxt_thread_log_alert("rename(\"%s/%s/%s\", \"%s\") failed %E",
                             dirname, tmp, base, path, err);
    }

remove:

    if (dir != -1) {
        (void) unlinkat(dir, base, 0);
        (void) close(dir);
    }

    (void) unlinkat(parent, tmp, AT_REMOVEDIR);

    if (cwd != -1) {
        (void) close(cwd);
    }

close_parent:

    (void) close(parent);

    if (rc != NXT_OK) {
        nxt_set_errno(err);
    }

    return rc;
}

#endif


nxt_int_t
nxt_file_rename(nxt_file_name_t *old_name, nxt_file_name_t *new_name)
{
    int  ret;

    nxt_thread_log_debug("rename(\"%FN\", \"%FN\")", old_name, new_name);

    ret = rename((char *) old_name, (char *) new_name);
    if (nxt_fast_path(ret == 0)) {
        return NXT_OK;
    }

    nxt_thread_log_alert("rename(\"%FN\", \"%FN\") failed %E",
                         old_name, new_name, nxt_errno);

    return NXT_ERROR;
}


/*
 * The errors of a file system that cannot flush a descriptor in the asked
 * way.  ENOTSUP and EOPNOTSUPP are one value on Linux and FreeBSD, and two
 * values on macOS.
 */
static nxt_bool_t
nxt_file_sync_unsupported(nxt_err_t err)
{
    switch (err) {

    case NXT_EINVAL:
    case NXT_EOPNOTSUPP:
#if (ENOTSUP != EOPNOTSUPP)
    case ENOTSUP:
#endif
    case ENOTTY:
        return 1;

    default:
        return 0;
    }
}


#if defined(F_FULLFSYNC)

/*
 * Runs a macOS flush command.  EINTR repeats the call.  If the file system
 * does not support the command, for example an SMB mount with ENOTSUP,
 * fsync() does the flush and its result counts.  Any other error, such as
 * EIO, is the result: the flush failed.
 */
static int
nxt_file_fcntl_sync(nxt_fd_t fd, int cmd)
{
    nxt_err_t  err;

    for ( ;; ) {
        if (fcntl(fd, cmd) == 0) {
            return 0;
        }

        err = nxt_errno;

        if (err != NXT_EINTR) {
            break;
        }
    }

    if (nxt_file_sync_unsupported(err)) {
        return fsync(fd);
    }

    /* errno still holds the error of fcntl(). */
    return -1;
}

#endif


/*
 * On macOS, fsync(2) sends the data to the drive, but the drive can keep it
 * in its cache, so a power loss can still lose it.  F_FULLFSYNC also
 * flushes the cache of the drive, and it waits for the whole queue of the
 * device.  F_BARRIERFSYNC only orders the data before any later write to
 * the device.  So a file gets the barrier, and the directory gets the full
 * flush after the rename.  That one full flush makes the data and the
 * rename durable.  Without barrier support fsync() takes the place of the
 * barrier, and only the later full flush orders the data, as before.
 * Elsewhere both are fsync().
 */
static int
nxt_file_fsync(nxt_fd_t fd, nxt_bool_t full)
{
#if defined(F_FULLFSYNC)
#if defined(F_BARRIERFSYNC)
    if (!full) {
        return nxt_file_fcntl_sync(fd, F_BARRIERFSYNC);
    }
#endif
    return nxt_file_fcntl_sync(fd, F_FULLFSYNC);
#else
    return fsync(fd);
#endif
}


nxt_int_t
nxt_file_sync(nxt_task_t *task, nxt_file_t *file)
{
    nxt_debug(task, "fsync(%FD, \"%FN\")", file->fd, file->name);

    if (nxt_fast_path(nxt_file_fsync(file->fd, 0) == 0)) {
        return NXT_OK;
    }

    file->error = nxt_errno;

    nxt_alert(task, "fsync(%FD, \"%FN\") failed %E",
              file->fd, file->name, file->error);

    return NXT_ERROR;
}


nxt_int_t
nxt_file_dir_sync(nxt_task_t *task, nxt_file_name_t *name)
{
    int        fd;
    nxt_int_t  ret;
    nxt_err_t  err;

    fd = open((char *) name, O_RDONLY | NXT_FILE_DIR_SYNC_FLAGS);
    if (nxt_slow_path(fd == -1)) {
        nxt_alert(task, "open(\"%FN\", O_RDONLY) failed %E", name, nxt_errno);
        return NXT_ERROR;
    }

    nxt_debug(task, "fsync(%FD, \"%FN\") directory", fd, name);

    ret = NXT_OK;

    if (nxt_slow_path(nxt_file_fsync(fd, 1) != 0)) {
        err = nxt_errno;

        /*
         * Some file systems refuse to flush a directory descriptor at all;
         * the rename() has still happened, so this is not a store failure.
         */
        if (nxt_file_sync_unsupported(err)) {
            nxt_debug(task, "fsync(%FD, \"%FN\") directory unsupported %E",
                      fd, name, err);

        } else {
            nxt_alert(task, "fsync(%FD, \"%FN\") directory failed %E",
                      fd, name, err);
            ret = NXT_ERROR;
        }
    }

    nxt_fd_close(fd);

    return ret;
}


/*
 * ioctl(FIONBIO) sets a non-blocking mode using one syscall,
 * thereas fcntl(F_SETFL, O_NONBLOCK) needs to learn the current state
 * using fcntl(F_GETFL).
 *
 * ioctl() and fcntl() are syscalls at least in Linux 2.2, FreeBSD 2.x,
 * and Solaris 7.
 *
 * Linux 2.4 uses BKL for ioctl() and fcntl(F_SETFL).
 * Linux 2.6 does not use BKL.
 */

#if (NXT_HAVE_FIONBIO)

nxt_int_t
nxt_fd_nonblocking(nxt_task_t *task, nxt_fd_t fd)
{
    int  nb;

    nb = 1;

    if (nxt_fast_path(ioctl(fd, FIONBIO, &nb) != -1)) {
        return NXT_OK;
    }

    nxt_alert(task, "ioctl(%d, FIONBIO) failed %E", fd, nxt_errno);

    return NXT_ERROR;

}


nxt_int_t
nxt_fd_blocking(nxt_task_t *task, nxt_fd_t fd)
{
    int  nb;

    nb = 0;

    if (nxt_fast_path(ioctl(fd, FIONBIO, &nb) != -1)) {
        return NXT_OK;
    }

    nxt_alert(task, "ioctl(%d, !FIONBIO) failed %E", fd, nxt_errno);

    return NXT_ERROR;
}

#else /* !(NXT_HAVE_FIONBIO) */

nxt_int_t
nxt_fd_nonblocking(nxt_task_t *task, nxt_fd_t fd)
{
    int  flags;

    flags = fcntl(fd, F_GETFL);

    if (nxt_slow_path(flags == -1)) {
        nxt_alert(task, "fcntl(%d, F_GETFL) failed %E", fd, nxt_errno);
        return NXT_ERROR;
    }

    flags |= O_NONBLOCK;

    if (nxt_slow_path(fcntl(fd, F_SETFL, flags) == -1)) {
        nxt_alert(task, "fcntl(%d, F_SETFL, O_NONBLOCK) failed %E",
                  fd, nxt_errno);
        return NXT_ERROR;
    }

    return NXT_OK;
}


nxt_int_t
nxt_fd_blocking(nxt_task_t *task, nxt_fd_t fd)
{
    int  flags;

    flags = fcntl(fd, F_GETFL);

    if (nxt_slow_path(flags == -1)) {
        nxt_alert(task, "fcntl(%d, F_GETFL) failed %E", fd, nxt_errno);
        return NXT_ERROR;
    }

    flags &= O_NONBLOCK;

    if (nxt_slow_path(fcntl(fd, F_SETFL, flags) == -1)) {
        nxt_alert(task, "fcntl(%d, F_SETFL, !O_NONBLOCK) failed %E",
                  fd, nxt_errno);
        return NXT_ERROR;
    }

    return NXT_OK;
}

#endif /* NXT_HAVE_FIONBIO */


/*
 * Sets close-on-exec on a descriptor that was created without it.  Use the
 * O_CLOEXEC, SOCK_CLOEXEC or similar flag of the creating call where the
 * platform has one: then no other thread can fork() and exec() while the
 * descriptor is inheritable.
 */

nxt_int_t
nxt_fd_cloexec(nxt_task_t *task, nxt_fd_t fd)
{
    if (nxt_fast_path(fcntl(fd, F_SETFD, FD_CLOEXEC) != -1)) {
        return NXT_OK;
    }

    nxt_alert(task, "fcntl(%d, F_SETFD, FD_CLOEXEC) failed %E", fd, nxt_errno);

    return NXT_ERROR;
}


ssize_t
nxt_fd_write(nxt_fd_t fd, u_char *buf, size_t size)
{
    ssize_t    n;
    nxt_err_t  err;

    n = write(fd, buf, size);

    err = (n == -1) ? nxt_errno : 0;

    nxt_thread_log_debug("write(%FD, %p, %uz): %z", fd, buf, size, n);

    if (nxt_slow_path(n <= 0)) {
        nxt_thread_log_alert("write(%FD) failed %E", fd, err);
    }

    return n;
}


ssize_t
nxt_fd_read(nxt_fd_t fd, u_char *buf, size_t size)
{
    ssize_t    n;
    nxt_err_t  err;

    n = read(fd, buf, size);

    err = (n == -1) ? nxt_errno : 0;

    nxt_thread_log_debug("read(%FD, %p, %uz): %z", fd, buf, size, n);

    if (nxt_slow_path(n <= 0)) {

        if (err == NXT_EAGAIN) {
            return 0;
        }

        nxt_thread_log_alert("read(%FD) failed %E", fd, err);
    }

    return n;
}


void
nxt_fd_close(nxt_fd_t fd)
{
    nxt_thread_log_debug("close(%FD)", fd);

    if (nxt_slow_path(close(fd) != 0)) {
        nxt_thread_log_alert("close(%FD) failed %E", fd, nxt_errno);
    }
}


FILE *
nxt_file_fopen(nxt_task_t *task, const char *pathname, const char *mode)
{
    int   err;
    FILE  *fp;

#if (NXT_DEBUG)
    nxt_thread_time_update(task->thread);
#endif

    fp = fopen(pathname, mode);
    err = (fp == NULL) ? nxt_errno : 0;

    nxt_debug(task, "fopen(\"%s\", \"%s\"): fp:%p err:%d", pathname, mode, fp,
              err);

    if (nxt_fast_path(fp != NULL)) {
        return fp;
    }

    nxt_alert(task, "fopen(\"%s\") failed %E", pathname, err);

    return NULL;
}


void
nxt_file_fclose(nxt_task_t *task, FILE *fp)
{
    nxt_debug(task, "fclose(%p)", fp);

    if (nxt_slow_path(fclose(fp) == -1)) {
        nxt_alert(task, "fclose() failed %E", nxt_errno);
    }
}


/*
 * nxt_file_redirect() redirects the file to the fd descriptor.
 * Then the fd descriptor is closed -- on the failing paths as well, so that
 * the caller can hand the descriptor over unconditionally.
 *
 * dup2() clears close-on-exec on file->fd.  The flag is set again, so that
 * a log file that was reopened does not leak into an external application.
 */

nxt_int_t
nxt_file_redirect(nxt_file_t *file, nxt_fd_t fd)
{
    nxt_thread_log_debug("dup2(%FD, %FD, \"%FN\")", fd, file->fd, file->name);

    if (dup2(fd, file->fd) == -1) {
        nxt_thread_log_alert("dup2(%FD, %FD, \"%FN\") failed %E",
                             fd, file->fd, file->name, nxt_errno);

        /*
         * The descriptor is consumed whatever the outcome, as the comment
         * above states: callers hand it over and never close it on success,
         * so failing without closing it here leaked it instead.
         */
        (void) close(fd);

        return NXT_ERROR;
    }

    if (fcntl(file->fd, F_SETFD, FD_CLOEXEC) == -1) {
        nxt_thread_log_alert("fcntl(%FD, F_SETFD, FD_CLOEXEC, \"%FN\") "
                             "failed %E", file->fd, file->name, nxt_errno);
    }

    if (close(fd) != 0) {
        nxt_thread_log_alert("close(%FD, \"%FN\") failed %E",
                             fd, file->name, nxt_errno);
        return NXT_ERROR;
    }

    return NXT_OK;
}


/* nxt_file_stdout() redirects the stdout descriptor to the file. */

nxt_int_t
nxt_file_stdout(nxt_file_t *file)
{
    nxt_thread_log_debug("dup2(%FD, %FD, \"%FN\")",
                         file->fd, STDOUT_FILENO, file->name);

    if (dup2(file->fd, STDOUT_FILENO) != -1) {
        return NXT_OK;
    }

    nxt_thread_log_alert("dup2(%FD, %FD, \"%FN\") failed %E",
                         file->fd, STDOUT_FILENO, file->name, nxt_errno);

    return NXT_ERROR;
}


/* nxt_file_stderr() redirects the stderr descriptor to the file. */

nxt_int_t
nxt_file_stderr(nxt_file_t *file)
{
    nxt_thread_log_debug("dup2(%FD, %FD, \"%FN\")",
                         file->fd, STDERR_FILENO, file->name);

    if (dup2(file->fd, STDERR_FILENO) != -1) {
        return NXT_OK;
    }

    nxt_thread_log_alert("dup2(%FD, %FD, \"%FN\") failed %E",
                         file->fd, STDERR_FILENO, file->name, nxt_errno);

    return NXT_ERROR;
}


/*
 * A log can be a pipe, as "/dev/stderr" in a container.  Its descriptor is
 * non-blocking, so a record is lost when the pipe is full, and a write of an
 * application to its stderr fails with EAGAIN.  A larger pipe gives a slow
 * reader more time.  The memory is used only while the pipe holds data.
 *
 * Nothing depends on the result: the size stays if the log is not a pipe, or
 * if the system refuses a larger one.  A refusal is logged.
 */

#define NXT_FILE_PIPE_SIZE  (1024 * 1024)

void
nxt_file_pipe_grow(nxt_task_t *task, nxt_file_t *file)
{
#if defined(F_GETPIPE_SZ) && defined(F_SETPIPE_SZ)
    int  size;

    size = fcntl(file->fd, F_GETPIPE_SZ);

    if (size == -1 || size >= NXT_FILE_PIPE_SIZE) {
        return;
    }

    if (fcntl(file->fd, F_SETPIPE_SZ, NXT_FILE_PIPE_SIZE) == -1) {
        nxt_log(task, NXT_LOG_NOTICE, "the pipe of log \"%FN\" stays at %d "
                "bytes: fcntl(F_SETPIPE_SZ, %d) failed %E",
                file->name, size, NXT_FILE_PIPE_SIZE, nxt_errno);
    }
#endif
}


nxt_int_t
nxt_stderr_start(void)
{
    int  flags, fd;

    flags = fcntl(nxt_stderr, F_GETFL);

    if (flags != -1) {
        /*
         * If the stderr output of a multithreaded application is
         * redirected to a file:
         *    Linux, Solaris and MacOSX do not write atomically to the output;
         *    MacOSX besides adds zeroes to the output.
         * O_APPEND fixes this.
         */
        (void) fcntl(nxt_stderr, F_SETFL, flags | O_APPEND);

    } else {
        /*
         * The stderr descriptor is closed before application start.
         * Reserve the stderr descriptor for future use.  Errors are
         * ignored because anyway they could be written nowhere.
         */
        fd = open("/dev/null", O_WRONLY | O_APPEND);

        if (fd != -1) {
            (void) dup2(fd, nxt_stderr);

            if (fd != nxt_stderr) {
                (void) close(fd);
            }
        }
    }

    return flags;
}


nxt_int_t
nxt_pipe_create(nxt_task_t *task, nxt_fd_t *pp, nxt_bool_t nbread,
    nxt_bool_t nbwrite)
{
#if (NXT_HAVE_PIPE2)
    if (pipe2(pp, O_CLOEXEC) == 0) {
        goto created;
    }

    /*
     * pipe2() is probed at compile time only, so a binary built where the
     * headers advertise it can still run on an older kernel/libc that
     * returns ENOSYS.  Fall back to pipe() + FD_CLOEXEC in that case
     * instead of failing every pipe creation.
     */
    if (nxt_errno != NXT_ENOSYS) {
        nxt_alert(task, "pipe2() failed %E", nxt_errno);

        return NXT_ERROR;
    }
#endif

    if (pipe(pp) != 0) {
        nxt_alert(task, "pipe() failed %E", nxt_errno);

        return NXT_ERROR;
    }

    /*
     * Set FD_CLOEXEC on both ends so that pipe fds do not leak across
     * exec() into spawned application processes.
     */
    if (fcntl(pp[0], F_SETFD, FD_CLOEXEC) == -1
        || fcntl(pp[1], F_SETFD, FD_CLOEXEC) == -1)
    {
        nxt_alert(task, "fcntl(F_SETFD, FD_CLOEXEC) failed %E", nxt_errno);
        nxt_pipe_close(task, pp);
        return NXT_ERROR;
    }

#if (NXT_HAVE_PIPE2)
created:
#endif

    nxt_debug(task, "pipe(): %FD:%FD", pp[0], pp[1]);

    if (nbread) {
        if (nxt_fd_nonblocking(task, pp[0]) != NXT_OK) {
            nxt_pipe_close(task, pp);
            return NXT_ERROR;
        }
    }

    if (nbwrite) {
        if (nxt_fd_nonblocking(task, pp[1]) != NXT_OK) {
            nxt_pipe_close(task, pp);
            return NXT_ERROR;
        }
    }

    return NXT_OK;
}


void
nxt_pipe_close(nxt_task_t *task, nxt_fd_t *pp)
{
    nxt_debug(task, "pipe close(%FD:%FD)", pp[0], pp[1]);

    if (close(pp[0]) != 0) {
        nxt_alert(task, "pipe close(%FD) failed %E", pp[0], nxt_errno);
    }

    if (close(pp[1]) != 0) {
        nxt_alert(task, "pipe close(%FD) failed %E", pp[1], nxt_errno);
    }
}


size_t
nxt_dir_current(char *buf, size_t len)
{
    if (nxt_fast_path(getcwd(buf, len) != NULL)) {
        return nxt_strlen(buf);
    }

    nxt_thread_log_alert("getcwd(%uz) failed %E", len, nxt_errno);

    return 0;
}
