
/*
 * Copyright (C) F5, Inc.
 */

#include <nxt_router.h>
#include <nxt_router_request.h>
#include <nxt_application.h>
#include <nxt_http.h>
#include <nxt_otel.h>
#include <nxt_mp.h>
#include <nxt_work_queue.h>
#include <nxt_main.h>
#include <nxt_conf.h>
#include <nxt_types.h>
#include <nxt_string.h>
#include <nxt_sockaddr.h>
#include <nxt_clang.h>



static void
nxt_otel_state_transition(nxt_otel_state_t *state, nxt_otel_status_t status)
{
    if (status == NXT_OTEL_ERROR_STATE
        || state->status != NXT_OTEL_ERROR_STATE)
    {
        state->status = status;
    }
}


/*
 * A request's span attributes, accumulated on the stack and handed to Rust in
 * one call.
 *
 * Each attribute used to cost its own FFI crossing and two heap allocations --
 * one for the key, one for the value -- and the keys were compile-time
 * constants being strlen'd and copied per request. Now the key is an id into a
 * static table on the Rust side, and a whole stage's attributes cross once.
 *
 * The batch never outlives the stage that fills it, so the nxt_str_t values it
 * holds are borrowed, not copied: they stay valid until the flush, and Rust
 * copies what it needs to keep.
 */
typedef struct {
    nxt_otel_attr_t  attrs[NXT_OTEL_ATTR_MAX];
    nxt_uint_t       n;
} nxt_otel_attr_batch_t;


static void
nxt_otel_attr_batch_init(nxt_otel_attr_batch_t *batch)
{
    batch->n = 0;
}


static nxt_otel_attr_t *
nxt_otel_attr_next(nxt_otel_attr_batch_t *batch, nxt_otel_attr_id_t id)
{
    nxt_otel_attr_t  *attr;

    /*
     * Every stage adds at most one attribute per id, so the batch cannot
     * overflow; the check is here so that a future caller adding a second
     * attribute for one id truncates rather than writing off the end.
     */
    if (nxt_slow_path(batch->n >= NXT_OTEL_ATTR_MAX)) {
        return NULL;
    }

    attr = &batch->attrs[batch->n++];
    attr->key_id = id;

    return attr;
}


/*
 * Add a string attribute. Empty or absent values are skipped so we don't emit
 * blank attributes for headers the request didn't carry.
 */
static void
nxt_otel_attr_str(nxt_otel_attr_batch_t *batch, nxt_otel_attr_id_t id,
    nxt_str_t *val)
{
    nxt_otel_attr_t  *attr;

    if (val == NULL || val->start == NULL || val->length == 0) {
        return;
    }

    attr = nxt_otel_attr_next(batch, id);
    if (attr == NULL) {
        return;
    }

    attr->type = NXT_OTEL_ATTR_TYPE_STR;
    attr->ival = 0;
    attr->sval = *val;
}


/*
 * Add a string attribute whose text is a compile-time constant.  The id
 * indexes the Rust-side ATTR_VALUE_STRINGS table, so the value costs no
 * allocation, unlike the owned String the pointer form builds.
 */
static void
nxt_otel_attr_static(nxt_otel_attr_batch_t *batch, nxt_otel_attr_id_t id,
    nxt_otel_value_id_t val)
{
    nxt_otel_attr_t  *attr;

    attr = nxt_otel_attr_next(batch, id);
    if (attr == NULL) {
        return;
    }

    attr->type = NXT_OTEL_ATTR_TYPE_STATIC;
    attr->ival = val;
    attr->sval.start = NULL;
    attr->sval.length = 0;
}


/*
 * Add an integer attribute. The semantic conventions type these as integers,
 * and passing one as an integer avoids a sprintf round-trip on the request
 * path as well as being the correct value type on the wire.
 */
