
/*
 * Copyright (C) Igor Sysoev
 * Copyright (C) Valentin V. Bartenev
 * Copyright (C) NGINX, Inc.
 */

/*
 * The path of a request to an application and back: the message for the
 * shared queue, the wait for a process, the acknowledgement, the response,
 * the deadline, and the way to another process when one has died.
 */

#include <nxt_router_int.h>
#include <nxt_http.h>
#include <nxt_port_memory_int.h>
#include <nxt_unit_request.h>
#include <nxt_unit_response.h>
#include <nxt_router_request.h>
#include <nxt_app_queue.h>
#include <nxt_checked.h>
#include <nxt_http_compression.h>
#include <nxt_usdt.h>


static void nxt_router_req_headers_ack_handler(nxt_task_t *task,
    nxt_port_recv_msg_t *msg, nxt_request_rpc_data_t *req_rpc_data);
static void nxt_router_app_port_get(nxt_task_t *task, nxt_app_t *app,
    nxt_request_rpc_data_t *req_rpc_data);
static void nxt_router_http_request_error(nxt_task_t *task, void *obj,
    void *data);
static void nxt_router_http_request_done(nxt_task_t *task, void *obj,
    void *data);
static void nxt_router_request_sent(nxt_request_rpc_data_t *req_rpc_data);
static nxt_bool_t nxt_router_request_held(
    nxt_request_rpc_data_t *req_rpc_data);
static nxt_bool_t nxt_router_app_redispatch(nxt_task_t *task,
    nxt_request_rpc_data_t *req_rpc_data);
static void nxt_router_app_resend_handler(nxt_task_t *task, void *obj,
    void *data);
static void nxt_router_app_resend_timer_handler(nxt_task_t *task, void *obj,
    void *data);
static void nxt_router_app_resend(nxt_task_t *task, nxt_http_request_t *r);
static nxt_int_t nxt_router_app_queue_send(nxt_task_t *task,
    nxt_request_rpc_data_t *req_rpc_data, nxt_buf_t *buf, u_char *pos,
    size_t size);
static void nxt_router_app_prepare_request(nxt_task_t *task,
    nxt_request_rpc_data_t *req_rpc_data);
static nxt_buf_t *nxt_router_prepare_msg(nxt_task_t *task,
    nxt_http_request_t *r, nxt_app_t *app, const nxt_str_t *prefix,
    nxt_http_status_t *status);
static void nxt_router_app_timeout(nxt_task_t *task, void *obj, void *data);
static void nxt_http_request_send_body(nxt_task_t *task, void *obj, void *data);
static void nxt_router_http_request_release_post(nxt_task_t *task,
    nxt_http_request_t *r);
static void nxt_router_http_request_release(nxt_task_t *task, void *obj,
    void *data);


static const nxt_http_request_state_t  nxt_http_request_send_state;

extern const nxt_http_request_state_t  nxt_http_websocket;

static const nxt_str_t http_prefix = nxt_string("HTTP_");
static const nxt_str_t empty_prefix = nxt_string("");

static const nxt_str_t  *nxt_app_msg_prefix[] = {
    [NXT_APP_EXTERNAL]  = &empty_prefix,
    [NXT_APP_PYTHON]    = &empty_prefix,
    [NXT_APP_PHP]       = &http_prefix,
    [NXT_APP_PERL]      = &http_prefix,
    [NXT_APP_RUBY]      = &http_prefix,
    [NXT_APP_JAVA]      = &empty_prefix,
    [NXT_APP_WASM]      = &empty_prefix,
    [NXT_APP_WASM_WC]   = &empty_prefix,
};


/*
 * Take the queued request message back from the shared port queue.
 * nxt_app_queue_cancel() (src/nxt_app_queue.h) is a CAS on the queue item's
 * tracking word; nxt_unit_app_queue_recv() runs the same CAS from the worker
 * side, so exactly one of the two wins and a false answer here means a worker
 * claimed the slot first.
 *
 * The CAS runs at most once per request, and the answer is kept in
 * ->msg_info.cancel for the callers that need it afterwards: both outcomes
 * leave the tracking word at 0, so a second CAS would report a claim that
 * never happened and clear ->is_port_mmap_sent on a chunk the worker owns.
 */

nxt_inline nxt_bool_t
nxt_router_msg_retract(nxt_task_t *task, nxt_request_rpc_data_t *req_rpc_data)
{
    nxt_port_t      *app_port;
    nxt_msg_info_t  *msg_info;

    msg_info = &req_rpc_data->msg_info;

    if (msg_info->buf == NULL) {
        return 0;
    }

    if (msg_info->cancel == NXT_MSG_QUEUED) {
        app_port = req_rpc_data->app_port;

        if (app_port == NULL || app_port->id != NXT_SHARED_PORT_ID) {
            /* Acknowledged: the message is the worker's, not the queue's. */
            return 0;
        }

        if (nxt_app_queue_cancel(app_port->queue, msg_info->tracking_cookie,
                                 req_rpc_data->stream))
        {
            msg_info->cancel = NXT_MSG_RETRACTED;

            NXT_USDT(queue__cancel, msg_info->tracking_cookie,
                     req_rpc_data->stream);

            nxt_debug(task, "stream #%uD: cancelled by router",
                      req_rpc_data->stream);

        } else {
            msg_info->cancel = NXT_MSG_CLAIMED;

            nxt_debug(task, "stream #%uD: claimed by a worker",
                      req_rpc_data->stream);
        }
    }

    return msg_info->cancel == NXT_MSG_RETRACTED;
}


/*
 * The deadline that bounds a request until a worker acknowledges it.  With
 * "limits": {"timeout"} that is the timeout.  Without one it is
 * NXT_APP_ACK_TIMEOUT, which nxt_router_app_timeout() applies only once a
 * worker has taken the request.
 */

nxt_inline nxt_msec_t
nxt_router_app_ack_deadline(nxt_app_t *app)
{
    return (app->timeout != 0) ? app->timeout : NXT_APP_ACK_TIMEOUT;
}


/*
 * Whether the request is still in the shared port queue, unclaimed.  Unlike
 * nxt_router_msg_retract() it leaves the request there.
 */

nxt_inline nxt_bool_t
nxt_router_msg_queued(nxt_request_rpc_data_t *req_rpc_data)
{
    nxt_port_t      *app_port;
    nxt_msg_info_t  *msg_info;

    msg_info = &req_rpc_data->msg_info;
    app_port = req_rpc_data->app_port;

    return msg_info->buf != NULL
           && msg_info->cancel == NXT_MSG_QUEUED
           && app_port != NULL
           && app_port->id == NXT_SHARED_PORT_ID
           && nxt_app_queue_queued(app_port->queue, msg_info->tracking_cookie,
                                   req_rpc_data->stream);
}


nxt_inline nxt_bool_t
nxt_router_msg_cancel(nxt_task_t *task, nxt_request_rpc_data_t *req_rpc_data)
{
    nxt_buf_t       *b, *next;
    nxt_bool_t      cancelled, orphan;
    nxt_port_t      *app_port;
    nxt_msg_info_t  *msg_info;

    msg_info = &req_rpc_data->msg_info;

    if (msg_info->buf == NULL) {
        return 0;
    }

    cancelled = nxt_router_msg_retract(task, req_rpc_data);

    /*
     * nxt_router_app_port_close() leaves the headers of a request with a body
     * in a file to the router.  If their process is gone, nobody else releases
     * them after they are passed on below.
     */
    app_port = req_rpc_data->app_port;

    orphan = msg_info->body_fd != -1
             && req_rpc_data->app != NULL
             && app_port != NULL
             && app_port->id != NXT_SHARED_PORT_ID
             && nxt_buf_is_port_mmap(msg_info->buf)
             && nxt_port_mmap_holder_gone(msg_info->buf->parent,
                                          app_port->pid);

    nxt_router_request_sent(req_rpc_data);

    for (b = msg_info->buf; b != NULL; b = next) {
        next = b->next;
        b->next = NULL;

        if (b->is_port_mmap_sent) {
            b->is_port_mmap_sent = cancelled == 0;
        }

        b->completion_handler(task, b, b->parent);
    }

    msg_info->buf = NULL;

    if (orphan) {
        nxt_port_mmaps_reclaim(task, &req_rpc_data->app->outgoing);
    }

    return cancelled;
}


nxt_inline void
nxt_request_rpc_data_unlink(nxt_task_t *task,
    nxt_request_rpc_data_t *req_rpc_data)
{
    nxt_app_t           *app;
    nxt_bool_t          unlinked;
    nxt_http_request_t  *r;

    nxt_router_msg_cancel(task, req_rpc_data);

    app = req_rpc_data->app;

    if (req_rpc_data->app_port != NULL) {
        nxt_router_app_port_release(task, app, req_rpc_data->app_port,
                                    req_rpc_data->apr_action);

        req_rpc_data->app_port = NULL;
    }

    r = req_rpc_data->request;

    if (r != NULL) {
        r->timer_data = NULL;

        nxt_router_http_request_release_post(task, r);

        r->req_rpc_data = NULL;
        req_rpc_data->request = NULL;

        if (app != NULL) {
            unlinked = 0;

            /*
             * The request's own thread clears the flag when it unlinks, so
             * a zero here proves the queue no longer points at the request
             * and the application lock can be skipped.  A one can be stale
             * -- the main thread's drain removes the link but leaves the
             * flag -- so the queue is always re-checked under the lock.  A
             * compare-and-swap both tests and clears, and the
             * acknowledgement's clear, also a compare-and-swap and so a full
             * barrier, orders its removal before any reader that sees the
             * zero.  This clear precedes the removal it guards; the field
             * comment says why that window is safe.
             */
            if (nxt_atomic_cmp_set(&req_rpc_data->app_linked, 1, 0)) {
                nxt_thread_mutex_lock(&app->mutex);

                unlinked = nxt_queue_chk_remove(&r->app_link);

                nxt_thread_mutex_unlock(&app->mutex);
            }

            if (unlinked) {
                nxt_mp_release(r->mem_pool);
            }
        }
    }

    if (app != NULL) {
        nxt_router_app_use(task, app, -1);

        req_rpc_data->app = NULL;
    }

    if (req_rpc_data->msg_info.body_fd != -1) {
        nxt_fd_close(req_rpc_data->msg_info.body_fd);

        req_rpc_data->msg_info.body_fd = -1;
    }

    if (req_rpc_data->rpc_cancel) {
        req_rpc_data->rpc_cancel = 0;

        nxt_port_rpc_cancel(task, task->thread->engine->port,
                            req_rpc_data->stream);
    }
}


#if (NXT_TESTS)

/*
 * Parks a request and arms its deadline, for
 * src/test/nxt_router_app_timeout_test.c.  The test goes through the
 * production call, so a change that stops arming the deadline fails it.
 */

void
nxt_router_test_app_port_get(nxt_task_t *task, nxt_app_t *app,
    nxt_request_rpc_data_t *req_rpc_data)
{
    nxt_router_app_port_get(task, app, req_rpc_data);
}


