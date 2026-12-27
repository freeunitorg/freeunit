/*
 * A language module for test_discovery.py.  It is built with:
 *
 *   -DTEST_VERSION="..."  the module version;
 *   -DTEST_DEP=name       a function of libdep.so that the module calls;
 *   -DTEST_ABORT          a constructor that calls abort();
 *   -DTEST_EXIT=code      a constructor that calls exit(code).
 */

#include <nxt_main.h>
#include <nxt_application.h>


#ifdef TEST_DEP
int TEST_DEP(void);
#endif


#if defined(TEST_ABORT)

__attribute__((constructor)) static void
nxt_test_constructor(void)
{
    abort();
}

#elif defined(TEST_EXIT)

__attribute__((constructor)) static void
nxt_test_constructor(void)
{
    exit(TEST_EXIT);
}

#endif


static nxt_int_t
nxt_test_start(nxt_task_t *task, nxt_process_data_t *data)
{
#ifdef TEST_DEP
    return TEST_DEP();
#else
    return NXT_ERROR;
#endif
}


static uint32_t  nxt_test_compat[] = {
    NXT_VERNUM, NXT_DEBUG, NXT_APP_MODULE_INTERFACE,
};


NXT_EXPORT nxt_app_module_t  nxt_app_module = {
    sizeof(nxt_test_compat),
    nxt_test_compat,
    nxt_string("python"),
    TEST_VERSION,
    NULL,
    0,
    NULL,
    nxt_test_start,
};
