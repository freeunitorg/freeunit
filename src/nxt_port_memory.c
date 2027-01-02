
/*
 * Copyright (C) Max Romanov
 * Copyright (C) NGINX, Inc.
 */

#include <nxt_main.h>
#include <nxt_span.h>

#if (NXT_HAVE_MEMFD_CREATE)

#if (NXT_HAVE_LINUX_MEMFD_H)
#include <linux/memfd.h>
#else
#include <sys/mman.h>
#endif
#include <unistd.h>
#include <sys/syscall.h>

#endif

#include <nxt_port_memory_int.h>


static void nxt_port_broadcast_shm_ack(nxt_task_t *task, nxt_port_t *port,
    void *data);


nxt_inline void
nxt_port_mmap_handler_use(nxt_port_mmap_handler_t *mmap_handler, int i)
{
    int  c;

    c = nxt_atomic_fetch_add(&mmap_handler->use_count, i);

    if (i < 0 && c == -i) {
        if (mmap_handler->hdr != NULL) {
            nxt_mem_munmap(mmap_handler->hdr, PORT_MMAP_SIZE);
            mmap_handler->hdr = NULL;
        }

        if (mmap_handler->fd != -1) {
            nxt_fd_close(mmap_handler->fd);
        }

        nxt_free(mmap_handler);
    }
}


static nxt_port_mmap_t *
nxt_port_mmap_at(nxt_port_mmaps_t *port_mmaps, uint32_t i)
{
    uint32_t         cap;
    nxt_port_mmap_t  *elts;

    if (nxt_fast_path(i < port_mmaps->size)) {
        return port_mmaps->elts + i;
    }

    /*
     * "i" is a segment id from the peer, or the next id of an outgoing
     * segment.  Past NXT_PORT_MMAPS_MAX it is refused before any growth,
     * so a huge id costs nothing.  This also keeps i + 1 in uint32_t.
     */
    if (nxt_slow_path(i >= NXT_PORT_MMAPS_MAX)) {
        return NULL;
    }

    cap = port_mmaps->cap;

    if (cap == 0) {
        cap = i + 1;
    }

    /*
     * Comparing capacities rather than "i + 1 > cap": the latter wraps to
     * 0 for i == UINT32_MAX and silently skips the growth.
     */
    while (cap <= i) {

        if (cap < 16) {
            cap = cap * 2;

        } else {
            /*
             * The 1.5x step overflows uint32_t for large capacities and
             * wraps below the target, so the loop would spin forever with
             * the caller's mutex held.
             */
            if (nxt_slow_path(cap > UINT32_MAX - cap / 2)) {
                return NULL;
            }

            cap = cap + cap / 2;
        }
    }

    if (cap != port_mmaps->cap) {

        /* nxt_realloc() does not free the old array on failure. */
        elts = nxt_realloc(port_mmaps->elts, cap * sizeof(nxt_port_mmap_t));
        if (nxt_slow_path(elts == NULL)) {
            return NULL;
        }

        nxt_memzero(elts + port_mmaps->cap,
                    sizeof(nxt_port_mmap_t) * (cap - port_mmaps->cap));

        port_mmaps->elts = elts;
        port_mmaps->cap = cap;
    }

    if (i + 1 > port_mmaps->size) {
        port_mmaps->size = i + 1;
    }

    return port_mmaps->elts + i;
}


void
nxt_port_mmaps_destroy(nxt_port_mmaps_t *port_mmaps, nxt_bool_t free_elts)
{
    uint32_t         i;
    nxt_port_mmap_t  *port_mmap;

    if (port_mmaps == NULL) {
        return;
    }

    port_mmap = port_mmaps->elts;

    if (port_mmap != NULL) {

        for (i = 0; i < port_mmaps->size; i++) {
            /*
             * The array is indexed by the peer's segment id, so unused
             * slots in the middle are genuinely NULL.
             */
            if (port_mmap[i].mmap_handler != NULL) {
                nxt_port_mmap_handler_use(port_mmap[i].mmap_handler, -1);

                port_mmap[i].mmap_handler = NULL;
            }
        }
    }

    port_mmaps->size = 0;
    port_mmaps->rover = 0;

    if (free_elts != 0) {
        nxt_free(port_mmaps->elts);

        port_mmaps->elts = NULL;
        port_mmaps->cap = 0;
    }
}


#if (NXT_DEBUG)
#define nxt_port_mmap_free_junk(p, size)                                      \
    memset((p), 0xA5, size)
#endif


static void
nxt_port_mmap_buf_completion(nxt_task_t *task, void *obj, void *data)
{
    u_char                   *p;
    nxt_mp_t                 *mp;
    nxt_buf_t                *b, *next;
    nxt_pid_t                src_pid, dst_pid;
    nxt_process_t            *process;
    nxt_chunk_id_t           c;
    nxt_port_mmap_header_t   *hdr;
    nxt_port_mmap_handler_t  *mmap_handler;

    if (nxt_buf_ts_handle(task, obj, data)) {
        return;
    }

    b = obj;

    nxt_assert(data == b->parent);

    mmap_handler = data;

complete_buf:

    hdr = mmap_handler->hdr;

    /*
     * The header lives in a segment the peer still maps writable, so the two
     * pids are snapshotted once here and only the locals are used below:
     * re-reading one after the check is a double fetch the peer can win, and
     * src_pid is what the process lookup below is given.  The other header
     * fields are left as direct reads -- hdr->id only reaches a debug
     * message, and the free map and oosm flag are peer-shared state read
     * through their own accessors by design.
     */
    src_pid = hdr->src_pid;
    dst_pid = hdr->dst_pid;

    if (nxt_slow_path(src_pid != nxt_pid && dst_pid != nxt_pid)) {
        nxt_debug(task, "mmap buf completion: mmap for other process pair "
                  "%PI->%PI", src_pid, dst_pid);

        goto release_buf;
    }

    if (b->is_port_mmap_sent && b->mem.pos > b->mem.start) {
        /*
         * Chunks until b->mem.pos has been sent to other side,
         * let's release rest (if any).
         */
        p = b->mem.pos - 1;
        c = nxt_port_mmap_chunk_id(hdr, p) + 1;
        p = nxt_port_mmap_chunk_start(hdr, c);

    } else {
        p = b->mem.start;
        c = nxt_port_mmap_chunk_id(hdr, p);
    }

#if (NXT_DEBUG)
    nxt_port_mmap_free_junk(p, b->mem.end - p);
#endif

    nxt_debug(task, "mmap buf completion: %p [%p,%uz] (sent=%d), "
              "%PI->%PI,%d,%d", b, b->mem.start, b->mem.end - b->mem.start,
              b->is_port_mmap_sent, src_pid, dst_pid, hdr->id, c);

    while (p < b->mem.end) {
        nxt_port_mmap_set_chunk_free(hdr->free_map, c);

        p += PORT_MMAP_CHUNK_SIZE;
        c++;
    }

    if (dst_pid == nxt_pid
        && nxt_atomic_cmp_set(&hdr->oosm, 1, 0))
    {
        process = nxt_runtime_process_ref(task->thread->runtime, src_pid);

        nxt_process_broadcast_shm_ack(task, process);

        /*
         * Released here rather than at the end of the function: the
         * complete_buf back-edge below re-enters this block once per buffer
         * of the chain, so a release outside it would leak every reference
         * but the last.
         */

        if (process != NULL) {
            nxt_process_use(task, process, -1);
        }
    }

release_buf:

    nxt_port_mmap_handler_use(mmap_handler, -1);

    next = b->next;
    mp = b->data;

    nxt_mp_free(mp, b);
    nxt_mp_release(mp);

    if (next != NULL) {
        b = next;
        mmap_handler = b->parent;

        goto complete_buf;
    }
}


