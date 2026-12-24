
/*
 * Copyright (C) FreeUnit contributors
 */

#include <nxt_router.h>
#include <nxt_http.h>
#include <nxt_upstream.h>
#include <nxt_h2proto.h>


/*
 * nxt_h2p_conn_ prefix is used for connection handlers.
 * nxt_h2p_request_ prefix is used for the HTTP/2 protocol request hooks.
 * nxt_h2p_on_ prefix is used for the nghttp2 callbacks.
 *
 * Only nxt_h2p_conn_process() sends responses and closes the connection.  All
 * the other handlers, hooks and callbacks change the state of the session and
 * of the streams, and post it to the work queue: nghttp2 forbids re-entering
 * the session from a callback, and a failed request can close at once and
 * release its stream under its caller.  Also the frames of everything that
 * has happened in one iteration of the event engine go out in one write.
 */

static nxt_int_t nxt_h2p_init(nxt_task_t *task);
static void nxt_h2p_conn_init(nxt_task_t *task, nxt_conn_t *c);
static void nxt_h2p_conns_drain(nxt_task_t *task, nxt_event_engine_t *engine);
static nxt_int_t nxt_h2p_session_create(nxt_task_t *task, nxt_h2proto_t *h2c,
    nxt_socket_conf_t *skcf);
static void nxt_h2p_conn_read(nxt_task_t *task, void *obj, void *data);
static void nxt_h2p_conn_post(nxt_h2proto_t *h2c);
static void nxt_h2p_conn_process(nxt_task_t *task, void *obj, void *data);
static nxt_int_t nxt_h2p_conn_flush(nxt_task_t *task, nxt_h2proto_t *h2c);
static void nxt_h2p_conn_window_check(nxt_h2proto_t *h2c);
static nxt_bool_t nxt_h2p_conn_window_expire(nxt_task_t *task,
    nxt_h2proto_t *h2c, nxt_socket_conf_t *skcf);
static void nxt_h2p_conn_sent(nxt_task_t *task, void *obj, void *data);
static void nxt_h2p_conn_free(nxt_task_t *task, nxt_h2proto_t *h2c);
static void nxt_h2p_conn_cleanup(nxt_task_t *task, void *obj, void *data);
static void nxt_h2p_conn_error(nxt_task_t *task, void *obj, void *data);
static void nxt_h2p_conn_read_timeout(nxt_task_t *task, void *obj, void *data);
static void nxt_h2p_conn_send_timeout(nxt_task_t *task, void *obj, void *data);
static nxt_msec_t nxt_h2p_conn_timer_value(nxt_conn_t *c, uintptr_t data);
static nxt_msec_t nxt_h2p_conn_deadline(nxt_h2proto_t *h2c,
    nxt_socket_conf_t *skcf, nxt_uint_t *expired);
static void nxt_h2p_deadline(nxt_msec_t *next, nxt_uint_t *expired,
    nxt_uint_t what, nxt_msec_t now, nxt_msec_t start, nxt_msec_t timeout);
static void nxt_h2p_conn_timer_update(nxt_h2proto_t *h2c);
static void nxt_h2p_progress_expire(nxt_task_t *task, nxt_h2proto_t *h2c,
    nxt_socket_conf_t *skcf);
static nxt_msec_t nxt_h2p_stream_timeout(nxt_h2proto_t *h2c,
    nxt_h2p_stream_t *stream, nxt_socket_conf_t *skcf);
static void nxt_h2p_stream_progress(nxt_h2p_stream_t *stream);
static void nxt_h2p_conn_expire(nxt_task_t *task, nxt_h2proto_t *h2c);
static nxt_msec_t nxt_h2p_conn_send_timer_value(nxt_conn_t *c,
    uintptr_t data);
static void nxt_h2p_conn_abort(nxt_task_t *task, nxt_h2proto_t *h2c,
    int64_t goaway);
static nxt_buf_t *nxt_h2p_goaway_frame(nxt_task_t *task, nxt_h2proto_t *h2c,
    uint32_t error_code);
static void nxt_h2p_streams_fail(nxt_task_t *task, nxt_h2proto_t *h2c);
static void nxt_h2p_conn_goaway(nxt_h2proto_t *h2c, int32_t last_id);
static nxt_bool_t nxt_h2p_conn_leaving(nxt_h2proto_t *h2c);
static void nxt_h2p_conn_drain(nxt_h2proto_t *h2c);
static void nxt_h2p_conns_walk(nxt_queue_t *queue);
static void nxt_h2p_release(nxt_h2proto_t *h2c);
static void nxt_h2p_stream_free(nxt_h2proto_t *h2c, nxt_h2p_stream_t *stream);

static int nxt_h2p_on_begin_headers(nghttp2_session *session,
    const nghttp2_frame *frame, void *user_data);
static int nxt_h2p_stream_refuse(nxt_h2proto_t *h2c, int32_t stream_id);
static int nxt_h2p_on_header(nghttp2_session *session,
    const nghttp2_frame *frame, const uint8_t *name, size_t namelen,
    const uint8_t *value, size_t valuelen, uint8_t flags, void *user_data);
static int nxt_h2p_on_frame_recv(nghttp2_session *session,
    const nghttp2_frame *frame, void *user_data);
static int nxt_h2p_on_data_chunk_recv(nghttp2_session *session,
    uint8_t flags, int32_t stream_id, const uint8_t *data, size_t len,
    void *user_data);
static int nxt_h2p_on_stream_close(nghttp2_session *session,
    int32_t stream_id, uint32_t error_code, void *user_data);
static int nxt_h2p_on_frame_send(nghttp2_session *session,
    const nghttp2_frame *frame, void *user_data);
static ssize_t nxt_h2p_data_length(nghttp2_session *session,
    uint8_t frame_type, int32_t stream_id, int32_t session_window,
    int32_t stream_window, uint32_t max_frame_size, void *user_data);
static ssize_t nxt_h2p_data_read(nghttp2_session *session, int32_t stream_id,
    uint8_t *buf, size_t length, uint32_t *data_flags,
    nghttp2_data_source *source, void *user_data);
static void nxt_h2p_body_taken(nxt_task_t *task, nxt_http_stream_t *s,
    size_t size);

static nxt_conn_t *nxt_h2p_request_conn(nxt_http_proto_t proto);
static void nxt_h2p_request_local_addr(nxt_task_t *task, nxt_http_request_t *r);
static void nxt_h2p_request_header_send(nxt_task_t *task,
    nxt_http_request_t *r, nxt_work_handler_t body_handler, void *data);
static void nxt_h2p_request_send(nxt_task_t *task, nxt_http_request_t *r,
    nxt_buf_t *out);
static void nxt_h2p_request_discard(nxt_task_t *task, nxt_http_request_t *r,
    nxt_buf_t *last);
static void nxt_h2p_request_close(nxt_task_t *task, nxt_http_proto_t proto,
    nxt_socket_conf_joint_t *joint);


static const nxt_conn_state_t  nxt_h2p_read_state;
static const nxt_conn_state_t  nxt_h2p_write_state;

static const nxt_str_t  nxt_h2p_version = nxt_string("HTTP/2.0");

static const nxt_http_stream_ops_t  nxt_h2p_stream_ops = {
    .body_taken = nxt_h2p_body_taken,
};


static const uint32_t  nxt_h2p_compat[] = NXT_HTTP_PROTO_LIB_COMPAT;


const nxt_http_proto_lib_t  nxt_h2p_lib = {
    .version = NXT_HTTP_PROTO_LIB_VERSION,
    .compat_length = sizeof(nxt_h2p_compat),
    .compat = nxt_h2p_compat,

    .protocol = NXT_HTTP_PROTO_H2,
    .init = nxt_h2p_init,

    .table = {
        .alpn             = nxt_string("h2"),

        .conn_start       = nxt_h2p_conn_init,
        .conn_idle_close  = nxt_http_conn_closing,
        .conns_drain      = nxt_h2p_conns_drain,
        .request_conn     = nxt_h2p_request_conn,

        .body_read        = nxt_http_stream_body_read,
        .local_addr       = nxt_h2p_request_local_addr,
        .header_send      = nxt_h2p_request_header_send,
        .send             = nxt_h2p_request_send,
        .body_bytes_sent  = nxt_http_stream_body_bytes_sent,
        .discard          = nxt_h2p_request_discard,
        .close            = nxt_h2p_request_close,

        .resp_connection  = nxt_http_stream_resp_connection,
        .resp_chunked     = nxt_http_stream_resp_chunked,
    },
};


