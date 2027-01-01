#include <unity.h>
#include <math.h>

#include "limitwatch.h"

void setUp(void) {}
void tearDown(void) {}

static const unsigned long MIN = 60000UL;

// #723: the unit asks for heat under a limit and the compressor never starts. Said after 15 minutes, once
void test_a_limit_that_keeps_the_compressor_off_is_flagged_after_15_minutes(void)
{
    LimitWatch w;
    unsigned long t = 1000;
    for (int i = 0; i < 15; i++, t += MIN)
    {
        w.update(true, 1, 0, t);
        TEST_ASSERT_FALSE(w.blocked);
    }
    w.update(true, 1, 0, t);
    TEST_ASSERT_TRUE(w.blocked);
    TEST_ASSERT_TRUE(w.changed);
    w.changed = false;
    w.update(true, 1, 0, t + MIN);
    TEST_ASSERT_TRUE(w.blocked);
    TEST_ASSERT_FALSE(w.changed); // said once
    w.update(true, 1, 23, t + 2 * MIN); // the compressor starts (the limit was raised or released)
    TEST_ASSERT_FALSE(w.blocked);
    TEST_ASSERT_TRUE(w.changed);
}

// What is not a blocked unit: no limit from here, no heat asked, a compressor that runs, the few minutes a compressor
// waits after a stop, and values the unit does not give
void test_nothing_is_flagged_without_the_three_facts(void)
{
    LimitWatch w;
    for (unsigned long t = 0; t < 60 * MIN; t += MIN)
    {
        w.update(false, 1, 0, t);      // no limit: not ours to say
        TEST_ASSERT_FALSE(w.blocked);
    }
    for (unsigned long t = 0; t < 60 * MIN; t += MIN)
    {
        w.update(true, 0, 0, t);       // thermostat off
        w.update(true, 1, 30, t);      // running
        w.update(true, -1, 0, t);      // thermostat not among the values
        w.update(true, 1, NAN, t);     // speed not known
        TEST_ASSERT_FALSE(w.blocked);
    }
    LimitWatch v;
    for (unsigned long t = 0; t < 10 * MIN; t += MIN)
        v.update(true, 1, 0, t);       // ten minutes at 0, then a start
    v.update(true, 1, 25, 10 * MIN);
    for (unsigned long t = 11 * MIN; t < 20 * MIN; t += MIN)
        v.update(true, 1, 0, t);       // the count starts again
    TEST_ASSERT_FALSE(v.blocked);
    TEST_ASSERT_FALSE(v.changed);
}

int main(int, char **)
{
    UNITY_BEGIN();
    RUN_TEST(test_a_limit_that_keeps_the_compressor_off_is_flagged_after_15_minutes);
    RUN_TEST(test_nothing_is_flagged_without_the_three_facts);
    return UNITY_END();
}
