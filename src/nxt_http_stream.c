
/*
 * Copyright (C) FreeUnit Community
 */

#include <nxt_router.h>
#include <nxt_http.h>
#include <nxt_http_target.h>
#include <nxt_usdt.h>


static nxt_int_t nxt_http_stream_pseudo_field_add(nxt_http_stream_t *s,
    const u_char *name, size_t name_length, const u_char *value,
    size_t value_length);
static nxt_int_t nxt_http_stream_str_dup(nxt_http_request_t *r,
    nxt_str_t *dst, const u_char *start, size_t length);
static nxt_int_t nxt_http_stream_req_field_add(nxt_http_request_t *r,
    const u_char *name, size_t name_length, const u_char *value,
    size_t value_length);
static nxt_int_t nxt_http_stream_expect(void *ctx, nxt_http_field_t *field,
    uintptr_t data);
static nxt_int_t nxt_http_stream_cookie_add(nxt_http_stream_t *s,
    const u_char *value, size_t value_length);
static nxt_int_t nxt_http_stream_cookies_join(nxt_http_stream_t *s);
static nxt_http_status_t nxt_http_stream_target(nxt_http_stream_t *s,
    nxt_http_request_t *r);
static void nxt_http_stream_body_error(nxt_http_stream_t *s,
    nxt_http_status_t status);
static nxt_bool_t nxt_http_stream_field_skip(nxt_http_field_t *f);


struct nxt_http_stream_cookie_s {
    nxt_http_stream_cookie_t  *next;
    size_t                    length;
    u_char                    start[];
};


static nxt_lvlhsh_t           nxt_http_stream_fields_hash;

static nxt_http_field_proc_t  nxt_http_stream_fields[] = {
    { nxt_string("Expect"),            &nxt_http_stream_expect, 0 },

    NXT_HTTP_REQUEST_FIELDS
};


nxt_int_t
nxt_http_stream_init(nxt_task_t *task)
{
    return nxt_http_fields_hash(&nxt_http_stream_fields_hash,
                                nxt_http_stream_fields,
                                nxt_nitems(nxt_http_stream_fields));
}


nxt_int_t
nxt_http_stream_open(nxt_conn_t *c, nxt_http_stream_t *s,
    const nxt_http_stream_ops_t *ops, nxt_http_protocol_t protocol,
    const nxt_str_t *version)
{
    nxt_socket_conf_t        *skcf;
    nxt_http_request_t       *r;
    nxt_socket_conf_joint_t  *joint;

    joint = c->listen->socket.data;

    r = nxt_http_request_create(&c->task);
    if (nxt_slow_path(r == NULL)) {
        return NXT_ERROR;
    }

    nxt_memzero(s, sizeof(nxt_http_stream_t));

    s->request = r;
    s->ops = ops;
    s->out_tail = &s->out;
    s->cookies_tail = &s->cookies;

    r->proto.stream = s;
    r->protocol = protocol;
    r->version = *version;

    /*
     * An access log format or a script may ask for them also when the header
     * is refused before they are known.
     */
    nxt_str_set(&s->method, "");
    nxt_str_set(&s->path, "");

    /* s->args.start stays NULL: there is no query in r->target. */

    r->method = &s->method;
    r->path = &s->path;
    r->args = &s->args;

    r->remote = c->remote;
#if (NXT_TLS)
    r->tls = (c->u.tls != NULL);
#endif

    /* See nxt_h1p_conn_request_init() about the task and the address. */
    r->task = c->task;

    joint->count++;
    r->conf = joint;
    skcf = joint->socket_conf;
    r->log_route = skcf->log_route;

    if (skcf->sockaddr != NULL) {
        c->local = skcf->sockaddr;
    }

    NXT_USDT(request__start, (uintptr_t) r);

    return NXT_OK;
}


