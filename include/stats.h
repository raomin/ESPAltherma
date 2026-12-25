#ifndef ESPALTHERMA_STATS_H
#define ESPALTHERMA_STATS_H

// Energy and cycle statistics, computed on the board from the values it already reads:
//  - heat output: flow x (leaving water - return water) x 4.18 kJ/kg.K. The leaving water is the sensor after the backup
//    heater (R2T) when the unit has one and it reads, the one before it (R1T) otherwise: the water the house gets, and
//    the heater's heat counted with its electricity. Hot water uses the same return sensor, never the tank's.
//    On the ECH2O the heater sits in the tank, and the sensor after it on the tank coil's return while the unit makes
//    hot water (47 C out of the exchanger, 40 C there, 40 C return): these units take R1T in every mode, and the
//    heater's kW is added to the heat while a step is on, as the unit's own counters do.
//  - electrical input, estimated: the inverter's current x the phase voltage (a setting, 230 V by default, or the
//    unit's own reading when it has one), x 3 on a three-phase unit (the reported current is one phase's), plus a
//    fixed auxiliary power (pump, electronics) while the compressor or the pump runs, plus the backup heater's kW per step while
//    a step is on. The inverter's part is apparent power (VA) unless the power factor setting says otherwise: an
//    estimate, named as such.
//  - COP, estimated: the ratio of the two, while the compressor runs, outside defrosts and the first two minutes of a
//    run, smoothed over a few readings, and dropped when it makes no sense (above 11, or above what the temperatures
//    allow: Carnot x 0.55).
//  - the day's energies per mode (heating, hot water, cooling, told by the 3-way valve and the operation mode) and
//    their COP, the compressor starts (today, last hour), the last run and pause, the defrosts and the backup heater's
//    time. The day changes at the local midnight (the time zone offset is a setting the web page keeps up to date).
// The thresholds follow the ones the Daikin Cycle ML integration settled on with its users (3 rps = running, runs
// under 120 s are transients, 14 kW and COP 11 as sanity caps).
// The day's counters live in the RTC memory: they survive a restart of the board, not a power cut.
// No Arduino dependency in the logic: the native tests feed it readings and a clock.

#include <stdint.h>
#include <string.h>
#include <math.h>

#define STATS_RUN_RPS 3.0f
#define STATS_TRANSIENT_S 120
#define STATS_HEATER_PROOF_S 180 // a backup heater on with flow and no rise across it for that long is not heating
#define STATS_MAX_HEAT_KW 30.0f // the heat a sample may show without the unit's capacity (settings.maxHeatKW narrows it)
#define STATS_MAX_COP 11.0f
#define STATS_CARNOT_FACTOR 0.55f
#define STATS_MIN_SAMPLES 3
#define STATS_STARTS_RING 24
#define STATS_MAGIC 0x53544132u // "STA2"

enum StatsMode : uint8_t
{
  STATS_HEATING = 0,
  STATS_DHW = 1,
  STATS_COOLING = 2
};

// One set of readings, as the page keys them. NAN: not read.
struct StatsInput
{
  float inv = NAN;     // compressor speed (rps or Hz)
  float flow = NAN;    // l/min
  float lw = NAN;      // leaving water before the backup heater (R1T)
  float lwAfter = NAN; // leaving water after the backup heater (R2T), when the unit has that sensor
  float inlet = NAN;   // return water (R4T)
  float amp = NAN;     // inverter primary current (A)
  float volt = NAN;    // mains voltage, when the unit reports it
  float outdoor = NAN; // outdoor air
  int v3 = -1;         // 3-way valve: 1 = hot water, 0 = space, -1 unknown
  int defrost = -1;    // 1 = defrosting
  int buh = -1;        // backup heater step 1 on
  int buh2 = -1;       // backup heater step 2 on
  bool cooling = false; // the operation mode says cooling
};

struct StatsSettings
{
  float voltage = 230; // the phase voltage (line to neutral), on three phases too
  uint8_t phases = 1;
  float buhKW[2] = {3, 3}; // the backup heater's steps (3 kW each on the 6 kW kits, 3 and 6 on the 9 kW ones)
  float auxW = 0; // the configuration gives 100 W by default (config.h); 0 here keeps the tests' arithmetic plain
  float powerFactor = 1; // cos phi of the inverter's draw: 1 keeps the VA, a meter on the unit gives the real one (0.6 to 0.9 at low load)
  int tzMinutes = 0;
  float maxHeatKW = STATS_MAX_HEAT_KW; // above it a sample is a sensor glitch, not heat: 1.6 x the unit's nominal capacity when known
  bool heaterInTank = false; // ECH2O: the backup heater heats the tank, not the water that passes the sensors
};

