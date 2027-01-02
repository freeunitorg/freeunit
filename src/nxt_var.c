
/*
 * Copyright (C) NGINX, Inc.
 */

#include <nxt_main.h>
#include <nxt_checked.h>


struct nxt_var_s {
    size_t              length;
    nxt_uint_t          vars;
    u_char              data[];

/*
    nxt_var_sub_t       subs[vars];
    u_char              raw[length];
*/
};


typedef struct {
    uint32_t            index;
    uint32_t            length;
    uint32_t            position;
} nxt_var_sub_t;


struct nxt_var_query_s {
    nxt_mp_t            *pool;

    nxt_var_cache_t     cache;

    void                *ctx;
    void                *data;
};


#define nxt_var_subs(var)  ((nxt_var_sub_t *) (var)->data)

#define nxt_var_raw_start(var)                                                \
    ((var)->data + (var)->vars * sizeof(nxt_var_sub_t))

#define NXT_VAR_ONES   ((uint64_t) 0x0101010101010101ULL)
#define NXT_VAR_HIGH   ((uint64_t) 0x8080808080808080ULL)


static nxt_int_t nxt_var_hash_test(nxt_lvlhsh_query_t *lhq, void *data);
static nxt_var_decl_t *nxt_var_hash_find(nxt_str_t *name);

static nxt_var_ref_t *nxt_var_ref_get(nxt_tstr_state_t *state, nxt_str_t *name,
    nxt_mp_t *mp);

static nxt_int_t nxt_var_cache_test(nxt_lvlhsh_query_t *lhq, void *data);
static nxt_str_t *nxt_var_cache_value(nxt_task_t *task, nxt_tstr_state_t *state,
    nxt_var_cache_t *cache, nxt_var_ref_t *ref, void *ctx);

u_char *nxt_var_next_part(u_char *start, u_char *end, nxt_str_t *part);


static const nxt_lvlhsh_proto_t  nxt_var_hash_proto  nxt_aligned(64) = {
    NXT_LVLHSH_DEFAULT,
    nxt_var_hash_test,
    nxt_lvlhsh_alloc,
    nxt_lvlhsh_free,
};

static const nxt_lvlhsh_proto_t  nxt_var_cache_proto  nxt_aligned(64) = {
    NXT_LVLHSH_DEFAULT,
    nxt_var_cache_test,
    nxt_mp_lvlhsh_alloc,
    nxt_mp_lvlhsh_free,
};


static nxt_lvlhsh_t       nxt_var_hash;


static nxt_int_t
nxt_var_hash_test(nxt_lvlhsh_query_t *lhq, void *data)
{
    nxt_var_decl_t  *decl;

    decl = data;

    return nxt_strstr_eq(&lhq->key, &decl->name) ? NXT_OK : NXT_DECLINED;
}


static nxt_var_decl_t *
nxt_var_hash_find(nxt_str_t *name)
{
    nxt_lvlhsh_query_t  lhq;

    lhq.key_hash = nxt_djb_hash(name->start, name->length);
    lhq.key = *name;
    lhq.proto = &nxt_var_hash_proto;

    if (nxt_lvlhsh_find(&nxt_var_hash, &lhq) != NXT_OK) {
        return NULL;
    }

    return lhq.value;
}


