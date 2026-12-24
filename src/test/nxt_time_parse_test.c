
/*
 * Copyright (C) FreeUnit contributors
 */

#include <nxt_main.h>
#include "nxt_tests.h"


typedef struct {
    nxt_str_t  string;
    int64_t    value;
} nxt_time_parse_test_t;


static const nxt_time_parse_test_t  dates[] = {
    /* The three formats. */
    { nxt_string("Mon, 28 Sep 1970 12:00:00 GMT"),     23371200 },
    { nxt_string("Monday, 28-Sep-70 12:00:00 GMT"),    23371200 },
    { nxt_string("Mon Sep 28 12:00:00 1970"),          23371200 },

    { nxt_string("Thu, 01 Jan 1970 00:00:00 GMT"),     0 },
    { nxt_string("Thu, 01 Jan 1970 00:00:01 GMT"),     1 },
    { nxt_string("Tue, 29 Feb 2000 23:59:59 GMT"),     951868799 },
    { nxt_string("Wed, 01 Mar 2000 00:00:00 GMT"),     951868800 },
    { nxt_string("Tue, 19 Jan 2038 03:14:07 GMT"),     2147483647 },

    /* A 4-byte nxt_time_t cannot hold these; before 1970 it gives -1. */
    { nxt_string("Tue, 19 Jan 2038 03:14:08 GMT"),     2147483648 },
    { nxt_string("Thursday, 01-Jan-60 00:00:00 GMT"),  2840140800 },
    { nxt_string("Fri, 31 Dec 9999 23:59:59 GMT"),     253402300799 },
    { nxt_string("Wed, 31 Dec 1969 23:59:58 GMT"),     -2 },
    { nxt_string("Wed, 31 Dec 1969 00:00:00 GMT"),     -86400 },
    { nxt_string("Fri, 01 Jan 1960 00:00:00 GMT"),     -315619200 },
    { nxt_string("Fri Jan  1 00:00:00 1960"),          -315619200 },
    { nxt_string("Mon, 01 Jan 0001 00:00:00 GMT"),     -62135596800 },

    /* Not dates. */
    { nxt_string("Sun, 29 Feb 1970 00:00:00 GMT"),     -1 },
    { nxt_string("Thu, 01 Jan 1970 24:00:00 GMT"),     -1 },
    { nxt_string("Thu, 01 Jan 1970"),                  -1 },
    { nxt_string(""),                                  -1 },
};


nxt_int_t
nxt_time_parse_test(nxt_thread_t *thr)
{
    int64_t          expected, val;
    nxt_uint_t       i;
    const nxt_str_t  *s;

    nxt_thread_time_update(thr);

    for (i = 0; i < nxt_nitems(dates); i++) {
        s = &dates[i].string;
        expected = dates[i].value;

#if (NXT_TIME_T_SIZE <= 4)
        if (expected < 0 || expected > 0x7FFFFFFF) {
            expected = -1;
        }
#endif

        val = nxt_time_parse(s->start, s->length);

        if (val != expected) {
            nxt_log_alert(thr->log, "time parse test failed: \"%V\": %L %L",
                          s, expected, val);
            return NXT_ERROR;
        }
    }

    nxt_log_error(NXT_LOG_NOTICE, thr->log, "time parse test passed");

    return NXT_OK;
}
