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
// `lost` false: the message is not dropped but tried again later, so it is not counted among those not sent.
template <class Room>
bool flowOpen(MqttFlow &flow, unsigned long now, Room &&room, unsigned long *ended = nullptr, bool lost = true)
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
  if (lost)
    flow.held++;
  return false;
}

// What the board sends after a connection (its entities, "Online", the subscriptions) is some thirty messages.
// Sent in one go they fill the send buffer of a slow link, and the main loop stood in the network client's writes
// for 8 to 26 s, right after the connection that a bad link had just cost. They now go one per pass of the main
// loop, when the connection has room; one that has none is asked again at the next pass, at the same message.
struct MqttSetup
{
  int step = -1; // the next message, -1: nothing to send

  void start() { step = 0; }
  void stop() { step = -1; } // the connection is gone: the next one starts over
  bool pending() const { return step >= 0; }

  // `open()` says whether a message can be written now, `run(step)` sends the message of a step and returns false
  // when this board has none there. True once the last of the `count` steps is behind.
  template <class Open, class Run>
  bool advance(int count, Open &&open, Run &&run)
  {
    while (pending())
    {
      if (step >= count)
      {
        stop();
        return true;
      }
      if (!open())
        return false;
      if (run(step++))
        return false; // one message a pass
    }
    return false;
  }
};

// One piece of a long text that is generated again for each piece: what falls in [from, from + size) is kept in
// `out`. The discovery is sent that way: there is no room in memory for the whole of it, and a text generated
// straight into the connection cannot stop in the middle to let the main loop go on.
struct TextWindow
{
  char *out;
  size_t from, size;
  size_t at = 0, kept = 0; // read so far, and kept

  TextWindow(char *out, size_t from, size_t size) : out(out), from(from), size(size) {}
  void take(const char *data, size_t len)
  {
    size_t begin = from > at ? from - at : 0; // what of `data` comes before the window
    if (begin < len && kept < size)
    {
      size_t n = len - begin < size - kept ? len - begin : size - kept;
      for (size_t i = 0; i < n; i++)
        out[kept + i] = data[begin + i];
      kept += n;
    }
    at += len;
  }
};

// The Home Assistant discovery is one message of tens of KB, retained by the broker. It was sent again at every
// connection, so a link that had just failed got it first of all, and often failed again under it. The broker still
// has it after a reconnection: it is sent again (a broker can lose what it kept) once the connection has held for a
// minute. At the first connection, and as long as the broker never took the current one, it goes at once.
#define MQTT_DISCOVERY_AGAIN_MS 60000UL
struct DiscoveryResend
{
  bool held = false;    // the broker took the current discovery
  bool waiting = false; // to be sent again on this connection
  unsigned long since = 0;

  void changed() { held = false; }                       // the entities changed, or the broker did
  void sent() { held = true, waiting = false; }
  bool atOnce() const { return !held; }
  void connected(unsigned long now) { waiting = held, since = now; }
  void disconnected() { waiting = false; }
  bool due(unsigned long now) const { return waiting && now - since >= MQTT_DISCOVERY_AGAIN_MS; }
};

#endif