/* What has expired, from nxt_h2p_conn_deadline(). */
#define NXT_H2P_EXPIRED_PROGRESS  1
#define NXT_H2P_EXPIRED_DRAIN     2
#define NXT_H2P_EXPIRED_WINDOW    4


static nxt_int_t
nxt_h2p_init(nxt_task_t *task)
{
    return NXT_OK;
}


static void
nxt_h2p_conn_init(nxt_task_t *task, nxt_conn_t *c)
{
    size_t                   size;
    nxt_buf_t                *b, *in;
    nxt_h2proto_t            *h2c;
    nxt_event_engine_t       *engine;
    nxt_socket_conf_joint_t  *joint;

    nxt_debug(task, "h2p conn init");

    engine = task->thread->engine;
    joint = c->listen->socket.data;
    h2c = NULL;

    if (nxt_slow_path(joint == NULL || c->listen->draining)) {
        goto fail;
    }

    h2c = nxt_mp_zget(c->mem_pool, sizeof(nxt_h2proto_t));
    if (nxt_slow_path(h2c == NULL)) {
        goto fail;
    }

    h2c->conn = c;
    h2c->joint = joint;
    nxt_queue_init(&h2c->streams);

    /*
     * Whatever path frees the connection, the pool cleanup deletes the
     * nghttp2 session, which is allocated with malloc() outside c->mem_pool,
     * if nxt_h2p_conn_process() has not, and releases the joint reference below.
     */
    if (nxt_slow_path(nxt_mp_cleanup(c->mem_pool, nxt_h2p_conn_cleanup,
                                     &engine->task, h2c, NULL)
                      != NXT_OK))
    {
        goto fail;
    }

    /*
     * The connection holds its configuration until it is freed: the TLS
     * connection reads its nxt_tls_conf_t, which lives in that
     * configuration, until the TLS shutdown is over, and that is after the
     * last request has released its own reference.
     */
    joint->count++;

    b = nxt_buf_mem_alloc(c->mem_pool, NXT_H2P_READ_BUFFER_SIZE, 0);
    if (nxt_slow_path(b == NULL)) {
        goto fail;
    }

    if (nxt_h2p_session_create(task, h2c, joint->socket_conf) != NXT_OK) {
        goto fail;
    }

    /*
     * The idle state read the first bytes (the client preface) into an
     * engine buffer that is smaller than the h2 read buffer; move them.
     */
    in = c->read;

    if (in != NULL) {
        size = nxt_buf_mem_used_size(&in->mem);
        b->mem.free = nxt_cpymem(b->mem.free, in->mem.pos, size);

        nxt_event_engine_buf_mem_free(engine, in);
    }

    c->read = b;
    c->socket.data = h2c;
    c->read_state = &nxt_h2p_read_state;
    c->write_state = &nxt_h2p_write_state;

    h2c->idle_start = task->thread->engine->timers.now;

    /* Frames of all streams are in one write, so nothing waits for more. */
    if (!c->tcp_nodelay) {
        nxt_conn_tcp_nodelay_on(task, c);
    }

    nxt_h2p_conn_read(&c->task, c, h2c);

    return;

fail:

    if (h2c != NULL && h2c->session != NULL) {
        nghttp2_session_del(h2c->session);
        h2c->session = NULL;
    }

    if (c->read != NULL) {
        nxt_event_engine_buf_mem_free(engine, c->read);
        c->read = NULL;
    }

    nxt_http_conn_closing(task, c);
}


static nxt_int_t
nxt_h2p_session_create(nxt_task_t *task, nxt_h2proto_t *h2c,
    nxt_socket_conf_t *skcf)
{
    int                        rc;
    nghttp2_option             *opt;
    nghttp2_settings_entry     iv[4];
    nghttp2_session_callbacks  *cbs;

    rc = nghttp2_session_callbacks_new(&cbs);
    if (nxt_slow_path(rc != 0)) {
        return NXT_ERROR;
    }

    nghttp2_session_callbacks_set_on_begin_headers_callback(cbs,
                                                nxt_h2p_on_begin_headers);
    nghttp2_session_callbacks_set_on_header_callback(cbs, nxt_h2p_on_header);
    nghttp2_session_callbacks_set_on_frame_recv_callback(cbs,
                                                nxt_h2p_on_frame_recv);
    nghttp2_session_callbacks_set_on_data_chunk_recv_callback(cbs,
                                                nxt_h2p_on_data_chunk_recv);
    nghttp2_session_callbacks_set_on_stream_close_callback(cbs,
                                                nxt_h2p_on_stream_close);
    nghttp2_session_callbacks_set_on_frame_send_callback(cbs,
                                                nxt_h2p_on_frame_send);
    nghttp2_session_callbacks_set_data_source_read_length_callback(cbs,
                                                nxt_h2p_data_length);

    rc = nghttp2_option_new(&opt);
    if (nxt_slow_path(rc != 0)) {
        nghttp2_session_callbacks_del(cbs);
        return NXT_ERROR;
    }

    /* ADR 0005, "Security requirements". */
    nghttp2_option_set_stream_reset_rate_limit(opt, NXT_H2P_RST_BURST,
                                               NXT_H2P_RST_RATE);
    nghttp2_option_set_max_continuations(opt, NXT_H2P_MAX_CONTINUATIONS);
    nghttp2_option_set_max_settings(opt, NXT_H2P_MAX_SETTINGS);
    nghttp2_option_set_max_deflate_dynamic_table_size(opt,
                                                NXT_H2P_HEADER_TABLE_SIZE);
    /* The core opens the windows: see nxt_h2p_body_taken(). */
    nghttp2_option_set_no_auto_window_update(opt, 1);

    rc = nghttp2_session_server_new2(&h2c->session, cbs, h2c, opt);

    nghttp2_option_del(opt);
    nghttp2_session_callbacks_del(cbs);

    if (nxt_slow_path(rc != 0)) {
        nxt_alert(task, "nghttp2_session_server_new2() failed: %s",
                  nghttp2_strerror(rc));
        return NXT_ERROR;
    }

    iv[0].settings_id = NGHTTP2_SETTINGS_MAX_CONCURRENT_STREAMS;
    iv[0].value = NXT_H2P_MAX_CONCURRENT_STREAMS;
    iv[1].settings_id = NGHTTP2_SETTINGS_INITIAL_WINDOW_SIZE;
    iv[1].value = NXT_H2P_STREAM_WINDOW;
    iv[2].settings_id = NGHTTP2_SETTINGS_MAX_HEADER_LIST_SIZE;
    iv[2].value = skcf->large_header_buffer_size * skcf->large_header_buffers;
    iv[3].settings_id = NGHTTP2_SETTINGS_HEADER_TABLE_SIZE;
    iv[3].value = NXT_H2P_HEADER_TABLE_SIZE;

    rc = nghttp2_submit_settings(h2c->session, NGHTTP2_FLAG_NONE, iv,
                                 nxt_nitems(iv));
    if (nxt_slow_path(rc != 0)) {
        return NXT_ERROR;
    }

    rc = nghttp2_session_set_local_window_size(h2c->session,
                                               NGHTTP2_FLAG_NONE, 0,
                                               NXT_H2P_CONN_WINDOW);
    if (nxt_slow_path(rc != 0)) {
        return NXT_ERROR;
    }

    return NXT_OK;
}


static const nxt_conn_state_t  nxt_h2p_read_state
    nxt_aligned(64) =
{
    .ready_handler = nxt_h2p_conn_read,
    .close_handler = nxt_h2p_conn_error,
    .error_handler = nxt_h2p_conn_error,

    .timer_handler = nxt_h2p_conn_read_timeout,
    .timer_value = nxt_h2p_conn_timer_value,
    .timer_data = offsetof(nxt_socket_conf_t, idle_timeout),
    .timer_autoreset = 1,
};


static const nxt_conn_state_t  nxt_h2p_write_state
    nxt_aligned(64) =
{
    .ready_handler = nxt_h2p_conn_sent,
    .error_handler = nxt_h2p_conn_error,

    .timer_handler = nxt_h2p_conn_send_timeout,
    .timer_value = nxt_h2p_conn_send_timer_value,
    .timer_data = offsetof(nxt_socket_conf_t, send_timeout),
    .timer_autoreset = 1,
};


