
/*
 * Copyright (C) Igor Sysoev
 * Copyright (C) NGINX, Inc.
 */

#include <nxt_main.h>
#include <nxt_runtime.h>
#include <nxt_application.h>
#include <nxt_main_process.h>
#include "nxt_tests.h"

#if (NXT_LINUX)
#include <malloc.h>
#endif


/*
 * nxt_mp_get() and nxt_mp_zget() promise memory aligned suitably for
 * structures.  They are served by a bump allocator that has no
 * per-allocation alignment step, so the promise only holds if the
 * requested size is rounded up to NXT_MAX_ALIGNMENT: a single odd-sized
 * get() used to leave the page cursor misaligned and every later get()
 * from that page returned a misaligned pointer.  A struct copy or a 64-bit
 * field access through such a pointer faults with SIGBUS on armv7; this
 * test catches the regression on any architecture, no strict-alignment
 * hardware needed.
 */

nxt_int_t
nxt_mp_get_align_test(nxt_thread_t *thr)
{
    void        *p;
    nxt_mp_t    *mp;
    nxt_bool_t  valid;
    nxt_uint_t  i, n;

    /*
     * Sizes deliberately not multiples of NXT_MAX_ALIGNMENT.  On 32-bit
     * platforms 12 is sizeof(nxt_http_static_mtype_t) and 20 is both
     * sizeof(nxt_tstr_t) and sizeof(nxt_list_t) - the sizes of the
     * allocations that actually faulted on armv7.
     */
    static const size_t  sizes[] = {
        1, 2, 3, 5, 7, 9, 12, 17, 20, 23, 31, 33, 45, 63, 100
    };

    const size_t  min_chunk_size = 16;
    const size_t  page_size = 128;
    const size_t  page_alignment = 128;
    const size_t  cluster_size = page_size * 8;

    nxt_thread_time_update(thr);
    nxt_log_error(NXT_LOG_NOTICE, thr->log, "mem pool get alignment test "
                  "started, alignment:%uz", (size_t) NXT_MAX_ALIGNMENT);

    valid = nxt_mp_test_sizes(cluster_size, page_alignment, page_size,
                              min_chunk_size);
    if (!valid) {
        return NXT_ERROR;
    }

    mp = nxt_mp_create(cluster_size, page_alignment, page_size, min_chunk_size);
    if (mp == NULL) {
        return NXT_ERROR;
    }

    /*
     * Several passes over the size table so that allocations both stay
     * within a page and spill over into freshly allocated ones.
     */

    for (i = 0; i < 64; i++) {

        for (n = 0; n < nxt_nitems(sizes); n++) {

            p = (i & 1) ? nxt_mp_get(mp, sizes[n])
                        : nxt_mp_zget(mp, sizes[n]);

            if (p == NULL) {
                nxt_log_error(NXT_LOG_NOTICE, thr->log,
                              "mem pool get alignment test failed: "
                              "get(%uz) returned NULL", sizes[n]);
                return NXT_ERROR;
            }

            if (((uintptr_t) p & (NXT_MAX_ALIGNMENT - 1)) != 0) {
                nxt_log_error(NXT_LOG_NOTICE, thr->log,
                              "mem pool get alignment test failed: "
                              "get(%uz) returned %p, not %uz-aligned",
                              sizes[n], p, (size_t) NXT_MAX_ALIGNMENT);
                return NXT_ERROR;
            }
        }

        /* A large allocation takes the nxt_mp_alloc_large() path. */

        p = nxt_mp_get(mp, page_size + 1);

        if (p == NULL || ((uintptr_t) p & (NXT_MAX_ALIGNMENT - 1)) != 0) {
            nxt_log_error(NXT_LOG_NOTICE, thr->log,
                          "mem pool get alignment test failed: "
                          "large get(%uz) returned %p",
                          page_size + 1, p);
            return NXT_ERROR;
        }
    }

    nxt_mp_destroy(mp);

    nxt_thread_time_update(thr);
    nxt_log_error(NXT_LOG_NOTICE, thr->log,
                  "mem pool get alignment test passed");

    return NXT_OK;
}