nxt_int_t
nxt_http_stream_field_add(nxt_http_stream_t *s, const u_char *name,
    size_t name_length, const u_char *value, size_t value_length)
{
    nxt_socket_conf_t   *skcf;
    nxt_http_request_t  *r;

    r = s->request;
    skcf = r->conf->socket_conf;

    /*
     * After an error the protocol still decodes the rest of the section,
     * because the state of its compression belongs to the connection.
     */
    if (s->status != 0) {
        return NXT_OK;
    }

    s->field_section_size += name_length + value_length
                             + NXT_HTTP_STREAM_FIELD_OVERHEAD;

    if (s->field_section_size
            > skcf->large_header_buffer_size * skcf->large_header_buffers
        /* nxt_http_field_t.name_length is a uint8_t. */
        || name_length > 255)
    {
        s->status = NXT_HTTP_REQUEST_HEADER_FIELDS_TOO_LARGE;
        return NXT_OK;
    }

    if (name_length != 0 && name[0] == ':') {
        return nxt_http_stream_pseudo_field_add(s, name, name_length, value,
                                                value_length);
    }

    if (name_length == 4 && memcmp(name, "host", 4) == 0
        && s->authority.start != NULL)
    {
        /* RFC 9113, 8.3.1 and RFC 9114, 4.3.1: both must agree. */
        if (s->authority.length == value_length
            && nxt_memcasecmp(s->authority.start, value, value_length) == 0)
        {
            return NXT_OK;
        }

        nxt_log(&r->task, NXT_LOG_INFO,
                "http stream: \"host\" differs from \":authority\"");

        return NXT_DECLINED;
    }

    if (name_length == 6 && memcmp(name, "cookie", 6) == 0) {
        return nxt_http_stream_cookie_add(s, value, value_length);
    }

    return nxt_http_stream_req_field_add(r, name, name_length, value,
                                         value_length);
}


/*
 * A client can send every cookie as a field of its own, for a better
 * compression.  The server must join them with "; " before anything outside
 * the protocol sees them: RFC 9113, 8.2.3 and RFC 9114, 4.2.1.
 */

static nxt_int_t
nxt_http_stream_cookie_add(nxt_http_stream_t *s, const u_char *value,
    size_t value_length)
{
    nxt_http_stream_cookie_t  *cookie;

    cookie = nxt_mp_get(s->request->mem_pool,
                        sizeof(nxt_http_stream_cookie_t) + value_length);
    if (nxt_slow_path(cookie == NULL)) {
        return NXT_ERROR;
    }

    cookie->next = NULL;
    cookie->length = value_length;
    nxt_memcpy(cookie->start, value, value_length);

    *s->cookies_tail = cookie;
    s->cookies_tail = &cookie->next;
    s->cookies_size += value_length + nxt_length("; ");

    return NXT_OK;
}


static nxt_int_t
nxt_http_stream_cookies_join(nxt_http_stream_t *s)
{
    u_char                    *p, *start;
    nxt_http_stream_cookie_t  *cookie;

    cookie = s->cookies;

    if (cookie == NULL) {
        return NXT_OK;
    }

    start = cookie->start;
    p = start + cookie->length;

    if (cookie->next != NULL) {
        start = nxt_mp_nget(s->request->mem_pool, s->cookies_size);
        if (nxt_slow_path(start == NULL)) {
            return NXT_ERROR;
        }

        p = nxt_cpymem(start, cookie->start, cookie->length);

        for (cookie = cookie->next; cookie != NULL; cookie = cookie->next) {
            *p++ = ';';
            *p++ = ' ';
            p = nxt_cpymem(p, cookie->start, cookie->length);
        }
    }

    return nxt_http_stream_req_field_add(s->request,
                                         (const u_char *) "cookie", 6,
                                         start, p - start);
}


/*
 * The protocol library has already refused a pseudo field that is unknown,
 * is repeated, or follows a regular field.
 */

static nxt_int_t
nxt_http_stream_pseudo_field_add(nxt_http_stream_t *s, const u_char *name,
    size_t name_length, const u_char *value, size_t value_length)
{
    nxt_int_t           ret;
    nxt_http_request_t  *r;

    r = s->request;

    switch (name_length) {

    case nxt_length(":method"):
        if (memcmp(name, ":method", 7) != 0) {
            /* ":scheme" is not used: "scheme" in a route uses r->tls. */
            return NXT_OK;
        }

        return nxt_http_stream_str_dup(r, &s->method, value, value_length);

    case nxt_length(":path"):
        return nxt_http_stream_str_dup(r, &r->target, value, value_length);

    case nxt_length(":authority"):
        ret = nxt_http_stream_str_dup(r, &s->authority, value, value_length);

        if (nxt_slow_path(ret != NXT_OK)) {
            return ret;
        }

        /*
         * Applications read the host from the "Host" field, and its handler
         * checks the value as for HTTP/1.
         */
        return nxt_http_stream_req_field_add(r, (const u_char *) "host", 4,
                                             value, value_length);

    default:
        return NXT_OK;
    }
}


