#include <PubSubClient.h>
#include <EEPROM.h>
#include "restart.h"
#include "fwupdate.h"
#include "version.h"
#include "comm.h"
#include <esp_timer.h>

#include "topics.h"
#include "sgdiscovery.h"
#include "climatediscovery.h"
#include "relays.h"
#include "mqttjsonbuffer.h"
#include <atomic>

// Every topic and every Home Assistant id, from the configurable base topic (Settings > MQTT output)
MqttTopics mqttTopics;
IPAddress netIP(); // netmgr.h, included later

#define EEPROM_CHK 1
#define EEPROM_STATE 0
#define EEPROM_COOL 2 // the cooling demand relay: 1 when on

// The values message of a poll, for the time of its publish. It was a 7,120-byte buffer kept for as long as the
// firmware runs: it is now taken from the heap when a poll's values are published, with the room the selection
// needs (mqttValuesBegin), and given back after the publish (mqttValuesEnd). It is filled as before, and the values
// lock is released before the send as before.
char *jsonbuff = nullptr;
size_t jsonSize = 0;
bool mqttValuesOverflow=false;
std::atomic<bool> mqttValuesTooLarge{false};

#include <WiFiClientSecure.h>
#include "mqttguard.h"
WiFiClient plainClient;
WiFiClientSecure secureClient; // MQTT over TLS, a runtime option
PubSubClient client;
Client *mqttNet = &plainClient; // the network client under PubSubClient

#include <lwip/sockets.h>
MqttFlow mqttFlow;               // the broker's connection takes data, or not (mqttguard.h)
unsigned long mqttFlowEnded = 0; // a clog that just ended, in ms: the network manager writes it in the history

// Whether the broker's connection takes data within waitMs, which is whether its send buffer has room. True when
// that cannot be told: the write finds out.
static bool mqttRoom(unsigned waitMs)
{
  int fd = mqttNet == &plainClient ? plainClient.fd() : secureClient.fd();
  if (fd < 0)
    return true;
  fd_set w;
  FD_ZERO(&w);
  FD_SET(fd, &w);
  struct timeval tv;
  tv.tv_sec = 0;
  tv.tv_usec = (long)waitMs * 1000L;
  return select(fd + 1, nullptr, &w, nullptr, &tv) != 0;
}

static bool mqttFlowAsk(bool lost)
{
  unsigned long ended = 0;
  bool open = flowOpen(mqttFlow, millis(), mqttRoom, &ended, lost);
  if (ended)
    mqttFlowEnded = ended;
  return open;
}
bool mqttFlowOpen() { return mqttFlowAsk(true); }        // for a message that is dropped when it cannot go
static bool mqttFlowReady() { return mqttFlowAsk(false); } // for one that is tried again at the next pass

MqttSetup mqttSetup;             // what is sent after a connection, one message a pass (mqttguard.h)
DiscoveryResend mqttDiscovery;   // whether the broker has the Home Assistant discovery (mqttguard.h)

// The discovery is on its way, in pieces (below): nothing else may be written until its last byte. What can wait
// waits; what cannot has the rest of it sent first, in one go (MqttLink::write).
struct DiscoverySend;
static DiscoverySend *discoverySend = nullptr;
bool mqttDiscoverySending() { return discoverySend != nullptr; }
static bool discoveryWriting = false; // the piece being written is the discovery's own
static void mqttDiscoveryFinish();
static void mqttDiscoveryDrop();

// Whether a message of the main loop that can wait (a target's state, the update entity, the discovery) goes now
bool mqttReady() { return client.connected() && !mqttSetup.pending() && !mqttDiscoverySending() && mqttFlowReady(); }

// What fits the send buffer is queued without waiting: the network client waits for half of it to be free first.
// Only what does not fit waits as the network client does: 10 s, and 10 s more each time a part goes. Not under
// TLS, where the bytes of the message are not those of the socket.
static size_t mqttWriteNow(const uint8_t *buf, size_t size)
{
  int fd = mqttNet == &plainClient ? plainClient.fd() : -1;
  int sent = fd < 0 ? 0 : send(fd, buf, size, MSG_DONTWAIT);
  if (sent < 0)
    sent = 0;
  if ((size_t)sent == size)
    return size;
  return sent + mqttNet->write(buf + sent, size - sent);
}

// What PubSubClient writes through: the network client, with one failed write ending all the following ones
// (mqttguard.h). Everything else goes straight to the network client.
class MqttLink : public Client
{
public:
  int connect(IPAddress ip, uint16_t port) override
  {
    mqttWriteFailed = false; // a new connection starts clean
    mqttFlow.reset();
    return mqttNet->connect(ip, port);
  }
  int connect(const char *host, uint16_t port) override
  {
    mqttWriteFailed = false;
    mqttFlow.reset();
    return mqttNet->connect(host, port);
  }
  size_t write(uint8_t b) override { return write(&b, 1); }
  size_t write(const uint8_t *buf, size_t size) override
  {
    if (mqttDiscoverySending() && !discoveryWriting)
      mqttDiscoveryFinish(); // never a message in the middle of another
    return guardedWrite(mqttWriteFailed, size, [&]() { return mqttWriteNow(buf, size); });
  }
  int available() override { return mqttNet->available(); }
  int read() override { return mqttNet->read(); }
  int read(uint8_t *buf, size_t size) override { return mqttNet->read(buf, size); }
  int peek() override { return mqttNet->peek(); }
  void flush() override { mqttNet->flush(); }
  void stop() override { mqttNet->stop(); }
  uint8_t connected() override { return mqttNet->connected(); }
  operator bool() override { return (bool)*mqttNet; }
};
MqttLink mqttLink;

extern Converter converter;
extern CurveControl dhwControl, lwtControl, coolControl, addControl;
extern LimitControl limitControl;
static bool limitDiscoveryOn = false;   // the power limit entities are in Home Assistant
bool limitBlocked = false;              // heat asked under the limit and the compressor stays off (limitwatch.h)
static bool updateDiscoveryOn = false;  // the firmware update entity is in Home Assistant
static LimitKind limitDiscoveryKind = LIMIT_POWER;

// The target controls on MQTT (experimental, control.h), in the order of ControlKind: the entity's name and icon;
// the topics and the ids come from mqttTopics (ctlSet, ctlState, ctlAttrs, cfgCtl, ctlUniq, ctlEntity)
struct ControlNames
{
  const char *name, *icon;
};
static_assert(CONTROL_KIND_COUNT == TOPICS_TARGET_COUNT, "one set of topics per target control");
static const ControlNames CONTROL_NAMES[CONTROL_KIND_COUNT] = {{"Hot water target", "mdi:water-boiler"}, {"Leaving water target", "mdi:heating-coil"},
                                                               {"Cooling target", "mdi:snowflake-thermometer"}, {"Additional zone target", "mdi:heating-coil"}};
static const char *RESTORE_NAMES[CONTROL_KIND_COUNT] = {"Restore hot water curve", "Restore leaving water curve", "Restore cooling curve",
                                                        "Restore additional zone curve"};
