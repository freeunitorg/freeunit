
/*
 * Copyright (C) NGINX, Inc.
 * Copyright (C) Valentin V. Bartenev
 */

#ifndef _NXT_HTTP_TARGET_H_INCLUDED_
#define _NXT_HTTP_TARGET_H_INCLUDED_


typedef struct {
    nxt_mp_t                  *mem_pool;

    /* The encoded target. */
    u_char                    *start;
    u_char                    *end;

    /* The result: "path" is a decoded copy, "args" points to the target. */
    nxt_str_t                 path;
    nxt_str_t                 args;

    /* The path has "%". */
    uint8_t                   quoted;           /* 1 bit */
    /* Preserve encoded '/' (%2F) and '%' (%25). */
    uint8_t                   encoded_slashes;  /* 1 bit */
} nxt_http_target_t;


/*
 * Decodes the path and removes "." and ".." segments, repeated slashes and
 * the fragment.  Returns NXT_DECLINED if the target is not valid.
 */
NXT_HTTP_API nxt_int_t nxt_http_parse_complex_target(nxt_http_target_t *target);


#endif /* _NXT_HTTP_TARGET_H_INCLUDED_ */
