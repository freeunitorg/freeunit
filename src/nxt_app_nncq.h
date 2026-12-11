/*
 * Copyright (C) NGINX, Inc.
 */

#ifndef _NXT_APP_NNCQ_H_INCLUDED_
#define _NXT_APP_NNCQ_H_INCLUDED_


/* Application Numeric Naive Circular Queue */

#define NXT_APP_NNCQ_SIZE     131072

/* The retry budget of the loops below, see nxt_nncq.h. */
#define NXT_APP_NNCQ_RETRIES  NXT_APP_NNCQ_SIZE

#define NXT_APP_NNCQ_CYCLES                                                   \
    ((uint32_t) -1 / NXT_APP_NNCQ_SIZE + 1)

#define NXT_NNCQ_PREFIX           nxt_app_nncq
#define NXT_NNCQ_CAP              NXT_APP_NNCQ_SIZE
#define NXT_NNCQ_EXPLICIT_CYCLES  1
#define NXT_NNCQ_CYCLES_COUNT     NXT_APP_NNCQ_CYCLES
#include <nxt_nncq_tpl.h>


#endif /* _NXT_APP_NNCQ_H_INCLUDED_ */