nxt_port_mmap_handler_t *
nxt_port_incoming_port_mmap(nxt_task_t *task, nxt_process_t *process,
    nxt_fd_t fd)
{
    void                     *mem;
    uint32_t                 id;
    nxt_pid_t                src_pid, dst_pid;
    struct stat              mmap_stat;
    nxt_port_mmap_t          *port_mmap;
    nxt_port_mmap_header_t   *hdr;
    nxt_port_mmap_handler_t  *mmap_handler;

    nxt_debug(task, "got new mmap fd #%FD from process %PI",
              fd, process->pid);

    port_mmap = NULL;

    if (fstat(fd, &mmap_stat) == -1) {
        nxt_log(task, NXT_LOG_WARN, "fstat(%FD) failed %E", fd, nxt_errno);

        return NULL;
    }

    /*
     * The peer sizes the segment.  Chunk addressing and every munmap() use
     * the PORT_MMAP_SIZE constant, so a shorter object faults on access and
     * is refused.  A longer one is accepted: only the first PORT_MMAP_SIZE
     * bytes are mapped.  The sender truncates the object to exactly
     * PORT_MMAP_SIZE, but macOS rounds a shm object up to a whole page and
     * PORT_MMAP_SIZE is not a multiple of 16 KiB, so fstat() reports more
     * there.  nxt_port_queue_mmap() checks the queue the same way.
     */
    if (nxt_slow_path(mmap_stat.st_size < (off_t) PORT_MMAP_SIZE)) {
        nxt_log(task, NXT_LOG_WARN, "shared memory segment size %O "
                "from process %PI is less than %uz", mmap_stat.st_size,
                process->pid, (size_t) PORT_MMAP_SIZE);

        return NULL;
    }

    mem = nxt_mem_mmap(NULL, PORT_MMAP_SIZE,
                       PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);

    if (nxt_slow_path(mem == MAP_FAILED)) {
        nxt_log(task, NXT_LOG_WARN, "mmap() failed %E", nxt_errno);

        return NULL;
    }

    hdr = mem;

    /*
     * The header lives in a segment the peer still maps writable, so every
     * field has to be snapshotted before it is validated: re-reading one
     * afterwards is a double fetch the peer can win, and for the segment id
     * that would put an unvalidated value into nxt_port_mmap_at() below.
     */
    src_pid = hdr->src_pid;
    dst_pid = hdr->dst_pid;
    id = hdr->id;

    if (nxt_slow_path(src_pid != process->pid || dst_pid != nxt_pid)) {
        nxt_log(task, NXT_LOG_WARN, "unexpected pid in mmap header detected: "
                "%PI != %PI or %PI != %PI", src_pid, process->pid,
                dst_pid, nxt_pid);

        nxt_mem_munmap(mem, PORT_MMAP_SIZE);

        return NULL;
    }

    if (nxt_slow_path(id >= NXT_PORT_MMAP_MAX_SEGMENTS)) {
        nxt_log(task, NXT_LOG_WARN, "unexpected segment id in mmap header "
                "detected: %uD from process %PI", id, process->pid);

        nxt_mem_munmap(mem, PORT_MMAP_SIZE);

        return NULL;
    }

    mmap_handler = nxt_zalloc(sizeof(nxt_port_mmap_handler_t));
    if (nxt_slow_path(mmap_handler == NULL)) {
        nxt_log(task, NXT_LOG_WARN, "failed to allocate mmap_handler");

        nxt_mem_munmap(mem, PORT_MMAP_SIZE);

        return NULL;
    }

    mmap_handler->hdr = hdr;
    mmap_handler->fd = -1;

    nxt_thread_mutex_lock(&process->incoming.mutex);

    port_mmap = nxt_port_mmap_at(&process->incoming, id);
    if (nxt_slow_path(port_mmap == NULL)) {
        nxt_log(task, NXT_LOG_WARN, "failed to add mmap to incoming array");

        nxt_mem_munmap(mem, PORT_MMAP_SIZE);

        nxt_free(mmap_handler);
        mmap_handler = NULL;

        goto fail;
    }

    /*
     * Nothing stops the peer from reusing a segment id: without releasing
     * the displaced handler its reference would never drop to zero and its
     * mapping would leak for the lifetime of the router.
     */
    if (nxt_slow_path(port_mmap->mmap_handler != NULL)) {
        nxt_port_mmap_handler_use(port_mmap->mmap_handler, -1);
    }

    port_mmap->mmap_handler = mmap_handler;
    nxt_port_mmap_handler_use(mmap_handler, 1);

    hdr->sent_over = 0xFFFFu;

fail:

    nxt_thread_mutex_unlock(&process->incoming.mutex);

    return mmap_handler;
}


