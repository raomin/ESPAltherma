#if defined(ARDUINO_M5Stick_C_Plus2) || defined(ARDUINO_M5Stick_C_Plus) || defined(ARDUINO_M5Stick_C) || defined(ARDUINO_M5Stack_Tough) || defined(ARDUINO_M5Stick_S3)
#include <M5Unified.h>
#else
#include <Arduino.h>
#endif

#include <WiFi.h>
#include <HardwareSerial.h>

#include <PubSubClient.h>
#include <ArduinoOTA.h>
#include <atomic>

// No compile time settings: everything is configured at runtime (web interface, stored in NVS).
#include "labeldef.h"

#include "board.h"
#include "heapmark.h"
#include "version.h"
#include "config.h"
#include "mqttserial.h"
#include "converters.h"
#include "comm.h"
#include "registrypoll.h"
#include "unitguard.h"
#include "control.h"
#include "unitsettings.h"
#include "diii_comm.h"
#include "stats.h"
#include "limitwatch.h"
#include "survey.h"
#include "catalog.h"
#include "detect.h"
#include "layoutfix.h"
#include "homeassistant.h"
#include "mqtt.h"
#include "restart.h"
#include "power.h"
#include "watchdog.h"
#include "netmgr.h"
#include "improv.h"
#include "webserver.h"

::Converter converter; // qualified: ArduinoJson (via ESPAsyncWebServer) also has a Converter
char registryIDs[32]; //Holds the registries to query
// A board that answers both protocols, each with values of its own: the registries from this one up are read with
// protocol S, the others with the model's protocol I (catalog.h CatalogModel::sFrom; 0: one protocol for all)
static uint8_t protocolSFrom = 0;
std::atomic<bool> registryOk[32]; // polling task publishes results while MQTT reads them
bool registryEverOk[32]; // and those that answered at least once since the list was made
std::atomic<bool> busy{false}; // OTA/main task publishes the gate; the heat-pump task observes it

Survey survey;
char surveyJson[3072];
bool surveyReportFailed = false; // read/written under valuesLock, no partial report is published
unsigned long lastSurvey = 0;
volatile bool discoveryDirty = false; //the values changed: HA discovery must be sent again
volatile bool labelsDirty = false;    //the model or the selection changed: the heat pump task reloads the values
volatile bool forceDetection = false; //detect again even if a model is set (requested from the web interface)
unsigned long lastPollMs = 0;         //end of the last query cycle
DetectResult detection;
std::vector<LabelDef> catalogLabels; //values of the model, from the catalog
uint32_t labelGeneration=0; // protected by valuesLock; a publish stops when its selection changes
LayoutChecker layoutChecker;         //checks the model's layout against the replies (layoutfix.h)
LayoutCycle layoutCycle;             //replies of the last query cycle
UnitGuard unitGuard;                 //keeps back the polls read while the unit restarts (unitguard.h), heat pump task
volatile bool surveyRequested = false;
volatile bool surveyInProgress = false; //the survey is being written: readers must not use it
volatile bool surveyReady = false;
CurveControl dhwControl, lwtControl;   //experimental hot water and leaving water targets (control.h), heat pump task
CurveControl coolControl, addControl; //experimental cooling and additional zone targets (control.h, 20002203), heat pump task
static_assert(CONFIG_TARGET_COUNT == CONTROL_KIND_COUNT, "one configuration slot per target control");
LimitControl limitControl;             //experimental power limit (control.h), heat pump task
SettingsReader unitSettings; // the installer settings, read only, where the hydro board is mapped for them
MeterReader unitMeter; // the unit's own energy meter, where the hydro board is mapped for it (control.h)
DiiiComm diii;                     //read-only DIII E0/63 frames of an HT outdoor unit (diii_comm.h), heat pump task
static void diiiSleep(unsigned long ms)
{
  watchdogHp();
  delay(ms);
}
static void diiiLog(const char *s) { mqttSerial.print(s); }

// The heat pump task converts values while the main loop publishes them.
SemaphoreHandle_t valuesMutex = xSemaphoreCreateMutex();
void valuesLock() { xSemaphoreTake(valuesMutex, portMAX_DELAY); }
void valuesUnlock() { xSemaphoreGive(valuesMutex); }
volatile bool cycleReady = false;

#if defined(ARDUINO_M5Stick_C_Plus2) || defined(ARDUINO_M5Stick_C_Plus) || defined(ARDUINO_M5Stick_C) || defined(ARDUINO_M5Stack_Tough) || defined(ARDUINO_M5Stick_S3)
#define HAS_M5_SCREEN
long LCDTimeout = 40000;//Keep screen ON for 40s then turn off. ButtonA will turn it On again.
#endif

bool contains(char array[], int size, int value)
{
  for (int i = 0; i < size; i++)
  {
    if (array[i] == value)
      return true;
  }
  return false;
}

//Converts to string and add the value to the JSON message
void updateValues(char regID)
{
  LabelDef *labels[128];
  int num = 0;
  converter.getLabels(regID, labels, num);
  for (int i = 0; i < num; i++)
  {
    // ON/OFF as 1/0 when set (EmonCMS...). Only on MQTT: the web interface reads asString.
    const char *v = labels[i]->asString;
    if (config.binaryAsNumber)
    {
      if (strcmp(v, "ON") == 0)
        v = "1";
      else if (strcmp(v, "OFF") == 0)
        v = "0";
    }
    // A number goes in the JSON without quotes: digits, a dot, a leading minus, and at least one digit
    // ("-" alone, as conversion 203 returns, broke the JSON: #418)
    bool alpha = false, digit = false;
    for (size_t j = 0; v[j]; j++)
    {
      char c = v[j];
      if (isdigit(c))
        digit = true;
      else if (c!='.' && !(c=='-' && j==0)){
        alpha = true;
        break;
      }
    }
    if (!digit)
      alpha = true;

    if (jsonbuff == nullptr)
    {
      // no values message for this poll (mqttValuesBegin)
    }
    else if (alpha){

      mqttJsonAppend(jsonbuff,jsonSize,mqttValuesOverflow,"\"%s\":\"%s\",",labels[i]->label,v);
    }
    else{//number, no quotes
      mqttJsonAppend(jsonbuff,jsonSize,mqttValuesOverflow,"\"%s\":%s,",labels[i]->label,v);
    }
  }
}

uint16_t loopcount =0;
boolean display_sleeping = false;

#ifdef HAS_M5_SCREEN
#ifdef ARDUINO_M5Stack_Tough
#define SCREEN_BRIGHTNESS 12
#else
#define SCREEN_BRIGHTNESS 100
#endif

void wakeScreen()
{
  M5.Display.wakeup();
  if (display_sleeping)
  { // nothing was drawn while it slept (mqttserial.h): the log starts again on a clean screen
    M5.Lcd.fillScreen(TFT_BLACK);
    M5.Lcd.setCursor(0, 0);
  }
  M5.Display.setBrightness(SCREEN_BRIGHTNESS);
  LCDTimeout = millis() + 30000;
  display_sleeping = false;
}

//Non blocking: also called while waiting for WiFi/MQTT so the button
//can wake the screen even when there is no connection.
void handleScreen()
{
  M5.update();
#ifdef ARDUINO_M5Stack_Tough
  bool wakeRequested = M5.Touch.getCount() > 0 && M5.Touch.getDetail().wasPressed();
#else
  bool wakeRequested = M5.BtnA.wasPressed();
#endif
  if (wakeRequested){//Turn back ON screen
    wakeScreen();
  } else if (LCDTimeout < millis() && !display_sleeping) { //Turn screen off.
    M5.Display.setBrightness(0);
    M5.Display.sleep();
    display_sleeping = true;
  }
}
#else
void wakeScreen(){}
void handleScreen(){}
#endif

void extraLoop()
{
  LOOP_STAGE("MQTT receive");
  if (!mqttDiscoverySending()) // it may answer, or send the keep-alive
    client.loop();
  LOOP_STAGE("ArduinoOTA");
  ArduinoOTA.handle();
  while (busy)
  { //Stop processing during OTA
    ArduinoOTA.handle();
  }
  LOOP_STAGE("screen");
  handleScreen();
  LOOP_STAGE("power");
  samplePower();
  LOOP_STAGE("log to MQTT");
  mqttSerial.drain();
  LOOP_STAGE("event history");
  eventLoop();
}

// Two zones: the model's mixed water temperature (the bizone kit's, or the unit's own R7T) reads something in the
// survey; a single-zone unit answers 0
static bool surveyTwoZones(int model)
{
  if (model < 0 || surveyInProgress)
    return false;
  catalogHpsu() = catalogModelHpsu(model);
  static ::Converter decoder; // one-off decodes, not the polled values
  decoder.quiet = true;
  for (int i = 0; i < CATALOG_ENTRY_COUNT; i++)
  {
    const CatalogEntry &e = CATALOG_ENTRIES[i];
    if (!catalogInModel(e, model) || !catalogMixedLabel(catalogLabel(e)))
      continue;
    const SurveyReg *r = survey.find(e.reg);
    if (r == nullptr || !r->answered || e.offset + e.size > r->len)
      continue;
    LabelDef value(e.reg, e.offset, e.conv, e.size, e.type, catalogLabel(e));
    memset(value.asString, 0, sizeof(value.asString));
    decoder.convert(&value, const_cast<uint8_t *>(r->payload + e.offset));
    if (atof(value.asString) != 0)
      return true;
  }
  return false;
}

void initLabels(){
  labelGeneration++;
  //The values of the configured model, from the catalog
  int model = catalogFindModel(config.model);
  if (model < 0)
  {
    catalogLabels.clear();
    converter.setLabels(nullptr, 0);
    protocolSFrom = 0;
    return;
  }
  config.protocol = CATALOG_MODELS[model].protocol;
  protocolSFrom = CATALOG_MODELS[model].sFrom;
  //Registries corrected with the layout of another definition
  CatalogFix fixes[CONFIG_MAX_FIXES];
  size_t fixCount = 0;
  for (uint8_t f = 0; f < config.fixCount; f++)
  {
    int fixModel = catalogFindModel(config.fixModel[f]);
    if (fixModel >= 0)
    {
      fixes[fixCount++] = {config.fixReg[f], fixModel};
      mqttSerial.printf("Registry 0x%02x read with the layout of %s\n", config.fixReg[f], config.fixModel[f]);
    }
  }
  //New model, or corrections undone: the evidence starts again
  static uint8_t lastFixCount = 0;
  static bool lastLayoutCheck = true;
  if (layoutChecker.model != model || layoutChecker.count == 0 || config.fixCount < lastFixCount || (config.layoutCheck && !lastLayoutCheck))
  {
    layoutCheckInit(layoutChecker, model);
  }
  lastFixCount = config.fixCount;
  lastLayoutCheck = config.layoutCheck;
  catalogTwoZones() = surveyTwoZones(model);
  int refrigerant = catalogBuildLabels(model, config.labels, config.labelCount, catalogLabels, fixes, fixCount, catalogLanguage(config.lang));
  converter.RType = refrigerant ? refrigerant : 802;
  converter.setLabels(catalogLabels.data(), catalogLabels.size());
  mqttSerial.printf("Model: %s (%s), %d values\n", config.model, config.modelConfirmed ? "confirmed" : "to be confirmed", (int)catalogLabels.size());
}

