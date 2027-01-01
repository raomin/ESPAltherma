#ifndef ESPALTHERMA_CONFIG_H
#define ESPALTHERMA_CONFIG_H

// Runtime configuration, persisted in NVS (as JSON) and changed from the web interface.

#ifndef ESPALTHERMA_CONFIG_NATIVE_TEST
#include <Arduino.h>
#include "board.h"
#include <Preferences.h>
#endif
#include "topics.h"
#include "sgtimeout.h"
// Not <ArduinoJson.h>: its "using namespace ArduinoJson" clashes with our Converter class
#include <ArduinoJson.hpp>
using ArduinoJson::DeserializationError;
using ArduinoJson::JsonArray;
using ArduinoJson::JsonArrayConst;
using ArduinoJson::JsonDocument;
using ArduinoJson::JsonObject;
using ArduinoJson::JsonVariantConst;
using ArduinoJson::deserializeJson;
using ArduinoJson::serializeJson;

#define CONFIG_MAX_LABELS 128
#define CONFIG_MAX_FIXES 4

struct AppConfig
{
  // Network
  char wifiSsid[33];
  char wifiPwd[65];
  bool staticIp;
  uint32_t ip, gateway, subnet, dns1, dns2;
  uint8_t wifiTxPower; // transmit power in quarters of a dBm (0: the board's default)
  char hostname[33];
  char ntpServer[65]; // time server (empty: pool.ntp.org and time.google.com), for a network without Internet
  char lang[6]; // web interface and sensor names: "" follows the browser (sensor names in English), or "fr", "de"...

  // MQTT
  char mqttServer[65];
  uint16_t mqttPort;
  char mqttUser[65];
  char mqttPwd[65];
  bool mqttTls;
  bool mqttOff;       // runs without a broker: no connection attempts, no "broker unreachable" restart (#627)
  char mqttClientId[33];
  char mqttBase[33]; // base of every topic and of the Home Assistant ids ("espaltherma"): two boards on one broker need two

  // Heat pump
  char protocol;      // 'I' or 'S'
  uint32_t frequency; // ms between two queries of all registries
  int8_t rxPin;       // Pin connected to the TX pin of X10A
  int8_t txPin;       // Pin connected to the RX pin of X10A

  // Heat pump model of the generic firmware (a definition file name), empty until detected or chosen
  char model[80];
  uint16_t labelCount;                 // 0: the recommended values of the model
  uint32_t labels[CONFIG_MAX_LABELS]; // selected values (catalog keys)
  bool modelConfirmed;                 // chosen by the user, or detected with a high confidence
  char detectedKey[96];                // identification key of the heat pump the model was detected on
  // Registries read with the layout of another definition, because the model's does not match the unit
  // (layoutfix.h). Cleared when the model changes.
  bool layoutCheck; // correct registries automatically
  bool outdoorAux;  // the home page shows the auxiliary sensor (R6T) as the outdoor temperature: field setting [C-08] = outdoor sensor (#629)
  bool indoorAux;   // or as the room temperature: [C-08] = room sensor (#699). Never both: the unit has one such sensor
  uint8_t fixCount;
  uint8_t fixReg[CONFIG_MAX_FIXES];
  char fixModel[CONFIG_MAX_FIXES][80];

  // Relays, pin -1 when not used
  int8_t thermPin;
  bool thermActiveHigh;
  int8_t coolPin; // the relay on the cooling input of the thermostat connection (reversible units)
  bool coolActiveHigh;
  int8_t sg1Pin, sg2Pin;
  bool sgActiveHigh;
  uint32_t sgTimeoutSeconds; // 0: disabled; lease of the last valid SG command, checked by the main loop
  int8_t safetyPin;
  bool safetyActiveHigh;

  // MQTT output options
  bool oneValOneTopic;
  char oneTopicPrefix[65];
  bool jsonTable;
  bool binaryAsNumber; // ON/OFF values published as 1/0 (EmonCMS...)
  bool disableLogMessages;
  bool debugSerial;