static void
nxt_h2p_conn_read(nxt_task_t *task, void *obj, void *data)
{
    size_t         size;
    int64_t        error;
    ssize_t        n;
    nxt_buf_mem_t  *bm;
    nxt_conn_t     *c;
    nxt_h2proto_t  *h2c;

    c = obj;
    h2c = data;

    nxt_debug(task, "h2p conn read");

    if (h2c == NULL || h2c->closing) {
        return;
    }

    bm = &c->read->mem;
    size = nxt_buf_mem_used_size(bm);

    n = nghttp2_session_mem_recv(h2c->session, bm->pos, size);

    bm->pos = bm->start;
    bm->free = bm->start;

    if (nxt_fast_path(n >= 0)) {
        /*
         * nghttp2 stops a flood only when its GOAWAY has been taken, and the
         * next read would run before the posted work.
         */
        if (nxt_slow_path(nxt_h2p_conn_flush(task, h2c) != NXT_OK)) {
            nxt_h2p_conn_abort(task, h2c, -1);
            return;
        }

        nxt_h2p_conn_post(h2c);
        nxt_conn_read(task->thread->engine, c);

        return;
    }

    nxt_log(task, NXT_LOG_INFO, "h2p session error: %s",
            nghttp2_strerror((int) n));

    switch (n) {

    case NGHTTP2_ERR_FLOODED:
    case NGHTTP2_ERR_TOO_MANY_SETTINGS:
    case NGHTTP2_ERR_TOO_MANY_CONTINUATIONS:
        error = NGHTTP2_ENHANCE_YOUR_CALM;
        break;

    case NGHTTP2_ERR_NOMEM:
    case NGHTTP2_ERR_CALLBACK_FAILURE:
        error = NGHTTP2_INTERNAL_ERROR;
        break;

    default:
        error = NGHTTP2_PROTOCOL_ERROR;
        break;
    }

    nxt_h2p_conn_abort(task, h2c, error);
}


static void
nxt_h2p_conn_post(nxt_h2proto_t *h2c)
{
    nxt_conn_t  *c;

    if (!h2c->posted) {
        h2c->posted = 1;
        c = h2c->conn;

        nxt_work_queue_add(&c->task.thread->engine->write_work_queue,
                           nxt_h2p_conn_process, &c->task, c, h2c);
    }
}


/* See the comment at the top. */

static void
nxt_h2p_conn_process(nxt_task_t *task, void *obj, void *data)
{
    nxt_conn_t     *c;
    nxt_h2proto_t  *h2c;

    c = obj;
    h2c = data;

    nxt_debug(task, "h2p conn process");

    h2c->posted = 0;

    if (nxt_slow_path(c->socket.fd == -1)) {
        nxt_h2p_conn_free(task, h2c);
        return;
    }

    if (!h2c->failed) {
        nxt_h2p_conn_drain(h2c);

        if (nxt_slow_path(nxt_h2p_conn_flush(task, h2c) != NXT_OK)) {
            nxt_h2p_conn_abort(task, h2c, -1);

        } else if (!h2c->closing
                   && !nghttp2_session_want_read(h2c->session)
                   && !nghttp2_session_want_write(h2c->session))
        {
            /*
             * The session is over after a GOAWAY, so the answers of the
             * requests that are left cannot be sent.
             */
            nxt_h2p_conn_expire(task, h2c);
        }
    }

    if (h2c->stream_count == 0) {

        if (h2c->closing) {
            /* A posted handler must not run on a closed connection. */

            if (!h2c->posted && c->write == NULL
                && (h2c->failed || !nghttp2_session_want_write(h2c->session)))
            {
                nxt_h2p_release(h2c);
                nxt_http_conn_closing(task, c);
            }

            return;
        }

        if (c->idle != NXT_CONN_TRACK_IDLE) {
            h2c->idle_start = task->thread->engine->timers.now;

            nxt_conn_idle(task->thread->engine, c);
            nxt_h2p_conn_timer_update(h2c);
        }

        return;
    }

    if (!h2c->closing) {
        nxt_h2p_conn_window_check(h2c);
    }
}


/*
 * Pull frames from nghttp2 into buffers on c->write.  One frame per
 * nghttp2_session_mem_send() call; the nghttp2 data provider runs inside it,
 * so the response buffers are copied here into the frame.  Stop when
 * NXT_H2P_WRITE_LIMIT bytes wait to be written; nxt_h2p_conn_sent() calls
 * again when they are out.
 */

static nxt_int_t
nxt_h2p_conn_flush(nxt_task_t *task, nxt_h2proto_t *h2c)
{
    size_t              size;
    ssize_t             n;
    nxt_buf_t           *b, *head, **tail;
    nxt_conn_t          *c;
    const uint8_t       *data;
    nxt_event_engine_t  *engine;

    c = h2c->conn;
    engine = task->thread->engine;

    head = NULL;
    tail = &head;
    b = NULL;

    while (h2c->write_size < NXT_H2P_WRITE_LIMIT) {
        n = nghttp2_session_mem_send(h2c->session, &data);

        if (n <= 0) {
            if (nxt_slow_path(n < 0)) {
                nxt_log(task, NXT_LOG_INFO, "h2p send error: %s",
                        nghttp2_strerror((int) n));
                goto fail;
            }

            break;
        }

        size = n;

        if (b == NULL || (size_t) nxt_buf_mem_free_size(&b->mem) < size) {
            b = nxt_event_engine_buf_mem_alloc(engine,
                                    nxt_max((size_t) NXT_H2P_WRITE_BUFFER_SIZE,
                                            size));
            if (nxt_slow_path(b == NULL)) {
                goto fail;
            }

            *tail = b;
            tail = &b->next;
        }

        b->mem.free = nxt_cpymem(b->mem.free, data, size);
        h2c->write_size += size;
    }

    if (head != NULL) {
        if (c->write == NULL) {
            c->write = head;
            nxt_conn_write(engine, c);

        } else {
            nxt_buf_chain_add(&c->write, head);
        }
    }

    return NXT_OK;

fail:

    while (head != NULL) {
        b = head;
        head = b->next;

        nxt_event_engine_buf_mem_free(engine, b);
    }

    return NXT_ERROR;
}


/*
 * A response that has data to send while the client's flow-control window
 * is exhausted waits for WINDOW_UPDATE; nghttp2 does not even ask the data
 * provider.  A client that never sends one would hold the stream and its
 * request for ever.  Each flush notes when a stream's own window runs out,
 * and apart from that when the connection window runs out while some
 * response has data to send; the read timer gives each wait send_timeout,
 * see nxt_h2p_conn_window_expire().  The two waits have separate start
 * times: streams run out of window at different times, and a connection
 * window that has just run out must not inherit an older stream wait.  A
 * write that TCP holds back is not a window wait: the write timer covers
 * it.
 */

static void
nxt_h2p_conn_window_check(nxt_h2proto_t *h2c)
{
    int32_t           conn_window;
    nxt_msec_t        now;
    nxt_bool_t        armed, sending;
    nxt_queue_link_t  *lnk;
    nxt_h2p_stream_t  *stream;

    now = h2c->conn->socket.task->thread->engine->timers.now;
    conn_window = nghttp2_session_get_remote_window_size(h2c->session);
    armed = 0;
    sending = 0;

    for (lnk = nxt_queue_first(&h2c->streams);
         lnk != nxt_queue_tail(&h2c->streams);
         lnk = nxt_queue_next(lnk))
    {
        stream = nxt_queue_link_data(lnk, nxt_h2p_stream_t, link);

        if (stream->s.out == NULL || stream->s.request == NULL || stream->closed
            || stream->s.failed || stream->no_provider)
        {
            stream->window_wait = 0;
            continue;
        }

        sending = 1;

        if (nghttp2_session_get_stream_remote_window_size(h2c->session,
                                                          stream->id)
            <= 0)
        {
            if (!stream->window_wait) {
                stream->window_wait = 1;
                stream->window_start = now;
                armed = 1;
            }

        } else {
            stream->window_wait = 0;
        }
    }

    if (sending && conn_window <= 0) {
        if (!h2c->window_wait) {
            h2c->window_wait = 1;
            h2c->conn_window_start = now;
            armed = 1;
        }

    } else {
        h2c->window_wait = 0;
    }

    if (armed) {
        nxt_h2p_conn_timer_update(h2c);
    }
}