void initRegistries(){
    //getting the list of registries to query from the selected values
  for (size_t i = 0; i < sizeof(registryIDs); i++)
  {
    registryIDs[i]=0xff;
    registryEverOk[i] = false;
  }

  int i = 0;
  for (size_t l = 0; l < converter.activeCount; l++)
  {
    LabelDef &label = converter.activeLabels[l];
    if (!contains(registryIDs, sizeof(registryIDs), label.registryID))
    {
      mqttSerial.printf("Adding registry 0x%2x to be queried.\n", label.registryID);
      registryIDs[i++] = label.registryID;
    }
  }
  if (i == 0)
  {
    mqttSerial.printf("No values selected yet.\n");
  }
}

#ifdef HAS_M5_SCREEN
// Starts the M5 library without the board's clock chip. Left to itself, M5.begin() puts in the system clock
// whatever that chip holds, at every start, and nothing here ever sets the chip: the clock, which survives a
// restart by itself as on any ESP32, was wrong until the time server answered. The first reading after a
// restart then looked like another day and emptied the day's counters (#663), and an event could be dated
// years away.
static void m5Begin()
{
  auto cfg = M5.config();
  cfg.internal_rtc = false;
#ifdef ARDUINO_M5Stick_S3
  // The StickS3's 5 V pins (top header and Grove port) are outputs unless told otherwise: the stick would feed its
  // own 5 V into the X10A supply it is powered from. As inputs, they take that supply in.
  cfg.output_power = false;
#endif
  M5.begin(cfg);
}
#endif

void setupScreen(){
#if !defined(ARDUINO_M5Stick_C_Plus2) && defined(ARDUINO_M5Stick_C) || defined(ARDUINO_M5Stick_C_Plus) || defined(ARDUINO_M5Stack_Tough)
  m5Begin();
  M5.Lcd.setRotation(1);
  M5.Display.setBrightness(127);
  M5.Lcd.fillScreen(TFT_WHITE);
  M5.Lcd.setFont(&FreeSansBold12pt7b);
  M5.Lcd.setTextDatum(MC_DATUM);
  int xpos = M5.Lcd.width() / 2; // Half the screen width
  int ypos = M5.Lcd.height() / 2; // Half the screen width
  M5.Lcd.setTextColor(TFT_DARKGREY);
  M5.Lcd.drawString("ESPAltherma", xpos,ypos);
  delay(2000);
  M5.Lcd.fillScreen(TFT_BLACK);
  // setFont, not setTextFont(1): asked for font 1 that way, the display library leaves a free font in place, and
  // the log came out in the banner's font on every board but the Plus2 (#715)
  M5.Lcd.setFont(&Font0);
  M5.Lcd.setTextColor(TFT_GREEN);

#elif defined(ARDUINO_M5Stick_C_Plus2) || defined(ARDUINO_M5Stick_S3)
  m5Begin();
  M5.Lcd.setRotation(1);
  M5.Lcd.setBrightness(127);
  M5.Lcd.fillScreen(TFT_WHITE);
  M5.Lcd.setFont(&FreeSansBold12pt7b);
  M5.Lcd.setTextDatum(MC_DATUM);
  int xpos = M5.Lcd.width() / 2; // Half the screen width
  int ypos = M5.Lcd.height() / 2; // Half the screen width
  M5.Lcd.setTextColor(TFT_DARKGREY);
  M5.Lcd.drawString("ESPAltherma", xpos,ypos);
  delay(2000);
  M5.Lcd.fillScreen(TFT_BLACK);
  M5.Lcd.setFont(&Font0);
  M5.Lcd.setTextColor(TFT_GREEN);
#endif



}

// Query function used by the survey: same as the polling, on a zeroed buffer.
bool surveyQuery(uint8_t regID, unsigned char *buffer, char protocol)
{
  watchdogHp();
  memset(buffer, 0, SURVEY_BUFFER_SIZE);
  bool ok = queryRegistry(regID, buffer, protocol);
  // Registry 0x40 of an outdoor unit lists its indoor units' addresses: the first one is the one 0x50 is read with
  if (ok && protocol == 'I' && regID == 0x40 && buffer[1] == 0x40 && buffer[2] >= 3)
    x10aIndoorAddress = buffer[3];
  return ok;
}

void requestSurvey()
{
  surveyRequested = true;
}

void valuesLock();
void valuesUnlock();

// Rebuilds the values to query after a model or selection change. Heat pump task (or setup) only.
void reloadLabels()
{
  valuesLock();
  initLabels();
  initRegistries();
  for (auto &ok : registryOk) ok.store(false);
  valuesUnlock();
  unitGuard.retry();
  discoveryDirty = true;
}

// Uses the detected model, unless a model is already set for this heat pump.
void applyDetection()
{
  if (detection.model < 0)
  {
    mqttSerial.println("No heat pump answered, check the connection to X10A.");
    return;
  }
  char key[sizeof(config.detectedKey)];
  surveyKey(survey, key, sizeof(key));
  bool sameHeatPump = surveyKeySameUnit(key, config.detectedKey);
  bool forced = forceDetection;
  forceDetection = false;
  if (config.model[0] && sameHeatPump && !forced)
  {
    // Completes a key saved while the outdoor unit slept, the selection stays
    if (strcmp(key, config.detectedKey) != 0 && surveyKeyComplete(key))
    {
      configLock();
      strlcpy(config.detectedKey, key, sizeof(config.detectedKey));
      configSave();
      configUnlock();
    }
    return;
  }
  if (config.model[0])
    mqttSerial.println("A different heat pump answered: detecting its model again.");

  uint32_t keys[CONFIG_MAX_LABELS];
  int safe = detectSafeKeys(detection, keys, CONFIG_MAX_LABELS);
  if (safe == 0)
  {
    mqttSerial.println("Model uncertain and no value is safe to read: choose the model in the web interface.");
    return;
  }
  configLock();
  strlcpy(config.model, CATALOG_MODELS[detection.model].name, sizeof(config.model));
  strlcpy(config.detectedKey, key, sizeof(config.detectedKey));
  config.fixCount = 0; //corrections belong to the previous model
  config.modelConfirmed = detection.confidence == DETECT_HIGH;
  config.labelCount = safe < 0 ? 0 : safe; //0: all the recommended values
  memcpy(config.labels, keys, sizeof(uint32_t) * config.labelCount);
  configSave();
  configUnlock();
  mqttSerial.printf("Detected %s (%s confidence)\n", config.model, detectConfidenceName(detection.confidence));
  reloadLabels();
}

// Scores the model's layout on the last replies, and corrects a registry that clearly does not match the unit.
// Heat pump task only (reloads the values).
void layoutCheck()
{
  if (!config.layoutCheck || layoutCycle.count == 0 || layoutChecker.count == 0)
    return;
  layoutCheckCycle(layoutChecker, layoutCycle);
  bool changed = false;
  for (uint8_t i = 0; i < layoutChecker.count; i++)
  {
    LayoutCheck &rc = layoutChecker.regs[i];
    bool fixed = false;
    for (uint8_t f = 0; f < config.fixCount && !fixed; f++)
      fixed = config.fixReg[f] == rc.reg;
    int k = fixed ? -1 : layoutCheckDecide(rc);
    if (k < 0 || config.fixCount >= CONFIG_MAX_FIXES)
      continue;
    const LayoutCandidate &a = rc.c[0], &c = rc.c[k];
    mqttSerial.printf("Registry 0x%02x does not match %s on this unit (%u/%u plausible values): read with the layout of %s (%u/%u)\n",
                      rc.reg, config.model, a.plausible, a.checks, CATALOG_MODELS[c.model].name, c.plausible, c.checks);
    configLock();
    config.fixReg[config.fixCount] = rc.reg;
    strlcpy(config.fixModel[config.fixCount], CATALOG_MODELS[c.model].name, sizeof(config.fixModel[0]));
    config.fixCount++;
    configUnlock();
    changed = true;
  }
  if (changed)
  {
    configSave();
    reloadLabels();
  }
}

// The survey replies count as a first poll cycle for the layout check.
void layoutFeedSurvey()
{
  layoutCycle.clear();
  for (uint8_t i = 0; i < survey.count; i++)
  {
    const SurveyReg &r = survey.regs[i];
    if (r.answered)
      layoutCycle.add(r.id, r.payload, r.len);
  }
  layoutCheck();
}

// The wait between two questions of an identification (control.h), on the heat pump task: the serial line is free
// meanwhile
static void x10aPause(unsigned long ms)
{
  delay(ms);
}

// The X10A commands sent outside the controls (the survey's two reads, the memory reads of the diagnostics): the
// controls' client (control.h), so that a frame and the check of its reply are written in one place
static X10aClient &x10aLink()
{
  static X10aClient link;
  link.exchange = x10aExchange;
  return link;
}

// The hydro board's software, with the 'L' command of the X10A port: 4 bytes, the version's digits reversed
// (04 29 00 18 is 18002904). Boards without the command answer NAK or nothing: the report then has no "iu_sw_id".
static void surveyReadSoftwareId(Survey &s)
{
  uint8_t id[4];
  s.hasSwId = x10aLink().command(0x4C, nullptr, 0, id, sizeof(id));
  if (s.hasSwId)
    memcpy(s.swId, id, sizeof(id));
}

// The unit's model name at the start of the hydro board's settings memory (the 'I' command, one byte each), where
// the board's software keeps it there: the 2020 softwares do (EHBX08EF6V on 20002203), the 2017-2018 ones read
// zeros (an EAVH16 on 18002904). Boards without the command answer NAK or nothing: no name then.
static void surveyReadUnitModel(Survey &s)
{
  s.unitModel[0] = 0;
  char name[UNIT_MODEL_MAX + 1] = {0};
  for (uint16_t i = 0; i < UNIT_MODEL_MAX; i++)
  {
    uint8_t letter = 0;
    if (!x10aLink().readMemory(i, letter))
      return;
    if (letter == 0)
      break;
    name[i] = (char)letter;
  }
  if (unitModelLooksValid(name))
    strlcpy(s.unitModel, name, sizeof(s.unitModel));
}