static_assert(CONTROL_DHW == 0 && CONTROL_LWT == 1, "climate topic order");
enum ClimateMode { CLIMATE_UNKNOWN, CLIMATE_ABSENT, CLIMATE_READING, CLIMATE_CONTROL };
static ClimateMode climateMode[TOPICS_CLIMATE_COUNT] = {};
static bool climateSelected[TOPICS_CLIMATE_COUNT] = {}; // last poll, also while the control owns the target
bool controlDiscoveryOn[CONTROL_KIND_COUNT] = {}; // the number entity is published (with these limits)
int controlDiscoveryMin[CONTROL_KIND_COUNT] = {}, controlDiscoveryMax[CONTROL_KIND_COUNT] = {};
static CurveControl *const curveControls[CONTROL_KIND_COUNT] = {&dhwControl, &lwtControl, &coolControl, &addControl};
static bool controlEnabled(const CurveControl &c)
{
  switch (c.kind)
  {
  case CONTROL_LWT:
    return config.lwtTarget;
  case CONTROL_COOL:
    return config.coolTarget;
  case CONTROL_ADD:
    return config.addTarget;
  default:
    return config.dhwTarget;
  }
}
// When a control's entities leave Home Assistant: its option off, a hydro board software that is not mapped, a
// setpoint no longer weather dependent. Not a unit that does not answer for a moment: removing an entity also
// drops what its owner set on it (name, area), and it came back 30 s later.
static bool controlGone(const CurveControl &c)
{
  return !controlEnabled(c) || c.status == CONTROL_UNSUPPORTED || c.status == CONTROL_NOT_CURVE_MODE;
}

// One buffer for the discovery and control messages, which are built and published one after the other in the main
// loop: each had its own, kept for as long as the firmware runs (1400 + 960 + 720 + 720 + 960 bytes). The longest
// is the Smart Grid select: 839 bytes with the default base topic, 991 with the longest.
static char mqttDiscoveryJson[1400];

// The MQTT client's own buffer: the incoming commands and the short messages. It is taken from the heap for as
// long as the firmware runs, so it is kept small: a longer message is written straight to the connection.
#define MQTT_BUFFER_SIZE 2048

// Publishes, and flags a write the broker did not take (stage.h).
bool mqttPublish(const char *topic, const char *payload, bool retained = false)
{
  if (mqttWriteFailed || !client.connected())
    return false;
  size_t len = strlen(payload);
  if (MQTT_MAX_HEADER_SIZE + 2 + strlen(topic) + len <= client.getBufferSize())
  {
    if (client.publish(topic, (const uint8_t *)payload, len, retained))
      return true;
  }
  else if (client.beginPublish(topic, len, retained) && client.write((const uint8_t *)payload, len) == len && client.endPublish())
  { // larger than the buffer (the values): the header through the buffer, the payload as it is
    return true;
  }
  mqttWriteFailed = true;
  return false;
}

// Defined in main.cpp
void requestSurvey();
extern volatile bool discoveryDirty;
void valuesLock();
void valuesUnlock();
void statsAppendJson(char *buf, size_t size); // main.cpp: the computed statistics, as ATTR keys
void diiiAppendJson(char *buf, size_t size);  // main.cpp: the DIII E0/63 values of an HT outdoor unit (diii_comm.h)
void meterAppendJson(char *buf, size_t size); // main.cpp: the unit's own energy meter, where the hydro board is mapped

void eventAddf(const char *format, ...); // eventlog.h

// Takes the buffer of one values message, with room for its values and what the firmware adds. False when there
// is nobody to send it to, or no room in the heap: the values of this poll are then not sent over MQTT (said once
// in the event history). Main loop only.
bool mqttValuesBegin(size_t room)
{
  static bool noRoomSaid = false;
  free(jsonbuff); // never two at a time
  jsonbuff = nullptr;
  mqttValuesOverflow = false;
  if (mqttWriteFailed || !client.connected())
    return false;
  jsonbuff = (char *)malloc(room);
  if (jsonbuff == nullptr)
  {
    if (!noRoomSaid)
      eventAddf("MQTT values not sent: no memory for a message of %u bytes", (unsigned)room);
    noRoomSaid = true;
    return false;
  }
  noRoomSaid = false;
  jsonSize = room;
  strcpy(jsonbuff, config.jsonTable ? "[{" : "{");
  return true;
}

void mqttValuesEnd()
{
  free(jsonbuff);
  jsonbuff = nullptr;
  jsonSize = 0;
}

// Selects the (plain or TLS) network client and the broker, from the configuration, and derives every topic and
// Home Assistant id from the base topic.
void setupMqttClient()
{
  haHostname=config.hostname;
  mqttTopics.init(config.mqttBase, config.mqttClientId);
  haIdPrefix = mqttTopics.id;
  haDeviceId = mqttTopics.deviceId;
  haDeviceName = mqttTopics.deviceName;
  haAttrTopic = mqttTopics.attr;
  haLwtTopic = mqttTopics.lwt;
  mqttSerial.begin(&client, mqttTopics.log);
  if (config.mqttTls)
  {
    // Required to establish encrypted connections.
    // If you want to be more secure here, you can use the CA certificate to allow the wifi client to verify the other party. NOTE: If you use the CA certificate here, then you need to make sure to update it here regulary!
    secureClient.setInsecure();
    secureClient.setTimeout(5);
    mqttNet = &secureClient;
    client.setClient(mqttLink);
    Serial.printf("Wifi client timeout: %d\n", secureClient.getTimeout());
  }
  else
  {
    mqttNet = &plainClient;
    client.setClient(mqttLink);
    Serial.printf("Wifi client timeout: %d\n", plainClient.getTimeout());
  }
  client.setBufferSize(MQTT_BUFFER_SIZE);
  client.setServer(config.mqttServer, config.mqttPort);
  // 60 s instead of the library's 15: a main loop busy for a few seconds (a long publish on a slow link, a web
  // request) no longer costs the connection
  client.setKeepAlive(60);
  // 5 s instead of the library's 15 for the broker's answer to a connection: the main loop waits in there, and a
  // broker that takes the connection but never answers held it for 15 s at every attempt (#720)
  client.setSocketTimeout(5);
}

// Relay states, for the web interface
bool thermostatOn = false;
bool coolingOn = false;    // the cooling demand relay is closed
bool safetyActive = false; // the heat pump is stopped by the safety relay
int sgMode = 0;

int thermActiveState() { return config.thermActiveHigh ? HIGH : LOW; }
int coolActiveState() { return config.coolActiveHigh ? HIGH : LOW; }
// The cooling demand relay: a pin of its own, not the thermostat relay's
bool coolConfigured() { return config.coolPin >= 0 && config.coolPin != config.thermPin; }

// When the board last subscribed: a retained command reaches it within moments of that, at every connection
static unsigned long mqttSubscribedAt = 0;
#define MQTT_RESTART_QUIET_MS 10000UL

static bool mqttRestartCommand(const char *p)
{
  return strcasecmp(p, "R") == 0 || strcasecmp(p, "RESET") == 0 || strcasecmp(p, "REBOOT") == 0 || strcasecmp(p, "RESTART") == 0;
}

void eventAddf(const char *format, ...); // eventlog.h

// A discovery payload that did not fit its buffer is not sent: cut short it is invalid JSON, which Home Assistant
// drops without a word
static bool discoveryFits(int written, size_t size, const char *what)
{
  if (written >= 0 && (size_t)written < size)
    return true;
  mqttSerial.printf("Discovery of %s not sent: %d bytes for a buffer of %u\n", what, written, (unsigned)size);
  return false;
}

