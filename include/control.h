#ifndef ESPALTHERMA_CONTROL_H
#define ESPALTHERMA_CONTROL_H

// Experimental: sets the hot water target and the leaving water target of the heat pump through the X10A port.
//
// The user interface owns the setpoints it shows and re-sends them every second, so they cannot be changed
// from the X10A port. But when a setpoint mode is "weather dependent", the hydro board computes that target
// itself from its curve (a setpoint at a low outdoor temperature, one at a high outdoor temperature).
// ESPAltherma writes the wanted target into both points of the curve: a flat curve, so the target holds
// whatever the weather. The curve lives in the board's RAM (applied within a second) and in its memory (so
// it survives a restart). Both are written: the RAM at once, the memory 30 s later and at most every 5
// minutes, to spare it.
//
// RAM only (opt-in): for a target that changes often (an automation following the price or the solar surplus),
// the memory is never written. The target is held instead: a restart of the heat pump reloads the unit's curve
// from its memory, and the next read-back (every 2 minutes) writes the held target into the RAM again, as the
// power limit does. A restore releases it; the unit's memory still holds its own curve.
//
// The curve found before the first write is remembered (the caller keeps it across restarts): a restore request
// writes it back, both points at once, in the RAM and in the memory.
//
// What the thermostat really aims for can differ from the curve: the hot water target is capped by the
// maximum the heat pump reaches on its own at the current outdoor temperature, and the leaving water target
// carries the interface's shift and any modulation. Both are read back and reported as the effective target.
//
// The addresses are specific to a software version of the hydro board, read with the 'L' command. Only the
// versions listed in CONTROL_PROFILES are supported; nothing is ever written on another one.
//
// No Arduino dependency: the frame exchange is injected, so a unit test drives it with a fake unit.

#include <stdint.h>
#include <stdio.h>
#include <string.h>

#define CONTROL_FRAME_MAX 24
#define CONTROL_SAVE_DELAY_MS 30000UL       // the target is saved in the unit's memory once unchanged for this long
#define CONTROL_SAVE_INTERVAL_MS 300000UL   // and at most this often
#define CONTROL_CHECK_INTERVAL_MS 600000UL  // the unit is identified again (mode, limits) this often
#define CONTROL_RETRY_FIRST_MS 30000UL      // a unit not ready yet (no answer, or its limits still empty just after a
                                            // power-up) is tried again this soon, then twice as long each time
#define CONTROL_READ_INTERVAL_MS 120000UL   // the target is read back this often (the interface may change it)
#define CONTROL_READ_AFTER_WRITE_MS 5000UL  // and this long after a write, once the board has recomputed
#define CONTROL_ID_PAUSE_MS 1500UL          // between the software command a board did not answer and registry 0x60
#define CONTROL_ID_RETRY_PAUSE_MS 3000UL    // and before that registry is asked a second time, when nothing came back

// Sends a frame and collects the reply bytes. Returns the number of bytes received (0: no answer).
// firstByteMs: how long to wait for the first byte (a memory write is acknowledged once done).
typedef size_t (*X10aExchangeFn)(const uint8_t *frame, size_t len, uint8_t *reply, size_t maxLen, unsigned long firstByteMs);

// A target the board computes from a two-point curve, and where it keeps everything about it
struct CurveSpec
{
  uint16_t ramA, ramB;     // RAM words (value * 256) of the two curve setpoints
  uint16_t memA, memB;     // the same settings in the board's memory (6-bit value above a minimum, in bits 7..2)
  uint16_t slotA, slotB;   // RAM records of their allowed ranges: 5 bytes [?, ?, span, minimum, step]
  uint16_t modeByte;       // memory byte of the setpoint mode
  uint8_t modeMask;        // bits set when the target follows the curve (0: the mode is not known, not checked)
  uint16_t ramEffective;   // what the thermostat really aims for (0: not known)
  uint16_t ramCeiling;     // the unit's own maximum, which caps the target (0: none)
  uint8_t ramMinimum;      // verified lower DHW target in RAM-only mode (0: keep the setting limits)
  uint16_t ramReheat;      // the reheat setpoint [6-0C], which a reheat run aims for: follows a target held in RAM only (0: none)
};

// The power limitation (the installer's demand control), as the hydro board holds it in RAM: the enable byte
// (0 none, 1 continuous, 2 digital inputs), the kind byte (1 = power in kW, else current in A), limit 1 (a float
// in kW, a byte in A), the one continuous mode applies, and the active limit the board applies right now.
struct LimitSpec
{
  uint16_t ramEnable, ramKind, ramKw, ramAmp, ramActive; // all 0: not mapped on this board
  uint16_t ramActiveAmp;                                 // the active limit in A where the board keeps a second float (0: ramActive)
};

// The unit's lifetime counters in the hydro board's RAM (0: not mapped): the compressor's hours in each mode, the
// pump's hours and the compressor starts, all modes, 32-bit counts. The board loads them from its persistent block
// at start, each from its own slot of that block, which is how the same counter was found in every software; the
// starts are the sum of three per-mode counts in every software, the same check. 20002203 was read against its
// interface (Information > Operating hours), 18002904 on a unit.
// Then the energy of each mode: the heat produced in space heating, hot water and cooling (floats in kWh, their sum
// is the meter), the electricity used by all modes (a 32-bit count in kWh) and by space heating, hot water, cooling
// and the backup heater in space heating (32-bit counts in Wh, the same numbers in whole kWh add up to the first).
// 20002203 was read against its interface (each moved in its own mode only, the interface's energy data read the
// same). The three heat floats sit at the same persistent-block slots in every software (their sum is the meter:
// checked on 18002904 and on a 20002202 dump), and the electricity total is the store before the meter's in the
// function that fills the kWh block (13809 on an 18002904 = its Wh slots to the kWh); so those four come with the
// meter everywhere. The electricity of each mode stays on 20002203: on 18002904 the slot that is empty on 20002203
// holds the largest count (8712 of 13809 kWh), so the slots do not mean the same on every software.
// Last, the operating hours of the Altherma Hybrid's gas boiler in space heating and in hot water: 32-bit counts
// in the same block as the compressor's, on software 9051 only.
struct UnitCounters
{
  uint16_t hoursHeating, hoursCooling, hoursDhw, hoursPump, starts;
  uint16_t heatHeating, heatDhw, heatCooling;
  uint16_t elecAll, elecHeating, elecDhw, elecCooling, elecBackup;
  uint16_t hoursBoilerHeating, hoursBoilerDhw; // the gas boiler of the Altherma Hybrid
};

// A scheduled disinfection of the tank, in two bits of the RAM: one set while a disinfection runs, the other when
// the last one did not complete (its time limit reached before the hold time was over, or stopped before its end),
// kept across restarts until the next one starts. Both found in the board's software (#702), not yet seen to change
// on a unit. The on/off byte of the memory image (index 77) has bit 7 set for either of the two, in every software.
struct DisinfectionBits
{
  uint16_t ramRunning;      // its bit set while a disinfection runs (0: not mapped)
  uint8_t runningMask;
  uint16_t ramNotCompleted; // its bit set while the last disinfection is not completed (0: not mapped)
  uint8_t notCompletedMask;
};

struct ControlProfile
{
  const char *softwareId; // software version of the hydro board, 8 digits as reported by the 'L' command
  CurveSpec dhw;          // hot water target
  CurveSpec lwt;          // leaving water target of the main zone
  LimitSpec limit;        // power limitation (missing on the boards not mapped for it)
  uint16_t ramHeatKwh;    // the unit's own energy meter, the heat produced in kWh as a 32-bit count (0: not mapped)
  UnitCounters counters;  // its operating hours and compressor starts (0: not mapped)
  CurveSpec cool;         // cooling leaving water target of the main zone (experimental, 20002203 only)
  CurveSpec add;          // heating leaving water target of the additional zone (experimental, 20002203 only)
  uint16_t ramWaterBar;   // the water pressure the Hybrid's gas boiler measures, a float in bar (0: not mapped)
  DisinfectionBits disinfection; // a scheduled disinfection of the tank, running or not completed (0: not mapped)
};