  // Experimental: the hot water and leaving water targets can be set from Home Assistant and the web
  // interface (control.h); the cooling target and the additional zone's target on 20002203 only
  bool dhwTarget;
  bool lwtTarget;
  bool coolTarget;
  bool addTarget;
  bool ctlRamOnly;      // the targets are held in the unit's RAM only, never saved in its memory (control.h)
  uint16_t ctlHoldMinutes; // a held target nobody sent again for this long is released (0: never)
  // One per target control, in the order of ControlKind (control.h): hot water, leaving water, cooling, additional zone
#define CONFIG_TARGET_COUNT 4
#define CONFIG_HOLD_MINUTES_MAX 1440 // a day
  int ctlOrig[CONFIG_TARGET_COUNT][2]; // the curve each control found before its first write (high, low point; -1: none), restorable
  char ctlOrigSw[9];  // the hydro board software those curves belong to
  int ctlOrigReheat;  // the hot water reheat setpoint [6-0C] found before its first write (-1: none), restorable
  int ctlHeld[CONFIG_TARGET_COUNT]; // the target each control holds in RAM only (-1: none), written again after a restart
  bool powerLimit;    // the power limit can be set from Home Assistant and the web interface (control.h)
  bool statsEnabled;  // energy and cycle statistics (stats.h): heat output, estimated input and COP, the day's counters
  float statsVoltage; // mains voltage for the estimate, used when the unit reports none
  uint8_t statsPhases; // 1 or 3
  float statsAuxW;    // pump and electronics, added while the compressor runs
  float statsPowerFactor; // applied to the inverter's part of the estimate: 1 = apparent power, a meter gives the real one
  float statsBuhKW[2]; // the backup heater's kW per step, added while a step is on
  int16_t statsTz;    // minutes east of UTC, kept up to date by the web page: the day's counters reset at local midnight
  bool ctlLimitOn;    // a limit is applied from here, re-applied after a restart of the heat pump or of ESPAltherma
  float ctlLimitValue;
  int ctlLimitOrig;   // the unit's own enable byte, put back when the limit is switched off
  float ctlLimitOrigValue; // and its own limit 1 (-1: not known)
  char ctlLimitSw[9];

  // Web interface
  char adminPwd[33]; // protects the configuration, updates and OTA when set (user "admin")

  // The reports (a box ticked by default, unticked to opt out): the heat pump identification, to help the auto-detection
  bool telemetry;
  bool updateCheck;   // reads the site's manifest once a day and tells the page and Home Assistant of a newer build
  char installId[17]; // random, to deduplicate reports
  uint32_t telemetrySent; // hash of the identification key + model last reported, 0 when none
};

AppConfig config;

// Who touches the configuration: the heat pump task writes it (a detection, a layout correction, what the
// controls hold), the main loop writes it (the settings saved from the page, the credentials sent by the
// installer), and the web server's task copies the lot for a settings form. One lock for whoever writes several
// fields, copies the whole, or saves it; reading one field needs none. Recursive: configSave() takes it too.
// Nothing that takes the values lock is called while it is held.
#ifndef ESPALTHERMA_CONFIG_NATIVE_TEST
SemaphoreHandle_t configMutex = xSemaphoreCreateRecursiveMutex();
void configLock() { xSemaphoreTakeRecursive(configMutex, portMAX_DELAY); }
void configUnlock() { xSemaphoreGiveRecursive(configMutex); }
#else
void configLock() {}
void configUnlock() {}
#endif

// What the board itself keeps in the configuration: the controls' held values and the curves found before their
// first write, the identity of the unit and of the installation. No settings form sets them (configFromJson
// leaves them alone), so the copy made for a form takes them again from the live configuration when it is
// applied: a target the heat pump task held between the click and the save is not put back to what it was.
void configKeepRuntime(AppConfig &next, const AppConfig &live)
{
  memcpy(next.ctlOrig, live.ctlOrig, sizeof(next.ctlOrig));
  memcpy(next.ctlOrigSw, live.ctlOrigSw, sizeof(next.ctlOrigSw));
  next.ctlOrigReheat = live.ctlOrigReheat;
  memcpy(next.ctlHeld, live.ctlHeld, sizeof(next.ctlHeld));
  next.ctlLimitOn = live.ctlLimitOn;
  next.ctlLimitValue = live.ctlLimitValue;
  next.ctlLimitOrig = live.ctlLimitOrig;
  next.ctlLimitOrigValue = live.ctlLimitOrigValue;
  memcpy(next.ctlLimitSw, live.ctlLimitSw, sizeof(next.ctlLimitSw));
  memcpy(next.detectedKey, live.detectedKey, sizeof(next.detectedKey));
  memcpy(next.installId, live.installId, sizeof(next.installId));
  next.telemetrySent = live.telemetrySent;
}