nxt_int_t
nxt_mp_test(nxt_thread_t *thr, nxt_uint_t runs, nxt_uint_t nblocks,
    size_t max_size)
{
    void          **blocks;
    size_t        total;
    uint32_t      value, size;
    nxt_mp_t      *mp;
    nxt_bool_t    valid;
    nxt_uint_t    i, n;

    const size_t  min_chunk_size = 16;
    const size_t  page_size = 128;
    const size_t  page_alignment = 128;
    const size_t  cluster_size = page_size * 8;

    nxt_thread_time_update(thr);
    nxt_log_error(NXT_LOG_NOTICE, thr->log,
                  "mem pool test started, max:%uz", max_size);

    blocks = nxt_malloc(nblocks * sizeof(void *));
    if (blocks == NULL) {
        return NXT_ERROR;
    }

    valid = nxt_mp_test_sizes(cluster_size, page_alignment, page_size,
                              min_chunk_size);
    if (!valid) {
        return NXT_ERROR;
    }

    mp = nxt_mp_create(cluster_size, page_alignment, page_size, min_chunk_size);
    if (mp == NULL) {
        return NXT_ERROR;
    }

    value = 0;

    for (i = 0; i < runs; i++) {

        total = 0;

        for (n = 0; n < nblocks; n++) {
            value = nxt_murmur_hash2(&value, sizeof(uint32_t));

            size = value & max_size;

            if (size == 0) {
                size++;
            }

            total += size;
            blocks[n] = nxt_mp_alloc(mp, size);

            if (blocks[n] == NULL) {
                nxt_log_error(NXT_LOG_NOTICE, thr->log,
                              "mem pool test failed: %uz", total);
                return NXT_ERROR;
            }
        }

        for (n = 0; n < nblocks; n++) {
            nxt_mp_free(mp, blocks[n]);
        }
    }

    if (!nxt_mp_is_empty(mp)) {
        nxt_log_error(NXT_LOG_NOTICE, thr->log, "mem pool is not empty");
        return NXT_ERROR;
    }

    nxt_mp_destroy(mp);

    nxt_free(blocks);

    nxt_thread_time_update(thr);
    nxt_log_error(NXT_LOG_NOTICE, thr->log, "mem pool test passed");

    return NXT_OK;
}


/*
 * The cluster cache: a thread that destroys a pool keeps the pool's clusters
 * and gives them to its next pools.  The pool geometry is the one of the
 * router's request pool.  The count of nxt_memalign() calls for cluster
 * memory is read through an NXT_TESTS hook in src/nxt_mp.c.
 *
 * The test pins counts, not the safety property.  A reused cluster must never
 * be handed out while a pool that owns it is alive.  That holds because
 * nxt_mp_destroy() runs only when the pool has no live allocation, and this
 * test cannot see a break of that rule.  The AddressSanitizer legs of the CI
 * can see a use of a destroyed pool, because the cache is off there.  They
 * do not run the cache code.  No CI leg runs the other sanitizers that turn
 * the cache off.
 */

#if !(NXT_DEBUG_MEMORY)

#define NXT_MP_CC_POOLS  1000
#define NXT_MP_CC_GUARD  100
#define NXT_MP_CC_LIVE   80

/*
 * The limits of a bin in src/nxt_mp.c: 64 blocks and 128 KiB, which is 32
 * clusters of 4096 bytes.
 */
#define NXT_MP_CC_SAME   64
#define NXT_MP_CC_4K     32


static nxt_mp_t *
nxt_mp_cc_pool(size_t cluster_size, size_t page_size)
{
    u_char    *p;
    nxt_mp_t  *mp;

    mp = nxt_mp_create(cluster_size, 128, page_size, 32);
    if (mp == NULL) {
        return NULL;
    }

    /* A small allocation takes a cluster. */

    p = nxt_mp_alloc(mp, 64);
    if (p == NULL) {
        nxt_mp_destroy(mp);
        return NULL;
    }

    nxt_memset(p, 0xA5, 64);

    return mp;
}


/*
 * The guard of the cache.  Under a sanitizer that tracks freed memory, the
 * cache must be off, or the sanitizer misses a use of a destroyed pool.  The
 * test finds such a sanitizer with its own copy of the compiler checks, not
 * with NXT_HEAP_SANITIZER, so a guard that is removed or broken in nxt_mp.h
 * or nxt_clang.h fails here.  Without a sanitizer and with __thread, the
 * cache must be on, or the cache test below is skipped everywhere.
 * c-tests-asan in build-test.yml runs this test with gcc and with clang.
 */

#if (defined(__SANITIZE_ADDRESS__) || defined(__SANITIZE_HWADDRESS__)        \
     || defined(__SANITIZE_THREAD__))

#define NXT_MP_CC_SANITIZER  1

#elif (defined(__clang__) && defined(__has_feature))

#if (__has_feature(address_sanitizer)                                         \
     || __has_feature(hwaddress_sanitizer)                                    \
     || __has_feature(memory_sanitizer)                                       \
     || __has_feature(thread_sanitizer))
#define NXT_MP_CC_SANITIZER  1
#endif

#endif

#ifndef NXT_MP_CC_SANITIZER
#define NXT_MP_CC_SANITIZER  0
#endif

#if (NXT_HAVE_THREAD_STORAGE_CLASS && !(NXT_MP_CC_SANITIZER)                  \
     && !(NXT_MP_NO_CLUSTER_CACHE))
#define NXT_MP_CC_ON  1
#else
#define NXT_MP_CC_ON  0
#endif


static int
nxt_mp_cluster_cache_guard_child(void *data)
{
    nxt_mp_t      *mp;
    nxt_uint_t    i, n, start, expect;
    nxt_thread_t  *thr;

    thr = data;

    nxt_mp_cluster_cache_drain();

    start = nxt_mp_test_cluster_alloc_count();

    for (i = 0; i < NXT_MP_CC_GUARD; i++) {
        mp = nxt_mp_cc_pool(4096, 512);
        NXT_TEST_CHECK(thr->log, mp != NULL,
                       "mp cluster cache guard test: pool %ui failed", i);
        nxt_mp_destroy(mp);
    }

    n = nxt_mp_test_cluster_alloc_count() - start;

    expect = NXT_MP_CC_ON ? 1 : NXT_MP_CC_GUARD;

    NXT_TEST_CHECK(thr->log, n == expect,
                   "mp cluster cache guard test: the cache must be %s, but "
                   "%ui pools allocated %ui clusters, not %ui",
                   NXT_MP_CC_ON ? "on" : "off", (nxt_uint_t) NXT_MP_CC_GUARD,
                   n, expect);

    nxt_mp_cluster_cache_drain();

    return 0;
}

