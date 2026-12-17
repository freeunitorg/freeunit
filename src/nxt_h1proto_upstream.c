
/*
 * Copyright (C) Igor Sysoev
 * Copyright (C) NGINX, Inc.
 */

#include <nxt_router.h>
#include <nxt_http.h>
#include <nxt_upstream.h>
#include <nxt_h1proto.h>
#include <nxt_checked.h>


static void nxt_h1p_peer_connected(nxt_task_t *task, void *obj, void *data);
static void nxt_h1p_peer_refused(nxt_task_t *task, void *obj, void *data);
static nxt_int_t nxt_h1p_peer_request_target(nxt_http_request_t *r,
    nxt_str_t *target);
static void nxt_h1p_peer_header_sent(nxt_task_t *task, void *obj, void *data);
static ssize_t nxt_h1p_peer_io_read_handler(nxt_task_t *task, nxt_conn_t *c);
static void nxt_h1p_peer_header_read_done(nxt_task_t *task, void *obj,
    void *data);
static nxt_int_t nxt_h1p_peer_header_parse(nxt_http_peer_t *peer,
    nxt_buf_mem_t *bm);
static void nxt_h1p_peer_read_done(nxt_task_t *task, void *obj, void *data);
static void nxt_h1p_peer_body_process(nxt_task_t *task, nxt_http_peer_t *peer, nxt_buf_t *out);
static void nxt_h1p_peer_closed(nxt_task_t *task, void *obj, void *data);
static void nxt_h1p_peer_error(nxt_task_t *task, void *obj, void *data);
static void nxt_h1p_peer_send_timeout(nxt_task_t *task, void *obj, void *data);
static void nxt_h1p_peer_read_timeout(nxt_task_t *task, void *obj, void *data);
static nxt_msec_t nxt_h1p_peer_timer_value(nxt_conn_t *c, uintptr_t data);
static void nxt_h1p_peer_free(nxt_task_t *task, void *obj, void *data);
static nxt_int_t nxt_h1p_peer_transfer_encoding(void *ctx,
    nxt_http_field_t *field, uintptr_t data);

static const nxt_conn_state_t  nxt_h1p_peer_connect_state;
static const nxt_conn_state_t  nxt_h1p_peer_header_send_state;
static const nxt_conn_state_t  nxt_h1p_peer_header_body_send_state;
static const nxt_conn_state_t  nxt_h1p_peer_header_read_state;
static const nxt_conn_state_t  nxt_h1p_peer_header_read_timer_state;
static const nxt_conn_state_t  nxt_h1p_peer_read_state;
static const nxt_conn_state_t  nxt_h1p_peer_close_state;


static nxt_lvlhsh_t                    nxt_h1p_peer_fields_hash;

static nxt_http_field_proc_t           nxt_h1p_peer_fields[] = {
    { nxt_string("Connection"),        &nxt_http_proxy_skip, 0 },
    { nxt_string("Transfer-Encoding"), &nxt_h1p_peer_transfer_encoding, 0 },
    { nxt_string("Server"),            &nxt_http_proxy_skip, 0 },
    { nxt_string("Date"),              &nxt_http_proxy_date, 0 },
    { nxt_string("Content-Length"),    &nxt_http_proxy_content_length, 0 },
};


nxt_int_t
nxt_h1p_peer_init(nxt_task_t *task)
{
    return nxt_http_fields_hash(&nxt_h1p_peer_fields_hash,
                                nxt_h1p_peer_fields,
                                nxt_nitems(nxt_h1p_peer_fields));
}


void
nxt_h1p_peer_connect(nxt_task_t *task, nxt_http_peer_t *peer)
{
    nxt_mp_t            *mp;
    nxt_int_t           ret;
    nxt_conn_t          *c, *client;
    nxt_h1proto_t       *h1p;
    nxt_fd_event_t      *socket;
    nxt_work_queue_t    *wq;
    nxt_http_request_t  *r;

    nxt_debug(task, "h1p peer connect");

    peer->status = NXT_HTTP_UNSET;
    r = peer->request;

    mp = nxt_mp_create(1024, 128, 256, 32);

    if (nxt_slow_path(mp == NULL)) {
        goto fail;
    }

    h1p = nxt_mp_zalloc(mp, sizeof(nxt_h1proto_t));
    if (nxt_slow_path(h1p == NULL)) {
        goto fail;
    }

    ret = nxt_http_parse_request_init(&h1p->parser, r->mem_pool);
    if (nxt_slow_path(ret != NXT_OK)) {
        goto fail;
    }

    c = nxt_conn_create(mp, task);
    if (nxt_slow_path(c == NULL)) {
        goto fail;
    }

    c->mem_pool = mp;
    h1p->conn = c;

    peer->proto.h1 = h1p;
    h1p->request = r;

    c->socket.data = peer;
    c->remote = peer->server->sockaddr;

    c->socket.write_ready = 1;
    c->write_state = &nxt_h1p_peer_connect_state;

    /*
     * TODO: queues should be implemented via client proto interface.
     */
    client = r->proto.h1->conn;

    socket = &client->socket;
    wq = socket->read_work_queue;
    c->read_work_queue = wq;
    c->socket.read_work_queue = wq;
    c->read_timer.work_queue = wq;

    wq = socket->write_work_queue;
    c->write_work_queue = wq;
    c->socket.write_work_queue = wq;
    c->write_timer.work_queue = wq;
    /* TODO END */

    nxt_conn_connect(task->thread->engine, c);

    return;

fail:

    peer->status = NXT_HTTP_INTERNAL_SERVER_ERROR;

    r->state->error_handler(task, r, peer);
}