static nxt_int_t
nxt_http_stream_str_dup(nxt_http_request_t *r, nxt_str_t *dst,
    const u_char *start, size_t length)
{
    dst->length = length;
    dst->start = nxt_mp_nget(r->mem_pool, nxt_max(length, (size_t) 1));

    if (nxt_slow_path(dst->start == NULL)) {
        return NXT_ERROR;
    }

    nxt_memcpy(dst->start, start, length);

    return NXT_OK;
}


static nxt_int_t
nxt_http_stream_req_field_add(nxt_http_request_t *r, const u_char *name,
    size_t name_length, const u_char *value, size_t value_length)
{
    u_char            *p, ch;
    size_t            i;
    uint32_t          hash;
    nxt_bool_t        unsafe;
    nxt_http_field_t  *field;

    field = nxt_http_req_field_zero_add(r);
    if (nxt_slow_path(field == NULL)) {
        return NXT_ERROR;
    }

    p = nxt_mp_nget(r->mem_pool, name_length + value_length + 1);
    if (nxt_slow_path(p == NULL)) {
        return NXT_ERROR;
    }

    field->name = p;
    field->name_length = name_length;

    hash = NXT_HTTP_FIELD_HASH_INIT;
    unsafe = 0;

    for (i = 0; i < name_length; i++) {
        ch = nxt_lowcase(name[i]);

        /* The same set as in nxt_http_lookup_field_end(). */
        if (nxt_slow_path(!((ch >= 'a' && ch <= 'z')
                            || (ch >= '0' && ch <= '9')
                            || ch == '-')))
        {
            unsafe = 1;
        }

        hash = nxt_http_field_hash_char(hash, ch);
        *p++ = ch;
    }

    field->hash = nxt_http_field_hash_end(hash);
    field->skip = unsafe && r->conf->socket_conf->discard_unsafe_fields;

    field->value = p;
    field->value_length = value_length;
    nxt_memcpy(p, value, value_length);

    return NXT_OK;
}


/*
 * The proxy has the whole body before it connects, so it does not forward
 * the field.  See nxt_h1p_expect().
 */

static nxt_int_t
nxt_http_stream_expect(void *ctx, nxt_http_field_t *field, uintptr_t data)
{
    field->hopbyhop = 1;

    return NXT_OK;
}


