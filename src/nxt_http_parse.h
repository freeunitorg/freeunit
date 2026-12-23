
/*
 * Copyright (C) NGINX, Inc.
 * Copyright (C) Valentin V. Bartenev
 */

#ifndef _NXT_HTTP_PARSER_H_INCLUDED_
#define _NXT_HTTP_PARSER_H_INCLUDED_

#include <nxt_http_fields.h>


typedef enum {
    NXT_HTTP_PARSE_INVALID = 1,
    NXT_HTTP_PARSE_UNSUPPORTED_VERSION,
    NXT_HTTP_PARSE_TOO_LARGE_FIELD,
} nxt_http_parse_error_t;


typedef struct nxt_http_request_parse_s  nxt_http_request_parse_t;


typedef union {
    u_char                    str[8] NXT_NONSTRING;
    uint64_t                  ui64;

    struct {
        u_char                prefix[5];
        u_char                major;
        u_char                point;
        u_char                minor;
    } s;
} nxt_http_ver_t;


struct nxt_http_request_parse_s {
    nxt_int_t                 (*handler)(nxt_http_request_parse_t *rp,
                                         u_char **pos, const u_char *end);

    nxt_str_t                 method;

    u_char                    *target_start;
    u_char                    *target_end;
    u_char                    *request_line_end;

    nxt_str_t                 path;
    nxt_str_t                 args;

    nxt_http_ver_t            version;

    nxt_http_field_t          inline_fields[16];

    nxt_list_t                *fields;
    nxt_mp_t                  *mem_pool;

    nxt_str_t                 field_name;
    nxt_str_t                 field_value;

    uint32_t                  field_hash;

    uint8_t                   skip_field;             /* 1 bit */
    uint8_t                   discard_unsafe_fields;  /* 1 bit */
    /* check the fields, but do not store them */
    uint8_t                   discard_fields;         /* 1 bit */

    /* target with "/." */
    uint8_t                   complex_target;         /* 1 bit */
    /* target with "%" */
    uint8_t                   quoted_target;          /* 1 bit */
    /* Preserve encoded '/' (%2F) and '%' (%25). */
    uint8_t                   encoded_slashes;        /* 1 bit */

    /*
     * After the flags, not in front of "fields": a byte there leaves seven
     * bytes of padding.
     */
    uint8_t                   num_inline_fields;
};


typedef struct {
    nxt_mp_t                  *mem_pool;
    uint64_t                  chunk_size;
    uint8_t                   state;
    uint8_t                   last;         /* 1 bit */
    uint8_t                   trailer;      /* 1 bit */
    uint8_t                   chunk_error;  /* 1 bit */
    uint8_t                   error;        /* 1 bit */
    /*
     * The caller owns the input buffers and consumes the returned slice chain
     * synchronously without running slice completion handlers, so
     * nxt_http_chunk_parse() must neither retain mem_pool/input buffers per
     * slice nor schedule input buffer completion handlers.  Set by the request
     * path and unit tests; left zero by the proxy response path.
     */
    uint8_t                   retain_buffers;  /* 1 bit */
} nxt_http_chunk_parse_t;


nxt_int_t nxt_http_parse_request_init(nxt_http_request_parse_t *rp,
    nxt_mp_t *mp);
nxt_int_t nxt_http_parse_request(nxt_http_request_parse_t *rp,
    nxt_buf_mem_t *b);
nxt_int_t nxt_http_parse_fields(nxt_http_request_parse_t *rp,
    nxt_buf_mem_t *b);

nxt_int_t nxt_http_parse_complex_target(nxt_http_request_parse_t *rp);
nxt_buf_t *nxt_http_chunk_parse(nxt_task_t *task, nxt_http_chunk_parse_t *hcp,
    nxt_buf_t *in);


#endif /* _NXT_HTTP_PARSER_H_INCLUDED_ */