static void
nxt_otel_attr_i64(nxt_otel_attr_batch_t *batch, nxt_otel_attr_id_t id,
    int64_t val)
{
    nxt_otel_attr_t  *attr;

    attr = nxt_otel_attr_next(batch, id);
    if (attr == NULL) {
        return;
    }

    attr->type = NXT_OTEL_ATTR_TYPE_I64;
    attr->ival = val;
    nxt_memzero(&attr->sval, sizeof(nxt_str_t));
}


static void
nxt_otel_attr_flush(nxt_http_request_t *r, nxt_otel_attr_batch_t *batch)
{
    if (batch->n == 0) {
        return;
    }

    if (r->otel == NULL || r->otel->trace == NULL) {
        return;
    }

    nxt_otel_rs_add_attrs(r->otel->trace, batch->attrs, batch->n);
}


static nxt_otel_value_id_t
nxt_otel_app_type_value(nxt_app_type_t type)
{
    switch (type) {
    case NXT_APP_PYTHON:
        return NXT_OTEL_VAL_APP_PYTHON;
    case NXT_APP_PHP:
        return NXT_OTEL_VAL_APP_PHP;
    case NXT_APP_PERL:
        return NXT_OTEL_VAL_APP_PERL;
    case NXT_APP_RUBY:
        return NXT_OTEL_VAL_APP_RUBY;
    case NXT_APP_JAVA:
        return NXT_OTEL_VAL_APP_JAVA;
    case NXT_APP_WASM:
    case NXT_APP_WASM_WC:
        return NXT_OTEL_VAL_APP_WASM;
    case NXT_APP_EXTERNAL:
        return NXT_OTEL_VAL_APP_EXTERNAL;
    default:
        return NXT_OTEL_VAL_APP_UNKNOWN;
    }
}


static void
nxt_otel_propagate_header(nxt_task_t *task, nxt_http_request_t *r)
{
    size_t            traceval_len;
    u_char            *traceval;
    nxt_http_field_t  *f;

    /*
     * nxt_mp_alloc(), not zalloc: the writer fills all 55 bytes and the NUL
     * that terminates them, and reports how many it wrote.
     */
    traceval = nxt_mp_alloc(r->mem_pool, NXT_OTEL_TRACEPARENT_LEN + 1);
    if (nxt_slow_path(traceval == NULL)) {
        /*
         * let it go blank here.
         * span still gets populated and sent
         * but data is not propagated to peer or app.
         */
        nxt_log(task, NXT_LOG_ERR,
                "couldn't allocate traceparent header. "
                "span will not propagate");
        return;
    }

    /*
     * The traceparent forwarded to the peer/app -- and echoed in the
     * response -- always carries this request's own span as parent-id, so
     * that the app's spans are children of ours rather than siblings of the
     * inbound parent. nxt_otel_rs_copy_traceparent() reads trace-id,
     * span-id and flags off the span's own context, which already carries
     * the inherited trace-id/flags when a valid inbound traceparent was
     * accepted, or freshly generated ones otherwise -- so one call covers
     * both cases.
     */
    traceval_len = nxt_otel_rs_copy_traceparent(traceval, r->otel->trace);

    /*
     * Any inbound traceparent, valid or not, is replaced by the value
     * below, so the peer/app never sees two of them.
     */
    nxt_http_fields_each(f, r->inline_fields, r->num_inline_fields, r->fields)
    {
        if (f->name_length == nxt_length("traceparent")
            && nxt_memcasecmp(f->name, "traceparent",
                              nxt_length("traceparent")) == 0)
        {
            f->skip = 1;
        }

    } nxt_http_fields_loop;

    /*
     * nxt_list_add() hands out non-zeroed memory: garbage skip/hopbyhop
     * bits make the peer/app serializers randomly drop the field.
     */
    f = nxt_http_req_field_zero_add(r);
    if (nxt_slow_path(f == NULL)) {
        return;
    }

    nxt_http_field_name_set(f, "traceparent");
    f->value = traceval;
    f->value_length = traceval_len;

    f = nxt_http_resp_field_zero_add(&r->resp, r->mem_pool);
    if (nxt_slow_path(f == NULL)) {
        nxt_log(task, NXT_LOG_ERR,
                "couldn't allocate traceparent header in response");
        return;
    }

    nxt_http_field_name_set(f, "traceparent");
    f->value = traceval;
    f->value_length = traceval_len;
}