#endif


#if (NXT_MP_CLUSTER_CACHE)

/*
 * Creates "count" pools at once, then destroys them.  Sets "allocs" to the
 * number of clusters that the pools allocated.
 */

static nxt_int_t
nxt_mp_cc_churn(size_t cluster_size, nxt_uint_t count, nxt_uint_t *allocs)
{
    nxt_mp_t    *live[NXT_MP_CC_LIVE];
    nxt_uint_t  i, n, start;

    start = nxt_mp_test_cluster_alloc_count();

    for (n = 0; n < count && n < NXT_MP_CC_LIVE; n++) {
        live[n] = nxt_mp_cc_pool(cluster_size, (cluster_size == 4096) ? 512
                                                                     : 256);
        if (live[n] == NULL) {
            break;
        }
    }

    *allocs = nxt_mp_test_cluster_alloc_count() - start;

    for (i = 0; i < n; i++) {
        nxt_mp_destroy(live[i]);
    }

    return (n == count) ? NXT_OK : NXT_ERROR;
}


/*
 * Returns the number of blocks that a pool with one large allocation of
 * "size" bytes leaves in an empty cache, or -1 on failure.
 */

static nxt_int_t
nxt_mp_cc_large_cached(size_t size)
{
    void        *p;
    nxt_mp_t    *mp;

    nxt_mp_cluster_cache_drain();

    mp = nxt_mp_create(4096, 128, 512, 32);
    if (mp == NULL) {
        return -1;
    }

    p = nxt_mp_alloc(mp, size);
    if (p != NULL) {
        nxt_memset(p, 0xA5, size);
    }

    nxt_mp_destroy(mp);

    return (p != NULL) ? (nxt_int_t) nxt_mp_test_cluster_cache_count() : -1;
}


/*
 * The large allocations that the cache keeps: the limits of the size, every
 * function that allocates, and the room that they take.
 */

