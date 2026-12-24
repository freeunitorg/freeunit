/*
 * Copyright (C) FreeUnit contributors.
 */

/*
 * nxt_file_name_create() builds a file name from a format string.  The
 * length it returns counts the name bytes only: a %Z adds a terminating
 * '\0' that is not counted.  An empty name and a NULL argument are errors.
 *
 * The nxt_file_*() functions are checked on real files in a private
 * directory: positional reads and writes, a read that ends at the end of
 * the file, the error kept in file->error for a missing file, the size and
 * the type reported by nxt_file_info(), exclusive create, rename and delete.
 * The "%*s" format is not covered here.
 */

#include <nxt_main.h>
#include "nxt_tests.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <sys/stat.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>


#define NXT_FILE_TEST_PATH  256


/* Logs an alert and marks the test as failed, the test goes on. */

#define NXT_FILE_TEST_CHECK(thr, cond, ...)                                   \
    do {                                                                      \
        if (nxt_slow_path(!(cond))) {                                         \
            nxt_log_alert((thr)->log, "file test: " __VA_ARGS__);             \
            ret = NXT_ERROR;                                                  \
        }                                                                     \
    } while (0)


static nxt_bool_t
nxt_file_test_name_eq(const nxt_file_name_str_t *fn, const char *s)
{
    size_t  len;

    len = strlen(s);

    return (fn->len == len && memcmp(fn->start, s, len) == 0);
}