/* The method, the query and the Host header, which Rust processes. */
static void
nxt_otel_span_add_request_line(nxt_http_request_t *r)
{
    nxt_str_t         host, *server;
    nxt_http_field_t  *f;

    server = NULL;

    if (r->host.length != 0) {
        /* r->host has no port, so take the header as it was sent. */
        nxt_http_fields_each(f, r->inline_fields, r->num_inline_fields,
                             r->fields)
        {
            if (f->name_length == nxt_length("Host")
                && nxt_memcasecmp(f->name, "Host", nxt_length("Host")) == 0)
            {
                host.start = f->value;
                host.length = f->value_length;
                server = &host;
                /* A second Host header is an error, r->host is the first. */
                break;
            }

        } nxt_http_fields_loop;
    }

    nxt_otel_rs_set_request(r->otel->trace, r->method, r->args, server,
                            r->tls);
}


static void
nxt_otel_span_add_request_attrs(nxt_http_request_t *r)
{
    nxt_str_t              val;
    nxt_otel_attr_batch_t  batch;

    nxt_otel_span_add_request_line(r);

    /*
     * Record only well-defined semconv attributes. We deliberately do NOT
     * iterate every request header: that would leak sensitive values
     * (Authorization, Cookie, ...) into the telemetry backend.
     */
    nxt_otel_attr_batch_init(&batch);

    nxt_otel_attr_str(&batch, NXT_OTEL_ATTR_PATH, r->path);

    nxt_otel_attr_static(&batch, NXT_OTEL_ATTR_SCHEME,
                         r->tls ? NXT_OTEL_VAL_SCHEME_HTTPS
                                : NXT_OTEL_VAL_SCHEME_HTTP);

    /* "HTTP/1.1" -> "1.1" for network.protocol.version */
    val = r->version;
    if (val.length > nxt_length("HTTP/")
        && memcmp(val.start, "HTTP/", nxt_length("HTTP/")) == 0)
    {
        val.start += nxt_length("HTTP/");
        val.length -= nxt_length("HTTP/");
    }

    if (val.length == nxt_length("1.0") && memcmp(val.start, "1.0", 3) == 0) {
        nxt_otel_attr_static(&batch, NXT_OTEL_ATTR_FLAVOR,
                             NXT_OTEL_VAL_VERSION_1_0);

    } else if (val.length == nxt_length("1.1")
               && memcmp(val.start, "1.1", 3) == 0)
    {
        nxt_otel_attr_static(&batch, NXT_OTEL_ATTR_FLAVOR,
                             NXT_OTEL_VAL_VERSION_1_1);

    } else {
        /* A version this build does not know, such as HTTP/2. */
        nxt_otel_attr_str(&batch, NXT_OTEL_ATTR_FLAVOR, &val);
    }

    if (r->user_agent != NULL) {
        val.start = r->user_agent->value;
        val.length = r->user_agent->value_length;
        nxt_otel_attr_str(&batch, NXT_OTEL_ATTR_USER_AGENT, &val);
    }

    nxt_otel_attr_str(&batch, NXT_OTEL_ATTR_SERVER_ADDR, &r->host);

    if (r->remote != NULL) {
        val.start = nxt_sockaddr_address(r->remote);
        val.length = r->remote->address_length;
        nxt_otel_attr_str(&batch, NXT_OTEL_ATTR_CLIENT_ADDR, &val);
    }

    nxt_otel_attr_flush(r, &batch);
}