static nxt_var_ref_t *
nxt_var_ref_get(nxt_tstr_state_t *state, nxt_str_t *name, nxt_mp_t *mp)
{
    nxt_int_t       ret;
    nxt_uint_t      i;
    nxt_var_ref_t   *ref;
    nxt_var_decl_t  *decl;

    ref = state->var_refs->elts;

    for (i = 0; i < state->var_refs->nelts; i++) {

        if (nxt_strstr_eq(ref[i].name, name)) {
            return &ref[i];
        }
    }

    if (mp != NULL) {
        ref = nxt_mp_alloc(mp, sizeof(nxt_var_ref_t));
        if (nxt_slow_path(ref == NULL)) {
            return NULL;
        }

    } else {
        ref = nxt_array_add(state->var_refs);
        if (nxt_slow_path(ref == NULL)) {
            return NULL;
        }

        ref->index = state->var_refs->nelts - 1;

        mp = state->pool;
    }

    ref->uri_encoded = 0;

    decl = nxt_var_hash_find(name);

    if (decl != NULL) {
        ref->handler = decl->handler;
        ref->cacheable = (mp == state->pool) ? decl->cacheable : 0;
        ref->uri_encoded = decl->uri_encoded;

        goto done;
    }

    ret = nxt_http_unknown_var_ref(mp, ref, name);
    if (nxt_slow_path(ret != NXT_OK)) {
        return NULL;
    }

    if (mp != state->pool) {
        /* A run-time reference has no index, which is the cache key. */
        ref->cacheable = 0;
    }

done:

    ref->name = nxt_str_dup(mp, NULL, name);
    if (nxt_slow_path(ref->name == NULL)) {
        return NULL;
    }

    return ref;
}


nxt_var_field_t *
nxt_var_field_new(nxt_mp_t *mp, nxt_str_t *name, uint32_t hash)
{
    nxt_str_t        *str;
    nxt_var_field_t  *field;

    field = nxt_mp_alloc(mp, sizeof(nxt_var_field_t));
    if (nxt_slow_path(field == NULL)) {
        return NULL;
    }

    str = nxt_str_dup(mp, &field->name, name);
    if (nxt_slow_path(str == NULL)) {
        return NULL;
    }

    field->hash = hash;

    return field;
}


static nxt_int_t
nxt_var_cache_test(nxt_lvlhsh_query_t *lhq, void *data)
{
    return NXT_OK;
}


static nxt_str_t *
nxt_var_cache_value(nxt_task_t *task, nxt_tstr_state_t *state,
    nxt_var_cache_t *cache, nxt_var_ref_t *ref, void *ctx)
{
    nxt_int_t           ret;
    nxt_str_t           *value;
    nxt_lvlhsh_query_t  lhq;

    value = cache->spare;

    if (value == NULL) {
        if (cache->num_inline_values < nxt_nitems(cache->inline_values)) {
            value = &cache->inline_values[cache->num_inline_values++];
            nxt_memzero(value, sizeof(nxt_str_t));

        } else {
            value = nxt_mp_zget(cache->pool, sizeof(nxt_str_t));
            if (nxt_slow_path(value == NULL)) {
                return NULL;
            }
        }

        cache->spare = value;
    }

    if (!ref->cacheable) {
        goto not_cached;
    }

    lhq.key_hash = nxt_murmur_hash2_uint32(&ref->index);
    lhq.replace = 0;
    lhq.key.length = sizeof(uint32_t);
    lhq.key.start = (u_char *) &ref->index;
    lhq.value = value;
    lhq.proto = &nxt_var_cache_proto;
    lhq.pool = cache->pool;

    ret = nxt_lvlhsh_insert(&cache->hash, &lhq);
    if (nxt_slow_path(ret == NXT_ERROR)) {
        return NULL;
    }

    if (ret == NXT_DECLINED) {
        return lhq.value;
    }

not_cached:

    ret = ref->handler(task, value, ctx, ref->data);
    if (nxt_slow_path(ret != NXT_OK)) {
        return NULL;
    }

    cache->spare = NULL;

    return value;
}


nxt_int_t
nxt_var_register(nxt_var_decl_t *decl, size_t n)
{
    nxt_uint_t          i;
    nxt_lvlhsh_query_t  lhq;

    lhq.replace = 0;
    lhq.proto = &nxt_var_hash_proto;

    for (i = 0; i < n; i++) {
        lhq.key = decl[i].name;
        lhq.key_hash = nxt_djb_hash(lhq.key.start, lhq.key.length);
        lhq.value = &decl[i];

        if (nxt_slow_path(nxt_lvlhsh_insert(&nxt_var_hash, &lhq) != NXT_OK)) {
            return NXT_ERROR;
        }
    }

    return NXT_OK;
}