int sgActiveState() { return config.sgActiveHigh ? HIGH : LOW; }
int sgInactiveState() { return config.sgActiveHigh ? LOW : HIGH; }
int safetyActiveState() { return config.safetyActiveHigh ? HIGH : LOW; }

/*
 * Publishes a retained device discovery profile to MQTT, so Home Assistant can auto-configure our device and its sensors.
 */
void publishHomeAssistantDeviceDiscovery();

void sendValues()
{
  if (jsonbuff == nullptr)
    return; // no message for this poll (mqttValuesBegin)
  mqttSerial.printf("Sending values in MQTT.\n");
#if defined(ARDUINO_M5Stick_C_Plus2) || defined(ARDUINO_M5Stick_S3)
  //Add Power values
  // getBatteryVoltage returns battery voltage [mV] as an int16_t
  float batteryVoltage = (float) M5.Power.getBatteryVoltage() / 1000; // convert to V as a float
  snprintf(jsonbuff + strlen(jsonbuff),jsonSize - strlen(jsonbuff) , "\"%s\":\"%.3gV\",", "M5BatV", batteryVoltage);
#elif ARDUINO_M5Stick_C
  //Add M5 APX values
  { // the input in use: the 5V pin (ACIN, eg. powered from the X10A) or USB (VBUS)
    float acin = M5.Power.Axp192.getACINVoltage(), vbus = M5.Power.Axp192.getVBUSVoltage();
    bool pin = acin > vbus;
    snprintf(jsonbuff + strlen(jsonbuff),jsonSize - strlen(jsonbuff) , "\"%s\":\"%.3gV\",\"%s\":\"%gmA\",", "M5VIN", pin ? acin : vbus,"M5AmpIn", pin ? M5.Power.Axp192.getACINCurrent() : M5.Power.Axp192.getVBUSCurrent());
  }
  snprintf(jsonbuff + strlen(jsonbuff),jsonSize - strlen(jsonbuff) , "\"%s\":\"%.3gV\",\"%s\":\"%gmA\",", "M5BatV", M5.Power.Axp192.getBatteryVoltage(),"M5BatCur", M5.Power.Axp192.getBatteryChargeCurrent() - M5.Power.Axp192.getBatteryDischargeCurrent());
  snprintf(jsonbuff + strlen(jsonbuff),jsonSize - strlen(jsonbuff) , "\"%s\":\"%.3gmW\",", "M5BatPwr", M5.Power.Axp192.getBatteryPower());
#endif
  statsAppendJson(jsonbuff, jsonSize);
  diiiAppendJson(jsonbuff, jsonSize);
  meterAppendJson(jsonbuff, jsonSize);
  if (WiFi.status() == WL_CONNECTED) // not over Ethernet
    snprintf(jsonbuff + strlen(jsonbuff),jsonSize - strlen(jsonbuff) , "\"%s\":\"%ddBm\",", "WifiRSSI", WiFi.RSSI());
  snprintf(jsonbuff + strlen(jsonbuff),jsonSize - strlen(jsonbuff) , "\"%s\":\"%s\",", "IP", netIP().toString().c_str());
  snprintf(jsonbuff + strlen(jsonbuff),jsonSize - strlen(jsonbuff) , "\"%s\":\"%d\",", "FreeMem", ESP.getFreeHeap());
  snprintf(jsonbuff + strlen(jsonbuff),jsonSize - strlen(jsonbuff) , "\"%s\":\"%lu\",", "Uptime", (unsigned long)(millis() / 1000)); // seconds
  if (!mqttJsonFinish(jsonbuff,jsonSize,config.jsonTable,mqttValuesOverflow))
  {
    if (!mqttValuesTooLarge.exchange(true))
    {
      mqttSerial.println("MQTT values exceed the payload buffer; incomplete JSON discarded.");
      eventAddf("MQTT values too large; reduce selection or use individual topics");
    }
    mqttValuesEnd();
    return;
  }
  mqttValuesTooLarge=false;
  if (mqttFlowOpen()) // else these values are not sent: the next poll brings them again
    mqttPublish(mqttTopics.attr, jsonbuff);
  mqttValuesEnd();
}

// Removes every entity this base topic published from Home Assistant, and marks it offline: called before the
// base topic changes, so the old names do not linger as dead entities. Main loop only.
void mqttRetireDiscovery()
{
  if (!client.connected())
    return;
  const char *cfgs[] = {mqttTopics.cfgSensor, mqttTopics.cfgSwitch, mqttTopics.cfgSg, mqttTopics.cfgSafety,
                        mqttTopics.cfgLimit, mqttTopics.cfgLimitOn, mqttTopics.cfgUpdate, mqttTopics.cfgDevice,
                        mqttTopics.cfgCool};
  for (const char *t : cfgs)
    client.publish(t, "", true);
  const char *states[] = {mqttTopics.state, mqttTopics.safetyState, mqttTopics.detect, mqttTopics.updateTopic,
                          mqttTopics.coolState};
  for (const char *t : states)
    client.publish(t, "", true);
  for (int k = 0; k < CONTROL_KIND_COUNT; k++)
  {
    const char *target[] = {mqttTopics.cfgCtl[k], mqttTopics.cfgRestore[k], mqttTopics.ctlState[k], mqttTopics.ctlAttrs[k]};
    for (const char *t : target)
      client.publish(t, "", true);
  }
  for (const char *topic : mqttTopics.cfgClimate)
    client.publish(topic, "", true);
  client.publish(mqttTopics.lwt, "Offline", true);
}

void saveEEPROM(uint8_t state){
    EEPROM.write(EEPROM_STATE,state);
    EEPROM.commit();
}

void readEEPROM(){
  if ('R' == EEPROM.read(EEPROM_CHK)){
    if (config.thermPin >= 0){
      digitalWrite(config.thermPin,EEPROM.read(EEPROM_STATE));
    }
    thermostatOn = EEPROM.read(EEPROM_STATE) == thermActiveState();
    mqttSerial.printf("Restoring previous state: %s",(EEPROM.read(EEPROM_STATE) == thermActiveState())? "On":"Off" );
    // The cooling demand as it was (1: on; anything else, like the 0xFF of a board that never had it: off). Never
    // with the heating demand: the heating one wins
    coolingOn = coolConfigured() && EEPROM.read(EEPROM_COOL) == 1 && !(config.thermPin >= 0 && thermostatOn);
  }
  else{
    mqttSerial.printf("EEPROM not initialized (%d). Initializing...",EEPROM.read(EEPROM_CHK));
    EEPROM.write(EEPROM_CHK,'R');
    EEPROM.write(EEPROM_STATE,!thermActiveState());
    EEPROM.commit();
    if (config.thermPin >= 0){
      digitalWrite(config.thermPin,!thermActiveState());
    }
  }
  if (coolConfigured())
    digitalWrite(config.coolPin, coolingOn ? coolActiveState() : !coolActiveState()); // its level before it becomes an output
}