static nxt_port_mmap_handler_t *
nxt_port_new_port_mmap(nxt_task_t *task, nxt_port_mmaps_t *mmaps, nxt_int_t n)
{
    void                     *mem;
    nxt_fd_t                 fd;
    nxt_int_t                i;
    nxt_port_mmap_t          *port_mmap;
    nxt_port_mmap_header_t   *hdr;
    nxt_port_mmap_handler_t  *mmap_handler;

    /*
     * The id of the new segment is its index, mmaps->size.  Refused here
     * with its own message; nxt_port_mmap_at() below refuses it too.
     */
    if (nxt_slow_path(mmaps->size >= NXT_PORT_MMAPS_MAX)) {
        nxt_alert(task, "too many port mmaps (%uD), limit is %uD",
                  mmaps->size, NXT_PORT_MMAPS_MAX);

        return NULL;
    }

    mmap_handler = nxt_zalloc(sizeof(nxt_port_mmap_handler_t)
                              + PORT_MMAP_CHUNK_COUNT * sizeof(nxt_atomic_t));
    if (nxt_slow_path(mmap_handler == NULL)) {
        nxt_alert(task, "failed to allocate mmap_handler");

        return NULL;
    }

    mmap_handler->holders = nxt_pointer_to(mmap_handler,
                                           sizeof(nxt_port_mmap_handler_t));

    port_mmap = nxt_port_mmap_at(mmaps, mmaps->size);
    if (nxt_slow_path(port_mmap == NULL)) {
        nxt_alert(task, "failed to add port mmap to mmaps array");

        nxt_free(mmap_handler);
        return NULL;
    }

    fd = nxt_shm_open(task, PORT_MMAP_SIZE);
    if (nxt_slow_path(fd == -1)) {
        goto remove_fail;
    }

    mem = nxt_mem_mmap(NULL, PORT_MMAP_SIZE, PROT_READ | PROT_WRITE,
                       MAP_SHARED, fd, 0);

    if (nxt_slow_path(mem == MAP_FAILED)) {
        nxt_fd_close(fd);
        goto remove_fail;
    }

    mmap_handler->hdr = mem;
    mmap_handler->fd = fd;
    port_mmap->mmap_handler = mmap_handler;
    nxt_port_mmap_handler_use(mmap_handler, 1);

    /* Init segment header. */
    hdr = mmap_handler->hdr;

    nxt_memset(hdr->free_map, 0xFFU, sizeof(hdr->free_map));

    hdr->id = mmaps->size - 1;
    hdr->src_pid = nxt_pid;
    hdr->sent_over = 0xFFFFu;

    /* Mark first chunk as busy */
    for (i = 0; i < n; i++) {
        nxt_port_mmap_set_chunk_busy(hdr->free_map, i);
    }

    /* Mark as busy chunk followed the last available chunk. */
    nxt_port_mmap_set_chunk_busy(hdr->free_map, PORT_MMAP_CHUNK_COUNT);

    nxt_log(task, NXT_LOG_DEBUG, "new mmap #%uD created for %PI -> ...",
            hdr->id, nxt_pid);

    return mmap_handler;

remove_fail:

    nxt_free(mmap_handler);

    mmaps->size--;

    return NULL;
}


nxt_int_t
nxt_shm_open(nxt_task_t *task, size_t size)
{
    nxt_fd_t  fd;

#if (NXT_HAVE_MEMFD_CREATE || NXT_HAVE_SHM_OPEN)

    u_char    *p, name[64];

    p = nxt_sprintf(name, name + sizeof(name), NXT_SHM_PREFIX "unit.%PI.%uxD",
                    nxt_pid, nxt_random(&task->thread->random));
    *p = '\0';

#endif

#if (NXT_HAVE_MEMFD_CREATE)

    fd = syscall(SYS_memfd_create, name, MFD_CLOEXEC);

    if (nxt_slow_path(fd == -1)) {
        nxt_alert(task, "memfd_create(%s) failed %E", name, nxt_errno);

        return -1;
    }

    nxt_debug(task, "memfd_create(%s): %FD", name, fd);

#elif (NXT_HAVE_SHM_OPEN_ANON)

    fd = shm_open(SHM_ANON, O_RDWR, 0600);
    if (nxt_slow_path(fd == -1)) {
        nxt_alert(task, "shm_open(SHM_ANON) failed %E", nxt_errno);

        return -1;
    }

    nxt_debug(task, "shm_open(SHM_ANON): %FD", fd);

#elif (NXT_HAVE_SHM_OPEN)

    /* Just in case. */
    shm_unlink((char *) name);

    fd = shm_open((char *) name, O_CREAT | O_EXCL | O_RDWR, 0600);
    if (nxt_slow_path(fd == -1)) {
        nxt_alert(task, "shm_open(%s) failed %E", name, nxt_errno);

        return -1;
    }

    nxt_debug(task, "shm_open(%s): %FD", name, fd);

    if (nxt_slow_path(shm_unlink((char *) name) == -1)) {
        nxt_log(task, NXT_LOG_WARN, "shm_unlink(%s) failed %E", name,
                nxt_errno);
    }

#else

#error No working shared memory implementation.

#endif

    if (nxt_slow_path(ftruncate(fd, size) == -1)) {
        nxt_alert(task, "ftruncate() failed %E", nxt_errno);

        nxt_fd_close(fd);

        return -1;
    }

    return fd;
}


/*
 * Copies "size" bytes of a segment made by nxt_shm_open() to "dst".  The
 * segment comes from another process, so it is read with pread() and not
 * mapped: the sender can shrink a mapped segment, and a read past its end
 * is SIGBUS.  A short pread() is only an error.
 *
 * macOS has no pread() on a shared memory object and fails it with ESPIPE,
 * so the object is mapped there.  macOS lets an object be sized only once,
 * so the sender cannot shrink it after the size check.
 */