/*
 * If the connection window has been exhausted for send_timeout, no stream
 * can move: GOAWAY and close.  Otherwise the streams whose own window has
 * been exhausted for send_timeout get RST_STREAM(CANCEL); their requests
 * fail and the other streams go on.  Returns 1 if the connection is
 * closing.
 */

static nxt_bool_t
nxt_h2p_conn_window_expire(nxt_task_t *task, nxt_h2proto_t *h2c,
    nxt_socket_conf_t *skcf)
{
    int32_t           elapsed;
    nxt_msec_t        now;
    nxt_queue_link_t  *lnk;
    nxt_h2p_stream_t  *stream;

    now = task->thread->engine->timers.now;

    if (h2c->window_wait) {
        elapsed = nxt_msec_diff(now, h2c->conn_window_start);

        if (elapsed >= 0 && (nxt_msec_t) elapsed >= skcf->send_timeout
            && nghttp2_session_get_remote_window_size(h2c->session) <= 0)
        {
            nxt_log(task, NXT_LOG_INFO,
                    "h2p client timed out: connection flow-control window "
                    "exhausted for %M ms", skcf->send_timeout);

            nxt_h2p_conn_expire(task, h2c);
            return 1;
        }
    }

    for (lnk = nxt_queue_first(&h2c->streams);
         lnk != nxt_queue_tail(&h2c->streams);
         lnk = nxt_queue_next(lnk))
    {
        stream = nxt_queue_link_data(lnk, nxt_h2p_stream_t, link);

        if (!stream->window_wait) {
            continue;
        }

        elapsed = nxt_msec_diff(now, stream->window_start);

        if (elapsed < 0 || (nxt_msec_t) elapsed < skcf->send_timeout) {
            continue;
        }

        nxt_log(task, NXT_LOG_INFO,
                "h2p stream %D: client timed out: flow-control window "
                "exhausted for %M ms", stream->id, skcf->send_timeout);

        stream->window_wait = 0;

        (void) nghttp2_submit_rst_stream(h2c->session, NGHTTP2_FLAG_NONE,
                                         stream->id, NGHTTP2_CANCEL);
    }

    /* nghttp2 closes the streams, and on_stream_close fails the requests. */
    nxt_h2p_conn_post(h2c);

    return 0;
}


static void
nxt_h2p_conn_sent(nxt_task_t *task, void *obj, void *data)
{
    nxt_buf_t           *b;
    nxt_conn_t          *c;
    nxt_h2proto_t       *h2c;
    nxt_event_engine_t  *engine;

    c = obj;
    h2c = data;

    nxt_debug(task, "h2p conn sent");

    if (h2c == NULL) {
        return;
    }

    engine = task->thread->engine;

    c->write = nxt_sendbuf_completion(task, &engine->fast_work_queue, c->write);

    h2c->write_size = 0;

    for (b = c->write; b != NULL; b = b->next) {
        h2c->write_size += nxt_buf_mem_used_size(&b->mem);
    }

    if (c->write != NULL && c->socket.fd != -1) {
        nxt_conn_write(engine, c);
        return;
    }

    nxt_h2p_conn_post(h2c);
}


/*
 * nxt_runtime_close_idle_connections() has closed an idle connection at
 * process shutdown: nxt_conn_close() ends in the ready handler of the write
 * state, which is still this one.  Release the h2 objects and free the
 * connection as nxt_http_conn_free() does after nxt_http_conn_closing().
 */

static void
nxt_h2p_conn_free(nxt_task_t *task, nxt_h2proto_t *h2c)
{
    nxt_conn_t          *c;
    nxt_listen_event_t  *lev;
    nxt_event_engine_t  *engine;

    c = h2c->conn;

    nxt_debug(task, "h2p conn free");

    nxt_h2p_release(h2c);

    c->socket.data = NULL;

    engine = task->thread->engine;

    nxt_sockaddr_cache_free(engine, c);

    lev = c->listen;

    nxt_conn_free(task, c);

    nxt_router_listen_event_release(&engine->task, lev, NULL);
}


/*
 * The c->mem_pool cleanup: the last word on the session, for a connection
 * freed on a path that did not run nxt_h2p_conn_process(), such as a release
 * write state that nxt_runtime_close_idle_connections() installs.
 */

static void
nxt_h2p_conn_cleanup(nxt_task_t *task, void *obj, void *data)
{
    nxt_h2proto_t            *h2c;
    nxt_socket_conf_joint_t  *joint;

    h2c = obj;

    if (h2c->session != NULL) {
        nghttp2_session_del(h2c->session);
        h2c->session = NULL;
    }

    joint = h2c->joint;
    h2c->joint = NULL;

    nxt_router_conf_release(task, joint);
}


static void
nxt_h2p_conn_error(nxt_task_t *task, void *obj, void *data)
{
    nxt_debug(task, "h2p conn error");

    /* Without the data the connection is already closing. */

    if (data != NULL) {
        nxt_h2p_conn_abort(task, data, -1);
    }
}


/*
 * The read timer has several meanings.  With no stream it is idle_timeout
 * from the end of the last one, as for an HTTP/1 keep-alive connection.  With
 * streams it runs to the nearest of these deadlines, see
 * nxt_h2p_conn_deadline():
 *
 * - progress: a stream that still waits for the client (its header block
 *   or its request body is not complete) has a time from the last frame
 *   that advanced it, see nxt_h2p_stream_timeout(), so neither the other
 *   streams nor PING, WINDOW_UPDATE and SETTINGS keep it alive;
 *
 * - drain: send_timeout from the shutdown notice, see nxt_h2p_conn_drain();
 *
 * - window: send_timeout for a response that waits for the client's
 *   flow-control window, see nxt_h2p_conn_window_check().
 *
 * nxt_h2p_conn_timer_value() arms the timer with what is left.  With no
 * deadline (every request is with its application, no response waits for
 * window and the connection is not draining) there is no read timer; the
 * write timer (send_timeout) covers writes that TCP holds back.
 */

static void
nxt_h2p_conn_read_timeout(nxt_task_t *task, void *obj, void *data)
{
    nxt_msec_t               next;
    nxt_uint_t               expired;
    nxt_conn_t               *c;
    nxt_timer_t              *timer;
    nxt_h2proto_t            *h2c;
    nxt_socket_conf_t        *skcf;
    nxt_event_engine_t       *engine;
    nxt_socket_conf_joint_t  *joint;

    timer = obj;

    c = nxt_read_timer_conn(timer);
    h2c = c->socket.data;

    if (h2c == NULL || h2c->closing) {
        c->block_read = 1;
        return;
    }

    engine = task->thread->engine;

    if (h2c->stream_count == 0) {
        nxt_debug(task, "h2p conn idle timeout");

        nxt_h2p_conn_expire(&c->task, h2c);
        return;
    }

    joint = c->listen->socket.data;

    if (nxt_slow_path(joint == NULL)) {
        nxt_h2p_conn_expire(&c->task, h2c);
        return;
    }

    skcf = joint->socket_conf;

    next = nxt_h2p_conn_deadline(h2c, skcf, &expired);

    if (expired & NXT_H2P_EXPIRED_DRAIN) {
        nxt_log(&c->task, NXT_LOG_INFO,
                "h2p drain timed out: %uD streams still open after %M ms",
                h2c->stream_count, skcf->send_timeout);

        nxt_h2p_conn_expire(&c->task, h2c);
        return;
    }

    if ((expired & NXT_H2P_EXPIRED_WINDOW)
        && nxt_h2p_conn_window_expire(&c->task, h2c, skcf))
    {
        return;
    }

    if (expired & NXT_H2P_EXPIRED_PROGRESS) {
        nxt_h2p_progress_expire(&c->task, h2c, skcf);
        return;
    }

    if (next != 0) {
        /* The deadline has moved since the timer was armed. */
        nxt_timer_add(engine, timer, next);
    }
}


/*
 * GOAWAY, and fail all the requests.  The connection closes when the GOAWAY
 * is written and the requests have finished.
 */

static void
nxt_h2p_conn_expire(nxt_task_t *task, nxt_h2proto_t *h2c)
{
    h2c->closing = 1;
    h2c->conn->block_read = 1;

    nxt_conn_active(task->thread->engine, h2c->conn);

    nxt_h2p_conn_goaway(h2c, -1);
    nxt_h2p_streams_fail(task, h2c);

    nxt_h2p_conn_post(h2c);
}


