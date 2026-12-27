/*
 * An LD_PRELOAD library for test_listener_unix_mode.py.  When bind() has
 * created a socket file and a file with the same name and ".swap" at the
 * end exists, the library renames that file to the name of the socket file.
 */

#define _GNU_SOURCE

#include <dlfcn.h>
#include <stdio.h>
#include <sys/socket.h>
#include <sys/un.h>


int
bind(int s, const struct sockaddr *sa, socklen_t len)
{
    int                       ret;
    char                      swap[256];
    const struct sockaddr_un  *un;

    static int  (*real_bind)(int, const struct sockaddr *, socklen_t);

    if (real_bind == NULL) {
        *(void **) &real_bind = dlsym(RTLD_NEXT, "bind");
    }

    ret = real_bind(s, sa, len);

    un = (const struct sockaddr_un *) sa;

    if (ret == 0 && sa->sa_family == AF_UNIX && un->sun_path[0] != '\0') {
        snprintf(swap, sizeof(swap), "%.*s.swap", (int) sizeof(un->sun_path),
                 un->sun_path);
        (void) rename(swap, un->sun_path);
    }

    return ret;
}