// The cooling demand relay to its state: the pin, the state kept for the next start, the state told to the broker
static void coolApply()
{
  if (!coolConfigured())
    return;
  digitalWrite(config.coolPin, coolingOn ? coolActiveState() : !coolActiveState());
  if (EEPROM.read(EEPROM_COOL) != (coolingOn ? 1 : 0))
  {
    EEPROM.write(EEPROM_COOL, coolingOn ? 1 : 0);
    EEPROM.commit();
  }
  client.publish(mqttTopics.coolState, coolingOn ? "ON" : "OFF", true);
}

// The Smart Grid relays keep their state through a broker reconnect or a Home Assistant restart, so the
// reported mode is the real one, retained: Home Assistant shows it again after its own restart.
void publishSgState()
{
  char s[2] = {(char)('0' + sgMode), 0};
  client.publish(mqttTopics.sgState, s, true);
}

// The messages that follow a connection, one a step (MqttSetup). False: this board has none at that step. The buffer
// is shared with the other discovery messages: each is built and sent within one call.
enum MqttSetupStep
{
  SETUP_SENSORS,
  SETUP_ONLINE,
  SETUP_SWITCH,
  SETUP_COOL,
  SETUP_COOL_STATE,
  SETUP_COOL_SUB,
  SETUP_DISCOVERY,
  SETUP_POWER_SUB,
  SETUP_DETECT_SUB,
  SETUP_SG,
  SETUP_SG_SUB,
  SETUP_SG_STATE,
  SETUP_SAFETY,
  SETUP_SAFETY_SUB,
  SETUP_SERIAL_SUB,
  SETUP_LIMIT,
  SETUP_LIMIT_ON,
  SETUP_CONTROLS, // two steps for each target control
  SETUP_COUNT = SETUP_CONTROLS + 2 * CONTROL_KIND_COUNT
};

static bool mqttSetupStep(int step)
{
  auto &json = mqttDiscoveryJson;
  if (step >= SETUP_CONTROLS)
  {
    // Target controls (experimental): the number entities follow the controls' state, published by the main loop
    CurveControl *c = curveControls[(step - SETUP_CONTROLS) / 2];
    bool second = (step - SETUP_CONTROLS) % 2;
    if (!second)
    {
      if (c->kind < TOPICS_CLIMATE_COUNT)
        climateMode[c->kind] = CLIMATE_UNKNOWN;
      controlDiscoveryOn[c->kind] = false;
      c->changed = true;
      if (controlEnabled(*c))
        client.subscribe(mqttTopics.ctlSet[c->kind]);
      else
        client.publish(mqttTopics.cfgCtl[c->kind], "", true); // option off: remove the entities from HA
      return true;
    }
    if (controlEnabled(*c))
      return false;
    client.publish(mqttTopics.cfgRestore[c->kind], "", true);
    return true;
  }
  switch (step)
  {
  case SETUP_SENSORS:
  {
    int sensorLen = boardSensorDiscovery(json, sizeof(json), mqttTopics, BOARD_NAME); // with the board as the device's model
    if (!discoveryFits(sensorLen, sizeof(json), "the AlthermaSensors entity"))
      return false;
    client.publish(mqttTopics.cfgSensor, json, true);
    return true;
  }
  case SETUP_ONLINE:
    client.publish(mqttTopics.lwt, "Online", true);
    return true;
  case SETUP_SWITCH:
    if (config.thermPin < 0)
    {
      client.publish(mqttTopics.cfgSwitch, "", true); // no thermostat relay: remove the switch from HA
      return true;
    }
    if (mqttTopics.legacy) // the legacy switch had no unique id: keep it so for the default base
      snprintf(json, sizeof(json), "{\"name\":\"Altherma\",\"cmd_t\":\"~/POWER\",\"stat_t\":\"~/STATE\",\"pl_off\":\"OFF\",\"pl_on\":\"ON\",\"~\":\"%s\"}",
               mqttTopics.base);
    else // a second board needs its own entity
      snprintf(json, sizeof(json), "{\"name\":\"Altherma\",\"cmd_t\":\"~/POWER\",\"stat_t\":\"~/STATE\",\"pl_off\":\"OFF\",\"pl_on\":\"ON\",\"~\":\"%s\","
               "\"uniq_id\":\"%s_thermostat\",\"device\":{\"identifiers\":[\"%s\"],\"name\":\"%s\"}}",
               mqttTopics.base, mqttTopics.id, mqttTopics.relayDeviceId, mqttTopics.relayDeviceName);
    client.publish(mqttTopics.cfgSwitch, json, true);
    return true;
  case SETUP_COOL:
  {
    if (!coolConfigured())
    {
      client.publish(mqttTopics.cfgCool, "", true);
      return true;
    }
    // The cooling demand relay, a switch next to the thermostat one
    int coolLen = snprintf(json, sizeof(json),
             "{\"name\":\"Altherma Cooling\",\"cmd_t\":\"~/COOL\",\"stat_t\":\"~/COOL_STATE\",\"pl_off\":\"OFF\",\"pl_on\":\"ON\",\"~\":\"%s\","
             "\"uniq_id\":\"%s_cooling\",\"icon\":\"mdi:snowflake\",\"device\":{\"identifiers\":[\"%s\"],\"name\":\"%s\"}}",
             mqttTopics.base, mqttTopics.id, mqttTopics.relayDeviceId, mqttTopics.relayDeviceName);
    if (!discoveryFits(coolLen, sizeof(json), "the cooling switch"))
      return false;
    client.publish(mqttTopics.cfgCool, json, true);
    return true;
  }
  case SETUP_COOL_STATE:
    if (!coolConfigured())
      return false;
    client.publish(mqttTopics.coolState, coolingOn ? "ON" : "OFF", true);
    return true;
  case SETUP_COOL_SUB:
    if (!coolConfigured())
      return false;
    client.subscribe(mqttTopics.cool);
    return true;
  case SETUP_DISCOVERY:
    mqttDiscovery.connected(millis());
    if (!mqttDiscovery.atOnce())
      return false; // the broker has it: sent again once this connection has held (main.cpp)
    discoveryDirty = false; // this one carries the changes too
    publishHomeAssistantDeviceDiscovery();
    return true;
  case SETUP_POWER_SUB:
    client.subscribe(mqttTopics.power);
    mqttSubscribedAt = millis();
    return true;
  case SETUP_DETECT_SUB:
    client.subscribe(mqttTopics.detectRun);
    return true;
  case SETUP_SG:
  {
    if (!smartGridConfigured())
    {
      client.publish(mqttTopics.cfgSg, "", true); // empty and retained: the entity goes from HA
      return true;
    }
    int sgLen = smartGridDiscovery(json, sizeof(json), mqttTopics, BOARD_NAME);
    if (!discoveryFits(sgLen, sizeof(json), "the Smart Grid select"))
      return false;
    client.publish(mqttTopics.cfgSg, json, true);
    return true;
  }
  case SETUP_SG_SUB:
    if (!smartGridConfigured())
      return false;
    client.subscribe(mqttTopics.sgSet);
    return true;
  case SETUP_SG_STATE:
    if (!smartGridConfigured())
      return false;
    publishSgState();
    return true;
  case SETUP_SAFETY:
    if (config.safetyPin < 0)
      return false;
    if (mqttTopics.legacy)
      snprintf(json, sizeof(json), "{\"name\":\"Altherma Safety\",\"cmd_t\":\"~/SAFETY\",\"stat_t\":\"~/SAFETY_STATE\",\"pl_off\":\"0\",\"pl_on\":\"1\",\"~\":\"%s\"}",
               mqttTopics.base);
    else
      snprintf(json, sizeof(json), "{\"name\":\"Altherma Safety\",\"cmd_t\":\"~/SAFETY\",\"stat_t\":\"~/SAFETY_STATE\",\"pl_off\":\"0\",\"pl_on\":\"1\",\"~\":\"%s\","
               "\"uniq_id\":\"%s_safety\",\"device\":{\"identifiers\":[\"%s\"],\"name\":\"%s\"}}",
               mqttTopics.base, mqttTopics.id, mqttTopics.relayDeviceId, mqttTopics.relayDeviceName);
    client.publish(mqttTopics.cfgSafety, json, true);
    return true;
  case SETUP_SAFETY_SUB:
    if (config.safetyPin < 0)
      return false;
    client.subscribe(mqttTopics.safety);
    return true;
  case SETUP_SERIAL_SUB: // DebugSerial - MQTT<>Serial gateway
    if (!config.debugSerial)
      return false;
    client.subscribe(mqttTopics.serialTx);
    return true;
  case SETUP_LIMIT:
    limitDiscoveryOn = false;
    limitControl.changed = true;
    updateDiscoveryOn = false; // the update entity is published again by the main loop
    fwUpdate.dirty = true;
    if (config.powerLimit)
      client.subscribe(mqttTopics.limitSet);
    else
      client.publish(mqttTopics.cfgLimit, "", true);
    return true;
  case SETUP_LIMIT_ON:
    if (config.powerLimit)
      client.subscribe(mqttTopics.limitOnSet);
    else
      client.publish(mqttTopics.cfgLimitOn, "", true);
    return true;
  }
  return false;
}

