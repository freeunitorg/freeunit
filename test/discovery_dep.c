/*
 * The libdep.so of test_discovery.py.  Each copy exports one function,
 * named by -DTEST_DEP, and is linked with "-z nodelete".
 */

int TEST_DEP(void);


int
TEST_DEP(void)
{
    return 0;
}