/* The hand-off of retracted requests to a new process, for the same test. */

void
nxt_router_test_app_resend_post(nxt_task_t *task, nxt_app_t *app)
{
    nxt_router_app_resend_post(task, app);
}


/* The handler a request's err_work runs, for the same test. */

void
nxt_router_test_http_request_error(nxt_task_t *task, void *obj, void *data)
{
    nxt_router_http_request_error(task, obj, data);
}

#endif


/*
 * Decodes the nxt_unit_response_t that an application put into "b".  The
 * buffer is shared memory the application can still write, so every value
 * is read once and checked before use: the field count against the buffer,
 * each sptr with nxt_unit_sptr_in_buf().
 *
 * r->resp fields are read until the access log is written, long after "b" is
 * completed and the application has reused its memory.  So the header part is
 * copied to r->mem_pool first, and the fields point into the copy.  libunit
 * puts the piggybacked content after the last field, so the header part ends
 * there; the sptr offsets are relative and stay valid in the copy.
 *
 * It is a separate function so that a test and the fuzz target
 * (fuzzing/nxt_router_app_response_fuzz.c) can call it with a bare request.
 */

static nxt_int_t
nxt_router_response_header_parse(nxt_task_t *task, nxt_http_request_t *r,
    nxt_buf_t *b)
{
    size_t                b_size, size, count;
    u_char                *p;
    uint32_t              piggyback_length;
    nxt_int_t             ret;
    nxt_unit_field_t      *f, uf;
    nxt_http_field_t      *field;
    nxt_unit_response_t   *resp;

    b_size = nxt_buf_is_mem(b) ? nxt_buf_mem_used_size(&b->mem) : 0;

    if (nxt_slow_path(b_size < sizeof(nxt_unit_response_t)
                       || b_size > UINT32_MAX))
    {
        nxt_alert(task, "response buffer too small: %z", b_size);
        return NXT_ERROR;
    }

    resp = (void *) b->mem.pos;
    size = b_size;
    p = NULL;

    piggyback_length = *(volatile uint32_t *) &resp->piggyback_content_length;

    if (piggyback_length != 0) {
        p = nxt_unit_sptr_in_buf(&resp->piggyback_content, piggyback_length,
                                 b->mem.pos, b_size);
        if (nxt_slow_path(p == NULL
                          || p < b->mem.pos + sizeof(nxt_unit_response_t)))
        {
            nxt_alert(task, "response piggyback content out of bounds");
            return NXT_ERROR;
        }

        size = p - b->mem.pos;
    }

    resp = nxt_mp_alloc(r->mem_pool, size);
    if (nxt_slow_path(resp == NULL)) {
        return NXT_ERROR;
    }

    nxt_memcpy(resp, b->mem.pos, size);

    count = resp->fields_count;

    if (nxt_slow_path(count > (size - sizeof(nxt_unit_response_t))
                              / sizeof(nxt_unit_field_t)))
    {
        nxt_alert(task, "response buffer too small for fields count: %uz",
                  count);
        return NXT_ERROR;
    }

    for (f = resp->fields; f < resp->fields + count; f++) {
        uf = *f;

        if (uf.skip) {
            continue;
        }

        field = nxt_http_resp_field_add(&r->resp, r->mem_pool);

        if (nxt_slow_path(field == NULL)) {
            return NXT_ERROR;
        }

        field->hash = uf.hash;
        field->skip = 0;
        field->hopbyhop = 0;

        field->name_length = uf.name_length;
        field->value_length = uf.value_length;
        field->name = nxt_unit_sptr_in_buf(&f->name, uf.name_length,
                                           resp, size);
        field->value = nxt_unit_sptr_in_buf(&f->value, uf.value_length,
                                            resp, size);

        if (nxt_slow_path(field->name == NULL || field->value == NULL)) {
            nxt_alert(task, "response field sptr out of bounds");
            return NXT_ERROR;
        }

        ret = nxt_http_field_process(field, &nxt_response_fields_hash, r);
        if (nxt_slow_path(ret != NXT_OK)) {
            return NXT_ERROR;
        }

        nxt_debug(task, "header%s: %*s: %*s",
                  (field->skip ? " skipped" : ""),
                  (size_t) field->name_length, field->name,
                  (size_t) field->value_length, field->value);

        if (field->skip) {
            if (r->resp.num_inline_fields > 0
                && field == &r->resp.inline_fields[r->resp.num_inline_fields - 1])
            {
                r->resp.num_inline_fields--;
            } else if (r->resp.fields != NULL && r->resp.fields->last != NULL) {
                r->resp.fields->last->nelts--;
            }
        }
    }

    r->status = resp->status;

    if (p != NULL) {
        b->mem.pos = p;
        b->mem.free = p + piggyback_length;

    } else {
        b->mem.pos = b->mem.free;
    }

    return NXT_OK;
}


#if (NXT_TESTS)

/* For src/test/nxt_router_response_parse_test.c. */

nxt_int_t
nxt_router_test_response_header_parse(nxt_task_t *task,
    nxt_http_request_t *r, nxt_buf_t *b)
{
    return nxt_router_response_header_parse(task, r, b);
}

#endif