// One connection attempt. On success the discovery messages and the subscriptions follow, one a pass (mqttLoop).
bool mqttConnectOnce()
{
    mqttSerial.print("Attempting MQTT connection...");
    mqttSetup.stop();
    mqttDiscovery.disconnected();
    mqttDiscoveryDrop();
    if (client.connect(mqttTopics.clientId, config.mqttUser, config.mqttPwd, mqttTopics.lwt, 0, true, "Offline"))
    {
      mqttSerial.println("connected!");
      mqttSetup.start();
      return true;
    }
    mqttSerial.printf("failed, rc=%d, try again in 5 seconds", client.state());
    return false;
}

void callbackTherm(byte *payload, unsigned int length)
{
  payload[length] = '\0';

  // Is it ON or OFF?
  // Ok I'm not super proud of this, but it works :p
  if (config.thermPin < 0 && payload[0] != 'R')
  {
    mqttSerial.println("No thermostat relay configured, ignoring");
  }
  else if (length >= 2 && payload[1] == 'F') // length: an empty payload (a retained message being cleared) leaves the
  { //turn off                                 // previous message's second letter in the buffer
    digitalWrite(config.thermPin, !thermActiveState());
    saveEEPROM(!thermActiveState());
    thermostatOn = false;
    client.publish(mqttTopics.state, "OFF", true);
    mqttSerial.println("Turned OFF");
  }
  else if (length >= 2 && payload[1] == 'N')
  { //turn on
    if (demandSwitch(thermostatOn, coolingOn, true))
    {
      coolApply(); // the cooling contact opens first: the unit never sees both demands
      mqttSerial.println("Cooling demand released");
    }
    digitalWrite(config.thermPin, thermActiveState());
    saveEEPROM(thermActiveState());
    thermostatOn = true;
    client.publish(mqttTopics.state, "ON", true);
    mqttSerial.println("Turned ON");
  }
  else if (mqttRestartCommand((const char *)payload)) // R, RESET, REBOOT or RESTART, nothing that merely starts with R
  {
    // A retained command would come back at every connection and restart the board for ever: one that arrives
    // within moments of subscribing is the broker's copy, not a request
    if (millis() - mqttSubscribedAt < MQTT_RESTART_QUIET_MS)
      mqttSerial.println("Restart command ignored: it is retained on the broker, clear it there");
    else
    {
      mqttSerial.println("Rebooting");
      delay(100);
      restart_board("Restart requested over MQTT");
    }
  }
  else
  {
    mqttSerial.printf("Unknown message: %s\n", payload);
  }
}

#include "sgcontrol.h"

// The cooling demand relay: ON or OFF. Switching it on releases the heating demand first.
void callbackCool(byte *payload, unsigned int length)
{
  payload[length] = '\0';
  bool on = strcasecmp((const char *)payload, "ON") == 0;
  if (!on && strcasecmp((const char *)payload, "OFF") != 0)
  {
    mqttSerial.printf("Unknown message: %s\n", payload);
    return;
  }
  if (demandSwitch(coolingOn, thermostatOn, on))
  {
    // the heating contact opens first: the unit never sees both demands
    if (config.thermPin >= 0)
      digitalWrite(config.thermPin, !thermActiveState());
    saveEEPROM(!thermActiveState());
    client.publish(mqttTopics.state, "OFF", true);
    mqttSerial.println("Heating demand released");
  }
  coolApply();
  mqttSerial.println(on ? "Cooling demand ON" : "Cooling demand OFF");
}

void callbackSafety(byte *payload, unsigned int length)
{
  payload[length] = '\0';

  if (payload[0] == '0')
  {
    // Set Safety relay to OFF
    digitalWrite(config.safetyPin, !safetyActiveState());
    safetyActive = false;
    client.publish(mqttTopics.safetyState, "0", true);
  }
  else if (payload[0] == '1')
  {
    // Set Safety relay to ON
    digitalWrite(config.safetyPin, safetyActiveState());
    safetyActive = true;
    client.publish(mqttTopics.safetyState, "1", true);
  }
  else
  {
    mqttSerial.printf("Unknown message: %s\n", payload);
  }
}

void callbackDebugSerial(byte *payload, unsigned int length)
{
  payload[length] = '\0';
  
  serialLock(); // The heat pump task must not query while we use the link
  // Send message to serial port
  MySerial.write(payload, length);
  MySerial.flush();
  
  // Wait for response with timeout
  unsigned long startTime = millis();
  const unsigned long timeout = 1000; // 1 second timeout
  byte responseBuffer[256]; // Buffer to store raw binary data
  int responseLength = 0;
  
  while (millis() - startTime < timeout && responseLength < sizeof(responseBuffer))
  {
    if (MySerial.available())
    {
      responseBuffer[responseLength++] = MySerial.read();
      
      // Reset timeout if we're still receiving data
      startTime = millis();
    }
    
    // Allow other operations during waiting
    client.loop();
    ArduinoOTA.handle();
    yield();
  }
  serialUnlock();
  
  // Publish response if we got any data, encoded as hex string
  if (responseLength > 0)
  {
    String hexResponse = "";
    for (int i = 0; i < responseLength; i++)
    {
      if (i > 0) hexResponse += " ";
      if (responseBuffer[i] < 0x10) hexResponse += "0";
      hexResponse += String(responseBuffer[i], HEX);
    }
    hexResponse.toUpperCase();
    
    client.publish(mqttTopics.serialRx, hexResponse.c_str());
  }
}


