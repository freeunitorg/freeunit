
/*
 * Copyright (C) FreeUnit Community
 */

#ifndef _NXT_HTTP_STREAM_H_INCLUDED_
#define _NXT_HTTP_STREAM_H_INCLUDED_


/*
 * The common part of the protocols that carry many requests in one
 * connection.  A stream is one request with its response.  The protocol
 * parses frames and field sections; everything between a decoded field and
 * nxt_http_request_t is here, so HTTP/2 and HTTP/3 share it.
 *
 * HTTP/1 does not use this layer.  It has one request at a time, its parser
 * fills the field table without a copy, and it reads a body when the core
 * asks for it.  Both kinds meet in nxt_http_request_t and in
 * nxt_http_proto_table_t.
 *
 * Flow control has one rule for each direction, both in bytes:
 *
 *   response: the protocol calls nxt_http_stream_read() with the number of
 *   bytes that its windows allow.  The buffers that are left keep their
 *   memory, so their completion holds back the application, the file, or
 *   the upstream.
 *
 *   request: the core calls body_taken() with the number of body bytes that
 *   it does not hold back.  The protocol opens its windows by this number.
 *   Until the request asks for its body, nothing is taken, and the client
 *   can send no more than one initial window.
 */

typedef struct nxt_http_stream_s         nxt_http_stream_t;
typedef struct nxt_http_stream_cookie_s  nxt_http_stream_cookie_t;


typedef struct {
    /* It is called also for body bytes that nobody needs. */
    void (*body_taken)(nxt_task_t *task, nxt_http_stream_t *s, size_t size);
} nxt_http_stream_ops_t;


struct nxt_http_stream_s {
    /* NULL when the request has been closed. */
    nxt_http_request_t           *request;
    const nxt_http_stream_ops_t  *ops;

    /* The response buffers that wait for the protocol. */
    nxt_buf_t                    *out;
    nxt_buf_t                    **out_tail;

    nxt_off_t                    body_bytes_sent;
    /* The stored body bytes that are not reported by body_taken(). */
    size_t                       body_held;
    size_t                       field_section_size;

    /* The parts of "Cookie", until the field section is complete. */
    nxt_http_stream_cookie_t     *cookies;
    nxt_http_stream_cookie_t     **cookies_tail;
    size_t                       cookies_size;

    nxt_str_t                    authority;
    nxt_str_t                    method;
    nxt_str_t                    path;
    nxt_str_t                    args;

    /* The error to answer when the field section is complete. */
    nxt_http_status_t            status:16;
    /* The error to answer when the request asks for its body. */
    nxt_http_status_t            body_status:16;

    uint8_t                      fields_done;  /* 1 bit */
    uint8_t                      end_stream;   /* 1 bit */
    uint8_t                      body_wanted;  /* 1 bit */
    uint8_t                      eof;          /* 1 bit */
    uint8_t                      failed;       /* 1 bit */
};


typedef struct {
    u_char                       *name;
    u_char                       *value;
    size_t                       name_length;
    size_t                       value_length;
} nxt_http_stream_field_t;


/* RFC 9113, 6.5.2 and RFC 9114, 4.2.2: a field counts 32 bytes more. */
#define NXT_HTTP_STREAM_FIELD_OVERHEAD  32


nxt_int_t nxt_http_stream_init(nxt_task_t *task);

/* Creates the request of a new stream. */
NXT_HTTP_API nxt_int_t nxt_http_stream_open(nxt_conn_t *c, nxt_http_stream_t *s,
    const nxt_http_stream_ops_t *ops, nxt_http_protocol_t protocol,
    const nxt_str_t *version);

/*
 * Adds a decoded field or a pseudo field to the request.  The data are
 * copied.  Returns NXT_DECLINED for a malformed request: the protocol must
 * reset the stream.
 */
NXT_HTTP_API nxt_int_t nxt_http_stream_field_add(nxt_http_stream_t *s,
    const u_char *name, size_t name_length, const u_char *value,
    size_t value_length);

/*
 * The field section is complete: the request goes to the router.  Set
 * end_stream before the call if the request has no body.
 */
NXT_HTTP_API void nxt_http_stream_fields_done(nxt_http_stream_t *s);

NXT_HTTP_API void nxt_http_stream_body_add(nxt_http_stream_t *s,
    const u_char *data, size_t size);
NXT_HTTP_API void nxt_http_stream_body_done(nxt_http_stream_t *s);

/* The client or the connection is gone: ends the request with an error. */
NXT_HTTP_API void nxt_http_stream_fail(nxt_task_t *task, nxt_http_stream_t *s);

/* Reports the held body bytes when the protocol frees the stream. */
NXT_HTTP_API void nxt_http_stream_body_release(nxt_task_t *task,
    nxt_http_stream_t *s);

/*
 * The response fields to encode: ":status", then the other fields with names
 * in lower case and without the fields that belong to an HTTP/1 connection.
 * Returns NULL if there is no memory.
 */
NXT_HTTP_API nxt_http_stream_field_t *nxt_http_stream_resp_fields(
    nxt_http_request_t *r, nxt_uint_t *count);

NXT_HTTP_API void nxt_http_stream_out_add(nxt_http_stream_t *s, nxt_buf_t *out);
NXT_HTTP_API void nxt_http_stream_out_drain(nxt_task_t *task,
    nxt_http_stream_t *s);

/*
 * Copies up to "size" bytes of the response and returns their number.  Sets
 * "eof" with the last byte.  0 without "eof" means that the protocol must
 * wait for the next nxt_http_stream_out_add().
 */
NXT_HTTP_API size_t nxt_http_stream_read(nxt_task_t *task, nxt_http_stream_t *s,
    u_char *buf, size_t size);

/* The members of nxt_http_proto_table_t that need nothing of the protocol. */
NXT_HTTP_API void nxt_http_stream_body_read(nxt_task_t *task,
    nxt_http_request_t *r);
NXT_HTTP_API nxt_off_t nxt_http_stream_body_bytes_sent(nxt_task_t *task,
    nxt_http_proto_t proto);
NXT_HTTP_API nxt_int_t nxt_http_stream_resp_connection(nxt_task_t *task,
    nxt_http_proto_t proto);
NXT_HTTP_API nxt_bool_t nxt_http_stream_resp_chunked(nxt_task_t *task,
    nxt_http_proto_t proto);


#endif /* _NXT_HTTP_STREAM_H_INCLUDED_ */