static void
nxt_otel_span_add_headers(nxt_task_t *task, nxt_http_request_t *r)
{
    nxt_log(task, NXT_LOG_DEBUG, "adding attributes to trace");

    if (r->otel == NULL || r->otel->trace == NULL) {
        nxt_log(task, NXT_LOG_ERR, "no trace to add attributes to!");
        nxt_otel_state_transition(r->otel, NXT_OTEL_ERROR_STATE);
        return;
    }

    /*
     * A span the sampler dropped records nothing, yet every attribute value
     * is still assembled before the call that discards it.  Skip that work.
     *
     * Propagation below is not part of the bargain: the traceparent must
     * reach the peer and the application whatever the sampling decision was,
     * so that a downstream service can continue -- or deliberately not
     * continue -- the same trace.
     */

    if (r->otel->recording) {
        nxt_otel_span_add_request_attrs(r);
    }

    nxt_otel_propagate_header(task, r);

    nxt_otel_state_transition(r->otel, NXT_OTEL_BODY_STATE);
}


static void
nxt_otel_span_add_body(nxt_http_request_t *r)
{
    size_t                 body_size = 0;
    nxt_otel_attr_batch_t  batch;

    if (!r->otel->recording) {
        nxt_otel_state_transition(r->otel, NXT_OTEL_COLLECT_STATE);
        return;
    }

    if (r->body != NULL) {
        body_size = nxt_buf_used_size(r->body);
    }

    nxt_otel_attr_batch_init(&batch);
    nxt_otel_attr_i64(&batch, NXT_OTEL_ATTR_BODY_SIZE, (int64_t) body_size);
    nxt_otel_attr_flush(r, &batch);

    nxt_otel_state_transition(r->otel, NXT_OTEL_COLLECT_STATE);
}


/*
 * Set the application attributes when the router gives the request to an
 * application.  They cannot wait until the span is collected: if the whole
 * response comes in one message, such as a response without a body, the
 * router unlinks the RPC data, and with it the application, before it sends
 * the response header.
 */
void
nxt_otel_request_app(nxt_http_request_t *r, nxt_app_t *app)
{
    nxt_otel_attr_batch_t  batch;

    if (r->otel == NULL || r->otel->trace == NULL || !r->otel->recording) {
        return;
    }

    nxt_otel_attr_batch_init(&batch);

    nxt_otel_attr_str(&batch, NXT_OTEL_ATTR_APP_NAME, &app->name);
    nxt_otel_attr_static(&batch, NXT_OTEL_ATTR_APP_TYPE,
                         nxt_otel_app_type_value(app->type));

    nxt_otel_attr_flush(r, &batch);
}


static void
nxt_otel_span_add_status(nxt_task_t *task, nxt_http_request_t *r)
{
    nxt_otel_attr_batch_t  batch;

    if (r->otel == NULL || r->otel->trace == NULL || !r->otel->recording) {
        return;
    }

    nxt_otel_attr_batch_init(&batch);

    // dont bother logging an unset status
    if (r->status != 0) {
        nxt_otel_attr_i64(&batch, NXT_OTEL_ATTR_STATUS_CODE,
                          (int64_t) r->status);
    }

    nxt_otel_attr_flush(r, &batch);

    /* Flag server errors so the span shows Status::Error in the collector. */
    if (r->status >= NXT_HTTP_INTERNAL_SERVER_ERROR) {
        nxt_otel_rs_set_error(r->otel->trace, r->status);
    }
}


static void
nxt_otel_span_collect(nxt_task_t *task, nxt_http_request_t *r)
{
    if (r->otel->trace == NULL) {
        nxt_log(task, NXT_LOG_ERR, "otel error: no trace to send!");
        nxt_otel_state_transition(r->otel, NXT_OTEL_ERROR_STATE);
        return;
    }

    nxt_otel_span_add_status(task, r);
    nxt_otel_state_transition(r->otel, NXT_OTEL_UNINIT_STATE);
    nxt_otel_rs_send_trace(r->otel->trace);

    r->otel->trace = NULL;
}