void
nxt_http_stream_fields_done(nxt_http_stream_t *s)
{
    u_char              *p;
    size_t              size;
    nxt_int_t           ret;
    nxt_http_status_t   status;
    nxt_http_request_t  *r;

    r = s->request;
    s->fields_done = 1;

    status = s->status;

    if (nxt_slow_path(status != 0)) {
        goto error;
    }

    if (nxt_slow_path(r->method->length == 0)) {
        status = NXT_HTTP_BAD_REQUEST;
        goto error;
    }

    status = nxt_http_stream_target(s, r);
    if (nxt_slow_path(status != 0)) {
        goto error;
    }

    size = r->method->length + r->target.length + r->version.length + 2;

    p = nxt_mp_nget(r->mem_pool, size);
    if (nxt_slow_path(p == NULL)) {
        status = NXT_HTTP_INTERNAL_SERVER_ERROR;
        goto error;
    }

    r->request_line.start = p;
    r->request_line.length = size;

    p = nxt_cpymem(p, r->method->start, r->method->length);
    *p++ = ' ';
    p = nxt_cpymem(p, r->target.start, r->target.length);
    *p++ = ' ';
    nxt_memcpy(p, r->version.start, r->version.length);

    if (nxt_slow_path(r->log_route)) {
        nxt_log(&r->task, NXT_LOG_NOTICE, "http request line \"%V\"",
                &r->request_line);
    }

    if (nxt_slow_path(nxt_http_stream_cookies_join(s) != NXT_OK)) {
        status = NXT_HTTP_INTERNAL_SERVER_ERROR;
        goto error;
    }

    ret = nxt_http_fields_process(r->inline_fields, r->num_inline_fields,
                                  r->fields, &nxt_http_stream_fields_hash, r);
    if (nxt_slow_path(ret != NXT_OK)) {
        status = (ret > 0) ? ret : NXT_HTTP_INTERNAL_SERVER_ERROR;
        goto error;
    }

    /*
     * RFC 9113, 8.1.1 and RFC 9114, 4.1.2: a length without a body.  nghttp2
     * refuses it before this call, but nghttp3 only after it.
     */
    if (nxt_slow_path(s->end_stream && r->content_length_n > 0)) {
        status = NXT_HTTP_BAD_REQUEST;
        goto error;
    }

    /*
     * The client may send the body before the request asks for it, or when
     * it never does, so the buffer must exist.
     */
    if (!s->end_stream && r->content_length_n != 0) {

        if (r->content_length_n > 0) {
            size = r->content_length_n;

        } else {
            size = (size_t) -1;
            r->chunked = 1;
        }

        ret = nxt_http_request_body_alloc(&r->task, r, size);
        if (nxt_slow_path(ret != NXT_OK)) {
            status = NXT_HTTP_INTERNAL_SERVER_ERROR;
            goto error;
        }
    }

    r->state->ready_handler(&r->task, r, NULL);

    return;

error:

    nxt_http_request_error(&r->task, r, status);
}


/* Returns 0, or the status to answer. */

static nxt_http_status_t
nxt_http_stream_target(nxt_http_stream_t *s, nxt_http_request_t *r)
{
    u_char             *p;
    nxt_int_t          ret;
    nxt_http_target_t  target;

    if (r->target.length == 0) {
        /* CONNECT has no ":path", and there is no tunnel to open. */
        return nxt_str_eq(r->method, "CONNECT", 7)
               ? NXT_HTTP_METHOD_NOT_ALLOWED : NXT_HTTP_BAD_REQUEST;
    }

    if (r->target.start[0] != '/') {
        if (!nxt_str_eq(&r->target, "*", 1)
            || !nxt_str_eq(r->method, "OPTIONS", 7))
        {
            return NXT_HTTP_BAD_REQUEST;
        }

        s->path = r->target;
        return 0;
    }

    /* As in nxt_h1p_header_process(): nobody gets the fragment. */
    p = memchr(r->target.start, '#', r->target.length);

    if (p != NULL) {
        r->target.length = p - r->target.start;
    }

    nxt_memzero(&target, sizeof(nxt_http_target_t));

    target.mem_pool = r->mem_pool;
    target.start = r->target.start;
    target.end = r->target.start + r->target.length;

    ret = nxt_http_parse_complex_target(&target);

    if (nxt_slow_path(ret != NXT_OK)) {
        return (ret == NXT_DECLINED) ? NXT_HTTP_BAD_REQUEST
                                     : NXT_HTTP_INTERNAL_SERVER_ERROR;
    }

    s->path = target.path;
    s->args = target.args;

    return 0;
}


void
nxt_http_stream_body_add(nxt_http_stream_t *s, const u_char *data, size_t size)
{
    ssize_t             n;
    nxt_buf_t           *b;
    nxt_http_request_t  *r;

    r = s->request;
    b = r->body;

    if (b == NULL || s->body_status != 0) {
        goto taken;
    }

    if (nxt_buf_is_file(b)) {
        n = nxt_fd_write(b->file->fd, (u_char *) data, size);

        if (nxt_slow_path(n < (ssize_t) size)) {
            nxt_alert(&r->task, "http stream: write of a body failed %E",
                      nxt_errno);

            nxt_http_stream_body_error(s, NXT_HTTP_INTERNAL_SERVER_ERROR);
            goto taken;
        }

        b->file_end += size;

        if ((size_t) b->file_end > r->conf->socket_conf->max_body_size) {
            nxt_http_stream_body_error(s, NXT_HTTP_PAYLOAD_TOO_LARGE);
            goto taken;
        }

    } else {
        if (nxt_slow_path(size > (size_t) nxt_buf_mem_free_size(&b->mem))) {
            /* The library checks "content-length"; this is the last guard. */
            nxt_http_stream_body_error(s, NXT_HTTP_BAD_REQUEST);
            goto taken;
        }

        b->mem.free = nxt_cpymem(b->mem.free, data, size);
    }

    if (!s->body_wanted) {
        s->body_held += size;
        return;
    }

taken:

    s->ops->body_taken(&r->task, s, size);
}