nxt_var_t *
nxt_var_compile(nxt_tstr_state_t *state, nxt_str_t *str)
{
    u_char         *p, *end, *next, *src;
    size_t         size;
    nxt_var_t      *var;
    nxt_str_t      part;
    nxt_uint_t     n;
    nxt_var_sub_t  *subs;
    nxt_var_ref_t  *ref;

    n = 0;

    p = str->start;
    end = p + str->length;

    while (p < end) {
        p = nxt_var_next_part(p, end, &part);
        if (nxt_slow_path(p == NULL)) {
            return NULL;
        }

        if (part.start != NULL) {
            n++;
        }
    }

    size = sizeof(nxt_var_t) + n * sizeof(nxt_var_sub_t) + str->length;

    var = nxt_mp_get(state->pool, size);
    if (nxt_slow_path(var == NULL)) {
        return NULL;
    }

    var->length = str->length;
    var->vars = n;

    subs = nxt_var_subs(var);
    src = nxt_var_raw_start(var);

    nxt_memcpy(src, str->start, str->length);

    n = 0;
    p = str->start;

    while (p < end) {
        next = nxt_var_next_part(p, end, &part);

        if (part.start != NULL) {
            ref = nxt_var_ref_get(state, &part, NULL);
            if (nxt_slow_path(ref == NULL)) {
                return NULL;
            }

            subs[n].index = ref->index;
            subs[n].length = next - p;
            subs[n].position = p - str->start;

            n++;
        }

        p = next;
    }

    return var;
}


nxt_int_t
nxt_var_test(nxt_tstr_state_t *state, nxt_str_t *str, u_char *error)
{
    u_char         *p, *end, *next;
    nxt_str_t      part;
    nxt_var_ref_t  *ref;

    p = str->start;
    end = p + str->length;

    while (p < end) {
        next = nxt_var_next_part(p, end, &part);

        if (next == NULL) {
            nxt_sprintf(error, error + NXT_MAX_ERROR_STR,
                        "Invalid variable at position %uz%Z", p - str->start);

            return NXT_ERROR;
        }

        if (part.start != NULL) {
            ref = nxt_var_ref_get(state, &part, NULL);

            if (ref == NULL) {
                /* nxt_sprintf() drops a "%Z" that does not fit. */
                p = nxt_sprintf(error, error + NXT_MAX_ERROR_STR - 1,
                                "Unknown variable \"%V\"", &part);
                *p = '\0';

                return NXT_ERROR;
            }
        }

        p = next;
    }

    return NXT_OK;
}


u_char *
nxt_var_next_part(u_char *start, u_char *end, nxt_str_t *part)
{
    size_t      length;
    u_char      *p, ch, c;
    nxt_bool_t  bracket;

    p = memchr(start, '$', end - start);

    if (p == start) {
        p++;

        if (p == end) {
            return NULL;
        }

        if (*p == '{') {
            bracket = 1;

            if (end - p < 2) {
                return NULL;
            }

            p++;

        } else {
            bracket = 0;
        }

        length = 0;
        start = p;

        while (p < end) {
            ch = *p;

            c = (u_char) (ch | 0x20);

            if ((c >= 'a' && c <= 'z') || ch == '_') {
                p++;
                length++;
                continue;
            }

            if (bracket && ch == '}') {
                p++;
                bracket = 0;
            }

            break;
        }

        if (bracket || length == 0) {
            return NULL;
        }

        part->length = length;
        part->start = start;

    } else {
        if (p == NULL) {
            p = end;
        }

        nxt_str_null(part);
    }

    return p;
}