/*
 * Fail the requests attached to streams.  A request after EOF ends through
 * its last buffer anyway: its completion is queued already, and it is what
 * the router waits for.  But the EOF of a response without a body goes with
 * its header, when the application may still be busy with the request.
 */

static void
nxt_h2p_streams_fail(nxt_task_t *task, nxt_h2proto_t *h2c)
{
    nxt_queue_link_t  *lnk, *next;
    nxt_h2p_stream_t  *stream;

    for (lnk = nxt_queue_first(&h2c->streams);
         lnk != nxt_queue_tail(&h2c->streams);
         lnk = next)
    {
        next = nxt_queue_next(lnk);
        stream = nxt_queue_link_data(lnk, nxt_h2p_stream_t, link);

        if (stream->s.request != NULL
            && (!stream->s.eof || stream->no_provider))
        {
            nxt_http_stream_fail(task, &stream->s);
        }
    }
}


static void
nxt_h2p_conn_send_timeout(nxt_task_t *task, void *obj, void *data)
{
    nxt_conn_t     *c;
    nxt_timer_t    *timer;
    nxt_h2proto_t  *h2c;

    timer = obj;

    nxt_debug(task, "h2p conn send timeout");

    c = nxt_write_timer_conn(timer);
    c->block_write = 1;
    h2c = c->socket.data;

    if (h2c != NULL) {
        nxt_h2p_conn_abort(&c->task, h2c, -1);
    }
}


static nxt_msec_t
nxt_h2p_conn_timer_value(nxt_conn_t *c, uintptr_t data)
{
    nxt_msec_t               next;
    nxt_uint_t               expired;
    nxt_h2proto_t            *h2c;
    nxt_socket_conf_joint_t  *joint;

    joint = c->listen->socket.data;

    if (nxt_slow_path(joint == NULL)) {
        /* The listening socket has been closed. */
        return 1;
    }

    h2c = c->socket.data;

    if (h2c == NULL) {
        return nxt_value_at(nxt_msec_t, joint->socket_conf, data);
    }

    if (h2c->stream_count == 0) {
        next = 0;
        expired = 0;

        nxt_h2p_deadline(&next, &expired, 1,
                         c->socket.task->thread->engine->timers.now,
                         h2c->idle_start,
                         nxt_value_at(nxt_msec_t, joint->socket_conf, data));

    } else {
        next = nxt_h2p_conn_deadline(h2c, joint->socket_conf, &expired);
    }

    return (expired != 0) ? 1 : next;
}


/*
 * The time to the nearest deadline of a connection with streams, 0 if
 * there is none; "expired" gets the NXT_H2P_EXPIRED_* bits of the
 * deadlines that have passed.
 */

static nxt_msec_t
nxt_h2p_conn_deadline(nxt_h2proto_t *h2c, nxt_socket_conf_t *skcf,
    nxt_uint_t *expired)
{
    nxt_msec_t        now, next, timeout;
    nxt_queue_link_t  *lnk;
    nxt_h2p_stream_t  *stream;

    now = h2c->conn->socket.task->thread->engine->timers.now;
    next = 0;
    *expired = 0;

    if (h2c->draining) {
        nxt_h2p_deadline(&next, expired, NXT_H2P_EXPIRED_DRAIN, now,
                         h2c->drain_start, skcf->send_timeout);
    }

    if (h2c->window_wait) {
        nxt_h2p_deadline(&next, expired, NXT_H2P_EXPIRED_WINDOW, now,
                         h2c->conn_window_start, skcf->send_timeout);
    }

    for (lnk = nxt_queue_first(&h2c->streams);
         lnk != nxt_queue_tail(&h2c->streams);
         lnk = nxt_queue_next(lnk))
    {
        stream = nxt_queue_link_data(lnk, nxt_h2p_stream_t, link);

        timeout = nxt_h2p_stream_timeout(h2c, stream, skcf);

        if (timeout != 0) {
            nxt_h2p_deadline(&next, expired, NXT_H2P_EXPIRED_PROGRESS, now,
                             stream->progress, timeout);
        }

        if (stream->window_wait) {
            nxt_h2p_deadline(&next, expired, NXT_H2P_EXPIRED_WINDOW, now,
                             stream->window_start, skcf->send_timeout);
        }
    }

    return next;
}


static void
nxt_h2p_deadline(nxt_msec_t *next, nxt_uint_t *expired, nxt_uint_t what,
    nxt_msec_t now, nxt_msec_t start, nxt_msec_t timeout)
{
    int32_t     elapsed;
    nxt_msec_t  left;

    elapsed = nxt_msec_diff(now, start);

    if (elapsed < 0) {
        left = timeout;

    } else if ((nxt_msec_t) elapsed >= timeout) {
        *expired |= what;
        return;

    } else {
        left = timeout - elapsed;
    }

    if (*next == 0 || left < *next) {
        *next = left;
    }
}


/*
 * Arm the read timer for a deadline that has appeared outside a read, which
 * re-arms it anyway.  A timer armed for later fires, finds nothing expired
 * and re-arms itself for what is left.
 */

static void
nxt_h2p_conn_timer_update(nxt_h2proto_t *h2c)
{
    nxt_conn_t  *c;

    c = h2c->conn;

    nxt_conn_timer(c->socket.task->thread->engine, c, &nxt_h2p_read_state,
                   &c->read_timer);
}


/*
 * Fail the requests whose client has stopped sending them.  The connection
 * takes no new streams and closes when the others have finished.
 */

static void
nxt_h2p_progress_expire(nxt_task_t *task, nxt_h2proto_t *h2c,
    nxt_socket_conf_t *skcf)
{
    int32_t           elapsed;
    nxt_msec_t        now, timeout;
    nxt_queue_link_t  *lnk, *next;
    nxt_h2p_stream_t  *stream;

    now = task->thread->engine->timers.now;

    for (lnk = nxt_queue_first(&h2c->streams);
         lnk != nxt_queue_tail(&h2c->streams);
         lnk = next)
    {
        next = nxt_queue_next(lnk);
        stream = nxt_queue_link_data(lnk, nxt_h2p_stream_t, link);

        timeout = nxt_h2p_stream_timeout(h2c, stream, skcf);
        elapsed = nxt_msec_diff(now, stream->progress);

        if (timeout == 0 || elapsed < 0 || (nxt_msec_t) elapsed < timeout) {
            continue;
        }

        nxt_log(task, NXT_LOG_INFO,
                "h2p stream %D: client timed out: no stream progress for %M ms",
                stream->id, timeout);

        nxt_http_stream_fail(task, &stream->s);
    }

    nxt_h2p_conn_goaway(h2c, -1);
    nxt_h2p_conn_timer_update(h2c);
    nxt_h2p_conn_post(h2c);
}


/*
 * header_read_timeout until the stream has its header block, as an HTTP/1
 * request has that long for its header; body_read_timeout while only the
 * request body is not complete, as HTTP/1 has that long between two reads
 * of a body.  0 if the stream does not wait for the client.
 */

static nxt_msec_t
nxt_h2p_stream_timeout(nxt_h2proto_t *h2c, nxt_h2p_stream_t *stream,
    nxt_socket_conf_t *skcf)
{
    if (stream->closed || stream->s.request == NULL || stream->s.failed
        || stream->s.end_stream)
    {
        return 0;
    }

    if (stream->s.body_held != 0) {
        /* The client may wait for a window that the request holds back. */
        return 0;
    }

    if (nghttp2_session_get_stream_remote_close(h2c->session, stream->id)
        != 0)
    {
        return 0;
    }

    return stream->s.fields_done ? skcf->body_read_timeout
                                 : skcf->header_read_timeout;
}


static void
nxt_h2p_stream_progress(nxt_h2p_stream_t *stream)
{
    nxt_task_t  *task;

    task = stream->h2c->conn->socket.task;
    stream->progress = task->thread->engine->timers.now;
}


static nxt_msec_t
nxt_h2p_conn_send_timer_value(nxt_conn_t *c, uintptr_t data)
{
    nxt_socket_conf_joint_t  *joint;

    joint = c->listen->socket.data;

    if (nxt_slow_path(joint == NULL)) {
        return 1;
    }

    return nxt_value_at(nxt_msec_t, joint->socket_conf, data);
}