static void
nxt_router_response_ready_handler(nxt_task_t *task, nxt_port_recv_msg_t *msg,
    void *data)
{
    nxt_int_t               ret;
    nxt_app_t               *app;
    nxt_buf_t               *b, *next, *out, *last_b, *owned_b;
    nxt_port_t              *app_port;
    nxt_http_status_t       status;
    nxt_http_request_t      *r;
    nxt_request_rpc_data_t  *req_rpc_data;

    /* What "fail:" answers with, unless a branch below knows better. */
    status = NXT_HTTP_SERVICE_UNAVAILABLE;

    /*
     * An application response never legitimately carries a descriptor and
     * this handler does not read msg->fd.  The dispatcher closes what a
     * handler leaves behind, so this is belt and braces; it is here because
     * an application owns its end of the port socket, which makes this the
     * one handler a hostile peer reaches on every single request.
     */
    nxt_port_recv_msg_close_fds(msg);

    req_rpc_data = data;

    r = req_rpc_data->request;
    if (nxt_slow_path(r == NULL)) {
        /*
         * A request the router gave up on.  The answer belongs to nobody and
         * needs no reply, but the last message is the worker saying it is
         * done: this is where the port it was running on may rejoin the idle
         * economy.  A message that is not the last one proves nothing yet;
         * the response can still be streaming.  The same is true for an
         * acknowledgement, whatever its "last" flag says.
         */
        if (msg->port_msg.last != 0
            && msg->port_msg.type != _NXT_PORT_MSG_REQ_HEADERS_ACK)
        {
            nxt_router_app_abandoned_settle(task, req_rpc_data);
        }

        return;
    }

    if (r->error) {
        nxt_request_rpc_data_unlink(task, req_rpc_data);
        return;
    }

    app = req_rpc_data->app;
    nxt_assert(app != NULL);

    if (msg->port_msg.type == _NXT_PORT_MSG_REQ_HEADERS_ACK) {
        nxt_router_req_headers_ack_handler(task, msg, req_rpc_data);

        return;
    }

    last_b = NULL;
    owned_b = NULL;

    b = (msg->size == 0) ? NULL : msg->buf;

    if (msg->port_msg.last != 0) {
        nxt_debug(task, "router data create last buf");

        last_b = nxt_http_buf_last(r);

        nxt_buf_chain_add(&b, last_b);

        req_rpc_data->rpc_cancel = 0;

        if (req_rpc_data->apr_action == NXT_APR_REQUEST_FAILED) {
            req_rpc_data->apr_action = NXT_APR_GOT_RESPONSE;
        }

        nxt_request_rpc_data_unlink(task, req_rpc_data);

    } else if (r->state == &nxt_http_websocket) {
        /*
         * An upgraded WebSocket has had its answer: the frames that follow
         * are a session, however quiet, so the deadline below does not
         * apply (#422).  They are followed for a CLOSE among them, and once
         * a CLOSE went to the client, the router's or the application's,
         * no frame may follow it (RFC 6455 Section 5.5.1): the router's own
         * can wait behind a blocked client socket until its last buffer
         * completes and ends the request, and a frame forwarded meanwhile
         * would be written after it.  So the rest is dropped here, with
         * msg->buf in place for the port to release its shared memory.
         */
        if (b != NULL) {
            /*
             * A closed request has no connection to send to:
             * nxt_http_request_send() would drop the frame, and its shared
             * memory with it.  Leave msg->buf to the port here as well.
             */
            if (nxt_slow_path(r->proto.any == NULL)) {
                nxt_debug(task, "websocket: application frame after the "
                          "request closed dropped");
                return;
            }

            if (nxt_slow_path(r->ws_closed)) {
                nxt_debug(task, "websocket: application frame after a CLOSE "
                          "dropped");
                return;
            }

            nxt_http_websocket_app_frame(r, b);
        }

    } else if (app->timeout != 0) {
        /* The deadline bounds the worker's answer. */
        r->timer.handler = nxt_router_app_timeout;
        r->timer_data = req_rpc_data;
        nxt_timer_add(task->thread->engine, &r->timer, app->timeout);
    }

    if (b == NULL) {
        return;
    }

    if (msg->buf == b) {
        /* Disable instant buffer completion/re-using by port. */
        msg->buf = NULL;

        /*
         * The port will not complete these buffers anymore, track them
         * to release the shared memory they hold on the error path.
         */
        owned_b = b;
    }

    if (r->header_sent) {
        /*
         * Compress the part that just arrived, never the whole of r->out:
         * that chain can still hold output the compressor produced for an
         * earlier part, and the compressor must not be fed its own output.
         * Such a buffer is memory and not sync, so the walk below would
         * take it as application body.  If the earlier part ended the
         * stream (a small body that travelled with the response header
         * does), the second call fails and the response turns into a 503
         * after its header has been committed.
         */
        ret = nxt_http_comp_compress_app_response(task, r, &b);

        /*
         * Link what the compressor gives back into r->out in both cases.
         * On failure that is the part and the rest of the chain, with the
         * request's sync buffer at the tail; the fail path drains r->out
         * and must own it from there, not release it as owned_b.
         */
        nxt_buf_chain_add(&r->out, b);
        owned_b = NULL;
        last_b = NULL;

        if (nxt_slow_path(ret == NXT_ERROR)) {
            goto fail;
        }

        nxt_http_request_send_body(task, r, NULL);

        if (r->state == &nxt_http_websocket && msg->port_msg.last == 0) {
            /* A PONG can wait for the end of the application's frame. */
            nxt_h1p_websocket_pong_next(task, r);
        }

    } else {
        ret = nxt_router_response_header_parse(task, r, b);
        if (nxt_slow_path(ret != NXT_OK)) {
            goto fail;
        }

        if (r->websocket_handshake
            && r->status == NXT_HTTP_SWITCHING_PROTOCOLS)
        {
            /*
             * The session is counted below on the main port of the worker
             * that holds the request.  No worker holds it before the
             * acknowledgement, and the last message of a request has
             * released it above.  Checked here, while "fail:" can still put
             * r->last back.
             */
            app_port = req_rpc_data->app_port;

            if (nxt_slow_path(app_port == NULL
                              || app_port->id == NXT_SHARED_PORT_ID))
            {
                nxt_alert(task, "process %PI sent an upgrade before the "
                          "acknowledgement of the request or in the last "
                          "message of the response", msg->port_msg.pid);
                goto fail;
            }
        }

        if (nxt_buf_mem_used_size(&b->mem) == 0) {
            next = b->next;
            b->next = NULL;

            if (owned_b == b) {
                owned_b = next;
            }

            nxt_work_queue_add(&task->thread->engine->fast_work_queue,
                               b->completion_handler, task, b, b->parent);

            b = next;
        }

        /*
         * Check compression before handing the chain over to r->out, so that
         * the rejection below still owns it and releases it inline.  Both
         * calls read r->resp and the request configuration, never r->out, so
         * the order is free.
         *
         * An application response is always sent with a body, so the two
         * halves run together here.  They are separate calls because the
         * static path has to put precondition evaluation between them: a 406
         * outranks a precondition, but a 304 must not leave an initialised
         * compressor behind (RFC 9110 Sect. 13.2.1).
         */
        ret = nxt_http_comp_check_acceptable(task, r);
        if (ret != NXT_OK) {
            /*
             * No acceptable representation is a fault of the request, not of
             * the server, and it is the one non-NXT_OK result here that is
             * not an error: the release below is still what the chain needs,
             * but the answer is 406 rather than the 503 "fail:" gives
             * everything else.
             */
            if (ret == NXT_HTTP_NOT_ACCEPTABLE) {
                status = NXT_HTTP_NOT_ACCEPTABLE;
            }

            goto fail;
        }

        ret = nxt_http_comp_apply_compression(task, r);
        if (ret != NXT_OK) {
            goto fail;
        }

        if (b != NULL) {
            /*
             * libunit can put the first body part into the headers message,
             * behind the fields.  It goes through the compressor like the
             * parts that follow it, so that the compressor counts it toward
             * the length that ends the stream.  The compressor releases the
             * shared memory of the headers through the fast work queue.  That
             * queue runs after the header send below has copied the fields.
             *
             * The chain is compressed before it reaches r->out.  On failure,
             * the compressor gives back its output, the buffer that failed
             * and the rest of the chain, with the sync buffer at the tail.
             * "fail:" then puts the sync buffer back as r->last, so that the
             * error response can end, and releases the other buffers.
             */
            ret = nxt_http_comp_compress_app_response(task, r, &b);
            if (ret == NXT_ERROR) {
                owned_b = b;
                goto fail;
            }

            nxt_buf_chain_add(&r->out, b);
            owned_b = NULL;
            last_b = NULL;
        }

        /*
         * Only an application response upgrades the client connection.  A
         * 101 that the router builds itself, for example a configured
         * "return": 101, is sent as a plain response: the h1 sender arms the
         * WebSocket reader from this flag only, and the reader starts below
         * after r->state is the WebSocket state, so a frame the client
         * pipelined with the handshake reaches the application instead of
         * re-running the route action for the same request.
         */
        if (r->websocket_handshake
            && r->status == NXT_HTTP_SWITCHING_PROTOCOLS)
        {
            r->websocket_upgrade = 1;
        }

        nxt_http_request_header_send(task, r, nxt_http_request_send_body, NULL);

        if (nxt_slow_path(r->error)) {
            /* For example, a "response_headers" template failed. */
            out = r->out;
            r->out = NULL;

            nxt_http_request_body_cancel(task, r, out);
            return;
        }

        if (r->websocket_upgrade)
        {
            app_port = req_rpc_data->app_port;
            if (nxt_slow_path(app_port == NULL)) {
                goto fail;
            }

            nxt_thread_mutex_lock(&app->mutex);

            app_port->main_app_port->active_websockets++;

            nxt_thread_mutex_unlock(&app->mutex);

            nxt_router_app_port_release(task, app, app_port, NXT_APR_UPGRADE);

            /*
             * The count above is undone by this action, and only by it:
             * nxt_request_rpc_data_unlink() is the one path that runs for a
             * websocket that ends, whichever side ends it, and ->app_port is
             * still this port when it does.
             */
            req_rpc_data->apr_action = NXT_APR_WEBSOCKET_CLOSE;

            nxt_debug(task, "stream #%uD upgrade", req_rpc_data->stream);

            r->state = &nxt_http_websocket;

            /*
             * The 101 arrived as a non-last message, which re-armed the
             * request deadline above; the upgrade ends the request, so the
             * deadline goes with it (#422).
             */
            nxt_timer_disable(task->thread->engine, &r->timer);

            nxt_h1p_websocket_start(task, r);

        } else {
            r->state = &nxt_http_request_send_state;
        }
    }

    return;

fail:

    /*
     * nxt_http_buf_last() above cleared r->last as a side effect.  Put it
     * back before nxt_http_request_error() runs: with headers not yet sent it
     * builds a 503 whose body ends with nxt_http_buf_last(r), and a NULL there
     * leaves the response without an NXT_BUF_SYNC_LAST buffer, so the request
     * never completes and holds the connection until the send timeout.  With
     * headers already sent it instead consumes r->last inline, via
     * nxt_http_request_error_handler() and the protocol discard.  Either way
     * the restore has to come first.
     *
     * This is only a pointer store -- it completes nothing and releases no
     * shared memory -- so it does not disturb the ordering the two release
     * loops below rely on.
     *
     * last_b is NULL at the two sites where the chain reached r->out: there
     * the sync buffer is part of the chain drained below, and taking a second
     * reference to it here would complete it twice.  That pairing is
     * maintained a hundred lines above, so assert it rather than trust it.
     */
    nxt_assert(last_b == NULL || r->out == NULL);

    if (last_b != NULL) {
        r->last = last_b;
    }

    nxt_http_request_error(task, r, status);

    /*
     * Complete the buffers adopted from the port above, if any: nobody else
     * holds them.  Stop at last_b: it is the request's own sync buffer, now
     * owned by r->last again, and completing it here would close the request
     * before the error response has been sent.
     *
     * Completing these buffers hands their memory back to the application.
     * Nothing refers to it: nxt_router_response_header_parse() copied the
     * fields in r->resp.
     */
    while (owned_b != NULL && owned_b != last_b) {
        b = owned_b->next;
        owned_b->next = NULL;
        owned_b->completion_handler(task, owned_b, owned_b->parent);
        owned_b = b;
    }

    /*
     * Once the chain has been linked into r->out it is no longer tracked by
     * owned_b, and nothing else would release it: nxt_http_request_error()
     * installs an error body handler of its own and the protocol discard
     * drains only the connection buffers and r->last.  Nothing in r->out was
     * ever queued on the connection either -- nxt_http_request_send_body()
     * clears r->out before handing the chain to nxt_http_request_send() --
     * so these buffers are owned by the request alone and may be completed
     * here.  A send_body work item already posted by the header send re-reads
     * r->out when it runs and degrades to a no-op.
     *
     * The completions must be deferred rather than run inline like the loop
     * above: this chain can carry the request's own sync buffer, whose
     * completion handler is nxt_router_http_request_done(), and that closes
     * the request and releases r->mem_pool.  Running it here would do so on
     * the line above the nxt_request_rpc_data_unlink() that ends this
     * function.  The loop above may stay inline only because it stops short
     * of that buffer.
     */
    out = r->out;
    r->out = NULL;

    nxt_sendbuf_drain(task, &task->thread->engine->fast_work_queue, out);

    nxt_request_rpc_data_unlink(task, req_rpc_data);
}


static void
nxt_router_req_headers_ack_handler(nxt_task_t *task,
    nxt_port_recv_msg_t *msg, nxt_request_rpc_data_t *req_rpc_data)
{
    int                 res;
    nxt_app_t           *app;
    nxt_buf_t           *b, *next;
    nxt_bool_t          start_process, unlinked, held;
    nxt_port_t          *app_port, *main_app_port;
    nxt_http_request_t  *r;

    held = 0;

    nxt_debug(task, "stream #%uD: got ack from %PI:%d",
              req_rpc_data->stream,
              msg->port_msg.pid, msg->port_msg.reply_port);

    nxt_port_rpc_ex_set_peer(task, msg->port, req_rpc_data,
                             msg->port_msg.pid);

    app = req_rpc_data->app;
    r = req_rpc_data->request;

    nxt_thread_mutex_lock(&app->mutex);

    unlinked = nxt_router_app_request_unpark(&r->app_link, req_rpc_data);

    app_port = nxt_port_hash_find(&app->port_hash, msg->port_msg.pid,
                                  msg->port_msg.reply_port);
    if (nxt_slow_path(app_port == NULL)) {
        nxt_thread_mutex_unlock(&app->mutex);

        nxt_http_request_error(task, r, NXT_HTTP_INTERNAL_SERVER_ERROR);

        if (unlinked) {
            nxt_mp_release(r->mem_pool);
        }

        return;
    }

    main_app_port = app_port->main_app_port;

    start_process = nxt_router_app_port_busy(task, app, main_app_port, "ack");

    main_app_port->active_requests++;

    if (nxt_slow_path(nxt_router_port_slot_free(main_app_port))) {
        /* See nxt_router_app_quit_slot_free(). */
        nxt_atomic_fetch_add(&app->port_hash_count, 1);
    }

    nxt_port_inc_use(app_port);

    nxt_router_app_check(app);
    nxt_thread_mutex_unlock(&app->mutex);

    if (unlinked) {
        nxt_mp_release(r->mem_pool);
    }

    if (start_process) {
        nxt_router_start_app_process(task, app);
    }

    nxt_port_use(task, req_rpc_data->app_port, -1);

    req_rpc_data->app_port = app_port;

    b = req_rpc_data->msg_info.buf;

    if (b != NULL) {
        /*
         * Only now it is known which process took it from the shared queue.
         * With the body in a file, the request can still go to another
         * process, see nxt_router_app_redispatch(): then the router keeps
         * the memory for itself, and passes it on in
         * nxt_router_request_sent().
         */
        if (req_rpc_data->msg_info.body_fd == -1) {
            nxt_port_mmap_buf_sent(app_port, b);
        }

        /* First buffer is already sent.  Start from second. */
        b = b->next;

        req_rpc_data->msg_info.buf->next = NULL;
    }

    if (req_rpc_data->msg_info.body_fd != -1 || b != NULL) {
        nxt_debug(task, "stream #%uD: send body fd %d", req_rpc_data->stream,
                  req_rpc_data->msg_info.body_fd);

        if (req_rpc_data->msg_info.body_fd != -1) {
            lseek(req_rpc_data->msg_info.body_fd, 0, SEEK_SET);
        }

        res = nxt_port_socket_write(task, app_port, NXT_PORT_MSG_REQ_BODY,
                                    req_rpc_data->msg_info.body_fd,
                                    req_rpc_data->stream,
                                    task->thread->engine->port->id, b);

        if (nxt_slow_path(res != NXT_OK)) {
            /*
             * This tail was cut from msg_info.buf above, so
             * nxt_router_msg_cancel() walks a chain that no longer reaches
             * it and nothing else completes it.  Its buffers are chunks of
             * shared memory that no pool teardown reclaims, so return them
             * here.  Queued rather than run inline, as the port layer does
             * when it drops a message of its own.
             */

            while (b != NULL) {
                next = b->next;
                b->next = NULL;

                nxt_work_queue_add(&task->thread->engine->fast_work_queue,
                                   b->completion_handler, task, b, b->parent);

                b = next;
            }

            /*
             * The process died right after it had sent the acknowledgement:
             * its end of the port is closed.  A request that it only held
             * waits here for the REMOVE_PID of the process, which comes
             * after every engine has read its port, and
             * nxt_router_app_redispatch() then sends it again.  The timer
             * below is the bound if no REMOVE_PID comes.
             */
            held = (nxt_port_is_closed(app_port)
                    || nxt_socket_error_level(app_port->socket.error)
                       == NXT_LOG_INFO)
                   && nxt_router_request_held(req_rpc_data);

            if (!held) {
                nxt_http_request_error(task, r,
                                       NXT_HTTP_INTERNAL_SERVER_ERROR);
            }
        }
    }

    if (app->timeout != 0 || held) {
        r->timer.handler = nxt_router_app_timeout;
        r->timer_data = req_rpc_data;
        nxt_timer_add(task->thread->engine, &r->timer,
                      nxt_router_app_ack_deadline(app));

    } else {
        /* The acknowledgement deadline is met; nothing bounds the rest. */
        nxt_timer_disable(task->thread->engine, &r->timer);
    }
}


