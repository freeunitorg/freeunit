/*
 * Copyright (C) FreeUnit contributors.
 */

/*
 * The proxy sends an upstream body to a chunked client, and the allocation of
 * the chunk header or of the last chunk fails.  The send then calls
 * nxt_http_proxy_error(), which closes an open peer.  The reference of the
 * peer to the request pool must be released once, and the completion of the
 * body buffer must not read the peer after the pool is destroyed.
 */

#include <nxt_router.h>
#include <nxt_http.h>
#include <nxt_h1proto.h>
#include <nxt_upstream.h>
#include "nxt_tests.h"


/* The pool cleanup: it stands for a new use of the memory of the peer. */

static void
nxt_http_proxy_send_test_reuse(nxt_task_t *task, void *obj, void *data)
{
    nxt_http_peer_t  *peer;

    peer = obj;
    peer->closed = 0;
}


/* The last buffer releases the reference of the request, as its end does. */

static void
nxt_http_proxy_send_test_last(nxt_task_t *task, void *obj, void *data)
{
    nxt_mp_release(data);
}


static int
nxt_http_proxy_send_test_case(nxt_thread_t *thr, uint8_t closed)
{
    void                *obj, *data;
    uint32_t            retain;
    nxt_mp_t            *mp;
    nxt_buf_t           *b, last;
    nxt_task_t          *task, *wq_task;
    nxt_conn_t          c;
    nxt_h1proto_t       h1p;
    nxt_http_peer_t     peer;
    nxt_event_engine_t  engine;
    nxt_work_handler_t  handler;
    nxt_http_request_t  r;

    task = thr->task;
    task->thread = thr;

#if (NXT_HAVE_HTTP1_MODULE)
    nxt_http_proto[NXT_HTTP_PROTO_H1] = &nxt_h1p_lib.table;
#endif

    nxt_memzero(&engine, sizeof(nxt_event_engine_t));
    engine.mem_pool = nxt_mp_create(1024, 128, 256, 32);
    mp = nxt_mp_create(1024, 128, 256, 32);
    if (engine.mem_pool == NULL || mp == NULL) {
        return 1;
    }

    nxt_work_queue_cache_create(&engine.work_queue_cache, 16);
    engine.fast_work_queue.cache = &engine.work_queue_cache;
    thr->engine = &engine;

    nxt_memzero(&r, sizeof(nxt_http_request_t));
    nxt_memzero(&c, sizeof(nxt_conn_t));
    nxt_memzero(&h1p, sizeof(nxt_h1proto_t));
    nxt_memzero(&peer, sizeof(nxt_http_peer_t));
    nxt_memzero(&last, sizeof(nxt_buf_t));

    r.task = *task;
    r.mem_pool = mp;
    r.protocol = NXT_HTTP_PROTO_H1;
    r.proto.h1 = &h1p;
    r.header_sent = 1;
    r.peer = &peer;

    h1p.conn = &c;
    h1p.chunked = 1;

    peer.request = &r;
    peer.protocol = NXT_HTTP_PROTO_H1;
    peer.closed = closed;

    /* The peer has its own reference, see nxt_upstream_proxy_handler(). */
    nxt_mp_retain(mp);

    b = nxt_http_proxy_buf_mem_alloc(task, &r, 16);
    if (b == NULL
        || nxt_mp_cleanup(mp, nxt_http_proxy_send_test_reuse, task, &peer,
                          NULL)
           != NXT_OK)
    {
        return 1;
    }

    b->mem.free = nxt_cpymem(b->mem.free, "hello", 5);

    nxt_buf_set_sync(&last);
    nxt_buf_set_last(&last);
    last.completion_handler = nxt_http_proxy_send_test_last;
    last.parent = mp;

    peer.body = b;

    if (closed) {
        /* The body ends here: the last chunk is the allocation that fails. */
        b->next = &last;

    } else {
        /* More body follows: the chunk header is the allocation that fails. */
        r.last = &last;
    }

    nxt_http_test_buf_mem_failures = 1;

    nxt_http_proxy_test_send_body(task, &r);

    /* The request and the body buffer hold the two references left. */
    retain = nxt_mp_test_retain_count(mp);
    if (retain != 2) {
        nxt_log_alert(thr->log, "http proxy send test: closed:%d, pool "
                      "retain count %uD, not 2", (int) closed, retain);
        return 1;
    }

    /* The completions destroy the pool.  A read of the peer then crashes. */

    while (engine.fast_work_queue.head != NULL) {
        handler = nxt_work_queue_pop(&engine.fast_work_queue, &wq_task, &obj,
                                     &data);
        handler(wq_task, obj, data);
    }

    return 0;
}


