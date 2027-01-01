#ifndef ESPALTHERMA_WEBSERVER_H
#define ESPALTHERMA_WEBSERVER_H

// Web interface (ESP32): the page (web/index.html, embedded gzipped), a JSON API and live events.
// Request handlers run in the async TCP task: they never block and never change the running state
// directly. Changes are queued and applied by webLoop() in the main loop.

#include <ESPAsyncWebServer.h>
#include <atomic>
#include <memory>
#include <Update.h>
#include "webui_data.h"
#include <HTTPClient.h>
#include <esp_heap_caps.h>

#ifndef TELEMETRY_URL
#define TELEMETRY_URL "" // Collection endpoint of the heat pump reports; nothing is sent while empty
#endif
#define TELEMETRY_AVAILABLE (strlen(TELEMETRY_URL) > 0)


// Defined in main.cpp
extern Survey survey;
extern MeterReader unitMeter; // main.cpp: the unit's meter and its model name (control.h)
extern DiiiComm diii;         // main.cpp: the HT outdoor unit's frame reader (diii_comm.h)
String heartbeatPayload();    // the daily heartbeat of the reports, below
extern char surveyJson[];
extern bool surveyReportFailed;
extern volatile bool labelsDirty;
extern volatile bool forceDetection;
extern volatile bool surveyRequested;
extern volatile bool surveyInProgress;
#include "stats.h"
#include "fwupdate.h"
#include "valuesjson.h"
extern Stats stats;
bool memoryRequest(uint16_t addr, uint8_t len); // main.cpp: the heat pump task reads the hydro board's memory
void memoryResult(JsonDocument &doc);
bool memoryDumpRequest(uint16_t from, uint16_t to); // main.cpp: a whole range, read by the heat pump task frame by frame
void memoryDumpStatus(JsonDocument &doc);
bool memoryDumpReady();
size_t memoryDumpText(size_t index, uint8_t *out, size_t maxLen);
void statsSetup(); // main.cpp: applies the stats settings
void heldForget();  // main.cpp: drops what the controls hold in RTC memory (a factory reset)
extern volatile bool discoveryDirty;
float statsVoltageRead(); // main.cpp: the unit's own voltage reading, NAN when it has none
extern unsigned long lastPollMs;
extern UnitGuard unitGuard; // unitguard.h
extern DetectResult detection;
extern CurveControl dhwControl, lwtControl, coolControl, addControl;
extern LimitControl limitControl;
void requestSurvey();
void valuesLock();
void valuesUnlock();

// Last reply of every registry polled: the Values page shows the current value of any entry, selected or not
struct ReplyCache
{
  uint8_t count = 0;
  uint8_t reg[24];
  uint8_t len[24];
  uint8_t data[24][SURVEY_MAX_PAYLOAD];

  void update(uint8_t r, const uint8_t *payload, uint8_t n)
  {
    uint8_t i = 0;
    while (i < count && reg[i] != r)
      i++;
    if (i == count)
    {
      if (count >= 24)
        return;
      count++;
    }
    reg[i] = r;
    len[i] = n > SURVEY_MAX_PAYLOAD ? SURVEY_MAX_PAYLOAD : n;
    memcpy(data[i], payload, len[i]);
  }

  // Payload of a registry: the last reply, or the survey's when the registry is not polled. nullptr when unknown.
  const uint8_t *find(uint8_t r, uint8_t &n, const Survey &survey) const
  {
    for (uint8_t i = 0; i < count; i++)
    {
      if (reg[i] == r)
      {
        n = len[i];
        return data[i];
      }
    }
    const SurveyReg *sr = surveyInProgress ? nullptr : survey.find(r); // being rewritten by the heat pump task
    if (sr != nullptr && sr->answered)
    {
      n = sr->len;
      return sr->payload;
    }
    return nullptr;
  }
} replyCache;

AsyncWebServer webServer(80);
AsyncEventSource webEvents("/events");
LogRing logHistory; // recent log, for the diagnostics page

AppConfig *volatile pendingConfig = nullptr; // posted configuration, applied by webLoop
volatile bool rebootRequested = false;
unsigned long rebootAt = 0;
volatile bool factoryResetRequested = false;
const char *volatile rebootCause = "Restart from the web interface"; // restart cause saved for the next boot
volatile bool mqttTestRequested = false;
AppConfig *volatile mqttTestConfig = nullptr; // the settings under test, on the heap until the test has run
char mqttTestResult[16] = ""; // "running", "ok" or "error"
const char *mqttTestReason = "";  // English, translated by the web interface
int mqttTestState = 0;             // PubSubClient state
volatile bool telemetryPending = false;
bool updateFailed = false;
bool updateDone = false;      // the last upload was written and checked
char updateError[64] = "";    // why it failed: answered to the web page and kept in the events
// One upload at a time: the request whose firmware is being written. A second one (the button pressed twice)
// would restart the update and mix its blocks with the first's.
AsyncWebServerRequest *updateOwner = nullptr;
size_t updateBytes = 0;          // received so far
unsigned long updateStarted = 0;
uint32_t updateLowHeap = 0;      // lowest free data heap seen while it was written
// When the upload's last block was written, 0 when none is being written: the heat pump task reads it
std::atomic<uint32_t> updateLastBlock{0};
#define UPLOAD_SILENCE_S 30 // an upload may stay this long without data before its connection is dropped

// The polls and their publishes wait while a web update is written (#663). Publishing the values of one poll takes
// more memory than the upload itself, and the two meet on nearly every update: an upload lasts about as long as
// the time between two polls. Sampled on an ESP32-S3 with 128 values selected, MQTT connected and the page open
// (it gets the values as an event): 71 KB of the data heap at the worst moment with a poll during the upload,
// 21 KB without one.
bool webUpdateRunning()
{
  return uploadInProgress(updateLastBlock, millis());
}

// An HTTPS connection takes 54 KB of the data heap while it is made: the TLS library's two 17 KB buffers, then
// the handshake (sampled on an M5StickC: 62 KB free before, 8.6 KB at the lowest; /api/heap gives the last one).
// Without that room it fails, and leaves the web server and MQTT nothing meanwhile. The callers skip their turn
// then and come back later. ESP.getFreeHeap() does not tell: it also counts 30 to 40 KB that only code can use.
// Built with dynamic TLS buffers (the C6, platformio.ini), the send buffer is 4 KB and the receive buffer is taken
// only while a record is read: a call takes 33 KB (sampled on an ESP32-S3: 205 KB free before, 172 KB at the
// lowest). The receive buffer stays 16 KB, as the sites do not negotiate smaller records: the block it needs is
// the same.
#include <sdkconfig.h>
#ifdef CONFIG_MBEDTLS_DYNAMIC_BUFFER
#define TLS_HEAP_NEEDED 40000
#else
#define TLS_HEAP_NEEDED 58000
#endif
#define TLS_BLOCK_NEEDED 17500
static bool tlsHasRoom()
{
  return heap_caps_get_free_size(MALLOC_CAP_8BIT) >= TLS_HEAP_NEEDED && heap_caps_get_largest_free_block(MALLOC_CAP_8BIT) >= TLS_BLOCK_NEEDED;
}

// What an HTTPS call really takes: the free data heap sampled every 10 ms while it runs, for /api/heap. (The
// heap's own minimum adds the lowest point of each of its regions, reached at different times: it reads lower.)
struct TlsUse
{
  uint32_t calls;
  uint32_t before;   // free data heap when the last call started
  uint32_t low;      // lowest sample during it
  uint32_t lowBlock; // smallest "largest free piece" during it
};
TlsUse tlsUse = {0, 0, 0, 0};
static volatile uint32_t tlsLow, tlsLowBlock;

static void tlsSample(void *)
{
  uint32_t f = heap_caps_get_free_size(MALLOC_CAP_8BIT), b = heap_caps_get_largest_free_block(MALLOC_CAP_8BIT);
  if (f < tlsLow)
    tlsLow = f;
  if (b < tlsLowBlock)
    tlsLowBlock = b;
}

