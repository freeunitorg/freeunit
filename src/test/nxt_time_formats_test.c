/*
 * Copyright (C) FreeUnit contributors.
 */

/*
 * Tests for nxt_time_parse() and nxt_memcasestrn().
 *
 * The expected times are Unix epoch seconds in UTC.  They were computed
 * with python3 calendar.timegm(), not with the code under test.  Dates
 * before 1970 are left out.  A value of -1 means the string is invalid.
 */

#include <nxt_main.h>
#include "nxt_tests.h"


typedef struct {
    const char  *s;
    int64_t     want;
} nxt_time_parse_case_t;


/* Each string is parsed with its own length, zone text included. */

static const nxt_time_parse_case_t  nxt_time_parse_valid[] = {
    /* RFC 822 / RFC 1123, the zone is "GMT" or left out. */
    { "Sun, 06 Nov 1994 08:49:37 GMT", 784111777 },
    { "Sun, 06 Nov 1994 08:49:37", 784111777 },
    { "Sun, 16 Nov 1994 08:49:37 GMT", 784975777 },
    { "Thu, 01 Jan 1970 00:00:00 GMT", 0 },
    { "Thu, 01 Jan 1970 00:00:01 GMT", 1 },
    { "Fri, 31 Dec 1999 23:59:59 GMT", 946684799 },
    { "Tue, 29 Feb 2000 23:59:59 GMT", 951868799 },
    { "Thu, 29 Feb 2024 12:00:00 GMT", 1709208000 },
    { "Wed, 15 May 2003 10:20:30 GMT", 1052994030 },
    { "Tue, 19 Jan 2038 03:14:07 GMT", 2147483647 },

    /* RFC 850, two-digit years: 70..99 are 19xx, 00..69 are 20xx. */
    { "Sunday, 06-Nov-94 08:49:37 GMT", 784111777 },
    { "Sunday, 06-Nov-94 08:49:37", 784111777 },
    { "Sunday, 06-Nov-70 00:00:00 GMT", 26697600 },
    { "Friday, 31-Dec-99 23:59:59 GMT", 946684799 },
    { "Monday, 29-Feb-96 12:00:00 GMT", 825595200 },
    { "Sunday, 01-Jan-37 00:00:00 GMT", 2114380800 },

    /* asctime, the day is padded with a space when it is one digit. */
    { "Sun Nov  6 08:49:37 1994", 784111777 },
    { "Sun Nov 16 08:49:37 1994", 784975777 },
    { "Thu Jan  1 00:00:00 1970", 0 },
    { "Tue Feb 29 12:00:00 2000", 951825600 },
    { "Thu Feb 29 12:00:00 2024", 1709208000 },
    { "Tue Jan 19 03:14:07 2038", 2147483647 },
};

static const nxt_time_parse_case_t  nxt_time_parse_invalid[] = {
    /* Empty and short input. */
    { "", -1 },
    { "Sun, 06 Nov 1994", -1 },
    { "                    ", -1 },
    { "Sun Nov", -1 },

    /* Wrong shape. */
    { "Sun, 6 Nov 1994 08:49:37 GMT", -1 },
    { "Sun, 06/Nov/1994 08:49:37 GMT", -1 },
    { "Sun, 06 Nov 1994X08:49:37 GMT", -1 },
    { "Sun, 06 Nov 1994 08-49-37 GMT", -1 },
    { "Sun, 06 Nov 1994 08:49 GMT", -1 },
    { "Sunday, 6-Nov-94 08:49:37 GMT", -1 },
    { "Sunday, 06-Nov-1994 08:49:37 GMT", -1 },
    { "Sunday, 06/Nov/94 08:49:37 GMT", -1 },
    { "Sun Nov 6x 08:49:37 1994", -1 },
    { "hello, world, this is junk!", -1 },
    { "\xff\xff\xff\xff\xff\xff\xff\xff\xff\xff\xff\xff\xff\xff\xff\xff"
      "\xff\xff\xff\xff\xff\xff\xff\xff\xff\xff\xff\xff", -1 },

    /* Non-digits in a numeric field. */
    { "Sun, 06 Nov 19a4 08:49:37 GMT", -1 },
    { "Sun, 06 Nov 1994 0a:49:37 GMT", -1 },
    { "Sun, 06 Nov 1994 08:4a:37 GMT", -1 },
    { "Sun, 06 Nov 1994 08:49:3a GMT", -1 },
    { "Sunday, 06-Nov-9a 08:49:37 GMT", -1 },
    { "Sun Nov  6 08:49:37 19a4", -1 },
    { "Sun Nov xx 08:49:37 1994", -1 },

    /* Unknown month names. */
    { "Sun, 06 Xyz 1994 08:49:37 GMT", -1 },
    { "Sunday, 06-Xyz-94 08:49:37 GMT", -1 },
    { "Sun Xyz  6 08:49:37 1994", -1 },

    /* Time of day out of range. There are no leap seconds. */
    { "Sun, 06 Nov 1994 24:00:00 GMT", -1 },
    { "Sun, 06 Nov 1994 23:60:00 GMT", -1 },
    { "Sun, 06 Nov 1994 23:59:60 GMT", -1 },
    { "Sun Nov  6 25:00:00 1994", -1 },

    /* Day of month out of range. */
    { "Sun, 00 Nov 1994 08:49:37 GMT", -1 },
    { "Sunday, 31-Apr-94 08:49:37 GMT", -1 },
    { "Sun Nov  0 12:00:00 1994", -1 },
    { "Sun Nov 31 12:00:00 1994", -1 },
    { "Sun Feb 30 12:00:00 1994", -1 },

    /* Leap years: 1995, 1970, 2023 and 2100 are not leap years. */
    { "Monday, 29-Feb-95 12:00:00 GMT", -1 },
    { "Monday, 29-Feb-70 12:00:00 GMT", -1 },
    { "Thu, 29 Feb 2023 12:00:00 GMT", -1 },
    { "Mon, 29 Feb 2100 12:00:00 GMT", -1 },
    { "Thu Feb 29 12:00:00 2023", -1 },
};