nxt_int_t
nxt_shm_read(nxt_task_t *task, nxt_fd_t fd, void *dst, size_t size)
{
    ssize_t      n;

#if (NXT_MACOSX)
    void         *mem;
    struct stat  st;
#endif

    n = pread(fd, dst, size, 0);

    if (nxt_fast_path(n == (ssize_t) size)) {
        return NXT_OK;
    }

    if (n != -1) {
        nxt_alert(task, "pread(%FD) read %z of %uz bytes", fd, n, size);
        return NXT_ERROR;
    }

#if (NXT_MACOSX)

    if (nxt_errno == ESPIPE) {

        if (nxt_slow_path(fstat(fd, &st) != 0)) {
            nxt_alert(task, "fstat(%FD) failed %E", fd, nxt_errno);
            return NXT_ERROR;
        }

        /* A pipe or a socket gives ESPIPE too; mmap() refuses those. */

        if (nxt_slow_path(st.st_size < (off_t) size)) {
            nxt_alert(task, "shared memory %FD is smaller than %uz bytes",
                      fd, size);
            return NXT_ERROR;
        }

        mem = nxt_mem_mmap(NULL, size, PROT_READ, MAP_SHARED, fd, 0);
        if (nxt_slow_path(mem == MAP_FAILED)) {
            return NXT_ERROR;
        }

        nxt_memcpy(dst, mem, size);
        nxt_mem_munmap(mem, size);

        return NXT_OK;
    }

#endif

    nxt_alert(task, "pread(%FD) failed %E", fd, nxt_errno);

    return NXT_ERROR;
}


/*
 * Under the mutex of the segments, together with the allocation of the
 * chunks: nxt_port_mmaps_reclaim() must not see a chunk of a new buffer with
 * the holder that it had before.
 */

nxt_inline void
nxt_port_mmap_hold(nxt_port_mmap_handler_t *mmap_handler, nxt_chunk_id_t c,
    size_t n, nxt_buf_t *b)
{
    while (n != 0) {
        nxt_atomic_store(&mmap_handler->holders[c], (nxt_atomic_uint_t) b);
        c++;
        n--;
    }
}


static nxt_port_mmap_handler_t *
nxt_port_mmap_get(nxt_task_t *task, nxt_port_mmaps_t *mmaps, nxt_chunk_id_t *c,
    nxt_int_t n, nxt_buf_t *b)
{
    uint32_t                 k, start, idx;
    nxt_int_t                i, res, nchunks;
    nxt_free_map_t           *free_map;
    nxt_port_mmap_t          *port_mmap;
    nxt_port_mmap_header_t   *hdr;
    nxt_port_mmap_handler_t  *mmap_handler;

    nxt_thread_mutex_lock(&mmaps->mutex);

    if (nxt_slow_path(mmaps->elts == NULL || mmaps->size == 0)) {
        goto end;
    }

    start = (mmaps->rover < mmaps->size) ? mmaps->rover : 0;

    for (k = 0; k < mmaps->size; k++) {
        idx = start + k;
        if (idx >= mmaps->size) {
            idx -= mmaps->size;
        }

        port_mmap = mmaps->elts + idx;
        mmap_handler = port_mmap->mmap_handler;
        hdr = mmap_handler->hdr;

        if (hdr->sent_over != 0xFFFFu) {
            continue;
        }

        *c = 0;

        free_map = hdr->free_map;

        while (nxt_port_mmap_get_free_chunk(free_map, c)) {
            nchunks = 1;

            while (nchunks < n) {
                /* Not up to the sentinel: see nxt_port_mmap_increase_buf(). */
                res = *c + nchunks < PORT_MMAP_CHUNK_COUNT
                      && nxt_port_mmap_chk_set_chunk_busy(free_map,
                                                          *c + nchunks);

                if (res == 0) {
                    for (i = 0; i < nchunks; i++) {
                        nxt_port_mmap_set_chunk_free(free_map, *c + i);
                    }

                    *c += nchunks + 1;
                    nchunks = 0;
                    break;
                }

                nchunks++;
            }

            if (nchunks == n) {
                mmaps->rover = idx;
                goto unlock_return;
            }
        }

        /*
         * No data is published with the flag and setting it twice changes
         * nothing; the clear is the side that uses the compare-and-set result.
         */
        nxt_atomic_store(&hdr->oosm, 1);
    }

    /* TODO introduce port_mmap limit and release wait. */

end:

    *c = 0;
    mmap_handler = nxt_port_new_port_mmap(task, mmaps, n);
    if (nxt_fast_path(mmap_handler != NULL)) {
        mmaps->rover = mmaps->size - 1;
    }

unlock_return:

    if (nxt_fast_path(mmap_handler != NULL)) {
        nxt_port_mmap_hold(mmap_handler, *c, n, b);
    }

    nxt_thread_mutex_unlock(&mmaps->mutex);

    return mmap_handler;
}


static nxt_port_mmap_handler_t *
nxt_port_get_port_incoming_mmap(nxt_task_t *task, nxt_pid_t spid, uint32_t id)
{
    nxt_process_t            *process;
    nxt_port_mmap_handler_t  *mmap_handler;

    /*
     * Referenced, not just found.  This runs on whichever router worker
     * engine received the message, while the router main engine can be
     * releasing the same process; without the reference the mutex locked on
     * the next line can already have been destroyed and freed underneath us.
     */

    process = nxt_runtime_process_ref(task->thread->runtime, spid);
    if (nxt_slow_path(process == NULL)) {
        return NULL;
    }

    nxt_thread_mutex_lock(&process->incoming.mutex);

    if (nxt_fast_path(process->incoming.size > id)) {
        mmap_handler = process->incoming.elts[id].mmap_handler;

        /*
         * Bump refcount under the mutex so the handler cannot be unmapped
         * by a concurrent peer-side close between this lookup and the
         * caller's first dereference of mmap_handler->hdr.  The caller
         * adopts this reference and is responsible for releasing it.
         */
        if (mmap_handler != NULL) {
            nxt_port_mmap_handler_use(mmap_handler, 1);
        }

    } else {
        mmap_handler = NULL;

        nxt_debug(task, "invalid incoming mmap id %uD for pid %PI", id, spid);
    }

    nxt_thread_mutex_unlock(&process->incoming.mutex);

    /*
     * Strictly after the unlock.  If this is the last reference, the release
     * runs nxt_thread_mutex_destroy(&process->incoming.mutex) -- dropping it
     * before the unlock would destroy the mutex this function still holds.
     *
     * The returned handler is unaffected: the reference bumped above is its
     * own, independent of the process, and the caller releases it.
     */

    nxt_process_use(task, process, -1);

    return mmap_handler;
}