/*
 * Release the span of a request that is being torn down.
 *
 * Registered as an r->mem_pool cleanup at span creation, so it runs from
 * nxt_mp_destroy() on *every* request exit: the normal completion path, the
 * client-abort/error path that goes straight to
 * nxt_http_request_close_handler() without ever reaching COLLECT, and any exit
 * path added in the future.  Tying the span's lifetime to the pool that holds
 * it makes the release structural rather than something each new exit path has
 * to remember.
 *
 * nxt_otel_span_collect() NULLs r->otel->trace after handing the span to Rust,
 * and it is the only other place that does so; that NULL is what keeps this
 * idempotent, i.e. a no-op for a request that was collected normally.
 */
static void
nxt_otel_span_pool_cleanup(nxt_task_t *task, void *obj, void *data)
{
    nxt_thread_t      *thr;
    nxt_otel_state_t  *state;

    state = obj;

    if (state->trace == NULL) {
        return;
    }

    thr = nxt_thread();

    /*
     * The task recorded at registration belongs to the connection, which may
     * already have been recycled by the time the pool is destroyed, so log
     * against the current thread's task instead of the one passed in.
     */
    nxt_log(thr->task, NXT_LOG_DEBUG,
            "otel: releasing the span of an unfinished request");

    /*
     * The request never produced a response.  Mark the span failed and export
     * it rather than dropping it silently: an aborted or timed out request is
     * usually the interesting trace, and a span that simply vanishes is
     * indistinguishable from telemetry being broken.  Exporting also keeps the
     * span consistent with the 5xx case, which is already flagged
     * Status::Error in nxt_otel_span_add_status().
     *
     * This cannot stall the engine thread: nxt_otel_rs_send_trace() only ends
     * the span, which enqueues it on the Rust-side batch processor; the actual
     * OTLP export runs later on that processor's own thread.
     */
    nxt_otel_rs_set_error(state->trace, 0);
    nxt_otel_rs_send_trace(state->trace);

    state->trace = NULL;
    state->status = NXT_OTEL_UNINIT_STATE;
}


static void
nxt_otel_error(nxt_task_t *task, nxt_http_request_t *r)
{
    // purposefully not using state transition helper
    r->otel->status = NXT_OTEL_UNINIT_STATE;
    nxt_log(task, NXT_LOG_ERR, "otel error condition");

    /*
     * assumable at time of writing that there is no
     * r->otel->trace to leak. This state is only set
     * in cases where trace fails to generate or is missing
     */
}


static void
nxt_otel_drop_tracestate(nxt_http_request_t *r)
{
    nxt_http_field_t  *f;

    nxt_str_null(&r->otel->trace_state);

    nxt_http_fields_each(f, r->inline_fields, r->num_inline_fields, r->fields) {

        if (f->name_length == nxt_length("tracestate")
            && nxt_memcasecmp(f->name, "tracestate",
                              nxt_length("tracestate")) == 0)
        {
            f->skip = 1;
        }

    } nxt_http_fields_loop;

    /* the echo copies nxt_otel_parse_tracestate() already appended */

    nxt_http_fields_each(f, r->resp.inline_fields, r->resp.num_inline_fields,
                         r->resp.fields)
    {

        if (f->name_length == nxt_length("tracestate")
            && nxt_memcasecmp(f->name, "tracestate",
                              nxt_length("tracestate")) == 0)
        {
            f->skip = 1;
        }

    } nxt_http_fields_loop;
}