// The power limit requested over MQTT: a value in kW or A (the unit's kind), or ON/OFF on the switch topic.
void callbackLimit(byte *payload, unsigned int length, bool onOff)
{
  payload[length] = '\0';
  if (limitControl.status != CONTROL_READY)
  {
    mqttSerial.printf("Power limit: not available (%s)\n", controlStatusName(limitControl.status));
    return;
  }
  if (onOff)
  {
    if (strcasecmp((const char *)payload, "ON") == 0)
      limitControl.requestOn(true);
    else if (strcasecmp((const char *)payload, "OFF") == 0)
      limitControl.requestOn(false);
    else
      mqttSerial.printf("Power limit: ignored '%s'\n", payload);
    return;
  }
  char *end = nullptr;
  float value = strtof((const char *)payload, &end);
  if (end == (const char *)payload || value < limitControl.minLimit || value > limitControl.maxLimit)
  {
    mqttSerial.printf("Power limit: ignored '%s'\n", payload);
    return;
  }
  limitControl.request(value);
}

// A target requested over MQTT: a whole number of degrees, applied by the heat pump task.
void callbackControl(CurveControl &c, byte *payload, unsigned int length)
{
  const char *name = CONTROL_NAMES[c.kind].name;
  payload[length] = '\0';
  if (strcasecmp((const char *)payload, "restore") == 0)
  {
    if (c.status != CONTROL_READY)
      mqttSerial.printf("%s: not available (%s)\n", name, controlStatusName(c.status));
    else if (c.origA < 0)
      mqttSerial.printf("%s: no curve to restore\n", name);
    else
    {
      eventAddf("%s: the unit's curve asked back over MQTT", name);
      c.requestRestore();
    }
    return;
  }
  char *end = nullptr;
  long value = strtol((const char *)payload, &end, 10);
  if (end == (const char *)payload || value < 5 || value > 90)
  {
    mqttSerial.printf("%s: ignored '%s'\n", name, payload);
    return;
  }
  if (c.status != CONTROL_READY)
  {
    mqttSerial.printf("%s: not available (%s)\n", name, controlStatusName(c.status));
    return;
  }
  c.request((int)value);
}

// A retained config must also be cleared after a restart with a different selection.
static void publishClimateConfig(int k, ClimateMode mode, int low = 0, int high = 90)
{
  if (mode == climateMode[k] && mode != CLIMATE_CONTROL)
    return;
  auto &json = mqttDiscoveryJson;
  json[0] = 0;
  if (mode != CLIMATE_ABSENT)
  {
    int len = climateDiscovery(json, sizeof(json), mqttTopics, k, mode == CLIMATE_CONTROL, low, high);
    if (!discoveryFits(len, sizeof(json), "water thermostat"))
      return;
  }
  if (mqttPublish(mqttTopics.cfgClimate[k], json, true))
    climateMode[k] = mode;
}

static void publishClimateReading(int k, bool selected, float target, float current)
{
  char value[16];
  climateSelected[k] = selected;
  // At reconnect a ready control publishes its config later in this loop.
  const CurveControl &control = *curveControls[k];
  if (!controlDiscoveryOn[k] && !(controlEnabled(control) && control.status == CONTROL_READY))
  {
    publishClimateConfig(k, selected ? CLIMATE_READING : CLIMATE_ABSENT);
    if (!selected)
      return;
    snprintf(value, sizeof(value), "%.1f", target);
    mqttPublish(mqttTopics.climateReading[k], isfinite(target) ? value : "None");
  }
  snprintf(value, sizeof(value), "%.1f", current);
  mqttPublish(mqttTopics.climateCurrent[k], isfinite(current) ? value : "None");
}

// The number entity, its state and its attributes: created when the control is ready, removed when it is not.
// Main loop only.
void publishControl(CurveControl &c)
{
  int k = c.kind;
  bool ready = controlEnabled(c) && c.status == CONTROL_READY;
  bool &on = controlDiscoveryOn[c.kind];
  if (ready && (!on || controlDiscoveryMin[c.kind] != c.minTarget || controlDiscoveryMax[c.kind] != c.maxTarget))
  {
    // Same device as the readings (homeassistant.cpp): its identifier and its name, which Home Assistant
    // requires in every entity that shares a device. def_ent_id fixes the entity id, like the readings do.
    auto &json = mqttDiscoveryJson; // 515 bytes with the default base topic, 697 with the longest
    int jsonLen = snprintf(json, sizeof(json),
             "{\"name\":\"%s\",\"uniq_id\":\"%s\",\"def_ent_id\":\"%s\",\"cmd_t\":\"%s\",\"stat_t\":\"%s\",\"json_attr_t\":\"%s\","
             "\"avty_t\":\"%s\",\"pl_avail\":\"Online\",\"pl_not_avail\":\"Offline\","
             "\"min\":%d,\"max\":%d,\"step\":1,\"unit_of_meas\":\"°C\",\"dev_cla\":\"temperature\",\"mode\":\"box\","
             "\"icon\":\"%s\",\"dev\":{\"ids\":\"%s\",\"name\":\"%s\"}}",
             CONTROL_NAMES[k].name, mqttTopics.ctlUniq[k], mqttTopics.ctlEntity[k], mqttTopics.ctlSet[k], mqttTopics.ctlState[k], mqttTopics.ctlAttrs[k],
             mqttTopics.lwt, c.minTarget, c.maxTarget, CONTROL_NAMES[k].icon, mqttTopics.deviceId, mqttTopics.deviceName);
    if (discoveryFits(jsonLen, sizeof(json), CONTROL_NAMES[k].name))
      mqttPublish(mqttTopics.cfgCtl[k], json, true);
    on = true;
    if (k < TOPICS_CLIMATE_COUNT)
      publishClimateConfig(k, CLIMATE_CONTROL, c.minTarget, c.maxTarget);
    controlDiscoveryMin[c.kind] = c.minTarget;
    controlDiscoveryMax[c.kind] = c.maxTarget;
  }
  else if (on && controlGone(c))
  {
    mqttPublish(mqttTopics.cfgCtl[k], "", true); // removes the entity
    if (k < TOPICS_CLIMATE_COUNT)
      publishClimateConfig(k, climateSelected[k] ? CLIMATE_READING : CLIMATE_ABSENT);
    on = false;
  }
  if (ready && c.target >= 0)
  {
    char value[8], attrs[200];
    snprintf(value, sizeof(value), "%d", c.target);
    mqttPublish(mqttTopics.ctlState[k], value, true);
    // What the thermostat really aims for, the unit's own maximum, and the second point of the curve
    snprintf(attrs, sizeof(attrs), "{\"effective\":%d,\"ceiling\":%d,\"curve_low\":%d,\"saved\":%d,\"min\":%d,\"max\":%d,\"curve_orig_hi\":%d,\"curve_orig_lo\":%d,\"restoring\":%s,\"ram_only\":%s,\"held\":%d}",
             c.effective, c.ceiling, c.targetLo, c.saved, c.minTarget, c.maxTarget, c.origA, c.origB, c.restoring ? "true" : "false",
             c.ramOnly ? "true" : "false", c.held);
    mqttPublish(mqttTopics.ctlAttrs[k], attrs, true);
  }
  // The "restore the unit's curve" button: present while a curve from before the first write is known
  static bool restoreOn[CONTROL_KIND_COUNT] = {};
  bool restorable = ready && c.origA >= 0;
  if (restorable && !restoreOn[k])
  {
    auto &json = mqttDiscoveryJson; // 400 to 540 bytes
    int jsonLen = snprintf(json, sizeof(json),
             "{\"name\":\"%s\",\"uniq_id\":\"%s\",\"def_ent_id\":\"%s\",\"cmd_t\":\"%s\",\"pl_prs\":\"restore\","
             "\"avty_t\":\"%s\",\"pl_avail\":\"Online\",\"pl_not_avail\":\"Offline\",\"icon\":\"mdi:backup-restore\","
             "\"dev\":{\"ids\":\"%s\",\"name\":\"%s\"}}",
             RESTORE_NAMES[k], mqttTopics.restoreUniq[k], mqttTopics.restoreEntity[k], mqttTopics.ctlSet[k],
             mqttTopics.lwt, mqttTopics.deviceId, mqttTopics.deviceName);
    if (discoveryFits(jsonLen, sizeof(json), RESTORE_NAMES[k]))
      mqttPublish(mqttTopics.cfgRestore[k], json, true);
    restoreOn[k] = true;
  }
  else if (restoreOn[k] && (controlGone(c) || (ready && c.origA < 0)))
  {
    mqttPublish(mqttTopics.cfgRestore[k], "", true);
    restoreOn[k] = false;
  }
}