static const nxt_conn_state_t  nxt_h1p_peer_connect_state
    nxt_aligned(64) =
{
    .ready_handler = nxt_h1p_peer_connected,
    .close_handler = nxt_h1p_peer_refused,
    .error_handler = nxt_h1p_peer_error,

    .timer_handler = nxt_h1p_peer_send_timeout,
    .timer_value = nxt_h1p_peer_timer_value,
    .timer_data = offsetof(nxt_socket_conf_t, proxy_timeout),
};


static void
nxt_h1p_peer_connected(nxt_task_t *task, void *obj, void *data)
{
    nxt_http_peer_t     *peer;
    nxt_http_request_t  *r;

    peer = data;

    nxt_debug(task, "h1p peer connected");

    r = peer->request;
    r->state->ready_handler(task, r, peer);
}


static void
nxt_h1p_peer_refused(nxt_task_t *task, void *obj, void *data)
{
    nxt_http_peer_t     *peer;
    nxt_http_request_t  *r;

    peer = data;

    nxt_debug(task, "h1p peer refused");

    //peer->status = NXT_HTTP_SERVICE_UNAVAILABLE;
    peer->status = NXT_HTTP_BAD_GATEWAY;

    r = peer->request;
    r->state->error_handler(task, r, peer);
}


void
nxt_h1p_peer_header_send(nxt_task_t *task, nxt_http_peer_t *peer)
{
    u_char              *p;
    size_t              size;
    nxt_int_t           ret;
    nxt_str_t           target;
    nxt_buf_t           *header, *body;
    nxt_conn_t          *c;
    nxt_http_field_t    *field;
    nxt_http_request_t  *r;
    nxt_off_t           content_length;

    nxt_debug(task, "h1p peer header send");

    r = peer->request;

    ret = nxt_h1p_peer_request_target(r, &target);
    if (nxt_slow_path(ret != NXT_OK)) {
        goto fail;
    }

    size = r->method->length + sizeof(" ") + target.length
           + sizeof(" HTTP/1.1\r\n")
           + sizeof("Connection: close\r\n")
           + sizeof("\r\n");

    /*
     * Emit Content-Length after chunked_transform; NULL body → value 0.
     * The transform adds a Content-Length field (r->content_length) that
     * goes out with the other fields; a second one would make the
     * upstream answer 400.
     */
    content_length = -1;
    if (r->chunked && r->content_length == NULL) {
        if (r->body == NULL) {
            content_length = 0;
        } else {
            nxt_buf_t  *b;

            content_length = 0;

            for (b = r->body; b != NULL; b = b->next) {
                if (nxt_buf_is_file(b)) {
                    content_length += b->file_end - b->file_pos;
                } else {
                    content_length += nxt_buf_mem_used_size(&b->mem);
                }
            }
        }
        /* Account for Content-Length header size (max off_t length + "Content-Length: \r\n"). */
        size += nxt_length("Content-Length: ") + NXT_OFF_T_LEN + nxt_length("\r\n");
    }

    nxt_http_fields_each(field, r->inline_fields, r->num_inline_fields,
                         r->fields)
    {

        if (!field->hopbyhop && !field->skip) {
            size += field->name_length + field->value_length;
            size += nxt_length(": \r\n");
        }

    } nxt_http_fields_loop;

    header = nxt_http_buf_mem(task, r, size);
    if (nxt_slow_path(header == NULL)) {
        goto fail;
    }

    p = header->mem.free;

    p = nxt_cpymem(p, r->method->start, r->method->length);
    *p++ = ' ';
    p = nxt_cpymem(p, target.start, target.length);
    p = nxt_cpymem(p, " HTTP/1.1\r\n", 11);
    p = nxt_cpymem(p, "Connection: close\r\n", 19);

    nxt_http_fields_each(field, r->inline_fields, r->num_inline_fields,
                         r->fields)
    {

        if (!field->hopbyhop && !field->skip) {
            p = nxt_cpymem(p, field->name, field->name_length);
            *p++ = ':'; *p++ = ' ';
            p = nxt_cpymem(p, field->value, field->value_length);
            *p++ = '\r'; *p++ = '\n';
        }

    } nxt_http_fields_loop;

    if (content_length >= 0) {
        p = nxt_cpymem(p, "Content-Length: ", nxt_length("Content-Length: "));
        p = nxt_sprintf(p, header->mem.end, "%O", content_length);
        *p++ = '\r'; *p++ = '\n';
    }

    *p++ = '\r'; *p++ = '\n';
    header->mem.free = p;
    size = p - header->mem.pos;

    c = peer->proto.h1->conn;
    c->write = header;
    c->write_state = &nxt_h1p_peer_header_send_state;

    if (r->body != NULL) {
        if (nxt_buf_is_file(r->body)) {
            body = nxt_buf_file_alloc(r->mem_pool, 0, 0);

        } else {
            body = nxt_buf_mem_alloc(r->mem_pool, 0, 0);
        }

        if (nxt_slow_path(body == NULL)) {
            goto fail;
        }

        header->next = body;

        if (nxt_buf_is_file(r->body)) {
            body->file = r->body->file;
            body->file_end = r->body->file_end;

        } else {
            body->mem = r->body->mem;
        }

        size += nxt_buf_used_size(body);
    }

    if (size > 16384) {
        /* Use proxy_send_timeout instead of proxy_timeout. */
        c->write_state = &nxt_h1p_peer_header_body_send_state;
    }

    nxt_conn_write(task->thread->engine, c);

    return;

fail:

    r->state->error_handler(task, r, peer);
}