static int
nxt_mp_cluster_cache_large_test(nxt_thread_t *thr)
{
    void        *p, *p2;
    size_t      hdr, size;
    nxt_mp_t    *mp, *live[NXT_MP_CC_LIVE];
    nxt_int_t   ret;
    nxt_uint_t  i, n, kept;

    /* The descriptor size is taken from "size" when "less" is set. */

    static const struct {
        uint16_t   size;
        uint8_t    less;
        uint8_t    cached;
    } limits[] = {
        { 768,                        1, 0 },
        { 768 + 1,                    1, 1 },
        { 768 + sizeof(uintptr_t),    1, 1 },
        { 1023,                       0, 1 },
        { 1024,                       0, 0 },
        { 1025,                       0, 1 },
        { 2048,                       0, 0 },
        { 4096 - sizeof(uintptr_t),   1, 1 },
        { 4096,                       1, 1 },
        { 4096 + 1,                   1, 0 },
        { 4096,                       0, 0 },
    };

    /* The smallest and the largest size of each of the two classes. */

    static const struct {
        uint16_t   small;
        uint16_t   large;
    } classes[] = {
        { 768 + 1,  2048 },
        { 2048 + 1, 4096 },
    };

    hdr = nxt_mp_test_block_size();

    /*
     * The data is rounded up to the size of a pointer and the block
     * descriptor follows it.  The cache keeps a total of more than 768 and
     * at most 4096 bytes, but not a size that is a power of two.
     */

    for (i = 0; i < nxt_nitems(limits); i++) {
        size = limits[i].size - (limits[i].less ? hdr : 0);

        ret = nxt_mp_cc_large_cached(size);

        NXT_TEST_CHECK(thr->log, ret == limits[i].cached,
                       "mp cluster cache test: %uz bytes left %i blocks in "
                       "the cache, not %i", size, ret,
                       (nxt_int_t) limits[i].cached);
    }

    /*
     * A total of up to 2048 bytes takes 2048 bytes, and a larger one takes
     * 4096.  The memory of the smallest allocation of a class is large
     * enough for the largest one, and it returns to the same class.
     */

    for (i = 0; i < nxt_nitems(classes); i++) {
        nxt_mp_cluster_cache_drain();

        mp = nxt_mp_create(4096, 128, 512, 32);
        NXT_TEST_CHECK(thr->log, mp != NULL, "mp cluster cache test: create");

        p = nxt_mp_alloc(mp, classes[i].small - hdr);
        NXT_TEST_CHECK(thr->log, p != NULL, "mp cluster cache test: alloc");

#if (NXT_LINUX)
        NXT_TEST_CHECK(thr->log,
                       malloc_usable_size(p) >= classes[i].large,
                       "mp cluster cache test: a cached allocation has only "
                       "%uz bytes", (size_t) malloc_usable_size(p));
#endif

        nxt_mp_free(mp, p);

        size = classes[i].large - hdr;

        p2 = nxt_mp_alloc(mp, size);
        NXT_TEST_CHECK(thr->log, p2 == p,
                       "mp cluster cache test: %uz bytes did not take the "
                       "memory of the smallest allocation of the class", size);

        nxt_memset(p2, 0x5A, size);
        nxt_mp_free(mp, p2);

        NXT_TEST_CHECK(thr->log,
                       nxt_mp_alloc(mp, classes[i].small - hdr) == p,
                       "mp cluster cache test: the memory of %uz bytes did "
                       "not return to its class", size);

        nxt_mp_destroy(mp);
    }

    /* One byte over 2048 bytes does not take the 2048-byte block. */

    nxt_mp_cluster_cache_drain();

    mp = nxt_mp_create(4096, 128, 512, 32);
    NXT_TEST_CHECK(thr->log, mp != NULL, "mp cluster cache test: create");

    p = nxt_mp_alloc(mp, 1600);
    NXT_TEST_CHECK(thr->log, p != NULL, "mp cluster cache test: alloc");

    nxt_mp_free(mp, p);

    NXT_TEST_CHECK(thr->log,
                   nxt_mp_alloc(mp, 2048 - hdr + 1) != NULL
                   && nxt_mp_test_cluster_cache_count() == 1,
                   "mp cluster cache test: an allocation over 2048 bytes "
                   "took the 2048-byte block");

    nxt_mp_destroy(mp);

    /* The block for the cases below. */

    nxt_mp_cluster_cache_drain();

    mp = nxt_mp_create(4096, 128, 512, 32);
    NXT_TEST_CHECK(thr->log, mp != NULL, "mp cluster cache test: create");

    p = nxt_mp_alloc(mp, 1600);
    NXT_TEST_CHECK(thr->log, p != NULL, "mp cluster cache test: alloc");

    nxt_mp_destroy(mp);

    /* Every function that allocates takes and returns the memory. */

    for (i = 0; i < 6; i++) {
        mp = nxt_mp_create(4096, 128, 512, 32);
        NXT_TEST_CHECK(thr->log, mp != NULL, "mp cluster cache test: create");

        switch (i) {
        case 0:
            p2 = nxt_mp_zalloc(mp, 1600);
            break;

        case 1:
            p2 = nxt_mp_nget(mp, 1600);
            break;

        case 2:
            p2 = nxt_mp_zget(mp, 1600);
            break;

        case 3:
            p2 = nxt_mp_align(mp, NXT_MAX_ALIGNMENT, 1600);
            break;

        case 4:
            /* A smaller alignment takes the same memory. */
            p2 = nxt_mp_align(mp, 1, 1600);
            break;

        default:
            p2 = nxt_mp_zalign(mp, NXT_MAX_ALIGNMENT, 1600);
            break;
        }

        NXT_TEST_CHECK(thr->log,
                       p2 == p && nxt_mp_test_cluster_cache_count() == 0,
                       "mp cluster cache test: allocation function %ui did "
                       "not take the cached memory", i);

        if (i == 0 || i == 2 || i == 5) {
            for (size = 0; size < 1600; size++) {
                NXT_TEST_CHECK(thr->log, ((u_char *) p2)[size] == 0,
                               "mp cluster cache test: reused memory is not "
                               "zeroed at %uz", size);
            }
        }

        nxt_memset(p2, 0xA5, 1600);
        nxt_mp_destroy(mp);

        NXT_TEST_CHECK(thr->log, nxt_mp_test_cluster_cache_count() == 1,
                       "mp cluster cache test: allocation function %ui did "
                       "not return the memory", i);
    }

    /* A bin keeps at most 64 large allocations, and at most 128 KiB. */

    for (n = 0; n < nxt_nitems(classes); n++) {
        nxt_mp_cluster_cache_drain();

        for (i = 0; i < NXT_MP_CC_LIVE; i++) {
            live[i] = nxt_mp_create(4096, 128, 512, 32);
            NXT_TEST_CHECK(thr->log,
                           live[i] != NULL
                           && nxt_mp_alloc(live[i], classes[n].large - hdr)
                              != NULL,
                           "mp cluster cache test: large pool %ui failed", i);
        }

        for (i = 0; i < NXT_MP_CC_LIVE; i++) {
            nxt_mp_destroy(live[i]);
        }

        kept = (n == 0) ? NXT_MP_CC_SAME : NXT_MP_CC_4K;

        NXT_TEST_CHECK(thr->log,
                       nxt_mp_test_cluster_cache_count() == kept,
                       "mp cluster cache test: %ui large allocations are "
                       "cached, not %ui",
                       nxt_mp_test_cluster_cache_count(), kept);
    }

    nxt_mp_cluster_cache_drain();

    return 0;
}


static nxt_atomic_t  nxt_mp_cc_thread_ready;

/* The clusters in the cache of the thread when it starts. */
static nxt_atomic_t  nxt_mp_cc_thread_cached;


/*
 * A thread that destroys a pool and then waits to be canceled.  The cluster
 * of the pool stays in the cache of the thread.
 */