// The energy meter (the heat produced since the installation, the user interface's energy data) is a 32-bit count
// in the register area, cast from a float that is the sum of the heat of the three modes; the same code in every
// software, the two numbers equal on the units read (76F2, 18002904, 20002203, 20002202).
static const ControlProfile CONTROL_PROFILES[] = {
    // A = mild weather point, B = cold weather point. The memory bytes and mode bits are the same on both boards.
    // 16 kW EAVH/EAVX/EAVZ/EABH/EABX DA, DF and DJ series: measured on an EAVH16S18DA6V (the meter and the counters
    // read on the same unit: the meter equals the sum of the three mode floats, the starts the sum of the three
    // per-mode counts).
    {"18002904",
     {0x187A, 0x18B8, 366, 367, 0x30C0, 0x30C5, 278, 0x01, 0x1306, 0x1552},
     {0x187C, 0x18BA, 373, 372, 0x30CF, 0x30CA, 374, 0x0C, 0x136A, 0},
     {0x2FE8, 0x2FE9, 0x1880, 0x2FC8, 0x19F4, 0}, // power limitation tested live on the same unit
     0x08C2,
     {0x1A90, 0x1A74, 0x1A22, 0x1A70, 0x1B44, 0x1AA0, 0x1A36, 0x1A84, 0x08BE}},
    // 14-18 kW ETVH/ETVX/ETVZ/ETBH/ETBX 16 E/EJ and ETSH/ETSX 16 series (Altherma 3 H HT): from the software, the
    // leaving water target confirmed on an ETBH16EF9W9 (#648). identify() only accepts it when the modes and limits
    // read back make sense.
    {"20017705",
     {0x37A8, 0x37E6, 366, 367, 0x5409, 0x540E, 278, 0x01, 0x3166, 0x34C2},
     {0x37AA, 0x37E8, 373, 372, 0x5418, 0x5413, 374, 0x0C, 0x31BA, 0},
     {0x5299, 0x529A, 0x37AE, 0x5279, 0x45E0, 0x45E4},
     0x0946,
     {0x39D6, 0x39BA, 0x3980, 0x39B6, 0x3A6A, 0x39E6, 0x3994, 0x39CA, 0x0942}},
    // The profiles below come from the board's software too (same memory layout at every byte the control
    // uses, same 15 cross-checks as 20017705), none confirmed on a unit yet. Their power limitation words come
    // from the same code shape as the reference's (the kW path, the A path, the chooser and the converter all
    // found); the softwares from 20002203 on keep a second active float for the A kind.
    // 4-8 kW EHVH/EHVX/EHVZ/EHBH/EHBX DA and DJ series (Altherma 3 R). The leaving water's mode is taken where its
    // earlier software 17014004 (below) was seen to keep it, bits 3-4 of memory byte 278: this software copies the
    // interface's setpoint mode there in the same way.
    {"17014006",
     {0x1766, 0x17A4, 366, 367, 0x2EB5, 0x2EBA, 278, 0x01, 0x11F2, 0x143E},
     {0x1768, 0x17A6, 373, 372, 0x2EC4, 0x2EBF, 278, 0x18, 0x1256, 0},
     {0x2DE4, 0x2DE5, 0x176C, 0x2DC4, 0x18E0, 0},
     0x08A6,
     {0x197C, 0x1960, 0x190E, 0x195C, 0x1A30, 0x198C, 0x1922, 0x1970, 0x08A2}},
    // The same 4-8 kW boards on their earlier software: no image of it, the addresses come from a memory dump of an
    // EHVX08S23D9W and what its interface showed then (misko903, #725), matched against 17014006's layout: the
    // converted settings, the targets, the meter and the counters all sit 6 lower (the curve 27 at 10 °C and 35 at
    // -13 °C, the hot water curve 55/60, the four 20.0 kW limits, the 31.7 °C leaving water target, the tank's 48
    // and its reheat setpoint 38 as the effective target), the range records 0x28 lower (35..60 and 45..60 for the
    // tank, twice 25..45 for the leaving water). The meter (24863 kWh) equals the sum of the heat of the three
    // modes, each read on the interface a few days later: 12484, 8710 and 3743 kWh for 12422, 8699 and 3743. The
    // six setting bytes of the memory image read as the interface's values at the usual indexes.
    // The setpoint mode of the main zone is NOT where the other softwares keep it: switching it on the interface
    // between weather dependent (in heating, fixed in cooling) and fixed moved bits 3-4 of memory byte 278 only
    // (0x0A, 0x02), the byte of the others read the same in both. Bit 0 of that byte is the tank's mode, as
    // everywhere. The power limitation is not mapped: the unit's two settings read back in its memory, where its
    // four current limits sit in the RAM is not sure. Nothing written on a unit yet; the hours and the starts
    // (3666, 1179 and 1255 h, 28420 starts in the dump) are not on that unit's interface to compare.
    {"17014004",
     {0x1760, 0x179E, 366, 367, 0x2E8D, 0x2E92, 278, 0x01, 0x11EC, 0x1438},
     {0x1762, 0x17A0, 373, 372, 0x2E9C, 0x2E97, 278, 0x18, 0x1250, 0},
     {},
     0x08A0,
     {0x1976, 0x195A, 0x1908, 0x1956, 0x1A2A, 0x1986, 0x191C, 0x196A, 0x089C}},
    // The same 4-8 kW boards on a still earlier software: no image of it, the addresses come from two memory dumps of
    // an EHBH08DA9W and what its interface showed then, matched against 17014006's layout: the converted settings,
    // the targets and the counters sit 0x0E lower, the meter 0x0C lower, the range records 0x41 lower, the limitation
    // bytes 0x38 lower. The curves, their ranges, both effective targets and the meter read as the interface showed
    // them, and followed it: [1-03], [0-0B] / [0-0C] (memory bytes 373, 366 / 367), [4-08] and [5-09]. The setpoint
    // modes are where 17014004 keeps them (byte 278: 0x0A, the main zone fixed 0x02, the tank weather dependent 0x0B).
    // Written on that unit in the working memory only: the leaving water target, the power limit and the hot water
    // target, which goes down to 25 °C there. With the tank on reheat only ([6-0D] = 0) the unit aims for the curve at
    // all times (38, 30 and 25 as written); on reheat + scheduled only during a scheduled comfort run, otherwise for
    // its reheat setpoint [6-0C]. The hours and the starts are not on that unit's interface to compare.
    {"17014002",
     {0x1758, 0x1796, 366, 367, 0x2E74, 0x2E79, 278, 0x01, 0x11E4, 0x1430, 25},
     {0x175A, 0x1798, 373, 372, 0x2E83, 0x2E7E, 278, 0x18, 0x1248, 0},
     {0x2DAC, 0x2DAD, 0x175E, 0x2D8C, 0x18D2, 0},
     0x089A,
     {0x196E, 0x1952, 0x1900, 0x194E, 0x1A22, 0x197E, 0x1914, 0x1962, 0x0896}},
    // 3 kW EHFH/EHFZ DJ series on ERLA03: no image of it, the addresses come from two memory dumps of an EHFH03S18DJ3V
    // (baguim, #759), matched against 17014006's layout: the converted settings, the targets and the counters sit 2
    // higher, the meter at the same place, the range records 0x16 higher (35..60 and 45..60 for the tank, twice 25..42
    // for the leaving water), the limitation bytes 0x15 higher (none, kW, the four 50 A limits; the four 20.0 kW ones
    // with the settings). The unit showed a leaving water setpoint of 34.8 to 35.1 and a tank setpoint of 48: 35.19
    // and 48 there, the effective hot water target 38 being the reheat setpoint. The memory's copy at 0x251C gives
    // the curves of the RAM (55/60 and 28/38). The meter (7711 kWh) equals its float and the heat of the modes
    // (4834 + 2877 + 0), the starts (7055) the sum of the per-mode counts (6189 + 866). The main zone's mode is taken
    // where 17014004 was seen to keep it. The active limit is not placed. Nothing written on a unit yet, and nothing
    // compared with that unit's interface beyond the two setpoints.
    {"1900C604",
     {0x1768, 0x17A6, 366, 367, 0x2ECB, 0x2ED0, 278, 0x01, 0x11F4, 0x1440},
     {0x176A, 0x17A8, 373, 372, 0x2EDA, 0x2ED5, 278, 0x18, 0x1258, 0},
     {0x2DF9, 0x2DFA, 0x176E, 0x2DD9, 0, 0},
     0x08A6,
     {0x197E, 0x1962, 0x1910, 0x195E, 0x1A32, 0x198E, 0x1924, 0x1972, 0x08A2}},
    // 4-8 kW EHSH/EHSX P30/P50 D series (Altherma 3 R ECH2O)
    {"17019A04",
     {0x162A, 0x1668, 366, 367, 0x2EBE, 0x2EC3, 278, 0x01, 0x10B6, 0x1302},
     {0x162C, 0x166A, 373, 372, 0x2ECD, 0x2EC8, 374, 0x0C, 0x111A, 0},
     {0x2DF2, 0x2DF3, 0x1630, 0x2DD2, 0x17A4, 0},
     0x08A4,
     {0x1840, 0x1824, 0x17D2, 0x1820, 0x18F4, 0x1850, 0x17E6, 0x1834, 0x08A0}},
    // 9-16 kW EBLA/EDLA D monoblocs (and the 4-8 kW EHVH/EHVX/EHVZ/EHBH/EHBX E series) on the software before
    // 20002203: no image of it, the addresses come from a memory dump of an EDLA14DAW1 (Senaxx, #599) matched
    // against 20002203's layout: the converted settings and the targets sit 0x0E lower, the limit records
    // 0x65 lower, and every value read back as expected (curve 55/55 and 40/30, effective = min(ceiling, reheat),
    // reported targets equal to the registers). Not yet written to on a unit. The counters sit 6 lower than
    // 20002203's and the meter 0x0C lower: the dump holds the meter as a float (42812.0) and the same count at
    // 0x08DA, the starts (3852) as the sum of the heating and hot water starts. The limitation words 0x5B lower
    // (the kW floats 0x0E lower, with the converted settings), read by Senaxx while changing the installer
    // settings: [4-08] 0/1/2 at 0x4E15, [4-09] 0 A / 1 kW at 0x4E16, [5-05] 10 -> 2 A at 0x4DF5, [5-09] 20 -> 15 kW at
    // 0x3468. Where this software keeps the active limit is not known (nothing in 0x4180-0x41BF): not shown.
    {"20002202",
     {0x3462, 0x34A0, 366, 367, 0x4F46, 0x4F4B, 278, 0x01, 0x2EDA, 0x3152},
     {0x3464, 0x34A2, 373, 372, 0x4F55, 0x4F50, 374, 0x0C, 0x2F2E, 0},
     {0x4E15, 0x4E16, 0x3468, 0x4DF5, 0, 0},
     0x08DA,
     {0x36AC, 0x3690, 0x364A, 0x368C, 0x374C, 0x36BC, 0x365E, 0x36A0, 0x08D6}},
    // 4-8 kW EHVH/EHVX/EHVZ/EHBH/EHBX E, EA and EJ series, 9-16 kW EBLA/EDLA monoblocs and EWAA/EWYA chillers.
    // The leaving water target confirmed on two units; the meter and the counters read on an EHBX08EF6V against
    // its interface (ppuetsch, #647): the meter rises with the heat delivered, the same count again as a float at
    // 0x3756, the hours equal to the interface's.
    {"20002203",
     {0x3470, 0x34AE, 366, 367, 0x4FAB, 0x4FB0, 278, 0x01, 0x2EE8, 0x3160, 25},
     {0x3472, 0x34B0, 373, 372, 0x4FBA, 0x4FB5, 374, 0x0C, 0x2F3C, 0},
     {0x4E70, 0x4E71, 0x3476, 0x4E50, 0x41A8, 0x41AC},
     0x08E6,
     {0x36B2, 0x3696, 0x3650, 0x3692, 0x3752, 0x36C2, 0x3664, 0x36A6, 0x08E2, 0x3722, 0x3702, 0x36FA, 0x371A},
     // Cooling and the additional zone, read on the same EHBX08EF6V while changing the settings on its interface
     // and written in RAM (doc/memory-20002203.md): the cooling curve [1-09] / [1-08] (memory 378 / 377, both
     // ranges [9-03]..[9-02]), its target in the same word as the heating one; the additional zone's heating curve
     // [0-00] / [0-01] (memory 358 / 359, ranges 20..45 and 20..55), its target what the board aims for there.
     // The cooling target follows the curve with the main zone weather dependent (the same mode byte); where the
     // additional zone's setpoint mode is kept is not known: not checked. Neither a cooling run nor two zones with
     // real valves were seen yet.
     {0x3466, 0x34A4, 378, 377, 0x4FC9, 0x4FC4, 374, 0x0C, 0x2F3C, 0},
     {0x3474, 0x34B2, 358, 359, 0x4F92, 0x4F97, 0, 0, 0x2F44, 0},
     0,
     // The disinfection: running bit 3 of 0x2DF8, not completed bit 4 of 0x2E06, from the board's software
     {0x2DF8, 0x08, 0x2E06, 0x10}},
    // 11-16 kW EBBH/EBBX DF, EBVH/EBVX/EBVZ S18/S23 DJ and EBSH/EBSX(B) P30/P50 DF and DG series (Altherma 3 H F
    // and its ECH2O, on ERLA outdoor units)
    {"20007903",
     {0x378C, 0x37CA, 366, 367, 0x5372, 0x5377, 278, 0x01, 0x314A, 0x34A6},
     {0x378E, 0x37CC, 373, 372, 0x5381, 0x537C, 374, 0x0C, 0x319E, 0},
     {0x5207, 0x5208, 0x3792, 0x51E7, 0x4578, 0x457C},
     0x093A,
     {0x39BA, 0x399E, 0x3964, 0x399A, 0x3A4E, 0x39CA, 0x3978, 0x39AE, 0x0936}},
    // The same 11-16 kW boards on their earlier software: no image of it, the addresses come from a memory dump of an
    // EBVH16S23DJ9W (griezla, #658) matched against 20007903's layout: the converted settings and the targets sit
    // 0x12 lower (the curve 28 at 15 °C and 42 at -20 °C, the four 20.0 kW limits and the 33.08 °C leaving water
    // target all read as the unit showed them), the limit records 0x62 lower (18..50 and 18..45 for the leaving
    // water), the limitation bytes 0x56 lower, the counters 0x0A lower and the meter 0x10 lower: the meter (115715)
    // equals the sum of the mode floats, the starts (36449) the sum of the per-mode counts. Where this software
    // keeps the active limit is not known. On that unit the hours, the energy and the meter equal the interface's,
    // and the leaving water target was written both ways (held in the working memory, saved in the settings),
    // then the curve restored: 42 at -20 °C and 28 at 15 °C on the interface again.
    {"20007902",
     {0x377A, 0x37B8, 366, 367, 0x5310, 0x5315, 278, 0x01, 0x3138, 0x3494},
     {0x377C, 0x37BA, 373, 372, 0x531F, 0x531A, 374, 0x0C, 0x318C, 0},
     {0x51B1, 0x51B2, 0x3780, 0x5191, 0, 0},
     0x092A,
     {0x39B0, 0x3994, 0x395A, 0x3990, 0x3A44, 0x39C0, 0x396E, 0x39A4, 0x0926}},
    // 12 kW ETVH/ETVX/ETVZ/ETBH/ETBX EA, EJ and EF series and ETSH/ETSX 12 P30/P50 (Altherma 3 H HT 8-12 kW)
    {"20007904",
     {0x3794, 0x37D2, 366, 367, 0x53C2, 0x53C7, 278, 0x01, 0x3152, 0x34AE},
     {0x3796, 0x37D4, 373, 372, 0x53D1, 0x53CC, 374, 0x0C, 0x31A6, 0},
     {0x5253, 0x5254, 0x379A, 0x5233, 0x4580, 0x4584},
     0x0942,
     {0x39C2, 0x39A6, 0x396C, 0x39A2, 0x3A56, 0x39D2, 0x3980, 0x39B6, 0x093E}},
    // 4-8 kW EHSH/EHSX P30/P50 EF and EG series (Altherma 3 R ECH2O), 4-8 kW EBLA/EDLA E monoblocs and EWAA/EWYA
    {"20017704",
     {0x37A0, 0x37DE, 366, 367, 0x53E3, 0x53E8, 278, 0x01, 0x315E, 0x34BA, 25}, // 25: low DHW target in RAM, verified on an EBLA08E23V3
     {0x37A2, 0x37E0, 373, 372, 0x53F2, 0x53ED, 374, 0x0C, 0x31B2, 0},
     {0x5273, 0x5274, 0x37A6, 0x5253, 0x45D8, 0x45DC},
     0x093E,
     {0x39CE, 0x39B2, 0x3978, 0x39AE, 0x3A62, 0x39DE, 0x398C, 0x39C2, 0x093A},
    // Cooling curve: the RAM words (0x3796/0x37D4) and their range records (0x5401/0x53FC) were read
    // on an EBLA08E23V3 (20017704) after changing [1-09]/[1-08] and restarting the heat pump; the field-setting
    // indices 378/377, the mode byte 374 (mask 0x0C) and the shared leaving-water target word 0x31B2 follow the
    // LWT entry and the 20002203 cooling mapping
    {0x3796, 0x37D4, 378, 377, 0x5401, 0x53FC, 374, 0x0C, 0x31B2, 0}},
    // The same ECH2O boards on their earlier software: no image of it, the addresses come from a memory dump of an
    // EHSXB08P50EF (forTT78, #642) matched against 20017704's layout: the converted settings and the targets sit
    // 0x18 lower (the curve, the limits at 20.0 kW, the reported targets and the ceiling all read as the unit
    // showed them), the limit records 0xC5 lower, the limitation bytes 0xB4 lower ([4-08] 0 and [4-09] 1 as set,
    // the four 50 A limits), the active limits at 0x3A42/0x3A46 (the board's 20.0 kW / 50.0 A defaults while no
    // limit applies). The leaving water target written on that unit in RAM-only mode (the curve at 30/30, the
    // unit's target following within 30 s, the curve restored); no meter or counters found in the dump.
    {"20017701",
     {0x3788, 0x37C6, 366, 367, 0x531E, 0x5323, 278, 0x01, 0x3146, 0x34A2},
     {0x378A, 0x37C8, 373, 372, 0x532D, 0x5328, 374, 0x0C, 0x319A, 0},
     {0x51BF, 0x51C0, 0x378E, 0x519F, 0x3A42, 0x3A46}},
    // The 4-8 kW EBLA/EDLA E monoblocs on a software between the two: no image of it either, the addresses come
    // from two memory dumps of an EDLA08E23V3 and what its interface showed then (sildehoop, #712). The converted
    // settings and the targets sit two bytes above 20017701's: the hot water curve 55/60, the leaving water curve
    // 27/34, the targets 45 and 25, the four 20.0 kW limits. The range records are in the same order as on
    // 20002203 (35..75 and 45..75 for the tank, twice [9-01]..[9-00] = 25..40 for the leaving water), the
    // limitation bytes read [4-08] 0 and [4-09] 1 as set with the four 50 A limits 0x20 below, and the active
    // limits are the 20.0 kW / 50.0 A pair of the board's defaults. The four setting bytes of the memory image
    // read as the interface's values, at the same indexes. Confirmed on that unit (25 November 2026): with
    // [1-03], [1-02] and [9-01] changed since the dumps, the curve read 21/31 and the range 20..40 as set; a
    // leaving water target of 28 held in the RAM moved the unit's setpoint from 28 to 29 (its +1 shift) within
    // 15 s, and the restore brought 21/31 back. The meter and the counters are not placed. The hot water target
    // (28 November 2026, the tank on weather dependent): the curve went to 53 and `DHW setpoint` followed, but the
    // effective target stayed 45 and no reheat run started, also with [6-08] = 5 and [8-02] = 0. A dump taken with
    // 53 held showed the reheat setpoint [6-0C] at 0x37F2, right after [6-08] at 0x37F0, still at 45: a reheat run
    // aims for [6-0C], capped by the ceiling, and the curve only replaces the comfort setpoint of the schedule.
    // With 53 written to 0x37F2 as well the effective target went to 53 within 20 s, a run started, and the unit
    // stopped it at 53.0 °C after 33 min; the restore brought 45 back in both.
    {"20017702",
     {0x378A, 0x37C8, 366, 367, 0x533B, 0x5340, 278, 0x01, 0x3148, 0x34A4, 0, 0x37F2},
     {0x378C, 0x37CA, 373, 372, 0x534A, 0x5345, 374, 0x0C, 0x319C, 0},
     {0x51D9, 0x51DA, 0x3790, 0x51B9, 0x456E, 0x4572}},
    // 12 kW ELVH/ELVX/ELVZ/ELBH/ELBX EJ/EF and ELSH/ELSX 12 P30/P50 (the 2026 series). One of the three memory-read
    // handler candidates of this software could not be resolved; the two others and the converter agree on the
    // same layout as every other board, and identify() reads everything back before a write.
    {"22009C02",
     {0x37B0, 0x37EE, 366, 367, 0x5428, 0x542D, 278, 0x01, 0x316E, 0x34CA},
     {0x37B2, 0x37F0, 373, 372, 0x5437, 0x5432, 374, 0x0C, 0x31C2, 0},
     {0x52B5, 0x52B6, 0x37B6, 0x5295, 0x45E2, 0x45E6},
     0x094A,
     {0x39DE, 0x39C2, 0x3988, 0x39BE, 0x3A72, 0x39EE, 0x399C, 0x39D2, 0x0946}},
    // 4-16 kW EHVH/EHVX/EHBH/EHBX CB series (Altherma LT of 2014-2017, AS1706432 boards). These boards have no 'L'
    // command: the software is the word of registry 0x60. Same memory bytes and mode bits as the others, the
    // four limitation converters found, a single active limit for both kinds. Read on an EHVX11S26CB9 (MvdB1982,
    // #599): the limits, both curves and the live leaving water target sit where mapped, the four kW limits at
    // 20.0. Its energy meter (the user interface's menu 6.2, heat produced) is a 32-bit count at 0x084E, the
    // same number again as a float at 0x185A.
    {"76F2",
     {0x15A4, 0x15E2, 366, 367, 0x2BF1, 0x2BF6, 278, 0x01, 0x103C, 0x1278},
     {0x15A6, 0x15E4, 373, 372, 0x2C00, 0x2BFB, 374, 0x0C, 0x10A0, 0},
     {0x2B61, 0x2B62, 0x15AA, 0x2B41, 0x1706, 0},
     0x084E,
     {0x17A2, 0x1786, 0x1734, 0x1782, 0x1856, 0x17B2, 0x1748, 0x1796, 0x084A}},
    // The ground-source boards of the same years (Altherma GEO2 EGSQH-A, AS1706434 boards) on the sibling software:
    // no image of it, the addresses come from six memory dumps of an EGSQH10S18AA9W and what its interface showed
    // then (viljar33-code, #742). The converted settings, the targets, the meter and the counters are where 76F2
    // keeps them: the hot water curve 45/60, the leaving water curve 30 at 15 °C and 35 at -20 °C, the tank's 48,
    // the leaving water's 33.85 and the four 20.0 kW limits. The range records sit 7 lower: 35..60 and 45..60 for
    // the tank, [9-01]..[9-00] = 24..65 and 24..45 for the leaving water. The memory image is in the RAM at 0x30BB,
    // where it starts with the unit's name: the two curves read at the usual indexes (45/60 and 35/30), the tank's
    // mode bit is clear (that tank is on a fixed setpoint) and the main zone's bits read as on the other softwares
    // with a weather-dependent zone. The meter (99120 kWh) equals its float and the heat of the three modes
    // (81476 + 17644 + 0); the hours and the starts read 13773, 2520 and 17450 h, 10221 starts. The word of the
    // electricity reads 0 there: not mapped. Where this software keeps the limitation bytes is not known.
    // Nothing written on a unit yet, and nothing compared with that unit's interface beyond the settings.
    {"66F2",
     {0x15A4, 0x15E2, 366, 367, 0x2BEA, 0x2BEF, 278, 0x01, 0x103C, 0x1278},
     {0x15A6, 0x15E4, 373, 372, 0x2BF9, 0x2BF4, 374, 0x0C, 0x10A0, 0},
     {},
     0x084E,
     {0x17A2, 0x1786, 0x1734, 0x1782, 0x1856, 0x17B2, 0x1748, 0x1796, 0}},
    // The first software of the 4-8 kW EHVH/EHVX/EHVZ/EHBH/EHBX D boards that 19016505 updates (AS1708687): no 'L'
    // command, its id comes from registry 0x60 like 76F2's. No image of it: the addresses are 19016505's 0x0A lower,
    // checked in two memory dumps of an EHVZ08S18DA9W7 read through its bi-zone module (robertbialy, #604) and what
    // its interface showed then: the main zone's curve 26 / 35, the additional zone's 30 / 44 next to it, the tank's
    // 48, the leaving water's 29.1 the unit reported the same day. The memory image is in the RAM at 0x0AA6, 0x0A
    // below 19016505's too, and holds the same curves at the usual indexes: hence a minimum of 25 for both points of
    // the leaving water. The range records sit 0x41 lower: 35..60 and 45..60 for the tank; the 16 bytes that hold the
    // two of the leaving water are missing in the dump, their place is 19016505's order (tank A, tank B, leaving
    // water B, leaving water A, one more, the two of the cooling), which the records around them follow. The board
    // reads them before any write and offers no target when they make no sense. The meter (98383 kWh), the electricity
    // (25227 kWh), the hours (25852, 1300 and 29861 h) and the starts (39911 = 38524 + 0 + 1387) at 0x0A lower as
    // well. The limitation bytes are not placed, as on 19016505. Nothing written on a unit yet.
    {"9652",
     {0x358A, 0x35C8, 366, 367, 0x4E04, 0x4E09, 278, 0x01, 0x3022, 0x327A},
     {0x358C, 0x35CA, 373, 372, 0x4E13, 0x4E0E, 374, 0x0C, 0x3076, 0},
     {},
     0x08D8,
     {0x37B4, 0x3798, 0x3752, 0x3794, 0x3854, 0x37C4, 0x3766, 0x37A8, 0x08D4}},
    // Two softwares mapped for the meter and the counters only (no targets yet): the 4-8 kW EHVH/EHVX/EHVZ/EHBH/EHBX
    // E series on their 2019 software, and the 2026 ground-source EGSAH/EGSAX boards.
    {"19016505", {}, {}, {}, 0x08E2, {0x37BE, 0x37A2, 0x375C, 0x379E, 0x385E, 0x37CE, 0x3770, 0x37B2, 0x08DE}},
    {"23015103", {}, {}, {}, 0x0986, {0x4070, 0x4054, 0x401A, 0x4050, 0x4104, 0x4080, 0x402E, 0x4064, 0x0982}},
    // The ground-source EGSAH/EGSAX D series (Altherma 3 GEO) before that one: no image of it, the addresses come from
    // two memory dumps of an EGSAH06DA9W2 (toltedi, #756). The settings block has the same inner layout as every
    // software: the hot water curve 55/60, the leaving water curve 25/38, the additional zone's 25/65 next to it, the
    // reheat setpoint 48 at +0x68; the memory's copy at 0x0962 gives the same curves. The range records are in the
    // usual order (35..60 and 45..60 for the tank, twice 25..45 for the leaving water). The effective hot water target
    // (48, the reheat setpoint), the ceiling (53) and the leaving water target (30.5, for a curve at 29.5) were found
    // by what surrounds them, 0x54 between the first and the last as on 23015103. The limitation: none, kW, with that
    // unit's own limits, 5.0 kW and 16 A, which are the ones its memory holds. The meter (57084 kWh) equals its float
    // and the heat of the modes (47326.4 + 9758.2 + 0), the starts (4842) the per-mode counts (4010 + 832); 17190 and
    // 1367 h, 19868 h of the pump. The active limit is not placed. Nothing written on a unit yet, and nothing compared
    // with that unit's interface.
    {"23001602",
     {0x2C7E, 0x2CBC, 366, 367, 0x42DA, 0x42DF, 278, 0x01, 0x2722, 0x295A},
     {0x2C80, 0x2CBE, 373, 372, 0x42E9, 0x42E4, 374, 0x0C, 0x2776, 0},
     {0x41D9, 0x41DA, 0x2C84, 0x41B9, 0, 0},
     0x08E0,
     {0x2E94, 0x2E78, 0x2E26, 0x2E74, 0x2F48, 0x2EA4, 0x2E3A, 0x2E88, 0x08DC}},
    // Altherma Hybrid (AS1706433 boards, no 'L' command like the CB boards). Registry 0x60 has its software word as
    // the bytes 51 90: the unit's report shows them in that order ("iu_sw": "5190"), the id here takes the second
    // byte first, as for 76F2. One software, which an entry "5190" next to this one took for two until beta.35: it
    // never matched a unit.
    // The meter and the counters were read on an owner's unit against its interface (marcoatwork80, #647): 32520 kWh,
    // 8164 h heating, 0 cooling (no hot water by the compressor: the boiler makes it), 8713 h pump, 7899 starts
    // (= 7896 + 3 of the two per-mode counts). The hours sit 0x54 above the 76F2 profile's, the meter 0x10 above.
    // No image of this software: the other addresses come from two memory dumps of an EHYHBH05AAV3 and what its
    // interface showed then (bunni1310, #716). The converted
    // settings sit 0x3C above 76F2's: the hot water curve 52/52, the leaving water curve 35/50, the additional
    // zone's 35/60 after it, the four 20.0 kW limits six bytes after the hot water word. The range records are in
    // 76F2's order (35..60 and 45..60 for the tank, 35..50 and 35..45 for the leaving water); the limitation bytes
    // read as the unit's memory has them ([4-08] none, kW), the four 50 A limits 0x20 below. The targets sit 0x24
    // above 76F2's: the leaving water's read 40.25 with 40.2 on the interface, the hot water's 45 (its reheat
    // setpoint) with the 52 it reports 0x3A after it, as on 18002904. The four setting bytes of the memory read as
    // the interface's values at the same indexes, and the memory starts with the unit's name. On those dumps the
    // meter (10121 kWh) equals its float, and the heat of the three modes, 0x54 above 76F2's, adds up to it
    // (9591.8 + 530.0 + 0). Where this software keeps the active limit and the tank's ceiling is not known.
    // Confirmed on that unit with the first build that wrote to it (bunni1310, #718, 25 November 2026): a leaving
    // water target of 36 saved in the memory gave 41 on the interface with its +5 shift, and the restore brought
    // 35/50 back; with the memory left alone a held 41 stayed (46 on the interface ten minutes later, the range
    // 35..50) and a hot water target of 50 moved the tank's setpoint from 52 within 10 s. The hot water's
    // effective target is the reheat setpoint there ([6-0C], moved from 45 to 50 between the dumps and the test).
    // The hours, the starts, the heat and the electricity equal the interface's: 4625 and 107 h, 9246 h pump,
    // 24683 starts, 10137 and 4119 kWh.
    // The water pressure is the gas boiler's (its sensor, its display; the registries' own reads 0 on the Hybrid):
    // one float follows the display in three dumps of two units (#718), 1.45 then 2.02 on an EHYHBX08AAV3 whose
    // display showed 1.5 then 2.0 after a refill, 1.80 on the EHYHBH05AAV3 at 1.7; then read by the firmware, 1.87
    // for 1.9 on the latter and 2.53 for 2.5 on the former, which reads about 0.5 bar more while it heats than at
    // rest (2.5 and 2.0). Found by its value, no code read.
    // The gas boiler's hours (the interface's operating hours of the boiler, at installer level) are 32-bit counts
    // in the block of the compressor's: space heating right after the heat float of that mode, hot water 0x10
    // under the compressor's. 1544 and 234 in the EHYHBH05AAV3 dump with 1552 and 234 on its interface a day later;
    // 1591 and 147 in the EHYHBX08AAV3's with 1592 and 147 on its interface two hours later. Found by their values.
    {"9051",
     {0x15E0, 0x161E, 366, 367, 0x2C79, 0x2C7E, 278, 0x01, 0x1060, 0},
     {0x15E2, 0x1620, 373, 372, 0x2C88, 0x2C83, 374, 0x0C, 0x10C4, 0},
     {0x2BDE, 0x2BDF, 0x15E6, 0x2BBE, 0, 0},
     0x085E,
     {0x17F6, 0x17DA, 0x1788, 0x17D6, 0x18AA, 0x1806, 0x179C, 0x17EA, 0x085A, 0, 0, 0, 0, 0x180A, 0x1778},
     {},
     {},
     0x1E5C},
};
#define CONTROL_PROFILE_COUNT (sizeof(CONTROL_PROFILES) / sizeof(CONTROL_PROFILES[0]))