nxt_buf_t *
nxt_port_mmap_get_buf(nxt_task_t *task, nxt_port_mmaps_t *mmaps, size_t size)
{
    nxt_mp_t                 *mp;
    nxt_buf_t                *b;
    nxt_int_t                nchunks;
    nxt_chunk_id_t           c;
    nxt_port_mmap_header_t   *hdr;
    nxt_port_mmap_handler_t  *mmap_handler;

    nxt_debug(task, "request %uz bytes shm buffer", size);

    nchunks = (size + PORT_MMAP_CHUNK_SIZE - 1) / PORT_MMAP_CHUNK_SIZE;

    if (nxt_slow_path(nchunks > PORT_MMAP_CHUNK_COUNT)) {
        nxt_alert(task, "requested buffer (%uz) too big", size);

        return NULL;
    }

    b = nxt_buf_mem_ts_alloc(task, task->thread->engine->mem_pool, 0);
    if (nxt_slow_path(b == NULL)) {
        nxt_alert(task, "failed to allocate a buffer for %uz bytes of shared "
                  "memory", size);

        return NULL;
    }

    b->completion_handler = nxt_port_mmap_buf_completion;
    nxt_buf_set_port_mmap(b);

    mmap_handler = nxt_port_mmap_get(task, mmaps, &c, nchunks, b);
    if (nxt_slow_path(mmap_handler == NULL)) {
        mp = task->thread->engine->mem_pool;
        nxt_mp_free(mp, b);
        nxt_mp_release(mp);
        return NULL;
    }

    b->parent = mmap_handler;

    nxt_port_mmap_handler_use(mmap_handler, 1);

    hdr = mmap_handler->hdr;

    b->mem.start = nxt_port_mmap_chunk_start(hdr, c);
    b->mem.pos = b->mem.start;
    b->mem.free = b->mem.start;
    b->mem.end = b->mem.start + nchunks * PORT_MMAP_CHUNK_SIZE;

    nxt_debug(task, "outgoing mmap buf allocation: %p [%p,%uz] %PI->%PI,%uD,%uD",
              b, b->mem.start, b->mem.end - b->mem.start,
              hdr->src_pid, hdr->dst_pid, hdr->id, c);

    return b;
}


nxt_int_t
nxt_port_mmap_increase_buf(nxt_task_t *task, nxt_port_mmaps_t *mmaps,
    nxt_buf_t *b, size_t size, size_t min_size)
{
    size_t                   nchunks, free_size;
    nxt_chunk_id_t           c, start;
    nxt_port_mmap_header_t   *hdr;
    nxt_port_mmap_handler_t  *mmap_handler;

    nxt_debug(task, "request increase %z bytes shm buffer", size);

    if (nxt_slow_path(nxt_buf_is_port_mmap(b) == 0)) {
        nxt_log(task, NXT_LOG_WARN,
                "failed to increase, not a mmap buffer");
        return NXT_ERROR;
    }

    free_size = nxt_buf_mem_free_size(&b->mem);

    if (nxt_slow_path(size <= free_size)) {
        return NXT_OK;
    }

    mmap_handler = b->parent;
    hdr = mmap_handler->hdr;

    start = nxt_port_mmap_chunk_id(hdr, b->mem.end);

    size -= free_size;

    nchunks = (size + PORT_MMAP_CHUNK_SIZE - 1) / PORT_MMAP_CHUNK_SIZE;

    c = start;

    nxt_thread_mutex_lock(&mmaps->mutex);

    /*
     * Try to acquire as much chunks as required.  Not up to the busy
     * sentinel: the peer maps the segment writable and can clear it.
     */
    while (nchunks > 0 && c < PORT_MMAP_CHUNK_COUNT) {

        if (nxt_port_mmap_chk_set_chunk_busy(hdr->free_map, c) == 0) {
            break;
        }

        c++;
        nchunks--;
    }

    if (nchunks != 0
        && min_size > free_size + PORT_MMAP_CHUNK_SIZE * (c - start))
    {
        c--;
        while (c >= start) {
            nxt_port_mmap_set_chunk_free(hdr->free_map, c);
            c--;
        }

        nxt_thread_mutex_unlock(&mmaps->mutex);

        nxt_debug(task, "failed to increase, %uz chunks busy", nchunks);

        return NXT_ERROR;

    } else {
        nxt_port_mmap_hold(mmap_handler, start, c - start, b);

        nxt_thread_mutex_unlock(&mmaps->mutex);

        b->mem.end += PORT_MMAP_CHUNK_SIZE * (c - start);

        return NXT_OK;
    }
}


/*
 * The receiver may have released a chunk already, and another engine may have
 * taken it for a new buffer.  Then the holder is not "b" any more, and the
 * compare-and-set leaves it alone.
 */

void
nxt_port_mmap_buf_sent(nxt_port_t *port, nxt_buf_t *b)
{
    nxt_chunk_id_t           c, last;
    nxt_port_mmap_handler_t  *mmap_handler;

    if (nxt_slow_path(!nxt_buf_is_port_mmap(b) || b->mem.pos == b->mem.start)) {
        return;
    }

    mmap_handler = b->parent;

    if (nxt_slow_path(mmap_handler->holders == NULL)) {
        return;
    }

    c = nxt_port_mmap_chunk_id(mmap_handler->hdr, b->mem.start);
    last = nxt_port_mmap_chunk_id(mmap_handler->hdr, b->mem.pos - 1);

    while (c <= last) {
        (void) nxt_atomic_cmp_set(&mmap_handler->holders[c],
                                  (nxt_atomic_uint_t) b,
                                  NXT_PORT_MMAP_HOLDER(port->pid));
        c++;
    }
}


/*
 * The first chunk of "b", not yet passed on, is still of "b": the receiver can
 * release a chunk, and then it can be taken again.  A released chunk is free,
 * and a chunk that was taken again has another holder.  The holder is written
 * before the chunk is filled and sent, so a reader that has seen what a
 * receiver wrote there, with an acquire load, sees the new holder too.
 */

nxt_bool_t
nxt_port_mmap_buf_held(nxt_buf_t *b)
{
    nxt_chunk_id_t           c;
    nxt_port_mmap_handler_t  *mmap_handler;

    mmap_handler = b->parent;

    if (nxt_slow_path(mmap_handler->holders == NULL)) {
        return 0;
    }

    c = nxt_port_mmap_chunk_id(mmap_handler->hdr, b->mem.start);

    return nxt_port_mmap_get_chunk_busy(mmap_handler->hdr->free_map, c)
           && nxt_atomic_load(&mmap_handler->holders[c])
              == (nxt_atomic_uint_t) b;
}