// The firmware update entity: "Firmware" under the device, on when the ESPAltherma site has a newer build than this
// one (update.h, the daily check). Home Assistant shows it under Settings → Updates; the installation stays on the
// board's web page, so there is no command topic. Removed when the daily check is off. Main loop only.
void publishUpdateEntity()
{
  if (!config.updateCheck)
  {
    if (updateDiscoveryOn)
    {
      mqttPublish(mqttTopics.cfgUpdate, "", true);
      mqttPublish(mqttTopics.updateTopic, "", true);
      updateDiscoveryOn = false;
    }
    return;
  }
  if (!fwUpdate.checked)
    return;
  auto &json = mqttDiscoveryJson; // 406 to 546 bytes
  if (!updateDiscoveryOn)
  {
    int jsonLen = snprintf(json, sizeof(json),
             "{\"name\":\"Firmware\",\"uniq_id\":\"%s\",\"def_ent_id\":\"%s\",\"stat_t\":\"%s\",\"dev_cla\":\"firmware\",\"ent_cat\":\"config\","
             "\"title\":\"ESPAltherma\",\"release_url\":\"https://github.com/raomin/ESPAltherma/releases\","
             "\"avty_t\":\"%s\",\"pl_avail\":\"Online\",\"pl_not_avail\":\"Offline\",\"dev\":{\"ids\":\"%s\",\"name\":\"%s\"}}",
             mqttTopics.updateUniq, mqttTopics.updateEntity, mqttTopics.updateTopic, mqttTopics.lwt, mqttTopics.deviceId, mqttTopics.deviceName);
    if (!discoveryFits(jsonLen, sizeof(json), "the firmware update") || !mqttPublish(mqttTopics.cfgUpdate, json, true))
      return;
    updateDiscoveryOn = true;
  }
  snprintf(json, sizeof(json), "{\"installed_version\":\"%s\",\"latest_version\":\"%s\"}", ESPALTHERMA_VERSION,
           fwUpdate.available ? fwUpdate.latest : ESPALTHERMA_VERSION);
  mqttPublish(mqttTopics.updateTopic, json, true);
}

// The power limit: a number entity (kW or A, the unit's kind) and a switch, created when the control is ready,
// removed when it is not. Main loop only.
void publishLimit()
{
  LimitControl &c = limitControl;
  bool ready = config.powerLimit && c.status == CONTROL_READY;
  const char *unit = c.kind == LIMIT_POWER ? "kW" : "A";
  if (ready && (!limitDiscoveryOn || limitDiscoveryKind != c.kind))
  {
    auto &json = mqttDiscoveryJson; // 485 to 667 bytes
    int jsonLen = snprintf(json, sizeof(json),
             "{\"name\":\"Power limit\",\"uniq_id\":\"%s\",\"def_ent_id\":\"%s\",\"cmd_t\":\"%s\",\"stat_t\":\"%s\",\"json_attr_t\":\"%s\","
             "\"avty_t\":\"%s\",\"pl_avail\":\"Online\",\"pl_not_avail\":\"Offline\","
             "\"min\":%.1f,\"max\":%.1f,\"step\":%s,\"unit_of_meas\":\"%s\",\"mode\":\"box\",\"icon\":\"mdi:speedometer-slow\","
             "\"dev\":{\"ids\":\"%s\",\"name\":\"%s\"}}",
             mqttTopics.limitUniq, mqttTopics.limitEntity, mqttTopics.limitSet, mqttTopics.limitState, mqttTopics.limitAttrs,
             mqttTopics.lwt, c.minLimit, c.maxLimit, c.kind == LIMIT_POWER ? "0.5" : "1", unit, mqttTopics.deviceId, mqttTopics.deviceName);
    if (discoveryFits(jsonLen, sizeof(json), "the power limit"))
      mqttPublish(mqttTopics.cfgLimit, json, true);
    jsonLen = snprintf(json, sizeof(json),
             "{\"name\":\"Power limit on\",\"uniq_id\":\"%s\",\"def_ent_id\":\"%s\",\"cmd_t\":\"%s\",\"stat_t\":\"%s\","
             "\"avty_t\":\"%s\",\"pl_avail\":\"Online\",\"pl_not_avail\":\"Offline\",\"icon\":\"mdi:speedometer-slow\","
             "\"dev\":{\"ids\":\"%s\",\"name\":\"%s\"}}",
             mqttTopics.limitOnUniq, mqttTopics.limitOnEntity, mqttTopics.limitOnSet, mqttTopics.limitOnState,
             mqttTopics.lwt, mqttTopics.deviceId, mqttTopics.deviceName);
    if (discoveryFits(jsonLen, sizeof(json), "the power limit switch"))
      mqttPublish(mqttTopics.cfgLimitOn, json, true);
    limitDiscoveryOn = true;
    limitDiscoveryKind = c.kind;
  }
  else if (limitDiscoveryOn && (!config.powerLimit || c.status == CONTROL_UNSUPPORTED))
  {
    mqttPublish(mqttTopics.cfgLimit, "", true);
    mqttPublish(mqttTopics.cfgLimitOn, "", true);
    limitDiscoveryOn = false;
  }
  if (ready)
  {
    char value[16], attrs[192];
    float shown = c.on && c.value >= 0 ? c.value : c.limit;
    snprintf(value, sizeof(value), "%.1f", shown);
    mqttPublish(mqttTopics.limitState, value, true);
    mqttPublish(mqttTopics.limitOnState, c.on ? "ON" : "OFF", true);
    snprintf(attrs, sizeof(attrs), "{\"active\":%.1f,\"unit_limit\":%.1f,\"enable\":%d,\"kind\":\"%s\",\"min\":%.1f,\"max\":%.1f,\"blocked\":%s}",
             c.active, c.limit, c.enable, unit, c.minLimit, c.maxLimit, limitBlocked ? "true" : "false");
    mqttPublish(mqttTopics.limitAttrs, attrs, true);
  }
}