static void
nxt_http_proxy_send_test_destroyed(nxt_task_t *task, void *obj, void *data)
{
    *(nxt_uint_t *) obj = 1;
}


static void
nxt_http_proxy_send_test_end(nxt_task_t *task, void *obj, void *data)
{
    nxt_mp_release(obj);
}


static void
nxt_http_proxy_send_test_completion(nxt_task_t *task, void *obj, void *data)
{
    *(nxt_uint_t *) data += 1;
}


/*
 * The body is dropped when the end of the request is in the queue already.
 * The pool must stay until the buffers of the body are completed.
 */

static int
nxt_http_proxy_send_test_cancel(nxt_thread_t *thr)
{
    void                *obj, *data;
    nxt_mp_t            *mp;
    nxt_buf_t           b;
    nxt_uint_t          destroyed, completed;
    nxt_task_t          *task, *wq_task;
    nxt_event_engine_t  engine;
    nxt_work_handler_t  handler;
    nxt_http_request_t  r;

    task = thr->task;
    task->thread = thr;

    mp = nxt_mp_create(1024, 128, 256, 32);
    if (mp == NULL) {
        return 1;
    }

    nxt_memzero(&engine, sizeof(nxt_event_engine_t));
    nxt_work_queue_cache_create(&engine.work_queue_cache, 16);
    engine.fast_work_queue.cache = &engine.work_queue_cache;
    engine.task = *task;
    thr->engine = &engine;

    nxt_memzero(&r, sizeof(nxt_http_request_t));
    nxt_memzero(&b, sizeof(nxt_buf_t));

    r.mem_pool = mp;

    destroyed = 0;
    completed = 0;

    if (nxt_mp_cleanup(mp, nxt_http_proxy_send_test_destroyed, task,
                       &destroyed, NULL)
        != NXT_OK)
    {
        return 1;
    }

    b.completion_handler = nxt_http_proxy_send_test_completion;
    b.parent = &completed;

    nxt_work_queue_add(&engine.fast_work_queue, nxt_http_proxy_send_test_end,
                       task, mp, NULL);

    nxt_http_request_body_cancel(task, &r, &b);

    while (engine.fast_work_queue.head != NULL) {
        handler = nxt_work_queue_pop(&engine.fast_work_queue, &wq_task, &obj,
                                     &data);
        handler(wq_task, obj, data);

        if (destroyed && !completed) {
            nxt_log_alert(thr->log, "http proxy send test: the pool is "
                          "destroyed before the body is completed");
            return 1;
        }
    }

    if (!destroyed || completed != 1) {
        nxt_log_alert(thr->log, "http proxy send test: cancel: destroyed:%ui "
                      "completed:%ui", destroyed, completed);
        return 1;
    }

    return 0;
}


static int
nxt_http_proxy_send_test_child(void *data)
{
    return nxt_http_proxy_send_test_case(data, 0)
           || nxt_http_proxy_send_test_case(data, 1)
           || nxt_http_proxy_send_test_cancel(data);
}


nxt_int_t
nxt_http_proxy_send_test(nxt_thread_t *thr)
{
    int  ret;

    ret = nxt_test_in_child(thr, "http proxy send test",
                            nxt_http_proxy_send_test_child, thr);

    NXT_TEST_CHECK(thr->log, ret == 0,
                   "http proxy send test failed: the child gave %d", ret);

    nxt_log_error(NXT_LOG_NOTICE, thr->log, "http proxy send test passed");

    return NXT_OK;
}