// What survives a restart (RTC memory): the day's accumulators
struct StatsDay
{
  uint32_t magic;
  int32_t day;             // local day number (epoch / 86400), -1 while the clock is not set
  float heatKWh[3];        // per mode
  float elecKWh[3];
  uint16_t samples[3];     // readings that fed the energies, per mode
  uint16_t starts;         // compressor starts today
  uint16_t defrosts;
  uint32_t runSec;         // compressor run time today
  uint32_t buhSec;         // backup heater time today
  uint32_t startAt[STATS_STARTS_RING]; // the last starts (epoch seconds, or uptime seconds without a clock)
  uint8_t startCount;
  uint32_t lastRunSec, lastPauseSec;
  uint8_t running; // a run was going on at the last reading: after a restart of the board, the same run goes on
};

class Stats
{
public:
  StatsSettings settings;
  StatsDay *day = nullptr; // the caller gives the RTC block

  // Live figures, NAN when not known
  float heatKW = NAN, elecKW = NAN, cop = NAN;
  bool running = false, inRun = false;
  StatsMode mode = STATS_HEATING;
  uint32_t runStartedAt = 0, pauseStartedAt = 0; // seconds (same clock as startAt)
  uint32_t lastSampleAt = 0;
  bool haveSample = false;
  float copSmoothed = NAN;
  bool lastDefrost = false;
  // The backup heater's bit without its heat (heaterCounts)
  bool flowSeen = false;         // the flow value read above zero once: a zero is then a stopped pump
  uint32_t heaterColdSince = 0;  // since when the heater is on with water flowing and no rise across it (0: not)
  bool heaterAbsent = false;     // an episode like that was seen: the bit is not counted from its first second
  bool heaterNotHeating = false; // raised once when that is found, for the caller's event history
  bool clockSeen = false;
  bool runBeforeRestart = false; // the RTC block says a run was going on when the board restarted
  bool runStateKnown = false;    // a reading since the start told whether the compressor runs

  // What a day's block can hold: a day's worth at most. The mark alone does not tell a day kept from before the
  // restart from memory that holds something else behind a mark left there: seen on a board that went through a
  // build with another layout, 9.1e11 kWh of heat for the day, published as such.
  static bool plausible(const StatsDay &d)
  {
    for (int m = 0; m < 3; m++)
      if (!(d.heatKWh[m] >= 0 && d.heatKWh[m] < 2000) || !(d.elecKWh[m] >= 0 && d.elecKWh[m] < 2000)) // a NAN fails too
        return false;
    return d.runSec <= 172800UL && d.buhSec <= 172800UL && d.day >= -1 && d.day < 100000;
  }

  void begin(StatsDay *rtc)
  {
    day = rtc;
    if (day->magic != STATS_MAGIC || !plausible(*day))
    {
      memset(day, 0, sizeof(*day)); // a power-up: the RTC memory holds anything
      day->magic = STATS_MAGIC;
      day->day = -1;
    }
    runBeforeRestart = day->running != 0;
  }

  void resetDay(int32_t d)
  {
    // Daily totals reset; the sliding last-hour ring and the current/last cycle span midnight.
    memset(day->heatKWh, 0, sizeof(day->heatKWh));
    memset(day->elecKWh, 0, sizeof(day->elecKWh));
    memset(day->samples, 0, sizeof(day->samples));
    day->starts = day->defrosts = 0;
    day->runSec = day->buhSec = 0;
    day->magic = STATS_MAGIC;
    day->day = d;
  }

  // Local day number from an epoch (0: clock not set)
  int32_t dayOf(uint32_t epoch) const
  {
    if (epoch == 0)
      return -1;
    return (int32_t)((epoch + settings.tzMinutes * 60L) / 86400L);
  }

  // One reading. epoch: the clock (0 when not set), uptime: seconds since boot.
  // A cycle in which the unit gave no reading: no power to show and nothing added. The run in progress, the
  // starts and the day stay as they are. The next reading counts the time since the last one like any other,
  // unless the silence lasted more than ten minutes (update(): nothing is added across such a gap).
  void noReading()
  {
    heatKW = elecKW = cop = NAN;
  }