// The Smart Grid contacts need both relays: with one pin only nothing is set up, published or switched
inline bool smartGridConfigured() { return config.sg1Pin >= 0 && config.sg2Pin >= 0; }

// Defaults of a freshly installed board.
void configDefaults(AppConfig &c)
{
  memset(&c, 0, sizeof(c));
  strlcpy(c.hostname, "ESPAltherma", sizeof(c.hostname));
  c.layoutCheck = true;
  c.outdoorAux = false;
  c.indoorAux = false;
  c.mqttPort = 1883;
  strlcpy(c.mqttClientId, TOPICS_DEFAULT_CLIENT_ID, sizeof(c.mqttClientId));
  strlcpy(c.mqttBase, TOPICS_DEFAULT_BASE, sizeof(c.mqttBase));
  c.protocol = 'I';
  c.frequency = 30000;
  c.updateCheck = true;
  c.rxPin = BOARD_DEFAULT_RX_PIN;
  c.txPin = BOARD_DEFAULT_TX_PIN;
  c.thermPin = -1;
  c.thermActiveHigh = true;
  c.coolPin = -1;
  c.coolActiveHigh = true;
  c.sg1Pin = -1;
  c.sg2Pin = -1;
  c.sgActiveHigh = true;
  c.sgTimeoutSeconds = 0;
  c.safetyPin = -1;
  c.safetyActiveHigh = true;
  strlcpy(c.oneTopicPrefix, "espaltherma/OneATTR/", sizeof(c.oneTopicPrefix));
  for (int k = 0; k < CONFIG_TARGET_COUNT; k++)
    c.ctlOrig[k][0] = c.ctlOrig[k][1] = c.ctlHeld[k] = -1;
  c.ctlOrigSw[0] = 0;
  c.ctlOrigReheat = -1;
  c.powerLimit = false;
  c.ctlRamOnly = false;
  c.ctlHoldMinutes = 0;
  c.statsEnabled = true;
  c.statsVoltage = 230;
  c.statsPhases = 1;
  c.statsAuxW = 100; // the pump, the fan at low speed and the boards: 120-135 W measured on an EPRA12 (#599)
  c.statsPowerFactor = 1;
  c.statsBuhKW[0] = c.statsBuhKW[1] = 3; // the common kits: 3 kW steps (a 9 kW kit has 3 and 6)
  c.statsTz = 0;
  c.ctlLimitOn = false;
  c.ctlLimitValue = -1;
  c.ctlLimitOrig = -1;
  c.ctlLimitOrigValue = -1;
  c.ctlLimitSw[0] = 0;
}

#define CONFIG_NVS_NAMESPACE "espaltherma"

static String ipToString(uint32_t ip)
{
  return ip == 0 ? String("") : IPAddress(ip).toString();
}

static uint32_t ipFromString(const char *s)
{
  IPAddress ip;
  if (s == nullptr || !ip.fromString(s))
    return 0;
  return (uint32_t)ip;
}

// The transmit powers offered, in quarters of a dBm as the radio's driver takes them (wifi_power_t): 8.5 to 19.5 dBm
static bool wifiTxPowerValid(int quarters)
{
  return quarters == 0 || quarters == 34 || quarters == 44 || quarters == 52 || quarters == 60 || quarters == 68 || quarters == 78;
}