#if (NXT_LINUX && defined F_OFD_SETLK)
#define NXT_PORT_MMAP_LOCK  1
#endif


#if (NXT_PORT_MMAP_LOCK)

/* The lock of a process is one byte at the offset of its pid. */

static int
nxt_port_mmap_lock(nxt_fd_t fd, int cmd, struct flock *fl, short type,
    nxt_pid_t pid)
{
    nxt_memzero(fl, sizeof(struct flock));

    fl->l_type = type;
    fl->l_whence = SEEK_SET;
    fl->l_start = pid;
    fl->l_len = 1;

    return fcntl(fd, cmd, fl);
}

#endif


/*
 * The pid is checked, because REMOVE_PID comes also for the live workers of a
 * prototype that died, and they release their chunks.  A new process with the
 * same pid can have chunks of a segment that it did not map yet.
 */

nxt_bool_t
nxt_port_mmap_holder_gone(nxt_port_mmap_handler_t *mmap_handler, nxt_pid_t pid)
{
#if (NXT_PORT_MMAP_LOCK)
    struct flock  fl;
#endif

    if (kill(pid, 0) == 0 || nxt_errno != ESRCH) {
        return 0;
    }

#if (NXT_PORT_MMAP_LOCK)

    /* Without the lock of some process, a live child of it is not seen. */

    return !mmap_handler->unlocked
           && nxt_port_mmap_lock(mmap_handler->fd, F_OFD_GETLK, &fl, F_WRLCK,
                                 pid)
              == 0
           && fl.l_type == F_UNLCK;

#else

    /* Without the locks nothing shows that no child lives. */

    return 0;

#endif
}


/*
 * The death of a process does not prove that its chunks are out of use: a
 * child that it forked has the same mapping, and can go on with the request.
 *
 * So each process gets the segment with an open file description of its own,
 * and that has a lock.  A mapping keeps the description after close(), and
 * fork() shares it.  The kernel drops the lock with the last descriptor and
 * the last mapping, in whatever process they are.  The application does not
 * have to know about this.
 *
 * The lock is shared, because a new process can get the pid while a child of
 * the old one still lives.
 */

nxt_fd_t
nxt_port_mmap_fd_dup(nxt_task_t *task, nxt_port_mmap_handler_t *mmap_handler,
    nxt_pid_t pid)
{
#if (NXT_PORT_MMAP_LOCK)

    u_char        name[sizeof("/proc/self/fd/") + NXT_INT_T_LEN];
    nxt_fd_t      fd;
    struct flock  fl;

    (void) nxt_sprintf(name, name + sizeof(name), "/proc/self/fd/%FD%Z",
                       mmap_handler->fd);

    /* Not dup(): that shares the description. */

    fd = open((char *) name, O_RDWR | O_CLOEXEC);

    if (nxt_fast_path(fd != -1
                      && nxt_port_mmap_lock(fd, F_OFD_SETLK, &fl, F_RDLCK, pid)
                         == 0))
    {
        return fd;
    }

    if (!mmap_handler->unlocked) {
        nxt_log(task, NXT_LOG_INFO, "%s(%s) failed %E, a shared memory "
                "segment keeps the chunks of processes that die",
                (fd == -1) ? "open" : "fcntl", name, nxt_errno);
    }

    if (fd != -1) {
        nxt_fd_close(fd);
    }

#endif

    mmap_handler->unlocked = 1;

    return -1;
}


/*
 * A process that dies does not release the chunks that it was sent, and
 * nobody else does: without this they stay busy until the segments go with
 * the application.
 *
 * A segment keeps the chunks while somebody has the lock of the process: see
 * nxt_port_mmap_fd_dup().  A process that never got the segment has no lock,
 * and cannot get the segment any more, because it is dead.
 *
 * All holders are checked, not only the process whose death the router has
 * just learned of: a child can have had its mapping at that time.
 */

void
nxt_port_mmaps_reclaim(nxt_task_t *task, nxt_port_mmaps_t *mmaps)
{
#if (NXT_PORT_MMAP_LOCK)

    uint32_t                 i;
    nxt_pid_t                pid, kept[64];
    nxt_uint_t               k, n, probe;
    nxt_chunk_id_t           c;
    nxt_free_map_t           *free_map;
    nxt_atomic_uint_t        holder, last;
    nxt_port_mmap_handler_t  *mmap_handler;

    n = 0;

    /* The mutex keeps the allocation of chunks away. */

    nxt_thread_mutex_lock(&mmaps->mutex);

    for (i = 0; i < mmaps->size; i++) {
        mmap_handler = mmaps->elts[i].mmap_handler;

        if (mmap_handler->unlocked) {
            continue;
        }

        free_map = mmap_handler->hdr->free_map;
        last = 0;

        /*
         * The holders that keep their chunks.  The chunks of several
         * processes are interleaved, and each process is to be asked about
         * once.
         */
        nxt_memzero(kept, sizeof(kept));

        for (c = 0; c < PORT_MMAP_CHUNK_COUNT; c++) {
            holder = nxt_atomic_load(&mmap_handler->holders[c]);

            /* An even value is the buffer of a message that is not sent. */

            if ((holder & 1) == 0
                || !nxt_port_mmap_get_chunk_busy(free_map, c))
            {
                continue;
            }

            pid = (nxt_pid_t) (holder >> 1);

            k = pid % nxt_nitems(kept);

            /* Pids can collide.  When the table is full, ask again. */

            for (probe = 0;
                 probe < nxt_nitems(kept) && kept[k] != 0 && kept[k] != pid;
                 probe++)
            {
                k = (k + 1) % nxt_nitems(kept);
            }

            if (kept[k] == pid) {
                continue;
            }

            if (holder != last) {
                if (!nxt_port_mmap_holder_gone(mmap_handler, pid)) {
                    kept[k] = pid;
                    continue;
                }

                last = holder;
            }

            nxt_port_mmap_set_chunk_free(free_map, c);
            n++;
        }
    }

    nxt_thread_mutex_unlock(&mmaps->mutex);

    if (n != 0) {
        nxt_log(task, NXT_LOG_INFO,
                "released %ui shm chunks of processes that died", n);
    }

#endif
}