// Reads every known registry once and builds the detection report. Runs where the registries are polled.
void runSurvey()
{
  surveyRequested = false;
  lastSurvey = millis();
  mqttSerial.println("Starting heat pump survey...");
  surveyInProgress = true;
  surveyRun(survey, surveyQuery);
  if (survey.protocol == 'I')
  {
    surveyReadSoftwareId(survey);
    surveyReadUnitModel(survey);
  }
  surveyInProgress = false;
  // The detection's part of the report, on the heap like the report itself (1 KB was kept for good as a static);
  // without the room the report goes without it
  const size_t detectSize = 1024;
  std::unique_ptr<char[]> detectText(new (std::nothrow) char[detectSize]);
  char *detectJson = detectText.get();
  detectModel(survey, detection);
  bool reportOk = detectJson == nullptr || detectToJson(detection, detectJson, detectSize) != 0;
  //Rendered aside then swapped in: the web interface may be reading the previous report. On the heap for that
  //time (3 KB kept for good as a static); without the room, rendered in place under the lock.
  std::unique_ptr<char[]> report(new (std::nothrow) char[sizeof(surveyJson)]);
  if (report && reportOk)
    reportOk = surveyToJson(survey, report.get(), sizeof(surveyJson), ESPALTHERMA_VERSION, BOARD_NAME, detectJson) != 0;
  valuesLock();
  if (report && reportOk)
    memcpy(surveyJson, report.get(), sizeof(surveyJson));
  else if (!report && reportOk)
    reportOk = surveyToJson(survey, surveyJson, sizeof(surveyJson), ESPALTHERMA_VERSION, BOARD_NAME, detectJson) != 0;
  surveyReportFailed = !reportOk;
  if (!reportOk) surveyJson[0] = 0;
  valuesUnlock();
  report.reset();
  detectText.reset();
  if (!reportOk)
  {
    mqttSerial.println("Survey report too large; partial JSON discarded.");
    eventAddf("Survey report too large; partial JSON discarded");
  }
  mqttSerial.printf("Survey done: protocol %c, %d registries.\n", survey.protocol ? survey.protocol : '-', survey.count);
  applyDetection();
  if (config.model[0] && survey.protocol == 'I')
    layoutFeedSurvey();
  if (config.model[0] && surveyTwoZones(catalogFindModel(config.model)) != catalogTwoZones())
    reloadLabels(); // two zones found (or gone): their values join the recommended ones
  surveyReady = true;
}

void publishSurvey()
{
  surveyReady = false;
  Serial.println(surveyJson);
  mqttPublish(mqttTopics.detect, surveyJson[0] ? surveyJson : "{\"error\":\"survey report too large\"}", true);
}

void hpDelay(unsigned long ms);

// Registry 0x00 for the restart guard (unitguard.h): one attempt, the payload of its reply
static bool unitGuardRead(uint8_t *payload, uint8_t &len)
{
  watchdogHp();
  diii.hold(1500, diiiSleep);
  unsigned char buff[REPLY_BUFFER_SIZE] = {0};
  if (!queryRegistry(0x00, buff, 'I') || buff[0] != 0x40 || buff[1] != 0x00 || buff[2] < 2)
    return false;
  len = buff[2] - 2 > UNIT_GUARD_PAYLOAD ? UNIT_GUARD_PAYLOAD : buff[2] - 2;
  memcpy(payload, buff + 3, len);
  return true;
}

// Queries all registries and converts their values; false when the poll is kept back because the unit restarts
// (unitguard.h): its replies are dropped and the values stay those of the poll before. The replies are converted
// together once the last one is in, so that what is read between two polls is one poll's values. Heat pump task only.
bool pollRegistries()
{
  static unsigned char replies[32][REPLY_BUFFER_SIZE]; // 2 KB, not on the task's stack
  bool answered[32] = {false};
  layoutCycle.clear();
  // A model read with protocol S has no registry 0x00
  const bool guarded = config.protocol == 'I' && unitGuard.wanted();
  uint8_t before[UNIT_GUARD_PAYLOAD], after[UNIT_GUARD_PAYLOAD], beforeLen = 0, afterLen = 0;
  const bool hasBefore = guarded && unitGuardRead(before, beforeLen);
  if (guarded)
    unitGuard.answered(hasBefore);
  size_t count = 0;
  for (; (count < 32) && (uint8_t)registryIDs[count] != 0xFF; count++)
  {
    const size_t i = count;
    watchdogHp();
    diii.hold(1500, diiiSleep); // a registry query must not land in a DIII E0 window
    unsigned char *buff = replies[i];
    const char protocol = registryProtocol((uint8_t)registryIDs[i], config.protocol, protocolSFrom);
    answered[i] = registryPoll((uint8_t)registryIDs[i], buff, REPLY_BUFFER_SIZE, protocol,
      [&]() { return queryRegistry(registryIDs[i], buff, protocol); },
      []() { mqttSerial.println("Retrying..."); hpDelay(1000); });
  }
  // Without the first read the second one would cost a second timeout: the unit does not answer that registry
  const bool hasAfter = hasBefore && unitGuardRead(after, afterLen);
  if (guarded)
  {
    const UnitGuardVerdict verdict = unitGuard.poll(hasBefore ? before : nullptr, beforeLen, hasAfter ? after : nullptr, afterLen, millis());
    if (unitGuard.began)
    {
      mqttSerial.println("Registry 0x00 lost its content: the unit restarts, the readings stay until it is back.");
      eventAddf("Heat pump restarting (registry 0x00 lost its content): readings kept");
    }
    if (unitGuard.ended)
      eventAddf("Heat pump back after %lu s: readings follow again", (millis() - unitGuard.since) / 1000);
    if (unitGuard.gaveUp)
      eventAddf("Registry 0x00 still incomplete after %lu min: readings as answered", UNIT_GUARD_MAX_MS / 60000);
    if (verdict == UNIT_GUARD_HOLD)
    {
      mqttSerial.println("Poll not used: the unit restarts.");
      return false;
    }
  }
  valuesLock();
  for (size_t i = 0; i < count; i++)
  {
    registryOk[i] = answered[i];
    if (!answered[i])
      continue;
    registryEverOk[i] = true;
    unsigned char *buff = replies[i];
    const char protocol = registryProtocol((uint8_t)registryIDs[i], config.protocol, protocolSFrom);
    size_t payloadLength = protocol == 'I' ? (buff[2] >= 2 ? buff[2] - 2 : 0) : get_reply_len(buff[0], 'S') - 2;
    converter.readRegistryValues(buff, protocol, payloadLength); //process all values from the register
    replyCache.update(protocol == 'I' ? buff[1] : buff[0], buff + (protocol == 'I' ? 3 : 1), payloadLength);
    if (protocol == 'I' && buff[2] >= 2)
      layoutCycle.add(buff[1], buff + 3, buff[2] - 2);
  }
  valuesUnlock();
  layoutCheck();
  return true;
}

// Sends the values of the last query cycle in mqtt. Main loop only.
// Energy and cycle statistics (stats.h), fed from the labels' current values. Main loop, under the values lock.
RTC_NOINIT_ATTR StatsDay statsDay;
Stats stats;
static const HaSensor STATS_LABELS[] = {
    {"Stats: Heat output (kW)", ESP_SENSOR_POWER_KW},
    {"Stats: Electrical input estimated (kW)", ESP_SENSOR_POWER_KW},
    {"Stats: COP estimated", ESP_SENSOR_RATIO},
    {"Stats: COP today heating", ESP_SENSOR_RATIO},
    {"Stats: COP today hot water", ESP_SENSOR_RATIO},
    {"Stats: Heat today heating (kWh)", ESP_SENSOR_ENERGY_KWH},
    {"Stats: Heat today hot water (kWh)", ESP_SENSOR_ENERGY_KWH},
    {"Stats: Heat today cooling (kWh)", ESP_SENSOR_ENERGY_KWH},
    {"Stats: Electricity today heating (kWh)", ESP_SENSOR_ENERGY_KWH},
    {"Stats: Electricity today hot water (kWh)", ESP_SENSOR_ENERGY_KWH},
    {"Stats: Electricity today cooling (kWh)", ESP_SENSOR_ENERGY_KWH},
    {"Stats: Compressor starts today", ESP_SENSOR_COUNT},
    {"Stats: Compressor starts last hour", ESP_SENSOR_COUNT},
    {"Stats: Defrosts today", ESP_SENSOR_COUNT},
    {"Stats: Compressor run today (min)", ESP_SENSOR_MINUTES},
    {"Stats: Backup heater today (min)", ESP_SENSOR_MINUTES},
    {"Stats: Last run (min)", ESP_SENSOR_MINUTES},
    {"Stats: Last pause (min)", ESP_SENSOR_MINUTES},
};

// The DIII values (diii_comm.h appendJson keys): dataType 1 = temperature, conv 105 + "(A)" = current
static const HaSensor DIII_LABELS[] = {
    {"E0: Leaving water (C)", 1},
    {"E0: Return water (C)", 1},
    {"E0: Remote room temp (C)", 1},
    {"E0: DHW tank (C)", 1},
    {"E0: 3-way valve DHW", -1},
    {"E0: Pump", -1},
    {"E0: EVL (pls)", -1},
    {"E0: EVH (pls)", -1},
    {"E0: INV current (A)", -1, 105},
    {"E0: INV speed (rps)", -1},
    {"E0: INV fin temp (C)", 1},
    {"E0: Sync", -1},
    {"63: Leaving water (C)", 1},
    {"63: Return water (C)", 1},
    {"63: R410A liquid (C)", 1},
    {"63: BRC1 room temp (C)", 1},
    {"RAM: Outdoor input current (A)", -1, 105},
    {"RAM: Outdoor rated current (A)", -1, 105},
    {"RAM: Outdoor load (%)", -1},
};

// How fresh a value is. A value keeps its last text when its registry does not answer: read in this cycle, read
// before but not in this cycle (stale), or never read since the start (a registry this unit does not have).
enum ValueAge { VALUE_READ, VALUE_STALE, VALUE_NEVER };
static ValueAge valueAge(int registryID)
{
  for (size_t i = 0; (i < 32) && (uint8_t)registryIDs[i] != 0xFF; i++)
    if ((uint8_t)registryIDs[i] == (uint8_t)registryID)
      return registryOk[i] ? VALUE_READ : registryEverOk[i] ? VALUE_STALE : VALUE_NEVER;
  return VALUE_NEVER;
}