static void
nxt_otel_trace_and_span_init(nxt_task_t *task, nxt_http_request_t *r)
{
    nxt_nsec_t  now, elapsed;

    /*
     * Restarting the trace (no valid inbound traceparent was accepted):
     * drop any inbound tracestate per W3C Trace Context — vendor state
     * from a rejected or absent context must not seed the new root span,
     * be forwarded to the peer or application, or be echoed back.
     */
    if (r->otel->trace_id == NULL && r->otel->trace_state.length != 0) {
        nxt_otel_drop_tracestate(r);
    }

    /*
     * The span is created after the whole request header is parsed, or on
     * an error before that.  The SDK would stamp it with the creation time,
     * so a slow header read would be missing from the span and a 408 would
     * last zero nanoseconds.  Pass the time since the request arrived; the
     * same interval as "$request_time".  The thread time is updated once per
     * event loop turn, so the two values can be equal, never reversed.
     */
    now = nxt_thread_monotonic_time(task->thread);
    elapsed = (now > r->start_time) ? now - r->start_time : 0;

    r->otel->trace =
        nxt_otel_rs_get_or_create_trace(r->otel->trace_id,
                                        r->otel->parent_id,
                                        r->otel->trace_flags,
                                        &r->otel->trace_state,
                                        (uint64_t) elapsed);
    if (r->otel->trace == NULL) {
        nxt_log(task, NXT_LOG_ERR, "error generating otel span");
        nxt_otel_state_transition(r->otel, NXT_OTEL_ERROR_STATE);
        return;
    }

    /*
     * Bind the span to the request memory pool right away, so that from here
     * on no exit path can drop the request without releasing the span.
     */
    if (nxt_slow_path(nxt_mp_cleanup(r->mem_pool, nxt_otel_span_pool_cleanup,
                                     task, r->otel, NULL) != NXT_OK))
    {
        /*
         * Without the cleanup nothing guarantees the span is released on an
         * abort, so end it now instead of tracing this request and risking a
         * leak.
         */
        nxt_log(task, NXT_LOG_ERR, "couldn't register otel span cleanup");

        nxt_otel_rs_send_trace(r->otel->trace);
        r->otel->trace = NULL;

        nxt_otel_state_transition(r->otel, NXT_OTEL_ERROR_STATE);
        return;
    }

    r->otel->recording = nxt_otel_rs_is_recording(r->otel->trace);

    nxt_otel_state_transition(r->otel, NXT_OTEL_HEADER_STATE);
}


void
nxt_otel_test_and_call_state(nxt_task_t *task, nxt_http_request_t *r)
{
    if (r == NULL || r->otel == NULL) {
        return;
    }

    switch (r->otel->status) {
    case NXT_OTEL_UNINIT_STATE:
        return;
    case NXT_OTEL_INIT_STATE:
        nxt_otel_trace_and_span_init(task, r);
        break;
    case NXT_OTEL_HEADER_STATE:
        nxt_otel_span_add_headers(task, r);
        break;
    case NXT_OTEL_BODY_STATE:
        /*
         * There are three calls on the normal path: request start (INIT),
         * request ready (HEADER) and response header send.  The last one
         * finds BODY, so it adds the body size and ends the span at once.
         * The span must not start before the whole request header is
         * parsed, or an inbound traceparent is not yet known.
         */
        nxt_otel_span_add_body(r);
        nxt_fallthrough;

    case NXT_OTEL_COLLECT_STATE:
        nxt_otel_span_collect(task, r);
        break;
    case NXT_OTEL_ERROR_STATE:
        nxt_otel_error(task, r);
        break;
    }
}


// called in nxt_http_request_error
void
nxt_otel_request_error_path(nxt_task_t *task, nxt_http_request_t *r)
{
    if (r->otel == NULL) {
        return;
    }

    /*
     * The error can come before the request attributes are added: in INIT
     * while the header is still read (a 400 or a 408), or in HEADER while
     * the body is read (a bad chunk or a body timeout).  Run the missing
     * steps here, so that the span is started from the fields parsed so
     * far, gets the request attributes and propagates the traceparent.
     * In BODY these steps are done, so only the response field, cleared
     * by the error, is added again.
     */
    if (r->otel->status == NXT_OTEL_INIT_STATE) {
        nxt_otel_test_and_call_state(task, r);
    }

    if (r->otel->status == NXT_OTEL_HEADER_STATE) {
        nxt_otel_test_and_call_state(task, r);

    } else if (r->otel->trace != NULL) {
        nxt_otel_propagate_header(task, r);
    }

    if (r->otel->trace == NULL) {
        return;
    }

    nxt_otel_state_transition(r->otel, NXT_OTEL_COLLECT_STATE);
    nxt_otel_test_and_call_state(task, r);
}