static nxt_buf_t *
nxt_port_mmap_get_incoming_buf(nxt_task_t *task, nxt_port_t *port,
    nxt_pid_t spid, nxt_port_mmap_msg_t *mmap_msg)
{
    size_t                   nchunks;
    nxt_buf_t                *b;
    nxt_port_mmap_header_t   *hdr;
    nxt_port_mmap_handler_t  *mmap_handler;

    mmap_handler = nxt_port_get_port_incoming_mmap(task, spid,
                                                   mmap_msg->mmap_id);
    if (nxt_slow_path(mmap_handler == NULL)) {
        return NULL;
    }

    /*
     * mmap_msg fields originate from a peer process; reject offsets
     * that would point outside the mapped data area before they reach
     * pointer arithmetic below.
     */
    if (nxt_slow_path(!nxt_port_mmap_chunk_range_valid(mmap_msg->chunk_id,
                                                       mmap_msg->size,
                                                       &nchunks)))
    {
        nxt_alert(task, "invalid mmap message from pid %PI: "
                  "chunk_id %uD, size %uD (chunks %uz, max %d)",
                  spid, mmap_msg->chunk_id, mmap_msg->size,
                  nchunks, PORT_MMAP_CHUNK_COUNT);

        nxt_port_mmap_handler_use(mmap_handler, -1);
        return NULL;
    }

    b = nxt_buf_mem_ts_alloc(task, port->mem_pool, 0);
    if (nxt_slow_path(b == NULL)) {
        nxt_port_mmap_handler_use(mmap_handler, -1);
        return NULL;
    }

    b->completion_handler = nxt_port_mmap_buf_completion;

    nxt_buf_set_port_mmap(b);

    hdr = mmap_handler->hdr;

    b->mem.start = nxt_port_mmap_chunk_start(hdr, mmap_msg->chunk_id);
    b->mem.pos = b->mem.start;
    b->mem.free = b->mem.start + mmap_msg->size;
    b->mem.end = b->mem.start + nchunks * PORT_MMAP_CHUNK_SIZE;

    b->parent = mmap_handler;
    /* Adopts the reference taken by nxt_port_get_port_incoming_mmap(). */

    nxt_debug(task, "incoming mmap buf allocation: %p [%p,%uz] %PI->%PI,%d,%d",
              b, b->mem.start, b->mem.end - b->mem.start,
              hdr->src_pid, hdr->dst_pid, hdr->id, mmap_msg->chunk_id);

    return b;
}


void
nxt_port_mmap_write(nxt_task_t *task, nxt_port_t *port,
    nxt_port_send_msg_t *msg, nxt_sendbuf_coalesce_t *sb, void *mmsg_buf)
{
    size_t                   bsize;
    nxt_buf_t                *bmem;
    nxt_uint_t               i;
    nxt_port_mmap_msg_t      *mmap_msg;
    nxt_port_mmap_header_t   *hdr;
    nxt_port_mmap_handler_t  *mmap_handler;

    nxt_debug(task, "prepare %z bytes message for transfer to process %PI "
                    "via shared memory", sb->size, port->pid);

    bsize = sb->niov * sizeof(nxt_port_mmap_msg_t);
    mmap_msg = mmsg_buf;

    bmem = msg->buf;

    for (i = 0; i < sb->niov; i++, mmap_msg++) {

        /* Lookup buffer which starts current iov_base. */
        while (bmem && sb->iobuf[i].iov_base != bmem->mem.pos) {
            bmem = bmem->next;
        }

        if (nxt_slow_path(bmem == NULL)) {
            nxt_log_error(NXT_LOG_ERR, task->log,
                          "failed to find buf for iobuf[%d]", i);
            return;
            /* TODO clear b and exit */
        }

        mmap_handler = bmem->parent;
        hdr = mmap_handler->hdr;

        mmap_msg->mmap_id = hdr->id;
        mmap_msg->chunk_id = nxt_port_mmap_chunk_id(hdr, bmem->mem.pos);
        mmap_msg->size = sb->iobuf[i].iov_len;

        nxt_debug(task, "mmap_msg={%D, %D, %D} to %PI",
                  mmap_msg->mmap_id, mmap_msg->chunk_id, mmap_msg->size,
                  port->pid);
    }

    sb->iobuf[0].iov_base = mmsg_buf;
    sb->iobuf[0].iov_len = bsize;
    sb->niov = 1;
    sb->size = bsize;

    msg->port_msg.mmap = 1;
}


/*
 * The buffers of an mmap message carry an array of nxt_port_mmap_msg_t
 * written by the peer, which may be an untrusted application process.  The
 * array is walked with nxt_span_copy(), so a buffer whose length is not a
 * whole number of records -- a partial tail of 1 to 11 bytes -- is refused
 * at the tail instead of being read as a record that runs past mem.free.
 * Each record is copied out before any field is used; the fields are then
 * bounds-checked by nxt_port_mmap_get_incoming_buf(): mmap_id against the
 * sender's incoming segments, chunk_id and size by
 * nxt_port_mmap_chunk_range_valid().
 */

void
nxt_port_mmap_read(nxt_task_t *task, nxt_port_recv_msg_t *msg)
{
    nxt_buf_t            *b, **pb;
    nxt_span_t           span;
    nxt_port_mmap_msg_t  mmap_msg;

    pb = &msg->buf;
    msg->size = 0;

    for (b = msg->buf; b != NULL; b = b->next) {

        nxt_span_init(&span, b->mem.pos, b->mem.free);

        while (nxt_span_len(&span) != 0) {

            if (nxt_slow_path(nxt_span_copy(&span, &mmap_msg,
                                            sizeof(nxt_port_mmap_msg_t))
                              != 0))
            {
                nxt_alert(task, "invalid mmap message from pid %PI: "
                          "%uz trailing bytes are not a whole record",
                          msg->port_msg.pid, nxt_span_len(&span));

                break;
            }

            nxt_debug(task, "mmap_msg={%D, %D, %D} from %PI",
                      mmap_msg.mmap_id, mmap_msg.chunk_id, mmap_msg.size,
                      msg->port_msg.pid);

            *pb = nxt_port_mmap_get_incoming_buf(task, msg->port,
                                                 msg->port_msg.pid, &mmap_msg);
            if (nxt_slow_path(*pb == NULL)) {
                nxt_log_error(NXT_LOG_ERR, task->log,
                              "failed to get mmap buffer");

                break;
            }

            msg->size += mmap_msg.size;
            pb = &(*pb)->next;

            /* Mark original buf as complete. */
            b->mem.pos += sizeof(nxt_port_mmap_msg_t);
        }
    }
}