static const nxt_http_request_state_t  nxt_http_request_send_state
    nxt_aligned(64) =
{
    .error_handler = nxt_http_request_error_handler,
};


static void
nxt_http_request_send_body(nxt_task_t *task, void *obj, void *data)
{
    nxt_buf_t           *out;
    nxt_http_request_t  *r;

    r = obj;

    out = r->out;

    if (out != NULL) {
        r->out = NULL;
        nxt_http_request_send(task, r, out);
    }
}


static void
nxt_router_response_error_handler(nxt_task_t *task, nxt_port_recv_msg_t *msg,
    void *data)
{
    nxt_request_rpc_data_t  *req_rpc_data;

    req_rpc_data = data;

    req_rpc_data->rpc_cancel = 0;

    /*
     * The worker is gone, so whatever the router gave up on it is over.  The
     * settle does nothing unless this request is one of those.
     */
    nxt_router_app_abandoned_settle(task, req_rpc_data);

    if (msg->port_msg.type == _NXT_PORT_MSG_REMOVE_PID
        && nxt_router_app_redispatch(task, req_rpc_data))
    {
        /* The registration stays: nxt_port_rpc_remove_peer(). */
        msg->port_msg.last = 0;

        return;
    }

    /*
     * nxt_router_app_port_close() has done this already.  But this engine
     * could send more to the process until now, so do it again if it did.
     */
    if (msg->port_msg.type == _NXT_PORT_MSG_REMOVE_PID
        && req_rpc_data->app != NULL)
    {
        nxt_router_request_sent(req_rpc_data);

        nxt_port_mmaps_reclaim(task, &req_rpc_data->app->outgoing);
    }

    /* TODO cancel message and return if cancelled. */

    if (req_rpc_data->request != NULL) {
        nxt_http_request_error(task, req_rpc_data->request,
                               NXT_HTTP_SERVICE_UNAVAILABLE);
    }

    nxt_request_rpc_data_unlink(task, req_rpc_data);
}


/*
 * Runs on the request's engine for each request that the death of the last
 * process left unacknowledged; see nxt_router_app_port_close().
 *
 * The rule for running a request again is the retraction, not a guess at
 * what the dead worker did.  The router's CAS on the queue slot succeeds
 * only while the tracking word still holds the request's stream, that is,
 * before any worker's tracking CAS.  Since #889 a worker runs that CAS before
 * it gives the slot back and before it reads the request, so a successful
 * retraction proves that the application never saw the request, and
 * sending it again cannot run it twice, whatever its method.  A failed one
 * means the dead worker took it; it may have run part of it, so it is
 * answered 503 and never sent again, even for GET.
 *
 * A retracted request is not sent again here.  Its original entry stays in
 * the shared queue, marked cancelled, until a reader dequeues and drops it,
 * and no reader exists until the replacement starts; sending now would take
 * a second slot for each request, and with the queue more than half full
 * the sends would fail.  The request is parked in app->requeue_req instead,
 * and nxt_router_app_port_ready() sends it once the replacement has
 * registered: its first dequeues free the cancelled entries.
 */

void
nxt_router_app_requeue_handler(nxt_task_t *task, void *obj, void *data)
{
    nxt_app_t               *app;
    nxt_bool_t              parked;
    nxt_http_request_t      *r;
    nxt_request_rpc_data_t  *req_rpc_data;

    r = obj;
    app = data;

    parked = 0;
    req_rpc_data = r->req_rpc_data;

    if (req_rpc_data != NULL && req_rpc_data->msg_info.buf != NULL) {

        if (nxt_router_msg_retract(task, req_rpc_data)) {
            nxt_debug(task, "stream #%uD: not taken by the last process, "
                      "to be sent again", req_rpc_data->stream);

            /*
             * The memory pool reference becomes the park's again.  A
             * deadline or a client close that comes first finds the request
             * retracted and answers it, and the unlink takes it out of this
             * queue as out of ack_waiting_req.
             */

            req_rpc_data->requeued = 1;

            nxt_thread_mutex_lock(&app->mutex);

            nxt_queue_insert_tail(&app->requeue_req, &r->app_link);
            nxt_atomic_xchg(&req_rpc_data->app_linked, 1);

            nxt_router_app_check(app);
            nxt_thread_mutex_unlock(&app->mutex);

            parked = 1;

        } else {
            nxt_log(task, NXT_LOG_WARN, "app '%V': stream #%uD was taken by "
                    "a process that died before it acknowledged it; the "
                    "request is not run again", &app->name,
                    req_rpc_data->stream);

            nxt_http_request_error(task, r, NXT_HTTP_SERVICE_UNAVAILABLE);

            nxt_request_rpc_data_unlink(task, req_rpc_data);
        }
    }

    if (nxt_atomic_fetch_add(&app->requeue_pending, -1) == 1) {

        if (nxt_slow_path(task->thread->engine->shutdown)) {
            /* Give the reserved start back; its requests are answered. */
            nxt_router_app_start_failed(task, app, 1, 0);

        } else {
            nxt_debug(task, "app '%V': unacknowledged requests checked, "
                      "starting a process", &app->name);

            nxt_router_start_app_process(task, app);
        }
    }

    nxt_router_app_use(task, app, -1);

    /* The last: the task is inside of the request. */

    if (!parked) {
        nxt_mp_release(r->mem_pool);
    }
}


/* libunit has marked the request, see nxt_unit_request_hold(). */

static nxt_bool_t
nxt_router_request_held(nxt_request_rpc_data_t *req_rpc_data)
{
    nxt_buf_t           *buf;
    nxt_unit_request_t  *req;
    nxt_http_request_t  *r;

    buf = req_rpc_data->msg_info.buf;
    r = req_rpc_data->request;

    /*
     * Only a body in a file.  The rest of a body in memory, longer than one
     * segment, goes to the worker with the shared memory that it takes, and
     * cannot be sent again.
     */
    if (buf == NULL
        || r == NULL
        || req_rpc_data->msg_info.body_fd == -1
        || req_rpc_data->app == NULL
        || req_rpc_data->app_port == NULL
        || req_rpc_data->app_port->id == NXT_SHARED_PORT_ID)
    {
        return 0;
    }

    req = (nxt_unit_request_t *) buf->mem.start;

    /*
     * The process can have released the memory, and another request can use
     * it now.  The mark is read first: see the order in
     * nxt_port_mmap_buf_held().  The whole byte is compared, because a debug
     * build fills released memory with 0xA5, which has the bit of the mark.
     */
    return nxt_atomic_load_acquire(&req->tls)
           == (r->tls | NXT_UNIT_REQUEST_HELD)
           && nxt_port_mmap_buf_held(buf);
}


/*
 * The request cannot go to another process any more: the memory of the
 * headers belongs to the process that acknowledged it.
 */

static void
nxt_router_request_sent(nxt_request_rpc_data_t *req_rpc_data)
{
    nxt_buf_t   *buf;
    nxt_port_t  *app_port;

    buf = req_rpc_data->msg_info.buf;
    app_port = req_rpc_data->app_port;

    if (buf != NULL && app_port != NULL && app_port->id != NXT_SHARED_PORT_ID) {
        nxt_port_mmap_buf_sent(app_port, buf);
    }
}


/*
 * The process that acknowledged the request died.  libunit marks a request
 * that it holds until the body comes (nxt_unit_request_hold()): no
 * application code has seen it, so it goes to another process, whatever its
 * method.  Without the mark the application may have run the request, and
 * the caller answers 503.
 *
 * REMOVE_PID comes also for the live processes of a prototype that died, and
 * a child that the process forked can go on in its place.  Either can still
 * run the request, so then it stays with them.  Only the locks of Linux show
 * that no child lives, so on the other systems every request stays.
 *
 * nxt_port_mmaps_reclaim() leaves the headers chunk alone, because the
 * router has not passed it on, see nxt_router_request_sent().  So with the
 * mark, in memory that is still of this request, the chunk is intact.  The
 * body file is still open here: a worker gets a duplicate of the descriptor,
 * and one that only held the request has not read from it.
 *
 * From here on the request is like one that was retracted from the shared
 * queue, and nxt_router_app_resend() does the rest: it starts a process if
 * none is left, and tries again when the queue is full.
 *
 * An application whose processes all die at once, whatever they run, must not
 * keep the router busy with starts for one request.  Hence the limit.
 */

#define NXT_ROUTER_REDISPATCH_MAX    8