// Where each software keeps the working copy of its memory in the RAM: byte n of the memory is at this address + n.
// The memory is normally read with its own command (0x49). Behind the bi-zone module's X12A port that command gets no
// answer while the RAM reads do (#604: the mode byte could not be read on a 9652, so no target was offered; a 4583
// read the same way did not give its model name either): the byte is then taken from this copy. The addresses come
// from the boards' software, and from their owners' dumps for 9652, 4583, 1900C604 and 23001602, where the copy
// starts with the unit's name. That name is checked on the unit before a byte is taken from there.
struct MemoryImage
{
  const char *softwareId;
  uint16_t ram;
};
static const MemoryImage MEMORY_IMAGES[] = {
    {"9652", 0x0AA6}, {"4583", 0x216F}, {"1900C604", 0x251C}, {"23001602", 0x0962}, {"18002904", 0x2705},
    {"17014006", 0x250B}, {"17019A04", 0x250F}, {"20002203", 0x0968}, {"20007903", 0x0B22}, {"20007904", 0x0B2A},
    {"20017704", 0x0B2C}, {"20017705", 0x0B32}, {"23015103", 0x0B74}, {"76F2", 0x2292},
};

enum ControlKind
{
  CONTROL_DHW,
  CONTROL_LWT,
  CONTROL_COOL, // cooling leaving water target of the main zone
  CONTROL_ADD   // heating leaving water target of the additional zone
};
#define CONTROL_KIND_COUNT 4

