/*
 * Copyright (C) NGINX, Inc.
 */

#ifndef _NXT_NNCQ_H_INCLUDED_
#define _NXT_NNCQ_H_INCLUDED_


/* Numeric Naive Circular Queue */

#define NXT_NNCQ_SIZE     16384

/*
 * The peer maps the queue writable and can put a foreign cycle under head
 * or tail.  Each loop retries at most this many times, so the peer cannot
 * make this side spin for ever.  Legitimate contention needs far fewer: each
 * retry means another party made progress.
 */
#define NXT_NNCQ_RETRIES  NXT_NNCQ_SIZE

/*
 * head, tail and the entries wrap at the width of nxt_nncq_atomic_t.  The
 * cycle of an index i is i / NXT_NNCQ_SIZE, truncated to nxt_nncq_cycle_t,
 * and nxt_nncq_next_cycle() wraps with that type.  This is correct across
 * the wrap only while the number of cycles is a multiple of the range of
 * nxt_nncq_cycle_t: 2^32 / 16384 = 2^18 is.  nxt_app_nncq.h does not have
 * this property and counts its cycles explicitly.  The template checks
 * both conditions with static asserts.
 */
#define NXT_NNCQ_PREFIX           nxt_nncq
#define NXT_NNCQ_CAP              NXT_NNCQ_SIZE
#define NXT_NNCQ_RETRY_MAX        NXT_NNCQ_RETRIES
#define NXT_NNCQ_EXPLICIT_CYCLES  0
#include <nxt_nncq_tpl.h>


#endif /* _NXT_NNCQ_H_INCLUDED_ */