nxt_port_method_t
nxt_port_mmap_get_method(nxt_task_t *task, nxt_port_t *port, nxt_buf_t *b)
{
    nxt_port_method_t  m;

    m = NXT_PORT_METHOD_ANY;

    for (/* void */; b != NULL; b = b->next) {
        if (nxt_buf_used_size(b) == 0) {
            /* empty buffers does not affect method */
            continue;
        }

        if (nxt_buf_is_port_mmap(b)) {
            if (m == NXT_PORT_METHOD_PLAIN) {
                nxt_log_error(NXT_LOG_ERR, task->log,
                              "mixing plain and mmap buffers, "
                              "using plain mode");

                break;
            }

            if (m == NXT_PORT_METHOD_ANY) {
                nxt_debug(task, "using mmap mode");

                m = NXT_PORT_METHOD_MMAP;
            }
        } else {
            if (m == NXT_PORT_METHOD_MMAP) {
                nxt_log_error(NXT_LOG_ERR, task->log,
                              "mixing mmap and plain buffers, "
                              "switching to plain mode");

                m = NXT_PORT_METHOD_PLAIN;

                break;
            }

            if (m == NXT_PORT_METHOD_ANY) {
                nxt_debug(task, "using plain mode");

                m = NXT_PORT_METHOD_PLAIN;
            }
        }
    }

    return m;
}


void
nxt_process_broadcast_shm_ack(nxt_task_t *task, nxt_process_t *process)
{
    nxt_port_t     *port;
    nxt_runtime_t  *rt;

    if (nxt_slow_path(process == NULL)) {
        return;
    }

    rt = task->thread->runtime;

    /*
     * This runs on any engine -- most often a worker engine, from
     * nxt_port_mmap_buf_completion() -- while the app port's teardown runs on
     * the router's main thread.  The caller holds a reference to the process,
     * not to the port, so the port has to be looked up, and a reference taken
     * from a lookup can land on a port whose count already reached zero:
     * nxt_port_post() below does an unconditional increment, and
     * nxt_port_release() would by then be destroying the port's memory pool
     * (issue #195 -- the `port->use_count == 0` assertion in a debug build,
     * a use-after-free of the port and of the work item in a release one).
     *
     * rt->processes_mutex is the lock nxt_port_release() unlinks the port
     * under, so reading process->ports and try-referencing the port under it
     * cannot observe a port that is being released: either the try-ref wins
     * and the port is alive for as long as this function holds it, or the
     * port is already dying and there is nothing to acknowledge -- the
     * process is going away and the app will not wait for shared memory
     * again.
     *
     * Only the lookup is done under the mutex.  Everything after it takes
     * other locks (nxt_process_use() takes this very mutex), and
     * rt->processes_mutex is a leaf -- see nxt_process_use().
     */

    nxt_thread_mutex_lock(&rt->processes_mutex);

    port = NULL;

    if (!nxt_queue_is_empty(&process->ports)) {
        port = nxt_process_port_first(process);

        if (port->type != NXT_PROCESS_APP || !nxt_port_use_unless_zero(port)) {
            port = NULL;
        }
    }

    nxt_thread_mutex_unlock(&rt->processes_mutex);

    if (port == NULL) {
        return;
    }

    /*
     * The process is handed to another engine as a bare pointer and is
     * dereferenced there, so the posted handler needs a reference of its
     * own and drops it when it is done.  nxt_port_post() returns NXT_OK
     * both when it queues the handler and when it calls it inline on the
     * current engine, and the handler owns the reference either way; only
     * the NXT_ERROR case leaves nothing to run, so only that case has to
     * be undone here.  The inline call is safe: the caller still holds
     * its own reference, so this one cannot be the last.
     */

    nxt_process_use(task, process, 1);

    if (nxt_slow_path(nxt_port_post(task, port, nxt_port_broadcast_shm_ack,
                                    process) != NXT_OK))
    {
        nxt_process_use(task, process, -1);
    }

    /*
     * nxt_port_post() took its own reference on success, so the lookup
     * reference is dropped here either way.  It is dropped after the post so
     * that the port cannot be released between the try-ref and the post.
     */

    nxt_port_use(task, port, -1);
}


static void
nxt_port_broadcast_shm_ack(nxt_task_t *task, nxt_port_t *port, void *data)
{
    nxt_process_t  *process;

    process = data;

    /*
     * A port of a dead process stays in process->ports while an in-flight
     * request still holds a reference to it.  nxt_port_close() sets pair[1]
     * to -1, and nobody needs a message there any more.  So skip a closed port.
     *
     * The check does not race.  This handler runs on port->engine.
     * nxt_port_write_enable() sets port->engine to the engine that creates
     * the port.  The router creates an application port in
     * nxt_port_new_port_handler() while the main engine reads the router's
     * own port, so port->engine is the main engine.  nxt_port_close() runs
     * on the main engine too.
     */

    nxt_queue_each(port, &process->ports, nxt_port_t, link) {

        if (port->pair[1] == -1) {
            nxt_debug(task, "port %PI:%d closed, no shm ack", port->pid,
                      port->id);
            continue;
        }

        (void) nxt_port_socket_write(task, port, NXT_PORT_MSG_SHM_ACK,
                                     -1, 0, 0, NULL);
    } nxt_queue_loop;

    nxt_process_use(task, process, -1);
}


#if (NXT_TESTS)

/*
 * The static growth and creation paths, for
 * src/test/nxt_port_mmaps_max_test.c.
 */

nxt_port_mmap_t *
nxt_port_test_mmap_at(nxt_port_mmaps_t *mmaps, uint32_t i)
{
    return nxt_port_mmap_at(mmaps, i);
}


nxt_port_mmap_handler_t *
nxt_port_test_new_port_mmap(nxt_task_t *task, nxt_port_mmaps_t *mmaps,
    nxt_int_t n)
{
    return nxt_port_new_port_mmap(task, mmaps, n);
}

#endif