inline const CurveSpec *controlSpec(const ControlProfile *p, ControlKind kind)
{
  if (p == nullptr)
    return nullptr;
  switch (kind)
  {
  case CONTROL_LWT:
    return &p->lwt;
  case CONTROL_COOL:
    return &p->cool;
  case CONTROL_ADD:
    return &p->add;
  default:
    return &p->dhw;
  }
}

enum ControlStatus
{
  CONTROL_OFF,            // disabled, or not started yet
  CONTROL_NO_ANSWER,      // the unit did not answer the identification
  CONTROL_UNSUPPORTED,    // software version without a profile for this target
  CONTROL_NOT_CURVE_MODE, // the setpoint mode is not weather dependent
  CONTROL_READY
};

inline const char *controlStatusName(ControlStatus s)
{
  switch (s)
  {
  case CONTROL_NO_ANSWER:
    return "no_answer";
  case CONTROL_UNSUPPORTED:
    return "unsupported";
  case CONTROL_NOT_CURVE_MODE:
    return "not_curve_mode";
  case CONTROL_READY:
    return "ready";
  default:
    return "off";
  }
}

// Builds [len][cmd][data][checksum]; len counts itself, the command and the data. Returns the frame length.
static size_t x10aFrame(uint8_t cmd, const uint8_t *data, size_t n, uint8_t *out)
{
  out[0] = (uint8_t)(2 + n);
  out[1] = cmd;
  memcpy(out + 2, data, n);
  uint8_t sum = 0;
  for (size_t i = 0; i < 2 + n; i++)
    sum += out[i];
  out[2 + n] = (uint8_t)~sum;
  return 3 + n;
}

