/*
 * Copyright (C) NGINX, Inc.
 */

/*
 * The Numeric Naive Circular Queue, instantiated by nxt_nncq.h and
 * nxt_app_nncq.h.  The including header defines:
 *
 *   NXT_NNCQ_PREFIX           the prefix of the types and functions:
 *                             nxt_nncq gives nxt_nncq_t, nxt_nncq_dequeue();
 *   NXT_NNCQ_CAP              the number of entries, a power of two;
 *   NXT_NNCQ_RETRY_MAX        the retry budget of each loop: the peer maps
 *                             the queue writable and can put a foreign cycle
 *                             under head or tail, so a loop must end;
 *   NXT_NNCQ_EXPLICIT_CYCLES  0: a cycle wraps by truncation to the cycle
 *                             type, which is correct only when the number of
 *                             cycles is a multiple of its range (nxt_nncq.h);
 *                             1: the cycles are counted modulo
 *                             NXT_NNCQ_CYCLES_COUNT (nxt_app_nncq.h);
 *   NXT_NNCQ_CYCLES_COUNT     with NXT_NNCQ_EXPLICIT_CYCLES 1 only.
 *
 * The queue lives in shared memory between processes that can be built
 * from different commits, so the layout of the struct and the arithmetic of
 * each function must not change; tools/perf/layout-structs.txt lists both
 * instances.  The file has no include guard: each instance includes it
 * once, and it undefines its parameters at the end.
 */

#define _NXT_NNCQ_JOIN2(a, b)  a##b
#define _NXT_NNCQ_JOIN(a, b)   _NXT_NNCQ_JOIN2(a, b)
#define _NXT_NNCQ_FN(name)     _NXT_NNCQ_JOIN(NXT_NNCQ_PREFIX, _##name)

typedef uint32_t  _NXT_NNCQ_FN(atomic_t);
typedef uint16_t  _NXT_NNCQ_FN(cycle_t);

#define _NXT_NNCQ_ATOMIC_T  _NXT_NNCQ_FN(atomic_t)
#define _NXT_NNCQ_CYCLE_T   _NXT_NNCQ_FN(cycle_t)
#define _NXT_NNCQ_T         _NXT_NNCQ_FN(t)

#if (NXT_NNCQ_EXPLICIT_CYCLES)
nxt_static_assert((_NXT_NNCQ_ATOMIC_T) -1 % NXT_NNCQ_CAP
                  == NXT_NNCQ_CAP - 1,
                  "NNCQ size must divide the range of the index");
nxt_static_assert(NXT_NNCQ_CYCLES_COUNT - 1 <= (_NXT_NNCQ_CYCLE_T) -1,
                  "NNCQ cycle type must hold every cycle");
#else
nxt_static_assert((_NXT_NNCQ_ATOMIC_T) -1 % NXT_NNCQ_CAP
                  == NXT_NNCQ_CAP - 1,
                  "NNCQ size must divide the range of the index");
nxt_static_assert(((_NXT_NNCQ_ATOMIC_T) -1 / NXT_NNCQ_CAP + 1)
                  % ((_NXT_NNCQ_ATOMIC_T) (_NXT_NNCQ_CYCLE_T) -1 + 1) == 0,
                  "NNCQ cycles must wrap with cycle type");
#endif

typedef struct {
    _NXT_NNCQ_ATOMIC_T  head;
    _NXT_NNCQ_ATOMIC_T  entries[NXT_NNCQ_CAP];
    _NXT_NNCQ_ATOMIC_T  tail;
} _NXT_NNCQ_T;


static inline _NXT_NNCQ_ATOMIC_T
_NXT_NNCQ_FN(head)(_NXT_NNCQ_T const volatile *q)
{
    return nxt_atomic_load(&q->head);
}


static inline _NXT_NNCQ_ATOMIC_T
_NXT_NNCQ_FN(tail)(_NXT_NNCQ_T const volatile *q)
{
    return nxt_atomic_load(&q->tail);
}


static inline void
_NXT_NNCQ_FN(tail_cmp_inc)(_NXT_NNCQ_T volatile *q, _NXT_NNCQ_ATOMIC_T t)
{
    nxt_atomic_cmp_set(&q->tail, t, t + 1);
}


static inline _NXT_NNCQ_ATOMIC_T
_NXT_NNCQ_FN(index)(_NXT_NNCQ_T const volatile *q, _NXT_NNCQ_ATOMIC_T i)
{
    return i % NXT_NNCQ_CAP;
}


static inline _NXT_NNCQ_ATOMIC_T
_NXT_NNCQ_FN(map)(_NXT_NNCQ_T const volatile *q, _NXT_NNCQ_ATOMIC_T i)
{
    return i % NXT_NNCQ_CAP;
}


static inline _NXT_NNCQ_CYCLE_T
_NXT_NNCQ_FN(cycle)(_NXT_NNCQ_T const volatile *q, _NXT_NNCQ_ATOMIC_T i)
{
    return i / NXT_NNCQ_CAP;
}


