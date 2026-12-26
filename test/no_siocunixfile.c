/*
 * An LD_PRELOAD library for test_listener_unix_mode.py.  ioctl() refuses
 * SIOCUNIXFILE, as for a process that has no CAP_NET_ADMIN.
 */

#define _GNU_SOURCE

#include <dlfcn.h>
#include <errno.h>
#include <stdarg.h>
#include <stddef.h>


int
ioctl(int fd, unsigned long request, ...)
{
    void     *arg;
    va_list  ap;

    static int  (*real_ioctl)(int, unsigned long, ...);

    /* musl declares the request as int: compare the low bits only. */

    if ((unsigned int) request == 0x89E0) {
        errno = EPERM;
        return -1;
    }

    va_start(ap, request);
    arg = va_arg(ap, void *);
    va_end(ap);

    if (real_ioctl == NULL) {
        *(void **) &real_ioctl = dlsym(RTLD_NEXT, "ioctl");
    }

    return real_ioctl(fd, request, arg);
}