static nxt_int_t
nxt_h1p_peer_request_target(nxt_http_request_t *r, nxt_str_t *target)
{
    u_char  *p;
    size_t  size, encode;

    if (!r->uri_changed) {
        *target = r->target;
        return NXT_OK;
    }

    /*
     * The URI was rewritten, so r->path is the rewrite result, not the request
     * line as received.  The parse of the rewrite result decodes "%XX" and
     * copies every other byte, so r->path can hold a raw CR, LF or space: from
     * the value of a variable such as "$uri", or from the text of the
     * template.  Encode by the path's actual content so such a byte cannot
     * break the upstream request line (request smuggling / header injection).
     *
     * r->path is a decoded path only.  A "?" or "#" in it is data, so it is
     * encoded too.  The query follows from r->args.
     */
    encode = nxt_encode_uri(NULL, r->path->start, r->path->length);

    if (encode == 0 && r->args->length == 0) {
        *target = *r->path;
        return NXT_OK;
    }

    if (nxt_slow_path(nxt_size_mul(encode, 2, &size) != 0
                      || nxt_size_add(size, r->path->length, &size) != 0
                      || nxt_size_add(size, 1, &size) != 0
                      || nxt_size_add(size, r->args->length, &size) != 0))
    {
        return NXT_ERROR;
    }

    target->start = nxt_mp_nget(r->mem_pool, size);
    if (target->start == NULL) {
        return NXT_ERROR;
    }

    if (encode > 0) {
        p = (u_char *) nxt_encode_uri(target->start, r->path->start,
                                      r->path->length);

    } else {
        p = nxt_cpymem(target->start, r->path->start, r->path->length);
    }

    if (r->args->length > 0) {
        *p++ = '?';
        p = nxt_cpymem(p, r->args->start, r->args->length);
    }

    target->length = p - target->start;

    return NXT_OK;
}


static const nxt_conn_state_t  nxt_h1p_peer_header_send_state
    nxt_aligned(64) =
{
    .ready_handler = nxt_h1p_peer_header_sent,
    .error_handler = nxt_h1p_peer_error,

    .timer_handler = nxt_h1p_peer_send_timeout,
    .timer_value = nxt_h1p_peer_timer_value,
    .timer_data = offsetof(nxt_socket_conf_t, proxy_timeout),
};


static const nxt_conn_state_t  nxt_h1p_peer_header_body_send_state
    nxt_aligned(64) =
{
    .ready_handler = nxt_h1p_peer_header_sent,
    .error_handler = nxt_h1p_peer_error,

    .timer_handler = nxt_h1p_peer_send_timeout,
    .timer_value = nxt_h1p_peer_timer_value,
    .timer_data = offsetof(nxt_socket_conf_t, proxy_send_timeout),
    .timer_autoreset = 1,
};


static void
nxt_h1p_peer_header_sent(nxt_task_t *task, void *obj, void *data)
{
    nxt_conn_t          *c;
    nxt_http_peer_t     *peer;
    nxt_http_request_t  *r;
    nxt_event_engine_t  *engine;

    c = obj;
    peer = data;

    nxt_debug(task, "h1p peer header sent");

    engine = task->thread->engine;

    c->write = nxt_sendbuf_completion(task, &engine->fast_work_queue, c->write);

    if (c->write != NULL) {
        nxt_conn_write(engine, c);
        return;
    }

    r = peer->request;
    r->state->ready_handler(task, r, peer);
}


void
nxt_h1p_peer_header_read(nxt_task_t *task, nxt_http_peer_t *peer)
{
    nxt_conn_t  *c;

    nxt_debug(task, "h1p peer header read");

    c = peer->proto.h1->conn;

    if (c->write_timer.enabled) {
        c->read_state = &nxt_h1p_peer_header_read_state;

    } else {
        c->read_state = &nxt_h1p_peer_header_read_timer_state;
    }

    nxt_conn_read(task->thread->engine, c);
}


static const nxt_conn_state_t  nxt_h1p_peer_header_read_state
    nxt_aligned(64) =
{
    .ready_handler = nxt_h1p_peer_header_read_done,
    .close_handler = nxt_h1p_peer_closed,
    .error_handler = nxt_h1p_peer_error,

    .io_read_handler = nxt_h1p_peer_io_read_handler,
};


static const nxt_conn_state_t  nxt_h1p_peer_header_read_timer_state
    nxt_aligned(64) =
{
    .ready_handler = nxt_h1p_peer_header_read_done,
    .close_handler = nxt_h1p_peer_closed,
    .error_handler = nxt_h1p_peer_error,

    .io_read_handler = nxt_h1p_peer_io_read_handler,

    .timer_handler = nxt_h1p_peer_read_timeout,
    .timer_value = nxt_h1p_peer_timer_value,
    .timer_data = offsetof(nxt_socket_conf_t, proxy_timeout),
};


