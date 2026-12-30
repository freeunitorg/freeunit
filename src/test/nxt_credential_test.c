
/*
 * Copyright (C) FreeUnit contributors
 */

#include <nxt_main.h>
#include "nxt_tests.h"


#if (NXT_HAVE_GETGROUPLIST && !NXT_MACOSX)

/* More groups than the first call of getgrouplist() has room for. */
#define NXT_CREDENTIAL_TEST_FIRST   300
#define NXT_CREDENTIAL_TEST_SECOND  10


static nxt_uint_t  nxt_credential_test_calls;


static int
nxt_credential_test_lookup(const char *user, gid_t group, gid_t *groups,
    int *ngroups)
{
    int  i;

    if (nxt_credential_test_calls++ == 0) {
        *ngroups = NXT_CREDENTIAL_TEST_FIRST;
        return -1;
    }

    for (i = 0; i < NXT_CREDENTIAL_TEST_SECOND; i++) {
        groups[i] = group + i;
    }

    *ngroups = NXT_CREDENTIAL_TEST_SECOND;

    return NXT_CREDENTIAL_TEST_SECOND;
}


nxt_int_t
nxt_credential_test(nxt_thread_t *thr)
{
    nxt_mp_t          *mp;
    nxt_int_t         ret;
    nxt_task_t        task;
    nxt_credential_t  uc;
    int               (*lookup)(const char *, gid_t, gid_t *, int *);

    nxt_thread_time_update(thr);

    mp = nxt_mp_create(1024, 128, 256, 32);
    if (mp == NULL) {
        return NXT_ERROR;
    }

    nxt_memzero(&task, sizeof(nxt_task_t));
    task.thread = thr;
    task.log = thr->log;

    nxt_memzero(&uc, sizeof(nxt_credential_t));
    uc.user = "root";

    lookup = nxt_credential_test_getgrouplist;
    nxt_credential_test_getgrouplist = nxt_credential_test_lookup;
    nxt_credential_test_calls = 0;

    ret = nxt_credential_get(&task, mp, &uc, NULL);

    nxt_credential_test_getgrouplist = lookup;

    if (ret == NXT_OK
        && (nxt_credential_test_calls != 2
            || uc.ngroups != NXT_CREDENTIAL_TEST_SECOND))
    {
        nxt_log_error(NXT_LOG_NOTICE, thr->log,
                      "credential test failed: %ui calls, %ui groups",
                      nxt_credential_test_calls, (nxt_uint_t) uc.ngroups);
        ret = NXT_ERROR;
    }

    nxt_mp_destroy(mp);

    if (ret == NXT_OK) {
        nxt_log_error(NXT_LOG_NOTICE, thr->log, "credential test passed");
    }

    return ret;
}

#else

nxt_int_t
nxt_credential_test(nxt_thread_t *thr)
{
    return NXT_OK;
}

#endif