// The current value of the first selected label whose name starts with one of the prefixes (NAN: none, or not a
// number). With `stale` given, a value not read in this cycle is not taken: NAN, and *stale set when it was read
// before. Without it, the last text whatever its age.
static float statsValue(std::initializer_list<const char *> prefixes, bool *stale = nullptr)
{
  for (const char *p : prefixes)
  {
    for (size_t i = 0; i < converter.activeCount; i++)
    {
      const LabelDef &l = converter.activeLabels[i];
      if (strncasecmp(l.label, p, strlen(p)) != 0)
        continue;
      if (stale)
      {
        ValueAge age = valueAge(l.registryID);
        if (age == VALUE_STALE)
          *stale = true;
        if (age != VALUE_READ)
          return NAN;
      }
      char *end;
      float v = strtof(l.asString, &end);
      return end == l.asString ? NAN : v;
    }
  }
  return NAN;
}

// ON/OFF labels: 1, 0, or -1 when not selected or not read in this cycle (*stale set when it was read before)
static int statsFlag(std::initializer_list<const char *> prefixes, bool *stale)
{
  for (const char *p : prefixes)
  {
    for (size_t i = 0; i < converter.activeCount; i++)
    {
      const LabelDef &l = converter.activeLabels[i];
      if (strncasecmp(l.label, p, strlen(p)) == 0)
      {
        ValueAge age = valueAge(l.registryID);
        if (age == VALUE_STALE)
          *stale = true;
        if (age != VALUE_READ)
          return -1;
        return strcasecmp(l.asString, "ON") == 0 || strcmp(l.asString, "1") == 0 ? 1 : 0;
      }
    }
  }
  return -1;
}

static uint32_t statsEpoch()
{
  time_t t = time(nullptr);
  return t > 1600000000 ? (uint32_t)t : 0;
}

float statsVoltageRead() { return statsValue({"Voltage (N-phase)"}); }

void haExtraSetup();

// A heat sample above the unit's reach is a sensor glitch: 1.6 x the nominal capacity of the definition's series (a
// 16 kW unit makes 15 kW water-side at the start of a run; the old fixed 14 kW cap dropped most of its samples).
// Follows the model: set at start, and again when a detection or the owner changes it.
static float statsHeatCap()
{
  static char forModel[sizeof(config.model)] = "\x01";
  static float cap = STATS_MAX_HEAT_KW;
  if (strcmp(forModel, config.model) != 0)
  {
    strlcpy(forModel, config.model, sizeof(forModel));
    int model = config.model[0] ? catalogFindModel(config.model) : -1;
    cap = model >= 0 && CATALOG_MODELS[model].capMax > 0 ? 1.6f * CATALOG_MODELS[model].capMax : STATS_MAX_HEAT_KW;
  }
  return cap;
}

void statsSetup()
{
  stats.begin(&statsDay);
  stats.settings.voltage = config.statsVoltage;
  stats.settings.phases = config.statsPhases;
  stats.settings.auxW = config.statsAuxW;
  stats.settings.powerFactor = config.statsPowerFactor;
  stats.settings.buhKW[0] = config.statsBuhKW[0];
  stats.settings.buhKW[1] = config.statsBuhKW[1];
  stats.settings.tzMinutes = config.statsTz;
  stats.settings.maxHeatKW = statsHeatCap();
  haExtraSetup();
}

// The sensor type of one of the unit's counters: hours, starts and energy are lifetime totals
static int unitCounterSensorType(const UnitCounterDef &d)
{
  if (unitCounterIsEnergy(d.kind))
    return ESP_SENSOR_ENERGY_KWH;
  return d.kind == UNIT_HOURS ? ESP_SENSOR_HOURS : ESP_SENSOR_TOTAL;
}

// The unit's own energy meter (control.h MeterReader): a lifetime count, a total_increasing sensor in Home Assistant
static const HaSensor METER_LABEL = {"Unit meter: Heat produced (kWh)", ESP_SENSOR_ENERGY_KWH};

// The unit's model name (control.h MeterReader::model), a diagnostic text once read
static const HaSensor UNIT_MODEL_LABEL = {"Unit model", ESP_SENSOR_TEXT};

// The water pressure of the Hybrid's gas boiler (control.h MeterReader::waterBar): the registries' "Water pressure"
// reads 0 on that unit, hence a name of its own
static const HaSensor WATER_BAR_LABEL = {"Boiler water pressure (bar)", ESP_SENSOR_BAR};

// Room for every extra sensor: the statistics, the DIII values, the unit's meter, its model, its counters, the
// boiler's water pressure and the installer settings
static constexpr size_t HA_EXTRA_LABELS_MAX = sizeof(STATS_LABELS) / sizeof(STATS_LABELS[0]) +
                                             sizeof(DIII_LABELS) / sizeof(DIII_LABELS[0]) + 3 + UNIT_COUNTER_COUNT + UNIT_SETTINGS_MAX;

// The statistics, the DIII values and the unit's meter share the one list of extra Home Assistant sensors. The
// DIII ones only once the reader found its outdoor unit, the meter once read (no empty sensors on the other units).
void haExtraSetup()
{
  static HaSensor extra[HA_EXTRA_LABELS_MAX];
  size_t n = 0;
  valuesLock();
  if (config.statsEnabled)
    for (const HaSensor &l : STATS_LABELS)
      extra[n++] = l;
  if (diii.status == DIII_READY)
    for (const HaSensor &l : DIII_LABELS)
      extra[n++] = l;
  for (size_t i = 0; unitSettings.everRead && i < unitSettings.count(); i++)
    extra[n++] = HaSensor(unitSettings.map->defs[i].label, ESP_SENSOR_SETTING_C);

  if (unitMeter.status == CONTROL_READY)
    extra[n++] = METER_LABEL;
  if (unitMeter.model[0])
    extra[n++] = UNIT_MODEL_LABEL;
  for (size_t i = 0; unitMeter.status == CONTROL_READY && i < UNIT_COUNTER_COUNT; i++)
    if (unitMeter.counterMapped(i))
      extra[n++] = HaSensor(UNIT_COUNTER_DEFS[i].label, unitCounterSensorType(UNIT_COUNTER_DEFS[i]));
  if (unitMeter.status == CONTROL_READY && unitMeter.waterBarMapped())
    extra[n++] = WATER_BAR_LABEL;
  haExtraCount = 0; // the main loop may be reading the list
  haExtraLabels = n ? extra : nullptr;
  haExtraCount = n;
  valuesUnlock(); // readers see the complete list
}

// The DIII values as ATTR keys (mqtt.h, next to the statistics)
void diiiAppendJson(char *buf, size_t size)
{
  valuesLock();
  diii.appendJson(buf, size);
  valuesUnlock();
}

// The unit's own energy meter as an ATTR key (mqtt.h): null while a read fails, absent on the boards not mapped
void meterAppendJson(char *buf, size_t size)
{
  size_t n = strlen(buf);
  if (unitMeter.model[0])
    snprintf(buf + n, size - n, "\"%s\":\"%s\",", UNIT_MODEL_LABEL.label, unitMeter.model);
  if (unitMeter.status != CONTROL_READY)
    return;
  n = strlen(buf);
  if (unitMeter.known)
    snprintf(buf + n, size - n, "\"%s\":%lu,", METER_LABEL.label, (unsigned long)unitMeter.heatKWh);
  else
    snprintf(buf + n, size - n, "\"%s\":null,", METER_LABEL.label);
  for (size_t i = 0; i < UNIT_COUNTER_COUNT; i++) // the unit's hours, starts and energy where mapped: null while not known
  {
    if (!unitMeter.counterMapped(i))
      continue;
    n = strlen(buf);
    unsigned long v = unitMeter.counter[i];
    if (!unitMeter.counterKnown[i])
      snprintf(buf + n, size - n, "\"%s\":null,", UNIT_COUNTER_DEFS[i].label);
    else if (unitCounterIsEnergy(UNIT_COUNTER_DEFS[i].kind)) // kept in Wh, published in kWh
      snprintf(buf + n, size - n, "\"%s\":%lu.%03lu,", UNIT_COUNTER_DEFS[i].label, v / 1000, v % 1000);
    else
      snprintf(buf + n, size - n, "\"%s\":%lu,", UNIT_COUNTER_DEFS[i].label, v);
  }
  if (unitMeter.waterBarMapped()) // the boiler's water pressure: null while not known
  {
    n = strlen(buf);
    if (unitMeter.waterBarKnown)
      snprintf(buf + n, size - n, "\"%s\":%.2f,", WATER_BAR_LABEL.label, unitMeter.waterBar);
    else
      snprintf(buf + n, size - n, "\"%s\":null,", WATER_BAR_LABEL.label);
  }
}

static void statsUpdate()
{
  if (!config.statsEnabled)
    return;
  stats.settings.maxHeatKW = statsHeatCap(); // the model may have been detected or changed since the start
  stats.settings.heaterInTank = strstr(config.model, "ECH2O") != nullptr; // every ECH2O definition carries it in its name
  StatsInput in;
  bool stale = false;
  in.inv = statsValue({"INV frequency", "INV Comp. Frequency"}, &stale);
  in.flow = statsValue({"Flow sensor"}, &stale);
  in.lw = statsValue({"Leaving water temp. before BUH", "Outlet Water Heat Exch. Temp.", "[HPSU] Tv inflow Temp", "Leaving water temp. (hydrobox)"}, &stale);
  in.lwAfter = statsValue({"Leaving water temp. after BUH", "Outlet Water BUH Temp.", "[HPSU] Tvbh inflow Temp"}, &stale);
  in.inlet = statsValue({"Inlet water temp", "[HPSU] Tr return Temp"}, &stale);
  in.amp = statsValue({"INV primary current"}, &stale);
  in.volt = statsValue({"Voltage (N-phase)", "Voltage (V)"}, &stale); // the Hybrid names it without the phase
  in.outdoor = statsValue({"R1T-Outdoor air temp", "Outdoor air temp"}, &stale);
  in.v3 = statsFlag({"3way valve", "Priority to domestic water"}, &stale);
  in.defrost = statsFlag({"Defrost Operation"}, &stale);
  in.buh = statsFlag({"BUH Step1"}, &stale);
  in.buh2 = statsFlag({"BUH Step2"}, &stale);
  for (size_t i = 0; i < converter.activeCount; i++)
    if (strcasecmp(converter.activeLabels[i].label, "Operation Mode") == 0)
    {
      in.cooling = strcasestr(converter.activeLabels[i].asString, "cool") != nullptr;
      if (valueAge(converter.activeLabels[i].registryID) == VALUE_STALE)
        stale = true;
    }
  // A value the statistics read was read before and not in this cycle: it only has the text of its last reading.
  // A unit that stopped answering went on adding heat and electricity to the day at its last power, for as long
  // as it stayed silent. Such a cycle is no reading. (A registry that never answered is a value this unit does
  // not have, as before.)
  if (stale)
    stats.noReading();
  else
    stats.update(in, statsEpoch(), millis() / 1000);
  if (stats.heaterNotHeating)
  {
    stats.heaterNotHeating = false;
    mqttSerial.println("Backup heater reported on with no rise in the leaving water: not counted in the statistics");
    eventAddf("Backup heater on, water not heated: not counted (none fitted? steps to 0)");
  }
}