static nxt_int_t
nxt_file_test_name(nxt_thread_t *thr)
{
    char                  *big;
    int                   rc;
    nxt_mp_t              *mp;
    nxt_int_t             ret;
    nxt_str_t             v, empty;
    nxt_file_name_str_t   fn;

    ret = NXT_OK;

    mp = nxt_mp_create(1024, 128, 256, 32);
    if (nxt_slow_path(mp == NULL)) {
        nxt_log_alert(thr->log, "file test: nxt_mp_create() failed");
        return NXT_ERROR;
    }

    v.length = 3;
    v.start = (u_char *) "xyz";

    empty.length = 0;
    empty.start = (u_char *) "";

    /* An empty name is an error, and so is a NULL argument. */

    rc = nxt_file_name_create(mp, &fn, "");
    NXT_FILE_TEST_CHECK(thr, rc == NXT_ERROR, "empty format is not an error");

    rc = nxt_file_name_create(mp, &fn, "%s", (u_char *) NULL);
    NXT_FILE_TEST_CHECK(thr, rc == NXT_ERROR, "NULL %%s is not an error");

    rc = nxt_file_name_create(mp, &fn, "%s", (u_char *) "");
    NXT_FILE_TEST_CHECK(thr, rc == NXT_ERROR, "empty %%s is not an error");

    rc = nxt_file_name_create(mp, &fn, "%V", (nxt_str_t *) NULL);
    NXT_FILE_TEST_CHECK(thr, rc == NXT_ERROR, "NULL %%V is not an error");

    rc = nxt_file_name_create(mp, &fn, "%V", &empty);
    NXT_FILE_TEST_CHECK(thr, rc == NXT_ERROR, "empty %%V is not an error");

    rc = nxt_file_name_create(mp, &fn, "%FN", (nxt_file_name_t *) NULL);
    NXT_FILE_TEST_CHECK(thr, rc == NXT_ERROR, "NULL %%FN is not an error");

    /* Every supported format, one at a time. */

    rc = nxt_file_name_create(mp, &fn, "%s", (u_char *) "abc");
    NXT_FILE_TEST_CHECK(thr, rc == NXT_OK && nxt_file_test_name_eq(&fn, "abc"),
                        "%%s gives \"abc\", len %uz", fn.len);

    rc = nxt_file_name_create(mp, &fn, "%V", &v);
    NXT_FILE_TEST_CHECK(thr, rc == NXT_OK && nxt_file_test_name_eq(&fn, "xyz"),
                        "%%V gives \"xyz\", len %uz", fn.len);

    rc = nxt_file_name_create(mp, &fn, "%FN", (nxt_file_name_t *) "/tmp/a");
    NXT_FILE_TEST_CHECK(thr, rc == NXT_OK
                        && nxt_file_test_name_eq(&fn, "/tmp/a"),
                        "%%FN gives \"/tmp/a\", len %uz", fn.len);

    /* A mix of the formats, and an empty piece between the others. */

    rc = nxt_file_name_create(mp, &fn, "%s/%V.%s", (u_char *) "dir", &v,
                              (u_char *) "txt");
    NXT_FILE_TEST_CHECK(thr, rc == NXT_OK
                        && nxt_file_test_name_eq(&fn, "dir/xyz.txt"),
                        "mixed format gives \"dir/xyz.txt\", len %uz", fn.len);

    rc = nxt_file_name_create(mp, &fn, "x%V%s", &empty, (u_char *) "y");
    NXT_FILE_TEST_CHECK(thr, rc == NXT_OK && nxt_file_test_name_eq(&fn, "xy"),
                        "empty piece gives \"xy\", len %uz", fn.len);

    rc = nxt_file_name_create(mp, &fn, "%s%V", (u_char *) NULL, &v);
    NXT_FILE_TEST_CHECK(thr, rc == NXT_OK && nxt_file_test_name_eq(&fn, "xyz"),
                        "NULL %%s piece gives \"xyz\", len %uz", fn.len);

    /* %Z: the terminator is stored but not counted in the length. */

    rc = nxt_file_name_create(mp, &fn, "%Z");
    NXT_FILE_TEST_CHECK(thr, rc == NXT_OK && fn.len == 0
                        && fn.start[0] == '\0',
                        "%%Z alone gives len 0, got %uz", fn.len);

    rc = nxt_file_name_create(mp, &fn, "abc%Z");
    NXT_FILE_TEST_CHECK(thr, rc == NXT_OK && fn.len == 3
                        && nxt_file_test_name_eq(&fn, "abc")
                        && fn.start[3] == '\0',
                        "\"abc%%Z\" gives len 3, got %uz", fn.len);

    rc = nxt_file_name_create(mp, &fn, "%s%V%Z", (u_char *) "ab", &v);
    NXT_FILE_TEST_CHECK(thr, rc == NXT_OK && fn.len == 5
                        && nxt_file_test_name_eq(&fn, "abxyz")
                        && fn.start[5] == '\0',
                        "\"%%s%%V%%Z\" gives len 5, got %uz", fn.len);

    /* Long names: the length is exact, the tail is not cut. */

    big = malloc(3001);
    if (nxt_slow_path(big == NULL)) {
        nxt_log_alert(thr->log, "file test: malloc() failed");
        nxt_mp_destroy(mp);
        return NXT_ERROR;
    }

    memset(big, 'x', 3000);
    big[3000] = '\0';

    rc = nxt_file_name_create(mp, &fn, "%s%s", (u_char *) big, "/end");
    NXT_FILE_TEST_CHECK(thr, rc == NXT_OK && fn.len == 3004
                        && memcmp(fn.start + 3000, "/end", 4) == 0
                        && fn.start[0] == 'x',
                        "long name gives len 3004, got %uz", fn.len);

    rc = nxt_file_name_create(mp, &fn, "%s%Z", (u_char *) big);
    NXT_FILE_TEST_CHECK(thr, rc == NXT_OK && fn.len == 3000
                        && fn.start[3000] == '\0',
                        "long name with %%Z gives len 3000, got %uz", fn.len);

    free(big);
    nxt_mp_destroy(mp);

    return ret;
}


static void
nxt_file_test_join(char *dst, const char *dir, const char *name)
{
    (void) snprintf(dst, NXT_FILE_TEST_PATH, "%s/%s", dir, name);
}


static nxt_int_t
nxt_file_test_open(nxt_thread_t *thr, nxt_file_t *file, char *path,
    nxt_uint_t mode, nxt_uint_t create)
{
    nxt_memzero(file, sizeof(nxt_file_t));

    file->name = (nxt_file_name_t *) path;
    file->fd = NXT_FILE_INVALID;

    return nxt_file_open(thr->task, file, mode, create,
                         NXT_FILE_DEFAULT_ACCESS);
}