// Around an HTTPS call (main loop): starts the sampling, and notes the result when it goes out of scope
struct TlsWatch
{
  esp_timer_handle_t timer = nullptr;
  uint32_t before;
  TlsWatch()
  {
    before = tlsLow = heap_caps_get_free_size(MALLOC_CAP_8BIT);
    tlsLowBlock = heap_caps_get_largest_free_block(MALLOC_CAP_8BIT);
    esp_timer_create_args_t args = {};
    args.callback = tlsSample;
    args.name = "tlswatch";
    if (esp_timer_create(&args, &timer) == ESP_OK)
      esp_timer_start_periodic(timer, 10 * 1000);
  }
  ~TlsWatch()
  {
    if (timer != nullptr)
    {
      esp_timer_stop(timer);
      esp_timer_delete(timer);
    }
    tlsSample(nullptr);
    tlsUse.calls++;
    tlsUse.before = before;
    tlsUse.low = tlsLow;
    tlsUse.lowBlock = tlsLowBlock;
  }
};

static void updateFail(const char *why)
{
  updateFailed = true;
  updateLastBlock = 0; // the polls go on
  strlcpy(updateError, why && *why ? why : "unknown error", sizeof(updateError));
  if (Update.isRunning())
    Update.abort(); // frees its buffer; the reason is kept above
  mqttSerial.printf("Firmware update failed: %s\n", updateError);
  eventAddf("Firmware update failed: %s", updateError);
}

// A page of another site cannot ask for a change (netpolicy.h requestSameSite)
static bool sameSite(AsyncWebServerRequest *r)
{
  const AsyncWebHeader *origin = r->getHeader("Origin"), *forwarded = r->getHeader("X-Forwarded-Host");
  return requestSameSite(origin ? origin->value().c_str() : nullptr, r->host().c_str(),
                         forwarded ? forwarded->value().c_str() : nullptr);
}

static bool authorized(AsyncWebServerRequest *r)
{
  if (!sameSite(r))
  {
    r->send(403, "application/json", "{\"ok\":false,\"error\":\"refused: this request comes from another site\"}");
    return false;
  }
  if (!config.adminPwd[0])
    return true;
  if (r->authenticate("admin", config.adminPwd))
    return true;
  r->requestAuthentication();
  return false;
}

static void sendJson(AsyncWebServerRequest *r, JsonDocument &doc, int code = 200)
{
  String s;
  serializeJson(doc, s);
  r->send(code, "application/json", s);
}

static void sendOk(AsyncWebServerRequest *r)
{
  r->send(200, "application/json", "{\"ok\":true}");
}

#include "requestbody.h"

// Called from mqttSerial.drain() (main loop) for each log chunk.
void webLogChunk(const char *chunk, size_t len)
{
  logHistory.push((const uint8_t *)chunk, len);
  if (webEvents.count() > 0)
    webEvents.send(chunk, "log");
}

// The values to the open pages, once a poll (valuesjson.h). The buffer is taken in steps of 1024 bytes: the text
// moves by a few bytes from poll to poll, and a buffer of the same size finds the hole the last one left. Without
// the room for it, this poll's values are not sent: the pages show the next ones.
#define WEB_VALUES_ROOM_STEP 1024
void webSendValues()
{
  if (webEvents.count() == 0)
    return;
  valuesLock();
  size_t length = valuesJson(converter.activeLabels, converter.activeCount, nullptr, 0);
  size_t room = (length + WEB_VALUES_ROOM_STEP) / WEB_VALUES_ROOM_STEP * WEB_VALUES_ROOM_STEP; // the text and its zero
  char *text = (char *)malloc(room);
  if (text != nullptr)
    valuesJson(converter.activeLabels, converter.activeCount, text, room);
  valuesUnlock();
  if (text == nullptr)
    return;
  webEvents.send(text, "values");
  free(text);
}

// One target control, for the web interface
static void controlJson(JsonObject c, const CurveControl &k)
{
  c["status"] = controlStatusName(k.status);
  c["id"] = k.softwareId;
  if (k.status == CONTROL_READY)
  {
    c["min"] = k.minTarget;
    c["max"] = k.maxTarget;
    c["target"] = k.target;
    c["target_lo"] = k.targetLo;
    c["effective"] = k.effective;
    c["ceiling"] = k.ceiling;
    c["saved"] = k.saved;
    c["pending"] = (int)k.wanted;
    c["restoring"] = k.restoring;
    c["ram_only"] = k.ramOnly;
    c["held"] = k.held;
    if (k.origA >= 0)
    {
      c["orig_hi"] = k.origA; // the unit's own curve, from before the first write: restorable
      c["orig_lo"] = k.origB;
    }
  }
}

// The power limit, for the web interface
static void limitJson(JsonObject c, const LimitControl &k)
{
  c["status"] = controlStatusName(k.status);
  c["id"] = k.softwareId;
  if (k.status == CONTROL_READY)
  {
    c["unit"] = k.kind == LIMIT_POWER ? "kW" : "A";
    c["min"] = k.minLimit;
    c["max"] = k.maxLimit;
    c["limit"] = k.limit;
    c["active"] = k.active;
    c["enable"] = k.enable;
    c["on"] = k.on;
    c["value"] = k.value;
    c["blocked"] = limitBlocked;
  }
}