/*
 * The session or the socket is unusable: fail every request.  A GOAWAY with
 * the error code goes first, unless goaway is -1.  The frame is built here,
 * because nghttp2 must not be used any more after a fatal error.
 */

static void
nxt_h2p_conn_abort(nxt_task_t *task, nxt_h2proto_t *h2c, int64_t goaway)
{
    nxt_buf_t           *b;
    nxt_conn_t          *c;
    nxt_event_engine_t  *engine;

    c = h2c->conn;
    engine = task->thread->engine;

    /* Whatever waits to be written is not going anywhere. */
    if (c->write != NULL) {
        nxt_sendbuf_drain(task, &engine->fast_work_queue, c->write);
        c->write = NULL;
        h2c->write_size = 0;
    }

    if (!h2c->failed) {
        h2c->failed = 1;
        h2c->closing = 1;
        c->block_read = 1;

        nxt_conn_active(engine, c);

        if (goaway >= 0) {
            b = nxt_h2p_goaway_frame(task, h2c, (uint32_t) goaway);

            if (nxt_fast_path(b != NULL)) {
                c->write = b;
                nxt_conn_write(engine, c);
            }
        }

        nxt_h2p_streams_fail(task, h2c);
    }

    nxt_h2p_conn_post(h2c);
}


static nxt_buf_t *
nxt_h2p_goaway_frame(nxt_task_t *task, nxt_h2proto_t *h2c, uint32_t error_code)
{
    u_char     *p;
    int32_t    last_id;
    nxt_buf_t  *b;

    b = nxt_event_engine_buf_mem_alloc(task->thread->engine,
                                       NXT_H2P_WRITE_BUFFER_SIZE);
    if (nxt_slow_path(b == NULL)) {
        return NULL;
    }

    last_id = nghttp2_session_get_last_proc_stream_id(h2c->session);

    p = b->mem.free;

    /* RFC 9113, 6.8: a 9-byte frame header and an 8-byte payload. */
    *p++ = 0;
    *p++ = 0;
    *p++ = 8;
    *p++ = NGHTTP2_GOAWAY;
    *p++ = 0;
    p = nxt_cpymem(p, "\0\0\0\0", 4);

    *p++ = (u_char) ((last_id >> 24) & 0x7f);
    *p++ = (u_char) (last_id >> 16);
    *p++ = (u_char) (last_id >> 8);
    *p++ = (u_char) last_id;

    *p++ = (u_char) (error_code >> 24);
    *p++ = (u_char) (error_code >> 16);
    *p++ = (u_char) (error_code >> 8);
    *p++ = (u_char) error_code;

    b->mem.free = p;

    return b;
}


/*
 * A GOAWAY with the last stream this connection serves; -1 means the last
 * stream nghttp2 has processed.  Streams above it are ignored by nghttp2
 * and reopened by the client on another connection.
 */

static void
nxt_h2p_conn_goaway(nxt_h2proto_t *h2c, int32_t last_id)
{
    if (h2c->goaway_sent) {
        return;
    }

    h2c->goaway_sent = 1;

    if (last_id < 0) {
        last_id = nghttp2_session_get_last_proc_stream_id(h2c->session);
    }

    (void) nghttp2_submit_goaway(h2c->session, NGHTTP2_FLAG_NONE, last_id,
                                 NGHTTP2_NO_ERROR, NULL, 0);
}


/*
 * The connection has to leave: its listener is closed or draining, the
 * configuration has changed (a new joint on the listener), or the router
 * is shutting down.  New connections get the new configuration.
 */

static nxt_bool_t
nxt_h2p_conn_leaving(nxt_h2proto_t *h2c)
{
    nxt_conn_t               *c;
    nxt_socket_conf_joint_t  *joint;

    c = h2c->conn;
    joint = c->listen->socket.data;

    return joint == NULL
           || joint != h2c->joint
           || c->listen->draining
           || c->socket.task->thread->engine->shutdown;
}


/*
 * Graceful drain (RFC 9113, 6.8).  With no stream the connection sends GOAWAY
 * and closes.  With streams in flight it first submits a shutdown notice, a
 * GOAWAY with the last stream ID 2^31-1, so the client stops opening streams
 * while those already on the way are still served.  The final GOAWAY follows
 * the last stream, or comes when send_timeout from the notice has passed:
 * then the requests left are failed.
 */

static void
nxt_h2p_conn_drain(nxt_h2proto_t *h2c)
{
    nxt_conn_t  *c;

    if (h2c->closing || (!h2c->goaway_sent && !nxt_h2p_conn_leaving(h2c))) {
        return;
    }

    if (h2c->stream_count == 0) {
        c = h2c->conn;

        nxt_h2p_conn_expire(&c->task, h2c);
        return;
    }

    if (!h2c->draining && nxt_h2p_conn_leaving(h2c)) {
        nxt_debug(&h2c->conn->task, "h2p drain: %uD streams",
                  h2c->stream_count);

        h2c->draining = 1;
        h2c->drain_start = h2c->conn->task.thread->engine->timers.now;

        if (!h2c->goaway_sent) {
            (void) nghttp2_submit_shutdown_notice(h2c->session);
        }

        nxt_h2p_conn_timer_update(h2c);
    }
}


/*
 * A listener has been updated or closed on this engine, or the engine is
 * shutting down: start the drain of the h2 connections that have to leave.
 */

static void
nxt_h2p_conns_drain(nxt_task_t *task, nxt_event_engine_t *engine)
{
    nxt_debug(task, "h2p conns drain");

    nxt_h2p_conns_walk(&engine->active_connections);
    nxt_h2p_conns_walk(&engine->idle_connections);
}


static void
nxt_h2p_conns_walk(nxt_queue_t *queue)
{
    nxt_conn_t        *c;
    nxt_queue_link_t  *lnk;

    for (lnk = nxt_queue_first(queue);
         lnk != nxt_queue_tail(queue);
         lnk = nxt_queue_next(lnk))
    {
        c = nxt_queue_link_data(lnk, nxt_conn_t, link);

        if (c->read_state == &nxt_h2p_read_state && c->socket.data != NULL) {
            nxt_h2p_conn_post(c->socket.data);
        }
    }
}


/* Free the streams left and the session.  No request is attached. */

static void
nxt_h2p_release(nxt_h2proto_t *h2c)
{
    nxt_queue_link_t  *lnk, *next;
    nxt_h2p_stream_t  *stream;

    for (lnk = nxt_queue_first(&h2c->streams);
         lnk != nxt_queue_tail(&h2c->streams);
         lnk = next)
    {
        next = nxt_queue_next(lnk);
        stream = nxt_queue_link_data(lnk, nxt_h2p_stream_t, link);

        nxt_h2p_stream_free(h2c, stream);
    }

    if (h2c->session != NULL) {
        nghttp2_session_del(h2c->session);
        h2c->session = NULL;
    }
}


static void
nxt_h2p_stream_free(nxt_h2proto_t *h2c, nxt_h2p_stream_t *stream)
{
    nxt_event_engine_t  *engine;

    if (nxt_slow_path(stream->s.out != NULL)) {
        /*
         * Response buffers must be completed, or the request pool they hold
         * leaks.  Their completion runs from the work queue, perhaps after
         * the connection is freed, so it gets the engine task.
         */
        engine = h2c->conn->socket.task->thread->engine;

        nxt_http_stream_out_drain(&engine->task, &stream->s);
    }

    nxt_queue_remove(&stream->link);

    nxt_mp_free(h2c->conn->mem_pool, stream);
}


/* nghttp2 callbacks. */