static ssize_t
nxt_h1p_peer_io_read_handler(nxt_task_t *task, nxt_conn_t *c)
{
    size_t              size;
    ssize_t             n;
    nxt_buf_t           *b;
    nxt_http_peer_t     *peer;
    nxt_socket_conf_t   *skcf;
    nxt_http_request_t  *r;

    peer = c->socket.data;
    r = peer->request;
    b = c->read;

    if (b == NULL) {
        skcf = r->conf->socket_conf;

        size = (peer->header_received) ? skcf->proxy_buffer_size
                                       : skcf->proxy_header_buffer_size;

        nxt_debug(task, "h1p peer io read: %z", size);

        b = nxt_http_proxy_buf_mem_alloc(task, r, size);
        if (nxt_slow_path(b == NULL)) {
            c->socket.error = NXT_ENOMEM;
            return NXT_ERROR;
        }
    }

    n = c->io->recvbuf(c, b);

    /*
     * NXT_AGAIN does not end the read.  A buffer that was already in
     * c->read holds a partly read response header, and the parser state
     * and the stored fields point into it.  Keep it, the next read appends
     * to it.  Free only a new buffer, or any buffer on a close or an error.
     */

    if (n > 0) {
        c->read = b;

    } else if (n != NXT_AGAIN || b != c->read) {
        c->read = NULL;
        nxt_http_proxy_buf_mem_free(task, r, b);
    }

    return n;
}


static void
nxt_h1p_peer_header_read_done(nxt_task_t *task, void *obj, void *data)
{
    nxt_int_t           ret;
    nxt_buf_t           *b;
    nxt_conn_t          *c;
    nxt_h1proto_t       *h1p;
    nxt_http_peer_t     *peer;
    nxt_http_request_t  *r;
    nxt_event_engine_t  *engine;

    c = obj;
    peer = data;

    nxt_debug(task, "h1p peer header read done");

    b = c->read;

    ret = nxt_h1p_peer_header_parse(peer, &b->mem);

    r = peer->request;

    ret = nxt_expect(NXT_DONE, ret);

    if (ret != NXT_AGAIN) {
        engine = task->thread->engine;
        nxt_timer_disable(engine, &c->write_timer);
        nxt_timer_disable(engine, &c->read_timer);
    }

    switch (ret) {

    case NXT_DONE:
        peer->num_inline_fields = peer->proto.h1->parser.num_inline_fields;
        if (peer->num_inline_fields > 0) {
            nxt_memcpy(peer->inline_fields,
                       peer->proto.h1->parser.inline_fields,
                       sizeof(nxt_http_field_t) * peer->num_inline_fields);
        }
        peer->fields = peer->proto.h1->parser.fields;

        ret = nxt_http_fields_process(peer->inline_fields,
                                      peer->num_inline_fields, peer->fields,
                                      &nxt_h1p_peer_fields_hash, r);
        if (nxt_slow_path(ret != NXT_OK)) {
            peer->status = NXT_HTTP_INTERNAL_SERVER_ERROR;
            break;
        }

        c->read = NULL;

        peer->header_received = 1;

        h1p = peer->proto.h1;

        h1p->chunked = (h1p->transfer_encoding == NXT_HTTP_TE_CHUNKED);

        /*
         * The proxy cannot pass WebSocket.  The router starts the client
         * frame reader only for an application 101 (r->websocket_upgrade),
         * so a relayed 101 would hand the client the upstream's Upgrade
         * fields with nobody relaying frames.  Refuse the upgrade here,
         * where "b" can still be freed: bytes that the upstream sent after
         * the 101 are in "b" too.
         */
        if (nxt_slow_path(peer->status == NXT_HTTP_SWITCHING_PROTOCOLS
                          && r->websocket_handshake))
        {
            nxt_log(task, NXT_LOG_WARN,
                    "upstream answered a WebSocket handshake with 101, "
                    "a proxy cannot pass WebSocket");

            peer->status = NXT_HTTP_BAD_GATEWAY;
            break;
        }

        /*
         * RFC 9112 Sect. 6.3: a response to HEAD, and any 204 or 304 response,
         * is terminated by the first empty line after the header fields no
         * matter what Content-Length or Transfer-Encoding say.  Such a response
         * is complete right here, so neither arm the chunked parser nor set a
         * remainder from a Content-Length that describes a body the upstream
         * will never send.
         *
         * Without this the upstream -- which nxt_h1p_peer_header_send() always
         * asks to "Connection: close" -- closes with h1p->remainder still at
         * the advertised length, or with chunked_parse.last still clear;
         * nxt_h1p_peer_closed() then reads that as a truncated body and sets
         * r->truncated and r->inconsistent, and nxt_h1p_request_close() drops
         * the client keep-alive over a response that was never short.  Any
         * pipelined request already in the client's socket buffer is lost.
         *
         * Complete the response the way a body that reaches its declared
         * length completes it in nxt_h1p_peer_body_process(): hand the
         * request's last buffer to the ready handler and mark the peer closed,
         * so nxt_http_proxy_send_body() closes the upstream connection and
         * releases the request pool.
         *
         * The predicate is the "final response" one, not the full RFC list:
         * nxt_h1p_peer_header_parse() drops a 1xx and reads on, so a 1xx
         * never reaches here.
         *
         * "b" is not forwarded: bytes an upstream put after the header of a
         * bodyless response are not a body.  It is handed to
         * nxt_http_proxy_buf_mem_hold() rather than freed, because the
         * response fields point their name/value into it and are read until
         * the request is logged and closed; see the comment there.
         */
        if (nxt_http_request_is_bodyless_final(r, peer->status)) {
            h1p->chunked = 0;
            h1p->remainder = 0;

            if (nxt_slow_path(nxt_http_proxy_buf_mem_hold(task, r, b)
                              != NXT_OK))
            {
                peer->status = NXT_HTTP_INTERNAL_SERVER_ERROR;
                break;
            }

            peer->body = nxt_http_buf_last(r);
            peer->closed = 1;

            r->state->ready_handler(task, r, peer);
            return;
        }

        /*
         * See nxt_h1p_peer_transfer_encoding().  A Transfer-Encoding the
         * proxy cannot decode fails the response with 502.  With any
         * Transfer-Encoding, Content-Length does not frame the body, and both
         * together is an error (RFC 9112 Sect. 6.3).  The upstream connection
         * is closed after every response, so a framing error never reaches a
         * reused connection.
         *
         * Both checks come after the bodyless branch above, not before it.  A
         * response to HEAD, and any 204 or 304, ends at the first empty line
         * no matter what Content-Length and Transfer-Encoding say -- the same
         * Sect. 6.3 -- so there is no body for the proxy to decode, and no
         * framing for these two fields to disagree about.  Such a response has
         * already been completed above.  Failing it with 502 would lose a
         * response over a field that frames nothing: the proxy never reads a
         * body there, whatever coding the upstream named.
         */
        if (h1p->transfer_encoding == NXT_HTTP_TE_UNSUPPORTED) {
            nxt_log(task, NXT_LOG_WARN,
                    "upstream sent unsupported Transfer-Encoding");

            peer->status = NXT_HTTP_BAD_GATEWAY;
            break;
        }

        if (h1p->chunked && r->resp.content_length != NULL) {
            nxt_log(task, NXT_LOG_WARN, "upstream sent both "
                    "Transfer-Encoding and Content-Length");

            peer->status = NXT_HTTP_BAD_GATEWAY;
            break;
        }

        if (h1p->chunked) {
            h1p->chunked_parse.mem_pool = c->mem_pool;

        } else if (r->resp.content_length_n > 0) {
            h1p->remainder = r->resp.content_length_n;
        }

        if (nxt_buf_mem_used_size(&b->mem) != 0) {
            if (h1p->chunked) {
                /*
                 * r->resp fields ($response_header_*) point into the header
                 * buffer "b".  Hold "b" until r->mem_pool is destroyed after
                 * access logging so neither a framing-only tail ("0\r\n\r\n")
                 * nor early slice completion recycles "b" while r->resp still
                 * references it.
                 */
                if (nxt_slow_path(nxt_http_proxy_buf_mem_hold(task, r, b)
                                  != NXT_OK))
                {
                    peer->status = NXT_HTTP_INTERNAL_SERVER_ERROR;
                    break;
                }

                /*
                 * retain = 1 keeps the parser from queueing b's completion;
                 * the pool cleanup owns the buffer now.
                 */
                b->retain = 1;
            }

            nxt_h1p_peer_body_process(task, peer, b);
            return;
        }

        /*
         * No body bytes arrived with the header, so nothing will relay "b" and
         * nothing will run its completion handler.  Dropping it here -- which
         * is what this path did -- stranded both the buffer and the
         * r->mem_pool retain nxt_http_proxy_buf_mem_alloc() took, so the whole
         * request pool was never destroyed.  Measured on the parent commit:
         * two pools reach a zero retain per request on this path against three
         * on the path where the body shares the header's read.
         */
        if (nxt_slow_path(nxt_http_proxy_buf_mem_hold(task, r, b) != NXT_OK)) {
            peer->status = NXT_HTTP_INTERNAL_SERVER_ERROR;
            break;
        }

        r->state->ready_handler(task, r, peer);
        return;

    case NXT_AGAIN:
        if (nxt_buf_mem_free_size(&b->mem) != 0) {
            nxt_conn_read(task->thread->engine, c);
            return;
        }

        nxt_fallthrough;

    default:
    case NXT_ERROR:
    case NXT_HTTP_PARSE_INVALID:
    case NXT_HTTP_PARSE_UNSUPPORTED_VERSION:
    case NXT_HTTP_PARSE_TOO_LARGE_FIELD:
        peer->status = NXT_HTTP_BAD_GATEWAY;
        break;
    }

    /* nxt_h1p_peer_free() frees a buffer that is still in c->read. */
    c->read = NULL;

    nxt_http_proxy_buf_mem_free(task, r, b);

    r->state->error_handler(task, r, peer);
}