static void statusJson(JsonDocument &doc)
{
  doc["fw"] = ESPALTHERMA_VERSION;
  if (ESPALTHERMA_BUILD_TIME)
    doc["build"] = (unsigned long)ESPALTHERMA_BUILD_TIME;
  doc["board"] = BOARD_NAME;
  doc["uptime"] = millis() / 1000;
  doc["heap"] = ESP.getFreeHeap();
  doc["heap_min"] = ESP.getMinFreeHeap();
  // "heap" also counts what is left of the instruction RAM, which only holds code (30 to 40 KB on an ESP32).
  // What malloc can hand out, and its largest piece: a TLS connection wants two buffers of 17 KB, each in one piece.
  doc["heap_data"] = heap_caps_get_free_size(MALLOC_CAP_8BIT);
  doc["heap_data_min"] = heap_caps_get_minimum_free_size(MALLOC_CAP_8BIT);
  doc["heap_block"] = heap_caps_get_largest_free_block(MALLOC_CAP_8BIT);
  doc["hostname"] = config.hostname;

  JsonObject net = doc["net"].to<JsonObject>();
  net["link"] = netLinkName(); // "wifi", "ethernet" or "none"
  net["ip"] = netIP().toString();

  JsonObject wifi = doc["wifi"].to<JsonObject>();
  wifi["ssid"] = config.wifiSsid;
  wifi["connected"] = WiFi.status() == WL_CONNECTED;
  wifi["ip"] = WiFi.localIP().toString();
  wifi["rssi"] = WiFi.RSSI();
  wifi["bssid"] = wifiBssid; // access point last joined
  wifi["channel"] = (int)wifiChannel;
  wifi["last_disconnect"] = wifiDisconnectName();
  wifi["ap"] = apActive;
  wifi["ap_ssid"] = apSsid;
  wifi["ap_ip"] = WiFi.softAPIP().toString();
#ifdef HAS_ETHERNET
  JsonObject eth = doc["eth"].to<JsonObject>();
  eth["up"] = (bool)ethUp;
  eth["ip"] = ETH.localIP().toString();
  eth["mac"] = ETH.macAddress();
  eth["speed"] = ETH.linkSpeed();
  eth["full_duplex"] = ETH.fullDuplex();
#endif

  JsonObject mqtt = doc["mqtt"].to<JsonObject>();
  mqtt["configured"] = config.mqttServer[0] != 0 && !config.mqttOff;
  mqtt["off"] = config.mqttOff; // the owner's choice: no broker
  mqtt["connected"] = (bool)mqttConnectedCache;
  mqtt["server"] = config.mqttServer;
  mqtt["state"] = (int)mqttStateCache;
  mqtt["values_too_large"] = mqttValuesTooLarge.load();

  JsonObject up = doc["update"].to<JsonObject>(); // the daily check for a newer firmware (update.h)
  up["check"] = config.updateCheck;
  if (fwUpdate.checked)
  {
    up["latest"] = fwUpdate.latest;
    up["available"] = fwUpdate.available;
    up["checked"] = (millis() - fwUpdate.checkedAt) / 1000;
  }

  JsonObject hp = doc["hp"].to<JsonObject>();
  hp["protocol"] = String(config.protocol);
  hp["model"] = config.model;
  hp["confirmed"] = config.modelConfirmed;
  if (unitMeter.model[0])
    hp["unit"] = (const char *)unitMeter.model; // the unit's own model name, as on its name plate
  if (unitMeter.waterBarMapped() && unitMeter.waterBarKnown)
    hp["water_bar"] = serialized(String(unitMeter.waterBar, 2)); // the Hybrid's boiler, where the board has it
  hp["values"] = converter.activeCount;
  hp["last_poll"] = lastPollMs ? (long)((millis() - lastPollMs) / 1000) : -1;
  hp["restarting"] = unitGuard.holding; // the polls are kept back while the unit restarts: the values are the last good ones
  hp["survey_running"] = surveyRequested || surveyInProgress;
  hp["survey_done"] = surveyJson[0] != 0;
  valuesLock();hp["survey_report_error"] = surveyReportFailed;valuesUnlock();
  JsonArray fixes = hp["layout_fixes"].to<JsonArray>();
  for (uint8_t f = 0; f < config.fixCount; f++)
  {
    JsonObject fix = fixes.add<JsonObject>();
    fix["reg"] = config.fixReg[f];
    fix["model"] = config.fixModel[f];
  }
  if (detection.model >= 0)
  {
    JsonObject d = doc["detect"].to<JsonObject>();
    d["model"] = CATALOG_MODELS[detection.model].name;
    d["family"] = String(CATALOG_MODELS[detection.model].family);
    d["confidence"] = detectConfidenceName(detection.confidence);
  }
  doc["telemetry_available"] = TELEMETRY_AVAILABLE;
  doc["reset_reason"] = resetReasonName();
  doc["restart_cause"] = restartCause; // saved by the firmware before restarting itself, "" otherwise
  JsonObject relays = doc["relays"].to<JsonObject>();
  if (config.thermPin >= 0)
    relays["thermostat"] = thermostatOn;
  if (coolConfigured())
    relays["cooling"] = coolingOn;
  if (config.safetyPin >= 0)
    relays["safety"] = safetyActive;
  if (smartGridConfigured())
  {
    relays["smart_grid"] = sgMode;
    relays["sg_timeout_s"] = config.sgTimeoutSeconds;
  }
  // Energy and cycle figures (stats.h)
  if (config.statsEnabled)
  {
    JsonObject st = doc["stats"].to<JsonObject>();
    uint32_t epoch = time(nullptr) > 1600000000 ? (uint32_t)time(nullptr) : 0, up = millis() / 1000;
    const StatsDay &d = *stats.day;
    auto num = [&](JsonObject o, const char *k, float v) { if (!isnan(v)) o[k] = serialized(String(v, 2)); else o[k] = nullptr; };
    num(st, "heat_kw", stats.heatKW);
    num(st, "elec_kw", stats.elecKW);
    num(st, "cop", stats.cop);
    st["running"] = stats.running;
    st["mode"] = stats.mode == STATS_DHW ? "dhw" : stats.mode == STATS_COOLING ? "cooling" : "heating";
    st["current_min"] = stats.currentSec(epoch, up) / 60;
    // The unit's own counters (control.h MeterReader), where the hydro board gives them: lifetime totals
    if (unitMeter.status == CONTROL_READY && unitMeter.known)
    {
      JsonObject mt = st["meter"].to<JsonObject>();
      mt["heat_kwh"] = unitMeter.heatKWh;
      const char *keys[UNIT_COUNTER_COUNT] = {"hours_heating", "hours_cooling", "hours_dhw", "hours_pump", "starts",
                                              "heat_heating_kwh", "heat_dhw_kwh", "heat_cooling_kwh", "elec_kwh",
                                              "elec_heating_kwh", "elec_dhw_kwh", "elec_cooling_kwh", "elec_buh_kwh",
                                              "hours_boiler_heating", "hours_boiler_dhw"};
      for (size_t i = 0; i < UNIT_COUNTER_COUNT; i++)
        if (unitMeter.counterMapped(i) && unitMeter.counterKnown[i])
          mt[keys[i]] = unitCounterIsEnergy(UNIT_COUNTER_DEFS[i].kind) ? unitMeter.counter[i] / 1000 : unitMeter.counter[i];
    }
    JsonObject today = st["today"].to<JsonObject>();
    const char *modes[] = {"heating", "dhw", "cooling"};
    for (int m = 0; m < 3; m++)
    {
      JsonObject o = today[modes[m]].to<JsonObject>();
      num(o, "heat_kwh", d.heatKWh[m]);
      num(o, "elec_kwh", d.elecKWh[m]);
      num(o, "cop", stats.copToday((StatsMode)m));
    }
    today["starts"] = d.starts;
    today["starts_hour"] = stats.startsLastHour(epoch, up);
    today["defrosts"] = d.defrosts;
    today["run_min"] = d.runSec / 60;
    today["buh_min"] = d.buhSec / 60;
    today["last_run_min"] = d.lastRunSec / 60;
    today["last_pause_min"] = d.lastPauseSec / 60;
    st["clock"] = epoch != 0;
    st["tz"] = config.statsTz;
    st["voltage_read"] = !isnan(statsVoltageRead());
  }
  if (config.dhwTarget || config.lwtTarget || config.coolTarget || config.addTarget || config.powerLimit)
  {
    // Target controls (experimental, control.h)
    JsonObject ctl = doc["control"].to<JsonObject>();
    if (config.dhwTarget)
      controlJson(ctl["dhw"].to<JsonObject>(), dhwControl);
    if (config.lwtTarget)
      controlJson(ctl["lwt"].to<JsonObject>(), lwtControl);
    if (config.coolTarget)
      controlJson(ctl["cool"].to<JsonObject>(), coolControl);
    if (config.addTarget)
      controlJson(ctl["add"].to<JsonObject>(), addControl);
    if (config.powerLimit)
      limitJson(ctl["limit"].to<JsonObject>(), limitControl);
  }
#ifdef HAS_POWER_MONITOR
  JsonObject pw = doc["power"].to<JsonObject>();
  if (power.vbus >= 0)
  {
    pw["vbus"] = power.vbus / 1000.0;
    pw["vbus_min"] = power.vbusMin / 1000.0;
    pw["source"] = power.source;
    if (power.supplyCurrent >= 0)
      pw["current"] = power.supplyCurrent;
  }
  if (power.battery >= 0)
  {
    pw["battery"] = power.battery / 1000.0;
    pw["battery_level"] = power.batteryLevel;
    pw["battery_current"] = power.batteryCurrent;
    pw["charging"] = power.charging;
  }
#endif
}

// The exact payload of the heat pump report: the survey report, the chosen model, and the random install id.
String telemetryPayload()
{
  String s = "{\"install_id\":\"";
  s += config.installId;
  s += "\",\"model\":\"";
  s += config.model;
  s += "\",\"confirmed\":";
  s += config.modelConfirmed ? "true" : "false";
  s += ",\"layout_fixes\":[";
  for (uint8_t f = 0; f < config.fixCount; f++)
  {
    s += f ? "," : "";
    s += "{\"reg\":" + String(config.fixReg[f]) + ",\"model\":\"" + String(config.fixModel[f]) + "\"}";
  }
  s += "]";
  s += ",\"report\":";
  valuesLock();
  s += surveyJson[0] ? surveyJson : "null";
  valuesUnlock();
  s += "}";
  return s;
}

// The catalog of a model, sent item by item: the whole list (25KB with the translated names) may not fit in one
// piece of a fragmented heap, which crashed the device when it was built in memory first.
struct CatalogStream
{
  int model = -1;
  int language = -1;
  bool current = false;
  CatalogFix fixes[CONFIG_MAX_FIXES];
  size_t fixCount = 0;
  int next = 0; // next entry to look at
  bool started = false;
  bool ended = false;
  bool firstItem = true;
  String pending; // bytes of the current piece not sent yet
  size_t sent = 0;
  ::Converter decoder; // one-off decodes of the current values

