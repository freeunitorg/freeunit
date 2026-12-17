/*
 * Copyright (C) NGINX, Inc.
 */

#ifndef _NXT_APP_NNCQ_H_INCLUDED_
#define _NXT_APP_NNCQ_H_INCLUDED_


/* Application Numeric Naive Circular Queue */

#define NXT_APP_NNCQ_SIZE     131072

/* The retry budget of the loops below, see nxt_nncq.h. */
#define NXT_APP_NNCQ_RETRIES  NXT_APP_NNCQ_SIZE

/*
 * head, tail and the entries count in nxt_app_nncq_atomic_t and wrap at its
 * width.  The cycle of an index i is i / NXT_APP_NNCQ_SIZE, so there are
 * NXT_APP_NNCQ_CYCLES cycles, and after the last one the cycle is 0 again.
 * The size must divide 2^32, or i % NXT_APP_NNCQ_SIZE would jump at the
 * wrap.  The largest cycle must fit nxt_app_nncq_cycle_t.  The template
 * checks both conditions with static asserts.
 */
#define NXT_APP_NNCQ_CYCLES                                                   \
    ((uint32_t) -1 / NXT_APP_NNCQ_SIZE + 1)

#define NXT_NNCQ_PREFIX           nxt_app_nncq
#define NXT_NNCQ_CAP              NXT_APP_NNCQ_SIZE
#define NXT_NNCQ_RETRY_MAX        NXT_APP_NNCQ_RETRIES
#define NXT_NNCQ_EXPLICIT_CYCLES  1
#define NXT_NNCQ_CYCLES_COUNT     NXT_APP_NNCQ_CYCLES
#include <nxt_nncq_tpl.h>


#endif /* _NXT_APP_NNCQ_H_INCLUDED_ */
