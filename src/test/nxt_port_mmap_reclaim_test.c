
/*
 * Copyright (C) FreeUnit contributors.
 */

/*
 * nxt_port_mmaps_reclaim().  A process that dies leaves the chunks busy that
 * the router sent to it.  The test sends buffers to the ports of a child that
 * is killed and of a process that lives, and checks which chunks are free
 * after the reclaim:
 *
 *   - nothing is released while the process exists, or while anybody has the
 *     mapping that the process got, as a child of it does;
 *   - only the chunks that the dead process had are released: not those of the
 *     other process and not those of a buffer that is not sent;
 *   - a chunk that the process released, and that a new buffer then took, is
 *     not released a second time, also when the sender marks the old buffer
 *     as sent only after that;
 *   - the grown part of a buffer and the part that was not sent are right.
 */

#include <nxt_main.h>
#include <nxt_port.h>
#include <nxt_event_engine.h>
#include <nxt_port_memory_int.h>
#include "nxt_tests.h"


#if (NXT_LINUX && defined F_OFD_SETLK)

static nxt_buf_t *nxt_port_mmap_reclaim_test_buf(nxt_task_t *task,
    nxt_port_mmaps_t *mmaps, size_t size);
static nxt_uint_t nxt_port_mmap_reclaim_test_busy(nxt_port_mmaps_t *mmaps);


nxt_int_t
nxt_port_mmap_reclaim_test(nxt_thread_t *thr)
{
    void                    *mem;
    pid_t                   pid;
    nxt_fd_t                fd;
    nxt_mp_t                *mp;
    nxt_buf_t               *b[6];
    nxt_int_t               ret;
    nxt_port_t              dead, live;
    nxt_uint_t              i, busy;
    nxt_task_t              *task;
    nxt_chunk_id_t          c;
    nxt_port_mmaps_t        mmaps;
    nxt_event_engine_t      engine, *saved_engine;
    nxt_port_mmap_header_t  *hdr;

    nxt_thread_time_update(thr);

    task = thr->task;
    task->thread = thr;

    ret = NXT_ERROR;
    pid = -1;
    mem = MAP_FAILED;

    nxt_memzero(b, sizeof(b));
    nxt_memzero(&dead, sizeof(dead));
    nxt_memzero(&live, sizeof(live));
    nxt_memzero(&mmaps, sizeof(mmaps));

    mp = nxt_mp_create(1024, 128, 256, 32);
    if (nxt_slow_path(mp == NULL)) {
        return NXT_ERROR;
    }

    nxt_memzero(&engine, sizeof(engine));
    engine.mem_pool = mp;
    engine.task.thread = thr;
    engine.task.log = thr->log;

    saved_engine = thr->engine;
    thr->engine = &engine;

    if (nxt_slow_path(nxt_thread_mutex_create(&mmaps.mutex) != NXT_OK)) {
        goto done;
    }

    pid = fork();

    if (pid == 0) {
        for ( ;; ) {
            pause();
        }
    }

    if (nxt_slow_path(pid == -1)) {
        goto done;
    }

    dead.pid = pid;
    live.pid = nxt_pid;

    /* Two chunks to the dead process, one to the live one, one not sent. */

    b[0] = nxt_port_mmap_reclaim_test_buf(task, &mmaps,
                                          PORT_MMAP_CHUNK_SIZE + 1);
    b[1] = nxt_port_mmap_reclaim_test_buf(task, &mmaps, 1);
    b[2] = nxt_port_mmap_reclaim_test_buf(task, &mmaps, 1);

    /* The process has released it before the sender marks it. */

    b[4] = nxt_port_mmap_reclaim_test_buf(task, &mmaps, 1);

    if (nxt_slow_path(b[0] == NULL || b[1] == NULL || b[2] == NULL
                      || b[4] == NULL))
    {
        goto done;
    }

    hdr = ((nxt_port_mmap_handler_t *) b[4]->parent)->hdr;
    c = nxt_port_mmap_chunk_id(hdr, b[4]->mem.start);
    nxt_port_mmap_set_chunk_free(hdr->free_map, c);

    b[5] = nxt_port_mmap_reclaim_test_buf(task, &mmaps, 1);

    if (b[5] == NULL || b[5]->mem.start != b[4]->mem.start) {
        nxt_log_alert(thr->log, "port mmap reclaim test: the released chunk "
                      "was not taken again");
        goto done;
    }

    /* One chunk that grows to three, and the last one is not sent. */

    b[3] = nxt_port_mmap_reclaim_test_buf(task, &mmaps, 1);
    if (nxt_slow_path(b[3] == NULL)) {
        goto done;
    }

    if (nxt_port_mmap_increase_buf(task, &mmaps, b[3],
                                   2 * PORT_MMAP_CHUNK_SIZE,
                                   2 * PORT_MMAP_CHUNK_SIZE)
        != NXT_OK
        || b[3]->mem.end - b[3]->mem.start != 3 * PORT_MMAP_CHUNK_SIZE)
    {
        nxt_log_alert(thr->log, "port mmap reclaim test: the buffer did not "
                      "grow");
        goto done;
    }

    b[3]->mem.pos = b[3]->mem.start + PORT_MMAP_CHUNK_SIZE + 1;

    nxt_port_mmap_buf_sent(&dead, b[0]);
    nxt_port_mmap_buf_sent(&live, b[1]);
    nxt_port_mmap_buf_sent(&dead, b[3]);
    nxt_port_mmap_buf_sent(&dead, b[4]);

    /* 2 + 1 + 1 + 3 + 1. */

    nxt_port_mmaps_reclaim(task, &mmaps);

    busy = nxt_port_mmap_reclaim_test_busy(&mmaps);

    if (busy != 8) {
        nxt_log_alert(thr->log, "port mmap reclaim test: %ui busy chunks "
                      "while the process lives, expected 8", busy);
        goto done;
    }

    /* This mapping stands for that of a child of the process. */

    fd = nxt_port_mmap_fd_dup(task, b[0]->parent, pid);
    if (nxt_slow_path(fd == -1)) {
        nxt_log_alert(thr->log, "port mmap reclaim test: no descriptor");
        goto done;
    }

    mem = nxt_mem_mmap(NULL, PORT_MMAP_SIZE, PROT_READ, MAP_SHARED, fd, 0);

    nxt_fd_close(fd);

    if (nxt_slow_path(mem == MAP_FAILED)) {
        goto done;
    }

    (void) kill(pid, SIGKILL);
    (void) waitpid(pid, NULL, 0);
    pid = -1;

    nxt_port_mmaps_reclaim(task, &mmaps);

    busy = nxt_port_mmap_reclaim_test_busy(&mmaps);

    if (busy != 8) {
        nxt_log_alert(thr->log, "port mmap reclaim test: %ui busy chunks "
                      "while the mapping exists, expected 8", busy);
        goto done;
    }

    nxt_mem_munmap(mem, PORT_MMAP_SIZE);
    mem = MAP_FAILED;

    nxt_port_mmaps_reclaim(task, &mmaps);

    busy = nxt_port_mmap_reclaim_test_busy(&mmaps);

    if (busy != 4) {
        nxt_log_alert(thr->log, "port mmap reclaim test: %ui busy chunks "
                      "after the process died, expected 4", busy);
        goto done;
    }

    for (i = 1; i < 6; i++) {
        c = nxt_port_mmap_chunk_id(hdr, (i == 3) ? b[i]->mem.end - 1
                                                 : b[i]->mem.start);

        if (!nxt_port_mmap_get_chunk_busy(hdr->free_map, c)) {
            nxt_log_alert(thr->log, "port mmap reclaim test: chunk of buffer "
                          "%ui was released", i);
            goto done;
        }
    }

    nxt_log_error(NXT_LOG_NOTICE, thr->log, "port mmap reclaim test passed");

    ret = NXT_OK;

done:

    if (mem != MAP_FAILED) {
        nxt_mem_munmap(mem, PORT_MMAP_SIZE);
    }

    if (pid > 0) {
        (void) kill(pid, SIGKILL);
        (void) waitpid(pid, NULL, 0);
    }

    /* b[4] and b[5] are one chunk, and it is safe to complete both. */

    for (i = 0; i < nxt_nitems(b); i++) {
        if (b[i] != NULL) {
            b[i]->completion_handler(task, b[i], b[i]->parent);
        }
    }

    nxt_port_mmaps_destroy(&mmaps, 1);

    nxt_thread_mutex_destroy(&mmaps.mutex);

    thr->engine = saved_engine;

    nxt_mp_destroy(mp);

    return ret;
}