  // Prepares the next piece: "[", an item, or "]". False when everything was sent.
  bool produce()
  {
    pending = "";
    sent = 0;
    if (!started)
    {
      started = true;
      pending = "[";
      return true;
    }
    for (; next < CATALOG_ENTRY_COUNT; next++)
    {
      const CatalogEntry &e = CATALOG_ENTRIES[next];
      if (!catalogInModel(e, catalogModelFor(e.reg, model, fixes, fixCount)) || (e.flags & CATALOG_FLAG_ALWAYS))
        continue;
      next++;
      uint32_t key = catalogKey(e);
      bool recommended = catalogRecommended(e);
      bool selected = recommended;
      if (current && config.labelCount > 0)
      {
        selected = false;
        for (uint16_t k = 0; k < config.labelCount && !selected; k++)
          selected = config.labels[k] == key;
      }
      JsonDocument item;
      item["k"] = key;
      item["r"] = e.reg;
      item["o"] = e.offset;
      item["c"] = e.conv;
      item["l"] = catalogLabel(e);
      const char *translated = catalogName(e, language);
      if (translated != catalogLabel(e))
        item["n"] = translated; // name in the requested language
      item["rec"] = recommended;
      item["sel"] = selected;
      uint8_t len = 0;
      valuesLock();
      const uint8_t *payload = replyCache.find(e.reg, len, survey);
      if (payload != nullptr && e.offset + e.size <= len)
      {
        LabelDef value(e.reg, e.offset, e.conv, e.size, e.type, catalogLabel(e));
        memset(value.asString, 0, sizeof(value.asString));
        decoder.convert(&value, const_cast<uint8_t *>(payload + e.offset)); // read only, bounds checked above
        item["v"] = String(value.asString);
      }
      valuesUnlock();
      String json;
      serializeJson(item, json); // overwrites json: the comma goes in front afterwards
      pending = firstItem ? json : "," + json;
      firstItem = false;
      return true;
    }
    if (ended)
      return false;
    ended = true;
    pending = "]";
    return true;
  }

  size_t fill(uint8_t *buffer, size_t maxLen)
  {
    size_t n = 0;
    while (n < maxLen)
    {
      if (sent >= pending.length() && !produce())
        break;
      size_t chunk = pending.length() - sent;
      if (chunk > maxLen - n)
        chunk = maxLen - n;
      memcpy(buffer + n, pending.c_str() + sent, chunk);
      n += chunk;
      sent += chunk;
    }
    return n;
  }
};

static void handleCatalog(AsyncWebServerRequest *r)
{
  String name = r->hasParam("model") ? r->getParam("model")->value() : String(config.model);
  int model = catalogFindModel(name.c_str());
  if (model < 0)
  {
    r->send(404, "application/json", "{\"ok\":false,\"error\":\"unknown model\"}");
    return;
  }
  std::shared_ptr<CatalogStream> stream = std::make_shared<CatalogStream>();
  stream->model = model;
  stream->current = strcmp(name.c_str(), config.model) == 0;
  String lang = r->hasParam("lang") ? r->getParam("lang")->value() : String(config.lang);
  stream->language = catalogLanguage(lang.c_str());
  for (uint8_t f = 0; stream->current && f < config.fixCount; f++)
  {
    int fixModel = catalogFindModel(config.fixModel[f]);
    if (fixModel >= 0)
      stream->fixes[stream->fixCount++] = {config.fixReg[f], fixModel};
  }
  stream->decoder.quiet = true;
  stream->decoder.RType = converter.RType;
  r->sendChunked("application/json", [stream](uint8_t *buffer, size_t maxLen, size_t) -> size_t {
    return stream->fill(buffer, maxLen);
  });
}