static void
nxt_mp_cc_cancel_thread(void *data)
{
    nxt_mp_t  *mp;

    (void) nxt_atomic_fetch_add(&nxt_mp_cc_thread_cached,
                                nxt_mp_test_cluster_cache_count());

    mp = nxt_mp_cc_pool(4096, 512);
    if (mp != NULL) {
        nxt_mp_destroy(mp);
    }

    (void) nxt_atomic_fetch_add(&nxt_mp_cc_thread_ready, 1);

    for ( ;; ) {
        pthread_testcancel();
        nxt_nanosleep(1000000);
    }
}


static int
nxt_mp_cluster_cache_test_child(void *data)
{
    void                 *p;
    nxt_mp_t             *mp, *mp2;
    nxt_uint_t           i, n, start;
    nxt_thread_t         *thr;
    nxt_thread_link_t    *link;
    nxt_thread_handle_t  handle;

    thr = data;

    nxt_mp_cluster_cache_drain();

    /* 1. Pools created and destroyed one after another. */

    start = nxt_mp_test_cluster_alloc_count();

    for (i = 0; i < NXT_MP_CC_POOLS; i++) {
        mp = nxt_mp_cc_pool(4096, 512);
        NXT_TEST_CHECK(thr->log, mp != NULL,
                       "mp cluster cache test: pool %ui failed", i);
        nxt_mp_destroy(mp);
    }

    n = nxt_mp_test_cluster_alloc_count() - start;

    NXT_TEST_CHECK(thr->log, n == 1,
                   "mp cluster cache test: %ui pools allocated %ui clusters, "
                   "not 1", (nxt_uint_t) NXT_MP_CC_POOLS, n);

    /* 2. A cluster that becomes empty in nxt_mp_free() is kept too. */

    mp = nxt_mp_create(4096, 128, 512, 32);
    NXT_TEST_CHECK(thr->log, mp != NULL, "mp cluster cache test: create");

    start = nxt_mp_test_cluster_alloc_count();

    for (i = 0; i < 100; i++) {
        p = nxt_mp_alloc(mp, 64);
        NXT_TEST_CHECK(thr->log, p != NULL, "mp cluster cache test: alloc");
        nxt_mp_free(mp, p);
    }

    n = nxt_mp_test_cluster_alloc_count() - start;

    nxt_mp_destroy(mp);

    NXT_TEST_CHECK(thr->log, n == 0,
                   "mp cluster cache test: 100 alloc and free pairs "
                   "allocated %ui clusters, not 0", n);

    /* 3. A bin keeps at most 64 clusters, and at most 128 KiB. */

    NXT_TEST_CHECK(thr->log, nxt_mp_cc_churn(4096, 80, &n) == NXT_OK
                   && nxt_mp_cc_churn(4096, 80, &n) == NXT_OK,
                   "mp cluster cache test: churn failed");

    NXT_TEST_CHECK(thr->log, n == 80 - NXT_MP_CC_4K,
                   "mp cluster cache test: 80 pools after 80 destroyed "
                   "allocated %ui 4096-byte clusters, not %ui", n,
                   (nxt_uint_t) (80 - NXT_MP_CC_4K));

    NXT_TEST_CHECK(thr->log, nxt_mp_cc_churn(1024, 80, &n) == NXT_OK
                   && nxt_mp_cc_churn(1024, 80, &n) == NXT_OK,
                   "mp cluster cache test: churn failed");

    NXT_TEST_CHECK(thr->log, n == 80 - NXT_MP_CC_SAME,
                   "mp cluster cache test: 80 pools after 80 destroyed "
                   "allocated %ui 1024-byte clusters, not %ui", n,
                   (nxt_uint_t) (80 - NXT_MP_CC_SAME));

    /*
     * 4. Clusters of one size do not take all the room.  A burst of closed
     *    connections leaves many 1024-byte clusters; a request pool still
     *    gets a 4096-byte one back.
     */

    nxt_mp_cluster_cache_drain();

    NXT_TEST_CHECK(thr->log, nxt_mp_cc_churn(1024, 80, &n) == NXT_OK,
                   "mp cluster cache test: churn failed");

    start = nxt_mp_test_cluster_alloc_count();

    for (i = 0; i < 100; i++) {
        mp = nxt_mp_cc_pool(4096, 512);
        NXT_TEST_CHECK(thr->log, mp != NULL,
                       "mp cluster cache test: pool %ui failed", i);
        nxt_mp_destroy(mp);
    }

    n = nxt_mp_test_cluster_alloc_count() - start;

    NXT_TEST_CHECK(thr->log, n == 1,
                   "mp cluster cache test: 100 pools after 80 1024-byte "
                   "clusters allocated %ui clusters, not 1", n);

    /*
     * 5. The cache has six bins: the headers of the pools and clusters of
     *    256, 512, 1024, 2048 and 3072 bytes take them, and no 4096-byte
     *    cluster finds room.
     */

    nxt_mp_cluster_cache_drain();

    NXT_TEST_CHECK(thr->log,
                   nxt_mp_cc_churn(256, 2, &n) == NXT_OK
                   && nxt_mp_cc_churn(512, 2, &n) == NXT_OK
                   && nxt_mp_cc_churn(1024, 2, &n) == NXT_OK
                   && nxt_mp_cc_churn(2048, 2, &n) == NXT_OK
                   && nxt_mp_cc_churn(3072, 2, &n) == NXT_OK
                   && nxt_mp_cc_churn(4096, 2, &n) == NXT_OK
                   && nxt_mp_cc_churn(4096, 2, &n) == NXT_OK,
                   "mp cluster cache test: churn failed");

    NXT_TEST_CHECK(thr->log, n == 2,
                   "mp cluster cache test: 2 pools without a free bin "
                   "allocated %ui clusters, not 2", n);

    /* 6. A cluster over 4096 bytes is not kept, even with room left. */

    nxt_mp_cluster_cache_drain();

    start = nxt_mp_test_cluster_alloc_count();

    for (i = 0; i < 10; i++) {
        mp = nxt_mp_cc_pool(8192, 1024);
        NXT_TEST_CHECK(thr->log, mp != NULL,
                       "mp cluster cache test: 8192 pool failed");
        nxt_mp_destroy(mp);
    }

    n = nxt_mp_test_cluster_alloc_count() - start;

    NXT_TEST_CHECK(thr->log, n == 10,
                   "mp cluster cache test: 10 pools with 8192-byte clusters "
                   "allocated %ui clusters, not 10", n);

    /*
     * The memory of a large allocation goes to the cache too, from
     * nxt_mp_destroy() and from nxt_mp_free(), and a large allocation of
     * another size takes it.
     */

    nxt_mp_cluster_cache_drain();

    mp = nxt_mp_create(4096, 128, 512, 32);
    NXT_TEST_CHECK(thr->log, mp != NULL,
                   "mp cluster cache test: large pool failed");

    p = nxt_mp_alloc(mp, 1600);
    nxt_mp_destroy(mp);

    NXT_TEST_CHECK(thr->log,
                   p != NULL && nxt_mp_test_cluster_cache_count() == 1,
                   "mp cluster cache test: a destroyed pool did not keep "
                   "its large allocation");

    mp = nxt_mp_create(4096, 128, 512, 32);
    NXT_TEST_CHECK(thr->log, mp != NULL,
                   "mp cluster cache test: large pool failed");

    NXT_TEST_CHECK(thr->log, nxt_mp_alloc(mp, 1200) == p,
                   "mp cluster cache test: a large allocation did not take "
                   "the cached memory");

    nxt_mp_free(mp, p);

    NXT_TEST_CHECK(thr->log, nxt_mp_test_cluster_cache_count() == 1,
                   "mp cluster cache test: nxt_mp_free() did not keep a "
                   "large allocation");

    /* The request object of a 32-bit build is about 1000 bytes. */

    NXT_TEST_CHECK(thr->log, nxt_mp_alloc(mp, 960) == p,
                   "mp cluster cache test: a 960-byte allocation did not "
                   "take the cached memory");

    nxt_mp_free(mp, p);

    NXT_TEST_CHECK(thr->log,
                   nxt_mp_alloc(mp, 600) != NULL
                   && nxt_mp_test_cluster_cache_count() == 1,
                   "mp cluster cache test: a 600-byte allocation took the "
                   "cached memory");

    /*
     * An allocation that does not fit in 2304 bytes takes 4096 bytes.  It
     * leaves the 2048-byte block in the cache, and the other way round.  2800
     * bytes are the header fields of a response with about 30 of them.
     */

    p = nxt_mp_alloc(mp, 2800);

    NXT_TEST_CHECK(thr->log,
                   p != NULL && nxt_mp_test_cluster_cache_count() == 1,
                   "mp cluster cache test: a 2800-byte allocation took "
                   "2048 bytes");

    nxt_memset(p, 0xA5, 2800);
    nxt_mp_free(mp, p);

    NXT_TEST_CHECK(thr->log, nxt_mp_test_cluster_cache_count() == 2,
                   "mp cluster cache test: a 2800-byte allocation was not "
                   "kept");

    NXT_TEST_CHECK(thr->log,
                   nxt_mp_alloc(mp, 3900) == p
                   && nxt_mp_test_cluster_cache_count() == 1,
                   "mp cluster cache test: a 3900-byte allocation did not "
                   "take the cached memory");

    nxt_mp_free(mp, p);

    /*
     * The read buffer of an HTTP/1 connection takes 2304 bytes, not one of
     * the cached blocks of 2048 or of 4096 bytes.
     */

    p = nxt_mp_alloc(mp, 2120);

    NXT_TEST_CHECK(thr->log,
                   p != NULL && nxt_mp_test_cluster_cache_count() == 2,
                   "mp cluster cache test: a 2120-byte allocation took a "
                   "block of another size");

    nxt_mp_free(mp, p);

    NXT_TEST_CHECK(thr->log,
                   nxt_mp_test_cluster_cache_count() == 3
                   && nxt_mp_alloc(mp, 2250) == p,
                   "mp cluster cache test: a 2250-byte allocation did not "
                   "take the 2304-byte block");

    nxt_mp_free(mp, p);

    p = nxt_mp_alloc(mp, 5000);

    NXT_TEST_CHECK(thr->log, p != NULL, "mp cluster cache test: alloc");

    nxt_mp_free(mp, p);

    NXT_TEST_CHECK(thr->log, nxt_mp_test_cluster_cache_count() == 3,
                   "mp cluster cache test: a 5000-byte allocation used the "
                   "cache");

    nxt_mp_cluster_cache_drain();

    p = nxt_mp_alloc(mp, 1600);

    NXT_TEST_CHECK(thr->log, p != NULL, "mp cluster cache test: alloc");

    nxt_mp_free(mp, p);

    /* The cached memory is not aligned enough for this allocation. */

    p = nxt_mp_align(mp, 128, 1600);

    NXT_TEST_CHECK(thr->log,
                   p != NULL && ((uintptr_t) p & 127) == 0
                   && nxt_mp_test_cluster_cache_count() == 1,
                   "mp cluster cache test: a large allocation with 128-byte "
                   "alignment took the cached memory");

    nxt_mp_destroy(mp);

    if (nxt_mp_cluster_cache_large_test(thr) != 0) {
        return 1;
    }

    /* 7. nxt_mp_cluster_cache_drain() empties the cache. */

    mp = nxt_mp_cc_pool(4096, 512);
    NXT_TEST_CHECK(thr->log, mp != NULL, "mp cluster cache test: create");
    nxt_mp_destroy(mp);

    nxt_mp_cluster_cache_drain();

    start = nxt_mp_test_cluster_alloc_count();

    mp = nxt_mp_cc_pool(4096, 512);
    NXT_TEST_CHECK(thr->log, mp != NULL, "mp cluster cache test: create");
    nxt_mp_destroy(mp);

    n = nxt_mp_test_cluster_alloc_count() - start;

    NXT_TEST_CHECK(thr->log, n == 1,
                   "mp cluster cache test: a pool after the drain allocated "
                   "%ui clusters, not 1", n);

    /*
     * 8. The key is the size and the alignment.  A 1024-byte cluster is too
     *    small for a 4096-byte pool.  A cluster with 128-byte alignment is
     *    not aligned enough for a pool with 256-byte alignment.  The first
     *    allocation of a pool is at the start of its cluster.
     */

    nxt_mp_cluster_cache_drain();

    mp = nxt_mp_cc_pool(1024, 256);
    NXT_TEST_CHECK(thr->log, mp != NULL, "mp cluster cache test: create");
    nxt_mp_destroy(mp);

    start = nxt_mp_test_cluster_alloc_count();

    mp = nxt_mp_cc_pool(4096, 512);
    NXT_TEST_CHECK(thr->log, mp != NULL, "mp cluster cache test: create");

    n = nxt_mp_test_cluster_alloc_count() - start;

    NXT_TEST_CHECK(thr->log, n == 1,
                   "mp cluster cache test: a 4096-byte pool after a "
                   "1024-byte cluster allocated %ui clusters, not 1", n);

    nxt_mp_destroy(mp);

    nxt_mp_cluster_cache_drain();

    mp = nxt_mp_cc_pool(4096, 512);
    NXT_TEST_CHECK(thr->log, mp != NULL, "mp cluster cache test: create");
    nxt_mp_destroy(mp);

    start = nxt_mp_test_cluster_alloc_count();

    mp = nxt_mp_create(4096, 256, 512, 32);
    NXT_TEST_CHECK(thr->log, mp != NULL, "mp cluster cache test: create");

    p = nxt_mp_alloc(mp, 64);
    NXT_TEST_CHECK(thr->log, p != NULL, "mp cluster cache test: alloc");

    n = nxt_mp_test_cluster_alloc_count() - start;

    NXT_TEST_CHECK(thr->log, n == 1,
                   "mp cluster cache test: a pool with 256-byte alignment "
                   "after a 128-byte aligned cluster allocated %ui clusters, "
                   "not 1", n);

    NXT_TEST_CHECK(thr->log, ((uintptr_t) p & 255) == 0,
                   "mp cluster cache test: a pool with 256-byte alignment "
                   "got the cluster %p", p);

    nxt_mp_destroy(mp);

    /*
     * 9. A cluster that is freed twice stays in the cache once.  Otherwise
     *    two pools would share it.  The alert in the log is expected.
     */

    nxt_mp_cluster_cache_drain();

    mp = nxt_mp_create(4096, 128, 512, 32);
    NXT_TEST_CHECK(thr->log, mp != NULL, "mp cluster cache test: create");

    p = nxt_memalign(128, 4096);
    NXT_TEST_CHECK(thr->log, p != NULL, "mp cluster cache test: memalign");

    nxt_mp_test_cluster_put_twice(mp, p);
    nxt_mp_destroy(mp);

    start = nxt_mp_test_cluster_alloc_count();

    mp = nxt_mp_cc_pool(4096, 512);
    mp2 = nxt_mp_cc_pool(4096, 512);
    NXT_TEST_CHECK(thr->log, mp != NULL && mp2 != NULL,
                   "mp cluster cache test: create");

    n = nxt_mp_test_cluster_alloc_count() - start;

    NXT_TEST_CHECK(thr->log, n == 1,
                   "mp cluster cache test: two pools after a cluster freed "
                   "twice allocated %ui clusters, not 1", n);

    nxt_mp_destroy(mp);
    nxt_mp_destroy(mp2);

    /*
     * 10. A canceled thread does not call nxt_thread_exit().  Its cleanup
     *     handler frees its cache.
     */

    start = nxt_mp_test_cluster_drain_count();

    link = nxt_zalloc(sizeof(nxt_thread_link_t));
    NXT_TEST_CHECK(thr->log, link != NULL, "mp cluster cache test: link");

    link->start = nxt_mp_cc_cancel_thread;

    NXT_TEST_CHECK(thr->log, nxt_thread_create(&handle, link) == NXT_OK,
                   "mp cluster cache test: thread create");

    /* The thread writes the flag with an atomic add, so read it as one. */
    for (i = 0; nxt_atomic_fetch_add(&nxt_mp_cc_thread_ready, 0) == 0; i++) {
        NXT_TEST_CHECK(thr->log, i < 10000,
                       "mp cluster cache test: the thread did not start");
        nxt_nanosleep(1000000);
    }

    n = nxt_mp_cc_thread_cached;

    NXT_TEST_CHECK(thr->log, n == 0,
                   "mp cluster cache test: a new thread started with %ui "
                   "cached clusters, not 0", n);

    nxt_thread_cancel(handle);
    nxt_thread_wait(handle);

    n = nxt_mp_test_cluster_drain_count() - start;

    NXT_TEST_CHECK(thr->log, n == 1,
                   "mp cluster cache test: a canceled thread freed %ui "
                   "cached clusters, not 1", n);

    nxt_mp_cluster_cache_drain();

    return 0;
}