/* Every month, with its last valid day and with the day after it. */

static const nxt_time_parse_case_t  nxt_time_parse_months[] = {
    { "Sat, 31 Jan 2015 23:59:59 GMT", 1422748799 },
    { "Sat, 28 Feb 2015 23:59:59 GMT", 1425167999 },
    { "Sat, 31 Mar 2015 23:59:59 GMT", 1427846399 },
    { "Sat, 30 Apr 2015 23:59:59 GMT", 1430438399 },
    { "Sat, 31 May 2015 23:59:59 GMT", 1433116799 },
    { "Sat, 30 Jun 2015 23:59:59 GMT", 1435708799 },
    { "Sat, 31 Jul 2015 23:59:59 GMT", 1438387199 },
    { "Sat, 31 Aug 2015 23:59:59 GMT", 1441065599 },
    { "Sat, 30 Sep 2015 23:59:59 GMT", 1443657599 },
    { "Sat, 31 Oct 2015 23:59:59 GMT", 1446335999 },
    { "Sat, 30 Nov 2015 23:59:59 GMT", 1448927999 },
    { "Sat, 31 Dec 2015 23:59:59 GMT", 1451606399 },
};

static const nxt_time_parse_case_t  nxt_time_parse_months_over[] = {
    { "Sat, 32 Jan 2015 23:59:59 GMT", -1 },
    { "Sat, 29 Feb 2015 23:59:59 GMT", -1 },
    { "Sat, 32 Mar 2015 23:59:59 GMT", -1 },
    { "Sat, 31 Apr 2015 23:59:59 GMT", -1 },
    { "Sat, 32 May 2015 23:59:59 GMT", -1 },
    { "Sat, 31 Jun 2015 23:59:59 GMT", -1 },
    { "Sat, 32 Jul 2015 23:59:59 GMT", -1 },
    { "Sat, 32 Aug 2015 23:59:59 GMT", -1 },
    { "Sat, 31 Sep 2015 23:59:59 GMT", -1 },
    { "Sat, 32 Oct 2015 23:59:59 GMT", -1 },
    { "Sat, 31 Nov 2015 23:59:59 GMT", -1 },
    { "Sat, 32 Dec 2015 23:59:59 GMT", -1 },
};


/*
 * Strings whose time part ends at a known length.  Every shorter
 * prefix must be rejected, because it cannot hold the seconds.
 */

typedef struct {
    const char  *s;
    size_t      min;     /* shortest length that is a valid string */
    int64_t     want;    /* the value of the full string */
} nxt_time_parse_prefix_t;

static const nxt_time_parse_prefix_t  nxt_time_parse_prefixes[] = {
    { "Sun, 06 Nov 1994 08:49:37 GMT", 25, 784111777 },
    { "Sunday, 06-Nov-94 08:49:37 GMT", 26, 784111777 },
    { "Sun Nov  6 08:49:37 1994", 24, 784111777 },
};