static void
nxt_http_stream_body_error(nxt_http_stream_t *s, nxt_http_status_t status)
{
    nxt_http_request_t  *r;

    s->body_status = status;

    if (s->body_wanted) {
        s->body_wanted = 0;

        r = s->request;
        nxt_http_request_error(&r->task, r, status);
    }
}


void
nxt_http_stream_body_done(nxt_http_stream_t *s)
{
    nxt_buf_t           *b;
    nxt_http_request_t  *r;

    if (s->end_stream) {
        return;
    }

    s->end_stream = 1;

    r = s->request;
    b = r->body;

    if (b != NULL && nxt_buf_is_file(b)) {
        /* As for HTTP/1: a complete body in a file has no memory part. */
        b->mem.start = NULL;
        b->mem.end = NULL;
        b->mem.pos = NULL;
        b->mem.free = NULL;
    }

    if (s->body_wanted) {
        s->body_wanted = 0;
        r->state->ready_handler(&r->task, r, NULL);
    }
}


void
nxt_http_stream_body_read(nxt_task_t *task, nxt_http_request_t *r)
{
    nxt_http_stream_t  *s;

    s = r->proto.stream;

    nxt_debug(task, "http stream body read: %O", r->content_length_n);

    nxt_http_stream_body_release(task, s);

    if (s->body_status != 0) {
        nxt_http_request_error(task, r, s->body_status);
        return;
    }

    if (s->end_stream) {
        r->state->ready_handler(task, r, NULL);
        return;
    }

    s->body_wanted = 1;
}


void
nxt_http_stream_body_release(nxt_task_t *task, nxt_http_stream_t *s)
{
    size_t  size;

    size = s->body_held;

    if (size != 0) {
        s->body_held = 0;
        s->ops->body_taken(task, s, size);
    }
}


void
nxt_http_stream_fail(nxt_task_t *task, nxt_http_stream_t *s)
{
    nxt_http_request_t  *r;

    if (s->failed) {
        return;
    }

    s->failed = 1;
    r = s->request;

    if (!s->fields_done) {
        /*
         * The router does not have the request yet, so its error handler
         * closes it at once.  That frees the stream and can free the
         * connection under the caller, so the close waits for the queue.
         */
        nxt_work_queue_add(&task->thread->engine->fast_work_queue,
                           r->state->error_handler, &r->task, r, s);
        return;
    }

    if (r->state->error_handler == nxt_http_request_close_handler) {
        /*
         * The request can wait for an application, and the router holds it
         * until r->last completes.  A direct close would leave it linked to
         * the application.
         */
        nxt_http_request_error_handler(&r->task, r, s);
        return;
    }

    r->state->error_handler(&r->task, r, s);
}


/* RFC 9113, 8.2.2 and RFC 9114, 4.2. */

static nxt_bool_t
nxt_http_stream_field_skip(nxt_http_field_t *f)
{
    nxt_uint_t  i;

    static const nxt_str_t  names[] = {
        nxt_string("Connection"),
        nxt_string("Keep-Alive"),
        nxt_string("Proxy-Connection"),
        nxt_string("Transfer-Encoding"),
        nxt_string("Upgrade"),
    };

    if (f->skip) {
        return 1;
    }

    for (i = 0; i < nxt_nitems(names); i++) {
        if (f->name_length == names[i].length
            && nxt_memcasecmp(f->name, names[i].start, f->name_length) == 0)
        {
            return 1;
        }
    }

    return 0;
}