static nxt_bool_t
nxt_router_app_redispatch(nxt_task_t *task,
    nxt_request_rpc_data_t *req_rpc_data)
{
    nxt_app_t           *app;
    nxt_buf_t           *buf;
    nxt_port_t          *port;
    nxt_unit_request_t  *req;
    nxt_http_request_t  *r;

    r = req_rpc_data->request;

    if (r == NULL || r->error || r->header_sent
        || task->thread->engine->shutdown
        || req_rpc_data->redispatched == NXT_ROUTER_REDISPATCH_MAX
        || !nxt_router_request_held(req_rpc_data))
    {
        return 0;
    }

    app = req_rpc_data->app;
    port = req_rpc_data->app_port;
    buf = req_rpc_data->msg_info.buf;

    if (!nxt_port_mmap_holder_gone(buf->parent, port->pid)) {
        return 0;
    }

    /*
     * The mark again, now that nobody can write it: a process that was alive
     * at the first look can have started the request and died since.
     */
    if (!nxt_router_request_held(req_rpc_data)) {
        return 0;
    }

    req_rpc_data->redispatched++;

    req = (nxt_unit_request_t *) buf->mem.start;
    nxt_atomic_store(&req->tls, req->tls & ~NXT_UNIT_REQUEST_HELD);

    nxt_log(task, NXT_LOG_NOTICE, "app '%V': process %PI died before it "
            "started stream #%uD, the request goes to another process",
            &app->name, port->pid, req_rpc_data->stream);

    /* As nxt_request_rpc_data_unlink() does; the request keeps the app. */
    nxt_router_app_port_release(task, app, port, req_rpc_data->apr_action);

    nxt_thread_mutex_lock(&app->mutex);

    port = app->shared_port;
    nxt_port_inc_use(port);

    nxt_atomic_fetch_add(&app->active_requests, 1);

    nxt_thread_mutex_unlock(&app->mutex);

    req_rpc_data->app_port = port;
    req_rpc_data->apr_action = NXT_APR_REQUEST_FAILED;
    req_rpc_data->rpc_cancel = 1;
    req_rpc_data->msg_info.cancel = NXT_MSG_RETRACTED;
    req_rpc_data->claimed_expired = 0;
    req_rpc_data->resend_retries = 0;

    if (app->timeout == 0) {
        /* The acknowledgement disarmed it, see nxt_router_app_port_get(). */
        r->timer.handler = nxt_router_app_timeout;
        r->timer_data = req_rpc_data;

        nxt_timer_add(task->thread->engine, &r->timer, NXT_APP_ACK_TIMEOUT);
    }

    /* The reference of the link, see nxt_router_app_port_get(). */
    nxt_mp_retain(r->mem_pool);

    nxt_router_app_resend(task, r);

    return 1;
}


/*
 * Posts every request in app->requeue_req to its own engine to be sent
 * again.  Called by nxt_router_app_port_ready() once a process has
 * registered, and by nxt_router_app_restart_handler(), which also puts the
 * requests of ack_waiting_req there.  Each handler owns the link's memory
 * pool reference, as the drain in nxt_router_app_start_failed() does.
 */

void
nxt_router_app_resend_post(nxt_task_t *task, nxt_app_t *app)
{
    nxt_queue_link_t    *link;
    nxt_http_request_t  *r;

    for ( ;; ) {
        nxt_thread_mutex_lock(&app->mutex);

        if (nxt_queue_is_empty(&app->requeue_req)) {
            nxt_thread_mutex_unlock(&app->mutex);
            return;
        }

        link = nxt_queue_first(&app->requeue_req);

        nxt_queue_remove(link);
        link->next = NULL;

        /*
         * The request is in neither list until nxt_router_app_resend()
         * parks it again, so the idle timer counts it here.  The count
         * holds a reference to the application: the request can be
         * answered and unlinked meanwhile, which drops its own.
         */

        nxt_atomic_fetch_add(&app->resend_pending, 1);

        /*
         * Under the lock: once the request is out of requeue_req, its own
         * unlink no longer waits here and can drop the last other
         * reference to the application.
         */

        nxt_router_app_use(task, app, 1);

        nxt_thread_mutex_unlock(&app->mutex);

        r = nxt_container_of(link, nxt_http_request_t, app_link);

        r->requeue_work.handler = nxt_router_app_resend_handler;
        r->requeue_work.task = r->err_work.task;
        r->requeue_work.obj = r;
        r->requeue_work.data = app;
        r->requeue_work.next = NULL;

        nxt_event_engine_post(r->engine, &r->requeue_work);
    }
}


/*
 * Drop the count that nxt_router_app_resend_post() took, and its reference
 * to the application.  Called on the engine of the request once the request
 * is in ack_waiting_req again, or answered, or swept.  Not on a retry: the
 * request waits in neither list then, so it stays counted until the retry
 * timer runs.  r->requeue_work cannot hold the application: a sweep can
 * post that work again for nxt_router_app_requeue_handler().
 */

static void
nxt_router_app_resend_done(nxt_task_t *task, nxt_http_request_t *r)
{
    nxt_app_t  *app;

    app = r->resend_app;

    if (app == NULL) {
        return;
    }

    r->resend_app = NULL;

    nxt_atomic_fetch_add(&app->resend_pending, -1);

    nxt_router_app_use(task, app, -1);
}


static void
nxt_router_app_resend_handler(nxt_task_t *task, void *obj, void *data)
{
    nxt_http_request_t  *r;

    r = obj;

    /*
     * Set here and not at the post: at that time, an earlier
     * nxt_router_app_resend() can still run for the request.
     */
    r->resend_app = data;

    nxt_router_app_resend(task, r);
}


static void
nxt_router_app_resend_timer_handler(nxt_task_t *task, void *obj, void *data)
{
    nxt_router_app_resend(task,
                          nxt_timer_data(obj, nxt_http_request_t,
                                         requeue_timer));
}


#define NXT_ROUTER_RESEND_RETRY      10      /* ms */
#define NXT_ROUTER_RESEND_RETRIES    500


/*
 * Sends a request again, on its own engine, with the memory pool reference
 * that nxt_router_app_resend_post() handed over.  Only a retracted request
 * is sent: one that waits in the queue of a restarted application is
 * retracted here.
 *
 * The request may have been answered meanwhile -- a client close or the
 * deadline -- and then it has no rpc data any more; the reference is all
 * that is left to drop.  The request memory stays valid until then, which
 * is also what keeps the retry timer safe to fire.
 *
 * A full queue is not an error here: the replacement frees the cancelled
 * entries as it reads, so the send is tried again shortly.  Meanwhile the
 * request is in neither queue and stays retracted, so a deadline answers it
 * as it would a request still waiting for a process.  Only a queue that
 * stays full for NXT_ROUTER_RESEND_RETRIES tries gets 503.
 */

static void
nxt_router_app_resend(nxt_task_t *task, nxt_http_request_t *r)
{
    nxt_int_t               res;
    nxt_app_t               *app;
    nxt_buf_t               *buf;
    nxt_bool_t              unlinked, start_process, unanswerable, waits;
    nxt_port_t              *old_port;
    nxt_request_rpc_data_t  *req_rpc_data;

    req_rpc_data = r->req_rpc_data;

    if (req_rpc_data == NULL
        || req_rpc_data->app == NULL
        || req_rpc_data->app_port == NULL
        || req_rpc_data->msg_info.buf == NULL)
    {
        nxt_router_app_resend_done(task, r);
        nxt_mp_release(r->mem_pool);
        return;
    }

    app = req_rpc_data->app;
    buf = req_rpc_data->msg_info.buf;
    old_port = req_rpc_data->app_port;

    if (!nxt_router_msg_retract(task, req_rpc_data)) {
        /*
         * An old process took the request before the restart, and runs it.
         * Until the acknowledgement comes, the request waits for it.
         */

        waits = (old_port->id == NXT_SHARED_PORT_ID);

        if (waits) {
            nxt_thread_mutex_lock(&app->mutex);

            nxt_router_app_request_park(app, &r->app_link, req_rpc_data);

            nxt_router_app_check(app);
            nxt_thread_mutex_unlock(&app->mutex);
        }

        nxt_router_app_resend_done(task, r);

        if (!waits) {
            nxt_mp_release(r->mem_pool);
        }

        return;
    }

    nxt_debug(task, "stream #%uD: sent again", req_rpc_data->stream);

    req_rpc_data->msg_info.cancel = NXT_MSG_QUEUED;
    req_rpc_data->requeued = 0;

    /* The memory pool reference becomes the park's again. */

    start_process = 0;
    unanswerable = 0;

    nxt_thread_mutex_lock(&app->mutex);

    /* A restart replaces the shared port. */
    req_rpc_data->app_port = app->shared_port;
    nxt_port_inc_use(app->shared_port);

    nxt_router_app_request_park(app, &r->app_link, req_rpc_data);

    /*
     * The process that registered may have died again before this ran, and
     * a start after it may have failed while the request was in neither
     * queue.  Then nothing would take the message: start a process, as for
     * a new request.
     */

    if (nxt_atomic_load(&app->processes) == 0
        && nxt_atomic_load(&app->pending_processes) == 0)
    {
        start_process = nxt_router_app_start_reserve(app, &unanswerable);
    }

    nxt_thread_mutex_unlock(&app->mutex);

    nxt_port_use(task, old_port, -1);

    res = nxt_router_app_queue_send(task, req_rpc_data, buf, buf->mem.start,
                                    buf->mem.free - buf->mem.start);

    if (start_process) {
        nxt_router_start_app_process(task, app);
    }

    if (nxt_fast_path(res == NXT_OK)) {

        if (nxt_slow_path(unanswerable)) {
            nxt_router_app_start_failed(task, app, 0, 0);
        }

        /* In ack_waiting_req, where the idle timer sees it. */
        nxt_router_app_resend_done(task, r);

        return;
    }

    nxt_thread_mutex_lock(&app->mutex);

    unlinked = nxt_router_app_request_unpark(&r->app_link, req_rpc_data);

    nxt_thread_mutex_unlock(&app->mutex);

    /* Nothing was queued, so there is nothing for a worker to take. */
    req_rpc_data->msg_info.cancel = NXT_MSG_RETRACTED;

    if (nxt_slow_path(!unlinked)) {
        /*
         * The process died again in between and its sweep took the request
         * and its reference; the request is that handler's now.
         */
        nxt_router_app_resend_done(task, r);
        return;
    }

    if (res == NXT_AGAIN
        && req_rpc_data->resend_retries < NXT_ROUTER_RESEND_RETRIES)
    {
        req_rpc_data->resend_retries++;
        req_rpc_data->requeued = 1;

        nxt_timer_add(task->thread->engine, &r->requeue_timer,
                      NXT_ROUTER_RESEND_RETRY);
        return;
    }

    nxt_alert(task, "stream #%uD, app '%V': failed to send app message "
              "again", req_rpc_data->stream, &app->name);

    nxt_http_request_error(task, r, (res == NXT_AGAIN)
                                    ? NXT_HTTP_SERVICE_UNAVAILABLE
                                    : NXT_HTTP_INTERNAL_SERVER_ERROR);

    nxt_request_rpc_data_unlink(task, req_rpc_data);

    nxt_router_app_resend_done(task, r);

    nxt_mp_release(r->mem_pool);
}


