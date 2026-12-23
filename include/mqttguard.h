#ifndef ESPALTHERMA_MQTTGUARD_H
#define ESPALTHERMA_MQTTGUARD_H

#include <stddef.h>

// One write the broker does not take is the last one of that connection. On a link gone bad the network client
// waits about 10 s before it gives a write up, and the MQTT library still says "connected": every message after
// it waited again. Right after a connection the board sends a dozen of them in a row (the discovery, the states,
// the subscriptions), which added up to 45, 52 and 94 s in the main loop on one installation, past the watchdog
// (#720). With this in front of the network client the first failed write raises `failed` and the following ones
// return at once; the network manager then closes the connection and starts it again.
template <class Write>
size_t guardedWrite(volatile bool &failed, size_t wanted, Write doWrite)
{
  if (failed)
    return 0;
  size_t written = doWrite();
  if (written != wanted)
    failed = true;
  return written;
}

// A connection that takes no data. When the link to the broker stops passing data (a WiFi that stalls for half a
// minute while it stays joined), what the board writes piles up in the connection's send buffer, about 5 KB. Once
// that is full the network client waits 10 s in a write before it gives up: the main loop stood still for those
// 10 s, in "log to MQTT" most of the time since the log is what the board writes most often, and the connection
// was then closed. A message that may be lost (a log line, the values of one poll: the next poll brings them
// again) is now only written when the connection has room for it, and is dropped otherwise. A connection that
// stays without room for MQTT_CLOG_LIMIT_MS is closed and opened again, as before but without the wait.
#define MQTT_ROOM_WAIT_MS 200U     // what such a message waits for room on a connection that had some so far
#define MQTT_CLOG_LIMIT_MS 10000UL // without room for that long: the connection is closed
#define MQTT_CLOG_SAID_MS 2000UL   // a shorter one is not worth a line in the event history

struct MqttFlow
{
  bool clogged = false;
  unsigned long since = 0; // when the connection stopped taking data
  unsigned held = 0;       // messages not sent since then

  void reset() { clogged = false; }
  bool expired(unsigned long now) const { return clogged && now - since >= MQTT_CLOG_LIMIT_MS; }
  // The connection takes data again: for how long it did not, in ms (0 when it was not clogged)
  unsigned long clear(unsigned long now)
  {
    if (!clogged)
      return 0;
    clogged = false;
    return now - since ? now - since : 1;
  }
};

// May a message that can be lost be written now? `room(ms)` says whether the connection takes data within ms: a
// connection that had room waits a moment for it (a burst of messages fills the buffer until the broker has
// acknowledged them), one known to be clogged is only asked. `ended` receives the length of a clog that ends here.
template <class Room>
bool flowOpen(MqttFlow &flow, unsigned long now, Room &&room, unsigned long *ended = nullptr)
{
  if (room(flow.clogged ? 0U : MQTT_ROOM_WAIT_MS))
  {
    unsigned long ms = flow.clear(now);
    if (ended != nullptr)
      *ended = ms;
    return true;
  }
  if (!flow.clogged)
  {
    flow.clogged = true;
    flow.since = now;
    flow.held = 0;
  }
  flow.held++;
  return false;
}

#endif