/* The clusters in the cache when the application starts. */
static nxt_uint_t  nxt_mp_cc_app_cached;


static nxt_int_t
nxt_mp_cc_app_start(nxt_task_t *task, nxt_process_data_t *data)
{
    nxt_mp_cc_app_cached = nxt_mp_test_cluster_cache_count();

    return NXT_OK;
}


/*
 * A process of an application is forked from its prototype and gets a copy of
 * the cache.  nxt_app_setup() must empty it before the application starts.
 */

static int
nxt_mp_cluster_cache_app_test_child(void *data)
{
    nxt_int_t           ret;
    nxt_uint_t          n;
    nxt_thread_t        *thr;
    nxt_process_t       *process;
    nxt_process_init_t  *init;

    thr = data;

    process = nxt_zalloc(sizeof(nxt_process_t) + sizeof(nxt_process_init_t));
    NXT_TEST_CHECK(thr->log, process != NULL,
                   "mp cluster cache app test: process");

    init = nxt_process_init(process);
    *init = nxt_app_process;
    init->start = nxt_mp_cc_app_start;

    NXT_TEST_CHECK(thr->log, nxt_mp_cc_churn(1024, 4, &n) == NXT_OK,
                   "mp cluster cache app test: churn failed");

    n = nxt_mp_test_cluster_cache_count();

    NXT_TEST_CHECK(thr->log, n >= 4,
                   "mp cluster cache app test: the cache has %ui clusters, "
                   "not 4 or more", n);

    nxt_mp_cc_app_cached = n;

    ret = init->setup(thr->task, process);

    NXT_TEST_CHECK(thr->log, ret == NXT_OK,
                   "mp cluster cache app test: setup failed");

    NXT_TEST_CHECK(thr->log, nxt_mp_cc_app_cached == 0,
                   "mp cluster cache app test: the application started with "
                   "%ui cached clusters, not 0", nxt_mp_cc_app_cached);

    nxt_free(process);

    return 0;
}