static void
nxt_router_app_port_get(nxt_task_t *task, nxt_app_t *app,
    nxt_request_rpc_data_t *req_rpc_data)
{
    nxt_bool_t          start_process, unanswerable;
    nxt_port_t          *port;
    nxt_http_request_t  *r;

    nxt_thread_mutex_lock(&app->mutex);

    port = app->shared_port;
    nxt_port_inc_use(port);

    nxt_atomic_fetch_add(&app->active_requests, 1);

    start_process = nxt_router_app_start_reserve(app, &unanswerable);

    r = req_rpc_data->request;

    /*
     * Put request into application-wide list to be able to cancel request
     * if something goes wrong with application processes.
     */
    nxt_router_app_request_park(app, &r->app_link, req_rpc_data);

    nxt_router_app_check(app);
    nxt_thread_mutex_unlock(&app->mutex);

    /*
     * Retain request memory pool while request is linked in ack_waiting_req
     * to guarantee request structure memory is accessble.
     */
    nxt_mp_retain(r->mem_pool);

    req_rpc_data->app_port = port;
    req_rpc_data->apr_action = NXT_APR_REQUEST_FAILED;

    /*
     * Bound the wait for a process.  Until a worker acknowledges the request
     * the two dispatch paths that arm this timer have not run, so a request
     * parked in ack_waiting_req has no deadline of its own: it waits for a
     * worker that may never ask for it.  With detached work that wait is as
     * long as the application chooses to run, which is what makes the
     * deadline worth having -- "limits": {"timeout"} now bounds waiting for
     * capacity, not only the time a worker spends on the request.
     *
     * The handler is the one those paths use, and it is shared with the
     * post-acknowledgement deadline, where 503 is simply the right answer.
     * Here it is right only if the request is still in the queue, so the
     * handler retracts it first and tells the two deadlines apart by the
     * answer; see nxt_router_app_timeout().
     *
     * An acknowledgement re-arms the same timer with the same handler, which
     * nxt_timer_add() treats as a change, not a second timer.
     *
     * With "timeout": 0 the timer is armed all the same, with
     * NXT_APP_ACK_TIMEOUT.  The wait for capacity stays unbounded -- the
     * handler only re-arms while the request is still queued -- but a
     * request that a worker took and never acknowledged is answered instead
     * of being parked for good (#665).  The acknowledgement disarms it.
     */

    r->timer.handler = nxt_router_app_timeout;
    r->timer_data = req_rpc_data;

    nxt_timer_add(task->thread->engine, &r->timer,
                  nxt_router_app_ack_deadline(app));

    if (start_process) {
        nxt_router_start_app_process(task, app);

    } else if (nxt_slow_path(unanswerable)) {
        nxt_debug(task, "app '%V' has no process and may not start one",
                  &app->name);

        /* No slot of its own to give back: only the requests are wanted. */

        nxt_router_app_start_failed(task, app, 0, 0);
    }
}


void
nxt_router_process_http_request(nxt_task_t *task, nxt_http_request_t *r,
    nxt_http_action_t *action)
{
    nxt_event_engine_t      *engine;
    nxt_http_app_conf_t     *conf;
    nxt_request_rpc_data_t  *req_rpc_data;

    conf = action->u.conf;
    engine = task->thread->engine;

    r->app_target = conf->target;

    req_rpc_data = nxt_port_rpc_register_handler_ex(task, engine->port,
                                          nxt_router_response_ready_handler,
                                          nxt_router_response_error_handler,
                                          sizeof(nxt_request_rpc_data_t));
    if (nxt_slow_path(req_rpc_data == NULL)) {
        nxt_http_request_error(task, r, NXT_HTTP_INTERNAL_SERVER_ERROR);
        return;
    }

    /*
     * At this point we have request req_rpc_data allocated and registered
     * in port handlers.  Need to fixup request memory pool.  Counterpart
     * release will be called via following call chain:
     *    nxt_request_rpc_data_unlink() ->
     *        nxt_router_http_request_release_post() ->
     *            nxt_router_http_request_release()
     */
    nxt_mp_retain(r->mem_pool);

    r->timer.task = &engine->task;
    r->timer.work_queue = &engine->fast_work_queue;
    r->timer.log = engine->task.log;
    r->timer.bias = NXT_TIMER_DEFAULT_BIAS;

    r->requeue_timer.task = &engine->task;
    r->requeue_timer.work_queue = &engine->fast_work_queue;
    r->requeue_timer.log = engine->task.log;
    r->requeue_timer.bias = NXT_TIMER_DEFAULT_BIAS;
    r->requeue_timer.handler = nxt_router_app_resend_timer_handler;

    r->engine = engine;
    r->err_work.handler = nxt_router_http_request_error;
    r->err_work.task = task;
    r->err_work.obj = r;

    req_rpc_data->stream = nxt_port_rpc_ex_stream(req_rpc_data);
    req_rpc_data->app = conf->app;
    req_rpc_data->msg_info.body_fd = -1;
    req_rpc_data->rpc_cancel = 1;

    nxt_router_app_use(task, conf->app, 1);

    req_rpc_data->request = r;
    r->req_rpc_data = req_rpc_data;

#if (NXT_HAVE_OTEL)
    nxt_otel_request_app(r, conf->app);
#endif

    if (r->last != NULL) {
        r->last->completion_handler = nxt_router_http_request_done;
    }

    nxt_router_app_port_get(task, conf->app, req_rpc_data);
    nxt_router_app_prepare_request(task, req_rpc_data);
}


static void
nxt_router_http_request_error(nxt_task_t *task, void *obj, void *data)
{
    nxt_http_request_t  *r;

    r = obj;

    nxt_debug(task, "router http request error (rpc_data %p)", r->req_rpc_data);

    nxt_http_request_error(task, r, NXT_HTTP_SERVICE_UNAVAILABLE);

    if (r->req_rpc_data != NULL) {
        nxt_request_rpc_data_unlink(task, r->req_rpc_data);
    }

    nxt_mp_release(r->mem_pool);
}


static void
nxt_router_http_request_done(nxt_task_t *task, void *obj, void *data)
{
    nxt_http_request_t  *r;

    r = data;

    nxt_debug(task, "router http request done (rpc_data %p)", r->req_rpc_data);

    if (r->req_rpc_data != NULL) {
        nxt_request_rpc_data_unlink(task, r->req_rpc_data);
    }

    nxt_http_request_close_handler(task, r, r->proto.any);
}


static void
nxt_router_app_prepare_request(nxt_task_t *task,
    nxt_request_rpc_data_t *req_rpc_data)
{
    nxt_app_t          *app;
    nxt_buf_t          *buf, *body;
    nxt_http_status_t  status;

    app = req_rpc_data->app;

    nxt_assert(app != NULL);

    nxt_assert(req_rpc_data->app_port != NULL);
    nxt_assert(req_rpc_data->app_port->queue != NULL);

    buf = nxt_router_prepare_msg(task, req_rpc_data->request, app,
                                 nxt_app_msg_prefix[app->type], &status);
    if (nxt_slow_path(buf == NULL)) {
        nxt_http_request_error(task, req_rpc_data->request, status);

        return;
    }

    nxt_debug(task, "about to send %O bytes buffer to app process port %d",
                    nxt_buf_used_size(buf),
                    req_rpc_data->app_port->socket.fd);

    req_rpc_data->msg_info.buf = buf;

    body = req_rpc_data->request->body;

    if (body != NULL && nxt_buf_is_file(body)) {
        req_rpc_data->msg_info.body_fd = body->file->fd;

        body->file->fd = -1;

    } else {
        req_rpc_data->msg_info.body_fd = -1;
    }

    if (nxt_slow_path(nxt_router_app_queue_send(task, req_rpc_data, buf,
                                                buf->mem.pos,
                                                nxt_buf_used_size(buf))
                      != NXT_OK))
    {
        nxt_alert(task, "stream #%uD, app '%V': failed to send app message",
                  req_rpc_data->stream, &app->name);

        nxt_http_request_error(task, req_rpc_data->request,
                               NXT_HTTP_INTERNAL_SERVER_ERROR);
    }
}


/*
 * Puts the REQ_HEADERS message for the request into the application's
 * shared queue and rings the doorbell.  "pos" and "size" describe the
 * headers chunk: nxt_router_app_requeue_handler() sends a message again
 * after the first send moved buf->mem.pos.
 */

static nxt_int_t
nxt_router_app_queue_send(nxt_task_t *task,
    nxt_request_rpc_data_t *req_rpc_data, nxt_buf_t *buf, u_char *pos,
    size_t size)
{
    int                      notify;
    size_t                   workers;
    uint32_t                 bound, readers;
    nxt_int_t                res;
    nxt_app_t                *app;
    nxt_port_t               *port, *reply_port;
    nxt_atomic_uint_t        processes;
    nxt_port_mmap_header_t   *hdr;
    nxt_port_mmap_handler_t  *mmap_handler;

    struct {
        nxt_port_msg_t       pm;
        nxt_port_mmap_msg_t  mm;
    } msg;

    app = req_rpc_data->app;
    port = req_rpc_data->app_port;
    reply_port = task->thread->engine->port;

    msg.pm.stream = req_rpc_data->stream;
    msg.pm.pid = reply_port->pid;
    msg.pm.reply_port = reply_port->id;
    msg.pm.type = NXT_PORT_MSG_REQ_HEADERS;
    msg.pm.last = 0;
    msg.pm.mmap = 1;
    msg.pm.nf = 0;
    msg.pm.mf = 0;

    mmap_handler = buf->parent;
    hdr = mmap_handler->hdr;

    msg.mm.mmap_id = hdr->id;
    msg.mm.chunk_id = nxt_port_mmap_chunk_id(hdr, pos);
    msg.mm.size = size;

    /*
     * The counter is loaded atomically: a request engine updates it while
     * this thread reads it, with no lock between the two.
     */

    processes = nxt_atomic_load(&app->processes);

    if (nxt_slow_path(nxt_size_mul(nxt_max(processes, 1),
                                   nxt_max(app->threads, 1), &workers)
                      != 0 || workers > UINT32_MAX))
    {
        bound = UINT32_MAX;
    } else {
        bound = (uint32_t) workers;
    }

    /*
     * Every registered context reads the shared queue, and an "external"
     * application allocates contexts of its own (nxt_unit_ctx_alloc(),
     * one NEW_PORT each) with no "threads" setting to say so.
     * ->port_hash_count counts each process's main port and each context
     * port the router registered, so it is the number of queue readers
     * whenever it exceeds processes * threads.  A process whose slot
     * nxt_router_app_quit_slot_free() gave back counts there only with the
     * requests that it runs.
     *
     * The counter is loaded atomically: a prefork updates it without
     * app->mutex, so taking the lock would not serialize the read anyway.
     */
    readers = (uint32_t) nxt_atomic_load(&app->port_hash_count);

    bound = nxt_max(bound, readers);

    res = nxt_app_queue_send_bound(port->queue, &msg, sizeof(msg),
                                   req_rpc_data->stream, &notify,
                                   &req_rpc_data->msg_info.tracking_cookie,
                                   bound);
    if (nxt_fast_path(res == NXT_OK)) {
        /*
         * The shared port carries nothing but READ_QUEUE (a worker's own
         * port carries other messages too, so it is left alone).  While its
         * socket is full or messages already wait for it, the workers have
         * unread doorbells, so another one wakes nobody new; queueing it
         * would only grow port->messages without bound while busy workers
         * keep dequeuing ahead of their doorbells.  The test and the send
         * share one port->write_mutex critical section.
         */
        if (notify != 0 && port->id == NXT_SHARED_PORT_ID) {
            if (nxt_port_socket_doorbell(task, port, req_rpc_data->stream,
                                         reply_port->id)
                == NXT_DONE)
            {
                nxt_debug(task, "shared port backlogged, doorbell skipped");
                notify = 0;
            }

        } else if (notify != 0) {
            (void) nxt_port_socket_write(task, port,
                                         NXT_PORT_MSG_READ_QUEUE,
                                         -1, req_rpc_data->stream,
                                         reply_port->id, NULL);
        }

        if (notify == 0) {
            /*
             * No doorbell: the item landed at or beyond depth_bound, the
             * one-reader flag was already set (depth_bound 1), or the
             * shared port is backlogged (above), so enough READ_QUEUE
             * datagrams are already outstanding to wake every reader, and a
             * worker re-checks the queue after each one.  The probe counts
             * these against queue__enqueue.
             */
            NXT_USDT(queue__no_doorbell, req_rpc_data->msg_info.tracking_cookie,
                     req_rpc_data->stream);

            nxt_debug(task, "queue is not empty");
        }

        buf->is_port_mmap_sent = 1;
        buf->mem.pos = buf->mem.free;
    }

    return res;
}