void webBegin()
{
  mqttSerial.onChunk = webLogChunk;

  webServer.on("/", HTTP_GET, [](AsyncWebServerRequest *r) {
    AsyncWebServerResponse *resp = r->beginResponse(200, "text/html", WEBUI_INDEX_GZ, WEBUI_INDEX_GZ_LEN);
    resp->addHeader("Content-Encoding", "gzip");
    r->send(resp);
  });

  webServer.on("/api/status", HTTP_GET, [](AsyncWebServerRequest *r) {
    JsonDocument doc;
    statusJson(doc);
    sendJson(r, doc);
  });

  // Readable without the admin password: no secret is in it (only whether passwords are set), and the page loads
  // it at start, which otherwise put the browser's login challenge on every page load of a protected board.
  // Changing the settings, the firmware and the targets still ask for it.
  webServer.on("/api/config", HTTP_GET, [](AsyncWebServerRequest *r) {
    JsonDocument doc;
    configLock();
    configToJson(config, doc, false);
    configUnlock();
    sendJson(r, doc);
  });

  webServer.on("/api/config", HTTP_POST, [](AsyncWebServerRequest *r) {
    if (!authorized(r))
      return;
    JsonDocument doc;
    if (!parseBody(r, doc))
      return;
    if (!sgTimeoutSettingValid(doc["relays"]["sg_timeout_s"]))
    {
      r->send(400, "application/json", "{\"ok\":false,\"error\":\"SG timeout must be a whole number from 0 to 86400 seconds.\"}");
      return;
    }
    if (pendingConfig != nullptr)
    {
      r->send(409, "application/json", "{\"ok\":false,\"error\":\"busy, retry\"}");
      return;
    }
    configLock();
    AppConfig *next = new (std::nothrow) AppConfig(config);
    configUnlock();
    if (next == nullptr) // no room for the copy now: without exceptions a plain new would have restarted the board
    {
      r->send(409, "application/json", "{\"ok\":false,\"error\":\"busy, retry\"}");
      return;
    }
    configFromJson(*next, doc.as<JsonVariantConst>());
    if (strcmp(next->model, config.model) != 0 && !doc["hp"]["layout_fixes"].is<JsonArrayConst>())
      next->fixCount = 0; // the corrections belong to the previous model
    bool reboot = next->rxPin != config.rxPin || next->txPin != config.txPin || next->thermPin != config.thermPin ||
                  next->coolPin != config.coolPin ||
                  next->sg1Pin != config.sg1Pin || next->sg2Pin != config.sg2Pin || next->safetyPin != config.safetyPin ||
                  strcmp(next->hostname, config.hostname) != 0 || strcmp(next->adminPwd, config.adminPwd) != 0;
    pendingConfig = next;
    JsonDocument res;
    res["ok"] = true;
    res["reboot"] = reboot;
    sendJson(r, res);
  }, nullptr, collectBody);

  webServer.on("/api/detect", HTTP_GET, [](AsyncWebServerRequest *r) {
    valuesLock();
    String report = surveyJson[0] ? surveyJson : "{}";
    bool failed = surveyReportFailed;
    valuesUnlock();
    r->send(failed ? 503 : 200, "application/json", failed ? "{\"error\":\"survey report too large\"}" : report);
  });

  webServer.on("/api/detect", HTTP_POST, [](AsyncWebServerRequest *r) {
    if (!authorized(r))
      return;
    // ?keep: the survey report only (Diagnostics), the model chosen by hand stays when the same heat pump answers
    forceDetection = !r->hasParam("keep");
    requestSurvey();
    sendOk(r);
  });

  webServer.on("/api/models", HTTP_GET, [](AsyncWebServerRequest *r) {
    AsyncResponseStream *resp = r->beginResponseStream("application/json");
    resp->print("[");
    for (int i = 0; i < CATALOG_MODEL_COUNT; i++)
    {
      JsonDocument item;
      item["name"] = CATALOG_MODELS[i].name;
      item["family"] = String(CATALOG_MODELS[i].family);
      item["protocol"] = String(CATALOG_MODELS[i].protocol);
      if (i)
        resp->print(",");
      serializeJson(item, *resp);
    }
    resp->print("]");
    r->send(resp);
  });

  webServer.on("/api/catalog", HTTP_GET, handleCatalog);

  webServer.on("/api/values", HTTP_GET, [](AsyncWebServerRequest *r) {
    AsyncResponseStream *resp = r->beginResponseStream("application/json");
    resp->print("[");
    valuesLock();
    for (size_t i = 0; i < converter.activeCount; i++)
    {
      const LabelDef &l = converter.activeLabels[i];
      JsonDocument item;
      item["l"] = l.label;
      item["v"] = l.asString;
      item["r"] = l.registryID;
      if (i)
        resp->print(",");
      serializeJson(item, *resp);
    }
    valuesUnlock();
    resp->print("]");
    r->send(resp);
  });

  // Event history (eventlog.h), newest first
  webServer.on("/api/events", HTTP_GET, [](AsyncWebServerRequest *r) {
    // Too big for the stack, and 2 KB kept for good as a static: on the heap for the time of the request
    std::unique_ptr<EventRing> held(new (std::nothrow) EventRing);
    if (!held)
    {
      r->send(503, "application/json", "{\"error\":\"busy, retry\"}");
      return;
    }
    EventRing &copy = *held;
    eventCopy(copy);
    JsonDocument doc;
    doc["boot"] = eventBoot;
    doc["uptime"] = millis() / 1000;
    doc["clock"] = eventClockSet;
    JsonArray list = doc["events"].to<JsonArray>();
    for (size_t i = copy.count(); i-- > 0;)
    {
      const EventEntry &e = copy.at(i);
      JsonObject item = list.add<JsonObject>();
      item["t"] = e.epoch;
      item["up"] = e.uptime;
      item["boot"] = e.boot;
      item["text"] = e.text;
    }
    sendJson(r, doc);
  });

  webServer.on("/api/wifi/scan", HTTP_GET, [](AsyncWebServerRequest *r) {
    int n = roamScanning ? WIFI_SCAN_RUNNING : WiFi.scanComplete(); // the roaming scan's results are not ours
    JsonDocument doc;
    if (n == WIFI_SCAN_FAILED)
    {
      WiFi.enableSTA(true); // off on Ethernet boards
      WiFi.scanNetworks(true);
      doc["running"] = true;
    }
    else if (n == WIFI_SCAN_RUNNING)
    {
      doc["running"] = true;
    }
    else
    {
      doc["running"] = false;
      JsonArray nets = doc["networks"].to<JsonArray>();
      for (int i = 0; i < n; i++)
      {
        JsonObject net = nets.add<JsonObject>();
        net["ssid"] = WiFi.SSID(i);
        net["rssi"] = WiFi.RSSI(i);
        net["secure"] = WiFi.encryptionType(i) != WIFI_AUTH_OPEN;
      }
      WiFi.scanDelete();
    }
    sendJson(r, doc);
  });

  webServer.on("/api/discover", HTTP_POST, [](AsyncWebServerRequest *r) {
    if (!authorized(r))
      return;
    discoverDone = false;
    discoverRequested = true;
    sendOk(r);
  });

  webServer.on("/api/discover", HTTP_GET, [](AsyncWebServerRequest *r) {
    JsonDocument doc;
    doc["running"] = discoverRequested || discoverRunning;
    doc["done"] = discoverDone;
    JsonArray hosts = doc["hosts"].to<JsonArray>();
    for (int i = 0; i < discoveredCount; i++)
    {
      JsonObject h = hosts.add<JsonObject>();
      h["name"] = discovered[i].name;
      h["ip"] = discovered[i].ip;
      h["port"] = discovered[i].port;
      h["ha"] = discovered[i].homeAssistant;
      h["mqtt"] = discovered[i].mqtt;
    }
    sendJson(r, doc);
  });

  webServer.on("/api/mqtt/test", HTTP_POST, [](AsyncWebServerRequest *r) {
    if (!authorized(r))
      return;
    JsonDocument doc;
    if (!parseBody(r, doc))
      return;
    // A copy of the whole configuration, kept for good, was 1.7 KB of RAM for a button pressed once
    configLock();
    AppConfig *settings = mqttTestConfig == nullptr ? new (std::nothrow) AppConfig(config) : nullptr;
    configUnlock();
    if (settings == nullptr) // a test is running, or no room for now
    {
      r->send(409, "application/json", "{\"ok\":false,\"error\":\"busy, retry\"}");
      return;
    }
    configFromJson(*settings, doc.as<JsonVariantConst>());
    strcpy(mqttTestResult, "running");
    mqttTestConfig = settings;
    mqttTestRequested = true;
    sendOk(r);
  }, nullptr, collectBody);

  webServer.on("/api/mqtt/test", HTTP_GET, [](AsyncWebServerRequest *r) {
    JsonDocument doc;
    doc["result"] = mqttTestResult;
    if (strcmp(mqttTestResult, "error") == 0)
    {
      doc["reason"] = mqttTestReason;
      doc["state"] = mqttTestState;
    }
    sendJson(r, doc);
  });

  webServer.on("/api/log", HTTP_GET, [](AsyncWebServerRequest *r) {
    char *text = (char *)malloc(LogRing::CAPACITY + 1);
    if (text == nullptr)
    {
      r->send(503);
      return;
    }
    logHistory.snapshot(text, LogRing::CAPACITY + 1);
    AsyncResponseStream *resp = r->beginResponseStream("text/plain");
    resp->print(text);
    free(text);
    r->send(resp);
  });

  webServer.on("/api/heartbeat", HTTP_GET, [](AsyncWebServerRequest *r) {
    r->send(200, "application/json", heartbeatPayload()); // the daily heartbeat, as it would be sent now
  });
  webServer.on("/api/telemetry", HTTP_GET, [](AsyncWebServerRequest *r) {
    r->send(200, "application/json", telemetryPayload());
  });
  // Where the memory is: the data heap (what malloc can use) with its count of pieces, and for every task the
  // part of its stack it never touched (bytes). A stack with thousands of bytes untouched after days is too big.
  webServer.on("/api/heap", HTTP_GET, [](AsyncWebServerRequest *r) {
    JsonDocument doc;
    multi_heap_info_t info;
    heap_caps_get_info(&info, MALLOC_CAP_8BIT);
    doc["total"] = heap_caps_get_total_size(MALLOC_CAP_8BIT);
    doc["free"] = info.total_free_bytes;
    doc["min"] = info.minimum_free_bytes;
    doc["block"] = info.largest_free_block;
    doc["used_pieces"] = info.allocated_blocks;
    doc["free_pieces"] = info.free_blocks;
    doc["code_only_free"] = heap_caps_get_free_size(MALLOC_CAP_INTERNAL) - info.total_free_bytes; // counted in "heap"
#if configUSE_TRACE_FACILITY // the list of tasks: not in every build of FreeRTOS (Arduino core 2 has none)
    UBaseType_t count = uxTaskGetNumberOfTasks() + 4;
    std::unique_ptr<TaskStatus_t[]> tasks(new (std::nothrow) TaskStatus_t[count]);
    if (tasks)
    {
      count = uxTaskGetSystemState(tasks.get(), count, nullptr);
      JsonArray list = doc["tasks"].to<JsonArray>();
      for (UBaseType_t i = 0; i < count; i++)
      {
        JsonObject t = list.add<JsonObject>();
        t["name"] = String(tasks[i].pcTaskName); // a copy: the task can end before the answer is written
        t["stack_unused"] = tasks[i].usStackHighWaterMark;
        t["priority"] = tasks[i].uxCurrentPriority;
      }
    }
#endif
    JsonObject tls = doc["https"].to<JsonObject>(); // the last HTTPS call (update check, heartbeat, report)
    tls["calls"] = tlsUse.calls;
    tls["free_before"] = tlsUse.before;
    tls["lowest"] = tlsUse.low;
    tls["smallest_block"] = tlsUse.lowBlock;
    JsonArray marks = doc["start"].to<JsonArray>(); // heapmark.h: the free data heap as the firmware started
    for (uint8_t i = 0; i < heapMarkCount; i++)
    {
      JsonObject m = marks.add<JsonObject>();
      m["at"] = heapMarks[i].name;
      m["ms"] = heapMarks[i].ms;
      m["free"] = heapMarks[i].freeBytes;
      m["block"] = heapMarks[i].block;
    }
    sendJson(r, doc);
  });

  // Target controls (experimental): {"dhw_target": 50}, {"lwt_target": 35}, {"cool_target": 18} or {"add_target": 40},
  // applied by the heat pump task; {"dhw_restore": true} (lwt_, cool_, add_) puts the unit's own curve back
  webServer.on("/api/control", HTTP_POST, [](AsyncWebServerRequest *r) {
    if (!authorized(r))
      return;
    JsonDocument doc;
    if (!parseBody(r, doc))
      return;
    // The power limit: {"power_limit": 3.5} or {"power_limit_on": false}
    if (doc["power_limit"].is<float>() || doc["power_limit_on"].is<bool>())
    {
      if (!config.powerLimit || limitControl.status != CONTROL_READY)
      {
        r->send(409, "application/json", "{\"ok\":false,\"error\":\"not ready\"}");
        return;
      }
      if (doc["power_limit_on"].is<bool>())
        limitControl.requestOn(doc["power_limit_on"].as<bool>());
      else
      {
        float v = doc["power_limit"].as<float>();
        if (v < limitControl.minLimit || v > limitControl.maxLimit)
        {
          r->send(400, "application/json", "{\"ok\":false,\"error\":\"out of range\"}");
          return;
        }
        limitControl.request(v);
      }
      sendOk(r);
      return;
    }
    // A restore is asked with true: "lwt_restore": false used to restore as well. One target per request, the
    // first of these found.
    struct TargetKeys
    {
      const char *target, *restore, *name;
      CurveControl &control;
      bool enabled;
    };
    const TargetKeys keys[] = {{"lwt_target", "lwt_restore", "Leaving water target", lwtControl, config.lwtTarget},
                               {"dhw_target", "dhw_restore", "Hot water target", dhwControl, config.dhwTarget},
                               {"cool_target", "cool_restore", "Cooling target", coolControl, config.coolTarget},
                               {"add_target", "add_restore", "Additional zone target", addControl, config.addTarget}};
    const TargetKeys *asked = nullptr;
    bool restore = false;
    for (const TargetKeys &k : keys)
    {
      bool wantsRestore = doc[k.restore].is<bool>() && doc[k.restore].as<bool>();
      if (doc[k.target].is<int>() || wantsRestore)
      {
        asked = &k;
        restore = wantsRestore;
        break;
      }
    }
    if (asked == nullptr)
    {
      r->send(400, "application/json", "{\"ok\":false,\"error\":\"dhw_target, lwt_target, cool_target or add_target missing\"}");
      return;
    }
    CurveControl &c = asked->control;
    if (!asked->enabled || c.status != CONTROL_READY)
    {
      r->send(409, "application/json", "{\"ok\":false,\"error\":\"not ready\"}");
      return;
    }
    if (restore)
    {
      if (c.origA < 0)
      {
        r->send(409, "application/json", "{\"ok\":false,\"error\":\"no curve to restore\"}");
        return;
      }
      eventAddf("%s: the unit's curve asked back from the web page (%s)", asked->name, r->client()->remoteIP().toString().c_str());
      c.requestRestore();
      sendOk(r);
      return;
    }
    int value = doc[asked->target].as<int>();
    if (value < c.minTarget || value > c.maxTarget)
    {
      r->send(400, "application/json", "{\"ok\":false,\"error\":\"out of range\"}");
      return;
    }
    c.request(value);
    sendOk(r);
  }, nullptr, collectBody);

  // A dump of a whole range (Diagnostics): asked, read by the heat pump task, then downloaded as a text file.
  // These routes come before /api/memory, and the status before the download: the server hands a request to the
  // first route whose path it equals or continues ("/api/memory" also takes "/api/memory/dump"): registered after
  // it, the dump would be answered by the single read below (scripts/check_routes.py checks the order)
  webServer.on("/api/memory/dump", HTTP_POST, [](AsyncWebServerRequest *r) {
    if (!authorized(r))
      return;
    JsonDocument doc;
    if (!parseBody(r, doc))
      return;
    long from = strtol(doc["from"] | "", nullptr, 0), to = strtol(doc["to"] | "", nullptr, 0);
    if (from < 0 || to > 0xFFFF || to < from || to - from >= 16384 || config.protocol != 'I')
    {
      r->send(400, "application/json", "{\"ok\":false,\"error\":\"Not available on this unit.\"}");
      return;
    }
    if (!memoryDumpRequest((uint16_t)from, (uint16_t)to))
    {
      r->send(409, "application/json", "{\"ok\":false,\"error\":\"busy\"}");
      return;
    }
    sendOk(r);
  }, nullptr, collectBody);

  webServer.on("/api/memory/dump/status", HTTP_GET, [](AsyncWebServerRequest *r) {
    JsonDocument doc;
    memoryDumpStatus(doc);
    sendJson(r, doc);
  });

  webServer.on("/api/memory/dump", HTTP_GET, [](AsyncWebServerRequest *r) {
    if (!memoryDumpReady())
    {
      r->send(404, "application/json", "{\"ok\":false,\"error\":\"no dump\"}");
      return;
    }
    AsyncWebServerResponse *resp = r->beginChunkedResponse("text/plain", [](uint8_t *buf, size_t maxLen, size_t index) -> size_t {
      return memoryDumpText(index, buf, maxLen);
    });
    resp->addHeader("Content-Disposition", "attachment; filename=\"espaltherma-memory-dump.txt\"");
    r->send(resp);
  });

  // Diagnostics: {"addr": "0x45AC", "len": 48} asks the heat pump task for a read of the hydro board's memory
  // (nothing is written); GET returns {busy, done, ok, addr, len, hex}
  webServer.on("/api/memory", HTTP_POST, [](AsyncWebServerRequest *r) {
    if (!authorized(r))
      return;
    JsonDocument doc;
    if (!parseBody(r, doc))
      return;
    long addr = strtol(doc["addr"] | "", nullptr, 0), len = doc["len"] | 16;
    if (addr < 0 || addr > 0xFFFF || len < 1 || len > 64 || config.protocol != 'I')
    {
      r->send(400, "application/json", "{\"ok\":false,\"error\":\"Not available on this unit.\"}");
      return;
    }
    if (!memoryRequest((uint16_t)addr, (uint8_t)len))
    {
      r->send(409, "application/json", "{\"ok\":false,\"error\":\"busy\"}");
      return;
    }
    sendOk(r);
  }, nullptr, collectBody);

  webServer.on("/api/memory", HTTP_GET, [](AsyncWebServerRequest *r) {
    JsonDocument doc;
    memoryResult(doc);
    sendJson(r, doc);
  });

  webServer.on("/api/reboot", HTTP_POST, [](AsyncWebServerRequest *r) {
    if (!authorized(r))
      return;
    rebootCause = "Restart requested from the web interface";
    rebootRequested = true;
    sendOk(r);
  });

  webServer.on("/api/factory-reset", HTTP_POST, [](AsyncWebServerRequest *r) {
    if (!authorized(r))
      return;
    factoryResetRequested = true;
    sendOk(r);
  });

  // Firmware update from the browser (the OTA .bin of a release)
  webServer.on("/update", HTTP_POST, [](AsyncWebServerRequest *r) {
    if (!authorized(r))
      return;
    if (updateOwner != nullptr && updateOwner != r)
    { // its blocks were left aside (below): the first upload goes on
      r->send(409, "application/json", "{\"ok\":false,\"error\":\"an update is already running\"}");
      return;
    }
    bool ok = updateOwner == r && updateDone && !updateFailed;
    if (!ok)
    {
      JsonDocument doc;
      doc["ok"] = false;
      doc["error"] = updateOwner == r && updateError[0] ? updateError : "no firmware received";
      sendJson(r, doc, 500);
      return;
    }
    r->send(200, "application/json", "{\"ok\":true}");
    rebootCause = "Firmware update from the web interface";
    rebootRequested = true;
  }, [](AsyncWebServerRequest *r, String filename, size_t index, uint8_t *data, size_t len, bool final) {
    if (!sameSite(r) || (config.adminPwd[0] && !r->authenticate("admin", config.adminPwd)))
      return;
    if (index == 0)
    {
      if (updateOwner != nullptr && updateOwner != r)
        return; // another upload is being written: this one is refused when its request ends (above)
      // An upload cut off midway leaves the update running, and Update.begin() would refuse every new one until
      // a restart ("already running"): drop it.
      if (Update.isRunning())
        Update.abort();
      updateOwner = r;
      updateFailed = false;
      updateDone = false;
      updateError[0] = 0;
      updateBytes = 0;
      updateStarted = millis();
      updateLowHeap = heap_caps_get_free_size(MALLOC_CAP_8BIT);
      // The web server drops a request that stays 3 s without data. A firmware is 1.5 MB over a link that may
      // stall longer than that (#663: uploads at 4 to 17 KB/s, each cut after a few hundred KB, with memory to
      // spare): an upload gets 30 s. The server takes the limit off itself once it answers.
      r->client()->setRxTimeout(UPLOAD_SILENCE_S);
      // The browser left or the connection was cut: said in the events with how far it got, and the update is
      // dropped (its buffer freed) instead of staying half done until the next one
      r->onDisconnect([r]() {
        if (updateOwner != r)
          return;
        updateOwner = nullptr;
        updateLastBlock = 0;
        if (updateDone || updateFailed)
          return;
        char why[sizeof(updateError)];
        snprintf(why, sizeof(why), "cut at %u KB after %lu s, memory down to %u KB", (unsigned)(updateBytes / 1024),
                 (millis() - updateStarted) / 1000, (unsigned)(updateLowHeap / 1024));
        updateFail(why);
      });
      mqttSerial.printf("Firmware update started (%s)\n", filename.c_str());
      eventAddf("Firmware update from the web interface: %s", filename.c_str());
      if (!Update.begin(UPDATE_SIZE_UNKNOWN))
        updateFail(Update.errorString());
    }
    if (updateOwner != r)
      return;
    updateBytes = index + len;
    if (!updateFailed)
      updateLastBlock = millis() | 1; // never 0, which says "no upload"
    uint32_t freeNow = heap_caps_get_free_size(MALLOC_CAP_8BIT);
    if (freeNow < updateLowHeap)
      updateLowHeap = freeNow;
    if (!updateFailed && Update.write(data, len) != len)
      updateFail(Update.errorString());
    if (final && !updateFailed)
    {
      if (Update.end(true))
      {
        updateDone = true;
        mqttSerial.println("Firmware update done, rebooting");
      }
      else
        updateFail(Update.errorString());
    }
  });

  // Captive portal: phones and laptops probe these URLs when joining the setup access point
  auto portal = [](AsyncWebServerRequest *r) {
    r->redirect("http://" + WiFi.softAPIP().toString() + "/");
  };
  webServer.on("/generate_204", HTTP_GET, portal);
  webServer.on("/hotspot-detect.html", HTTP_GET, portal);
  webServer.on("/connecttest.txt", HTTP_GET, portal);
  webServer.on("/ncsi.txt", HTTP_GET, portal);
  webServer.onNotFound([](AsyncWebServerRequest *r) {
    if (apActive && r->host() != WiFi.softAPIP().toString())
    {
      r->redirect("http://" + WiFi.softAPIP().toString() + "/");
      return;
    }
    r->send(404, "text/plain", "Not found");
  });

  webServer.addHandler(&webEvents);
  webServer.begin();
}