// Settings/backups omit passwords and device runtime. Only internal NVS persistence opts into both.
void configToJson(const AppConfig &c, JsonDocument &doc, bool includeSecrets, bool includeRuntime = false)
{
  JsonObject wifi = doc["wifi"].to<JsonObject>();
  wifi["ssid"] = c.wifiSsid;
  if (includeSecrets)
    wifi["pwd"] = c.wifiPwd;
  wifi["static"] = c.staticIp;
  wifi["ip"] = ipToString(c.ip);
  wifi["gateway"] = ipToString(c.gateway);
  wifi["subnet"] = ipToString(c.subnet);
  wifi["dns1"] = ipToString(c.dns1);
  wifi["dns2"] = ipToString(c.dns2);
  wifi["tx_power"] = c.wifiTxPower / 4.0; // dBm, 0: the board's default
  doc["hostname"] = c.hostname;
  doc["ntp"] = c.ntpServer;
  doc["lang"] = c.lang;

  JsonObject mqtt = doc["mqtt"].to<JsonObject>();
  mqtt["server"] = c.mqttServer;
  mqtt["port"] = c.mqttPort;
  mqtt["user"] = c.mqttUser;
  if (includeSecrets)
    mqtt["pwd"] = c.mqttPwd;
  mqtt["tls"] = c.mqttTls;
  mqtt["off"] = c.mqttOff;
  mqtt["client_id"] = c.mqttClientId;
  mqtt["base_topic"] = c.mqttBase;

  JsonObject hp = doc["hp"].to<JsonObject>();
  hp["protocol"] = c.protocol == 'S' ? "S" : "I";
  hp["frequency"] = c.frequency;
  hp["rx"] = c.rxPin;
  hp["tx"] = c.txPin;
  hp["model"] = c.model;
  hp["confirmed"] = c.modelConfirmed;
  if (includeRuntime) hp["detected_key"] = c.detectedKey;
  hp["layout_check"] = c.layoutCheck;
  hp["outdoor_aux"] = c.outdoorAux;
  hp["indoor_aux"] = c.indoorAux;
  JsonArray fixes = hp["layout_fixes"].to<JsonArray>();
  for (uint8_t i = 0; i < c.fixCount; i++)
  {
    JsonObject fix = fixes.add<JsonObject>();
    fix["reg"] = c.fixReg[i];
    fix["model"] = c.fixModel[i];
  }
  JsonArray labels = hp["labels"].to<JsonArray>();
  for (uint16_t i = 0; i < c.labelCount; i++)
  {
    labels.add(c.labels[i]);
  }

  JsonObject relays = doc["relays"].to<JsonObject>();
  relays["therm_pin"] = c.thermPin;
  relays["therm_high"] = c.thermActiveHigh;
  relays["cool_pin"] = c.coolPin;
  relays["cool_high"] = c.coolActiveHigh;
  relays["sg1_pin"] = c.sg1Pin;
  relays["sg2_pin"] = c.sg2Pin;
  relays["sg_high"] = c.sgActiveHigh;
  relays["sg_timeout_s"] = c.sgTimeoutSeconds;
  relays["safety_pin"] = c.safetyPin;
  relays["safety_high"] = c.safetyActiveHigh;

  JsonObject out = doc["output"].to<JsonObject>();
  out["one_topic"] = c.oneValOneTopic;
  out["one_topic_prefix"] = c.oneTopicPrefix;
  out["json_table"] = c.jsonTable;
  out["binary_num"] = c.binaryAsNumber;
  out["no_log"] = c.disableLogMessages;
  out["debug_serial"] = c.debugSerial;

  JsonObject control = doc["control"].to<JsonObject>();
  control["dhw_target"] = c.dhwTarget;
  control["lwt_target"] = c.lwtTarget;
  control["cool_target"] = c.coolTarget;
  control["add_target"] = c.addTarget;
  control["ram_only"] = c.ctlRamOnly;
  control["hold_minutes"] = c.ctlHoldMinutes;
  control["power_limit"] = c.powerLimit;
  if (includeRuntime)
  {
    control["orig_dhw_hi"] = c.ctlOrig[0][0];
    control["orig_dhw_lo"] = c.ctlOrig[0][1];
    control["orig_lwt_hi"] = c.ctlOrig[1][0];
    control["orig_lwt_lo"] = c.ctlOrig[1][1];
    control["orig_cool_hi"] = c.ctlOrig[2][0];
    control["orig_cool_lo"] = c.ctlOrig[2][1];
    control["orig_add_hi"] = c.ctlOrig[3][0];
    control["orig_add_lo"] = c.ctlOrig[3][1];
    control["orig_sw"] = c.ctlOrigSw;
    if (c.ctlOrigReheat >= 0) // only on the softwares that map it, and only while a target is held
      control["orig_dhw_reheat"] = c.ctlOrigReheat;
    control["held_dhw"] = c.ctlHeld[0];
    control["held_lwt"] = c.ctlHeld[1];
    control["held_cool"] = c.ctlHeld[2];
    control["held_add"] = c.ctlHeld[3];
    control["limit_on"] = c.ctlLimitOn;
    control["limit_value"] = c.ctlLimitValue;
    control["limit_orig"] = c.ctlLimitOrig;
    control["limit_orig_value"] = c.ctlLimitOrigValue;
    control["limit_sw"] = c.ctlLimitSw;
  }
  JsonObject stats = doc["stats"].to<JsonObject>();
  stats["enabled"] = c.statsEnabled;
  stats["voltage"] = c.statsVoltage;
  stats["phases"] = c.statsPhases;
  stats["aux_w"] = c.statsAuxW;
  stats["power_factor"] = c.statsPowerFactor;
  stats["buh1_kw"] = c.statsBuhKW[0];
  stats["buh2_kw"] = c.statsBuhKW[1];
  stats["tz"] = c.statsTz;

  JsonObject admin = doc["admin"].to<JsonObject>();
  admin["has_pwd"] = c.adminPwd[0] != 0;
  if (includeSecrets)
    admin["pwd"] = c.adminPwd;

  JsonObject telemetry = doc["telemetry"].to<JsonObject>();
  telemetry["enabled"] = c.telemetry;
  doc["update"]["check"] = c.updateCheck;
  if (includeRuntime)
  {
    telemetry["install_id"] = c.installId;
    telemetry["sent"] = c.telemetrySent;
  }

  if (!includeSecrets)
  {
    // Tells the web interface that a password is set, without sending it
    wifi["has_pwd"] = c.wifiPwd[0] != 0;
    mqtt["has_pwd"] = c.mqttPwd[0] != 0;
  }
}