static nxt_buf_t *
nxt_port_mmap_reclaim_test_buf(nxt_task_t *task, nxt_port_mmaps_t *mmaps,
    size_t size)
{
    nxt_buf_t  *b;

    b = nxt_port_mmap_get_buf(task, mmaps, size);

    if (nxt_fast_path(b != NULL)) {
        b->mem.free += size;
        b->mem.pos = b->mem.free;
    }

    return b;
}


static nxt_uint_t
nxt_port_mmap_reclaim_test_busy(nxt_port_mmaps_t *mmaps)
{
    uint32_t                i;
    nxt_uint_t              busy;
    nxt_chunk_id_t          c;
    nxt_port_mmap_header_t  *hdr;

    busy = 0;

    for (i = 0; i < mmaps->size; i++) {
        hdr = mmaps->elts[i].mmap_handler->hdr;

        for (c = 0; c < PORT_MMAP_CHUNK_COUNT; c++) {
            if (nxt_port_mmap_get_chunk_busy(hdr->free_map, c)) {
                busy++;
            }
        }
    }

    return busy;
}

#else

nxt_int_t
nxt_port_mmap_reclaim_test(nxt_thread_t *thr)
{
    nxt_log_error(NXT_LOG_NOTICE, thr->log, "port mmap reclaim test skipped");

    return NXT_OK;
}

#endif
