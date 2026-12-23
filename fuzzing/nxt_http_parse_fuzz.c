/*
 * Copyright (C) FreeUnit contributors.
 */

#include <nxt_main.h>
#include <nxt_http_parse.h>

#if defined(__has_feature)
#if __has_feature(address_sanitizer)
#include <sanitizer/asan_interface.h>
#endif
#endif

#ifndef ASAN_POISON_MEMORY_REGION
#define ASAN_POISON_MEMORY_REGION(addr, size)                                 \
    ((void) (addr), (void) (size))
#define ASAN_UNPOISON_MEMORY_REGION(addr, size)                               \
    ((void) (addr), (void) (size))
#endif


/*
 * This target fuzzes the HTTP/1 request parser alone.  It uses only
 * nxt_http_parse.h, so it needs no router and no nxt_h1proto.c, and the
 * parser under test can come from any object that has the functions of
 * nxt_http_parsers[] below.
 *
 * Each input is parsed two times:
 *
 *   - one time complete, in one buffer of the exact size;
 *   - one time a few bytes at a time.  When the buffer is full, the unread
 *     bytes move to a new one, as in nxt_h1p_header_buffer_test().  The bytes
 *     after buf.free are poisoned, so ASan reports a read of bytes that the
 *     parser did not receive yet.
 *
 * The two runs must give the same result.  The complete run is also compared
 * with a small second implementation of the path normalization and of the
 * split into fields, written for this target.  A difference causes an abort.
 *
 * Input layout: byte 0 holds the parser flags, byte 1 seeds the read sizes,
 * the other bytes are the request.
 */


#define KMININPUTLENGTH 3
#define KMAXINPUTLENGTH 4096

#define NXT_PARSE_FUZZ_UNSAFE   0x01    /* discard_unsafe_fields */
#define NXT_PARSE_FUZZ_SLASHES  0x02    /* encoded_slashes */
#define NXT_PARSE_FUZZ_DISCARD  0x04    /* discard_fields */


#define nxt_parse_fuzz_assert(c)                                              \
    do {                                                                      \
        if (!(c)) {                                                           \
            nxt_thread_log_alert("http parse fuzz: line %d: %s",              \
                                 __LINE__, #c);                               \
            abort();                                                          \
        }                                                                     \
    } while (0)


typedef struct {
    const char  *name;
    nxt_int_t   (*init)(nxt_http_request_parse_t *rp, nxt_mp_t *mp);
    nxt_int_t   (*request)(nxt_http_request_parse_t *rp, nxt_buf_mem_t *b);
} nxt_parse_fuzz_parser_t;


typedef struct nxt_parse_fuzz_mem_s  nxt_parse_fuzz_mem_t;

struct nxt_parse_fuzz_mem_s {
    u_char                *start;
    size_t                size;
    nxt_parse_fuzz_mem_t  *next;
};


typedef struct {
    nxt_int_t                 ret;
    size_t                    rest;
    nxt_parse_fuzz_mem_t      *mem;
    nxt_http_request_parse_t  rp;
} nxt_parse_fuzz_result_t;


extern int LLVMFuzzerInitialize(int *argc, char ***argv);
extern int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size);

static void nxt_parse_fuzz_run(const nxt_parse_fuzz_parser_t *parser,
    nxt_mp_t *mp, const u_char *src, size_t size, uint8_t flags,
    uint32_t seed, nxt_parse_fuzz_result_t *res);
static nxt_parse_fuzz_mem_t *nxt_parse_fuzz_mem(nxt_mp_t *mp, size_t size,
    nxt_parse_fuzz_mem_t *next);
static void nxt_parse_fuzz_free(nxt_parse_fuzz_mem_t *mem);
static void nxt_parse_fuzz_compare(nxt_parse_fuzz_result_t *r1,
    nxt_parse_fuzz_result_t *r2);
static void nxt_parse_fuzz_read(u_char *start, size_t length);
static void nxt_parse_fuzz_check_path(nxt_mp_t *mp,
    nxt_http_request_parse_t *rp);
static void nxt_parse_fuzz_check_fields(nxt_http_request_parse_t *rp,
    u_char *end);
static nxt_int_t nxt_parse_fuzz_hex(u_char c);
static uint32_t nxt_parse_fuzz_rand(uint32_t *state);


extern char  **environ;