// A unit's model name as its memory gives it: capitals, digits, '-' and '/'
inline bool unitModelLooksValid(const char *name)
{
  size_t n = strlen(name);
  if (n < 4 || !(name[0] >= 'A' && name[0] <= 'Z'))
    return false;
  for (size_t i = 0; i < n; i++)
  {
    char c = name[i];
    if (!((c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '-' || c == '/'))
      return false;
  }
  return true;
}

// The X10A link shared by the controls: frames, RAM and memory reads and writes
struct X10aClient
{
  X10aExchangeFn exchange = nullptr;
  void (*pause)(unsigned long ms) = nullptr; // waits between two questions of the identification (none: no wait)
  unsigned writes = 0; // frames written to the unit (statistics)
  // What the last identification received, for the event history when it gives nothing: the bytes that answered
  // the software command and registry 0x60 (-1: not asked), and the first four of the latter
  size_t lastReply = 0;
  int idCommandBytes = -1, idRegistryBytes = -1;
  uint8_t idRegistryHead[4] = {0, 0, 0, 0};
  uint16_t ramImage = 0;      // the copy of the memory in the RAM of the software identified (0: not known)
  bool memoryFromRam = false; // the memory's own command got no answer: the copy is read since the last identification

  // --- protocol helpers: each returns false when the unit does not answer as expected
  bool command(uint8_t cmd, const uint8_t *data, size_t n, uint8_t *reply, size_t replyData, unsigned long firstByteMs = 300)
  {
    uint8_t frame[CONTROL_FRAME_MAX], got[CONTROL_FRAME_MAX];
    if (exchange == nullptr || n + 3 > sizeof(frame))
      return false;
    size_t len = x10aFrame(cmd, data, n, frame);
    size_t want = 2 + replyData;
    // Asked a second time when no sound reply came: one lost frame made a control "not ready" for 30 s, and its
    // entities left Home Assistant meanwhile. Every command used here gives the same result when repeated (a read,
    // or a write of the same value at the same place). A unit that refuses (NAK) is not asked again.
    for (int attempt = 0; attempt < 2; attempt++)
    {
      size_t r = exchange(frame, len, got, sizeof(got), firstByteMs);
      lastReply = r;
      if (r >= 1 && got[0] == 0x15)
        return false;
      if (r < want || got[0] != cmd)
        continue;
      uint8_t sum = 0;
      for (size_t i = 0; i < want - 1; i++)
        sum += got[i];
      if ((uint8_t)~sum != got[want - 1])
        continue;
      if (reply != nullptr)
        memcpy(reply, got + 1, replyData);
      return true;
    }
    return false;
  }

  bool readRam(uint16_t addr, uint8_t *out16)
  {
    uint8_t a[2] = {(uint8_t)addr, (uint8_t)(addr >> 8)};
    return command(0x52, a, 2, out16, 16);
  }

  // A word (value * 256) of the RAM, as a whole number of degrees; false when the unit does not answer
  bool readWord(uint16_t addr, int &out)
  {
    uint8_t b[16];
    if (!readRam(addr, b))
      return false;
    int w = b[0] | b[1] << 8;
    out = (w >= 0x8000 ? w - 0x10000 : w) / 256;
    return true;
  }

  bool readMemory(uint16_t offset, uint8_t &out)
  {
    uint8_t a[2] = {(uint8_t)offset, (uint8_t)(offset >> 8)};
    if (!memoryFromRam && command(0x49, a, 2, &out, 1))
      return true;
    memoryFromRam = (memoryFromRam || memoryImageInRam()) && readByte((uint16_t)(ramImage + offset), out);
    return memoryFromRam;
  }

  // The copy of the memory is where this software keeps it: it starts with the unit's name
  bool memoryImageInRam()
  {
    uint8_t b[17] = {0};
    return ramImage != 0 && readRam(ramImage, b) && unitModelLooksValid((const char *)b);
  }

  bool writeRamWord(uint16_t addr, uint16_t value)
  {
    uint8_t d[4] = {(uint8_t)addr, (uint8_t)(addr >> 8), (uint8_t)value, (uint8_t)(value >> 8)};
    writes++;
    return command(0x46, d, 4, nullptr, 0);
  }

  bool writeMemory(uint16_t offset, uint8_t value)
  {
    uint8_t d[3] = {(uint8_t)offset, (uint8_t)(offset >> 8), value};
    writes++;
    return command(0x45, d, 3, nullptr, 0, 1500);
  }

  bool writeRamBytes(uint16_t addr, const uint8_t *bytes, size_t n)
  {
    uint8_t d[6] = {(uint8_t)addr, (uint8_t)(addr >> 8)};
    if (n < 1 || n > 4)
      return false;
    memcpy(d + 2, bytes, n);
    writes++;
    return command(0x46, d, 2 + n, nullptr, 0);
  }

  bool readFloat(uint16_t addr, float &out)
  {
    uint8_t b[16];
    if (!readRam(addr, b))
      return false;
    memcpy(&out, b, 4); // little-endian IEEE 754, like the ESP32
    return true;
  }

  bool readByte(uint16_t addr, uint8_t &out)
  {
    uint8_t b[16];
    if (!readRam(addr, b))
      return false;
    out = b[0];
    return true;
  }

  // The software version of the hydro board, 8 hex digits, as the 'L' command reports it
  // The hydro board's software: the 'L' command, 4 bytes, the digits reversed (04 29 00 18 is 18002904). The
  // boards of 2014-2017 (Altherma LT CA and CB) have no 'L' command and give it in registry 0x60 instead, bytes
  // 15 and 14 ("I/U Software ID (xx)" and "(yy)": 76 F2 is 76F2), the one printed by the service tools.
  // out9 holds the id read before ("" when none): a unit that gave 8 digits has the 'L' command, and its registry
  // 0x60 is not read in its place when a reply is lost. The newer units answer that registry too, with other
  // bytes at 15 and 14: the unit then looked like another board, and a held target was dropped for it.
  // A board without the command can stay silent for a moment after it: one read through a bi-zone module answered
  // neither the command nor the registry asked right behind it, while it answers that registry at every poll
  // (#604). So the registry is asked after a pause, and once more after a longer one when nothing at all came
  // back. A board whose word was read that way before, and is one of the softwares known here, is asked the
  // registry first and never the command again: only a known one, since a newer unit that lost its first replies
  // gives a word there too, and must be asked the command again.
  bool readSoftwareId(char *out9)
  {
    bool ok = askSoftwareId(out9);
    memoryFromRam = false; // the memory's own command is tried again
    ramImage = 0;
    for (size_t i = 0; ok && i < sizeof(MEMORY_IMAGES) / sizeof(MEMORY_IMAGES[0]); i++)
      if (strcmp(MEMORY_IMAGES[i].softwareId, out9) == 0)
        ramImage = MEMORY_IMAGES[i].ram;
    return ok;
  }

  bool askSoftwareId(char *out9)
  {
    bool hasL = strlen(out9) == 8;
    bool registryFirst = strlen(out9) == 4 && softwareKnown(out9);
    idCommandBytes = idRegistryBytes = -1;
    lastReply = 0;
    if (!registryFirst)
    {
      uint8_t id[4];
      bool answered = command(0x4C, nullptr, 0, id, 4);
      idCommandBytes = (int)lastReply;
      if (answered)
      {
        snprintf(out9, 9, "%02X%02X%02X%02X", id[3], id[2], id[1], id[0]);
        return true;
      }
      if (hasL)
        return false;
      if (idCommandBytes == 0) // silence, not a refusal: the board may need a moment
        wait(CONTROL_ID_PAUSE_MS);
    }
    if (readSoftwareRegistry(out9))
      return true;
    if (idRegistryBytes != 0)
      return false; // an answer that is not the registry: asking again would not change it
    wait(CONTROL_ID_RETRY_PAUSE_MS);
    return readSoftwareRegistry(out9);
  }

  void wait(unsigned long ms)
  {
    if (pause != nullptr)
      pause(ms);
  }

  static bool softwareKnown(const char *id)
  {
    for (size_t i = 0; i < CONTROL_PROFILE_COUNT; i++)
      if (strcmp(CONTROL_PROFILES[i].softwareId, id) == 0)
        return true;
    return false;
  }

  // The software word of the boards without the 'L' command, from registry 0x60. false: no sound reply.
  bool readSoftwareRegistry(char *out9)
  {
    // 03 40 60 crc -> 40 60 L payload[L-2] crc
    uint8_t reg = 0x60, frame[CONTROL_FRAME_MAX], got[CONTROL_FRAME_MAX];
    if (exchange == nullptr)
      return false;
    size_t len = x10aFrame(0x40, &reg, 1, frame);
    size_t r = exchange(frame, len, got, sizeof(got), 300);
    idRegistryBytes = (int)r;
    for (size_t i = 0; i < sizeof(idRegistryHead); i++)
      idRegistryHead[i] = i < r ? got[i] : 0;
    if (r < 4 || got[0] != 0x40 || got[1] != reg || got[2] < 18 || r < (size_t)got[2] + 2)
      return false; // no answer, or a payload too short to hold the two bytes
    uint8_t sum = 0;
    for (size_t i = 0; i < (size_t)got[2] + 1; i++)
      sum += got[i];
    if ((uint8_t)~sum != got[got[2] + 1])
      return false;
    snprintf(out9, 9, "%02X%02X", got[3 + 15], got[3 + 14]);
    return true;
  }
};

struct CurveControl : X10aClient
{
  ControlKind kind = CONTROL_DHW;
  const ControlProfile *profile = nullptr;
  const CurveSpec *spec = nullptr;
  ControlStatus status = CONTROL_OFF;
  char softwareId[9] = "";
  int minTarget = 0, maxTarget = 0; // allowed targets (the unit's own limits)
  int minA = 0, minB = 0;           // minimum of each curve setting, the base of its memory encoding
  int maxA = 0, maxB = 0;           // and its maximum: a curve outside these is not one the unit can hold
  int target = -1;                  // curve setpoint at the high outdoor temperature, as read from the unit (-1: unknown)
  int targetLo = -1;                // curve setpoint at the low outdoor temperature (equal to target once set from here)
  int effective = -1;               // what the thermostat really aims for (-1: unknown)
  int ceiling = -1;                 // the unit's own maximum (-1: none or unknown)
  int reheat = -1;                  // the reheat setpoint [6-0C] in RAM (-1: unknown or not mapped)
  int origReheat = -1;              // the reheat setpoint found before the first write from here (-1: none), restorable;
                                    // kept by the caller across a restart of ESPAltherma, as the curve is
  int saved = -1;                   // value in the unit's memory, when both points of the curve hold the same one
  int savedA = -1, savedB = -1;     // each point as the unit's memory holds it
  int origA = -1, origB = -1;       // the curve found before the first write from here (-1: none), restorable
  bool ramOnly = false;             // never write the unit's memory: the target is held in its RAM (set by the caller)
  int held = -1;                    // the target held in RAM only, written again when the RAM lost it (-1: none)
  bool heldChanged = false;         // held changed: the caller persists it, so an ESP restart keeps the hold
  unsigned long holdTimeoutMs = 0;  // a hold nobody asked for again for this long ends, the unit's curve comes
                                    // back (0: never; the caller's setting)
  unsigned long heldSince = 0;      // the last request, or when a hold kept across a restart was found
  bool holdTimed = false;           // heldSince counts for the current hold
  bool holdExpired = false;         // a hold just ended that way, for the caller's log
  volatile int wanted = -1;         // requested value, -1 when none (set from other tasks)
  volatile bool restoreWanted = false; // restore the original curve (set from other tasks)
  int pendingA = -1, pendingB = -1; // the request being handled (clamped), both points
  bool restoring = false;           // the pending pair is the original curve
  bool origChanged = false;         // origA/origB changed: the caller persists them
  unsigned long wantedAt = 0, savedAt = 0, checkedAt = 0, readAt = 0;
  unsigned long retryAfter = CONTROL_RETRY_FIRST_MS; // until the next identification while not ready
  volatile bool changed = false; // something to publish (state or availability)
  int applied = -1, appliedLo = -1; // last pair applied, for the caller's log (-1 when none since the last read)

  // Allowed range of a curve setting from its limit record: [minimum, minimum + span - 1]
  bool readSlot(uint16_t slot, int &min, int &max)
  {
    uint8_t b[16];
    if (!readRam(slot, b))
      return false;
    min = b[3];
    max = b[3] + b[2] - 1;
    return b[2] >= 1 && b[2] <= 60 && min >= 0 && min <= 90;
  }

  // --- identification
  void reset()
  {
    profile = nullptr;
    spec = nullptr;
    status = CONTROL_OFF;
    softwareId[0] = 0;
    target = targetLo = saved = savedA = savedB = effective = ceiling = reheat = -1;
    wanted = pendingA = pendingB = -1;
    restoring = restoreWanted = false; // origA/origB and the hold stay: they apply again once enabled
    checkedAt = 0; // identified again as soon as enabled
    retryAfter = CONTROL_RETRY_FIRST_MS;
    changed = true;
  }

  // Reads the software version, checks the profile, the setpoint mode and the limits. True when ready.
  bool identify(unsigned long now)
  {
    checkedAt = now;
    ControlStatus before = status;
    int minBefore = minTarget, maxBefore = maxTarget;
    char softwareBefore[9];
    snprintf(softwareBefore, sizeof(softwareBefore), "%s", softwareId);
    if (!readSoftwareId(softwareId))
    {
      status = CONTROL_NO_ANSWER; // what a restart of the heat pump looks like: the hold stays
    }
    else
    {
      // Another hydro board software: the held target belongs to the previous one. Not when one of the two is an
      // id of the older boards and the other is not: that was a first identification gone to registry 0x60.
      if (softwareBefore[0] && strlen(softwareBefore) == strlen(softwareId) && strcmp(softwareBefore, softwareId) != 0)
      {
        setHeld(-1);
        origReheat = -1;
      }
      profile = nullptr;
      for (size_t i = 0; i < CONTROL_PROFILE_COUNT; i++)
      {
        if (strcmp(CONTROL_PROFILES[i].softwareId, softwareId) == 0)
          profile = &CONTROL_PROFILES[i];
      }
      spec = controlSpec(profile, kind);
      uint8_t mode = 0;
      if (spec == nullptr || spec->ramA == 0)
        status = CONTROL_UNSUPPORTED;
      else if (spec->modeMask && !readMemory(spec->modeByte, mode))
        status = CONTROL_NO_ANSWER;
      else if (spec->modeMask && !(mode & spec->modeMask))
        status = CONTROL_NOT_CURVE_MODE;
      else if (!readSlot(spec->slotA, minA, maxA) || !readSlot(spec->slotB, minB, maxB))
        status = CONTROL_UNSUPPORTED; // no answer, or limits that make no sense: not ours to write
      else
      {
        minTarget = minA > minB ? minA : minB;
        maxTarget = maxA < maxB ? maxA : maxB;
        if (ramOnly && (kind == CONTROL_LWT || kind == CONTROL_ADD))
        {
          // The mild point's record stops at 45 by a rule of the interface for that setting (the same literal in
          // every software), while the cold point's is the unit's own range [9-01]..[9-00], and the thermostat
          // follows the curve up to [9-00] (a flat 47 gave a 50 target with a +3 K shift on an 18002904). With the
          // memory never written, the interface never sees a value it would refuse: the cold point's range applies.
          minTarget = minB;
          maxTarget = maxB;
        }
        // The DHW field settings start at 35/45 °C, but a lower flat curve can work in RAM. On 20002203,
        // 20/20 held in RAM while the effective target stayed at 25 °C; 25/25 and 30/30 followed directly.
        // Only profiles verified on a unit opt in. Keep minA/minB for decoding and writing the memory.
        if (ramOnly && kind == CONTROL_DHW && spec->ramMinimum > 0 && spec->ramMinimum < minTarget)
          minTarget = spec->ramMinimum;
        status = minTarget >= 5 && maxTarget <= 90 && minTarget < maxTarget ? CONTROL_READY : CONTROL_UNSUPPORTED;
      }
    }
    if (status == CONTROL_NOT_CURVE_MODE)
      setHeld(-1); // the setpoint left the weather-dependent mode: coming back to it must not bring the old target back
    if (status == CONTROL_READY)
    {
      readTarget(now);
      readSaved();
    }
    else
      target = targetLo = saved = effective = ceiling = reheat = -1;
    if (status != before || minTarget != minBefore || maxTarget != maxBefore)
      changed = true;
    return status == CONTROL_READY;
  }

  // Reads what the unit's memory holds: the value when both points of the curve agree, -1 otherwise.
  void readSaved()
  {
    uint8_t a, b;
    saved = savedA = savedB = -1;
    if (spec == nullptr || !readMemory(spec->memA, a) || !readMemory(spec->memB, b))
      return;
    savedA = (a >> 2) + minA;
    savedB = (b >> 2) + minB;
    if (savedA == savedB)
      saved = savedA;
  }

  // Reads the two curve setpoints, the effective target and the ceiling from the unit.
  bool readTarget(unsigned long now)
  {
    readAt = now;
    int a, b, e = -1, c = -1;
    if (spec == nullptr || !readWord(spec->ramA, a) || !readWord(spec->ramB, b))
      return false;
    if (spec->ramEffective)
      readWord(spec->ramEffective, e);
    if (spec->ramCeiling)
      readWord(spec->ramCeiling, c);
    int r = -1;
    if (spec->ramReheat)
      readWord(spec->ramReheat, r);
    if (a != target || b != targetLo || e != effective || c != ceiling || r != reheat)
      changed = true;
    reheat = r;
    target = a;
    targetLo = b;
    effective = e;
    ceiling = c;
    return true;
  }

  int clamp(int value) const
  {
    return value < minTarget ? minTarget : value > maxTarget ? maxTarget : value;
  }

  // A pair the unit's two curve settings can hold
  bool curveInRange(int a, int b) const
  {
    return a >= minA && a <= maxA && b >= minB && b <= maxB;
  }

  // The unit's own curve, taken before the first write from here (it was taken after it: a write that failed
  // between the two points left a half-written curve to be recorded as the unit's at the next request). The curve
  // the unit's memory holds, which is what it comes back to by itself; its RAM when the memory does not answer.
  // Nothing is recorded when neither gives a curve within the ranges of the two settings (a RAM not loaded yet).
  void rememberOriginal()
  {
    readSaved();
    int a = savedA, b = savedB;
    if (!curveInRange(a, b))
    {
      a = target;
      b = targetLo;
    }
    if (!curveInRange(a, b))
      return;
    origA = a;
    origB = b;
    origChanged = true;
  }

  // The reheat setpoint to write with a curve, -1 to leave it alone. On the softwares that map it, a reheat run aims
  // for [6-0C] and the curve only replaces the comfort setpoint of the schedule, so a held hot water target goes
  // there too. In RAM only: with a target saved in the memory, a restart of the heat pump would reload [6-0C] from
  // the memory and nothing would write it again. A restore puts back what was there before the first write.
  int reheatFor(int a) const
  {
    if (spec == nullptr || !spec->ramReheat)
      return -1;
    if (restoring)
      return origReheat;
    return ramOnly ? a : -1;
  }

  // The reheat setpoint found before the first write goes back (RAM only switched off with a target held)
  void releaseReheat()
  {
    if (spec == nullptr || !spec->ramReheat || origReheat < 0)
      return;
    if (reheat != origReheat && !writeRamWord(spec->ramReheat, (uint16_t)(origReheat << 8)))
      return; // kept: a restore puts it back
    reheat = origReheat;
    origReheat = -1;
    changed = true;
  }

  // Writes the two points of the curve in the RAM of the unit: applied within its next control cycle. With them the
  // reheat setpoint, where it follows the target (reheatFor).
  bool apply(int a, int b, unsigned long now)
  {
    if (spec == nullptr || !writeRamWord(spec->ramA, (uint16_t)(a << 8)) || !writeRamWord(spec->ramB, (uint16_t)(b << 8)))
      return false;
    int r = reheatFor(a);
    if (r >= 0)
    {
      // The unit's own value: the one found before the first write, or one the unit loaded since (a restart of the
      // heat pump reloads it from its memory). A RAM not loaded yet reads 0, which is not recorded.
      bool unitsOwn = held < 0 ? origReheat < 0 : reheat != held;
      if (!restoring && unitsOwn && reheat >= 5 && reheat <= 90)
        origReheat = reheat;
      if (!writeRamWord(spec->ramReheat, (uint16_t)(r << 8)))
        return false;
      reheat = r;
    }
    target = a;
    targetLo = b;
    applied = a;
    appliedLo = b;
    readAt = now + CONTROL_READ_AFTER_WRITE_MS - CONTROL_READ_INTERVAL_MS; // read back once the board recomputed
    changed = true;
    return true;
  }

  // Writes the two points of the curve in the memory of the unit, keeping the flag bits of each setting.
  bool persist(int vA, int vB)
  {
    uint8_t a, b;
    if (spec == nullptr || !readMemory(spec->memA, a) || !readMemory(spec->memB, b))
      return false;
    int rawA = vA - minA, rawB = vB - minB;
    if (rawA < 0 || rawA > 63 || rawB < 0 || rawB > 63)
      return false;
    return writeMemory(spec->memA, (uint8_t)(rawA << 2 | (a & 3))) && writeMemory(spec->memB, (uint8_t)(rawB << 2 | (b & 3)));
  }

  // RAM only on or off (the caller's setting): the range depends on it, so a ready control is identified again
  void setRamOnly(bool on, unsigned long now)
  {
    if (ramOnly == on)
      return;
    ramOnly = on;
    if (status == CONTROL_READY)
      identify(now);
    changed = true;
  }

  void setHeld(int value)
  {
    if (held != value)
    {
      held = value;
      heldChanged = true;
      changed = true; // the published attributes carry it: without this they showed the hold before (#604)
    }
  }

  // Asks for a target. Applied by tick() on the task that owns the X10A link.
  void request(int value)
  {
    wanted = value;
  }

  // Asks for the curve found before the first write to be put back. Nothing happens when none is known.
  void requestRestore()
  {
    restoreWanted = true;
  }

  // The curve known from before the first write, kept by the caller across restarts (-1: none)
  void setOriginal(int a, int b)
  {
    origA = a;
    origB = b;
  }

  // The reheat setpoint known from before the first write, kept by the caller the same way (-1: none). Without it
  // a restore after a restart of ESPAltherma during a hold left the held target in [6-0C] until the heat pump
  // restarted (#728).
  void setOriginalReheat(int r)
  {
    origReheat = r;
  }

  // The option was switched off. True while a curve from here is still in a unit that can take its own back: the
  // caller keeps ticking, and the restore is asked for. (The control just stopped: the flat curve stayed in the
  // unit, in its memory too when saved there, with nothing left on the page to put the unit's own back.)
  bool leaving()
  {
    if (origA < 0 && held < 0)
      return false;
    if (status != CONTROL_READY && status != CONTROL_NO_ANSWER)
      return false;
    if (status == CONTROL_READY && !restoring && !restoreWanted)
      requestRestore();
    return true;
  }

  // The wait before the next try at a unit that is not ready: doubled each time, up to the check interval, so a
  // unit that never gets ready is not asked more often than before
  static unsigned long nextRetry(unsigned long wait)
  {
    return wait * 2 > CONTROL_CHECK_INTERVAL_MS ? CONTROL_CHECK_INTERVAL_MS : wait * 2;
  }

  // Runs the pending work: identification, requests, delayed saves, periodic reads. Owner task only.
  void tick(unsigned long now)
  {
    if (status != CONTROL_READY)
    {
      // A heat pump just powered up (with ESPAltherma, when the X10A port powers it) answers before its RAM holds
      // its limits: tried again after half a minute, then less and less often, not only at the next check
      if (checkedAt == 0 || now - checkedAt >= retryAfter)
      {
        bool retrying = checkedAt != 0;
        identify(now);
        if (status == CONTROL_READY)
          retryAfter = CONTROL_RETRY_FIRST_MS;
        else if (retrying)
          retryAfter = nextRetry(retryAfter);
      }
      return;
    }
    if (!ramOnly && held >= 0)
    {
      // RAM only switched off: the held target is saved in the unit's memory like a fresh request. A hot water
      // target under the memory's minimum, which only the RAM takes, has no value there that anybody chose: the
      // unit's curve comes back as with "Restore the unit's curve", and nothing is saved
      bool memoryCannotHoldIt = held < minTarget;
      if (pendingA < 0 && wanted < 0 && !restoreWanted)
      {
        if (memoryCannotHoldIt)
          restoreWanted = true;
        else
        {
          pendingA = pendingB = clamp(held); // within the range the memory allows (45 for the leaving water)
          restoring = false;
          wantedAt = now;
        }
      }
      setHeld(-1);
      releaseReheat(); // not saved in the memory: the unit's own reheat setpoint comes back
    }
    // A hold nobody refreshes ends: what sent the targets (an automation in Home Assistant) has stopped, and the
    // unit goes back to its own curve rather than keep the last value for as long as that lasts. Any request,
    // the same value too, starts the count again; a hold kept across a restart of ESPAltherma counts from then.
    if (ramOnly && held >= 0 && holdTimeoutMs)
    {
      if (!holdTimed)
      {
        holdTimed = true;
        heldSince = now;
      }
      else if (now - heldSince >= holdTimeoutMs && wanted < 0 && !restoreWanted && !restoring)
      {
        restoreWanted = true;
        holdExpired = true;
      }
    }
    else
      holdTimed = false;
    // A restore takes over any request; a request cancels a restore
    if (restoreWanted)
    {
      restoreWanted = false;
      wanted = -1;
      bool wasHeld = held >= 0;
      setHeld(-1); // released: the unit's curve is back, in its RAM and (if it was changed) in its memory
      if (origA >= 0 && origB >= 0 && !curveInRange(origA, origB))
      {
        origA = origB = -1; // not a curve this unit can hold (kept from an older firmware): forgotten, never written
        origChanged = changed = true;
      }
      if (origA < 0 && wasHeld && ramOnly)
      {
        // A hold with no curve recorded (the first target was the one the RAM already had): the memory was never
        // written in this mode, so it still holds the unit's own curve
        readSaved();
        if (curveInRange(savedA, savedB))
        {
          origA = savedA;
          origB = savedB;
        }
      }
      if (origA >= 0 && origB >= 0 && !restoring)
      {
        pendingA = origA;
        pendingB = origB;
        restoring = true;
        wantedAt = now;
        changed = true;
      }
    }
    // Taken here, and only this value: a request that arrives while this tick talks to the unit (seconds) stays
    // for the next one. It was erased when the tick ended, and Home Assistant kept showing the earlier value.
    int w = wanted;
    if (w >= 0 && wanted == w)
      wanted = -1;
    if (w >= 0)
    {
      heldSince = now; // asked for (again): the hold it starts or keeps counts from here
      holdTimed = true;
      w = clamp(w);
      if (w != pendingA || w != pendingB || restoring)
      {
        pendingA = pendingB = w;
        restoring = false;
        wantedAt = now;
      }
    }
    if (pendingA >= 0)
    {
      int r = reheatFor(pendingA);
      if (pendingA != target || pendingB != targetLo || (r >= 0 && r != reheat))
      {
        uint8_t mode = 0;
        bool curveMode = !spec->modeMask || (readMemory(spec->modeByte, mode) && (mode & spec->modeMask));
        if (curveMode && !restoring && origA < 0)
          rememberOriginal();
        if (!curveMode || !apply(pendingA, pendingB, now))
        {
          pendingA = pendingB = -1;
          restoring = false;
          identify(now); // the unit stopped answering, or its interface left the weather-dependent mode
          return;
        }
      }
      bool done = false;
      if (ramOnly && !restoring)
        setHeld(pendingA);
      if (savedA == pendingA && savedB == pendingB)
      {
        done = true; // already in the unit's memory
      }
      else if (ramOnly && !restoring)
      {
        done = true; // RAM only: the memory keeps the unit's curve, the target is held
      }
      else if ((restoring || now - wantedAt >= CONTROL_SAVE_DELAY_MS) && (savedAt == 0 || now - savedAt >= CONTROL_SAVE_INTERVAL_MS))
      {
        if (persist(pendingA, pendingB))
        {
          savedA = pendingA;
          savedB = pendingB;
          saved = savedA == savedB ? savedA : -1;
          savedAt = now;
          changed = true;
        }
        done = true; // saved, or given up for this request
      }
      if (done)
      {
        if (restoring)
        {
          origA = origB = -1; // the unit has its curve back
          origReheat = -1;
          origChanged = true;
          restoring = false;
          changed = true;
        }
        pendingA = pendingB = -1;
      }
      if (now - readAt >= CONTROL_READ_INTERVAL_MS)
        readTarget(now);
      return;
    }
    if (now - checkedAt >= CONTROL_CHECK_INTERVAL_MS)
      identify(now);
    else if (now - readAt >= CONTROL_READ_INTERVAL_MS)
      readTarget(now);
    bool reheatLost = held >= 0 && reheatFor(held) >= 0 && reheat >= 0 && reheat != held;
    bool ramLostTheTarget = held >= 0 && status == CONTROL_READY && target >= 0 && (target != held || targetLo != held || reheatLost);
    if (ramLostTheTarget)
    {
      pendingA = pendingB = clamp(held); // a restart of the heat pump, or a save on its interface: written again next
      wantedAt = now;                    // tick, within the unit's limits (an installer may have narrowed them since)
    }
  }
};

// Caps the heat pump's electrical power (or current): the installer's "power limitation" field settings, written
// in the hydro board's RAM: limit 1 and the enable byte set to "continuous". The unit applies it within a cycle
// and reports what it applies in the active limit. Below the compressor's minimum the unit stops it, hence a
// floor on the value. Nothing is written in the board's memory: a restart of the heat pump brings its own
// settings back, and this control re-applies the wanted limit as soon as it sees it gone (the caller keeps the
// wanted limit in its configuration). Switching off puts back the enable byte and limit 1 found before the first
// write: an installer's own continuous limitation is in force again, at its own value.
#define LIMIT_REAPPLY_MS 60000UL  // a lost limit is written again at most this often
#define LIMIT_READ_INTERVAL_MS 120000UL
#define LIMIT_MIN_KW 1.0f
#define LIMIT_MAX_KW 20.0f
#define LIMIT_MIN_AMP 4.0f
#define LIMIT_MAX_AMP 50.0f

enum LimitKind
{
  LIMIT_POWER,  // the unit limits power, kW
  LIMIT_CURRENT // the unit limits current, A
};

struct LimitControl : X10aClient
{
  const ControlProfile *profile = nullptr;
  const LimitSpec *spec = nullptr;
  ControlStatus status = CONTROL_OFF;
  char softwareId[9] = "";
  LimitKind kind = LIMIT_POWER;
  bool kindKnown = false;
  float minLimit = LIMIT_MIN_KW, maxLimit = LIMIT_MAX_KW;
  int enable = -1;            // the unit's enable byte as read (-1: unknown)
  int origEnable = -1;        // the enable byte found before the first write from here (-1: none)
  float origLimit = -1;       // limit 1 as found before the first write from here (-1: none)
  bool resumed = false;       // the limit comes from before a restart of ESPAltherma: an enable byte at 1 may be ours
  float limit = -1;           // limit 1 as the unit holds it (-1: unknown)
  float active = -1;          // the limit the unit applies right now (-1: unknown)
  bool on = false;            // a limit from here is applied
  float value = -1;           // the limit applied from here (-1: none)
  volatile float wanted = -1; // requested limit, -1 when none (set from other tasks)
  volatile int wantedOn = -1; // 1 to apply the current value, 0 to switch off, -1 none (set from other tasks)
  volatile bool changed = false;
  bool stateChanged = false;  // on/value/origEnable changed: the caller persists them
  float applied = -1;         // last limit written, for the caller's log (-1 when none since the last read)
  bool released = false;      // switched off since the last read, for the caller's log
  unsigned long checkedAt = 0, readAt = 0, wroteAt = 0;
  unsigned long retryAfter = CONTROL_RETRY_FIRST_MS;
  bool identificationTried = false;

  void reset()
  {
    profile = nullptr;
    spec = nullptr;
    status = CONTROL_OFF;
    softwareId[0] = 0;
    enable = -1;
    kindKnown = false;
    limit = active = -1;
    wanted = -1;
    wantedOn = -1;
    checkedAt = 0;
    retryAfter = CONTROL_RETRY_FIRST_MS;
    identificationTried = false;
    changed = true;
  }

  // Reads the software version, checks the profile and reads the limitation state. True when ready.
  bool identify(unsigned long now)
  {
    bool retrying = identificationTried && status != CONTROL_READY;
    identificationTried = true;
    checkedAt = now;
    ControlStatus before = status;
    if (!readSoftwareId(softwareId))
    {
      status = CONTROL_NO_ANSWER;
    }
    else
    {
      profile = nullptr;
      for (size_t i = 0; i < CONTROL_PROFILE_COUNT; i++)
        if (strcmp(CONTROL_PROFILES[i].softwareId, softwareId) == 0)
          profile = &CONTROL_PROFILES[i];
      spec = profile == nullptr || profile->limit.ramEnable == 0 ? nullptr : &profile->limit;
      if (spec == nullptr)
        status = CONTROL_UNSUPPORTED;
      else
        status = readBack(now) ? CONTROL_READY : CONTROL_NO_ANSWER;
    }
    if (status != CONTROL_READY)
    {
      enable = -1;
      limit = active = -1;
    }
    if (status != before)
      changed = true;
    retryAfter = status == CONTROL_READY || !retrying ? CONTROL_RETRY_FIRST_MS : CurveControl::nextRetry(retryAfter);
    return status == CONTROL_READY;
  }

  // Accept only a complete, plausible enable/type/limit tuple. A unit can answer with zero RAM before
  // its settings have loaded. A successful transport exchange is not sufficient permission to write.
  bool readBack(unsigned long now)
  {
    readAt = now;
    uint8_t e = 0, k = 0;
    float l = -1, a = -1;
    if (spec == nullptr || !readByte(spec->ramEnable, e) || !readByte(spec->ramKind, k) || e > 2 || k > 1)
      return false;
    LimitKind readKind = k == 1 ? LIMIT_POWER : LIMIT_CURRENT;
    if (readKind == LIMIT_POWER)
    {
      if (!readFloat(spec->ramKw, l))
        return false;
    }
    else
    {
      uint8_t b = 0;
      if (!readByte(spec->ramAmp, b))
        return false;
      l = b;
    }
    // Plausibility bounds allow the installer's range (wider than our requested 1..20 kW / 4..50 A).
    if (!isfinite(l) || (readKind == LIMIT_POWER ? (l < 1 || l > 25) : (l < 4 || l > 75)))
      return false;
    if (kindKnown && readKind != kind)
    {
      // Never reinterpret an existing kW hold as amperes (or vice versa) after an installer change.
      on = false; value = -1; origEnable = -1; origLimit = -1; wanted = -1; wantedOn = -1;
      stateChanged = changed = true;
    }
    kind = readKind; kindKnown = true;
    minLimit = kind == LIMIT_POWER ? LIMIT_MIN_KW : LIMIT_MIN_AMP;
    maxLimit = kind == LIMIT_POWER ? LIMIT_MAX_KW : LIMIT_MAX_AMP;
    if (spec->ramActive) // a board whose active limit is not mapped keeps it unknown (-1)
      readFloat(kind == LIMIT_CURRENT && spec->ramActiveAmp ? spec->ramActiveAmp : spec->ramActive, a);
    if (e != enable || l != limit || a != active)
      changed = true;
    enable = e;
    limit = l;
    active = a;
    return true;
  }

  float clamp(float v) const
  {
    return v < minLimit ? minLimit : v > maxLimit ? maxLimit : v;
  }

  // Writes limit 1 and, when needed, the enable byte. What the unit held before the first write is remembered
  // first: its enable byte and its limit 1, both put back when the limit is switched off.
  bool apply(float v, unsigned long now)
  {
    LimitKind expectedKind = kind;
    if (status != CONTROL_READY || !isfinite(v) || !readBack(now) || kind != expectedKind)
      return false;
    // After a restart of ESPAltherma with nothing remembered, an enable byte at 1 may be the one written from
    // here: it is not taken for the unit's own
    if (!on && origEnable < 0 && !(resumed && enable == 1))
    {
      origEnable = enable;
      origLimit = limit;
      stateChanged = true;
    }
    v = clamp(v); // includes automatic reapplication of a held/restored value
    bool ok;
    if (kind == LIMIT_POWER)
    {
      uint8_t f[4];
      memcpy(f, &v, 4);
      ok = writeRamBytes(spec->ramKw, f, 4);
    }
    else
    {
      uint8_t b = (uint8_t)(v + 0.5f);
      ok = writeRamBytes(spec->ramAmp, &b, 1);
    }
    if (!ok)
      return false;
    // The limit is in the unit from here on: should the enable byte not go through, the read-back writes it again
    limit = v;
    value = v;
    on = true;
    resumed = false;
    stateChanged = changed = true;
    if (enable != 1)
    {
      uint8_t one = 1;
      if (!writeRamBytes(spec->ramEnable, &one, 1))
        return false;
      enable = 1;
    }
    applied = v;
    wroteAt = now;
    readAt = now + 5000 - LIMIT_READ_INTERVAL_MS; // read back once the board has recomputed
    return true;
  }

  // Puts limit 1 and the enable byte back as found before the first write ("none" when not known) and forgets
  // the limit. A unit whose installer set a continuous limitation gets it back, at its own value.
  bool release(unsigned long now)
  {
    LimitKind expectedKind = kind;
    if (status != CONTROL_READY || !readBack(now) || kind != expectedKind)
      return false;
    bool origPlausible = kind == LIMIT_POWER ? (origLimit >= 1 && origLimit <= 25) : (origLimit >= 4 && origLimit <= 75);
    if (origPlausible && origLimit != limit)
    {
      bool ok;
      if (kind == LIMIT_POWER)
      {
        uint8_t f[4];
        memcpy(f, &origLimit, 4);
        ok = writeRamBytes(spec->ramKw, f, 4);
      }
      else
      {
        uint8_t b = (uint8_t)(origLimit + 0.5f);
        ok = writeRamBytes(spec->ramAmp, &b, 1);
      }
      if (!ok)
        return false;
      limit = origLimit;
    }
    uint8_t e = origEnable >= 0 && origEnable <= 2 ? (uint8_t)origEnable : 0;
    if (!writeRamBytes(spec->ramEnable, &e, 1))
      return false;
    enable = e;
    on = false;
    value = -1;
    origEnable = -1;
    origLimit = -1;
    released = true;
    wroteAt = now;
    readAt = now + 5000 - LIMIT_READ_INTERVAL_MS;
    stateChanged = changed = true;
    return true;
  }

  void request(float v) { wanted = v; }
  void requestOn(bool wantOn) { wantedOn = wantOn ? 1 : 0; }

  // The option was switched off. True while a limit from here is still in a unit that can take its own
  // limitation back: the caller keeps ticking, and the limit is switched off first.
  bool leaving()
  {
    if (!on)
      return false;
    if (status != CONTROL_READY && status != CONTROL_NO_ANSWER)
      return false;
    if (status == CONTROL_READY && wantedOn != 0)
      requestOn(false);
    return true;
  }

  // The limit the caller saved (from before a restart of ESPAltherma): applied once the unit is ready
  void restore(bool savedOn, float savedValue, int savedOrigEnable, float savedOrigLimit = -1)
  {
    if (!savedOn || savedValue < 0)
      return;
    value = savedValue;
    origEnable = savedOrigEnable;
    origLimit = savedOrigLimit;
    resumed = true;
    wantedOn = 1;
  }

  // Runs the pending work: identification, requests, re-application, periodic reads. Owner task only.
  void tick(unsigned long now)
  {
    if (status != CONTROL_READY)
    {
      // X10A may answer before the unit has finished starting. Retry soon, then back off like the targets.
      if (!identificationTried || now - checkedAt >= retryAfter)
        identify(now);
      return;
    }
    int wOn = wantedOn;
    float w = wanted;
    if (wOn == 0)
    {
      wantedOn = -1;
      wanted = -1;
      if (on && !release(now))
        identify(now);
      return;
    }
    if (w >= 0 || wOn == 1)
    {
      wanted = -1;
      wantedOn = -1;
      // Switched on with no value given: the limit applied from here before, else the unit's own limit 1, the
      // value the number shows while off. (It was the minimum, 1 kW or 4 A.)
      float v = clamp(w >= 0 ? w : value >= 0 ? value : limit);
      if (v >= minLimit && !apply(v, now))
        identify(now);
      return;
    }
    if (now - readAt >= LIMIT_READ_INTERVAL_MS)
    {
      if (!readBack(now))
      {
        identify(now);
        return;
      }
      // The heat pump restarted (its settings came back) or someone changed them: apply ours again
      if (on && value >= 0 && (enable != 1 || limit < value - 0.05f || limit > value + 0.05f) && now - wroteAt >= LIMIT_REAPPLY_MS)
        apply(value, now); // `on` is set: what the unit held before the first write stays as remembered
    }
    else if (now - checkedAt >= CONTROL_CHECK_INTERVAL_MS)
      identify(now);
  }
};

// What the controls hold (a target kept in RAM only, the power limit) changes as often as an automation asks. The
// board keeps it for its next start, but not by saving its whole configuration in its flash at every change: once
// the value has been unchanged for a while, an hour at most after the first unsaved change, and at once when asked
// (a hold that ends must not come back after a restart). The caller keeps the latest in RTC memory meanwhile.
#define CONTROL_HOLD_SAVE_STABLE_MS 600000UL // unchanged for 10 minutes
#define CONTROL_HOLD_SAVE_MAX_MS 3600000UL   // an hour after the first unsaved change

struct DeferredSave
{
  bool pending = false, urgent = false;
  unsigned long changedAt = 0, firstAt = 0;

  void touch(unsigned long now, bool atOnce)
  {
    if (!pending)
      firstAt = now;
    pending = true;
    changedAt = now;
    urgent = urgent || atOnce;
  }

  // True once, when the save is due
  bool due(unsigned long now)
  {
    if (!pending || !(urgent || now - changedAt >= CONTROL_HOLD_SAVE_STABLE_MS || now - firstAt >= CONTROL_HOLD_SAVE_MAX_MS))
      return false;
    pending = urgent = false;
    return true;
  }
};

// The same values in the event history: a change is recorded at once when the last recorded one is older than ten
// minutes; the ones in between are counted and told in one line when the ten minutes are over. An automation moving
// a target every few minutes no longer pushes the starts, network and update events out of the history.
#define CONTROL_EVENT_EVERY_MS 600000UL

struct ChangeLog
{
  bool any = false;
  unsigned long eventAt = 0;
  unsigned skipped = 0;
  float last = 0;

  // True: record this change now
  bool changed(float value, unsigned long now)
  {
    last = value;
    if (any && now - eventAt < CONTROL_EVENT_EVERY_MS)
    {
      skipped++;
      return false;
    }
    any = true;
    eventAt = now;
    skipped = 0;
    return true;
  }

  // True once after counted changes: record where the value stands (last) and how many changes went uncounted
  bool flush(unsigned long now, unsigned &count)
  {
    if (skipped == 0 || now - eventAt < CONTROL_EVENT_EVERY_MS)
      return false;
    count = skipped;
    skipped = 0;
    eventAt = now;
    return true;
  }
};

// The unit's own energy meter: the heat produced since its installation in kWh, the number the user interface
// shows under energy metering, where the profile knows its address in the hydro board's RAM. Read-only, one
// 16-byte read a minute. Identified from the software like the targets; no profile or no address: unsupported.
#define METER_READ_INTERVAL_MS 60000UL

// The unit's lifetime counters read with the meter, where the profile maps them: lifetime totals in Home
// Assistant, in the order of UnitCounters
#define UNIT_COUNTER_COUNT 15
#define UNIT_COUNTER_BOILER 13 // the first of the two counters of the Hybrid's gas boiler, the last two

enum UnitCounterKind : uint8_t
{
  UNIT_HOURS,     // a lifetime count of hours
  UNIT_COUNT,     // a lifetime count
  UNIT_KWH_FLOAT, // energy, a float in kWh (kept in Wh)
  UNIT_KWH_COUNT, // energy, a 32-bit count in kWh (kept in Wh)
  UNIT_WH_COUNT,  // energy, a 32-bit count in Wh
};

struct UnitCounterDef
{
  UnitCounterKind kind;
  const char *label; // the key in MQTT and the sensor's name in Home Assistant
};

static const UnitCounterDef UNIT_COUNTER_DEFS[UNIT_COUNTER_COUNT] = {
    {UNIT_HOURS, "Unit meter: Compressor hours, space heating (h)"},
    {UNIT_HOURS, "Unit meter: Compressor hours, space cooling (h)"},
    {UNIT_HOURS, "Unit meter: Compressor hours, hot water (h)"},
    {UNIT_HOURS, "Unit meter: Pump hours (h)"},
    {UNIT_COUNT, "Unit meter: Compressor starts"},
    {UNIT_KWH_FLOAT, "Unit meter: Heat produced, space heating (kWh)"},
    {UNIT_KWH_FLOAT, "Unit meter: Heat produced, hot water (kWh)"},
    {UNIT_KWH_FLOAT, "Unit meter: Heat produced, cooling (kWh)"},
    {UNIT_KWH_COUNT, "Unit meter: Electricity used (kWh)"},
    {UNIT_WH_COUNT, "Unit meter: Electricity used, space heating (kWh)"},
    {UNIT_WH_COUNT, "Unit meter: Electricity used, hot water (kWh)"},
    {UNIT_WH_COUNT, "Unit meter: Electricity used, cooling (kWh)"},
    {UNIT_WH_COUNT, "Unit meter: Electricity used, backup heater (kWh)"},
    {UNIT_HOURS, "Unit meter: Boiler hours, space heating (h)"},
    {UNIT_HOURS, "Unit meter: Boiler hours, hot water (h)"},
};

inline bool unitCounterIsEnergy(UnitCounterKind k) { return k == UNIT_KWH_FLOAT || k == UNIT_KWH_COUNT || k == UNIT_WH_COUNT; }

// The value kept of a counter from its 4 bytes: hours and counts as read, energy in Wh. false: not a count (a float
// that is not a number, negative or beyond 32 bits of Wh).
inline bool unitCounterDecode(UnitCounterKind k, const uint8_t *b, uint32_t &value)
{
  uint32_t raw = (uint32_t)b[0] | (uint32_t)b[1] << 8 | (uint32_t)b[2] << 16 | (uint32_t)b[3] << 24;
  switch (k)
  {
  case UNIT_KWH_FLOAT:
  {
    float kWh;
    memcpy(&kWh, &raw, sizeof(kWh));
    if (!(kWh >= 0.0f && kWh < 4.0e6f)) // also NaN
      return false;
    value = (uint32_t)(kWh * 1000.0f + 0.5f);
    return true;
  }
  case UNIT_KWH_COUNT:
    if (raw > 4000000UL)
      return false;
    value = raw * 1000UL;
    return true;
  default:
    value = raw;
    return true;
  }
}

inline uint16_t unitCounterAddress(const UnitCounters &c, size_t i)
{
  switch (i)
  {
  case 0:
    return c.hoursHeating;
  case 1:
    return c.hoursCooling;
  case 2:
    return c.hoursDhw;
  case 3:
    return c.hoursPump;
  case 4:
    return c.starts;
  case 5:
    return c.heatHeating;
  case 6:
    return c.heatDhw;
  case 7:
    return c.heatCooling;
  case 8:
    return c.elecAll;
  case 9:
    return c.elecHeating;
  case 10:
    return c.elecDhw;
  case 11:
    return c.elecCooling;
  case 12:
    return c.elecBackup;
  case UNIT_COUNTER_BOILER:
    return c.hoursBoilerHeating;
  case UNIT_COUNTER_BOILER + 1:
    return c.hoursBoilerDhw;
  default:
    return 0;
  }
}

// The water pressure of the Hybrid's gas boiler, a float in bar read with the meter (not a count: the value of the
// moment). false: not a pressure. A board that has not heard from its boiler yet holds 0, and a circuit under
// pressure never reads exactly that; beyond 4 bar the safety valve has long opened (3 bar).
#define UNIT_WATER_BAR_MAX 4.0f

inline bool unitWaterBarDecode(const uint8_t *b, float &bar)
{
  float v;
  memcpy(&v, b, sizeof(v));
  if (!(v > 0.0f && v <= UNIT_WATER_BAR_MAX)) // also NaN
    return false;
  bar = v;
  return true;
}

// The unit's model name, as on its name plate (EHBX08EF6V): the first bytes of the hydro board's memory, the
// installer settings' block the targets are read from (the same 'I' command), ended by a 0. Found at the start of
// that block's image in the RAM of 20002203 (0x0968, the settings at 0x0968 + their offset); the block's layout is
// the same on every software, so the name is read there on any board, and kept only when it looks like one.
#define UNIT_MODEL_MAX 16
#define UNIT_MODEL_TRIES 3 // a unit just powered up may not have loaded it yet: tried again with the meter, then left


// A heat pump just powered up answers before it has loaded its counts into RAM: they read 0 for a minute or so. A
// meter in use is never back at 0, so a count of 0 means "not ready": nothing is published (a lifetime total going
// to 0 and back would count twice in Home Assistant's statistics), and the unit is tried again a minute later.
struct MeterReader : X10aClient
{
  const ControlProfile *profile = nullptr;
  ControlStatus status = CONTROL_OFF;
  char softwareId[9] = "";
  char model[UNIT_MODEL_MAX + 1] = ""; // the unit's model name ("": not read, or not one)
  uint8_t modelTries = 0;
  uint32_t heatKWh = 0; // the last count read
  bool known = false;   // the last read succeeded
  unsigned long checkedAt = 0, readAt = 0;
  uint32_t counter[UNIT_COUNTER_COUNT] = {0};     // the highest count read of each mapped counter since the start (energy in Wh)
  bool counterKnown[UNIT_COUNTER_COUNT] = {false}; // the last read gave it
  float waterBar = 0;                              // the boiler's water pressure where mapped, as last read
  bool waterBarKnown = false;                      // the last read gave it
  int disinfectionRunning = -1;                    // 1 yes, 0 no, -1 not known (the last read failed, or not mapped)
  int disinfectionNotCompleted = -1;               // the same

  void reset()
  {
    profile = nullptr;
    status = CONTROL_OFF;
    softwareId[0] = 0;
    model[0] = 0;
    modelTries = 0;
    heatKWh = 0;
    known = false;
    disinfectionRunning = disinfectionNotCompleted = -1;
    checkedAt = readAt = 0;
    forgetCounters();
    memset(counter, 0, sizeof(counter));
    waterBar = 0;
    waterBarKnown = false;
  }

  bool waterBarMapped() const { return profile != nullptr && profile->ramWaterBar != 0; }

  // Not a lifetime count: read whether the counts are loaded or not, and unknown as soon as a read gives none
  void readWaterBar()
  {
    uint8_t b[16];
    waterBarKnown = waterBarMapped() && readRam(profile->ramWaterBar, b) && unitWaterBarDecode(b, waterBar);
  }

  bool counterMapped(size_t i) const { return profile != nullptr && unitCounterAddress(profile->counters, i) != 0; }

  // A lifetime count read lower than one already seen (a glitch) keeps the higher one. A counter stays known
  // while it is read again, and is unknown only once that read has failed: it was marked unknown first, and a
  // status built on another task during the read published null for it, about once a minute (#732).
  void readCounters()
  {
    for (size_t i = 0; i < UNIT_COUNTER_COUNT; i++)
    {
      uint8_t b[16];
      uint32_t v;
      if (!counterMapped(i) || !readRam(unitCounterAddress(profile->counters, i), b) || !unitCounterDecode(UNIT_COUNTER_DEFS[i].kind, b, v))
      {
        counterKnown[i] = false;
        continue;
      }
      if (v >= counter[i])
        counter[i] = v;
      counterKnown[i] = true;
    }
  }

  bool disinfectionMapped() const { return profile != nullptr && profile->disinfection.ramRunning != 0; }

  // A bit of the RAM: 1 set, 0 not, -1 not known (not mapped, or no answer)
  int readRamBit(uint16_t addr, uint8_t mask)
  {
    uint8_t b[16];
    if (addr == 0 || !readRam(addr, b))
      return -1;
    return (b[0] & mask) ? 1 : 0;
  }

  void readDisinfection()
  {
    disinfectionRunning = disinfectionNotCompleted = -1;
    if (!disinfectionMapped())
      return;
    const DisinfectionBits &bits = profile->disinfection;
    disinfectionRunning = readRamBit(bits.ramRunning, bits.runningMask);
    disinfectionNotCompleted = readRamBit(bits.ramNotCompleted, bits.notCompletedMask);
  }

  void forgetCounters()
  {
    for (size_t i = 0; i < UNIT_COUNTER_COUNT; i++)
      counterKnown[i] = false;
  }

  // Reads the model name until one is found, at most UNIT_MODEL_TRIES times. true: a name was found now.
  bool readModel()
  {
    if (model[0] != 0 || modelTries >= UNIT_MODEL_TRIES)
      return false;
    modelTries++;
    char name[UNIT_MODEL_MAX + 1] = {0};
    for (uint16_t i = 0; i < UNIT_MODEL_MAX; i++)
    {
      uint8_t c;
      if (!readMemory(i, c))
      {
        modelTries--; // no answer: not a try
        return false;
      }
      if (c == 0)
        break;
      name[i] = (char)c;
    }
    if (!unitModelLooksValid(name))
      return false;
    strcpy(model, name);
    return true;
  }

  bool identify(unsigned long now)
  {
    checkedAt = now;
    if (!readSoftwareId(softwareId))
    {
      status = CONTROL_NO_ANSWER;
      return false;
    }
    readModel();
    profile = nullptr;
    for (size_t i = 0; i < CONTROL_PROFILE_COUNT; i++)
      if (strcmp(CONTROL_PROFILES[i].softwareId, softwareId) == 0)
        profile = &CONTROL_PROFILES[i];
    if (profile == nullptr || profile->ramHeatKwh == 0)
    {
      status = CONTROL_UNSUPPORTED;
      return false;
    }
    status = read(now) ? CONTROL_READY : CONTROL_NO_ANSWER;
    return status == CONTROL_READY;
  }

  bool read(unsigned long now)
  {
    readAt = now;
    uint8_t b[16];
    uint32_t count = 0;
    if (profile != nullptr && readRam(profile->ramHeatKwh, b))
      count = (uint32_t)b[0] | (uint32_t)b[1] << 8 | (uint32_t)b[2] << 16 | (uint32_t)b[3] << 24;
    bool loaded = count > 0;
    bool wentBack = count < heatKWh; // heatKWh is the highest count since the start
    if (loaded && !wentBack)
      heatKWh = count;
    known = loaded;
    if (loaded)
      readCounters();
    else
      forgetCounters();
    readWaterBar();
    readDisinfection();
    return known;
  }

  // Heat pump task only. Identifies once, again a minute later while the unit does not answer (or has not loaded its
  // counts yet); then a read a minute.
  void tick(unsigned long now)
  {
    if (status == CONTROL_READY)
    {
      if (now - readAt >= METER_READ_INTERVAL_MS)
      {
        read(now);
        readModel();
      }
    }
    else if (status != CONTROL_UNSUPPORTED && (checkedAt == 0 || now - checkedAt >= METER_READ_INTERVAL_MS))
      identify(now);
    else if (status == CONTROL_UNSUPPORTED && model[0] == 0 && now - checkedAt >= METER_READ_INTERVAL_MS)
    {
      checkedAt = now; // no meter on this board: the name alone, a minute apart
      readModel();
    }
  }
};

#endif