/*
 * Builds the nxt_unit_request_t for the application in shared memory.
 *
 * Every length that lands in a narrow field of the libunit protocol is
 * checked before the buffer is allocated, and the request is refused rather
 * than having the field truncated: a truncated length makes the application
 * see a different string from the one that was copied (a 256-byte method
 * arrived as an empty one), with the NUL terminator somewhere else.
 *
 *   - method_length is uint8_t, and the HTTP parser does not bound a method
 *     (it is limited only by the header buffer): 501.
 *   - a field's name_length is uint8_t.  nxt_http_parse_field_name() caps a
 *     name at 255 bytes (NXT_HTTP_MAX_FIELD_NAME), which fits alone, but the
 *     PHP/Perl/Ruby prefix "HTTP_" is added on top: names of 251..255 bytes
 *     wrapped to 0..4.  431.
 *   - version, the address and port texts are uint8_t as well but produced
 *     by Unit itself; they are checked all the same, and fail with 500.
 *   - the uint32_t lengths (server name, target, path, query, values) are
 *     bounded by req_size <= PORT_MMAP_DATA_SIZE.
 *
 * On failure NULL is returned and *status says what to answer.
 */

static nxt_buf_t *
nxt_router_prepare_msg(nxt_task_t *task, nxt_http_request_t *r,
    nxt_app_t *app, const nxt_str_t *prefix, nxt_http_status_t *status)
{
    void                *target_pos, *query_pos;
    u_char              *pos, *end, *p, c;
    size_t              fields_count, req_size, size, free_size;
    size_t              copy_size;
    uint32_t            target_path_len;
    nxt_off_t           content_length;
    nxt_bool_t          path_is_target;
    const char          *sep;
    nxt_buf_t               *b, *buf, *out, **tail;
    nxt_http_field_t        *field, *dup;
    nxt_unit_field_t        *dst_field;
    nxt_http_fields_iter_t  iter, dup_iter;
    nxt_unit_request_t      *req;

    *status = NXT_HTTP_INTERNAL_SERVER_ERROR;

    if (nxt_slow_path(r->method->length > UINT8_MAX)) {
        nxt_log(task, NXT_LOG_INFO, "app '%V': request method of %uz bytes "
                "is too long for the application protocol", &app->name,
                r->method->length);

        *status = NXT_HTTP_NOT_IMPLEMENTED;
        return NULL;
    }

    if (nxt_slow_path(r->version.length > UINT8_MAX
                      || r->remote->address_length > UINT8_MAX
                      || r->local->address_length > UINT8_MAX
                      || nxt_sockaddr_port_length(r->local) > UINT8_MAX))
    {
        nxt_alert(task, "app '%V': request version or address too long for "
                  "the application protocol", &app->name);

        return NULL;
    }

    /*
     * The application protocol has no separate "rewrite happened" flag: the
     * PHP module reads the resolved req->path and req->target pointers.  Keep
     * a separate path copy only when the path bytes differ from the target's
     * path or a rewrite action ran.  The parser also marks a target complex
     * when a path segment starts with '.', although the decoded bytes may be
     * unchanged, and that must not count as a difference.
     */

    target_path_len = (r->args->start != NULL)
                      ? (uint32_t) (r->args->start - r->target.start - 1)
                      : (uint32_t) r->target.length;

    path_is_target = (r->path->start == r->target.start
                      || (!r->uri_changed
                          && r->path->length == target_path_len
                          && memcmp(r->path->start, r->target.start,
                                    r->path->length) == 0));

    /* Every length is of data the request holds, so the sum cannot wrap. */

    req_size = sizeof(nxt_unit_request_t)
               + r->method->length + 1
               + r->version.length + 1
               + r->remote->address_length + 1
               + r->local->address_length + 1
               + nxt_sockaddr_port_length(r->local) + 1
               + r->server_name.length + 1
               + r->target.length + 1
               + (path_is_target ? 0 : r->path->length + 1);

    content_length = r->content_length_n < 0 ? 0 : r->content_length_n;
    fields_count = 0;

    nxt_http_fields_each(field, r->inline_fields, r->num_inline_fields,
                         r->fields)
    {
        if (field->skip) {
            continue;
        }

        /* No line is joined yet.  The copy loop marks the joined lines. */
        field->merged = 0;

        fields_count++;

        if (nxt_slow_path(field->name_length + prefix->length > UINT8_MAX)) {
            nxt_log(task, NXT_LOG_INFO, "app '%V': header field name of %d "
                    "bytes is too long for the application protocol with "
                    "prefix \"%V\"", &app->name, (int) field->name_length,
                    prefix);

            *status = NXT_HTTP_REQUEST_HEADER_FIELDS_TOO_LARGE;
            return NULL;
        }

        req_size += field->name_length + prefix->length + 1
                    + field->value_length + 1;
    } nxt_http_fields_loop;

    req_size += fields_count * sizeof(nxt_unit_field_t);

    if (nxt_slow_path(req_size > PORT_MMAP_DATA_SIZE)) {
        nxt_alert(task, "app '%V': headers too big to fit in shared memory "
                  "(%uz)", &app->name, req_size);

        return NULL;
    }

    out = nxt_port_mmap_get_buf(task, &app->outgoing,
              nxt_min(req_size + content_length, PORT_MMAP_DATA_SIZE));
    if (nxt_slow_path(out == NULL)) {
        return NULL;
    }

    req = (nxt_unit_request_t *) out->mem.free;
    out->mem.free += req_size;

    req->app_target = r->app_target;

    req->content_length = content_length;

    p = (u_char *) (req->fields + fields_count);

    nxt_debug(task, "fields_count=%d", (int) fields_count);

    req->method_length = r->method->length;
    nxt_unit_sptr_set(&req->method, p);
    p = nxt_cpymem(p, r->method->start, r->method->length);
    *p++ = '\0';

    req->version_length = r->version.length;
    nxt_unit_sptr_set(&req->version, p);
    p = nxt_cpymem(p, r->version.start, r->version.length);
    *p++ = '\0';

    req->remote_length = r->remote->address_length;
    nxt_unit_sptr_set(&req->remote, p);
    p = nxt_cpymem(p, nxt_sockaddr_address(r->remote),
                   r->remote->address_length);
    *p++ = '\0';

    req->local_addr_length = r->local->address_length;
    nxt_unit_sptr_set(&req->local_addr, p);
    p = nxt_cpymem(p, nxt_sockaddr_address(r->local), r->local->address_length);
    *p++ = '\0';

    req->local_port_length = nxt_sockaddr_port_length(r->local);
    nxt_unit_sptr_set(&req->local_port, p);
    p = nxt_cpymem(p, nxt_sockaddr_port(r->local),
                   nxt_sockaddr_port_length(r->local));
    *p++ = '\0';

    req->tls = r->tls;
    req->websocket_handshake = r->websocket_handshake;

    req->server_name_length = r->server_name.length;
    nxt_unit_sptr_set(&req->server_name, p);
    p = nxt_cpymem(p, r->server_name.start, r->server_name.length);
    *p++ = '\0';

    target_pos = p;
    req->target_length = (uint32_t) r->target.length;
    nxt_unit_sptr_set(&req->target, p);
    p = nxt_cpymem(p, r->target.start, r->target.length);
    *p++ = '\0';

    req->path_length = (uint32_t) r->path->length;
    if (path_is_target) {
        nxt_unit_sptr_set(&req->path, target_pos);

    } else {
        nxt_unit_sptr_set(&req->path, p);
        p = nxt_cpymem(p, r->path->start, r->path->length);
        *p++ = '\0';
    }

    req->query_length = (uint32_t) r->args->length;
    if (r->args->start != NULL) {
        query_pos = nxt_pointer_to(target_pos,
                                   r->args->start - r->target.start);

        nxt_unit_sptr_set(&req->query, query_pos);

    } else {
        req->query.offset = 0;
    }

    req->content_length_field = NXT_UNIT_NONE_FIELD;
    req->content_type_field   = NXT_UNIT_NONE_FIELD;
    req->cookie_field         = NXT_UNIT_NONE_FIELD;
    req->authorization_field  = NXT_UNIT_NONE_FIELD;

    dst_field = req->fields;

    for (field = nxt_http_fields_first(&iter, r->inline_fields,
                                       r->num_inline_fields, r->fields);
         field != NULL;
         field = nxt_http_fields_next(&iter))
    {
        if (field->skip) {
            continue;
        }

        /* The line is joined to an earlier one.  Clear the mark. */
        if (field->merged) {
            field->merged = 0;
            continue;
        }

        dst_field->hash = field->hash;
        dst_field->skip = 0;
        /* Checked to fit uint8_t when req_size was summed. */
        dst_field->name_length = field->name_length + prefix->length;
        dst_field->value_length = field->value_length;

        if (field == r->content_length) {
            req->content_length_field = dst_field - req->fields;

        } else if (field == r->content_type) {
            req->content_type_field = dst_field - req->fields;

        } else if (field == r->cookie) {
            req->cookie_field = dst_field - req->fields;

        } else if (field == r->authorization) {
            req->authorization_field = dst_field - req->fields;
        }

        nxt_debug(task, "add field 0x%04Xd, %d, %d, %p : %d %p",
                  (int) field->hash, (int) field->skip,
                  (int) field->name_length, field->name,
                  (int) field->value_length, field->value);

        if (prefix->length != 0) {
            nxt_unit_sptr_set(&dst_field->name, p);
            p = nxt_cpymem(p, prefix->start, prefix->length);

            end = field->name + field->name_length;
            for (pos = field->name; pos < end; pos++) {
                c = *pos;

                if (c >= 'a' && c <= 'z') {
                    *p++ = (c & ~0x20);
                    continue;
                }

                if (c == '-') {
                    *p++ = '_';
                    continue;
                }

                *p++ = c;
            }

        } else {
            nxt_unit_sptr_set(&dst_field->name, p);
            p = nxt_cpymem(p, field->name, field->name_length);
        }

        *p++ = '\0';

        nxt_unit_sptr_set(&dst_field->value, p);
        p = nxt_cpymem(p, field->value, field->value_length);

        if (prefix->length != 0) {
            sep = NULL;
            dup_iter = iter;

            for (dup = nxt_http_fields_next(&dup_iter);
                 dup != NULL;
                 dup = nxt_http_fields_next(&dup_iter))
            {
                if (dup->name_length != field->name_length
                    || dup->skip
                    || dup->hash != field->hash
                    || nxt_memcasecmp(dup->name, field->name, dup->name_length))
                {
                    continue;
                }

                /*
                 * Cookie lines are joined with "; ", as an HTTP/2 decoder
                 * joins them for a non-HTTP/2 context (RFC 9113,
                 * Section 8.2.3).  PHP splits the cookie string at ";"
                 * only.  The other lines take a comma (RFC 9110,
                 * Section 5.3).
                 */
                if (sep == NULL) {
                    sep = (field->name_length == nxt_length("Cookie")
                           && nxt_memcasecmp(field->name, "Cookie",
                                             nxt_length("Cookie")) == 0)
                          ? "; " : ", ";
                }

                /*
                 * The h1 field handlers point r->content_type, r->cookie
                 * and r->authorization at the last line of their name.
                 * A second Content-Length line is refused with 400 by
                 * nxt_http_request_content_length().
                 */
                if (dup == r->content_type) {
                    req->content_type_field = dst_field - req->fields;

                } else if (dup == r->cookie) {
                    req->cookie_field = dst_field - req->fields;

                } else if (dup == r->authorization) {
                    req->authorization_field = dst_field - req->fields;
                }

                p = nxt_cpymem(p, sep, 2);
                p = nxt_cpymem(p, dup->value, dup->value_length);

                dst_field->value_length += 2 + dup->value_length;

                /*
                 * The mark is not "skip": the phases after this one read
                 * the request fields.  The response compression reads
                 * every Accept-Encoding line.
                 */
                dup->merged = 1;
            }
        }

        *p++ = '\0';

        dst_field++;
    }

    req->fields_count = (uint32_t) (dst_field - req->fields);

    nxt_unit_sptr_set(&req->preread_content, out->mem.free);

    buf = out;
    tail = &buf->next;

    for (b = r->body; b != NULL; b = b->next) {
        size = nxt_buf_mem_used_size(&b->mem);
        pos = b->mem.pos;

        while (size > 0) {
            if (buf == NULL) {
                free_size = nxt_min(size, PORT_MMAP_DATA_SIZE);

                buf = nxt_port_mmap_get_buf(task, &app->outgoing, free_size);
                if (nxt_slow_path(buf == NULL)) {
                    while (out != NULL) {
                        buf = out->next;
                        out->next = NULL;
                        out->completion_handler(task, out, out->parent);
                        out = buf;
                    }
                    return NULL;
                }

                *tail = buf;
                tail = &buf->next;

            } else {
                free_size = nxt_buf_mem_free_size(&buf->mem);
                if (free_size < size
                    && nxt_port_mmap_increase_buf(task, &app->outgoing, buf,
                                                  size, 1)
                       == NXT_OK)
                {
                    free_size = nxt_buf_mem_free_size(&buf->mem);
                }
            }

            if (free_size > 0) {
                copy_size = nxt_min(free_size, size);

                buf->mem.free = nxt_cpymem(buf->mem.free, pos, copy_size);

                size -= copy_size;
                pos += copy_size;

                if (size == 0) {
                    break;
                }
            }

            buf = NULL;
        }
    }

    return out;
}


