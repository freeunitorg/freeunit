/*
 * An LD_PRELOAD library for test_listener_unix_mode.py.  fstat() shows
 * a different owner for the file of a Unix socket, as a file system that
 * changes the owners of its files does.
 */

#define _GNU_SOURCE

#include <dlfcn.h>
#include <stddef.h>
#include <sys/stat.h>


int
fstat(int fd, struct stat *st)
{
    int  ret;

    static int  (*real_fstat)(int, struct stat *);

    if (real_fstat == NULL) {
        *(void **) &real_fstat = dlsym(RTLD_NEXT, "fstat");
    }

    ret = real_fstat(fd, st);

    if (ret == 0 && S_ISSOCK(st->st_mode)) {
        st->st_uid++;
    }

    return ret;
}


#ifdef __GLIBC__

/* glibc gives this name to fstat() of a program that has large files. */

int
fstat64(int fd, struct stat64 *st)
{
    int  ret;

    static int  (*real_fstat64)(int, struct stat64 *);

    if (real_fstat64 == NULL) {
        *(void **) &real_fstat64 = dlsym(RTLD_NEXT, "fstat64");
    }

    ret = real_fstat64(fd, st);

    if (ret == 0 && S_ISSOCK(st->st_mode)) {
        st->st_uid++;
    }

    return ret;
}

#endif