static nxt_bool_t
nxt_otel_segment_valid(const char *s, size_t len)
{
    /* W3C Trace Context segments are fixed-length lowercase hex (HEXDIGLC). */

    if (strlen(s) != len) {
        return 0;
    }

    for ( ; *s != '\0'; s++) {
        if ((*s < '0' || *s > '9') && (*s < 'a' || *s > 'f')) {
            return 0;
        }
    }

    return 1;
}


static nxt_bool_t
nxt_otel_segment_all_zero(const char *s)
{
    for ( ; *s != '\0'; s++) {
        if (*s != '0') {
            return 0;
        }
    }

    return 1;
}


nxt_int_t
nxt_otel_parse_traceparent(void *ctx, nxt_http_field_t *field, uintptr_t data)
{
    char                *copy, *version, *trace_id, *parent_id, *trace_flags;
    nxt_http_request_t  *r;

    /*
     * For information on parsing the traceparent header:
     * https://www.w3.org/TR/trace-context/#traceparent-header
     * A summary of the traceparent header value format follows:
     * Traceparent: "$a-$b-$c-$d"
     *   a. version (2 hex digits) (ff is forbidden)
     *   b. trace_id (32 hex digits) (all zeroes forbidden)
     *   c. parent_id (16 hex digits) (all zeroes forbidden)
     *   d. flags (2 hex digits)
     */

    r = ctx;
    if (r->otel == NULL) {
        return NXT_OK;
    }

    if (field->value_length != NXT_OTEL_TRACEPARENT_LEN) {
        goto error_state;
    }

    /*
     * strsep is destructive so we make a copy of the field
     */
    copy = nxt_mp_zalloc(r->mem_pool, field->value_length + 1);
    if (nxt_slow_path(copy == NULL)) {
        goto error_state;
    }
    memcpy(copy, field->value, field->value_length);

    /*
     * Parse into locals first and only commit to r->otel on success, so a
     * malformed field never clobbers context already accepted from an earlier
     * valid traceparent in the same request (fields are processed in wire
     * order).
     */
    version = strsep(&copy, "-");
    trace_id = strsep(&copy, "-");
    parent_id = strsep(&copy, "-");
    trace_flags = strsep(&copy, "-");

    if (version == NULL || trace_id == NULL
        || parent_id == NULL || trace_flags == NULL)
    {
        goto error_state;
    }

    /*
     * Validate content, not just shape: fixed segment lengths (a misplaced
     * hyphen shifts them, so this also rejects extra segments within the
     * checked total length), lowercase hex per the W3C ABNF (HEXDIGLC), the
     * forbidden "ff" version, and all-zero trace/parent ids, which the spec
     * defines as invalid.  Anything else would be inherited and re-emitted
     * verbatim downstream and in the response.
     */
    if (!nxt_otel_segment_valid(version, 2)
        || !nxt_otel_segment_valid(trace_id, 32)
        || !nxt_otel_segment_valid(parent_id, 16)
        || !nxt_otel_segment_valid(trace_flags, 2))
    {
        goto error_state;
    }

    if (memcmp(version, "ff", 2) == 0
        || nxt_otel_segment_all_zero(trace_id)
        || nxt_otel_segment_all_zero(parent_id))
    {
        goto error_state;
    }

    r->otel->version = (u_char *) version;
    r->otel->trace_id = (u_char *) trace_id;
    r->otel->parent_id = (u_char *) parent_id;
    r->otel->trace_flags = (u_char *) trace_flags;

    return NXT_OK;

error_state:
    /*
     * A malformed inbound traceparent is ignored per W3C Trace Context
     * (§3.2.2.3): the trace is restarted, not rejected. We do NOT fail the
     * request (return NXT_OK, not NXT_ERROR): failing this header-parse
     * callback aborts the request as a 500, letting any client force an outage
     * with a bad client-supplied header. We also do NOT transition to
     * ERROR_STATE: that would disable telemetry for the request (the next
     * dispatch would drop to UNINIT_STATE via nxt_otel_error), losing the span
     * and the response traceparent. Staying in INIT_STATE with a NULL trace_id
     * makes the state machine start a fresh root span
     * (nxt_otel_trace_and_span_init -> get_or_create_trace).
     *
     * We leave r->otel untouched: if an earlier valid traceparent was accepted,
     * its context is preserved (inherit it); otherwise the fields are still
     * NULL and the trace restarts. Either way skip this bad header on the
     * request so it is not forwarded to a proxied peer or the application
     * alongside the inherited/restarted one.
     */
    field->skip = 1;

    return NXT_OK;
}