static nxt_int_t
nxt_time_parse_check(nxt_thread_t *thr, const char *s, int64_t want)
{
    int64_t  got;

    got = (int64_t) nxt_time_parse((const u_char *) s, strlen(s));

    if (got != want) {
        nxt_log_alert(thr->log, "time parse test: \"%s\": got %L, want %L",
                      s, got, want);
        return NXT_ERROR;
    }

    return NXT_OK;
}


static nxt_int_t
nxt_time_parse_table(nxt_thread_t *thr, const nxt_time_parse_case_t *c,
    size_t n)
{
    size_t     i;
    nxt_int_t  ret;

    ret = NXT_OK;

    for (i = 0; i < n; i++) {
        if (nxt_time_parse_check(thr, c[i].s, c[i].want) != NXT_OK) {
            ret = NXT_ERROR;
        }
    }

    return ret;
}


static nxt_int_t
nxt_time_parse_prefix_check(nxt_thread_t *thr)
{
    size_t                         i, n, len;
    int64_t                        got, want;
    nxt_int_t                      ret;
    const nxt_time_parse_prefix_t  *p;

    ret = NXT_OK;

    for (i = 0; i < nxt_nitems(nxt_time_parse_prefixes); i++) {
        p = &nxt_time_parse_prefixes[i];
        len = strlen(p->s);

        /* Lengths up to the full string, the zone text is optional. */

        for (n = 0; n <= len; n++) {
            got = (int64_t) nxt_time_parse((const u_char *) p->s, n);

            want = (n < p->min) ? -1 : p->want;

            if (got != want) {
                nxt_log_alert(thr->log, "time parse test: prefix \"%s\" "
                              "length %uz: got %L, want %L", p->s, n, got,
                              want);
                ret = NXT_ERROR;
            }
        }
    }

    return ret;
}


/*
 * Years from 2038 on.  A 64-bit nxt_time_t holds them.  With a 32-bit
 * nxt_time_t nxt_time_parse() must refuse them, through its Y2038 guard.
 */

static nxt_int_t
nxt_time_parse_y2038_check(nxt_thread_t *thr)
{
    nxt_int_t  ret;

    ret = NXT_OK;

    if (NXT_TIME_T_SIZE > 4) {
        if (nxt_time_parse_check(thr, "Tue, 19 Jan 2038 03:14:08 GMT",
                                 2147483648LL) != NXT_OK)
        {
            ret = NXT_ERROR;
        }

        if (nxt_time_parse_check(thr, "Sunday, 19-Jan-69 03:14:07 GMT",
                                 3125790847LL) != NXT_OK)
        {
            ret = NXT_ERROR;
        }

        if (nxt_time_parse_check(thr, "Sun, 29 Feb 2096 12:00:00 GMT",
                                 3981355200LL) != NXT_OK)
        {
            ret = NXT_ERROR;
        }

    } else {
        if (nxt_time_parse_check(thr, "Tue, 19 Jan 2038 03:14:08 GMT",
                                 -1) != NXT_OK)
        {
            ret = NXT_ERROR;
        }

        if (nxt_time_parse_check(thr, "Sunday, 19-Jan-69 03:14:07 GMT",
                                 -1) != NXT_OK)
        {
            ret = NXT_ERROR;
        }
    }

    return ret;
}


/* Checks nxt_memcasestrn() with the text given by a length. */

static nxt_int_t
nxt_memcasestrn_check(nxt_thread_t *thr, const char *text, size_t len,
    const char *pat, nxt_int_t want)
{
    u_char     *p;
    nxt_int_t  got;

    p = nxt_memcasestrn((const u_char *) text, (const u_char *) text + len,
                        pat, strlen(pat));

    got = (p == NULL) ? -1 : (nxt_int_t) (p - (const u_char *) text);

    if (got != want) {
        nxt_log_alert(thr->log, "memcasestrn test: \"%s\" length %uz, "
                      "pattern \"%s\": got %i, want %i", text, len, pat,
                      got, want);
        return NXT_ERROR;
    }

    return NXT_OK;
}