// The statistics as ATTR keys, in the order of STATS_LABELS; null when not known. The "Stats:" prefix keeps them
// together in Home Assistant (sensor.espaltherma_stats_...) and apart from what the unit itself reports.
void statsAppendJson(char *buf, size_t size)
{
  if (!config.statsEnabled)
    return;
  uint32_t epoch = statsEpoch(), up = millis() / 1000;
  const StatsDay &d = *stats.day;
  float values[] = {stats.heatKW, stats.elecKW, stats.cop, stats.copToday(STATS_HEATING), stats.copToday(STATS_DHW),
                    d.heatKWh[0], d.heatKWh[1], d.heatKWh[2], d.elecKWh[0], d.elecKWh[1], d.elecKWh[2],
                    (float)d.starts, (float)stats.startsLastHour(epoch, up), (float)d.defrosts,
                    d.runSec / 60.0f, d.buhSec / 60.0f, d.lastRunSec / 60.0f, d.lastPauseSec / 60.0f};
  for (size_t i = 0; i < sizeof(values) / sizeof(values[0]); i++)
  {
    size_t n = strlen(buf);
    if (isnan(values[i]))
      snprintf(buf + n, size - n, "\"%s\":null,", STATS_LABELS[i].label);
    else
      snprintf(buf + n, size - n, "\"%s\":%.*f,", STATS_LABELS[i].label, i >= 11 && i <= 13 ? 0 : 2, values[i]);
  }
}

// The room the values message of this poll needs: each selected value's name and its text as it is now, then what
// the firmware adds itself, rounded up to a step so that it is the same from poll to poll. Under the values lock,
// which is kept until the values are in the message.
#define VALUES_ROOM_BOARD 320 // the board's supply (M5), signal, address, free memory and uptime
#define VALUES_ROOM_STATS 900 // 18 statistics: 536 characters of names, a figure each
#define VALUES_ROOM_DIII 700  // 19 DIII values: 364 characters of names
#define VALUES_ROOM_METER 1100 // the unit's model, its meter, its 15 counters and the boiler's pressure: 692 characters of names
// Called under valuesLock, with the same settings snapshot as valuesMessageRoom().
static void settingsAppendJson()
{
  if (!jsonbuff || !unitSettings.everRead)
    return;
  for (size_t i = 0; i < unitSettings.count(); i++)
  {
    const char *label = unitSettings.map->defs[i].label;
    if (unitSettings.known[i])
      mqttJsonAppend(jsonbuff, jsonSize, mqttValuesOverflow, "\"%s\":%d,", label, unitSettings.value[i]);
    else
      mqttJsonAppend(jsonbuff, jsonSize, mqttValuesOverflow, "\"%s\":null,", label);
  }
}

static size_t valuesMessageRoom()
{
  size_t room = VALUES_ROOM_BOARD + MQTT_JSON_FRAME_ROOM;
  for (size_t i = 0; !config.oneValOneTopic && i < converter.activeCount; i++)
    room += mqttJsonValueRoom(converter.activeLabels[i].label, converter.activeLabels[i].asString);
  if (config.statsEnabled)
    room += VALUES_ROOM_STATS;
  if (diii.status == DIII_READY)
    room += VALUES_ROOM_DIII;
  if (unitMeter.status == CONTROL_READY || unitMeter.model[0])
    room += VALUES_ROOM_METER;
  if (unitSettings.everRead)
    for (size_t i = 0; i < unitSettings.count(); i++)
      room += mqttJsonValueRoom(unitSettings.map->defs[i].label, "00000000000"); // fits any signed 32-bit value
  return mqttJsonRoomRounded(room);
}

// The power limit that keeps the unit from heating (limitwatch.h), from the values of this poll. The thermostat
// and the compressor's speed must be among the selected values; without them nothing is said.
static void limitWatchUpdate()
{
  static LimitWatch watch;
  bool stale = false;
  float inv = statsValue({"INV frequency", "INV Comp. Frequency"}, &stale);
  int asked = statsFlag({"I/U Thermostat ON/OFF", "Thermostat ON/OFF"}, &stale);
  if (stale)
    return; // not a reading of this cycle
  bool limitOn = config.powerLimit && limitControl.status == CONTROL_READY && limitControl.on;
  watch.update(limitOn, asked, inv, millis());
  if (!watch.changed)
    return;
  watch.changed = false;
  limitBlocked = watch.blocked;
  limitControl.changed = true; // its attributes go out again
  if (watch.blocked)
  {
    const char *unit = limitControl.kind == LIMIT_POWER ? "kW" : "A";
    mqttSerial.printf("Power limit %.1f %s: heat asked for 15 min, the compressor has not started\n", limitControl.value, unit);
    eventAddf("Power limit %.1f %s: heat asked for 15 min, compressor still at 0", limitControl.value, unit);
  }
}

void publishValues()
{
  valuesLock();
  statsUpdate();
  limitWatchUpdate();
  if (config.oneValOneTopic)
  {
    valuesUnlock();
    publishOneValueSnapshots(converter.activeLabels,converter.activeCount,registryIDs,registryOk,labelGeneration,
      valuesLock,valuesUnlock,[](const MqttReading &reading) {
        const char *v=reading.value;
        if (config.binaryAsNumber) {if (!strcmp(v,"ON")) v="1";else if (!strcmp(v,"OFF")) v="0";}
        char topic[128];
        int n=snprintf(topic,sizeof(topic),"%s%s",config.oneTopicPrefix,reading.label);
        if (n>=0 && (size_t)n<sizeof(topic)) {if (mqttFlowOpen()) mqttPublish(topic,v);}
        else mqttSerial.println("Value topic too long; publish skipped.");
      });
    valuesLock();
    mqttValuesBegin(valuesMessageRoom()); // one topic per value: the message only holds what the firmware adds
    settingsAppendJson();
    valuesUnlock();
    sendValues();webSendValues();return;
  }
  mqttValuesBegin(valuesMessageRoom());
  for (size_t i = 0; (i < 32) && (uint8_t)registryIDs[i] != 0xFF; i++)
  {
    if (registryOk[i])
    {
      updateValues(registryIDs[i]);
    }
  }
  settingsAppendJson();
  valuesUnlock();
  sendValues();//Send the full json message
  webSendValues();
}

void hpDelay(unsigned long ms)
{
  delay(ms);
}

// What the controls hold (the targets kept in RAM only, the power limit) lives in the configuration in RAM. Saving
// that configuration in the board's flash at every change wore it for nothing when an automation moves a target
// every few minutes: the values go to RTC memory at once (it survives a restart or an update of the board), and to
// the flash late and seldom (control.h DeferredSave). After a power cut the flash's copy is the one found.
#define HELD_RTC_MAGIC 0x48454C44u // "HELD"
struct HeldRtc
{
  uint32_t magic;
  uint8_t unsaved; // newer than the configuration in flash
  int16_t held[2]; // hot water and leaving water; the cooling and additional zone holds go to the flash only
  char origSw[9];
  uint8_t limitOn;
  float limitValue;
  int16_t limitOrig;
  char limitSw[9];
  uint32_t sum;
};
RTC_NOINIT_ATTR HeldRtc heldRtc;
// What is kept in RTC memory is written by one version of the firmware and read by the next one after an update:
// each block must keep its size, and no block may be added before another (the linker places them one after the
// other). A block that grows moves the ones behind it, and the day's counters, the event history and the cause of
// the restart are then lost at that update. New data to keep goes to the configuration in flash, or needs a
// version of the block that is told apart.
static_assert(sizeof(HeldRtc) == 40, "HeldRtc is kept in RTC memory across updates: its size must not change");
static_assert(sizeof(StatsDay) == 164, "StatsDay is kept in RTC memory across updates: its size must not change");
static_assert(sizeof(EventRing) == 2316, "EventRing is kept in RTC memory across updates: its size must not change");
static DeferredSave heldSave;
static ChangeLog targetLog[CONTROL_KIND_COUNT], limitLog;

static uint32_t heldRtcSum()
{
  uint32_t h = 2166136261u;
  const uint8_t *p = (const uint8_t *)&heldRtc;
  for (size_t i = 0; i < offsetof(HeldRtc, sum); i++)
    h = (h ^ p[i]) * 16777619u;
  return h;
}

static void heldRtcStore(bool unsaved)
{
  memset(&heldRtc, 0, sizeof(heldRtc));
  heldRtc.magic = HELD_RTC_MAGIC;
  heldRtc.unsaved = unsaved;
  for (int k = 0; k < 2; k++)
    heldRtc.held[k] = (int16_t)config.ctlHeld[k];
  strlcpy(heldRtc.origSw, config.ctlOrigSw, sizeof(heldRtc.origSw));
  heldRtc.limitOn = config.ctlLimitOn;
  heldRtc.limitValue = config.ctlLimitValue;
  heldRtc.limitOrig = (int16_t)config.ctlLimitOrig;
  strlcpy(heldRtc.limitSw, config.ctlLimitSw, sizeof(heldRtc.limitSw));
  heldRtc.sum = heldRtcSum();
}

// A held value changed (the configuration in RAM has it): RTC memory now, the flash when due
static void heldStateChanged(bool atOnce)
{
  heldRtcStore(true);
  heldSave.touch(millis(), atOnce);
}

// At start, after the configuration is read: what RTC memory holds and the flash had not got yet
void heldRestoreAtBoot()
{
  if (heldRtc.magic != HELD_RTC_MAGIC || heldRtc.sum != heldRtcSum() || !heldRtc.unsaved)
    return;
  for (int k = 0; k < 2; k++)
    config.ctlHeld[k] = heldRtc.held[k];
  strlcpy(config.ctlOrigSw, heldRtc.origSw, sizeof(config.ctlOrigSw));
  config.ctlLimitOn = heldRtc.limitOn;
  config.ctlLimitValue = heldRtc.limitValue;
  config.ctlLimitOrig = heldRtc.limitOrig;
  strlcpy(config.ctlLimitSw, heldRtc.limitSw, sizeof(config.ctlLimitSw));
  heldSave.touch(millis(), false);
}

void heldForget()
{
  heldRtc.magic = 0;
}

