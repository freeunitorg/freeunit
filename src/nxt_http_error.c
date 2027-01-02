
/*
 * Copyright (C) Igor Sysoev
 * Copyright (C) NGINX, Inc.
 */

#include <nxt_router.h>
#include <nxt_http.h>
#include <nxt_otel.h>


static void nxt_http_request_send_error_body(nxt_task_t *task, void *r,
    void *data);
static void nxt_http_request_pool_release(nxt_task_t *task, void *obj,
    void *data);


static const nxt_http_request_state_t  nxt_http_request_send_error_body_state;


static const char  error[] =
    "<!DOCTYPE html>"
    "<title>Error %03d</title>"
    "<p>Error %03d.\r\n";

/* Two %03d (4 chars) patterns are replaced by status code (3 chars). */
#define NXT_HTTP_ERROR_LEN  (nxt_length(error) - 2)


void
nxt_http_request_error(nxt_task_t *task, nxt_http_request_t *r,
    nxt_http_status_t status)
{
    nxt_http_request_error_retry_after(task, r, status, 0);
}


/* With retry_after above zero the response carries "Retry-After". */

void
nxt_http_request_error_retry_after(nxt_task_t *task, nxt_http_request_t *r,
    nxt_http_status_t status, uint32_t retry_after)
{
    u_char            *p;
    nxt_http_field_t  *content_type, *field;

    nxt_debug(task, "http request error: %d", status);

    if (r->header_sent || r->error) {
        goto fail;
    }

    r->error = (status == NXT_HTTP_INTERNAL_SERVER_ERROR);

    r->status = status;

    /*
     * Discard any response fields already collected (e.g. app-supplied
     * headers) before building the error response.  With inline_fields the
     * field store is not a re-created list, so reset it explicitly; otherwise
     * nxt_http_resp_field_zero_add() below would append the error's
     * Content-Type after stale fields, emitting a conflicting Content-Length.
     */
    r->resp.num_inline_fields = 0;
    r->resp.fields = NULL;
    r->resp.date = NULL;
    r->resp.content_type = NULL;
    r->resp.content_length = NULL;
    r->resp.mime_type = NULL;

    content_type = nxt_http_resp_field_zero_add(&r->resp, r->mem_pool);
    if (nxt_slow_path(content_type == NULL)) {
        goto fail;
    }

    nxt_http_field_set(content_type, "Content-Type", "text/html");

    if (retry_after > 0) {
        field = nxt_http_resp_field_zero_add(&r->resp, r->mem_pool);
        if (nxt_slow_path(field == NULL)) {
            goto fail;
        }

        p = nxt_mp_nget(r->mem_pool, NXT_INT32_T_LEN);
        if (nxt_slow_path(p == NULL)) {
            goto fail;
        }

        nxt_http_field_name_set(field, "Retry-After");
        field->value = p;
        field->value_length = nxt_sprintf(p, p + NXT_INT32_T_LEN, "%uD",
                                          retry_after) - p;
    }

    r->resp.content_length = NULL;
    r->resp.content_length_n = NXT_HTTP_ERROR_LEN;

#if (NXT_HAVE_OTEL)
    nxt_otel_request_error_path(task, r);
#endif

    r->state = &nxt_http_request_send_error_body_state;

    nxt_http_request_header_send(task, r,
                                 nxt_http_request_send_error_body, NULL);
    return;

fail:

    nxt_http_request_error_handler(task, r, r->proto.any);
}


static const nxt_http_request_state_t  nxt_http_request_send_error_body_state
    nxt_aligned(64) =
{
    .error_handler = nxt_http_request_error_handler,
};


static void
nxt_http_request_send_error_body(nxt_task_t *task, void *obj, void *data)
{
    nxt_buf_t           *out;
    nxt_http_request_t  *r;

    r = obj;

    nxt_debug(task, "http request send error body");

    out = nxt_http_buf_mem(task, r, NXT_HTTP_ERROR_LEN);
    if (nxt_slow_path(out == NULL)) {
        goto fail;
    }

    out->mem.free = nxt_sprintf(out->mem.pos, out->mem.end, error,
                                r->status, r->status);

    out->next = nxt_http_buf_last(r);

    nxt_http_request_send(task, r, out);

    return;

fail:

    nxt_http_request_error_handler(task, r, r->proto.any);
}


/*
 * Release the body of a response when nxt_http_request_header_send() has sent
 * an error page instead of its header.  The last buffer of the request can be
 * in this chain.  The error page needs it, and its body handler has not run
 * yet, so the buffer goes back to r->last.  If the error page is not sent
 * either, the last buffer is completed like the others, and this ends the
 * request.
 */

void
nxt_http_request_body_cancel(nxt_task_t *task, nxt_http_request_t *r,
    nxt_buf_t *out)
{
    nxt_buf_t           *next;
    nxt_work_queue_t    *wq;
    nxt_event_engine_t  *engine;

    engine = task->thread->engine;
    wq = &engine->fast_work_queue;

    /*
     * The end of the request can be in the queue already.  A completion below
     * can use a buffer that a cleanup of the pool frees, so the pool stays
     * until they have run.
     */
    nxt_mp_retain(r->mem_pool);

    while (out != NULL) {
        next = out->next;
        out->next = NULL;

        if (nxt_buf_is_last(out)
            && r->header_sent
            && r->state == &nxt_http_request_send_error_body_state)
        {
            r->last = out;

        } else {
            nxt_work_queue_add(wq, out->completion_handler, task, out,
                               out->parent);
        }

        out = next;
    }

    nxt_work_queue_add(wq, nxt_http_request_pool_release, &engine->task,
                       r->mem_pool, NULL);
}


static void
nxt_http_request_pool_release(nxt_task_t *task, void *obj, void *data)
{
    nxt_mp_release(obj);
}