static nxt_int_t
nxt_memcasestrn_test_all(nxt_thread_t *thr)
{
    nxt_int_t  ret;

    ret = NXT_OK;

    /* Found at the start, in the middle, at the end, and whole. */

    if (nxt_memcasestrn_check(thr, "Hello, world", 12, "hello", 0)
        != NXT_OK)
    {
        ret = NXT_ERROR;
    }

    if (nxt_memcasestrn_check(thr, "xxCONTENT-type", 14, "content", 2)
        != NXT_OK)
    {
        ret = NXT_ERROR;
    }

    if (nxt_memcasestrn_check(thr, "wide-open-HTTP", 14, "http", 10)
        != NXT_OK)
    {
        ret = NXT_ERROR;
    }

    if (nxt_memcasestrn_check(thr, "abcx", 4, "x", 3) != NXT_OK) {
        ret = NXT_ERROR;
    }

    if (nxt_memcasestrn_check(thr, "abc", 3, "ABC", 0) != NXT_OK) {
        ret = NXT_ERROR;
    }

    if (nxt_memcasestrn_check(thr, "xyzHELLO", 8, "hello", 3) != NXT_OK) {
        ret = NXT_ERROR;
    }

    /* Mixed case in the text and in the pattern. */

    if (nxt_memcasestrn_check(thr, "Content-Type: text", 19, "cOnTeNt-TyPe",
                              0) != NXT_OK)
    {
        ret = NXT_ERROR;
    }

    if (nxt_memcasestrn_check(thr, "hello, world", 12, "Hello", 0)
        != NXT_OK)
    {
        ret = NXT_ERROR;
    }

    if (nxt_memcasestrn_check(thr, "xxCoNtEnT", 9, "content", 2) != NXT_OK) {
        ret = NXT_ERROR;
    }

    /* The first byte matches, the rest does not: the search goes on. */

    if (nxt_memcasestrn_check(thr, "aXaxab", 6, "ab", 4) != NXT_OK) {
        ret = NXT_ERROR;
    }

    /* Not found. */

    if (nxt_memcasestrn_check(thr, "abcdef", 6, "xyz", -1) != NXT_OK) {
        ret = NXT_ERROR;
    }

    if (nxt_memcasestrn_check(thr, "abcabd", 6, "abx", -1) != NXT_OK) {
        ret = NXT_ERROR;
    }

    /* The pattern is longer than the text. */

    if (nxt_memcasestrn_check(thr, "ab", 2, "abc", -1) != NXT_OK) {
        ret = NXT_ERROR;
    }

    /*
     * The text ends at len, but the buffer goes on.  A match must not
     * run past len, and a match inside len must be found.
     */

    if (nxt_memcasestrn_check(thr, "xxabcd", 4, "abcd", -1) != NXT_OK) {
        ret = NXT_ERROR;
    }

    if (nxt_memcasestrn_check(thr, "xxabcd", 5, "abcd", -1) != NXT_OK) {
        ret = NXT_ERROR;
    }

    if (nxt_memcasestrn_check(thr, "xxabcd", 6, "bcd", 3) != NXT_OK) {
        ret = NXT_ERROR;
    }

    if (nxt_memcasestrn_check(thr, "xxabcd", 4, "ab", 2) != NXT_OK) {
        ret = NXT_ERROR;
    }

    /* An empty text. */

    if (nxt_memcasestrn_check(thr, "abc", 0, "a", -1) != NXT_OK) {
        ret = NXT_ERROR;
    }

    return ret;
}


nxt_int_t
nxt_time_formats_test(nxt_thread_t *thr)
{
    nxt_int_t  ret;

    nxt_thread_time_update(thr);
    nxt_log_error(NXT_LOG_NOTICE, thr->log, "time parse test started");

    ret = NXT_OK;

    if (nxt_time_parse_table(thr, nxt_time_parse_valid,
                             nxt_nitems(nxt_time_parse_valid)) != NXT_OK)
    {
        ret = NXT_ERROR;
    }

    if (nxt_time_parse_table(thr, nxt_time_parse_invalid,
                             nxt_nitems(nxt_time_parse_invalid)) != NXT_OK)
    {
        ret = NXT_ERROR;
    }

    if (nxt_time_parse_table(thr, nxt_time_parse_months,
                             nxt_nitems(nxt_time_parse_months)) != NXT_OK)
    {
        ret = NXT_ERROR;
    }

    if (nxt_time_parse_table(thr, nxt_time_parse_months_over,
                             nxt_nitems(nxt_time_parse_months_over)) != NXT_OK)
    {
        ret = NXT_ERROR;
    }

    if (nxt_time_parse_prefix_check(thr) != NXT_OK) {
        ret = NXT_ERROR;
    }

    if (nxt_time_parse_y2038_check(thr) != NXT_OK) {
        ret = NXT_ERROR;
    }

    if (nxt_memcasestrn_test_all(thr) != NXT_OK) {
        ret = NXT_ERROR;
    }

    if (ret != NXT_OK) {
        return NXT_ERROR;
    }

    nxt_thread_time_update(thr);
    nxt_log_error(NXT_LOG_NOTICE, thr->log, "time parse test passed");

    return NXT_OK;
}
