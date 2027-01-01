#ifndef ESPALTHERMA_STAGE_H
#define ESPALTHERMA_STAGE_H

// Where the main loop and the heat pump task are: when one of them gets stuck, the watchdog puts it in the
// restart cause (event history). Set before each step that can block.
volatile const char *loopStage = "starting";
volatile const char *hpStage = "starting";

#define LOOP_STAGE(s) (loopStage = (s))
#define HP_STAGE(s) (hpStage = (s))

// PubSubClient waits up to 10s on each write the broker does not take, and still reports "connected": the log
// alone is dozens of publishes a cycle, enough to freeze the main loop for minutes. After one failed write we
// stop publishing and the network manager drops the connection (it reconnects).
volatile bool mqttWriteFailed = false;

// mqtt.h: whether a message that may be lost (a log line, the values of a poll) can be written now, see mqttguard.h
bool mqttFlowOpen();
bool mqttDiscoverySending(); // mqtt.h: a long message is on its way, in pieces, and nothing goes in its middle

#endif