#endif


nxt_int_t
nxt_mp_cluster_cache_test(nxt_thread_t *thr)
{
#if !(NXT_DEBUG_MEMORY)
    int  rc;

    rc = nxt_test_in_child(thr, "mp cluster cache guard test",
                           nxt_mp_cluster_cache_guard_child, thr);

    NXT_TEST_CHECK(thr->log, rc == 0,
                   "mp cluster cache guard test failed (child status %d)", rc);

    nxt_log_error(NXT_LOG_NOTICE, thr->log,
                  "mp cluster cache guard test passed: the cache is %s",
                  NXT_MP_CC_ON ? "on" : "off");
#else
    nxt_log_error(NXT_LOG_NOTICE, thr->log,
                  "mp cluster cache guard test skipped: the pools of "
                  "NXT_DEBUG_MEMORY have no clusters");
#endif

#if (NXT_MP_CLUSTER_CACHE)
    rc = nxt_test_in_child(thr, "mp cluster cache test",
                           nxt_mp_cluster_cache_test_child, thr);

    NXT_TEST_CHECK(thr->log, rc == 0,
                   "mp cluster cache test failed (child status %d)", rc);

    rc = nxt_test_in_child(thr, "mp cluster cache app test",
                           nxt_mp_cluster_cache_app_test_child, thr);

    NXT_TEST_CHECK(thr->log, rc == 0,
                   "mp cluster cache app test failed (child status %d)", rc);

    nxt_log_error(NXT_LOG_NOTICE, thr->log, "mp cluster cache test passed");

#else
    nxt_log_error(NXT_LOG_NOTICE, thr->log,
                  "mp cluster cache test skipped: the cache is compiled out");
#endif

    return NXT_OK;
}