/*
 * A 1xx other than 101 is an interim response (RFC 9110, 15.2).
 * Limit how many one upstream response may have.  Apache also uses 10.
 */
#define NXT_HTTP_MAX_INTERIM_RESPONSES  10

#define nxt_h1p_peer_status_interim(status)                                   \
    ((status) >= NXT_HTTP_CONTINUE && (status) < NXT_HTTP_OK                  \
     && (status) != NXT_HTTP_SWITCHING_PROTOCOLS)


static nxt_int_t
nxt_h1p_peer_header_parse(nxt_http_peer_t *peer, nxt_buf_mem_t *bm)
{
    u_char                    *p, *q;
    size_t                    length;
    nxt_int_t                 ret, status;
    nxt_http_request_parse_t  *rp;

    rp = &peer->proto.h1->parser;

again:

    if (peer->status < 0) {
        length = nxt_buf_mem_used_size(bm);

        /* "HTTP/1.x NNN" and at least the line end. */
        if (nxt_slow_path(length < 13)) {
            return NXT_AGAIN;
        }

        p = bm->pos;

        if (nxt_slow_path(memcmp(p, "HTTP/1.", 7) != 0
                          || (p[7] != '0' && p[7] != '1')))
        {
            return NXT_ERROR;
        }

        /*
         * RFC 9112, 4: status-line = HTTP-version SP status-code SP
         * [ reason-phrase ].  A sender must send the second space, but
         * a line without it is accepted, as a recipient may be lenient.
         * The space before the code is required.
         */
        if (nxt_slow_path(p[8] != ' '
                          || (p[12] != ' ' && p[12] != '\r'
                              && p[12] != '\n')))
        {
            return NXT_ERROR;
        }

        status = nxt_int_parse(&p[9], 3);

        if (nxt_slow_path(status < 0)) {
            return NXT_ERROR;
        }

        q = p + 12;

        p = memchr(q, '\n', length - 12);

        if (nxt_slow_path(p == NULL)) {
            return NXT_AGAIN;
        }

        /* A CR is valid only before the LF (RFC 9112, 2.2). */
        q = memchr(q, '\r', p - q);

        if (nxt_slow_path(q != NULL && q != p - 1)) {
            return NXT_ERROR;
        }

        bm->pos = p + 1;
        peer->status = status;

        /* Do not store the fields of a 1xx. */
        rp->discard_fields = nxt_h1p_peer_status_interim(status);
    }

    ret = nxt_http_parse_fields(rp, bm);

    if (ret != NXT_DONE || !nxt_h1p_peer_status_interim(peer->status)) {
        return ret;
    }

    /*
     * Drop the 1xx and read the next response.  The client gets only
     * the final response.  NXT_ERROR becomes 502.
     */
    if (nxt_slow_path(++peer->num_interim > NXT_HTTP_MAX_INTERIM_RESPONSES)) {
        nxt_log(&peer->request->task, NXT_LOG_WARN,
                "upstream sent more than %d interim responses",
                NXT_HTTP_MAX_INTERIM_RESPONSES);

        return NXT_ERROR;
    }

    /* The handler can point to the end of the empty line. */
    rp->handler = NULL;
    peer->status = NXT_HTTP_UNSET;

    /*
     * Free the 1xx bytes, so the final header can use the whole buffer.
     * This is safe only after NXT_DONE: no pointer into the buffer is left.
     */
    length = bm->free - bm->pos;
    nxt_memmove(bm->start, bm->pos, length);

    bm->pos = bm->start;
    bm->free = bm->start + length;

    goto again;
}


