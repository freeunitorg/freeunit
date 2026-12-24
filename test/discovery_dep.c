/*
 * The libdep.so of test_discovery.py.  Each copy exports one function,
 * named by -DTEST_DEP, and is linked with "-z nodelete".  It is built with
 * the flags of the modules, and these have -fvisibility=hidden.
 */

__attribute__((visibility("default"))) int TEST_DEP(void);


int
TEST_DEP(void)
{
    return 0;
}