/*
 * Escape one byte of a variable's value the way nginx's access log does
 * (ngx_http_log_escape()): the quote, the backslash and everything outside
 * printable ASCII become "\xHH".  nginx has one emit path and no short forms
 * such as "\\\"", so a reader that already unescapes an nginx log reads this
 * one correctly; emitting "\\\"" here would make such a reader see a literal
 * backslash followed by a field-terminating quote.
 *
 * The high half is escaped too, not only the control characters.  A reader
 * that decodes the log as UTF-8 and splits it on Unicode line breaks treats
 * U+0085, U+2028 and U+2029 as terminators, so a raw 0xC2 0x85 in a value
 * would end a record just as a raw newline does.
 */

nxt_inline nxt_bool_t
nxt_var_escaped(u_char c)
{
    return c < 0x20 || c >= 0x7F || c == '"' || c == '\\';
}


/*
 * nxt_var_escape_word() is true if one of eight bytes is a byte that
 * nxt_var_escaped() escapes.  Each term sets the high bit of such a byte:
 * "w + 1" of a byte from 0x7F to 0xFE, "w - 0x20" of a byte below 0x20 or
 * from 0xA0 to 0xFF, and "(w ^ c) - 1" of a byte equal to c.  A term may set
 * the high bit of another byte too, but only of a byte to escape anyway, or,
 * by a carry or a borrow, of the byte after one; so the test is zero for a
 * word with no byte to escape and non-zero for a word with one.  It does not
 * depend on the byte order.
 *
 * The escape functions test each block of eight bytes once.  A clean block,
 * the common case, is passed or copied whole; a block with a byte to escape
 * goes through the byte loop, so a value with many such bytes costs about
 * what the plain byte loop costs.
 */

nxt_inline nxt_bool_t
nxt_var_escape_word(const u_char *p)
{
    uint64_t  w;

    nxt_memcpy(&w, p, 8);

    return (((w + NXT_VAR_ONES)
             | (w - NXT_VAR_ONES * 0x20)
             | ((w ^ NXT_VAR_ONES * '"') - NXT_VAR_ONES)
             | ((w ^ NXT_VAR_ONES * '\\') - NXT_VAR_ONES))
            & NXT_VAR_HIGH) != 0;
}


size_t
nxt_var_escape_length(const u_char *p, size_t length)
{
    size_t  size, i, stop;

    size = length;
    i = 0;

    while (i < length) {

        if (length - i >= 8) {
            stop = i + 8;

            if (!nxt_var_escape_word(&p[i])) {
                i = stop;
                continue;
            }

        } else {
            stop = length;
        }

        while (i < stop) {
            if (nxt_var_escaped(p[i++])) {
                /* One byte becomes the four of "\xHH". */
                size += 3;
            }
        }
    }

    return size;
}


u_char *
nxt_var_escape(u_char *dst, const u_char *src, size_t length)
{
    u_char  c;
    size_t  i, stop;

    static const u_char  hex[] = "0123456789ABCDEF";

    i = 0;

    while (i < length) {

        if (length - i >= 8) {
            stop = i + 8;

            if (!nxt_var_escape_word(&src[i])) {
                dst = nxt_cpymem(dst, &src[i], 8);
                i = stop;
                continue;
            }

        } else {
            stop = length;
        }

        while (i < stop) {
            c = src[i++];

            if (!nxt_var_escaped(c)) {
                *dst++ = c;
                continue;
            }

            *dst++ = '\\';
            *dst++ = 'x';
            *dst++ = hex[c >> 4];
            *dst++ = hex[c & 0xf];
        }
    }

    return dst;
}