static int
nxt_h2p_on_begin_headers(nghttp2_session *session, const nghttp2_frame *frame,
    void *user_data)
{
    nxt_int_t                ret;
    nxt_conn_t               *c;
    nxt_task_t               *task;
    nxt_h2proto_t            *h2c;
    nxt_h2p_stream_t         *stream;
    nxt_socket_conf_joint_t  *joint;

    if (frame->hd.type != NGHTTP2_HEADERS
        || frame->headers.cat != NGHTTP2_HCAT_REQUEST)
    {
        return 0;
    }

    h2c = user_data;
    c = h2c->conn;
    task = &c->task;

    nxt_debug(task, "h2p begin headers: stream %D", frame->hd.stream_id);

    joint = c->listen->socket.data;

    if (nxt_slow_path(joint == NULL || h2c->goaway_sent)) {
        /*
         * The GOAWAY is submitted but not written yet, or there is no
         * configuration to serve the stream with.  nghttp2 ignores new
         * streams only once its GOAWAY is out.
         */
        return nxt_h2p_stream_refuse(h2c, frame->hd.stream_id);
    }

    stream = nxt_mp_zalloc(c->mem_pool, sizeof(nxt_h2p_stream_t));
    if (nxt_slow_path(stream == NULL)) {
        return NGHTTP2_ERR_CALLBACK_FAILURE;
    }

    ret = nxt_http_stream_open(c, &stream->s, &nxt_h2p_stream_ops,
                               NXT_HTTP_PROTO_H2, &nxt_h2p_version);
    if (nxt_slow_path(ret != NXT_OK)) {
        nxt_mp_free(c->mem_pool, stream);
        return NGHTTP2_ERR_CALLBACK_FAILURE;
    }

    stream->h2c = h2c;
    stream->id = frame->hd.stream_id;

    nxt_queue_insert_tail(&h2c->streams, &stream->link);

    if (h2c->stream_count == 0) {
        nxt_conn_active(task->thread->engine, c);
        nxt_timer_disable(task->thread->engine, &c->read_timer);
    }

    nxt_h2p_stream_progress(stream);

    h2c->stream_count++;
    h2c->requests_total++;

    nghttp2_session_set_stream_user_data(session, stream->id, stream);

    if (h2c->requests_total >= NXT_H2P_MAX_REQUESTS) {
        /* This stream is served; the client opens the next one elsewhere. */
        nxt_h2p_conn_goaway(h2c, stream->id);
    }

    return 0;
}


/*
 * A stream the connection will not serve: RST_STREAM(REFUSED_STREAM) tells
 * the client it was not processed and may be retried (RFC 9113, 8.7).  The
 * stream gets no user data, so the rest of its frames are ignored.
 */

static int
nxt_h2p_stream_refuse(nxt_h2proto_t *h2c, int32_t stream_id)
{
    int      rc;
    int32_t  last_id;

    nxt_debug(&h2c->conn->task, "h2p stream %D refused", stream_id);

    if (!h2c->goaway_sent) {
        /* nghttp2 counts this stream as processed already. */
        last_id = (stream_id > 2) ? stream_id - 2 : 0;
        nxt_h2p_conn_goaway(h2c, last_id);
    }

    rc = nghttp2_submit_rst_stream(h2c->session, NGHTTP2_FLAG_NONE, stream_id,
                                   NGHTTP2_REFUSED_STREAM);

    return (rc == 0) ? 0 : NGHTTP2_ERR_CALLBACK_FAILURE;
}


static int
nxt_h2p_on_header(nghttp2_session *session, const nghttp2_frame *frame,
    const uint8_t *name, size_t namelen, const uint8_t *value,
    size_t valuelen, uint8_t flags, void *user_data)
{
    nxt_int_t         ret;
    nxt_h2p_stream_t  *stream;

    if (frame->hd.type != NGHTTP2_HEADERS
        || frame->headers.cat != NGHTTP2_HCAT_REQUEST)
    {
        return 0;
    }

    stream = nghttp2_session_get_stream_user_data(session,
                                                  frame->hd.stream_id);
    if (stream == NULL || stream->s.request == NULL) {
        return 0;
    }

    ret = nxt_http_stream_field_add(&stream->s, name, namelen, value,
                                    valuelen);

    if (nxt_fast_path(ret == NXT_OK)) {
        return 0;
    }

    return (ret == NXT_DECLINED) ? NGHTTP2_ERR_TEMPORAL_CALLBACK_FAILURE
                                 : NGHTTP2_ERR_CALLBACK_FAILURE;
}


static int
nxt_h2p_on_frame_recv(nghttp2_session *session, const nghttp2_frame *frame,
    void *user_data)
{
    nxt_h2p_stream_t  *stream;

    switch (frame->hd.type) {

    case NGHTTP2_HEADERS:
        stream = nghttp2_session_get_stream_user_data(session,
                                                      frame->hd.stream_id);
        if (stream == NULL || stream->s.request == NULL) {
            return 0;
        }

        nxt_h2p_stream_progress(stream);

        if (frame->headers.cat == NGHTTP2_HCAT_REQUEST) {
            /* Known before the body decision: no DATA follows. */
            if (frame->hd.flags & NGHTTP2_FLAG_END_STREAM) {
                stream->s.end_stream = 1;
            }

            nxt_http_stream_fields_done(&stream->s);
            break;
        }

        /* Trailers (NGHTTP2_HCAT_HEADERS) are dropped; nothing reads them. */

        if (frame->hd.flags & NGHTTP2_FLAG_END_STREAM) {
            nxt_http_stream_body_done(&stream->s);
        }

        break;

    case NGHTTP2_DATA:
        /*
         * Only payload is progress, and nxt_h2p_on_data_chunk_recv()
         * records it as it arrives.  An empty or padding-only DATA frame
         * does not move the body on, so it must not refresh the timer:
         * else a client could hold an incomplete body forever with one
         * such frame before each body_read_timeout.
         */

        if (frame->hd.flags & NGHTTP2_FLAG_END_STREAM) {
            stream = nghttp2_session_get_stream_user_data(session,
                                                          frame->hd.stream_id);
            if (stream != NULL && stream->s.request != NULL) {
                nxt_http_stream_body_done(&stream->s);
            }
        }

        break;

    default:
        break;
    }

    return 0;
}


static int
nxt_h2p_on_data_chunk_recv(nghttp2_session *session, uint8_t flags,
    int32_t stream_id, const uint8_t *data, size_t len, void *user_data)
{
    nxt_h2p_stream_t  *stream;

    stream = nghttp2_session_get_stream_user_data(session, stream_id);

    if (stream == NULL || stream->s.request == NULL) {
        /* Nobody needs the data, but they are in the connection window. */
        (void) nghttp2_session_consume(session, stream_id, len);
        return 0;
    }

    /* nghttp2 calls this only for payload bytes, never for padding. */
    nxt_h2p_stream_progress(stream);

    nxt_http_stream_body_add(&stream->s, data, len);

    return 0;
}


/*
 * The core does not hold back these body bytes, so the client can send as
 * many again.  nghttp2 sends WINDOW_UPDATE when a half of the window is
 * taken.  For a closed stream it opens only the connection window.
 */

static void
nxt_h2p_body_taken(nxt_task_t *task, nxt_http_stream_t *s, size_t size)
{
    nxt_h2proto_t     *h2c;
    nxt_h2p_stream_t  *stream;

    stream = nxt_container_of(s, nxt_h2p_stream_t, s);
    h2c = stream->h2c;

    if (!h2c->failed) {
        (void) nghttp2_session_consume(h2c->session, stream->id, size);

        /* The client may have waited for the window. */
        nxt_h2p_stream_progress(stream);

        nxt_h2p_conn_post(h2c);
    }
}


static int
nxt_h2p_on_stream_close(nghttp2_session *session, int32_t stream_id,
    uint32_t error_code, void *user_data)
{
    nxt_h2proto_t     *h2c;
    nxt_h2p_stream_t  *stream;

    stream = nghttp2_session_get_stream_user_data(session, stream_id);

    if (stream == NULL) {
        return 0;
    }

    h2c = user_data;

    nxt_debug(&h2c->conn->task, "h2p stream %D close: %ui", stream_id,
              (nxt_uint_t) error_code);

    stream->closed = 1;

    if (stream->s.request == NULL) {
        nxt_h2p_stream_free(h2c, stream);
        return 0;
    }

    /*
     * The request is still attached.  After EOF the last buffer's
     * completion is already queued and ends the request normally; before
     * it the stream went away under the request (client RST_STREAM,
     * GOAWAY, a protocol error), which is a request error.  The request
     * close hook frees the stream in both cases.
     */
    if (!stream->s.eof) {
        nxt_http_stream_fail(&h2c->conn->task, &stream->s);
    }

    return 0;
}


/*
 * RFC 9113, 8.1: a server that has sent a complete response before the
 * client has sent the whole request may ask it to stop with RST_STREAM
 * (NO_ERROR); the rest of the body would be read only to be dropped, and
 * the stream would keep the progress timer running.  nghttp2 leaves this
 * to the application.
 */