#if (NXT_TESTS)

nxt_buf_t *
nxt_router_test_prepare_msg(nxt_task_t *task, nxt_http_request_t *r,
    nxt_app_t *app, nxt_uint_t *status)
{
    nxt_buf_t          *b;
    nxt_http_status_t  st;

    b = nxt_router_prepare_msg(task, r, app, nxt_app_msg_prefix[app->type],
                               &st);
    *status = st;

    return b;
}

#endif


static void
nxt_router_app_timeout(nxt_task_t *task, void *obj, void *data)
{
    nxt_timer_t              *timer;
    nxt_msg_info_t           *msg_info;
    nxt_http_request_t       *r;
    nxt_request_rpc_data_t   *req_rpc_data;

    timer = obj;

    nxt_debug(task, "router app timeout");

    r = nxt_timer_data(timer, nxt_http_request_t, timer);
    req_rpc_data = r->timer_data;

    msg_info = &req_rpc_data->msg_info;

    /*
     * Two deadlines share this handler.  After an acknowledgement a worker
     * holds the request and 503 is the answer: it is too slow.  Before one
     * the request is still in the shared port queue, and only the CAS in
     * nxt_router_msg_retract() says whether it is still there.
     *
     * So retract before answering.  A retraction that loses means a worker
     * took the request in that same instant: it is running, and a 503 here
     * would both fail the request and run it -- twice, if the client
     * retries.
     *
     * Do not answer a claimed request at its first expiry.  The chain's
     * tail is the request body that nxt_router_req_headers_ack_handler()
     * still has to send, and libunit keeps the request until that body
     * arrives.  An unlink drops that body.
     *
     * The acknowledgement usually comes within microseconds of the claim.
     * A whole timeout without it means that the worker failed or died
     * before it sent one.  Log an alert, because nothing else reports this
     * state, and re-arm the timer.  The acknowledgement replaces the timer
     * with its own deadline.
     *
     * At the second expiry, answer 503 and unlink, as for a request that a
     * worker acknowledged and runs too long.  The unlink cancels the RPC.
     * A late acknowledgement or response then finds no handler in
     * nxt_port_rpc_handler() and is dropped.  The port layer completes the
     * buffers of a message that no handler took.
     *
     * The router cannot mark the worker detached, as nxt_router_app_abandon()
     * does for an acknowledged request.  The request is still on the shared
     * port, and the router does not know which worker claimed it.
     *
     * A worker that does get the request after the 503 can still run it.  If
     * the body did not fit in the headers message, the worker waits for a
     * body that does not come.  When the idle timer stops the worker, its
     * second QUIT has no parameter, so libunit fails every active request
     * then (nxt_router_app_normal_quit(), nxt_unit_quit()).
     *
     * The unlink leaves the shared memory of the headers to the worker:
     * nxt_router_msg_cancel() keeps ->is_port_mmap_sent, because the
     * retraction lost.
     *
     * The acknowledgement replaces ->app_port with the worker's own port, so
     * the shared port here means that it has not arrived yet.
     */

    /*
     * With "timeout": 0 only the acknowledgement deadline applies.  A request
     * still waiting in the queue is left there, and checked again at the
     * next one.  One that a worker took is handled below like any claimed
     * request: an alert, then 503 at the next expiry.  The 503 unlinks the
     * request, which drops its reference to the application, so a
     * reconfiguration can release the application and send QUIT to its
     * prototype (nxt_router_free_app()).
     *
     * A request retracted when the last process died and waiting for a new
     * one in app->requeue_req (nxt_router_app_requeue_handler()) is waiting
     * for capacity as well, so it is left to wait too.
     */

    if (req_rpc_data->app != NULL
        && req_rpc_data->app->timeout == 0
        && (req_rpc_data->requeued || nxt_router_msg_queued(req_rpc_data)))
    {
        nxt_timer_add(task->thread->engine, timer, NXT_APP_ACK_TIMEOUT);

        return;
    }

    if (msg_info->cancel == NXT_MSG_QUEUED) {
        (void) nxt_router_msg_retract(task, req_rpc_data);
    }

    if (msg_info->cancel == NXT_MSG_CLAIMED
        && req_rpc_data->app_port != NULL
        && req_rpc_data->app_port->id == NXT_SHARED_PORT_ID)
    {
        /* The request is still linked, so it holds the application. */
        nxt_assert(req_rpc_data->app != NULL);

        if (req_rpc_data->claimed_expired == 0) {
            req_rpc_data->claimed_expired = 1;

            nxt_alert(task, "app \"%V\": stream #%uD was claimed by a worker, "
                      "and the %M ms deadline expired without an "
                      "acknowledgement",
                      &req_rpc_data->app->name, req_rpc_data->stream,
                      nxt_router_app_ack_deadline(req_rpc_data->app));

            nxt_timer_add(task->thread->engine, timer,
                          nxt_router_app_ack_deadline(req_rpc_data->app));

            return;
        }

        nxt_log(task, NXT_LOG_WARN, "app \"%V\": stream #%uD is still not "
                "acknowledged, answering 503", &req_rpc_data->app->name,
                req_rpc_data->stream);
    }

    /*
     * The acknowledgement moves the request's port off the shared queue and
     * onto the worker that took it; nxt_router_msg_retract() reads the same
     * fact.  A request a worker is running is not the router's to release:
     * its port has to stay out of the idle economy until the worker answers
     * or closes.  See nxt_router_app_abandon().
     *
     * An upgraded stream is not such a request.  Its accounting was already
     * given back by NXT_APR_UPGRADE, so no worker is running it and there is
     * no slot to hold; what does keep the port out of the idle economy is the
     * session count, and that one is settled by the unlink below, because the
     * upgrade left NXT_APR_WEBSOCKET_CLOSE as the action.  The mark would
     * instead report the worker "detached" for as long as the connection
     * lives.  The websocket state is the upgrade itself -- it is assigned
     * beside that release, and nowhere else -- so a handshake still in flight
     * or one that failed, both of which do hold their accounting, still reach
     * the abandon.
     */
    if (req_rpc_data->app_port != NULL
        && req_rpc_data->app_port->id != NXT_SHARED_PORT_ID
        && r->state != &nxt_http_websocket)
    {
        /* The request is still linked, so it holds the application. */
        nxt_assert(req_rpc_data->app != NULL);

        nxt_router_app_abandon(task, req_rpc_data->app, req_rpc_data,
                               req_rpc_data->app_port);
    }

    nxt_http_request_error(task, r, NXT_HTTP_SERVICE_UNAVAILABLE);

    nxt_request_rpc_data_unlink(task, req_rpc_data);
}


static void
nxt_router_http_request_release_post(nxt_task_t *task, nxt_http_request_t *r)
{
    r->timer.handler = nxt_router_http_request_release;
    nxt_timer_add(task->thread->engine, &r->timer, 0);
}


static void
nxt_router_http_request_release(nxt_task_t *task, void *obj, void *data)
{
    nxt_http_request_t  *r;

    nxt_debug(task, "http request pool release");

    r = nxt_timer_data(obj, nxt_http_request_t, timer);

    nxt_mp_release(r->mem_pool);
}


#if (NXT_TESTS)

/*
 * A request RPC with the handlers that nxt_router_process_http_request()
 * registers, for src/test/nxt_router_app_timeout_test.c.
 */

void *
nxt_router_test_request_rpc_register(nxt_task_t *task, nxt_port_t *port)
{
    return nxt_port_rpc_register_handler_ex(task, port,
                                            nxt_router_response_ready_handler,
                                            nxt_router_response_error_handler,
                                            sizeof(nxt_request_rpc_data_t));
}

#endif