void
nxt_h1p_peer_read(nxt_task_t *task, nxt_http_peer_t *peer)
{
    nxt_conn_t  *c;

    nxt_debug(task, "h1p peer read");

    c = peer->proto.h1->conn;
    c->read_state = &nxt_h1p_peer_read_state;

    nxt_conn_read(task->thread->engine, c);
}


static const nxt_conn_state_t  nxt_h1p_peer_read_state
    nxt_aligned(64) =
{
    .ready_handler = nxt_h1p_peer_read_done,
    .close_handler = nxt_h1p_peer_closed,
    .error_handler = nxt_h1p_peer_error,

    .io_read_handler = nxt_h1p_peer_io_read_handler,

    .timer_handler = nxt_h1p_peer_read_timeout,
    .timer_value = nxt_h1p_peer_timer_value,
    .timer_data = offsetof(nxt_socket_conf_t, proxy_read_timeout),
    .timer_autoreset = 1,
};


static void
nxt_h1p_peer_read_done(nxt_task_t *task, void *obj, void *data)
{
    nxt_buf_t        *out;
    nxt_conn_t       *c;
    nxt_http_peer_t  *peer;

    c = obj;
    peer = data;

    nxt_debug(task, "h1p peer read done");

    out = c->read;
    c->read = NULL;

    nxt_h1p_peer_body_process(task, peer, out);
}


static void
nxt_h1p_peer_body_process(nxt_task_t *task, nxt_http_peer_t *peer,
    nxt_buf_t *out)
{
    size_t              length;
    nxt_h1proto_t       *h1p;
    nxt_http_request_t  *r;

    h1p = peer->proto.h1;

    if (h1p->chunked) {
        out = nxt_http_chunk_parse(task, &h1p->chunked_parse, out);

        if (h1p->chunked_parse.chunk_error || h1p->chunked_parse.error) {
            nxt_buf_t         *b, *next;
            nxt_work_queue_t  *wq;

            wq = &task->thread->engine->fast_work_queue;

            for (b = out; b != NULL; b = next) {
                next = b->next;
                b->next = NULL;

                nxt_work_queue_add(wq, b->completion_handler, task, b,
                                   b->parent);
            }

            peer->status = NXT_HTTP_BAD_GATEWAY;
            r = peer->request;
            r->state->error_handler(task, r, peer);
            return;
        }

        if (h1p->chunked_parse.last) {
            nxt_buf_chain_add(&out, nxt_http_buf_last(peer->request));
            peer->closed = 1;
        }

    } else if (h1p->remainder > 0) {
        length = nxt_buf_chain_length(out);

        /* Compare as uint64_t: "length" may exceed NXT_OFF_T_MAX on 64-bit. */
        if (nxt_slow_path((uint64_t) length > (uint64_t) h1p->remainder)) {
            nxt_buf_t         *b, *tail, *next;
            size_t            trimmed;
            nxt_work_queue_t  *wq;

            /*
             * Upstream sent more body bytes than its Content-Length
             * declared.  Truncate the buf chain to remainder bytes so
             * we never forward the excess past the Content-Length we
             * already advertised downstream, then flag inconsistent
             * and close.  The tail detached by the truncation is not
             * silently dropped: each detached buffer's completion
             * handler is posted to the work queue below, so the
             * request-pool retains those proxy read buffers hold are
             * released promptly instead of lingering until request
             * teardown.
             */
            nxt_log(task, NXT_LOG_WARN,
                    "upstream sent %uz body bytes past Content-Length "
                    "(remainder %O)", length, h1p->remainder);

            tail = NULL;

            trimmed = 0;
            for (b = out; b != NULL; b = b->next) {
                size_t  bsz;

                if (nxt_buf_is_sync(b)) {
                    continue;
                }
                bsz = b->mem.free - b->mem.pos;
                if (trimmed + bsz <= (size_t) h1p->remainder) {
                    trimmed += bsz;
                    continue;
                }
                /* Trim this buf to fit, detach the tail after it. */
                b->mem.free = b->mem.pos
                              + (size_t) h1p->remainder - trimmed;
                tail = b->next;
                b->next = NULL;
                break;
            }

            /* Complete the detached tail to release its retains now. */
            wq = &task->thread->engine->fast_work_queue;

            for (b = tail; b != NULL; b = next) {
                next = b->next;
                b->next = NULL;

                if (nxt_buf_is_sync(b)) {
                    continue;
                }

                nxt_work_queue_add(wq, b->completion_handler, task, b,
                                   b->parent);
            }

            peer->request->inconsistent = 1;
            h1p->remainder = 0;
            nxt_buf_chain_add(&out, nxt_http_buf_last(peer->request));
            peer->closed = 1;

        } else {
            h1p->remainder -= length;

            if (h1p->remainder == 0) {
                nxt_buf_chain_add(&out, nxt_http_buf_last(peer->request));
                peer->closed = 1;
            }
        }
    }

    peer->body = out;

    r = peer->request;
    r->state->ready_handler(task, r, peer);
}


