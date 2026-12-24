
/*
 * Copyright (C) NGINX, Inc.
 * Copyright (C) Valentin V. Bartenev
 */

#ifndef _NXT_HTTP_FIELDS_H_INCLUDED_
#define _NXT_HTTP_FIELDS_H_INCLUDED_


typedef struct nxt_http_field_s          nxt_http_field_t;
typedef struct nxt_http_fields_hash_s    nxt_http_fields_hash_t;


struct nxt_http_field_s {
    uint16_t                  hash;
    uint8_t                   skip:1;
    uint8_t                   hopbyhop:1;
    /*
     * Only nxt_router_prepare_msg() uses it: it marks a request line that
     * it joins to an earlier line of the same name, and it clears the mark
     * before it returns.
     */
    uint8_t                   merged:1;
    uint8_t                   name_length;
    uint32_t                  value_length;
    u_char                    *name;
    u_char                    *value;
};


typedef nxt_int_t (*nxt_http_field_handler_t)(void *ctx,
                                              nxt_http_field_t *field,
                                              uintptr_t data);


typedef struct {
    nxt_str_t                 name;
    nxt_http_field_handler_t  handler;
    uintptr_t                 data;
} nxt_http_field_proc_t;


#define NXT_HTTP_FIELD_HASH_INIT        159406U
#define nxt_http_field_hash_char(h, c)  (((h) << 4) + (h) + (c))
#define nxt_http_field_hash_end(h)      (((h) >> 16) ^ (h))


typedef struct {
    nxt_http_field_t          *inline_fields;
    uint8_t                   num_inline_fields;
    uint8_t                   inline_index;
    nxt_list_t                *fields;
    nxt_list_part_t           *part;
    uintptr_t                 elt;
} nxt_http_fields_iter_t;


nxt_inline nxt_http_field_t *
nxt_http_fields_first(nxt_http_fields_iter_t *iter,
    nxt_http_field_t *inline_fields, uint8_t num_inline_fields,
    nxt_list_t *fields)
{
    iter->inline_fields = inline_fields;
    iter->num_inline_fields = num_inline_fields;
    iter->inline_index = 0;
    iter->fields = fields;
    iter->part = (fields != NULL) ? nxt_list_part(fields) : NULL;
    iter->elt = 0;

    if (iter->inline_index < iter->num_inline_fields) {
        return &iter->inline_fields[iter->inline_index++];
    }

    while (iter->part != NULL) {
        if (iter->part->nelts > 0) {
            iter->elt = 1;
            return (nxt_http_field_t *) nxt_list_data(iter->part);
        }

        iter->part = iter->part->next;
    }

    return NULL;
}


nxt_inline nxt_http_field_t *
nxt_http_fields_next(nxt_http_fields_iter_t *iter)
{
    nxt_http_field_t  *f;

    if (iter->inline_index < iter->num_inline_fields) {
        return &iter->inline_fields[iter->inline_index++];
    }

    while (iter->part != NULL) {
        if (iter->elt < iter->part->nelts) {
            f = (nxt_http_field_t *) nxt_list_data(iter->part) + iter->elt;
            iter->elt++;
            return f;
        }

        iter->part = iter->part->next;
        iter->elt = 0;
    }

    return NULL;
}


/*
 * Iterate the inline array then the spill list.
 *
 * NOTE: unlike nxt_list_each(), which nests a per-part loop inside a per-list
 * loop, this is a single flat loop -- so "break" leaves the iteration entirely
 * rather than only the current part and resuming at the next one.  "continue"
 * and "return" behave the same in both.  When converting a remaining
 * nxt_list_each() over a field store, re-check any "break" in its body.
 */
#define nxt_http_fields_each(field, inline_fields, num_inline_fields, fields) \
    do {                                                                      \
        nxt_http_fields_iter_t  _iter;                                        \
        for (field = nxt_http_fields_first(&_iter,                            \
                                            (nxt_http_field_t *) (inline_fields),\
                                            num_inline_fields, fields);       \
             field != NULL;                                                   \
             field = nxt_http_fields_next(&_iter))                            \
        {

#define nxt_http_fields_loop                                                  \
        }                                                                     \
    } while (0)


NXT_HTTP_API nxt_int_t nxt_http_fields_hash(nxt_lvlhsh_t *hash,
    nxt_http_field_proc_t items[], nxt_uint_t count);
nxt_uint_t nxt_http_fields_hash_collisions(nxt_lvlhsh_t *hash,
    nxt_http_field_proc_t items[], nxt_uint_t count, nxt_bool_t level);
NXT_HTTP_API nxt_int_t nxt_http_fields_process(nxt_http_field_t *inline_fields,
    uint8_t num_inline_fields, nxt_list_t *fields, nxt_lvlhsh_t *hash,
    void *ctx);

extern const nxt_lvlhsh_proto_t  nxt_http_fields_hash_proto;

nxt_inline nxt_int_t
nxt_http_field_process(nxt_http_field_t *field, nxt_lvlhsh_t *hash, void *ctx)
{
    nxt_lvlhsh_query_t     lhq;
    nxt_http_field_proc_t  *proc;

    lhq.proto = &nxt_http_fields_hash_proto;

    lhq.key_hash = field->hash;
    lhq.key.length = field->name_length;
    lhq.key.start = field->name;

    if (nxt_lvlhsh_find(hash, &lhq) != NXT_OK) {
        return NXT_OK;
    }

    proc = lhq.value;

    return proc->handler(ctx, field, proc->data);
}


#endif /* _NXT_HTTP_FIELDS_H_INCLUDED_ */