static void heldSaveTick()
{
  if (!heldSave.due(millis()))
    return;
  configSave();
  heldRtcStore(false);
}

// One target control: identification, requests, saves. Heat pump task only (it owns the X10A link).
static void controlTick(CurveControl &c, bool enabled, const char *what)
{
  // An option switched off with a curve from here in the unit: the unit's own goes back first (control.h leaving)
  if (config.protocol != 'I' || busy || (!enabled && !c.leaving()))
  {
    if (c.status != CONTROL_OFF)
      c.reset();
    return;
  }
  if (c.exchange == nullptr)
    c.exchange = x10aExchange;
  c.pause = x10aPause;
  c.setRamOnly(config.ctlRamOnly, millis()); // the MQTT attributes say it, and the range follows
  c.holdTimeoutMs = (unsigned long)config.ctlHoldMinutes * 60000UL;
  ControlStatus before = c.status;
  c.tick(millis());
  if (c.holdExpired)
  {
    c.holdExpired = false;
    mqttSerial.printf("%s target: no new value for %u min, the hold ends\n", what, (unsigned)config.ctlHoldMinutes);
    eventAddf("%s target: no new value for %u min, the hold ends", what, (unsigned)config.ctlHoldMinutes);
  }
  if (c.status != before)
    mqttSerial.printf("%s target control: %s (software %s)\n", what, controlStatusName(c.status), c.softwareId);
  // A unit that gives no software id: what came back goes to the event history, once per start. An owner's unit
  // read through a bi-zone module answers the registries and the memory reads, and not this (#604).
  static bool idNoted = false;
  if (c.status == CONTROL_NO_ANSWER && before != CONTROL_NO_ANSWER && !c.softwareId[0] && !idNoted)
  {
    idNoted = true;
    eventAddf("No software id: command %d bytes, registry 0x60 %d bytes %02X %02X %02X %02X", c.idCommandBytes, c.idRegistryBytes,
              c.idRegistryHead[0], c.idRegistryHead[1], c.idRegistryHead[2], c.idRegistryHead[3]);
  }
  int k = c.kind;
  if (before != CONTROL_READY && c.status == CONTROL_READY && c.origA < 0 && config.ctlOrig[k][0] >= 0 &&
      strcmp(config.ctlOrigSw, c.softwareId) == 0)
    c.setOriginal(config.ctlOrig[k][0], config.ctlOrig[k][1]); // the unit's curve, saved before the first write
  if (k == CONTROL_DHW && before != CONTROL_READY && c.status == CONTROL_READY && c.origReheat < 0 &&
      config.ctlOrigReheat >= 0 && strcmp(config.ctlOrigSw, c.softwareId) == 0)
    c.setOriginalReheat(config.ctlOrigReheat); // the unit's reheat setpoint, saved the same way (#728)
  bool heldKnown = config.ctlHeld[k] >= 0 && strcmp(config.ctlOrigSw, c.softwareId) == 0;
  if (before != CONTROL_READY && c.status == CONTROL_READY && c.held < 0 && config.ctlRamOnly && heldKnown)
    c.held = config.ctlHeld[k]; // held before ESPAltherma restarted: written again if the unit lost it
  if (c.applied >= 0)
  {
    if (c.appliedLo != c.applied)
    {
      mqttSerial.printf("%s curve restored to %d/%d\n", what, c.applied, c.appliedLo);
      eventAddf("%s curve restored to %d/%d", what, c.applied, c.appliedLo);
    }
    else
    {
      mqttSerial.printf("%s target set to %d\n", what, c.applied);
      if (targetLog[k].changed(c.applied, millis())) // at once when the last one is old, counted otherwise
        eventAddf("%s target set to %d", what, c.applied);
    }
    c.applied = c.appliedLo = -1;
  }
  unsigned uncounted = 0;
  if (targetLog[k].flush(millis(), uncounted))
    eventAddf("%s target at %d after %u more changes", what, (int)targetLog[k].last, uncounted);
  if (c.origChanged)
  {
    c.origChanged = false;
    configLock();
    config.ctlOrig[k][0] = c.origA;
    config.ctlOrig[k][1] = c.origB;
    if (c.origA >= 0)
      strlcpy(config.ctlOrigSw, c.softwareId, sizeof(config.ctlOrigSw));
    configSave();
    configUnlock();
  }
  // The reheat setpoint found before the first write, kept with the curve's: once the control is ready, so that
  // the value read from the configuration at start is given back before anything is compared.
  if (k == CONTROL_DHW && c.status == CONTROL_READY && c.origReheat != config.ctlOrigReheat)
  {
    configLock();
    config.ctlOrigReheat = c.origReheat;
    if (c.origReheat >= 0)
      strlcpy(config.ctlOrigSw, c.softwareId, sizeof(config.ctlOrigSw));
    configSave();
    configUnlock();
  }
  if (c.heldChanged)
  {
    c.heldChanged = false;
    configLock();
    config.ctlHeld[k] = c.held;
    if (c.held >= 0)
      strlcpy(config.ctlOrigSw, c.softwareId, sizeof(config.ctlOrigSw));
    heldStateChanged(c.held < 0); // a hold that ends is saved at once: it must not come back after a power cut
    configUnlock();
  }
}

// The power limit: identification, requests, re-application. Heat pump task only.
static void limitTick()
{
  LimitControl &c = limitControl;
  // The option switched off with a limit from here in the unit: the unit's own limitation goes back first
  if (config.protocol != 'I' || busy || (!config.powerLimit && !c.leaving()))
  {
    if (c.status != CONTROL_OFF)
      c.reset();
    return;
  }
  if (c.exchange == nullptr)
    c.exchange = x10aExchange;
  c.pause = x10aPause;
  ControlStatus before = c.status;
  c.tick(millis());
  if (c.status != before)
    mqttSerial.printf("Power limit control: %s (software %s)\n", controlStatusName(c.status), c.softwareId);
  if (before != CONTROL_READY && c.status == CONTROL_READY && !c.on && config.ctlLimitOn && strcmp(config.ctlLimitSw, c.softwareId) == 0)
    c.restore(true, config.ctlLimitValue, config.ctlLimitOrig, config.ctlLimitOrigValue); // the limit wanted before a restart
  const char *unit = c.kind == LIMIT_POWER ? "kW" : "A";
  if (c.applied >= 0)
  {
    mqttSerial.printf("Power limit set to %.1f %s\n", c.applied, unit);
    if (limitLog.changed(c.applied, millis()))
      eventAddf("Power limit set to %.1f %s", c.applied, unit);
    c.applied = -1;
  }
  unsigned uncounted = 0;
  if (limitLog.flush(millis(), uncounted))
    eventAddf("Power limit at %.1f %s after %u more changes", limitLog.last, unit, uncounted);
  if (c.released)
  {
    mqttSerial.println("Power limit switched off");
    eventAddf("Power limit switched off");
    c.released = false;
  }
  if (c.stateChanged)
  {
    c.stateChanged = false;
    configLock();
    // On or off is saved at once, a new value when due. What the unit held before the first write is saved at once
    // too: its limit 1 is only in the configuration (the block in RTC memory keeps its size across updates)
    bool switched = config.ctlLimitOn != c.on || config.ctlLimitOrigValue != c.origLimit;
    config.ctlLimitOn = c.on;
    config.ctlLimitValue = c.value;
    config.ctlLimitOrig = c.origEnable;
    config.ctlLimitOrigValue = c.origLimit;
    strlcpy(config.ctlLimitSw, c.softwareId, sizeof(config.ctlLimitSw));
    heldStateChanged(switched);
    configUnlock();
  }
}

// The unit's own energy meter: identification, then a read a minute. Heat pump task only. Not on the HT outdoor
// unit's controller: no meter there, and the DIII reader owns the quiet time.
static void meterTick()
{
  MeterReader &m = unitMeter;
  if (config.protocol != 'I' || strstr(config.model, "ERRQ-ERSQ outdoor") != nullptr)
  {
    if (m.status != CONTROL_OFF)
    {
      m.reset();
      haDeviceModel = "Altherma";
    }
    return;
  }
  if (busy)
    return;
  if (m.exchange == nullptr)
    m.exchange = x10aExchange;
  m.pause = x10aPause;
  ControlStatus before = m.status;
  bool hadModel = m.model[0] != 0;
  m.tick(millis());
  if (!hadModel && m.model[0])
  {
    mqttSerial.printf("Unit model: %s\n", m.model);
    haDeviceModel = m.model; // the Home Assistant device shows it, with its own sensor
    haExtraSetup();
    discoveryDirty = true;
  }
  if (m.status == before)
    return;
  if (m.status == CONTROL_READY)
    mqttSerial.printf("Unit energy meter: %lu kWh produced (software %s)\n", (unsigned long)m.heatKWh, m.softwareId);
  else
    mqttSerial.printf("Unit energy meter: %s (software %s)\n", controlStatusName(m.status), m.softwareId);
  if ((before == CONTROL_READY) != (m.status == CONTROL_READY))
  {
    haExtraSetup(); // its sensor joins (or leaves) the Home Assistant discovery
    discoveryDirty = true;
  }
}

// Diagnostics: a read of the hydro board's memory asked from the web page (R command, 16 bytes a time, nothing
// written). The page asks with memoryRequest() and polls memoryResult(); the heat pump task does the reads.
#define MEMORY_READ_MAX 64
static volatile bool memReqPending = false, memReqDone = false, memReqOk = false;
static volatile uint16_t memReqAddr = 0;
static volatile uint8_t memReqLen = 0;
static char memHex[MEMORY_READ_MAX * 2 + 1];

bool memoryRequest(uint16_t addr, uint8_t len)
{
  if (memReqPending || len == 0 || len > MEMORY_READ_MAX)
    return false;
  memReqAddr = addr;
  memReqLen = len;
  memReqDone = false;
  memReqPending = true;
  return true;
}

void memoryResult(JsonDocument &doc)
{
  doc["busy"] = memReqPending;
  doc["done"] = memReqDone;
  doc["ok"] = memReqOk;
  char a[8];
  snprintf(a, sizeof(a), "0x%04X", memReqAddr);
  doc["addr"] = a;
  doc["len"] = memReqLen;
  doc["hex"] = memReqDone && memReqOk ? memHex : "";
}

static void memoryTick()
{
  if (!memReqPending)
    return;
  bool ok = true;
  size_t pos = 0;
  for (uint16_t off = 0; off < memReqLen && ok; off += 16)
  {
    uint8_t row[16];
    ok = x10aLink().readRam(memReqAddr + off, row);
    for (size_t i = 0; ok && i < 16 && off + i < memReqLen; i++)
      pos += snprintf(memHex + pos, sizeof(memHex) - pos, "%02X", row[i]);
  }
  memHex[ok ? pos : 0] = 0;
  memReqOk = ok;
  memReqDone = true;
  memReqPending = false;
}