void callback(char *topic, byte *payload, unsigned int length)
{
  // the payload is not terminated yet, its handlers do it (#598); mqttSerial only queues the line
  mqttSerial.printf("Message arrived [%s] : %.*s\n", topic, (int)length, (const char *)payload);

  if (strcmp(topic, mqttTopics.power) == 0)
  {
    callbackTherm(payload, length);
  }
  else if (strcmp(topic, mqttTopics.detectRun) == 0)
  {
    mqttSerial.println("Heat pump survey requested");
    requestSurvey();
  }
  else if (smartGridConfigured() && strcmp(topic, mqttTopics.sgSet) == 0)
  {
    callbackSg(payload, length);
  }
  else if (config.safetyPin >= 0 && strcmp(topic, mqttTopics.safety) == 0)
  {
    callbackSafety(payload, length);
  }
  else if (coolConfigured() && strcmp(topic, mqttTopics.cool) == 0)
  {
    callbackCool(payload, length);
  }
  else if (config.debugSerial && strcmp(topic, mqttTopics.serialTx) == 0)
  {
    callbackDebugSerial(payload, length);
  }
  else if (config.dhwTarget && strcmp(topic, mqttTopics.ctlSet[CONTROL_DHW]) == 0)
  {
    callbackControl(dhwControl, payload, length);
  }
  else if (config.lwtTarget && strcmp(topic, mqttTopics.ctlSet[CONTROL_LWT]) == 0)
  {
    callbackControl(lwtControl, payload, length);
  }
  else if (config.coolTarget && strcmp(topic, mqttTopics.ctlSet[CONTROL_COOL]) == 0)
  {
    callbackControl(coolControl, payload, length);
  }
  else if (config.addTarget && strcmp(topic, mqttTopics.ctlSet[CONTROL_ADD]) == 0)
  {
    callbackControl(addControl, payload, length);
  }
  else if (config.powerLimit && strcmp(topic, mqttTopics.limitSet) == 0)
  {
    callbackLimit(payload, length, false);
  }
  else if (config.powerLimit && strcmp(topic, mqttTopics.limitOnSet) == 0)
  {
    callbackLimit(payload, length, true);
  }

  else
  {
    mqttSerial.printf("Unknown topic: %s\n", topic);
  }
}

HaAnnounced haAnnounced; // the components of the last device discovery sent (haremoval.h)

// The discovery being sent: what it is made of, and how far it is. Its text, 20 to 50 KB, is generated again for each
// piece and only the piece is kept (TextWindow): the text only depends on what is copied here.
#define DISCOVERY_PIECE 1400       // fits a send buffer that has room
#define DISCOVERY_PIECES_A_PASS 4  // of the main loop
struct DiscoverySend
{
  HaDiscoverySnapshot snapshot;
  std::vector<HaComponent> components, removed;
  size_t total = 0, done = 0;
  unsigned long since = 0;
  char piece[DISCOVERY_PIECE];
};

static void mqttDiscoveryDrop()
{
  delete discoverySend;
  discoverySend = nullptr;
}

// Writes the next piece. False when there is nothing more to do: sent, or given up with the connection.
static bool mqttDiscoveryPiece()
{
  DiscoverySend *d = discoverySend;
  if (d == nullptr)
    return false;
  if (mqttWriteFailed || !client.connected())
  {
    mqttDiscoveryDrop(); // the connection goes with it: the next one starts with the discovery again
    return false;
  }
  TextWindow window(d->piece, d->done, sizeof(d->piece));
  size_t len = streamDeviceDiscoverySnapshot(
      d->snapshot, [](void *ctx, const char *data, size_t n) { static_cast<TextWindow *>(ctx)->take(data, n); }, &window, &d->removed);
  bool written = len == d->total && window.kept > 0; // another text than the one announced: not half of each
  if (written)
  {
    discoveryWriting = true;
    written = client.write(reinterpret_cast<const uint8_t *>(d->piece), window.kept) == window.kept;
    discoveryWriting = false;
  }
  if (!written)
  {
    mqttWriteFailed = true; // the broker waits for the rest of a message: only a new connection ends that
    mqttDiscoveryDrop();
    return false;
  }
  d->done += window.kept;
  if (d->done < d->total)
    return true;
  mqttSerial.printf("HA discovery sent in %lu ms\n", millis() - d->since);
  haAnnounced.sent(d->components); // the next discovery leaves the removed ones out
  mqttDiscovery.sent();
  mqttDiscoveryDrop();
  client.endPublish();
  return false;
}

// Each pass of the main loop: some pieces, as long as the connection has room for them
void mqttDiscoveryLoop()
{
  for (int i = 0; i < DISCOVERY_PIECES_A_PASS && mqttDiscoverySending(); i++)
    if ((client.connected() && !mqttWriteFailed && !mqttFlowReady()) || !mqttDiscoveryPiece())
      return;
}

// The rest at once, for a message that cannot wait
static void mqttDiscoveryFinish()
{
  while (mqttDiscoveryPiece())
  {
  }
}

void publishHomeAssistantDeviceDiscovery()
{
  static bool allocationDeferred=false;
  static unsigned long allocationFailedAt=0;
  if (allocationDeferred && millis()-allocationFailedAt<30000)
  {discoveryDirty=true;return;}
  mqttDiscoveryFinish(); // one at a time
  std::unique_ptr<DiscoverySend> d(new (std::nothrow) DiscoverySend);
  bool copied=false;
  if (d)
  {
    valuesLock();
    copied=d->snapshot.capture(converter.activeLabels,converter.activeCount,haExtraLabels,haExtraCount,haDeviceModel);
    valuesUnlock();
  }
  if (!copied)
  {
    allocationDeferred=true;allocationFailedAt=millis();
    discoveryDirty=true;
    mqttSerial.println("Home Assistant discovery deferred: no room for metadata snapshot.");
    return;
  }
  allocationDeferred=false;
  const size_t count = d->snapshot.count;
  const char *topic = mqttTopics.cfgDevice;
  haBinaryAsNumber = config.binaryAsNumber; // binary sensors then read 1/0
  d->components = haSnapshotComponents(d->snapshot);
  d->removed = haAnnounced.removed(d->components);

  // First pass: compute the exact payload length, required up-front for the MQTT fixed header.
  size_t payloadLen = streamDeviceDiscoverySnapshot(d->snapshot, nullptr, nullptr, &d->removed);

  mqttSerial.printf("Sending HA discovery: %u sensors, %u removed, %u bytes\n",
                    (unsigned)(count + 5), (unsigned)d->removed.size(), (unsigned)payloadLen);

  // The payload goes in pieces, over the next passes of the main loop (mqttDiscoveryLoop). PubSubClient::write()
  // writes straight to the TCP/TLS client, so the MQTT buffer only needs to hold the topic+header. This avoids the
  // large contiguous setBufferSize() allocation that previously ran out of heap on bigger definitions.
  if (!client.beginPublish(topic, payloadLen, true))
  {
    mqttSerial.println("Error starting device discovery publish!");
    return;
  }

  d->total = payloadLen;
  d->since = millis();
  discoverySend = d.release();
}