/* nxt_file_info() by name: the descriptor must not be open. */

static nxt_int_t
nxt_file_test_stat(nxt_file_t *file, const char *name, nxt_file_info_t *fi)
{
    file->name = (nxt_file_name_t *) name;
    file->fd = NXT_FILE_INVALID;
    file->log_level = 0;

    return nxt_file_info(file, fi);
}


/* Open, write at offsets, read back, short read at the end, info. */

static nxt_int_t
nxt_file_test_rw(nxt_thread_t *thr, const char *dir)
{
    char             path[NXT_FILE_TEST_PATH];
    u_char           buf[32];
    ssize_t          n;
    nxt_int_t        ret;
    nxt_file_t       file, ro, wo, missing;
    nxt_file_info_t  fi;

    ret = NXT_OK;

    nxt_file_test_join(path, dir, "a");

    /* A missing file: the error is left in file->error. */

    nxt_file_test_join(path, dir, "absent");
    NXT_FILE_TEST_CHECK(thr,
                        nxt_file_test_open(thr, &missing, path,
                                           NXT_FILE_RDONLY, NXT_FILE_OPEN)
                        == NXT_ERROR,
                        "open of a missing file did not fail");
    NXT_FILE_TEST_CHECK(thr, missing.error == ENOENT,
                        "missing file error is %d, not ENOENT", missing.error);
    NXT_FILE_TEST_CHECK(thr, missing.fd == NXT_FILE_INVALID,
                        "missing file fd is %d", missing.fd);

    /* Create the file and fill it: a write at offset 0, then in the middle. */

    nxt_file_test_join(path, dir, "a");
    NXT_FILE_TEST_CHECK(thr,
                        nxt_file_test_open(thr, &file, path, NXT_FILE_RDWR,
                                           NXT_FILE_TRUNCATE) == NXT_OK,
                        "create of \"a\" failed");

    n = nxt_file_write(&file, (u_char *) "0123456789", 10, 0);
    NXT_FILE_TEST_CHECK(thr, n == 10, "write at 0 returned %z", n);

    n = nxt_file_write(&file, (u_char *) "XY", 2, 4);
    NXT_FILE_TEST_CHECK(thr, n == 2, "write at 4 returned %z", n);

    /* The write above is positional: the file is still 10 bytes long. */

    n = nxt_file_read(&file, buf, sizeof(buf), 0);
    NXT_FILE_TEST_CHECK(thr, n == 10 && memcmp(buf, "0123XY6789", 10) == 0,
                        "file content after writes is wrong, n %z", n);

    /* A read from a middle offset, and a short read at the end of file. */

    n = nxt_file_read(&file, buf, 4, 3);
    NXT_FILE_TEST_CHECK(thr, n == 4 && memcmp(buf, "3XY6", 4) == 0,
                        "read of 4 bytes at 3 returned %z", n);

    n = nxt_file_read(&file, buf, 8, 6);
    NXT_FILE_TEST_CHECK(thr, n == 4 && memcmp(buf, "6789", 4) == 0,
                        "short read at end returned %z, not 4", n);

    /* Reading at or past the end of file is not an error. */

    n = nxt_file_read(&file, buf, 8, 10);
    NXT_FILE_TEST_CHECK(thr, n == 0, "read at end of file returned %z", n);

    n = nxt_file_read(&file, buf, 8, 40);
    NXT_FILE_TEST_CHECK(thr, n == 0, "read past end of file returned %z", n);

    /* nxt_file_info() on an open descriptor: the size, a regular file. */

    NXT_FILE_TEST_CHECK(thr, nxt_file_info(&file, &fi) == NXT_OK,
                        "fstat of open file failed");
    NXT_FILE_TEST_CHECK(thr, nxt_file_size(&fi) == 10,
                        "size of \"a\" is %O, not 10", (nxt_off_t) fi.st_size);
    NXT_FILE_TEST_CHECK(thr, nxt_is_file(&fi), "\"a\" is not a regular file");
    NXT_FILE_TEST_CHECK(thr, !nxt_is_dir(&fi), "\"a\" is a directory");

    nxt_file_close(thr->task, &file);

    /* A read-only descriptor refuses a write, a write-only one a read. */

    NXT_FILE_TEST_CHECK(thr,
                        nxt_file_test_open(thr, &ro, path, NXT_FILE_RDONLY,
                                           NXT_FILE_OPEN) == NXT_OK,
                        "open of \"a\" read-only failed");

    n = nxt_file_write(&ro, (u_char *) "Z", 1, 0);
    NXT_FILE_TEST_CHECK(thr, n == NXT_ERROR && ro.error == EBADF,
                        "write to read-only fd: %z, error %d", n, ro.error);

    NXT_FILE_TEST_CHECK(thr,
                        nxt_file_test_open(thr, &wo, path, NXT_FILE_WRONLY,
                                           NXT_FILE_OPEN) == NXT_OK,
                        "open of \"a\" write-only failed");

    n = nxt_file_read(&wo, buf, 4, 0);
    NXT_FILE_TEST_CHECK(thr, n == NXT_ERROR && wo.error == EBADF,
                        "read from write-only fd: %z, error %d", n, wo.error);

    nxt_file_close(thr->task, &ro);
    nxt_file_close(thr->task, &wo);

    return ret;
}