/*
 * All parsers in this list must give the same result for the same input.  If
 * the server gets a second copy of the parser, add it here.
 */

static const nxt_parse_fuzz_parser_t  nxt_http_parsers[] = {
    { "core", nxt_http_parse_request_init, nxt_http_parse_request },
};


int
LLVMFuzzerInitialize(int *argc, char ***argv)
{
    if (nxt_lib_start("fuzzing", NULL, &environ) != NXT_OK) {
        return NXT_ERROR;
    }

    /* Keep a fuzzing run quiet: nothing below alert is worth printing. */
    nxt_main_log.level = NXT_LOG_ALERT;

    return 0;
}


int
LLVMFuzzerTestOneInput(const uint8_t *data, size_t size)
{
    uint8_t                        flags;
    uint32_t                       seed;
    nxt_mp_t                       *mp;
    nxt_uint_t                     i;
    nxt_parse_fuzz_result_t        whole, other;
    const nxt_parse_fuzz_parser_t  *parser;

    if (size < KMININPUTLENGTH || size > KMAXINPUTLENGTH) {
        return 0;
    }

    flags = data[0];
    seed = (uint32_t) data[1] + 1;

    data += 2;
    size -= 2;

    mp = nxt_mp_create(1024, 128, 256, 32);
    if (mp == NULL) {
        return 0;
    }

    /* A seed of 0 gives the full request in one pass: the reference run. */

    nxt_parse_fuzz_run(&nxt_http_parsers[0], mp, data, size, flags, 0, &whole);

    if (whole.ret == NXT_DONE) {
        nxt_parse_fuzz_check_path(mp, &whole.rp);
        nxt_parse_fuzz_check_fields(&whole.rp,
                                    whole.mem->start + size - whole.rest);
    }

    for (i = 0; i < nxt_nitems(nxt_http_parsers); i++) {
        parser = &nxt_http_parsers[i];

        if (i != 0) {
            nxt_parse_fuzz_run(parser, mp, data, size, flags, 0, &other);
            nxt_parse_fuzz_compare(&whole, &other);
            nxt_parse_fuzz_free(other.mem);
        }

        nxt_parse_fuzz_run(parser, mp, data, size, flags, seed, &other);
        nxt_parse_fuzz_compare(&whole, &other);
        nxt_parse_fuzz_free(other.mem);
    }

    nxt_parse_fuzz_free(whole.mem);

    nxt_mp_destroy(mp);

    return 0;
}


static void
nxt_parse_fuzz_run(const nxt_parse_fuzz_parser_t *parser, nxt_mp_t *mp,
    const u_char *src, size_t size, uint8_t flags, uint32_t seed,
    nxt_parse_fuzz_result_t *res)
{
    size_t                    len, cut, used, done;
    nxt_int_t                 ret;
    nxt_buf_mem_t             bm;
    nxt_parse_fuzz_mem_t      *mem;
    nxt_http_request_parse_t  *rp;

    rp = &res->rp;

    nxt_memzero(rp, sizeof(nxt_http_request_parse_t));

    ret = parser->init(rp, mp);
    nxt_parse_fuzz_assert(ret == NXT_OK);

    rp->discard_unsafe_fields = ((flags & NXT_PARSE_FUZZ_UNSAFE) != 0);
    rp->encoded_slashes = ((flags & NXT_PARSE_FUZZ_SLASHES) != 0);
    rp->discard_fields = ((flags & NXT_PARSE_FUZZ_DISCARD) != 0);

    len = (seed != 0) ? nxt_parse_fuzz_rand(&seed) % 256 + 1 : size;

    mem = nxt_parse_fuzz_mem(mp, len, NULL);

    bm.start = mem->start;
    bm.pos = mem->start;
    bm.free = mem->start;
    bm.end = mem->start + mem->size;

    done = 0;

    for ( ;; ) {
        len = nxt_min(size - done, (size_t) (bm.end - bm.free));

        if (seed != 0) {
            cut = nxt_parse_fuzz_rand(&seed) % 32 + 1;
            len = nxt_min(len, cut);
        }

        ASAN_UNPOISON_MEMORY_REGION(bm.start, bm.end - bm.start);

        nxt_memcpy(bm.free, src + done, len);
        bm.free += len;
        done += len;

        ASAN_POISON_MEMORY_REGION(bm.free, bm.end - bm.free);

        ret = parser->request(rp, &bm);

        nxt_parse_fuzz_assert(bm.pos >= bm.start && bm.pos <= bm.free);

        if (ret != NXT_AGAIN || done == size) {
            break;
        }

        if (bm.free == bm.end) {
            used = bm.free - bm.pos;

            mem = nxt_parse_fuzz_mem(mp, used + nxt_parse_fuzz_rand(&seed) % 256
                                         + 1, mem);

            bm.free = nxt_cpymem(mem->start, bm.pos, used);
            bm.start = mem->start;
            bm.pos = mem->start;
            bm.end = mem->start + mem->size;
        }
    }

    /* The parser has no other results. */
    nxt_parse_fuzz_assert(ret == NXT_DONE || ret == NXT_AGAIN
                          || ret == NXT_HTTP_PARSE_INVALID
                          || ret == NXT_HTTP_PARSE_UNSUPPORTED_VERSION
                          || ret == NXT_HTTP_PARSE_TOO_LARGE_FIELD);

    res->ret = ret;
    res->rest = (bm.free - bm.pos) + (size - done);
    res->mem = mem;

    if (ret != NXT_AGAIN) {
        /* The router uses these after an error too: it logs the request. */
        nxt_parse_fuzz_assert(rp->target_end >= rp->target_start);

        nxt_parse_fuzz_read(rp->method.start, rp->method.length);
        nxt_parse_fuzz_read(rp->target_start,
                            rp->target_end - rp->target_start);
        nxt_parse_fuzz_read(rp->path.start, rp->path.length);
        nxt_parse_fuzz_read(rp->args.start, rp->args.length);
    }
}


