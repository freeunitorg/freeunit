
/*
 * Copyright (C) NGINX, Inc.
 */

#ifndef _NXT_TSTR_H_INCLUDED_
#define _NXT_TSTR_H_INCLUDED_


#include <nxt_js.h>

typedef struct nxt_tstr_s        nxt_tstr_t;
typedef struct nxt_tstr_query_s  nxt_tstr_query_t;


struct nxt_tstr_state_s {
    nxt_mp_t            *pool;
    nxt_array_t         *var_refs;
#if (NXT_HAVE_NJS)
    nxt_js_conf_t       *jcf;
#endif
    uint8_t             test;  /* 1 bit */
};


typedef struct {
    nxt_var_cache_t     var;
#if (NXT_HAVE_NJS)
    nxt_js_cache_t      js;
#endif
} nxt_tstr_cache_t;


typedef enum {
    NXT_TSTR_STRZ       = 1 << 0,
    NXT_TSTR_LOGGING    = 1 << 1,
    NXT_TSTR_NEWLINE    = 1 << 2,
    /*
     * Escape what a variable expands to, leaving the template around it as
     * the operator wrote it.  The access log's string format sets this: its
     * values come from the client, and a raw newline in one of them ends the
     * record and starts a line the client chose.
     */
    NXT_TSTR_ESCAPE     = 1 << 3,
    /*
     * The result is read as an encoded URI, as "rewrite" does.  Write what a
     * variable expands to percent-encoded, so that the decode of the result
     * gives the value back unchanged.  A variable that holds encoded URI text
     * ($request_uri) is copied as it is.
     */
    NXT_TSTR_URI_ENCODE = 1 << 4,
} nxt_tstr_flags_t;


typedef struct {
    nxt_tstr_t          *expr;
    uint8_t             negate;  /* 1 bit */
} nxt_tstr_cond_t;


nxt_tstr_state_t *nxt_tstr_state_new(nxt_mp_t *mp, nxt_bool_t test);
NXT_HTTP_API nxt_tstr_t *nxt_tstr_compile(nxt_tstr_state_t *state,
    const nxt_str_t *str, nxt_tstr_flags_t flags);
nxt_int_t nxt_tstr_test(nxt_tstr_state_t *state, nxt_str_t *str, u_char *error);
nxt_int_t nxt_tstr_state_done(nxt_tstr_state_t *state, u_char *error);
void nxt_tstr_state_release(nxt_tstr_state_t *state);
nxt_int_t nxt_tstr_cond_compile(nxt_tstr_state_t *state, nxt_str_t *str,
    nxt_tstr_cond_t *cond);

NXT_HTTP_API nxt_bool_t nxt_tstr_is_const(nxt_tstr_t *tstr);
NXT_HTTP_API void nxt_tstr_str(nxt_tstr_t *tstr, nxt_str_t *str);

NXT_HTTP_API nxt_int_t nxt_tstr_query_init(nxt_tstr_query_t **query_p,
    nxt_tstr_state_t *state, nxt_tstr_cache_t *cache, void *ctx,
    nxt_mp_t *mp);
NXT_HTTP_API nxt_int_t nxt_tstr_query(nxt_task_t *task,
    nxt_tstr_query_t *query, nxt_tstr_t *tstr, nxt_str_t *val);
void nxt_tstr_query_release(nxt_tstr_query_t *query);


#define nxt_tstr_is_js(str)                                         \
    nxt_strchr_start(str, '`')


nxt_inline nxt_bool_t
nxt_is_tstr(nxt_str_t *str)
{
    u_char  *p;

    /* memchr() declares its pointer non-null; an empty string has none. */
    if (str->length == 0) {
        return 0;
    }

    p = memchr(str->start, '`', str->length);
    if (p != NULL) {
        return 1;
    }

    p = memchr(str->start, '$', str->length);
    if (p != NULL) {
        return 1;
    }

    return 0;
}


#endif /* _NXT_TSTR_H_INCLUDED_ */
