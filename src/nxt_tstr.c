
/*
 * Copyright (C) NGINX, Inc.
 */

#include <nxt_main.h>
#include <nxt_checked.h>


typedef enum {
    NXT_TSTR_CONST = 0,
    NXT_TSTR_VAR,
#if (NXT_HAVE_NJS)
    NXT_TSTR_JS,
#endif
} nxt_tstr_type_t;


struct nxt_tstr_s {
    nxt_str_t           str;

    union {
        nxt_var_t       *var;
#if (NXT_HAVE_NJS)
        nxt_js_t        *js;
#endif
    } u;

    nxt_tstr_flags_t    flags;
    nxt_tstr_type_t     type;
};


struct nxt_tstr_query_s {
    nxt_mp_t            *pool;

    nxt_tstr_state_t    *state;
    nxt_tstr_cache_t    *cache;

    void                *ctx;
    void                *data;
};


nxt_tstr_state_t *
nxt_tstr_state_new(nxt_mp_t *mp, nxt_bool_t test)
{
    nxt_tstr_state_t  *state;

    state = nxt_mp_get(mp, sizeof(nxt_tstr_state_t));
    if (nxt_slow_path(state == NULL)) {
        return NULL;
    }

    state->pool = mp;
    state->test = test;

    state->var_refs = nxt_array_create(mp, 4, sizeof(nxt_var_ref_t));
    if (nxt_slow_path(state->var_refs == NULL)) {
        return NULL;
    }

#if (NXT_HAVE_NJS)
    state->jcf = nxt_js_conf_new(mp, test);
    if (nxt_slow_path(state->jcf == NULL)) {
        return NULL;
    }
#endif

    return state;
}


nxt_tstr_t *
nxt_tstr_compile(nxt_tstr_state_t *state, const nxt_str_t *str,
    nxt_tstr_flags_t flags)
{
    u_char      *p;
    nxt_tstr_t  *tstr;
    nxt_bool_t  strz, newline;

    strz = (flags & NXT_TSTR_STRZ) != 0;
    newline = (flags & NXT_TSTR_NEWLINE) != 0;

    tstr = nxt_mp_get(state->pool, sizeof(nxt_tstr_t));
    if (nxt_slow_path(tstr == NULL)) {
        return NULL;
    }

    tstr->str.length = str->length + newline + strz;

    tstr->str.start = nxt_mp_nget(state->pool, tstr->str.length);
    if (nxt_slow_path(tstr->str.start == NULL)) {
        return NULL;
    }

    p = nxt_cpymem(tstr->str.start, str->start, str->length);

    if (newline) {
        *p++ = '\n';
    }

    if (strz) {
        *p = '\0';
    }

    tstr->flags = flags;

    if (nxt_tstr_is_js(str)) {

#if (NXT_HAVE_NJS)

        nxt_str_t  tpl;

        tstr->type = NXT_TSTR_JS;

        nxt_tstr_str(tstr, &tpl);

        tstr->u.js = nxt_js_add_tpl(state->jcf, &tpl);
        if (nxt_slow_path(tstr->u.js == NULL)) {
            return NULL;
        }

#endif

    } else {
        p = memchr(str->start, '$', str->length);

        if (p != NULL) {
            tstr->type = NXT_TSTR_VAR;

            tstr->u.var = nxt_var_compile(state, &tstr->str);
            if (nxt_slow_path(tstr->u.var == NULL)) {
                return NULL;
            }

        } else {
            tstr->type = NXT_TSTR_CONST;
        }
    }

    return tstr;
}


nxt_int_t
nxt_tstr_test(nxt_tstr_state_t *state, nxt_str_t *str, u_char *error)
{
    u_char  *p;

    if (nxt_tstr_is_js(str)) {
#if (NXT_HAVE_NJS)
        return nxt_js_test(state->jcf, str, error);

#else
        nxt_sprintf(error, error + NXT_MAX_ERROR_STR,
                    "Unit is built without support of njs: "
                    "\"--njs\" ./configure option is missing.%Z");
        return NXT_ERROR;
#endif

    } else {
        p = memchr(str->start, '$', str->length);

        if (p != NULL) {
            return nxt_var_test(state, str, error);
        }
    }

    return NXT_OK;
}


