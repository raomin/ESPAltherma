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

#endif
