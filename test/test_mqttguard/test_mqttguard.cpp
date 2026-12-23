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

// The link to the broker stalls (a WiFi that passes nothing for half a minute): the send buffer fills
struct FakeLink
{
    bool room = true;
    unsigned asked = 0, waited = 0; // times asked, and ms the answers were allowed to take
    bool operator()(unsigned ms)
    {
        asked++;
        waited += ms;
        return room;
    }
};

void test_a_message_goes_when_the_connection_has_room(void)
{
    MqttFlow flow;
    FakeLink link;
    unsigned long ended = 99;
    TEST_ASSERT_TRUE(flowOpen(flow, 1000, link, &ended));
    TEST_ASSERT_FALSE(flow.clogged);
    TEST_ASSERT_EQUAL(0, ended); // nothing ended
    TEST_ASSERT_EQUAL(MQTT_ROOM_WAIT_MS, link.waited); // a burst is given a moment
}

void test_messages_are_dropped_without_waiting_while_the_connection_takes_nothing(void)
{
    MqttFlow flow;
    FakeLink link;
    link.room = false;
    TEST_ASSERT_FALSE(flowOpen(flow, 5000, link)); // the first one waits its 200 ms
    TEST_ASSERT_TRUE(flow.clogged);
    TEST_ASSERT_EQUAL(5000, flow.since);
    TEST_ASSERT_EQUAL(MQTT_ROOM_WAIT_MS, link.waited);
    for (int i = 1; i <= 40; i++) // forty log lines: none waits
        TEST_ASSERT_FALSE(flowOpen(flow, 5000 + i * 100, link));
    TEST_ASSERT_EQUAL(MQTT_ROOM_WAIT_MS, link.waited);
    TEST_ASSERT_EQUAL(41, flow.held);
    TEST_ASSERT_EQUAL(5000, flow.since); // counted from the first one
}

void test_the_link_comes_back_and_the_clog_is_reported_once(void)
{
    MqttFlow flow;
    FakeLink link;
    link.room = false;
    flowOpen(flow, 5000, link);
    flowOpen(flow, 6000, link);
    link.room = true;
    unsigned long ended = 0;
    TEST_ASSERT_TRUE(flowOpen(flow, 12500, link, &ended));
    TEST_ASSERT_EQUAL(7500, ended);
    TEST_ASSERT_EQUAL(2, flow.held); // still there for the history line
    TEST_ASSERT_FALSE(flow.clogged);
    TEST_ASSERT_TRUE(flowOpen(flow, 12600, link, &ended));
    TEST_ASSERT_EQUAL(0, ended); // said once
    link.room = false; // a second clog counts from zero
    flowOpen(flow, 20000, link);
    TEST_ASSERT_EQUAL(1, flow.held);
    TEST_ASSERT_EQUAL(20000, flow.since);
}

void test_a_connection_without_room_for_ten_seconds_is_to_be_closed(void)
{
    MqttFlow flow;
    FakeLink link;
    TEST_ASSERT_FALSE(flow.expired(50000)); // not clogged
    link.room = false;
    flowOpen(flow, 5000, link);
    TEST_ASSERT_FALSE(flow.expired(5000 + MQTT_CLOG_LIMIT_MS - 1));
    TEST_ASSERT_TRUE(flow.expired(5000 + MQTT_CLOG_LIMIT_MS));
    flow.reset(); // the new connection starts clean
    TEST_ASSERT_FALSE(flow.expired(5000 + MQTT_CLOG_LIMIT_MS));
    link.room = true;
    unsigned long ended = 99;
    TEST_ASSERT_TRUE(flowOpen(flow, 16000, link, &ended));
    TEST_ASSERT_EQUAL(0, ended); // the closed connection's clog is not reported as ended
}

void test_the_clock_wrapping_does_not_end_or_extend_a_clog(void)
{
    MqttFlow flow;
    FakeLink link;
    link.room = false;
    unsigned long start = (unsigned long)-3000; // 3 s before millis() wraps
    flowOpen(flow, start, link);
    TEST_ASSERT_FALSE(flow.expired(start + 9000));
    TEST_ASSERT_TRUE(flow.expired(start + 10000));
    TEST_ASSERT_EQUAL(4000, flow.clear(start + 4000));
}

int main(int, char **)
{
    UNITY_BEGIN();
    RUN_TEST(test_one_failed_write_ends_the_following_ones);
    RUN_TEST(test_a_message_goes_when_the_connection_has_room);
    RUN_TEST(test_messages_are_dropped_without_waiting_while_the_connection_takes_nothing);
    RUN_TEST(test_the_link_comes_back_and_the_clog_is_reported_once);
    RUN_TEST(test_a_connection_without_room_for_ten_seconds_is_to_be_closed);
    RUN_TEST(test_the_clock_wrapping_does_not_end_or_extend_a_clog);
    return UNITY_END();
}