nxt_int_t
nxt_otel_parse_tracestate(void *ctx, nxt_http_field_t *field, uintptr_t data)
{
    nxt_str_t           s;
    nxt_http_field_t    *f;
    nxt_http_request_t  *r;

    s.length = field->value_length;
    s.start = field->value;

    r = ctx;
    if (r->otel == NULL) {
        return NXT_OK;
    }

    r->otel->trace_state = s;

    /*
     * trace_state is forwarded into the Rust SDK at span creation
     * (nxt_otel_trace_and_span_init -> nxt_otel_rs_get_or_create_trace), so
     * vendor context is preserved on the continued trace. We also echo it back
     * to the peer in the response below.
     */

    f = nxt_http_resp_field_add(&r->resp, r->mem_pool);
    if (nxt_fast_path(f != NULL)) {
        *f = *field;
    }

    return NXT_OK;
}


/*
 * Flush the telemetry pipeline on the way out of the process.
 *
 * Called from nxt_runtime_exit(), the single funnel every router exit passes
 * through (signal handlers, the "quit" port message and internal failures all
 * converge on nxt_runtime_quit() -> nxt_runtime_exit() -> exit()).  Without
 * this the batch processor's queue -- up to MAX_QUEUE_SIZE (4096) spans plus
 * whatever is in the batch being assembled -- is simply discarded.
 *
 * The flush is bounded rather than unconditional.  A blocking shutdown waits
 * for the exporter's own 10s timeout when the collector is unreachable, which
 * would trade "loses spans on exit" for "takes ten seconds to stop", a far
 * more visible regression for anything supervising unitd.  The budget below is
 * comfortably more than a reachable collector needs (a local OTLP endpoint
 * answers in milliseconds) and short enough that a dead one is not felt.
 */

#define NXT_OTEL_EXIT_FLUSH_TIMEOUT_MS  2000

void
nxt_otel_shutdown(nxt_task_t *task)
{
    if (!nxt_otel_rs_is_init()) {
        return;
    }

    nxt_log(task, NXT_LOG_DEBUG, "otel: flushing spans before exit");

    /*
     * NXT_OTEL_SHUTDOWN_FLUSHED is not a promise that nothing was lost: the
     * router's worker engines are still live here, so a span ended after the
     * flush reaches an already shut down provider and is dropped silently.
     * That one stays unreportable until producers can be quiesced, which is
     * the P5 graceful-shutdown work, tracked in issue #219.
     */
    switch (nxt_otel_rs_shutdown_bounded(NXT_OTEL_EXIT_FLUSH_TIMEOUT_MS)) {

    case NXT_OTEL_SHUTDOWN_TIMEOUT:
        nxt_log(task, NXT_LOG_WARN,
                "otel: the final span flush did not complete within %d ms, "
                "exiting anyway; the spans it held are lost",
                NXT_OTEL_EXIT_FLUSH_TIMEOUT_MS);
        break;

    case NXT_OTEL_SHUTDOWN_FAILED:
        nxt_log(task, NXT_LOG_WARN,
                "otel: span export to the collector failed, exiting anyway; "
                "the spans of at least one batch are lost");
        break;

    default:
        nxt_log(task, NXT_LOG_DEBUG, "otel: span flush complete");
        break;
    }
}


void
nxt_otel_log_callback(nxt_uint_t log_level, const char *arg)
{
    nxt_thread_t  *thr = nxt_thread();

    nxt_log(thr->task, log_level, "otel: %s", arg);
}