static nxt_parse_fuzz_mem_t *
nxt_parse_fuzz_mem(nxt_mp_t *mp, size_t size, nxt_parse_fuzz_mem_t *next)
{
    nxt_parse_fuzz_mem_t  *mem;

    mem = nxt_mp_get(mp, sizeof(nxt_parse_fuzz_mem_t));
    nxt_parse_fuzz_assert(mem != NULL);

    mem->start = nxt_malloc(size);
    nxt_parse_fuzz_assert(mem->start != NULL);

    mem->size = size;
    mem->next = next;

    return mem;
}


static void
nxt_parse_fuzz_free(nxt_parse_fuzz_mem_t *mem)
{
    for (/* void */; mem != NULL; mem = mem->next) {
        ASAN_UNPOISON_MEMORY_REGION(mem->start, mem->size);
        nxt_free(mem->start);
    }
}


static nxt_bool_t
nxt_parse_fuzz_eq(u_char *s1, size_t len1, u_char *s2, size_t len2)
{
    return len1 == len2 && (len1 == 0 || memcmp(s1, s2, len1) == 0);
}


/*
 * A field name longer than 255 bytes that also has a bad byte is refused with
 * 431 if a read ends before that byte, and with 400 if not.  Both refuse the
 * request, so the difference is allowed.
 */

static nxt_int_t
nxt_parse_fuzz_verdict(nxt_int_t ret)
{
    return (ret == NXT_HTTP_PARSE_TOO_LARGE_FIELD) ? NXT_HTTP_PARSE_INVALID
                                                   : ret;
}