nxt_int_t
nxt_tstr_state_done(nxt_tstr_state_t *state, u_char *error)
{
#if (NXT_HAVE_NJS)
    if (!state->test) {
        nxt_int_t  ret;

        ret = nxt_js_compile(state->jcf);
        if (nxt_slow_path(ret != NXT_OK)) {
            return NXT_ERROR;
        }
    }
#endif

     return NXT_OK;
}


void
nxt_tstr_state_release(nxt_tstr_state_t *state)
{
#if (NXT_HAVE_NJS)
    nxt_js_conf_release(state->jcf);
#endif
}


nxt_int_t
nxt_tstr_cond_compile(nxt_tstr_state_t *state, nxt_str_t *str,
    nxt_tstr_cond_t *cond)
{
    if (str->length > 0 && str->start[0] == '!') {
        cond->negate = 1;

        str->start++;
        str->length--;
    }

    cond->expr = nxt_tstr_compile(state, str, 0);
    if (nxt_slow_path(cond->expr == NULL)) {
        return NXT_ERROR;
    }

    return NXT_OK;
}


nxt_bool_t
nxt_tstr_is_const(nxt_tstr_t *tstr)
{
    return (tstr->type == NXT_TSTR_CONST);
}


void
nxt_tstr_str(nxt_tstr_t *tstr, nxt_str_t *str)
{
    *str = tstr->str;

    if (tstr->flags & NXT_TSTR_STRZ) {
        str->length--;
    }
}


nxt_int_t
nxt_tstr_query_init(nxt_tstr_query_t **query_p, nxt_tstr_state_t *state,
    nxt_tstr_cache_t *cache, void *ctx, nxt_mp_t *mp)
{
    nxt_tstr_query_t  *query;

    query = *query_p;

    if (*query_p == NULL) {
        query = nxt_mp_zget(mp, sizeof(nxt_tstr_query_t));
        if (nxt_slow_path(query == NULL)) {
            return NXT_ERROR;
        }
    }

    query->pool = mp;
    query->state = state;
    query->cache = cache;
    query->ctx = ctx;

    *query_p = query;

    return NXT_OK;
}


#if (NXT_HAVE_NJS)

/*
 * The newline and the trailing NUL are added to the result and not to the text
 * of the template: in a template such as "`a` ? `b` : `c`" a suffix would
 * belong to the last operand only.
 */

static nxt_int_t
nxt_tstr_js_suffix(nxt_mp_t *mp, nxt_str_t *val, nxt_tstr_flags_t flags)
{
    u_char  *p, *start;

    start = nxt_mp_nget(mp, val->length + 2);
    if (nxt_slow_path(start == NULL)) {
        return NXT_ERROR;
    }

    p = nxt_cpymem(start, val->start, val->length);

    if (flags & NXT_TSTR_NEWLINE) {
        *p++ = '\n';
    }

    if (flags & NXT_TSTR_STRZ) {
        *p++ = '\0';
    }

    val->start = start;
    val->length = p - start;

    return NXT_OK;
}


/*
 * A JS template produces the whole record, so there is no template text to
 * keep apart from the values -- escape all of it.  The trailing newline is
 * part of that value: nxt_tstr_js_suffix() has appended it, so escaping it
 * too would turn every record into one line.
 */

static nxt_int_t
nxt_tstr_escape(nxt_mp_t *mp, nxt_str_t *val, nxt_bool_t newline)
{
    size_t     length, size;
    u_char     *p;
    nxt_str_t  escaped;

    length = val->length;

    if (newline && length > 0 && val->start[length - 1] == '\n') {
        length--;

    } else {
        newline = 0;
    }

    size = nxt_var_escape_length(val->start, length);

    if (size == length) {
        return NXT_OK;
    }

    escaped.length = size + newline;

    escaped.start = nxt_mp_nget(mp, escaped.length);
    if (nxt_slow_path(escaped.start == NULL)) {
        return NXT_ERROR;
    }

    p = nxt_var_escape(escaped.start, val->start, length);

    if (newline) {
        *p++ = '\n';
    }

    nxt_assert(p == escaped.start + escaped.length);

    *val = escaped;

    return NXT_OK;
}


