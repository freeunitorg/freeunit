/*
 * An LD_PRELOAD library for test_discovery.py.  It makes one call of
 * pipe2(), fork() or waitpid() fail in the discovery process, the call
 * named by the environment variable TEST_DISCOVERY_FAIL.  Only the first
 * such call fails, so the next module file is loaded as usual.
 *
 * The main process and the other processes of unitd call these functions
 * too, so the library acts only in a process whose title, set by
 * nxt_process_title(), is "unit: discovery".
 */

#define _GNU_SOURCE

#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/types.h>
#include <sys/wait.h>


static int
test_fail(const char *func)
{
    int          fd, ok;
    char         buf[32];
    ssize_t      n;
    const char   *name;
    static int   done;

    name = getenv("TEST_DISCOVERY_FAIL");

    if (done || name == NULL || strcmp(name, func) != 0) {
        return 0;
    }

    fd = open("/proc/self/cmdline", O_RDONLY | O_CLOEXEC);
    if (fd == -1) {
        return 0;
    }

    n = read(fd, buf, sizeof(buf) - 1);
    (void) close(fd);

    if (n <= 0) {
        return 0;
    }

    buf[n] = '\0';

    ok = (strncmp(buf, "unit: discovery", 15) == 0);

    if (ok) {
        done = 1;
    }

    return ok;
}


int
pipe2(int fd[2], int flags)
{
    static int  (*next)(int [2], int);

    if (test_fail("pipe2")) {
        errno = EMFILE;
        return -1;
    }

    if (next == NULL) {
        next = (int (*)(int [2], int)) dlsym(RTLD_NEXT, "pipe2");
    }

    return next(fd, flags);
}


pid_t
fork(void)
{
    static pid_t  (*next)(void);

    if (test_fail("fork")) {
        errno = EAGAIN;
        return -1;
    }

    if (next == NULL) {
        next = (pid_t (*)(void)) dlsym(RTLD_NEXT, "fork");
    }

    return next();
}


pid_t
waitpid(pid_t pid, int *status, int options)
{
    static pid_t  (*next)(pid_t, int *, int);

    if (test_fail("waitpid")) {
        errno = ECHILD;
        return -1;
    }

    if (next == NULL) {
        next = (pid_t (*)(pid_t, int *, int)) dlsym(RTLD_NEXT, "waitpid");
    }

    return next(pid, status, options);
}