// Tests the MQTT settings with a separate connection. Blocks up to a few seconds: main loop only.
static void runMqttTest()
{
  LOOP_STAGE("MQTT test");
  mqttTestRequested = false;
  if (mqttTestConfig == nullptr)
    return;
  const AppConfig &settings = *mqttTestConfig; // freed at the end: a new test is refused until then
  WiFiClient plain;
  PubSubClient test;
  test.setClient(plain);
  WiFiClientSecure secure;
  if (settings.mqttTls)
  {
    secure.setInsecure();
    test.setClient(secure);
  }
  test.setServer(settings.mqttServer, settings.mqttPort);
  char id[48];
  snprintf(id, sizeof(id), "%s-test", settings.mqttClientId);
  if (test.connect(id, settings.mqttUser, settings.mqttPwd))
  {
    strcpy(mqttTestResult, "ok");
    test.disconnect();
  }
  else
  {
    // PubSubClient states: -4 timeout, -2 connection failed, 4 bad credentials, 5 unauthorized
    mqttTestState = test.state();
    mqttTestReason = mqttTestState == -2 ? "broker unreachable" : (mqttTestState == 4 || mqttTestState == 5) ? "wrong user or password" : "connection refused";
    strcpy(mqttTestResult, "error");
  }
  AppConfig *done = mqttTestConfig;
  mqttTestConfig = nullptr;
  delete done;
}

