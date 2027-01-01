#include <string.h>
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

// After a connection: one message a pass, in order, none skipped or sent twice when the link has no room in between
void test_the_messages_after_a_connection_go_one_a_pass_and_wait_for_room(void)
{
    MqttSetup setup;
    bool room = true;
    int sent[8], n = 0;
    auto open = [&]() { return room; };
    auto run = [&](int step) { if (step == 1 || step == 4) return false; sent[n++] = step; return true; }; // two steps without a message
    TEST_ASSERT_FALSE(setup.pending());
    TEST_ASSERT_FALSE(setup.advance(6, open, run)); // nothing before a connection
    TEST_ASSERT_EQUAL(0, n);
    setup.start();
    TEST_ASSERT_FALSE(setup.advance(6, open, run));
    TEST_ASSERT_EQUAL(1, n);
    room = false;
    for (int i = 0; i < 50; i++)
        TEST_ASSERT_FALSE(setup.advance(6, open, run));
    TEST_ASSERT_EQUAL(1, n);
    TEST_ASSERT_TRUE(setup.pending());
    room = true;
    int passes = 0;
    while (!setup.advance(6, open, run) && passes < 20)
        passes++;
    const int expected[4] = {0, 2, 3, 5};
    TEST_ASSERT_EQUAL(4, n);
    TEST_ASSERT_EQUAL_INT_ARRAY(expected, sent, 4);
    TEST_ASSERT_FALSE(setup.pending());
}

void test_a_new_connection_starts_its_messages_over(void)
{
    MqttSetup setup;
    int first = -1, n = 0;
    auto open = []() { return true; };
    auto run = [&](int step) { if (n++ == 0) first = step; return true; };
    setup.start();
    setup.advance(6, open, run);
    setup.advance(6, open, run);
    setup.stop(); // lost in the middle
    TEST_ASSERT_FALSE(setup.pending());
    n = 0;
    setup.start();
    setup.advance(6, open, run);
    TEST_ASSERT_EQUAL(0, first);
}

// A message that waits for its turn marks the connection as clogged, so that it is closed after 10 s, but it is not
// one of those not sent
void test_a_message_that_waits_is_not_counted_as_lost(void)
{
    MqttFlow flow;
    FakeLink link;
    link.room = false;
    for (int i = 0; i < 5; i++)
        TEST_ASSERT_FALSE(flowOpen(flow, 1000 + i * 10, link, nullptr, false));
    TEST_ASSERT_TRUE(flow.clogged);
    TEST_ASSERT_EQUAL(0, flow.held);
    TEST_ASSERT_FALSE(flowOpen(flow, 1100, link));
    TEST_ASSERT_EQUAL(1, flow.held);
    TEST_ASSERT_TRUE(flow.expired(1000 + MQTT_CLOG_LIMIT_MS));
}

void test_the_discovery_goes_at_once_until_the_broker_took_it_then_a_minute_after_a_reconnection(void)
{
    DiscoveryResend d;
    d.connected(1000);
    TEST_ASSERT_TRUE(d.atOnce()); // the first connection
    TEST_ASSERT_FALSE(d.due(1000 + MQTT_DISCOVERY_AGAIN_MS));
    d.disconnected(); // the link broke under it: the next connection starts with it again
    d.connected(5000);
    TEST_ASSERT_TRUE(d.atOnce());
    d.sent();
    TEST_ASSERT_FALSE(d.due(5000 + MQTT_DISCOVERY_AGAIN_MS)); // taken: not again on this connection
    d.disconnected();
    d.connected(100000); // a reconnection
    TEST_ASSERT_FALSE(d.atOnce());
    TEST_ASSERT_FALSE(d.due(100000 + MQTT_DISCOVERY_AGAIN_MS - 1));
    TEST_ASSERT_TRUE(d.due(100000 + MQTT_DISCOVERY_AGAIN_MS));
    d.disconnected();
    TEST_ASSERT_FALSE(d.due(900000)); // that connection is gone
    d.connected(1000000);
    d.changed(); // other entities, or another broker
    TEST_ASSERT_TRUE(d.atOnce());
}

// The discovery's text, generated again for each piece in fragments of any size: the pieces put end to end are the text
void test_a_text_sent_in_pieces_is_the_whole_text(void)
{
    char text[5000];
    for (size_t i = 0; i < sizeof(text); i++)
        text[i] = 'a' + (i * 7 + i / 26) % 26;
    const size_t pieces[4] = {1400, 1, 977, 5000}, fragments[4] = {1, 13, 700, 5000};
    for (size_t p : pieces)
        for (size_t f : fragments)
        {
            char got[5000], piece[5000];
            size_t done = 0, rounds = 0;
            if (p == 1 && f == 1)
                continue; // the same as the others, slowly
            while (done < sizeof(text) && rounds++ < 6000)
            {
                TextWindow w(piece, done, p);
                for (size_t at = 0; at < sizeof(text); at += f)
                    w.take(text + at, at + f <= sizeof(text) ? f : sizeof(text) - at);
                TEST_ASSERT_EQUAL(sizeof(text), w.at);
                TEST_ASSERT_EQUAL(done + p <= sizeof(text) ? p : sizeof(text) - done, w.kept);
                memcpy(got + done, piece, w.kept);
                done += w.kept;
            }
            TEST_ASSERT_EQUAL(sizeof(text), done);
            TEST_ASSERT_EQUAL_MEMORY(text, got, sizeof(text));
        }
}

int main(int, char **)
{
    UNITY_BEGIN();
    RUN_TEST(test_a_text_sent_in_pieces_is_the_whole_text);
    RUN_TEST(test_the_messages_after_a_connection_go_one_a_pass_and_wait_for_room);
    RUN_TEST(test_a_new_connection_starts_its_messages_over);
    RUN_TEST(test_a_message_that_waits_is_not_counted_as_lost);
    RUN_TEST(test_the_discovery_goes_at_once_until_the_broker_took_it_then_a_minute_after_a_reconnection);
    RUN_TEST(test_one_failed_write_ends_the_following_ones);
    RUN_TEST(test_a_message_goes_when_the_connection_has_room);
    RUN_TEST(test_messages_are_dropped_without_waiting_while_the_connection_takes_nothing);
    RUN_TEST(test_the_link_comes_back_and_the_clog_is_reported_once);
    RUN_TEST(test_a_connection_without_room_for_ten_seconds_is_to_be_closed);
    RUN_TEST(test_the_clock_wrapping_does_not_end_or_extend_a_clog);
    return UNITY_END();
}