static void
nxt_h1p_peer_closed(nxt_task_t *task, void *obj, void *data)
{
    nxt_h1proto_t       *h1p;
    nxt_http_peer_t     *peer;
    nxt_http_request_t  *r;

    peer = data;

    nxt_debug(task, "h1p peer closed");

    r = peer->request;

    if (peer->header_received) {
        h1p = peer->proto.h1;

        peer->body = nxt_http_buf_last(r);
        peer->closed = 1;

        /*
         * The upstream closed the connection.  The response body is truncated
         * if its framing never completed: a Content-Length response short of
         * its declared length (remainder != 0), or a chunked response that
         * never reached the terminal 0\r\n\r\n (!chunked_parse.last).  Mark it
         * "truncated" so nxt_h1p_chunk_create() drops the terminal chunk and
         * the client detects the cut instead of it being masked as a clean end
         * of response, and "inconsistent" so keepalive is disabled and the
         * client connection is closed once the partial body has been relayed.
         * Relaying the partial body and closing -- rather than calling
         * error_handler -- avoids racing a connection reset against the
         * already-buffered status line and body (which could otherwise leave
         * the client with an empty response). #72
         *
         * Set rather than assign: an earlier stage may already have marked the
         * response inconsistent for an unrelated reason whose body is complete
         * (e.g. an invalid or duplicate upstream Content-Length in
         * nxt_http_proxy_content_length()).  A clean close there must keep
         * keepalive disabled without falsely truncating the framing, so only a
         * genuine short body sets "truncated", and neither flag is ever cleared.
         */
        if ((h1p->remainder != 0)
            || (h1p->chunked && !h1p->chunked_parse.last))
        {
            r->truncated = 1;
            r->inconsistent = 1;
        }

        r->state->ready_handler(task, r, peer);

    } else {
        peer->status = NXT_HTTP_BAD_GATEWAY;

        r->state->error_handler(task, r, peer);
    }
}


static void
nxt_h1p_peer_error(nxt_task_t *task, void *obj, void *data)
{
    nxt_http_peer_t     *peer;
    nxt_http_request_t  *r;

    peer = data;

    nxt_debug(task, "h1p peer error");

    peer->status = NXT_HTTP_BAD_GATEWAY;

    r = peer->request;
    r->state->error_handler(task, r, peer);
}


static void
nxt_h1p_peer_send_timeout(nxt_task_t *task, void *obj, void *data)
{
    nxt_conn_t          *c;
    nxt_timer_t         *timer;
    nxt_http_peer_t     *peer;
    nxt_http_request_t  *r;

    timer = obj;

    nxt_debug(task, "h1p peer send timeout");

    c = nxt_write_timer_conn(timer);
    c->block_write = 1;
    c->block_read = 1;

    peer = c->socket.data;
    peer->status = NXT_HTTP_GATEWAY_TIMEOUT;

    r = peer->request;
    r->state->error_handler(task, r, peer);
}


static void
nxt_h1p_peer_read_timeout(nxt_task_t *task, void *obj, void *data)
{
    nxt_conn_t          *c;
    nxt_timer_t         *timer;
    nxt_http_peer_t     *peer;
    nxt_http_request_t  *r;

    timer = obj;

    nxt_debug(task, "h1p peer read timeout");

    c = nxt_read_timer_conn(timer);
    c->block_write = 1;
    c->block_read = 1;

    peer = c->socket.data;
    peer->status = NXT_HTTP_GATEWAY_TIMEOUT;

    r = peer->request;
    r->state->error_handler(task, r, peer);
}


static nxt_msec_t
nxt_h1p_peer_timer_value(nxt_conn_t *c, uintptr_t data)
{
    nxt_http_peer_t  *peer;

    peer = c->socket.data;

    return nxt_value_at(nxt_msec_t, peer->request->conf->socket_conf, data);
}