static void readStr(JsonVariantConst v, char *dst, size_t size)
{
  if (v.is<const char *>())
    strlcpy(dst, v.as<const char *>(), size);
}

template <typename T>
static void readNum(JsonVariantConst v, T &dst)
{
  if (v.is<T>())
    dst = v.as<T>();
}

static void readIp(JsonVariantConst v, uint32_t &dst)
{
  if (v.is<const char *>())
    dst = ipFromString(v.as<const char *>());
}

static bool sgTimeoutSettingValid(JsonVariantConst value)
{
  if (value.isNull())
    return true;
  if (!value.is<double>())
    return false;
  double seconds = value.as<double>();
  return seconds >= 0 && seconds <= SG_TIMEOUT_MAX_SECONDS && seconds == (uint32_t)seconds;
}

// Applies settings keys on top of c. Missing keys keep their current value. Runtime fields are NVS-only.
void configFromJson(AppConfig &c, JsonVariantConst src, bool includeRuntime = false)
{
  JsonVariantConst wifi = src["wifi"];
  readStr(wifi["ssid"], c.wifiSsid, sizeof(c.wifiSsid));
  readStr(wifi["pwd"], c.wifiPwd, sizeof(c.wifiPwd));
  readNum(wifi["static"], c.staticIp);
  readIp(wifi["ip"], c.ip);
  readIp(wifi["gateway"], c.gateway);
  readIp(wifi["subnet"], c.subnet);
  readIp(wifi["dns1"], c.dns1);
  readIp(wifi["dns2"], c.dns2);
  if (wifi["tx_power"].is<float>())
  {
    float quarters = wifi["tx_power"].as<float>() * 4;
    if (quarters >= 0 && quarters <= 78 && wifiTxPowerValid((int)quarters))
      c.wifiTxPower = (uint8_t)quarters;
  }
  readStr(src["hostname"], c.hostname, sizeof(c.hostname));
  readStr(src["ntp"], c.ntpServer, sizeof(c.ntpServer));
  readStr(src["lang"], c.lang, sizeof(c.lang));

  JsonVariantConst mqtt = src["mqtt"];
  readStr(mqtt["server"], c.mqttServer, sizeof(c.mqttServer));
  readNum(mqtt["port"], c.mqttPort);
  readStr(mqtt["user"], c.mqttUser, sizeof(c.mqttUser));
  readStr(mqtt["pwd"], c.mqttPwd, sizeof(c.mqttPwd));
  readNum(mqtt["tls"], c.mqttTls);
  readNum(mqtt["off"], c.mqttOff);
  readStr(mqtt["client_id"], c.mqttClientId, sizeof(c.mqttClientId));
  readStr(mqtt["base_topic"], c.mqttBase, sizeof(c.mqttBase));
  topicsSanitizeBase(c.mqttBase, sizeof(c.mqttBase));

  JsonVariantConst hp = src["hp"];
  if (hp["protocol"].is<const char *>())
  {
    char p = hp["protocol"].as<const char *>()[0];
    if (p == 'I' || p == 'S')
      c.protocol = p;
  }
  readNum(hp["frequency"], c.frequency);
  readNum(hp["rx"], c.rxPin);
  readNum(hp["tx"], c.txPin);
  readStr(hp["model"], c.model, sizeof(c.model));
  readNum(hp["confirmed"], c.modelConfirmed);
  if (includeRuntime) readStr(hp["detected_key"], c.detectedKey, sizeof(c.detectedKey));
  readNum(hp["layout_check"], c.layoutCheck);
  const bool wasOutdoorAux = c.outdoorAux, wasIndoorAux = c.indoorAux;
  readNum(hp["outdoor_aux"], c.outdoorAux);
  readNum(hp["indoor_aux"], c.indoorAux);
  // One sensor, one place: the one just chosen takes it from the other (the outdoor one when both come at once)
  if (c.outdoorAux && c.indoorAux)
  {
    if (wasOutdoorAux && !wasIndoorAux) c.outdoorAux = false;
    else c.indoorAux = false;
  }
  if (hp["layout_fixes"].is<JsonArrayConst>())
  {
    c.fixCount = 0;
    for (JsonVariantConst v : hp["layout_fixes"].as<JsonArrayConst>())
    {
      if (c.fixCount < CONFIG_MAX_FIXES && v["reg"].is<uint8_t>() && v["model"].is<const char *>())
      {
        c.fixReg[c.fixCount] = v["reg"].as<uint8_t>();
        strlcpy(c.fixModel[c.fixCount], v["model"].as<const char *>(), sizeof(c.fixModel[0]));
        c.fixCount++;
      }
    }
  }
  if (hp["labels"].is<JsonArrayConst>())
  {
    c.labelCount = 0;
    for (JsonVariantConst v : hp["labels"].as<JsonArrayConst>())
    {
      if (c.labelCount < CONFIG_MAX_LABELS && v.is<uint32_t>())
        c.labels[c.labelCount++] = v.as<uint32_t>();
    }
  }

  JsonVariantConst relays = src["relays"];
  readNum(relays["therm_pin"], c.thermPin);
  readNum(relays["therm_high"], c.thermActiveHigh);
  readNum(relays["sg1_pin"], c.sg1Pin);
  readNum(relays["cool_pin"], c.coolPin);
  readNum(relays["cool_high"], c.coolActiveHigh);
  readNum(relays["sg2_pin"], c.sg2Pin);
  readNum(relays["sg_high"], c.sgActiveHigh);
  if (!relays["sg_timeout_s"].isNull() && sgTimeoutSettingValid(relays["sg_timeout_s"]))
    c.sgTimeoutSeconds = (uint32_t)relays["sg_timeout_s"].as<double>();
  readNum(relays["safety_pin"], c.safetyPin);
  readNum(relays["safety_high"], c.safetyActiveHigh);

  JsonVariantConst out = src["output"];
  readNum(out["one_topic"], c.oneValOneTopic);
  readStr(out["one_topic_prefix"], c.oneTopicPrefix, sizeof(c.oneTopicPrefix));
  readNum(out["json_table"], c.jsonTable);
  readNum(out["binary_num"], c.binaryAsNumber);
  readNum(out["no_log"], c.disableLogMessages);
  readNum(out["debug_serial"], c.debugSerial);
  readNum(src["control"]["dhw_target"], c.dhwTarget);
  readNum(src["control"]["lwt_target"], c.lwtTarget);
  readNum(src["control"]["cool_target"], c.coolTarget);
  readNum(src["control"]["add_target"], c.addTarget);
  readNum(src["control"]["ram_only"], c.ctlRamOnly);
  readNum(src["control"]["hold_minutes"], c.ctlHoldMinutes);
  if (c.ctlHoldMinutes > CONFIG_HOLD_MINUTES_MAX)
    c.ctlHoldMinutes = CONFIG_HOLD_MINUTES_MAX;
  readNum(src["control"]["power_limit"], c.powerLimit);
  if (includeRuntime)
  {
    readNum(src["control"]["orig_dhw_hi"], c.ctlOrig[0][0]);
    readNum(src["control"]["orig_dhw_lo"], c.ctlOrig[0][1]);
    readNum(src["control"]["orig_lwt_hi"], c.ctlOrig[1][0]);
    readNum(src["control"]["orig_lwt_lo"], c.ctlOrig[1][1]);
    readNum(src["control"]["orig_cool_hi"], c.ctlOrig[2][0]);
    readNum(src["control"]["orig_cool_lo"], c.ctlOrig[2][1]);
    readNum(src["control"]["orig_add_hi"], c.ctlOrig[3][0]);
    readNum(src["control"]["orig_add_lo"], c.ctlOrig[3][1]);
    readStr(src["control"]["orig_sw"], c.ctlOrigSw, sizeof(c.ctlOrigSw));
    readNum(src["control"]["orig_dhw_reheat"], c.ctlOrigReheat);
    readNum(src["control"]["held_dhw"], c.ctlHeld[0]);
    readNum(src["control"]["held_lwt"], c.ctlHeld[1]);
    readNum(src["control"]["held_cool"], c.ctlHeld[2]);
    readNum(src["control"]["held_add"], c.ctlHeld[3]);
    readNum(src["control"]["limit_on"], c.ctlLimitOn);
    readNum(src["control"]["limit_value"], c.ctlLimitValue);
    readNum(src["control"]["limit_orig"], c.ctlLimitOrig);
    readNum(src["control"]["limit_orig_value"], c.ctlLimitOrigValue);
    readStr(src["control"]["limit_sw"], c.ctlLimitSw, sizeof(c.ctlLimitSw));
  }
  readNum(src["stats"]["enabled"], c.statsEnabled);
  readNum(src["stats"]["voltage"], c.statsVoltage);
  readNum(src["stats"]["phases"], c.statsPhases);
  readNum(src["stats"]["aux_w"], c.statsAuxW);
  readNum(src["stats"]["power_factor"], c.statsPowerFactor);
  readNum(src["stats"]["buh1_kw"], c.statsBuhKW[0]);
  readNum(src["stats"]["buh2_kw"], c.statsBuhKW[1]);
  readNum(src["stats"]["tz"], c.statsTz);
  if (c.statsPhases != 3)
    c.statsPhases = 1;
  if (!(c.statsPowerFactor >= 0.4f && c.statsPowerFactor <= 1.0f))
    c.statsPowerFactor = 1;
  if (c.statsVoltage < 100 || c.statsVoltage > 500)
    c.statsVoltage = 230;
  if (c.statsPhases == 3 && c.statsVoltage > 300) // a line-to-line voltage typed in before beta.20: the phase voltage now
    c.statsVoltage = roundf(c.statsVoltage / 1.7320508f);
  for (int k = 0; k < 2; k++)
    if (!(c.statsBuhKW[k] >= 0 && c.statsBuhKW[k] <= 12)) // 0: no such step
      c.statsBuhKW[k] = 3;
  if (c.statsAuxW < 1) // 0 W is no pump at all: the default instead (a configuration saved before beta.19 holds 0)
    c.statsAuxW = 100;

  readStr(src["admin"]["pwd"], c.adminPwd, sizeof(c.adminPwd));
  readNum(src["telemetry"]["enabled"], c.telemetry);
  readNum(src["update"]["check"], c.updateCheck);
  if (includeRuntime)
  {
    readStr(src["telemetry"]["install_id"], c.installId, sizeof(c.installId));
    readNum(src["telemetry"]["sent"], c.telemetrySent);
  }
}

