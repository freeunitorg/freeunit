/*
 * An LD_PRELOAD library for test_listener_unix_mode.py.  fchmodat() with
 * a flag fails as in a C library that cannot use the fchmodat2() system call.
 * When NO_PROC_CHMOD is set, chmod() of a file in /proc fails as on a system
 * where /proc is not mounted.
 */

#define _GNU_SOURCE

#include <dlfcn.h>
#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>


int
fchmodat(int fd, const char *path, mode_t mode, int flag)
{
    static int  (*real_fchmodat)(int, const char *, mode_t, int);

    if (flag != 0) {
        errno = EINVAL;
        return -1;
    }

    if (real_fchmodat == NULL) {
        *(void **) &real_fchmodat = dlsym(RTLD_NEXT, "fchmodat");
    }

    return real_fchmodat(fd, path, mode, flag);
}


int
chmod(const char *path, mode_t mode)
{
    static int  (*real_chmod)(const char *, mode_t);

    if (strncmp(path, "/proc/", 6) == 0 && getenv("NO_PROC_CHMOD") != NULL) {
        errno = ENOENT;
        return -1;
    }

    if (real_chmod == NULL) {
        *(void **) &real_chmod = dlsym(RTLD_NEXT, "chmod");
    }

    return real_chmod(path, mode);
}