  // Whether the backup heater's bit counts as a heater that draws power. The board sets it on units that have no
  // heater at all: during every defrost, and for hours while the thermostat is off (#717, #741: 26 kWh of
  // electricity in a day that nothing drew). Two things tell, when the unit gives them:
  //  - no flow: a heater is never on in standing water, so with the pump stopped the bit is a command only;
  //  - with flow and both leaving water sensors: the one after the heater must read above the one before it. After
  //    STATS_HEATER_PROOF_S without a third of the rise its steps should give, it is not heating.
  // Once seen, the bit is not counted until the water does rise across the heater. A heater in the tank (ECH2O) is
  // not on the water path: always counted, as is a unit that gives neither value.
  bool heaterCounts(const StatsInput &in, uint32_t now)
  {
    bool on = in.buh == 1 || in.buh2 == 1;
    if (!isnan(in.flow) && in.flow > 0.5f)
      flowSeen = true; // also while the heater is off: that is when the pump is known to give a figure
    if (!on)
    {
      heaterColdSince = 0;
      return false;
    }
    if (settings.heaterInTank)
      return true;
    if (flowSeen && !isnan(in.flow) && in.flow <= 0.5f)
    {
      heaterColdSince = 0;
      return false;
    }
    bool both = !isnan(in.flow) && in.flow > 0.5f && !isnan(in.lw) && !isnan(in.lwAfter) && in.lwAfter > 0;
    if (!both)
      return !heaterAbsent;
    float kw = (in.buh == 1 ? settings.buhKW[0] : 0) + (in.buh2 == 1 ? settings.buhKW[1] : 0);
    float expected = kw / (in.flow / 60.0f * 4.18f);
    if (kw <= 0 || in.lwAfter - in.lw >= expected / 3)
    {
      heaterColdSince = 0;
      heaterAbsent = false; // it heats
      return true;
    }
    if (!heaterColdSince)
      heaterColdSince = now ? now : 1;
    if (!heaterAbsent && now - heaterColdSince >= STATS_HEATER_PROOF_S)
    {
      heaterAbsent = true;
      heaterNotHeating = true;
    }
    return !heaterAbsent;
  }