/* Exclusive and create-or-open, info by name, rename and delete. */

static nxt_int_t
nxt_file_test_fs(nxt_thread_t *thr, const char *dir)
{
    char             path[NXT_FILE_TEST_PATH], other[NXT_FILE_TEST_PATH];
    nxt_int_t        ret;
    nxt_file_t       file;
    nxt_file_info_t  fi;

    ret = NXT_OK;

    nxt_file_test_join(path, dir, "a");

    /* An exclusive create must not open a file that is already there. */

    NXT_FILE_TEST_CHECK(thr,
                        nxt_file_test_open(thr, &file, path, NXT_FILE_RDONLY,
                                           NXT_FILE_CREATE_EXCLUSIVE)
                        == NXT_ERROR,
                        "exclusive create over an existing file succeeded");
    NXT_FILE_TEST_CHECK(thr, file.error == EEXIST,
                        "exclusive create error is %d, not EEXIST",
                        file.error);

    /* Create-or-open makes a new empty file, then opens it as is. */

    nxt_file_test_join(other, dir, "b");
    NXT_FILE_TEST_CHECK(thr,
                        nxt_file_test_open(thr, &file, other, NXT_FILE_RDWR,
                                           NXT_FILE_CREATE_OR_OPEN) == NXT_OK,
                        "create-or-open of a new file failed");
    NXT_FILE_TEST_CHECK(thr, nxt_file_info(&file, &fi) == NXT_OK
                        && nxt_file_size(&fi) == 0,
                        "new file is not empty");
    nxt_file_close(thr->task, &file);

    /* nxt_file_info() by name, with no descriptor open. */

    NXT_FILE_TEST_CHECK(thr, nxt_file_test_stat(&file, path, &fi) == NXT_OK
                        && nxt_file_size(&fi) == 10 && nxt_is_file(&fi),
                        "stat by name of \"a\" is not a 10 byte file");

    NXT_FILE_TEST_CHECK(thr, nxt_file_test_stat(&file, dir, &fi) == NXT_OK
                        && nxt_is_dir(&fi) && !nxt_is_file(&fi),
                        "stat by name of the directory is not a directory");

    nxt_file_test_join(other, dir, "absent");
    NXT_FILE_TEST_CHECK(thr, nxt_file_test_stat(&file, other, &fi) == NXT_ERROR
                        && file.error == ENOENT,
                        "stat of a missing file: error %d", file.error);

    /* Rename over an existing name replaces it.  "c" holds 5 bytes. */

    nxt_file_test_join(path, dir, "c");
    NXT_FILE_TEST_CHECK(thr,
                        nxt_file_test_open(thr, &file, path, NXT_FILE_RDWR,
                                           NXT_FILE_TRUNCATE) == NXT_OK,
                        "create of \"c\" failed");
    NXT_FILE_TEST_CHECK(thr, nxt_file_write(&file, (u_char *) "hello", 5, 0)
                        == 5, "write to \"c\" failed");
    nxt_file_close(thr->task, &file);

    nxt_file_test_join(path, dir, "a");
    nxt_file_test_join(other, dir, "c");
    NXT_FILE_TEST_CHECK(thr,
                        nxt_file_rename((nxt_file_name_t *) other,
                                        (nxt_file_name_t *) path) == NXT_OK,
                        "rename of \"c\" over \"a\" failed");

    nxt_file_test_join(other, dir, "c");
    NXT_FILE_TEST_CHECK(thr, nxt_file_test_stat(&file, other, &fi) == NXT_ERROR,
                        "old name \"c\" still exists after rename");

    NXT_FILE_TEST_CHECK(thr, nxt_file_test_stat(&file, path, &fi) == NXT_OK
                        && nxt_file_size(&fi) == 5,
                        "\"a\" after rename is not the 5 byte file");

    nxt_file_test_join(other, dir, "absent");
    NXT_FILE_TEST_CHECK(thr,
                        nxt_file_rename((nxt_file_name_t *) other,
                                        (nxt_file_name_t *) path) == NXT_ERROR,
                        "rename of a missing file did not fail");

    /* Delete a file, then a missing file, then a directory. */

    NXT_FILE_TEST_CHECK(thr, nxt_file_delete((nxt_file_name_t *) path)
                        == NXT_OK, "delete of \"a\" failed");

    NXT_FILE_TEST_CHECK(thr, nxt_file_test_stat(&file, path, &fi) == NXT_ERROR,
                        "\"a\" still exists after delete");

    NXT_FILE_TEST_CHECK(thr, nxt_file_delete((nxt_file_name_t *) path)
                        == NXT_ERROR, "delete of a missing file succeeded");

    NXT_FILE_TEST_CHECK(thr, nxt_file_delete((nxt_file_name_t *) dir)
                        == NXT_ERROR, "delete of a directory succeeded");

    NXT_FILE_TEST_CHECK(thr, nxt_file_test_stat(&file, dir, &fi) == NXT_OK
                        && nxt_is_dir(&fi),
                        "directory is gone after a failed delete");

    /* An empty directory is not removed by nxt_file_delete() either. */

    nxt_file_test_join(other, dir, "sub");
    NXT_FILE_TEST_CHECK(thr, mkdir(other, 0700) == 0,
                        "mkdir of \"sub\" failed");
    NXT_FILE_TEST_CHECK(thr, nxt_file_delete((nxt_file_name_t *) other)
                        == NXT_ERROR, "delete of an empty directory succeeded");
    NXT_FILE_TEST_CHECK(thr, nxt_file_test_stat(&file, other, &fi) == NXT_OK
                        && nxt_is_dir(&fi),
                        "empty directory is gone after a failed delete");
    (void) rmdir(other);

    return ret;
}


