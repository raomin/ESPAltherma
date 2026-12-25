#include <unity.h>

#include "mqttguard.h"

void setUp(void) {}
void tearDown(void) {}

// #720: after one write the broker did not take, the following ones do not wait again
void test_one_failed_write_ends_the_following_ones(void)
{
    volatile bool failed = false;
    int calls = 0;
    TEST_ASSERT_EQUAL(10, guardedWrite(failed, 10, [&]() { calls++; return (size_t)10; }));
    TEST_ASSERT_FALSE(failed);
    TEST_ASSERT_EQUAL(0, guardedWrite(failed, 10, [&]() { calls++; return (size_t)0; })); // the 10 s wait happens here, once
    TEST_ASSERT_TRUE(failed);
    TEST_ASSERT_EQUAL(0, guardedWrite(failed, 10, [&]() { calls++; return (size_t)10; }));
    TEST_ASSERT_EQUAL(0, guardedWrite(failed, 4, [&]() { calls++; return (size_t)4; }));
    TEST_ASSERT_EQUAL(2, calls); // the network client was not asked again
    failed = false; // a new connection
    TEST_ASSERT_EQUAL(4, guardedWrite(failed, 4, [&]() { calls++; return (size_t)4; }));
    TEST_ASSERT_EQUAL(3, guardedWrite(failed, 4, [&]() { calls++; return (size_t)3; })); // a short write is a failed one
    TEST_ASSERT_TRUE(failed);
}

int main(int, char **)
{
    UNITY_BEGIN();
    RUN_TEST(test_one_failed_write_ends_the_following_ones);
    return UNITY_END();
}