nxt_http_stream_field_t *
nxt_http_stream_resp_fields(nxt_http_request_t *r, nxt_uint_t *count)
{
    u_char                   *p;
    size_t                   size;
    nxt_uint_t               n, status;
    nxt_http_field_t         *f;
    nxt_http_stream_field_t  *fields, *field;

    n = 1;
    size = 3;

    nxt_http_fields_each(f, r->resp.inline_fields, r->resp.num_inline_fields,
                         r->resp.fields)
    {
        n++;
        size += f->name_length;
    } nxt_http_fields_loop;

    fields = nxt_mp_get(r->mem_pool,
                        n * sizeof(nxt_http_stream_field_t) + size);
    if (nxt_slow_path(fields == NULL)) {
        return NULL;
    }

    p = (u_char *) &fields[n];
    status = r->status;

    p[0] = '0' + status / 100 % 10;
    p[1] = '0' + status / 10 % 10;
    p[2] = '0' + status % 10;

    field = fields;
    field->name = (u_char *) ":status";
    field->name_length = 7;
    field->value = p;
    field->value_length = 3;

    p += 3;
    field++;

    nxt_http_fields_each(f, r->resp.inline_fields, r->resp.num_inline_fields,
                         r->resp.fields)
    {
        if (nxt_http_stream_field_skip(f)) {
            continue;
        }

        nxt_memcpy_lowcase(p, f->name, f->name_length);

        field->name = p;
        field->name_length = f->name_length;
        field->value = f->value;
        field->value_length = f->value_length;

        p += f->name_length;
        field++;

    } nxt_http_fields_loop;

    *count = field - fields;

    return fields;
}


void
nxt_http_stream_out_add(nxt_http_stream_t *s, nxt_buf_t *out)
{
    *s->out_tail = out;

    while (out->next != NULL) {
        out = out->next;
    }

    s->out_tail = &out->next;
}


void
nxt_http_stream_out_drain(nxt_task_t *task, nxt_http_stream_t *s)
{
    nxt_buf_t  *out;

    out = s->out;

    if (out != NULL) {
        s->out = NULL;
        s->out_tail = &s->out;

        nxt_sendbuf_drain(task, &task->thread->engine->fast_work_queue, out);
    }
}


/*
 * Each drained buffer completes through the work queue, so the next part of
 * a file or of an upstream response comes after the return.  Empty buffers
 * and the last one are taken also when the data fill "size" exactly: else
 * the end of the stream would wait for a new window.
 */

size_t
nxt_http_stream_read(nxt_task_t *task, nxt_http_stream_t *s, u_char *buf,
    size_t size)
{
    size_t            n, copied;
    nxt_buf_t         *b;
    nxt_work_queue_t  *wq;

    wq = &task->thread->engine->fast_work_queue;
    copied = 0;

    while (s->out != NULL && !s->eof) {
        b = s->out;

        if (!nxt_buf_is_sync(b) && nxt_buf_is_mem(b)
            && nxt_buf_mem_used_size(&b->mem) != 0)
        {
            if (copied == size) {
                break;
            }

            n = nxt_min(size - copied,
                        (size_t) nxt_buf_mem_used_size(&b->mem));

            buf = nxt_cpymem(buf, b->mem.pos, n);
            b->mem.pos += n;
            copied += n;

            if (nxt_buf_mem_used_size(&b->mem) != 0) {
                break;
            }
        }

        s->out = b->next;
        b->next = NULL;

        if (s->out == NULL) {
            s->out_tail = &s->out;
        }

        s->eof = nxt_buf_is_last(b);

        nxt_work_queue_add(wq, b->completion_handler, task, b, b->parent);
    }

    s->body_bytes_sent += copied;

    return copied;
}


nxt_off_t
nxt_http_stream_body_bytes_sent(nxt_task_t *task, nxt_http_proto_t proto)
{
    return proto.stream->body_bytes_sent;
}


nxt_int_t
nxt_http_stream_resp_connection(nxt_task_t *task, nxt_http_proto_t proto)
{
    return -1;
}


nxt_bool_t
nxt_http_stream_resp_chunked(nxt_task_t *task, nxt_http_proto_t proto)
{
    return 0;
}