// Diagnostics: a dump of a whole range of the hydro board's memory, for the people mapping a software without an
// image (R command, 16 bytes a frame, nothing written). Asked from the web page, read by the heat pump task a few
// frames at a time between its polls, kept until the next dump, served by /api/memory/dump as text lines
// "3000: 00 11 ... FF" (a frame that never answered reads "??"), with one header line naming the unit.
#define MEMORY_DUMP_MAX 16384          // bytes in one dump: the kWh block 0x0800-0x0FFF, or 0x3000-0x5FFF (12 KB)
#define MEMORY_DUMP_FRAMES_PER_TICK 16 // about 0.6 s of the heat pump task per tick
#define MEMORY_DUMP_TRIES 3
#define MEMORY_DUMP_KEEP_MS (30UL * 60UL * 1000UL) // the buffer is freed this long after the dump
#define MEMORY_DUMP_LINE 54                         // "XXXX: " + 16 x "XX " with the last space a newline
static uint8_t *dumpBuf = nullptr, *dumpMiss = nullptr; // the bytes, and one bit per frame that did not answer
static volatile uint16_t dumpFrom = 0, dumpLen = 0, dumpPos = 0, dumpMissing = 0;
static volatile bool dumpActive = false, dumpDone = false;
static uint8_t dumpTries = 0;
static unsigned long dumpDoneAt = 0;
static char dumpHeader[160];

static void memoryDumpFree()
{
  free(dumpBuf);
  free(dumpMiss);
  dumpBuf = dumpMiss = nullptr;
  dumpDone = false;
  dumpLen = 0;
}

bool memoryDumpRequest(uint16_t from, uint16_t to)
{
  if (dumpActive || memReqPending || to < from)
    return false;
  uint32_t len = ((uint32_t)to - from + 16) / 16 * 16; // whole frames
  if (len > MEMORY_DUMP_MAX || (uint32_t)from + len > 0x10000)
    return false;
  memoryDumpFree();
  dumpBuf = (uint8_t *)malloc(len);
  dumpMiss = (uint8_t *)calloc(len / 16 / 8 + 1, 1);
  if (dumpBuf == nullptr || dumpMiss == nullptr)
  {
    memoryDumpFree();
    return false;
  }
  snprintf(dumpHeader, sizeof(dumpHeader), "# ESPAltherma %s, %s, software %s, %s, 0x%04X-0x%04X\n", ESPALTHERMA_VERSION,
           unitMeter.model[0] ? unitMeter.model : (survey.unitModel[0] ? survey.unitModel : "unit ?"),
           unitMeter.softwareId[0] ? unitMeter.softwareId : "?", config.model[0] ? config.model : "no model", from, (unsigned)(from + len - 1));
  dumpFrom = from;
  dumpLen = (uint16_t)len;
  dumpPos = 0;
  dumpMissing = 0;
  dumpTries = 0;
  dumpActive = true;
  return true;
}

void memoryDumpStatus(JsonDocument &doc)
{
  doc["active"] = dumpActive;
  doc["done"] = dumpDone;
  doc["from"] = dumpFrom;
  doc["len"] = dumpLen;
  doc["pos"] = dumpPos;
  doc["missing"] = dumpMissing;
}

bool memoryDumpReady() { return dumpDone && dumpBuf != nullptr; }

// The dump as text, from byte index on, for a chunked response: the header line, then one fixed-length line per frame
size_t memoryDumpText(size_t index, uint8_t *out, size_t maxLen)
{
  if (!memoryDumpReady())
    return 0;
  size_t hdr = strlen(dumpHeader), frames = dumpLen / 16, total = hdr + frames * MEMORY_DUMP_LINE, n = 0;
  while (index < total && n < maxLen)
  {
    if (index < hdr)
    {
      out[n++] = dumpHeader[index++];
      continue;
    }
    size_t f = (index - hdr) / MEMORY_DUMP_LINE, o = (index - hdr) % MEMORY_DUMP_LINE;
    char line[MEMORY_DUMP_LINE + 1];
    bool miss = dumpMiss[f / 8] >> (f % 8) & 1;
    int p = snprintf(line, sizeof(line), "%04X: ", (unsigned)(dumpFrom + f * 16));
    for (int i = 0; i < 16; i++)
      p += miss ? snprintf(line + p, sizeof(line) - p, "?? ") : snprintf(line + p, sizeof(line) - p, "%02X ", dumpBuf[f * 16 + i]);
    line[MEMORY_DUMP_LINE - 1] = '\n';
    while (o < MEMORY_DUMP_LINE && n < maxLen)
    {
      out[n++] = line[o++];
      index++;
    }
  }
  return n;
}

static void memoryDumpTick()
{
  if (dumpBuf != nullptr && dumpDone && !dumpActive && millis() - dumpDoneAt > MEMORY_DUMP_KEEP_MS)
    memoryDumpFree(); // the heap back, half an hour after the download was possible
  if (!dumpActive || dumpBuf == nullptr)
    return;
  for (int n = 0; n < MEMORY_DUMP_FRAMES_PER_TICK && dumpPos < dumpLen; n++)
  {
    uint8_t row[16];
    bool ok = x10aLink().readRam(dumpFrom + dumpPos, row);
    if (ok)
      memcpy(dumpBuf + dumpPos, row, 16);
    else if (++dumpTries < MEMORY_DUMP_TRIES)
      return; // the same frame again at the next tick, the poll in between
    else
    {
      memset(dumpBuf + dumpPos, 0, 16);
      dumpMiss[(dumpPos / 16) / 8] |= 1 << ((dumpPos / 16) % 8);
      dumpMissing++;
    }
    dumpTries = 0;
    dumpPos += 16;
  }
  if (dumpPos >= dumpLen)
  {
    dumpActive = false;
    dumpDone = true;
    dumpDoneAt = millis();
    mqttSerial.printf("Memory dump 0x%04X-0x%04X done, %u frames unanswered\n", dumpFrom, (unsigned)(dumpFrom + dumpLen - 1), dumpMissing);
  }
}

// The first stray byte dropped in front of a reply since the start is worth a line in the event history: the
// replies are read all the same, but the line picks up noise (long or unshielded wires, a weak supply).
static void strayByteNote()
{
  static bool noted = false;
  if (noted || x10aStrayBytes == 0)
    return;
  noted = true;
  eventAddf("X10A: a stray byte dropped before a reply (noise on the line)");
}

// The installer settings, read only (unitsettings.h): once the meter has found the unit loaded, every ten minutes
static void settingsTick()
{
  if (busy)
    return;
  const bool useSettings = config.protocol == 'I' && unitMeter.status != CONTROL_OFF && unitMeter.status != CONTROL_NO_ANSWER;
  // The heat pump task is the only writer. Perform reads locally and publish the result under the values lock.
  SettingsReader next = unitSettings;
  next.exchange = x10aExchange;
  const bool availabilityChanged = next.tick(millis(), useSettings ? unitMeter.softwareId : nullptr,
                                             unitMeter.status == CONTROL_READY && unitMeter.known);
  if (availabilityChanged || next.map != unitSettings.map || next.readAt != unitSettings.readAt)
  {
    valuesLock();
    unitSettings = next;
    valuesUnlock();
  }
  if (availabilityChanged)
  {
    if (next.everRead)
      mqttSerial.printf("Unit settings: %u read (software %s)\n", (unsigned)next.count(), unitMeter.softwareId);
    haExtraSetup(); // their sensors join (or leave) the Home Assistant discovery
    discoveryDirty = true;
  }
}

void controlLoop()
{
  strayByteNote();
  HP_STAGE("hot water target");
  controlTick(dhwControl, config.dhwTarget, "Hot water");
  HP_STAGE("leaving water target");
  controlTick(lwtControl, config.lwtTarget, "Leaving water");
  HP_STAGE("cooling target");
  controlTick(coolControl, config.coolTarget, "Cooling");
  HP_STAGE("additional zone target");
  controlTick(addControl, config.addTarget, "Additional zone");
  HP_STAGE("power limit");
  limitTick();
  HP_STAGE("unit counters");
  meterTick();
  HP_STAGE("memory read");
  memoryTick();
  HP_STAGE("memory dump");
  memoryDumpTick();
  HP_STAGE("save held targets");
  heldSaveTick();
  settingsTick();
  // Only on the HT outdoor unit: the hydrobox ports and the other units are never read by it
  bool diiiOn = config.protocol == 'I' && strstr(config.model, "ERRQ-ERSQ outdoor") != nullptr;
  DiiiStatus before = diii.status;
  HP_STAGE("DIII read");
  if (!diiiOn)
  {
    if (diii.status != DIII_OFF)
      diii.reset();
  }
  else if (!busy)
    diii.tick();
  if ((before == DIII_READY) != (diii.status == DIII_READY))
  {
    HP_STAGE("extra sensor list");
    haExtraSetup(); // its sensors join (or leave) the Home Assistant discovery
    discoveryDirty = true;
  }
}

// Owns the X10A link: runs the survey on request and queries the registries every config.frequency ms.
void hpTask(void *)
{
  for (;;)
  {
    unsigned long start = millis();
    watchdogHp();
    if (!config.model[0] && millis() - lastSurvey > 60000)
    { //No model yet: the heat pump may not have been connected, try again
      surveyRequested = true;
    }
    if (labelsDirty)
    {
      labelsDirty = false;
      HP_STAGE("reload values");
      reloadLabels();
    }
    if (surveyRequested)
    {
      HP_STAGE("survey");
      runSurvey();
    }
    // While a DIII phase is learnt, a 30 s poll would hit the short hydro frame every minute: shift it by 7 s
    unsigned long wait = config.frequency + (diii.learning() ? 7000 : 0);
    if (!busy && !webUpdateRunning() && (uint8_t)registryIDs[0] != 0xFF)
    {
      HP_STAGE("query");
      // A poll kept back while the unit restarts is not published: the values are those already sent
      if (pollRegistries())
        cycleReady = true;
      lastPollMs = millis();
      mqttSerial.printf("Done. Waiting %ld ms...", (long)(wait - (millis() - start)));
    }
    HP_STAGE("wait");
    while (millis() - start < wait && !surveyRequested && !labelsDirty)
    {
      watchdogHp();
      controlLoop();
      HP_STAGE("wait");
      delay(diii.idleMs()); // 100 ms, 10 ms while a DIII frame is being learnt or is due
    }
  }
}

