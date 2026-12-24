
/*
 * Copyright (C) FreeUnit contributors
 */

#include <nxt_main.h>
#include "nxt_tests.h"


#if (NXT_INET6)

typedef struct {
    nxt_str_t   string;

    /* The same address without "::", or NULL if the string is refused. */
    const char  *full;
} nxt_inet6_addr_test_t;


static const nxt_inet6_addr_test_t  addrs[] = {
    { nxt_string("::"),                 "0:0:0:0:0:0:0:0" },
    { nxt_string("::1"),                "0:0:0:0:0:0:0:1" },
    { nxt_string("1::"),                "1:0:0:0:0:0:0:0" },
    { nxt_string("2001:db8::7"),        "2001:db8:0:0:0:0:0:7" },
    { nxt_string("::1.2.3.4"),          "0:0:0:0:0:0:102:304" },
    { nxt_string("1:2:3:4:5:6::"),      "1:2:3:4:5:6:0:0" },

    /* "::" for one group: at the end, at the start and between. */
    { nxt_string("1:2:3:4:5:6:7::"),    "1:2:3:4:5:6:7:0" },
    { nxt_string("::2:3:4:5:6:7:8"),    "0:2:3:4:5:6:7:8" },
    { nxt_string("1:2:3::5:6:7:8"),     "1:2:3:0:5:6:7:8" },

    { nxt_string("1:2:3:4:5:6:7:8::"),  NULL },
    { nxt_string("1::3:4:5:6:7:8:9"),   NULL },
    { nxt_string("1::2:3:4:5:6:7:"),    NULL },
    { nxt_string(":1:2:3:4:5:6:7::"),   NULL },
    { nxt_string("1:2:3:4:5:6:7:"),     NULL },
    { nxt_string("1:2:3:4:5:6:7"),      NULL },
    { nxt_string("1::2::3"),            NULL },
    { nxt_string(":::"),                NULL },
    { nxt_string(":"),                  NULL },
    { nxt_string(""),                   NULL },

    /*
     * Not valid, but a configuration stored by an earlier version can have
     * these.  They keep their meaning.
     */
    { nxt_string("fe80::1:"),           "fe80:0:0:0:0:0:1:0" },
    { nxt_string(":1:2:3:4:5:6:7:8"),   "1:2:3:4:5:6:7:8" },
};


nxt_int_t
nxt_inet6_addr_test(nxt_thread_t *thr)
{
    u_char           full[64];
    nxt_int_t        ret;
    nxt_uint_t       i;
    struct in6_addr  addr, expected;
    const nxt_str_t  *s;

    nxt_thread_time_update(thr);

    for (i = 0; i < nxt_nitems(addrs); i++) {
        s = &addrs[i].string;

        ret = nxt_inet6_addr(&addr, s->start, s->length);

        if (addrs[i].full == NULL) {
            NXT_TEST_CHECK(thr->log, ret == NXT_ERROR,
                           "inet6 addr test failed: \"%V\" is accepted", s);
            continue;
        }

        NXT_TEST_CHECK(thr->log, ret == NXT_OK,
                       "inet6 addr test failed: \"%V\" is refused", s);

        nxt_cpystrn(full, (const u_char *) addrs[i].full, sizeof(full));

        ret = nxt_inet6_addr(&expected, full, nxt_strlen(full));

        NXT_TEST_CHECK(thr->log,
                       ret == NXT_OK
                       && memcmp(&addr, &expected, sizeof(addr)) == 0,
                       "inet6 addr test failed: \"%V\" is not \"%s\"",
                       s, addrs[i].full);
    }

    nxt_log_error(NXT_LOG_NOTICE, thr->log, "inet6 addr test passed");

    return NXT_OK;
}

#endif