/*
 * A JS template gives one string, and the literal text of the template cannot
 * be told apart from the values in it.  For a result that is read as an
 * encoded URI, percent-encode all of it: the decode of the result then gives
 * the string back unchanged.  Not for a template with NXT_TSTR_STRZ: its
 * trailing NUL would be encoded too.
 */

static nxt_int_t
nxt_tstr_uri_encode(nxt_mp_t *mp, nxt_str_t *val)
{
    size_t     n, size;
    u_char     *p;
    nxt_str_t  encoded;

    if (val->length == 0) {
        return NXT_OK;
    }

    n = nxt_encode_uri(NULL, val->start, val->length);

    if (n == 0) {
        return NXT_OK;
    }

    /* Each byte to encode becomes three: "%" and two hex digits. */

    if (nxt_slow_path(nxt_size_mul(n, 2, &size)
                      || nxt_size_add(val->length, size, &size)))
    {
        return NXT_ERROR;
    }

    encoded.start = nxt_mp_nget(mp, size);
    if (nxt_slow_path(encoded.start == NULL)) {
        return NXT_ERROR;
    }

    p = (u_char *) nxt_encode_uri(encoded.start, val->start, val->length);

    nxt_assert(p == encoded.start + size);

    encoded.length = p - encoded.start;

    *val = encoded;

    return NXT_OK;
}

#endif


nxt_int_t
nxt_tstr_query(nxt_task_t *task, nxt_tstr_query_t *query, nxt_tstr_t *tstr,
    nxt_str_t *val)
{
    nxt_int_t   ret;
    nxt_uint_t  flags;

    if (nxt_tstr_is_const(tstr)) {
        nxt_tstr_str(tstr, val);
        return NXT_OK;
    }

    if (tstr->type == NXT_TSTR_VAR) {
        flags = 0;

        if (tstr->flags & NXT_TSTR_LOGGING) {
            flags |= NXT_VAR_LOGGING;
        }

        if (tstr->flags & NXT_TSTR_ESCAPE) {
            flags |= NXT_VAR_ESCAPE;
        }

        if (tstr->flags & NXT_TSTR_URI_ENCODE) {
            flags |= NXT_VAR_URI_ENCODE;
        }

        ret = nxt_var_interpreter(task, query->state, &query->cache->var,
                                  tstr->u.var, val, query->ctx, flags);

        if (nxt_slow_path(ret != NXT_OK)) {
            return NXT_ERROR;
        }

    } else {
#if (NXT_HAVE_NJS)
        ret = nxt_js_call(task, query->state->jcf, &query->cache->js,
                          tstr->u.js, val, query->ctx);

        if (nxt_slow_path(ret != NXT_OK)) {
            return NXT_ERROR;
        }

        if (tstr->flags & (NXT_TSTR_NEWLINE | NXT_TSTR_STRZ)) {
            ret = nxt_tstr_js_suffix(query->cache->var.pool, val, tstr->flags);
            if (nxt_slow_path(ret != NXT_OK)) {
                return NXT_ERROR;
            }
        }

        if (tstr->flags & NXT_TSTR_ESCAPE) {
            /*
             * (flags & BIT) != 0, not the masked bit: nxt_bool_t is
             * nxt_uint_t, and nxt_tstr_escape() adds this value to a length.
             * nxt_tstr_compile() normalises the same flag the same way.
             */
            ret = nxt_tstr_escape(query->cache->var.pool, val,
                                  (tstr->flags & NXT_TSTR_NEWLINE) != 0);
            if (nxt_slow_path(ret != NXT_OK)) {
                return NXT_ERROR;
            }
        }

        if (tstr->flags & NXT_TSTR_URI_ENCODE) {
            ret = nxt_tstr_uri_encode(query->cache->var.pool, val);
            if (nxt_slow_path(ret != NXT_OK)) {
                return NXT_ERROR;
            }
        }
#endif
    }

    if (tstr->flags & NXT_TSTR_STRZ) {
        val->length--;
    }

#if (NXT_DEBUG)
    nxt_str_t  str;

    nxt_tstr_str(tstr, &str);

    nxt_debug(task, "tstr query: \"%V\", result: \"%V\"", &str, val);
#endif

    return NXT_OK;
}


void
nxt_tstr_query_release(nxt_tstr_query_t *query)
{
#if (NXT_HAVE_NJS)
    nxt_js_release(&query->cache->js);
#endif
}