static inline _NXT_NNCQ_CYCLE_T
_NXT_NNCQ_FN(next_cycle)(_NXT_NNCQ_T const volatile *q, _NXT_NNCQ_CYCLE_T i)
{
#if (NXT_NNCQ_EXPLICIT_CYCLES)
    return (i + 1) % NXT_NNCQ_CYCLES_COUNT;
#else
    return i + 1;
#endif
}


static inline _NXT_NNCQ_ATOMIC_T
_NXT_NNCQ_FN(new_entry)(_NXT_NNCQ_T const volatile *q,
    _NXT_NNCQ_CYCLE_T cycle, _NXT_NNCQ_ATOMIC_T i)
{
    return (_NXT_NNCQ_ATOMIC_T) cycle * NXT_NNCQ_CAP + (i % NXT_NNCQ_CAP);
}


static inline _NXT_NNCQ_ATOMIC_T
_NXT_NNCQ_FN(empty)(_NXT_NNCQ_T const volatile *q)
{
    return NXT_NNCQ_CAP;
}


static inline void
_NXT_NNCQ_FN(init)(_NXT_NNCQ_T volatile *q)
{
    q->head = NXT_NNCQ_CAP;
    nxt_memzero((void *) q->entries, NXT_NNCQ_CAP * sizeof(_NXT_NNCQ_ATOMIC_T));
    q->tail = NXT_NNCQ_CAP;
}


/*
 * Puts "val" at the tail and optionally stores in "*pos" the tail value
 * that the item took.  The head passes "*pos" when the item is taken.
 */
static inline nxt_int_t
_NXT_NNCQ_FN(enqueue_pos)(_NXT_NNCQ_T volatile *q, _NXT_NNCQ_ATOMIC_T val,
    _NXT_NNCQ_ATOMIC_T *pos)
{
    _NXT_NNCQ_CYCLE_T   e_cycle, t_cycle;
    _NXT_NNCQ_ATOMIC_T  n, t, e, j, r;

    for (r = 0; r < NXT_NNCQ_RETRY_MAX; r++) {
        t = _NXT_NNCQ_FN(tail)(q);
        j = _NXT_NNCQ_FN(map)(q, t);
        e = nxt_atomic_load_acquire(&q->entries[j]);

        e_cycle = _NXT_NNCQ_FN(cycle)(q, e);
        t_cycle = _NXT_NNCQ_FN(cycle)(q, t);

        if (e_cycle == t_cycle) {
            _NXT_NNCQ_FN(tail_cmp_inc)(q, t);
            continue;
        }

        if (_NXT_NNCQ_FN(next_cycle)(q, e_cycle) != t_cycle) {
            continue;
        }

        n = _NXT_NNCQ_FN(new_entry)(q, t_cycle, val);

        if (nxt_atomic_cmp_set(&q->entries[j], e, n)) {
            _NXT_NNCQ_FN(tail_cmp_inc)(q, t);

            if (pos != NULL) {
                *pos = t;
            }

            return NXT_OK;
        }
    }

    return NXT_ERROR;
}


static inline nxt_int_t
_NXT_NNCQ_FN(enqueue)(_NXT_NNCQ_T volatile *q, _NXT_NNCQ_ATOMIC_T val)
{
    return _NXT_NNCQ_FN(enqueue_pos)(q, val, NULL);
}


static inline _NXT_NNCQ_ATOMIC_T
_NXT_NNCQ_FN(dequeue)(_NXT_NNCQ_T volatile *q)
{
    _NXT_NNCQ_CYCLE_T   e_cycle, h_cycle;
    _NXT_NNCQ_ATOMIC_T  h, j, e, r;

    for (r = 0; r < NXT_NNCQ_RETRY_MAX; r++) {
        h = _NXT_NNCQ_FN(head)(q);
        j = _NXT_NNCQ_FN(map)(q, h);
        e = nxt_atomic_load_acquire(&q->entries[j]);

        e_cycle = _NXT_NNCQ_FN(cycle)(q, e);
        h_cycle = _NXT_NNCQ_FN(cycle)(q, h);

        if (e_cycle != h_cycle) {
            if (_NXT_NNCQ_FN(next_cycle)(q, e_cycle) == h_cycle) {
                return _NXT_NNCQ_FN(empty)(q);
            }

            continue;
        }

        if (nxt_atomic_cmp_set(&q->head, h, h + 1)) {
            return _NXT_NNCQ_FN(index)(q, e);
        }
    }

    return _NXT_NNCQ_FN(empty)(q);
}

#undef _NXT_NNCQ_T
#undef _NXT_NNCQ_CYCLE_T
#undef _NXT_NNCQ_ATOMIC_T
#undef _NXT_NNCQ_FN
#undef _NXT_NNCQ_JOIN
#undef _NXT_NNCQ_JOIN2
#undef NXT_NNCQ_PREFIX
#undef NXT_NNCQ_CAP
#undef NXT_NNCQ_RETRY_MAX
#undef NXT_NNCQ_EXPLICIT_CYCLES
#ifdef NXT_NNCQ_CYCLES_COUNT
#undef NXT_NNCQ_CYCLES_COUNT
#endif