void setupPins()
{
  if (config.thermPin >= 0)
  {
    // Its level was set by readEEPROM() just before (the state kept across restarts): an output starts low, which
    // closed an active-low relay until that state was restored, two seconds later on the boards with a screen
    pinMode(config.thermPin, OUTPUT);
  }

  if (coolConfigured())
    pinMode(config.coolPin, OUTPUT); // its level was set by readEEPROM() as well

  if (config.safetyPin >= 0)
  {
    //Inactive level first, then output: an output starts low, which would be active for a low-triggered relay
    digitalWrite(config.safetyPin, !safetyActiveState());
    pinMode(config.safetyPin, OUTPUT);
  }

  if (config.sg1Pin >= 0 && config.sg2Pin >= 0)
  {
    //Smartgrid pins - Set first to the inactive state, before configuring as outputs (avoid false triggering when initializing)
    digitalWrite(config.sg1Pin, sgInactiveState());
    digitalWrite(config.sg2Pin, sgInactiveState());
    pinMode(config.sg1Pin, OUTPUT);
    pinMode(config.sg2Pin, OUTPUT);
  }
}

// After a crash or a watchdog reset the core writes a dump of the tasks in the "coredump" partition before it
// restarts. Until now nothing read it: the event history said "crash" and that was all, and finding the cause took
// an owner with a USB cable and the tools to decode the partition (#639). What the dump says in short now goes to
// the event history at the next start: the task that crashed, the cause and the address, then the calls that led
// there, as addresses to look up in the firmware.elf of the release
// (xtensa-esp32-elf-addr2line -pfiaC -e firmware.elf <addresses>). The dump itself stays in its partition.
//
// This runs at a start that follows a crash: should reading the dump crash in its turn, the next start must not
// try again. A mark in the board's flash, next to the boot number, tells that a read was in progress (only written
// at a start that follows a crash).
#if __has_include(<esp_core_dump.h>)
#include <esp_core_dump.h>
#endif

static void crashReport()
{
#if defined(CONFIG_ESP_COREDUMP_ENABLE_TO_FLASH) && defined(CONFIG_ESP_COREDUMP_DATA_FORMAT_ELF) && __has_include(<esp_core_dump.h>)
  esp_reset_reason_t why = esp_reset_reason();
  if (why != ESP_RST_PANIC && why != ESP_RST_INT_WDT && why != ESP_RST_TASK_WDT && why != ESP_RST_WDT)
    return;
  Preferences prefs;
  prefs.begin(EVENT_NVS_NAMESPACE, false);
  if (prefs.getBool("crashread", false))
  {
    prefs.putBool("crashread", false);
    prefs.end();
    eventAddf("Crash report not read: reading the last one restarted the board");
    return;
  }
  prefs.putBool("crashread", true);
  esp_core_dump_summary_t *dump = nullptr;
  if (esp_core_dump_image_check() == ESP_OK)
    dump = (esp_core_dump_summary_t *)calloc(1, sizeof(esp_core_dump_summary_t));
  if (dump != nullptr && esp_core_dump_get_summary(dump) == ESP_OK)
  {
    dump->exc_task[sizeof(dump->exc_task) - 1] = 0;
#if CONFIG_IDF_TARGET_ARCH_XTENSA
    eventAddf("Crash in task %s at %08x, cause %u, address %08x", dump->exc_task, (unsigned)dump->exc_pc,
              (unsigned)dump->ex_info.exc_cause, (unsigned)dump->ex_info.exc_vaddr);
    char calls[EVENT_TEXT_SIZE] = "Crash calls:";
    size_t n = strlen(calls);
    for (uint32_t i = 0; i < dump->exc_bt_info.depth && i < 16 && n + 10 < sizeof(calls); i++)
      n += snprintf(calls + n, sizeof(calls) - n, " %08x", (unsigned)dump->exc_bt_info.bt[i]);
    if (dump->exc_bt_info.depth > 0)
      eventAddf("%s%s", calls, dump->exc_bt_info.corrupted ? " ?" : "");
#else
    eventAddf("Crash in task %s at %08x, cause %u, address %08x", dump->exc_task, (unsigned)dump->exc_pc,
              (unsigned)dump->ex_info.mcause, (unsigned)dump->ex_info.mtval);
#endif
  }
  free(dump);
  prefs.putBool("crashread", false);
  prefs.end();
#endif
}

void setup()
{
  heapMark("start");
  restartCauseLoad();
  eventBegin();
  eventAddf("Boot #%u: %s, firmware %s", eventBoot, resetReasonName(), ESPALTHERMA_VERSION);
  crashReport();
  Serial.begin(115200);
#if ARDUINO_USB_CDC_ON_BOOT && ARDUINO_USB_MODE
  Serial.setTxTimeoutMs(0); //USB port of the chip: do not block when no computer is connected
#endif
#ifdef SECOND_CONSOLE
  SECOND_CONSOLE.begin(115200);
#endif
  heapMark("serial");
  configLoad();
  heldRestoreAtBoot();
  EEPROM.begin(10);
  readEEPROM(); //the thermostat relay's kept state, as a level, before its pin becomes an output
  setupPins(); //relays to their inactive state first: they would float during the splash screen
  statsSetup();
  heapMark("config, pins, statistics");
  setupScreen();
  heapMark("screen");
  MySerial.begin(9600, SERIAL_CONFIG, config.rxPin, config.txPin);
  heapMark("heat pump serial port");
#ifdef ARDUINO_M5Stick_C_Plus
  gpio_pulldown_dis(GPIO_NUM_25);
  gpio_pullup_dis(GPIO_NUM_25);
#endif

  ArduinoOTA.onStart([]() {
    busy = true;
    watchdogPaused = true; // the upload runs inside ArduinoOTA.handle()
  });

  ArduinoOTA.onError([](ota_error_t error) {
    mqttSerial.print("Error on OTA - restarting");
    restart_board("ArduinoOTA upload failed");
  });

  setupMqttClient(); // also points the log stream at <base>/log
  client.setCallback(callback);
  heapMark("MQTT client");

  //Nothing blocks: WiFi, the setup access point and MQTT are handled by netLoop()
  netBegin();
  heapMark("network started");
  webBegin();
  heapMark("web server");

  initLabels();
  initRegistries();
  requestSurvey();
  heapMark("values list");
  lwtControl.kind = CONTROL_LWT;
  coolControl.kind = CONTROL_COOL;
  addControl.kind = CONTROL_ADD;
  diii.exchange = x10aExchange;
  diii.clock = millis;
  diii.log = diiiLog;
  diii.lock = valuesLock;
  diii.unlock = valuesUnlock;
  xTaskCreate(hpTask, "heatpump", 6144, nullptr, 1, nullptr); // it uses 2.5 KB (/api/heap): the rest is heap the HTTPS connections need
  watchdogBegin();
  heapMark("heat pump task");
  mqttSerial.print("ESPAltherma started!");
  mqttSerial.printf(" Last reset: %s%s%s\n", resetReasonName(), restartCause[0] ? ": " : "", restartCause);
}

#ifdef ARDUINO_M5Stack_ATOM
#include "statusled.h"
#define STATUS_LED_PIN 27 // the Atom Lite's RGB LED

// The Atom's status light (statusled.h): it breathes blue when all is well, amber when the broker or the heat pump
// does not answer, red without a network. Left alone when one of the configured pins is the LED's.
static void statusLedLoop()
{
  static unsigned long last = 0;
  static StatusLedColor shown = {0, 0, 0};
  unsigned long now = millis();
  if (now - last < 40)
    return;
  last = now;
  for (int pin : {(int)config.rxPin, (int)config.txPin, (int)config.thermPin, (int)config.coolPin, (int)config.sg1Pin, (int)config.sg2Pin, (int)config.safetyPin})
    if (pin == STATUS_LED_PIN)
      return;
  bool answers = false;
  for (size_t i = 0; i < 32 && (uint8_t)registryIDs[i] != 0xFF; i++)
    answers = answers || registryOk[i];
  bool brokerWanted = config.mqttServer[0] != 0 && !config.mqttOff;
  StatusLedState state = statusLedState(netPolicy.online(), brokerWanted, client.connected(), answers);
  StatusLedColor c = statusLedColor(state, statusLedLevel(now));
  if (c.r == shown.r && c.g == shown.g && c.b == shown.b)
    return;
  shown = c;
  neopixelWrite(STATUS_LED_PIN, c.r, c.g, c.b);
}
#endif

void loop()
{
  watchdogLoop();
#ifdef ARDUINO_M5Stack_ATOM
  statusLedLoop();
#endif
  LOOP_STAGE("Smart Grid timeout");
  sgTimeoutLoop();
  LOOP_STAGE("network");
  netLoop();
  LOOP_STAGE("Improv");
  improv.loop();
#ifdef SECOND_CONSOLE
  improv2.loop();
#endif
  LOOP_STAGE("web");
  webLoop();
  //The heat pump task does the querying, we publish its results
  extraLoop();
  if (cycleReady && !webUpdateRunning() && !mqttDiscoverySending()) // a poll under way when the upload began is published after it
  {
    cycleReady = false;
    LOOP_STAGE("publish values");
    publishValues();
    heapMark("first values published");
  }
  if (surveyReady && mqttReady())
  {
    LOOP_STAGE("publish survey");
    publishSurvey();
    heapMark("survey published");
  }
  if ((discoveryDirty || mqttDiscovery.due(millis())) && mqttReady())
  {
    if (discoveryDirty)
      mqttDiscovery.changed(); // until the broker has taken it, every connection starts with it
    discoveryDirty = false;
    mqttDiscovery.disconnected(); // once for this connection, whatever comes of it
    LOOP_STAGE("HA discovery");
    publishHomeAssistantDeviceDiscovery();
    heapMark("Home Assistant discovery");
  }
  if (fwUpdate.dirty && mqttReady())
  {
    fwUpdate.dirty = false;
    LOOP_STAGE("update entity");
    publishUpdateEntity();
  }
  if ((dhwControl.changed || lwtControl.changed || coolControl.changed || addControl.changed || limitControl.changed) && mqttReady())
  {
    LOOP_STAGE("target controls state");
    if (dhwControl.changed)
    {
      dhwControl.changed = false;
      publishControl(dhwControl);
    }
    if (lwtControl.changed)
    {
      lwtControl.changed = false;
      publishControl(lwtControl);
    }
    if (coolControl.changed)
    {
      coolControl.changed = false;
      publishControl(coolControl);
    }
    if (addControl.changed)
    {
      addControl.changed = false;
      publishControl(addControl);
    }
    if (limitControl.changed)
    {
      limitControl.changed = false;
      publishLimit();
    }
  }
  LOOP_STAGE("idle");
  delay(5);
}