/* Descriptor level read and write, and a non-blocking pipe. */

static nxt_int_t
nxt_file_test_fd(nxt_thread_t *thr, const char *dir)
{
    int          pipefd[2], rofd;
    u_char       buf[16];
    ssize_t      n;
    nxt_int_t    ret;
    nxt_file_t   file;
    char         path[NXT_FILE_TEST_PATH];

    ret = NXT_OK;

    nxt_file_test_join(path, dir, "d");
    NXT_FILE_TEST_CHECK(thr,
                        nxt_file_test_open(thr, &file, path, NXT_FILE_RDWR,
                                           NXT_FILE_TRUNCATE) == NXT_OK,
                        "create of \"d\" failed");

    n = nxt_fd_write(file.fd, (u_char *) "hello", 5);
    NXT_FILE_TEST_CHECK(thr, n == 5, "nxt_fd_write returned %z", n);

    NXT_FILE_TEST_CHECK(thr, lseek(file.fd, 0, SEEK_SET) == 0,
                        "lseek to 0 failed");

    n = nxt_fd_read(file.fd, buf, sizeof(buf));
    NXT_FILE_TEST_CHECK(thr, n == 5 && memcmp(buf, "hello", 5) == 0,
                        "nxt_fd_read returned %z, not 5", n);

    /* The descriptor is at end of file now: the read gives 0, no error. */

    n = nxt_fd_read(file.fd, buf, sizeof(buf));
    NXT_FILE_TEST_CHECK(thr, n == 0, "read at end of file returned %z", n);

    /* A write to a read-only descriptor is an error. */

    rofd = open(path, O_RDONLY);
    NXT_FILE_TEST_CHECK(thr, rofd != -1, "reopen of \"d\" failed");

    n = nxt_fd_write(rofd, (u_char *) "x", 1);
    NXT_FILE_TEST_CHECK(thr, n == NXT_ERROR,
                        "nxt_fd_write to read-only fd returned %z", n);

    nxt_fd_close(rofd);

    /* An empty non-blocking pipe gives 0, a closed pipe gives 0 too. */

    if (nxt_slow_path(pipe(pipefd) != 0)) {
        nxt_log_alert(thr->log, "file test: pipe() failed");
        return NXT_ERROR;
    }

    NXT_FILE_TEST_CHECK(thr, fcntl(pipefd[0], F_SETFL, O_NONBLOCK) == 0,
                        "fcntl O_NONBLOCK failed");

    n = nxt_fd_read(pipefd[0], buf, sizeof(buf));
    NXT_FILE_TEST_CHECK(thr, n == 0, "empty pipe read returned %z", n);

    n = nxt_fd_write(pipefd[1], (u_char *) "ab", 2);
    NXT_FILE_TEST_CHECK(thr, n == 2, "pipe write returned %z", n);

    n = nxt_fd_read(pipefd[0], buf, sizeof(buf));
    NXT_FILE_TEST_CHECK(thr, n == 2 && memcmp(buf, "ab", 2) == 0,
                        "pipe read returned %z, not 2", n);

    nxt_fd_close(pipefd[1]);

    n = nxt_fd_read(pipefd[0], buf, sizeof(buf));
    NXT_FILE_TEST_CHECK(thr, n == 0, "read of closed pipe returned %z", n);

    nxt_fd_close(pipefd[0]);

    nxt_file_close(thr->task, &file);

    return ret;
}


