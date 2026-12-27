/*
 * An LD_PRELOAD library for test_listener_unix_mode.py.  When bind() has
 * created a socket file and a file with the same name and ".swap" at the
 * end exists, the library renames that file to the name of the socket file.
 * When BIND_SWAP_LINK is set, the library gives the socket file a second
 * name, with ".link" at the end.
 */

#define _GNU_SOURCE

#include <dlfcn.h>
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>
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

        if (getenv("BIND_SWAP_LINK") != NULL) {
            snprintf(swap, sizeof(swap), "%.*s.link",
                     (int) sizeof(un->sun_path), un->sun_path);
            (void) link(un->sun_path, swap);
        }
    }

    return ret;
}
