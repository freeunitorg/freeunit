/*
 * Copyright (C) FreeUnit contributors.
 */

/*
 * A file buffer write must send at most sb->limit bytes, and never past
 * the end of the buffer.  nxt_conn_io_write() subtracts each result from a
 * size_t limit, so a larger result wraps the limit.
 *
 * The test calls the real sendfile() over a socketpair.  The file is larger
 * than the buffer, so a write past file_end sends more bytes and fails.
 */

#include <nxt_main.h>
#include "nxt_tests.h"


#define NXT_CONN_SENDFILE_TEST_BUF  4096


nxt_int_t
nxt_conn_sendfile_test(nxt_thread_t *thr)
{
    int            pair[2];
    size_t         want;
    ssize_t        n, k;
    nxt_int_t      ret;
    nxt_buf_t      b;
    nxt_uint_t     i;
    nxt_file_t     file;
    nxt_sendbuf_t  sb;
    u_char         buf[NXT_CONN_SENDFILE_TEST_BUF];
    char           name[] = "/tmp/nxt_conn_sendfile_test.XXXXXX";

    static const size_t  limits[] = {
        1000, 4095, 4096, 8192, (size_t) -1,
    };

    nxt_thread_time_update(thr);
    nxt_log_error(NXT_LOG_NOTICE, thr->log, "conn sendfile test started");

    nxt_memzero(&file, sizeof(nxt_file_t));

    file.fd = mkstemp(name);
    if (nxt_slow_path(file.fd == -1)) {
        nxt_log_alert(thr->log, "conn sendfile test: mkstemp() failed %E",
                      nxt_errno);
        return NXT_ERROR;
    }

    (void) unlink(name);

    /* A sparse file: the test does not check the data. */

    if (nxt_slow_path(ftruncate(file.fd, 4 * NXT_CONN_SENDFILE_TEST_BUF) != 0
                      || socketpair(AF_UNIX, SOCK_STREAM, 0, pair) != 0))
    {
        nxt_log_alert(thr->log, "conn sendfile test: ftruncate() or "
                      "socketpair() failed %E", nxt_errno);
        nxt_fd_close(file.fd);
        return NXT_ERROR;
    }

    ret = NXT_OK;

    for (i = 0; i < nxt_nitems(limits); i++) {
        nxt_memzero(&b, sizeof(nxt_buf_t));
        nxt_buf_set_file(&b);
        b.file = &file;
        b.file_end = NXT_CONN_SENDFILE_TEST_BUF;

        nxt_memzero(&sb, sizeof(nxt_sendbuf_t));
        sb.socket = pair[0];
        sb.buf = &b;
        sb.limit = limits[i];
        sb.ready = 1;

        n = nxt_conn_io_sendbuf(thr->task, &sb);

        want = nxt_min(limits[i], NXT_CONN_SENDFILE_TEST_BUF);

        if (n != (ssize_t) want) {
            nxt_log_alert(thr->log, "conn sendfile test: limit %uz, "
                          "buffer %d: sent %z, want %uz", limits[i],
                          NXT_CONN_SENDFILE_TEST_BUF, n, want);
            ret = NXT_ERROR;
        }

        /* Read the data, so the next write has an empty socket buffer. */

        while (n > 0) {
            k = read(pair[1], buf, nxt_min((size_t) n, sizeof(buf)));
            if (k <= 0) {
                break;
            }

            n -= k;
        }
    }

    nxt_fd_close(pair[0]);
    nxt_fd_close(pair[1]);
    nxt_fd_close(file.fd);

    if (ret != NXT_OK) {
        return NXT_ERROR;
    }

    nxt_thread_time_update(thr);
    nxt_log_error(NXT_LOG_NOTICE, thr->log, "conn sendfile test passed");

    return NXT_OK;
}