static void
nxt_parse_fuzz_compare(nxt_parse_fuzz_result_t *r1, nxt_parse_fuzz_result_t *r2)
{
    nxt_http_field_t          *f1, *f2;
    nxt_http_fields_iter_t    i1, i2;
    nxt_http_request_parse_t  *p1, *p2;

    if (nxt_parse_fuzz_verdict(r1->ret) != nxt_parse_fuzz_verdict(r2->ret)) {
        nxt_thread_log_alert("http parse fuzz: results differ: %i/%i",
                             r1->ret, r2->ret);
        abort();
    }

    if (r1->ret != NXT_DONE) {
        return;
    }

    p1 = &r1->rp;
    p2 = &r2->rp;

    nxt_parse_fuzz_assert(r1->rest == r2->rest);

    nxt_parse_fuzz_assert(nxt_parse_fuzz_eq(p1->method.start,
                                            p1->method.length,
                                            p2->method.start,
                                            p2->method.length));
    nxt_parse_fuzz_assert(nxt_parse_fuzz_eq(p1->target_start,
                                            p1->target_end - p1->target_start,
                                            p2->target_start,
                                            p2->target_end - p2->target_start));
    nxt_parse_fuzz_assert(p1->request_line_end - p1->method.start
                          == p2->request_line_end - p2->method.start);
    nxt_parse_fuzz_assert(nxt_parse_fuzz_eq(p1->path.start, p1->path.length,
                                            p2->path.start, p2->path.length));
    nxt_parse_fuzz_assert((p1->args.start == NULL) == (p2->args.start == NULL));
    nxt_parse_fuzz_assert(nxt_parse_fuzz_eq(p1->args.start, p1->args.length,
                                            p2->args.start, p2->args.length));
    nxt_parse_fuzz_assert(p1->version.ui64 == p2->version.ui64);
    nxt_parse_fuzz_assert(p1->complex_target == p2->complex_target);
    nxt_parse_fuzz_assert(p1->quoted_target == p2->quoted_target);

    f1 = nxt_http_fields_first(&i1, p1->inline_fields, p1->num_inline_fields,
                               p1->fields);
    f2 = nxt_http_fields_first(&i2, p2->inline_fields, p2->num_inline_fields,
                               p2->fields);

    while (f1 != NULL && f2 != NULL) {
        nxt_parse_fuzz_assert(f1->hash == f2->hash);
        nxt_parse_fuzz_assert(f1->skip == f2->skip);
        nxt_parse_fuzz_assert(f1->hopbyhop == f2->hopbyhop);
        nxt_parse_fuzz_assert(nxt_parse_fuzz_eq(f1->name, f1->name_length,
                                                f2->name, f2->name_length));
        nxt_parse_fuzz_assert(nxt_parse_fuzz_eq(f1->value, f1->value_length,
                                                f2->value, f2->value_length));

        f1 = nxt_http_fields_next(&i1);
        f2 = nxt_http_fields_next(&i2);
    }

    nxt_parse_fuzz_assert(f1 == NULL && f2 == NULL);
}


/* Read every byte, so that ASan checks the whole range. */

static void
nxt_parse_fuzz_read(u_char *start, size_t length)
{
    size_t           i;
    volatile u_char  sink;

    for (i = 0; i < length; i++) {
        sink = start[i];
        (void) sink;
    }
}


/*
 * The path as RFC 3986 defines it: cut the target at the first "?" or "#",
 * decode it, then remove the empty, "." and ".." segments.  An encoded "%",
 * "#" or "?" is data, and so is an encoded "/" if encoded_slashes is set.
 */

static void
nxt_parse_fuzz_check_path(nxt_mp_t *mp, nxt_http_request_parse_t *rp)
{
    u_char      c, *p, *end, *cut, *out, *o, *seg;
    nxt_int_t   high, low;
    nxt_bool_t  slash;

    end = rp->target_end;

    nxt_parse_fuzz_assert(end > rp->target_start);
    nxt_parse_fuzz_assert(rp->target_start[0] == '/');

    for (p = rp->target_start; p < end; p++) {
        nxt_parse_fuzz_assert(*p > ' ' && *p != 0x7F);
    }

    for (cut = rp->target_start; cut < end; cut++) {
        if (*cut == '?' || *cut == '#') {
            break;
        }
    }

    if (cut < end && *cut == '?') {
        for (p = cut + 1; p < end && *p != '#'; p++) { /* void */ }

        nxt_parse_fuzz_assert(rp->args.start == cut + 1);
        nxt_parse_fuzz_assert(rp->args.length == (size_t) (p - cut - 1));

    } else {
        nxt_parse_fuzz_assert(rp->args.length == 0);
    }

    out = nxt_mp_alloc(mp, cut - rp->target_start + 1);
    nxt_parse_fuzz_assert(out != NULL);

    p = rp->target_start + 1;
    o = out;
    *o++ = '/';
    seg = o;

    for ( ;; ) {
        /* The end of the path also ends the last segment. */
        slash = 1;

        if (p < cut) {
            c = *p++;
            slash = (c == '/');

            if (c == '%') {
                nxt_parse_fuzz_assert(cut - p >= 2);

                high = nxt_parse_fuzz_hex(p[0]);
                low = nxt_parse_fuzz_hex(p[1]);
                nxt_parse_fuzz_assert(high >= 0 && low >= 0);

                c = (u_char) (high * 16 + low);
                nxt_parse_fuzz_assert(c != '\0');

                if (rp->encoded_slashes && (c == '/' || c == '%')) {
                    *o++ = '%';
                    *o++ = p[0];
                    c = p[1];

                } else {
                    slash = (c == '/');
                }

                p += 2;
            }

            if (!slash) {
                *o++ = c;
                continue;
            }

        } else {
            c = '\0';
        }

        if (o - seg == 1 && seg[0] == '.') {
            o = seg;

        } else if (o - seg == 2 && seg[0] == '.' && seg[1] == '.') {
            /* The parser must refuse a path that goes above the root. */
            nxt_parse_fuzz_assert(seg - out > 1);

            for (o = seg - 1; o[-1] != '/'; o--) { /* void */ }

        } else if (o != seg && c == '/') {
            *o++ = '/';
        }

        seg = o;

        if (c == '\0') {
            break;
        }
    }

    nxt_parse_fuzz_assert(nxt_parse_fuzz_eq(rp->path.start, rp->path.length,
                                            out, o - out));
}


