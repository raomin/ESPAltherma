#include <unity.h>

#include "statusled.h"

void setUp(void) {}
void tearDown(void) {}

// Blue when all is well, amber when the broker or the heat pump does not answer, red without a network
void test_the_colour_says_how_the_board_is_doing(void)
{
    TEST_ASSERT_EQUAL(STATUS_LED_OK, statusLedState(true, true, true, true));
    TEST_ASSERT_EQUAL(STATUS_LED_OK, statusLedState(true, false, false, true)); // no broker set: nothing to wait for
    TEST_ASSERT_EQUAL(STATUS_LED_ATTENTION, statusLedState(true, true, false, true));
    TEST_ASSERT_EQUAL(STATUS_LED_ATTENTION, statusLedState(true, true, true, false));
    TEST_ASSERT_EQUAL(STATUS_LED_OFFLINE, statusLedState(false, true, true, true));
    StatusLedColor blue = statusLedColor(STATUS_LED_OK, 40);
    TEST_ASSERT_EQUAL(0, blue.r);
    TEST_ASSERT_EQUAL(0, blue.g);
    TEST_ASSERT_EQUAL(40, blue.b);
    StatusLedColor amber = statusLedColor(STATUS_LED_ATTENTION, 40);
    TEST_ASSERT_EQUAL(40, amber.r);
    TEST_ASSERT_EQUAL(16, amber.g);
    TEST_ASSERT_EQUAL(0, amber.b);
    StatusLedColor red = statusLedColor(STATUS_LED_OFFLINE, 40);
    TEST_ASSERT_EQUAL(40, red.r);
    TEST_ASSERT_EQUAL(0, red.g + red.b);
}

// A breath: from the floor to the peak in two seconds and back, never off, never above the peak, no jump
void test_the_light_breathes(void)
{
    TEST_ASSERT_EQUAL(STATUS_LED_FLOOR, statusLedLevel(0));
    TEST_ASSERT_EQUAL(STATUS_LED_PEAK, statusLedLevel(STATUS_LED_PERIOD_MS / 2));
    TEST_ASSERT_EQUAL(STATUS_LED_FLOOR, statusLedLevel(STATUS_LED_PERIOD_MS));
    TEST_ASSERT_EQUAL(statusLedLevel(1000), statusLedLevel(3000)); // the same going up and coming down
    int last = statusLedLevel(0);
    for (unsigned long t = 0; t <= 2 * STATUS_LED_PERIOD_MS; t += 20)
    {
        int level = statusLedLevel(t);
        TEST_ASSERT_TRUE(level >= STATUS_LED_FLOOR && level <= STATUS_LED_PEAK);
        TEST_ASSERT_TRUE(level - last <= 2 && last - level <= 2); // 50 steps a second, at most 2 of 255 each
        last = level;
    }
    TEST_ASSERT_EQUAL(statusLedLevel(1234), statusLedLevel(1234 + 10 * STATUS_LED_PERIOD_MS)); // it repeats
}

int main(int, char **)
{
    UNITY_BEGIN();
    RUN_TEST(test_the_colour_says_how_the_board_is_doing);
    RUN_TEST(test_the_light_breathes);
    return UNITY_END();
}