// What a report is about: the identification key of the heat pump, the model and the firmware version, hashed
// (FNV-1a). A board reports each heat pump + model once per firmware: re-confirming the same model sends nothing; a
// new unit, another model or a firmware update does, so the versions in use are known.
static uint32_t telemetrySubject()
{
  char key[96];
  surveyKey(survey, key, sizeof(key));
  uint32_t h = 2166136261u;
  for (const char *p : {(const char *)key, "|", (const char *)config.model, "|", ESPALTHERMA_VERSION})
    for (; *p; p++)
      h = (h ^ (uint8_t)*p) * 16777619u;
  return h ? h : 1;
}

static void sendTelemetry()
{
  LOOP_STAGE("telemetry");
  telemetryPending = false;
  if (!config.telemetry || !config.modelConfirmed || !TELEMETRY_AVAILABLE || !netOnline() || !surveyJson[0] || surveyInProgress)
    return;
  uint32_t subject = telemetrySubject();
  // Already reported: changing the selected values or the language re-confirms the model, but sends nothing new
  if (subject == config.telemetrySent)
    return;
  if (!tlsHasRoom()) // telemetryLoop() comes back to it
    return;
  TlsWatch watch;
  WiFiClientSecure tls;
  tls.setInsecure();
  HTTPClient http;
  if (!http.begin(tls, TELEMETRY_URL))
    return;
  http.addHeader("Content-Type", "application/json");
  int code = http.POST(telemetryPayload());
  http.end();
  if (code >= 200 && code < 300)
    mqttSerial.println("Report sent. Thank you!");
  else
    mqttSerial.printf("Report not sent (%d)\n", code);
  // Done when accepted, or refused for good (4xx but 429): retried later otherwise
  if ((code >= 200 && code < 300) || (code >= 400 && code < 500 && code != 429))
  {
    configLock();
    config.telemetrySent = subject;
    configSave();
    configUnlock();
  }
}

// The daily heartbeat, under the same box as the report: which boards are alive, on which
// firmware and board, with which model, and which optional features are on and working. No readings, no settings.
// Posted to the report's site once a day, the first time ten minutes after the start (the controls have identified
// by then), again an hour later when it failed. One row per board and day on the site.
#define HEARTBEAT_FIRST_MS (10UL * 60UL * 1000UL)
#define HEARTBEAT_EVERY_MS (24UL * 3600UL * 1000UL)
#define HEARTBEAT_RETRY_MS (60UL * 60UL * 1000UL)

String heartbeatPayload()
{
  JsonDocument doc;
  doc["v"] = 1;
  doc["install_id"] = config.installId;
  doc["fw"] = ESPALTHERMA_VERSION;
  doc["board"] = BOARD_NAME;
  doc["model"] = config.model;
  char protocol[2] = {survey.protocol ? survey.protocol : config.protocol, 0};
  doc["protocol"] = protocol;
  doc["uptime_s"] = (uint32_t)(millis() / 1000);
  if (survey.hasSwId)
  {
    char id[9];
    snprintf(id, sizeof(id), "%02X%02X%02X%02X", survey.swId[3], survey.swId[2], survey.swId[1], survey.swId[0]);
    doc["iu_sw_id"] = id;
  }
  const char *unit = unitMeter.model[0] ? unitMeter.model : survey.unitModel;
  if (unit[0])
    doc["iu_model"] = unit;
  JsonObject f = doc["features"].to<JsonObject>();
  f["dhw_target"] = config.dhwTarget ? controlStatusName(dhwControl.status) : "off";
  f["lwt_target"] = config.lwtTarget ? controlStatusName(lwtControl.status) : "off";
  f["power_limit"] = config.powerLimit ? controlStatusName(limitControl.status) : "off";
  f["meter"] = controlStatusName(unitMeter.status);
  f["diii"] = diiiStatusName(diii.status);
  f["stats"] = config.statsEnabled;
  String out;
  serializeJson(doc, out);
  return out;
}

static void heartbeatLoop()
{
  static unsigned long lastAttempt = 0;
  static bool attempted = false, sent = false;
  if (!config.telemetry || !config.modelConfirmed || !TELEMETRY_AVAILABLE || !netOnline() || surveyInProgress)
    return;
  unsigned long now = millis();
  if (!attempted ? now < HEARTBEAT_FIRST_MS : now - lastAttempt < (sent ? HEARTBEAT_EVERY_MS : HEARTBEAT_RETRY_MS))
    return;
  attempted = true;
  lastAttempt = now;
  if (!tlsHasRoom()) // next hour
    return;
  LOOP_STAGE("heartbeat");
  TlsWatch watch;
  String url = TELEMETRY_URL;
  url.replace("/api/report", "/api/heartbeat");
  WiFiClientSecure tls;
  tls.setInsecure();
  HTTPClient http;
  http.setTimeout(8000);
  if (!http.begin(tls, url))
    return;
  http.addHeader("Content-Type", "application/json");
  int code = http.POST(heartbeatPayload());
  http.end();
  sent = code >= 200 && code < 300;
  mqttSerial.printf("Heartbeat %s (%d)\n", sent ? "sent" : "not sent", code);
}