/*
 * The fields as RFC 9112 defines them: one line for each field, no folding,
 * no control character except HTAB, and no whitespace before the colon.
 */

static void
nxt_parse_fuzz_check_fields(nxt_http_request_parse_t *rp, u_char *end)
{
    u_char                  c, *p, *eol, *line, *colon, *value;
    uint32_t                hash;
    nxt_bool_t              unsafe;
    nxt_http_field_t        *f;
    nxt_http_fields_iter_t  iter;

    f = nxt_http_fields_first(&iter, rp->inline_fields, rp->num_inline_fields,
                              rp->fields);

    line = memchr(rp->request_line_end, '\n', end - rp->request_line_end);
    nxt_parse_fuzz_assert(line != NULL);

    line++;

    for ( ;; ) {
        eol = memchr(line, '\n', end - line);
        nxt_parse_fuzz_assert(eol != NULL);

        p = (eol > line && eol[-1] == '\r') ? eol - 1 : eol;

        if (p == line) {
            /* The empty line ends the header, and nothing follows it. */
            nxt_parse_fuzz_assert(eol + 1 == end);
            break;
        }

        colon = memchr(line, ':', p - line);
        nxt_parse_fuzz_assert(colon != NULL && colon != line);
        nxt_parse_fuzz_assert(colon - line <= 255);

        for (value = colon + 1; value < p; value++) {
            nxt_parse_fuzz_assert(*value == '\t'
                                  || (*value >= ' ' && *value != 0x7F));
        }

        for (value = colon + 1; value < p; value++) {
            if (*value != ' ' && *value != '\t') {
                break;
            }
        }

        while (p > value && (p[-1] == ' ' || p[-1] == '\t')) {
            p--;
        }

        unsafe = 0;
        hash = NXT_HTTP_FIELD_HASH_INIT;

        for (/* void */; line < colon; line++) {
            c = nxt_lowcase(*line);
            hash = nxt_http_field_hash_char(hash, c);

            if ((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-') {
                continue;
            }

            nxt_parse_fuzz_assert(c != '\0'
                                  && strchr("!#$%&'*+.^_`|~", c) != NULL);
            unsafe = 1;
        }

        line = eol + 1;

        if (rp->discard_fields || (unsafe && rp->discard_unsafe_fields)) {
            continue;
        }

        nxt_parse_fuzz_assert(f != NULL);
        nxt_parse_fuzz_assert(f->name + f->name_length == colon);
        nxt_parse_fuzz_assert(f->name[-1] == '\n');
        nxt_parse_fuzz_assert(f->value == value);
        nxt_parse_fuzz_assert(f->value_length == (size_t) (p - value));
        nxt_parse_fuzz_assert(f->hash
                              == (uint16_t) nxt_http_field_hash_end(hash));

        f = nxt_http_fields_next(&iter);
    }

    nxt_parse_fuzz_assert(f == NULL);
}


static nxt_int_t
nxt_parse_fuzz_hex(u_char c)
{
    if (c >= '0' && c <= '9') {
        return c - '0';
    }

    c |= 0x20;

    return (c >= 'a' && c <= 'f') ? c - 'a' + 10 : -1;
}


static uint32_t
nxt_parse_fuzz_rand(uint32_t *state)
{
    uint32_t  x;

    /* xorshift32.  The state is never 0, see LLVMFuzzerTestOneInput(). */

    x = *state;
    x ^= x << 13;
    x ^= x >> 17;
    x ^= x << 5;
    *state = x;

    return x;
}