#ifndef ESPALTHERMA_CONFIG_NATIVE_TEST
void configSave()
{
  configLock(); // through the write: two tasks saving must not store the older of their two copies last
  JsonDocument doc;
  configToJson(config, doc, true, true); // NVS retains runtime state; API settings/backups do not
  String s;
  serializeJson(doc, s);
  Preferences prefs;
  prefs.begin(CONFIG_NVS_NAMESPACE, false);
  prefs.putString("cfg", s);
  prefs.end();
  configUnlock();
}

// Loads the configuration: the defaults, then what is stored on top.
void configLoad()
{
  configDefaults(config);
  Preferences prefs;
  prefs.begin(CONFIG_NVS_NAMESPACE, false);
  String stored = prefs.getString("cfg", "");
  prefs.end();

  JsonDocument doc;
  bool parsed = stored.length() > 0 && deserializeJson(doc, stored) == DeserializationError::Ok;
  if (parsed)
    configFromJson(config, doc.as<JsonVariantConst>(), true);

  bool newId = config.installId[0] == 0;
  if (newId)
  {
    snprintf(config.installId, sizeof(config.installId), "%08lx%08lx", (unsigned long)esp_random(), (unsigned long)esp_random());
  }
  if (!parsed || newId)
  {
    configSave();
  }
}

// Wipes the persisted configuration: the defaults apply on next boot.
void configReset()
{
  Preferences prefs;
  prefs.begin(CONFIG_NVS_NAMESPACE, false);
  prefs.clear();
  prefs.end();
}
#endif

#endif