  void update(const StatsInput &in, uint32_t epoch, uint32_t uptime)
  {
    uint32_t now = epoch ? epoch : uptime;
    int32_t d = dayOf(epoch);
    if (epoch && !clockSeen)
    {
      // The clock arrived (seconds after the Wi-Fi, usually): what was counted since the boot is today's, and the
      // moments kept in uptime seconds move to the epoch. Moments from before a restart are already epoch ones.
      clockSeen = true;
      uint32_t shift = epoch - uptime;
      auto rebase = [shift](uint32_t &t) { if (t && t < 1000000000u) t += shift; };
      rebase(runStartedAt);
      rebase(pauseStartedAt);
      rebase(lastSampleAt);
      for (uint8_t i = 0; i < STATS_STARTS_RING; i++)
        rebase(day->startAt[i]);
      if (day->day == -1)
        day->day = d;
    }
    // Only the clock tells that the day changed. A reading that comes before the clock is set (after a restart,
    // where the clock did not survive it, until the time server answers) knows no day: it emptied the counters
    // kept from before the restart (#663)
    if (epoch && day->day != d)
      resetDay(d);
    float dt = haveSample && now > lastSampleAt ? (float)(now - lastSampleAt) : 0;
    if (dt > 600)
      dt = 0; // a gap (a restart, a lost unit): nothing is integrated across it
    lastSampleAt = now;
    haveSample = true;

    // mode
    if (in.v3 == 1)
      mode = STATS_DHW;
    else if (in.cooling)
      mode = STATS_COOLING;
    else
      mode = STATS_HEATING;

    // compressor runs and pauses
    bool runNow = !isnan(in.inv) && in.inv >= STATS_RUN_RPS;
    bool sameRunAsBeforeRestart = !runStateKnown && runBeforeRestart; // the board restarted (an update) during a run
    if (!isnan(in.inv))
      runStateKnown = true;
    if (runNow && !inRun)
    {
      inRun = true;
      runStartedAt = now;
      if (!sameRunAsBeforeRestart)
      {
        if (pauseStartedAt)
          day->lastPauseSec = now - pauseStartedAt;
        day->starts++;
        day->startAt[day->startCount % STATS_STARTS_RING] = now;
        day->startCount++;
      }
    }
    else if (!runNow && inRun)
    {
      inRun = false;
      day->lastRunSec = now - runStartedAt;
      pauseStartedAt = now;
      copSmoothed = NAN;
    }
    running = runNow;
    if (runStateKnown)
      day->running = inRun; // kept for a restart, once known (a reading without the inverter keeps the last)
    if (runNow)
      day->runSec += (uint32_t)dt;
    // either step: a unit can switch the second one alone (#724); not a bit without its heat (heaterCounts)
    bool heater = heaterCounts(in, now);
    if (heater)
      day->buhSec += (uint32_t)dt;
    bool defrost = in.defrost == 1;
    if (defrost && !lastDefrost)
      day->defrosts++;
    lastDefrost = defrost;

    // powers. The leaving water is the sensor after the backup heater (R2T) when the unit has one and it reads (0 when
    // it is not fitted): the water the house gets, and the heater's heat counts along with its electricity. With the
    // heater in the tank that sensor is on the tank coil's return in hot water mode: the one before it is taken in
    // every mode (no switch between two sensors at each change of mode), the other only when it is the only one
    bool buhOn = heater;
    bool afterReads = !isnan(in.lwAfter) && in.lwAfter > 0;
    float lwOut = afterReads && !(settings.heaterInTank && (!isnan(in.lw) || mode == STATS_DHW)) ? in.lwAfter : in.lw;
    heatKW = NAN;
    if ((runNow || buhOn) && !isnan(in.flow) && in.flow > 0.5f && !isnan(lwOut) && !isnan(in.inlet))
    {
      float delta = mode == STATS_COOLING ? in.inlet - lwOut : lwOut - in.inlet;
      float kw = in.flow / 60.0f * 4.18f * delta;
      if (kw < 0)
        kw = 0;
      heatKW = kw > settings.maxHeatKW ? NAN : kw; // a 16 kW unit makes 15 kW water-side on a cold start: the cap is the unit's
    }
    if (settings.heaterInTank && buhOn)
    {
      // The water does not carry this heater's heat: counted as on the electricity side, with or without flow
      float heater = (in.buh == 1 ? settings.buhKW[0] : 0) + (in.buh2 == 1 ? settings.buhKW[1] : 0);
      heatKW = (isnan(heatKW) ? 0 : heatKW) + heater;
    }
    elecKW = NAN;
    if (!isnan(in.amp))
    {
      float v = !isnan(in.volt) && in.volt > 100 ? in.volt : settings.voltage;
      float kw = in.amp * v * (settings.phases == 3 ? 3.0f : 1.0f) * settings.powerFactor / 1000.0f; // the phase voltage, one phase's current
      if (runNow || (!isnan(in.flow) && in.flow > 0.5f)) // the pump also runs on its own, before and after the compressor
        kw += settings.auxW / 1000.0f;
      if (heater && in.buh == 1)
        kw += settings.buhKW[0];
      if (heater && in.buh2 == 1)
        kw += settings.buhKW[1];
      elecKW = kw;
    }

    // energies of the day, while the compressor or the backup heater runs
    if ((runNow || buhOn) && dt > 0)
    {
      if (!isnan(heatKW))
        day->heatKWh[mode] += heatKW * dt / 3600.0f;
      if (!isnan(elecKW))
        day->elecKWh[mode] += elecKW * dt / 3600.0f;
      if (!isnan(heatKW) && !isnan(elecKW) && day->samples[mode] < 65535)
        day->samples[mode]++;
    }

    // COP of the moment
    cop = NAN;
    bool settled = runNow && now - runStartedAt >= STATS_TRANSIENT_S && !defrost;
    if (settled && !isnan(heatKW) && !isnan(elecKW) && elecKW > 0.1f && heatKW > 0.1f)
    {
      float c = heatKW / elecKW;
      float ceiling = carnotCeiling(lwOut, in.outdoor);
      if (c <= STATS_MAX_COP && (isnan(ceiling) || c <= ceiling))
        copSmoothed = isnan(copSmoothed) ? c : copSmoothed + 0.3f * (c - copSmoothed);
    }
    if (settled && !isnan(copSmoothed))
      cop = copSmoothed;
  }

  // Carnot ceiling x 0.55, NAN when the temperatures are not known or give no lift
  static float carnotCeiling(float lw, float outdoor)
  {
    if (isnan(lw) || isnan(outdoor) || lw <= outdoor)
      return NAN;
    float th = lw + 273.15f, tc = outdoor + 273.15f;
    return th / (th - tc) * STATS_CARNOT_FACTOR;
  }

  // The day's COP of a mode, NAN until enough readings
  float copToday(StatsMode m) const
  {
    if (day->samples[m] < STATS_MIN_SAMPLES || day->elecKWh[m] < 0.05f)
      return NAN;
    float c = day->heatKWh[m] / day->elecKWh[m];
    return c > STATS_MAX_COP ? NAN : c;
  }

  // Compressor starts in the last hour
  int startsLastHour(uint32_t epoch, uint32_t uptime) const
  {
    uint32_t now = epoch ? epoch : uptime;
    int n = 0;
    uint8_t count = day->startCount < STATS_STARTS_RING ? day->startCount : STATS_STARTS_RING;
    for (uint8_t i = 0; i < count; i++)
      if (now - day->startAt[i] < 3600)
        n++;
    return n;
  }

  // Seconds of the current run or pause
  uint32_t currentSec(uint32_t epoch, uint32_t uptime) const
  {
    uint32_t now = epoch ? epoch : uptime;
    uint32_t since = inRun ? runStartedAt : pauseStartedAt;
    return since ? now - since : 0;
  }
};

#endif