void
nxt_h1p_peer_close(nxt_task_t *task, nxt_http_peer_t *peer)
{
    nxt_conn_t  *c;

    nxt_debug(task, "h1p peer close");

    peer->closed = 1;

    c = peer->proto.h1->conn;

    nxt_assert(c->socket.task == &c->task);
    nxt_assert(c->read_timer.task == &c->task);
    nxt_assert(c->write_timer.task == &c->task);

    /*
     * The upstream connection's socket and timer tasks are connection-scoped
     * for its whole lifetime (nxt_conn_create() sets them; nxt_conn_socket()
     * only rechecks), so there is nothing to reset here -- only the local task
     * is switched to the connection for the close below, which runs after the
     * request may already be gone.
     */
    task = &c->task;

    /*
     * Block further I/O on the upstream connection and cancel its timers.
     * Removal of the fd from the event facility is deferred to
     * nxt_conn_close_handler(), but the peer object (c->socket.data) lives in
     * the request memory pool and may be freed synchronously right after this
     * close (e.g. nxt_http_proxy_error() releases the pool when the client
     * aborts mid-response).  An I/O event already queued for this connection in
     * the current engine cycle, or an autoreset timer firing, would then reach
     * nxt_h1p_peer_read_done()/nxt_h1p_peer_send_timeout()/etc. and dereference
     * the freed peer -- a use-after-free that crashes the router.  Both paths
     * are at risk: the read side (response relay) and the write side (the
     * request body upload uses an autoreset send timer).  block_read stops
     * a queued nxt_conn_io_read(), and the closing flag makes a queued
     * nxt_conn_io_write() return.  nxt_conn_close() sets both; the fd == -1
     * branch skips it and sets them here.  block_write would not do: it sends
     * a queued write to the write state's error_handler, which uses the peer.
     * nxt_conn_close() still emits the FIN via its work-queue handler.
     */
    c->block_read = 1;
    nxt_timer_disable(task->thread->engine, &c->read_timer);
    nxt_timer_disable(task->thread->engine, &c->write_timer);

    if (c->socket.fd != -1) {
        c->write_state = &nxt_h1p_peer_close_state;

        nxt_conn_close(task->thread->engine, c);

    } else {
        c->closing = 1;

        nxt_h1p_peer_free(task, c, NULL);
    }
}


static const nxt_conn_state_t  nxt_h1p_peer_close_state
    nxt_aligned(64) =
{
    .ready_handler = nxt_h1p_peer_free,
};


static void
nxt_h1p_peer_free(nxt_task_t *task, void *obj, void *data)
{
    nxt_buf_t   *b;
    nxt_conn_t  *c;

    c = obj;

    nxt_debug(task, "h1p peer free");

    /*
     * A response header that is not complete is still in c->read when the
     * header read ends by a timeout, by an error event, or by a close that
     * the event engine reports without a read.  Free it here.  No ready
     * handler of the read state is queued now: the engine runs the read
     * work queue before the queues of the close.  A queued
     * nxt_conn_io_read() can still run after this function.  It returns
     * on c->block_read and does not use c->read.  The buffer holds a
     * retain of the request pool, so the request in b->parent is still
     * valid.
     */
    b = c->read;

    if (b != NULL) {
        c->read = NULL;
        nxt_http_proxy_buf_mem_free(task, b->parent, b);
    }

    nxt_conn_free(task, c);
}


/*
 * Transfer-Encoding is a comma-separated list of transfer codings
 * (RFC 9112 Sect. 6.1).  Coding names are case-insensitive.  "chunked" must
 * be the last coding, and it must appear only once.  Several
 * Transfer-Encoding lines form one list, in order.  So each line starts from
 * the state that the previous lines left in h1p->transfer_encoding.
 *
 * The proxy decodes only chunked, and it never forwards Transfer-Encoding to
 * the client.  So the result is NXT_HTTP_TE_CHUNKED only when the whole list
 * is one "chunked", in any letter case.  Every other list is
 * NXT_HTTP_TE_UNSUPPORTED: an unknown coding, "gzip, chunked",
 * "chunked, gzip", chunked twice, an empty value, or a coding with
 * parameters.  nxt_h1p_peer_header_read_done() then fails the response with
 * 502.  RFC 9112 Sect. 6.3 would read such a body until the connection
 * closes.  But the proxy cannot decode that body, and the client would get it
 * in a coding that no header names.
 */

static nxt_int_t
nxt_h1p_peer_transfer_encoding(void *ctx, nxt_http_field_t *field,
    uintptr_t data)
{
    u_char              *p, *end, *start, *last;
    nxt_bool_t          empty;
    nxt_h1proto_t       *h1p;
    nxt_http_te_t       te;
    nxt_http_request_t  *r;

    r = ctx;
    field->skip = 1;

    h1p = r->peer->proto.h1;
    te = h1p->transfer_encoding;

    p = field->value;
    end = p + field->value_length;
    empty = 1;

    while (p < end) {
        start = p;

        while (p < end && *p != ',') {
            p++;
        }

        last = p;

        if (p < end) {
            p++;  /* Skip the comma. */
        }

        while (start < last && (*start == ' ' || *start == '\t')) {
            start++;
        }

        while (last > start && (last[-1] == ' ' || last[-1] == '\t')) {
            last--;
        }

        /* RFC 9110 Sect. 5.6.1: empty list elements are ignored. */
        if (start == last) {
            continue;
        }

        empty = 0;

        if (te == NXT_HTTP_TE_NONE
            && last - start == nxt_length("chunked")
            && nxt_memcasecmp(start, "chunked", nxt_length("chunked")) == 0)
        {
            te = NXT_HTTP_TE_CHUNKED;

        } else {
            te = NXT_HTTP_TE_UNSUPPORTED;
        }
    }

    /* A field line must carry at least one transfer coding. */
    if (empty) {
        te = NXT_HTTP_TE_UNSUPPORTED;
    }

    h1p->transfer_encoding = te;

    return NXT_OK;
}