static void
nxt_file_test_cleanup(const char *dir)
{
    char  path[NXT_FILE_TEST_PATH];

    static const char  *names[] = { "a", "b", "c", "d", NULL };
    nxt_uint_t         i;

    for (i = 0; names[i] != NULL; i++) {
        nxt_file_test_join(path, dir, names[i]);
        (void) unlink(path);
    }

    (void) rmdir(dir);
}


nxt_int_t
nxt_file_test(nxt_thread_t *thr)
{
    char        dir[] = "/tmp/nxt_file_test.XXXXXX";
    nxt_int_t   ret;

    nxt_log_error(NXT_LOG_NOTICE, thr->log, "file test started");

    /* nxt_file_open() takes the time from the task's thread. */
    thr->task->thread = thr;

    ret = NXT_OK;

    if (nxt_slow_path(mkdtemp(dir) == NULL)) {
        nxt_log_alert(thr->log, "file test: mkdtemp() failed");
        return NXT_ERROR;
    }

    if (nxt_file_test_name(thr) != NXT_OK) {
        ret = NXT_ERROR;
    }

    if (nxt_file_test_rw(thr, dir) != NXT_OK) {
        ret = NXT_ERROR;
    }

    if (nxt_file_test_fs(thr, dir) != NXT_OK) {
        ret = NXT_ERROR;
    }

    if (nxt_file_test_fd(thr, dir) != NXT_OK) {
        ret = NXT_ERROR;
    }

    nxt_file_test_cleanup(dir);

    nxt_log_error(NXT_LOG_NOTICE, thr->log, "file test finished");

    return ret;
}