static int
nxt_h2p_on_frame_send(nghttp2_session *session, const nghttp2_frame *frame,
    void *user_data)
{
    nxt_h2proto_t  *h2c;

    if (frame->hd.type == NGHTTP2_RST_STREAM
        && frame->rst_stream.error_code != NGHTTP2_NO_ERROR)
    {
        /*
         * nghttp2 counts only the resets that the client sends, but a client
         * can also provoke them with frames that are wrong for a stream.
         */
        h2c = user_data;

        if (++h2c->resets > NXT_H2P_RST_BURST) {
            nxt_h2p_conn_goaway(h2c, -1);
        }

        return 0;
    }

    if ((frame->hd.type == NGHTTP2_HEADERS || frame->hd.type == NGHTTP2_DATA)
        && (frame->hd.flags & NGHTTP2_FLAG_END_STREAM)
        && nghttp2_session_get_stream_remote_close(session,
                                                   frame->hd.stream_id) == 0)
    {
        (void) nghttp2_submit_rst_stream(session, NGHTTP2_FLAG_NONE,
                                         frame->hd.stream_id,
                                         NGHTTP2_NO_ERROR);
    }

    return 0;
}


/* Request hooks. */

static nxt_conn_t *
nxt_h2p_request_conn(nxt_http_proto_t proto)
{
    return nxt_h2p_request_stream(proto)->h2c->conn;
}


static void
nxt_h2p_request_local_addr(nxt_task_t *task, nxt_http_request_t *r)
{
    r->local = nxt_conn_local_addr(task, nxt_h2p_request_conn(r->proto));
}


static void
nxt_h2p_request_header_send(nxt_task_t *task, nxt_http_request_t *r,
    nxt_work_handler_t body_handler, void *data)
{
    int                      rc;
    nxt_buf_t                *last;
    nghttp2_nv               *nva;
    nxt_uint_t               i, count;
    nxt_h2proto_t            *h2c;
    nxt_h2p_stream_t         *stream;
    nxt_event_engine_t       *engine;
    nghttp2_data_provider    prd;
    nxt_http_stream_field_t  *fields;

    nxt_debug(task, "h2p request header send");

    NXT_OTEL_TRACE();

    stream = nxt_h2p_request_stream(r->proto);
    h2c = stream->h2c;

    r->header_sent = 1;

    if (stream->closed || stream->s.failed || h2c->failed) {
        /* The request finishes without a client. */
        stream->no_provider = 1;
        goto body;
    }

    fields = nxt_http_stream_resp_fields(r, &count);
    if (nxt_slow_path(fields == NULL)) {
        goto fail;
    }

    nva = nxt_mp_get(r->mem_pool, count * sizeof(nghttp2_nv));
    if (nxt_slow_path(nva == NULL)) {
        goto fail;
    }

    for (i = 0; i < count; i++) {
        nva[i].name = fields[i].name;
        nva[i].namelen = fields[i].name_length;
        nva[i].value = fields[i].value;
        nva[i].valuelen = fields[i].value_length;
        nva[i].flags = NGHTTP2_NV_FLAG_NONE;
    }

    if (r->no_body || body_handler == NULL) {
        /* END_STREAM goes with the HEADERS; no DATA follows. */
        stream->no_provider = 1;
        stream->s.eof = 1;

        rc = nghttp2_submit_response(h2c->session, stream->id, nva, count,
                                     NULL);
    } else {
        prd.source.ptr = stream;
        prd.read_callback = nxt_h2p_data_read;

        rc = nghttp2_submit_response(h2c->session, stream->id, nva, count,
                                     &prd);
    }

    if (nxt_slow_path(rc != 0)) {
        nxt_log(task, NXT_LOG_INFO, "h2p stream %D: submit response: %s",
                stream->id, nghttp2_strerror(rc));
        goto fail;
    }

    nxt_h2p_conn_post(h2c);

body:

    engine = task->thread->engine;

    if (body_handler != NULL) {
        nxt_work_queue_add(&engine->fast_work_queue, body_handler, task, r,
                           data);

    } else {
        last = nxt_http_buf_last(r);

        nxt_work_queue_add(&engine->fast_work_queue, last->completion_handler,
                           &h2c->conn->task, last, last->parent);
    }

    return;

fail:

    nxt_http_request_error_handler(task, r, r->proto.any);
}


static void
nxt_h2p_request_send(nxt_task_t *task, nxt_http_request_t *r, nxt_buf_t *out)
{
    nxt_h2proto_t     *h2c;
    nxt_h2p_stream_t  *stream;

    nxt_debug(task, "h2p request send");

    stream = nxt_h2p_request_stream(r->proto);
    h2c = stream->h2c;

    nxt_http_stream_out_add(&stream->s, out);

    if (stream->no_provider || stream->closed || stream->s.failed
        || h2c->failed)
    {
        /*
         * No DATA can be sent; the buffers are only completed.  A failed
         * request can still get body buffers: nxt_h2p_request_header_send()
         * queued the body handler before the request failed, and the
         * buffers hold the request pool until they are completed.
         */
        nxt_http_stream_out_drain(&h2c->conn->task, &stream->s);
        return;
    }

    if (stream->deferred) {
        stream->deferred = 0;
        (void) nghttp2_session_resume_data(h2c->session, stream->id);
    }

    nxt_h2p_conn_post(h2c);
}


/*
 * One DATA frame with its header takes one TLS record.  A frame of 16384 bytes
 * would need a second record and a second write() for its last nine bytes.
 * nghttp2 applies the windows and the client's frame size to this value.
 */

static ssize_t
nxt_h2p_data_length(nghttp2_session *session, uint8_t frame_type,
    int32_t stream_id, int32_t session_window, int32_t stream_window,
    uint32_t max_frame_size, void *user_data)
{
    return NXT_H2P_DATA_SIZE;
}


/*
 * The nghttp2 data provider.  "length" is what the frame size and both
 * windows allow.  nghttp2 does not call it while a window is 0.
 */

static ssize_t
nxt_h2p_data_read(nghttp2_session *session, int32_t stream_id, uint8_t *buf,
    size_t length, uint32_t *data_flags, nghttp2_data_source *source,
    void *user_data)
{
    size_t            size;
    nxt_h2p_stream_t  *stream;

    stream = source->ptr;

    size = nxt_http_stream_read(&stream->h2c->conn->task, &stream->s, buf,
                                length);

    /* The windows are open: their waits start anew. */
    stream->window_wait = 0;
    stream->h2c->window_wait = 0;

    if (stream->s.eof) {
        *data_flags |= NGHTTP2_DATA_FLAG_EOF;

    } else if (size == 0) {
        stream->deferred = 1;
        return NGHTTP2_ERR_DEFERRED;
    }

    return size;
}


static void
nxt_h2p_request_discard(nxt_task_t *task, nxt_http_request_t *r,
    nxt_buf_t *last)
{
    nxt_h2proto_t     *h2c;
    nxt_h2p_stream_t  *stream;

    nxt_debug(task, "h2p request discard");

    stream = nxt_h2p_request_stream(r->proto);
    h2c = stream->h2c;

    stream->s.failed = 1;

    nxt_http_stream_out_drain(&h2c->conn->task, &stream->s);

    if (!stream->closed && !h2c->failed) {
        (void) nghttp2_submit_rst_stream(h2c->session, NGHTTP2_FLAG_NONE,
                                         stream->id, NGHTTP2_INTERNAL_ERROR);

        nxt_h2p_conn_post(h2c);
    }

    nxt_sendbuf_drain(&h2c->conn->task,
                      &task->thread->engine->fast_work_queue, last);
}


static void
nxt_h2p_request_close(nxt_task_t *task, nxt_http_proto_t proto,
    nxt_socket_conf_joint_t *joint)
{
    nxt_h2proto_t     *h2c;
    nxt_h2p_stream_t  *stream;

    nxt_debug(task, "h2p request close");

    stream = nxt_h2p_request_stream(proto);
    h2c = stream->h2c;

    stream->s.request = NULL;

    nxt_router_conf_release(task, joint);

    /* The request task is released with its pool; see nxt_h1p_request_close. */
    task = &h2c->conn->task;

    /* No one reads the rest of the body: the connection goes on. */
    nxt_http_stream_body_release(task, &stream->s);

    if (stream->closed) {
        nxt_h2p_stream_free(h2c, stream);
    }

    h2c->stream_count--;

    nxt_h2p_conn_post(h2c);
}