// Once a day, reads the manifest of this board on the ESPAltherma site and notes whether a newer build exists: the
// home page says so and Home Assistant gets it through the update entity (publishUpdateEntity). Nothing is
// downloaded. First 3 minutes after boot; after a failed attempt an hour later, then six, then once a day
// (updateRetryDelay), and the first failure goes to the event history. Main loop only.
static unsigned updateCheckFailures = 0; // in a row

static void updateCheckFailed(int code)
{
  mqttSerial.printf("Update check: HTTP %d\n", code);
  if (++updateCheckFailures != 1)
    return; // the following ones are not listed: one line tells, a line an hour would fill the history
  if (code > 0)
    eventAddf("Update check failed: the site answered HTTP %d", code);
  else
    eventAddf("Update check failed: no connection to the site (%d)", code);
}

static void updateCheckLoop()
{
  static unsigned long lastAttempt = 0;
  static bool attempted = false;
  if (!config.updateCheck || !netOnline() || surveyInProgress)
    return;
  unsigned long now = millis();
  unsigned long every = updateCheckFailures ? updateRetryDelay(updateCheckFailures) : fwUpdate.checked ? UPDATE_CHECK_EVERY_MS : UPDATE_CHECK_RETRY_MS;
  if (!attempted ? now < UPDATE_CHECK_FIRST_MS : now - lastAttempt < every)
    return;
  attempted = true;
  lastAttempt = now;
  if (!tlsHasRoom()) // next hour
    return;
  LOOP_STAGE("update check");
  TlsWatch watch;
  WiFiClientSecure tls;
  tls.setInsecure();
  HTTPClient http;
  http.setTimeout(8000);
  if (!http.begin(tls, UPDATE_SITE "manifest-" BOARD_NAME ".json"))
  {
    updateCheckFailed(0);
    return;
  }
  int code = http.GET();
  if (code == 200)
  {
    JsonDocument filter, doc;
    filter["version"] = true;
    filter["build_time"] = true;
    if (deserializeJson(doc, http.getStream(), DeserializationOption::Filter(filter)) == DeserializationError::Ok)
    {
      const char *latest = doc["version"] | "";
      uint32_t build = doc["build_time"] | 0UL;
      if (!versionText(latest))
      {
        mqttSerial.println("Update check: the site's answer holds no version");
        http.end();
        return;
      }
      updateCheckFailures = 0;
      bool available = updateNewer(latest, build, ESPALTHERMA_VERSION, ESPALTHERMA_BUILD_TIME);
      if (!fwUpdate.checked || available != fwUpdate.available || strcmp(latest, fwUpdate.latest) != 0)
        fwUpdate.dirty = true; // Home Assistant hears of it
      strlcpy(fwUpdate.latest, latest, sizeof(fwUpdate.latest));
      fwUpdate.latestBuild = build;
      fwUpdate.available = available;
      fwUpdate.checked = true;
      fwUpdate.checkedAt = now;
      mqttSerial.printf("Update check: %s on the site, this board runs %s%s\n", latest, ESPALTHERMA_VERSION, available ? " (update available)" : "");
    }
  }
  else
    updateCheckFailed(code);
  http.end();
}

// Sends the report when this heat pump + model has not been reported yet (eg. the box was ticked before the
// firmware could send, or a report failed). Once a minute at most, and 6 hours after a failed attempt.
static void telemetryLoop()
{
  static unsigned long lastCheck = 0, lastAttempt = 0;
  static bool attempted = false;
  if (millis() - lastCheck < 60000UL)
    return;
  lastCheck = millis();
  if (!config.telemetry || !config.modelConfirmed || !TELEMETRY_AVAILABLE || !netOnline() || !surveyJson[0] || surveyInProgress)
    return;
  if (telemetrySubject() == config.telemetrySent)
    return;
  if (attempted && millis() - lastAttempt < 6UL * 3600UL * 1000UL)
    return;
  attempted = true;
  lastAttempt = millis();
  sendTelemetry();
}

// Applies what the request handlers queued. Main loop only.
void webLoop()
{
  AppConfig *next = pendingConfig;
  if (next != nullptr)
  {
    LOOP_STAGE("apply settings");
    bool wifiChanged = strcmp(next->wifiSsid, config.wifiSsid) != 0 || strcmp(next->wifiPwd, config.wifiPwd) != 0 ||
                       next->staticIp != config.staticIp || next->ip != config.ip || next->gateway != config.gateway ||
                       next->subnet != config.subnet || next->dns1 != config.dns1 || next->dns2 != config.dns2;
    bool txPowerChanged = next->wifiTxPower != config.wifiTxPower;
    bool baseChanged = strcmp(next->mqttBase, config.mqttBase) != 0;
    ConfigServiceChanges services=configServiceChanges(config,*next);
    bool labelsChanged = strcmp(next->model, config.model) != 0 || next->labelCount != config.labelCount ||
                         memcmp(next->labels, config.labels, sizeof(uint32_t) * next->labelCount) != 0 ||
                         next->fixCount != config.fixCount || next->layoutCheck != config.layoutCheck;
    labelsChanged = labelsChanged || strcmp(next->lang, config.lang) != 0;
    bool confirmedNow = next->modelConfirmed && (!config.modelConfirmed || labelsChanged);
    bool telemetryEnabled = next->telemetry && !config.telemetry;
    bool statsChanged = next->statsEnabled != config.statsEnabled || next->statsVoltage != config.statsVoltage ||
                        next->statsPhases != config.statsPhases || next->statsAuxW != config.statsAuxW || next->statsTz != config.statsTz ||
                        next->statsPowerFactor != config.statsPowerFactor ||
                        next->statsBuhKW[0] != config.statsBuhKW[0] || next->statsBuhKW[1] != config.statsBuhKW[1];
    bool statsToggled = next->statsEnabled != config.statsEnabled;
    bool updateToggled = next->updateCheck != config.updateCheck;
    bool reboot = next->rxPin != config.rxPin || next->txPin != config.txPin || next->thermPin != config.thermPin ||
                  next->coolPin != config.coolPin ||
                  next->sg1Pin != config.sg1Pin || next->sg2Pin != config.sg2Pin || next->safetyPin != config.safetyPin ||
                  strcmp(next->hostname, config.hostname) != 0 || strcmp(next->adminPwd, config.adminPwd) != 0;
    if (baseChanged)
      mqttRetireDiscovery(); // the entities of the old base topic leave Home Assistant
    configLock();
    configKeepRuntime(*next, config); // what the heat pump task wrote since the form's copy was made
    config = *next;
    pendingConfig = nullptr;
    delete next;
    configSave();
    configUnlock();
    mqttSerial.println("Configuration saved.");
    if (txPowerChanged)
      applyWifiTxPower();
    if (wifiChanged)
      connectWifi();
    if (services.mqtt)
      mqttReconnectNow();
    if (services.clock && networkServicesStarted)
      configureNetworkClock();
    if (labelsChanged)
      labelsDirty = true;
    if (confirmedNow || telemetryEnabled)
      telemetryPending = true;
    if (statsChanged)
      statsSetup();
    if (statsToggled)
      discoveryDirty = true; // the entities come or go
    if (updateToggled)
      fwUpdate.dirty = true; // the update entity comes or goes
    if (reboot)
    {
      rebootCause = "Settings changed from the web interface";
      rebootRequested = true;
    }
  }

  if (discoverRequested)
    runDiscovery();
  if (mqttTestRequested)
    runMqttTest();
  if (telemetryPending)
    sendTelemetry();
  telemetryLoop();
  updateCheckLoop();
  heartbeatLoop();

  if (factoryResetRequested)
  {
    configReset();
    heldForget();
    rebootCause = "Factory reset from the web interface";
    rebootRequested = true;
    factoryResetRequested = false;
  }
  if (rebootRequested)
  {
    if (rebootAt == 0)
      rebootAt = millis() + 1000; // lets the HTTP response go out
    else if ((long)(millis() - rebootAt) >= 0)
    {
      mqttSerial.println("Rebooting...");
      restart_board(rebootCause);
    }
  }

  static unsigned long lastStatus = 0;
  if (webEvents.count() > 0 && millis() - lastStatus > 5000)
  {
    lastStatus = millis();
    JsonDocument doc;
    statusJson(doc);
    String s;
    serializeJson(doc, s);
    webEvents.send(s.c_str(), "status");
  }
}

#endif