nxt_int_t
nxt_var_interpreter(nxt_task_t *task, nxt_tstr_state_t *state,
    nxt_var_cache_t *cache, nxt_var_t *var, nxt_str_t *str, void *ctx,
    nxt_uint_t flags)
{
    u_char         *p, *src;
    size_t         length, size, escaped, last, next;
    uint32_t       index;
    nxt_str_t      *value, **part;
    nxt_uint_t     i;
    nxt_array_t    parts;
    nxt_var_ref_t  *ref;
    nxt_var_sub_t  *subs;

    nxt_memzero(&parts, sizeof(nxt_array_t));
    nxt_array_init(&parts, cache->pool, sizeof(nxt_str_t *));

    ref = state->var_refs->elts;
    subs = nxt_var_subs(var);

    length = var->length;
    escaped = 0;

    for (i = 0; i < var->vars; i++) {
        index = subs[i].index;
        value = nxt_var_cache_value(task, state, cache, &ref[index], ctx);
        if (nxt_slow_path(value == NULL)) {
            return NXT_ERROR;
        }

        part = nxt_array_add(&parts);
        if (nxt_slow_path(part == NULL)) {
            return NXT_ERROR;
        }

        *part = value;

        length -= subs[i].length;

        if (flags & NXT_VAR_ESCAPE) {
            size = nxt_var_escape_length(value->start, value->length);
            escaped += size - value->length;
            length += size;

        } else if ((flags & NXT_VAR_URI_ENCODE)
                   && !ref[index].uri_encoded
                   && value->length > 0)
        {
            /* Each byte to encode becomes three: "%" and two hex digits. */
            size = nxt_encode_uri(NULL, value->start, value->length);

            if (nxt_slow_path(nxt_size_mul(size, 2, &size)
                              || nxt_size_add(escaped, size, &escaped)
                              || nxt_size_add(length, value->length, &length)
                              || nxt_size_add(length, size, &length)))
            {
                return NXT_ERROR;
            }

        } else {
            length += value->length;
        }

        if ((flags & NXT_VAR_LOGGING) && value->start == NULL) {
            length += 1;
        }
    }

    /* No value has a byte to escape, the common case: copy them as they are. */

    if (escaped == 0) {
        flags &= ~(NXT_VAR_ESCAPE | NXT_VAR_URI_ENCODE);
    }

    p = nxt_mp_nget(cache->pool, length);
    if (nxt_slow_path(p == NULL)) {
        return NXT_ERROR;
    }

    str->length = length;
    str->start = p;

    part = parts.elts;
    src = nxt_var_raw_start(var);

    last = 0;

    for (i = 0; i < var->vars; i++) {
        next = subs[i].position;

        if (next != last) {
            p = nxt_cpymem(p, &src[last], next - last);
        }

        if (flags & NXT_VAR_ESCAPE) {
            p = nxt_var_escape(p, part[i]->start, part[i]->length);

        } else if ((flags & NXT_VAR_URI_ENCODE)
                   && !ref[subs[i].index].uri_encoded
                   && part[i]->length > 0)
        {
            p = (u_char *) nxt_encode_uri(p, part[i]->start, part[i]->length);

        } else {
            p = nxt_cpymem(p, part[i]->start, part[i]->length);
        }

        if ((flags & NXT_VAR_LOGGING) && part[i]->start == NULL) {
            *p++ = '-';
        }

        last = next + subs[i].length;
    }

    if (last != var->length) {
        p = nxt_cpymem(p, &src[last], var->length - last);
    }

    /*
     * The pass above and the length computed for nxt_mp_nget() are written by
     * hand and have to agree.  Say so, rather than letting them drift apart
     * quietly: what a variable expands to is escaped in one of them.
     */
    nxt_assert(p == str->start + str->length);

    return NXT_OK;
}


nxt_str_t *
nxt_var_get(nxt_task_t *task, nxt_tstr_state_t *state, nxt_var_cache_t *cache,
    nxt_str_t *name, void *ctx)
{
    nxt_var_ref_t  *ref;

    ref = nxt_var_ref_get(state, name, cache->pool);
    if (nxt_slow_path(ref == NULL)) {
        return NULL;
    }

    return nxt_var_cache_value(task, state, cache, ref, ctx);
}
