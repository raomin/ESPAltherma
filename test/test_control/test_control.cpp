#include <stdlib.h>
#include <string.h>
#include <unity.h>

#include "control.h"
#include "unitsettings.h"

// Limit records of the four curve settings, 5 bytes each: hot water A 35+21 / B 45+11 -> 45..55,
// leaving water B 29+27 / A 29+17 -> 29..45 (the same block on both boards, at different addresses)
static const uint8_t LIMITS[32] = {0xFF, 0x00, 0x15, 0x23, 0x08, 0xFF, 0x00, 0x0B, 0x2D, 0x08, 0xFF, 0x00, 0x1B, 0x1D, 0x08, 0xFF,
                                   0x00, 0x11, 0x1D, 0x08, 0xFF, 0x00, 0x10, 0x0A, 0x08, 0xFF, 0x00, 0x0F, 0x08, 0x08, 0xFF, 0x00};

// Fake hydro board: answers the identification, memory and RAM commands of the X10A port on a small memory image.
struct FakeUnit
{
    uint8_t softwareId[4];
    bool hasL = true;      // the 2014-2017 boards have no 'L' command: registry 0x60 carries their software
    uint8_t reg60[17];     // registry 0x60 payload, the software word at bytes 15 and 14
    uint8_t memory[1024]; // the board's memory, by offset
    uint8_t ram[0x6000];  // RAM, by address
    bool answer = true;
    int loseRamWrite = -1; // this many RAM writes go through, then loseCount are lost: not written, not acknowledged (-1: none)
    int loseCount = 2;     // two by default: the second try of the same write is lost as well
    int loseReplies = 0;   // this many exchanges of any kind get no answer
    int ramWrites = 0, memoryWrites = 0, badWrites = 0;
    bool silentL = false;       // a board without the 'L' command that says nothing to it (the others refuse it)
    unsigned long deafFor = 0;  // and answers nothing else for this long afterwards
    unsigned long deafLeft = 0; // what is left of it: only a pause brings it down
    unsigned long paused = 0;   // the pauses asked for, in ms
    int softwareCommands = 0, registryReads = 0;
    bool noMemoryCommand = false; // read through the bi-zone module: the memory's commands get no answer, the RAM's do

    void reset()
    {
        const uint8_t id[4] = {0x04, 0x29, 0x00, 0x18}; // reads "18002904"
        memcpy(softwareId, id, 4);
        hasL = true;
        memset(reg60, 0, sizeof(reg60));
        memset(memory, 0, sizeof(memory));
        memset(ram, 0, sizeof(ram));
        answer = true;
        loseRamWrite = -1;
        loseCount = 2;
        loseReplies = 0;
        ramWrites = memoryWrites = badWrites = 0;
        silentL = false;
        deafFor = deafLeft = paused = 0;
        softwareCommands = registryReads = 0;
        noMemoryCommand = false;
        // hot water: weather-dependent tank mode, curve 52 (low outdoor temperature) to 48 (high),
        // limits 35+21 / 45+11 -> 45..55, effective 48 capped by a ceiling of 51
        memory[278] = 0x01;
        memory[366] = (uint8_t)((48 - 35) << 2 | 0x01);
        memory[367] = (uint8_t)((52 - 45) << 2 | 0x03);
        setWord(0x187A, 48 << 8);
        setWord(0x18B8, 52 << 8);
        setWord(0x1306, 48 << 8);
        setWord(0x1552, 51 << 8);
        // leaving water: weather-dependent main zone, curve 40 (low) to 36 (high), limits 29+27 / 29+17 -> 29..45,
        // the resulting target 37 (interpolated)
        memory[374] = 0x04;
        memory[372] = (uint8_t)((40 - 29) << 2 | 0x03);
        memory[373] = (uint8_t)((36 - 29) << 2 | 0x03);
        setWord(0x18BA, 40 << 8);
        setWord(0x187C, 36 << 8);
        setWord(0x136A, 37 << 8 | 0x4D);
        memcpy(ram + 0x30C0, LIMITS, 32);
        // power limitation: none, power kind, limit 1 = 20 kW (float), amps 50, nothing active
        ram[0x2FE8] = 0;
        ram[0x2FE9] = 1;
        setFloat(0x1880, 20.0f);
        ram[0x2FC8] = 50;
        setFloat(0x19F4, 0.0f);
    }

    void setFloat(uint16_t addr, float v) { memcpy(ram + addr, &v, 4); }
    void setU32(uint16_t addr, uint32_t v) { memcpy(ram + addr, &v, 4); }
    float getFloat(uint16_t addr) const { float v; memcpy(&v, ram + addr, 4); return v; }

    // The same unit on another hydro board software: the memory bytes are the same, every RAM address comes
    // from the profile (the limit records sit 5 bytes apart, in the order hot water A, B, leaving water B, A)
    void board(const ControlProfile &p)
    {
        hasL = strlen(p.softwareId) == 8;
        for (int i = 0; i < 4 && hasL; i++)
        {
            char hex[3] = {p.softwareId[2 * i], p.softwareId[2 * i + 1], 0};
            softwareId[3 - i] = (uint8_t)strtol(hex, nullptr, 16);
        }
        if (!hasL) // "76F2": xx = 76 at byte 15, yy = F2 at byte 14
        {
            char hi[3] = {p.softwareId[0], p.softwareId[1], 0}, lo[3] = {p.softwareId[2], p.softwareId[3], 0};
            reg60[15] = (uint8_t)strtol(hi, nullptr, 16);
            reg60[14] = (uint8_t)strtol(lo, nullptr, 16);
        }
        memset(ram, 0, sizeof(ram));
        if (p.lwt.modeByte == 278) // the main zone's mode in the setpoint mode byte: weather dependent in heating
            memory[278] |= 0x08;
        if (p.dhw.ramA == 0) // mapped for the meter and the counters only
            return;
        setWord(p.dhw.ramA, 48 << 8);
        setWord(p.dhw.ramB, 52 << 8);
        setWord(p.dhw.ramEffective, 48 << 8);
        if (p.dhw.ramCeiling)
            setWord(p.dhw.ramCeiling, 51 << 8);
        setWord(p.lwt.ramB, 40 << 8);
        setWord(p.lwt.ramA, 36 << 8);
        setWord(p.lwt.ramEffective, 37 << 8 | 0x4D);
        memcpy(ram + p.dhw.slotA, LIMITS, 32);
        if (p.limit.ramEnable) // power limitation: none, power kind, limit 1 = 20 kW, amps 50, nothing active
        {
            ram[p.limit.ramEnable] = 0;
            ram[p.limit.ramKind] = 1;
            setFloat(p.limit.ramKw, 20.0f);
            for (int i = 0; i < 4; i++)
                ram[p.limit.ramAmp + i] = 50;
        }
    }

    static const ControlProfile &profileFor(const char *id)
    {
        for (size_t i = 0; i < CONTROL_PROFILE_COUNT; i++)
            if (strcmp(CONTROL_PROFILES[i].softwareId, id) == 0)
                return CONTROL_PROFILES[i];
        return CONTROL_PROFILES[0];
    }

    static bool isCurveWord(uint16_t addr)
    {
        for (size_t i = 0; i < CONTROL_PROFILE_COUNT; i++)
        {
            const ControlProfile &p = CONTROL_PROFILES[i];
            if (addr == p.dhw.ramA || addr == p.dhw.ramB || addr == p.lwt.ramA || addr == p.lwt.ramB)
                return true;
            if (p.dhw.ramReheat && addr == p.dhw.ramReheat)
                return true;
            if (p.cool.ramA && (addr == p.cool.ramA || addr == p.cool.ramB || addr == p.add.ramA || addr == p.add.ramB))
                return true;
            if (p.limit.ramEnable && (addr == p.limit.ramEnable || addr == p.limit.ramKw || addr == p.limit.ramAmp))
                return true;
        }
        return false;
    }

    void setWord(uint16_t addr, uint16_t v)
    {
        ram[addr] = (uint8_t)v;
        ram[addr + 1] = (uint8_t)(v >> 8);
    }
    int word(uint16_t addr) const { return ram[addr] | ram[addr + 1] << 8; }

    static uint8_t checksum(const uint8_t *b, size_t n)
    {
        uint8_t s = 0;
        for (size_t i = 0; i < n; i++)
            s += b[i];
        return (uint8_t)~s;
    }

    size_t exchange(const uint8_t *frame, size_t len, uint8_t *reply, size_t maxLen)
    {
        if (!answer || len < 3 || frame[0] != len - 1 || checksum(frame, len - 1) != frame[len - 1])
            return 0;
        if (loseReplies > 0)
        {
            loseReplies--;
            return 0;
        }
        uint8_t cmd = frame[1];
        const uint8_t *data = frame + 2;
        size_t n = len - 3, out = 0;
        if (cmd == 0x4C)
            softwareCommands++;
        if (cmd == 0x40)
            registryReads++;
        if (cmd == 0x4C && !hasL && silentL)
        {
            deafLeft = deafFor;
            return 0;
        }
        if (deafLeft > 0)
            return 0;
        if (noMemoryCommand && (cmd == 0x49 || cmd == 0x45))
            return 0;
        reply[out++] = cmd;
        if (cmd == 0x4C && n == 0 && hasL)
        {
            memcpy(reply + out, softwareId, 4);
            out += 4;
        }
        else if (cmd == 0x40 && n == 1 && data[0] == 0x60) // 40 60 L payload[L-2] crc
        {
            reply[out++] = 0x60;
            reply[out++] = (uint8_t)(sizeof(reg60) + 2);
            memcpy(reply + out, reg60, sizeof(reg60));
            out += sizeof(reg60);
        }
        else if (cmd == 0x49 && n == 2)
        {
            reply[out++] = memory[data[0] | data[1] << 8];
        }
        else if (cmd == 0x52 && n == 2)
        {
            memcpy(reply + out, ram + (data[0] | data[1] << 8), 16);
            out += 16;
        }
        else if (cmd == 0x46 && n >= 3 && n <= 6)
        {
            if (loseRamWrite == 0)
            {
                if (--loseCount <= 0)
                    loseRamWrite = -1;
                return 0;
            }
            if (loseRamWrite > 0)
                loseRamWrite--;
            uint16_t addr = data[0] | data[1] << 8;
            ramWrites++;
            if (!isCurveWord(addr))
                badWrites++;
            memcpy(ram + addr, data + 2, n - 2);
        }
        else if (cmd == 0x45 && n == 3)
        {
            uint16_t off = data[0] | data[1] << 8;
            memoryWrites++;
            if (off != 366 && off != 367 && off != 372 && off != 373 && off != 377 && off != 378 && off != 358 && off != 359)
                badWrites++;
            memory[off] = data[2];
        }
        else
        {
            reply[0] = 0x15; // NAK
            return 1;
        }
        reply[out] = checksum(reply, out);
        out++;
        return out > maxLen ? maxLen : out;
    }
};

static FakeUnit unit;

static size_t fakeExchange(const uint8_t *frame, size_t len, uint8_t *reply, size_t maxLen, unsigned long)
{
    return unit.exchange(frame, len, reply, maxLen);
}

static void fakePause(unsigned long ms)
{
    unit.paused += ms;
    unit.deafLeft = ms >= unit.deafLeft ? 0 : unit.deafLeft - ms;
}

static CurveControl fresh(ControlKind kind = CONTROL_DHW)
{
    CurveControl c;
    c.kind = kind;
    c.exchange = fakeExchange;
    return c;
}

void setUp() { unit.reset(); }
void tearDown() {}

void test_frame_bytes()
{
    uint8_t out[CONTROL_FRAME_MAX];
    const uint8_t a[2] = {0xE8, 0x26};
    TEST_ASSERT_EQUAL(5, x10aFrame(0x52, a, 2, out));
    const uint8_t wantRead[5] = {0x04, 0x52, 0xE8, 0x26, 0x9B};
    TEST_ASSERT_EQUAL_UINT8_ARRAY(wantRead, out, 5);
    const uint8_t w[3] = {0xF4, 0x26, 0x2F};
    TEST_ASSERT_EQUAL(6, x10aFrame(0x46, w, 3, out));
    const uint8_t wantWrite[6] = {0x05, 0x46, 0xF4, 0x26, 0x2F, 0x6B};
    TEST_ASSERT_EQUAL_UINT8_ARRAY(wantWrite, out, 6);
}

void test_identifies_the_unit()
{
    CurveControl c = fresh();
    TEST_ASSERT_TRUE(c.identify(1000));
    TEST_ASSERT_EQUAL(CONTROL_READY, c.status);
    TEST_ASSERT_EQUAL_STRING("18002904", c.softwareId);
    TEST_ASSERT_EQUAL(45, c.minTarget);
    TEST_ASSERT_EQUAL(55, c.maxTarget);
    TEST_ASSERT_EQUAL(48, c.target);
    TEST_ASSERT_EQUAL(52, c.targetLo);
    TEST_ASSERT_EQUAL(48, c.effective);
    TEST_ASSERT_EQUAL(51, c.ceiling);
    TEST_ASSERT_EQUAL(-1, c.saved); // the two points differ
    TEST_ASSERT_TRUE(c.changed);
    TEST_ASSERT_EQUAL(0, unit.ramWrites + unit.memoryWrites);
}

void test_refuses_an_unknown_software()
{
    unit.softwareId[0] = 0x05;
    CurveControl c = fresh();
    TEST_ASSERT_FALSE(c.identify(1000));
    TEST_ASSERT_EQUAL(CONTROL_UNSUPPORTED, c.status);
    TEST_ASSERT_EQUAL_STRING("18002905", c.softwareId);
    c.request(50);
    c.tick(2000);
    c.tick(700000); // identifies again, still unsupported
    TEST_ASSERT_EQUAL(CONTROL_UNSUPPORTED, c.status);
    TEST_ASSERT_EQUAL(0, unit.ramWrites + unit.memoryWrites);
}

void test_refuses_without_the_curve_mode()
{
    unit.memory[278] = 0x00;
    CurveControl c = fresh();
    TEST_ASSERT_FALSE(c.identify(1000));
    TEST_ASSERT_EQUAL(CONTROL_NOT_CURVE_MODE, c.status);
    c.request(50);
    c.tick(2000);
    TEST_ASSERT_EQUAL(0, unit.ramWrites + unit.memoryWrites);
    // the mode is switched on the interface: found at the next check
    unit.memory[278] = 0x01;
    c.tick(1000 + CONTROL_CHECK_INTERVAL_MS);
    TEST_ASSERT_EQUAL(CONTROL_READY, c.status);
}

void test_no_answer()
{
    unit.answer = false;
    CurveControl c = fresh();
    TEST_ASSERT_FALSE(c.identify(1000));
    TEST_ASSERT_EQUAL(CONTROL_NO_ANSWER, c.status);
    TEST_ASSERT_EQUAL(-1, c.target);
}

// A heat pump just powered up (ESPAltherma with it, when the X10A port powers it) answers before its RAM holds the
// limits: tried again after half a minute, then a minute later, and ready as soon as the limits are there
void test_a_unit_just_powered_up_is_tried_again_soon()
{
    uint8_t limits[32];
    memcpy(limits, unit.ram + 0x30C0, sizeof(limits));
    memset(unit.ram + 0x30C0, 0, sizeof(limits)); // the limit records still empty
    CurveControl c = fresh();
    c.tick(1000);
    TEST_ASSERT_EQUAL(CONTROL_UNSUPPORTED, c.status);
    c.tick(1000 + CONTROL_RETRY_FIRST_MS - 1);
    TEST_ASSERT_EQUAL(1000, c.checkedAt); // not yet
    c.tick(1000 + CONTROL_RETRY_FIRST_MS);
    TEST_ASSERT_EQUAL(1000 + CONTROL_RETRY_FIRST_MS, c.checkedAt);
    TEST_ASSERT_EQUAL(CONTROL_UNSUPPORTED, c.status);
    memcpy(unit.ram + 0x30C0, limits, sizeof(limits)); // the board has loaded them
    c.tick(1000 + 3 * CONTROL_RETRY_FIRST_MS - 1);
    TEST_ASSERT_EQUAL(CONTROL_UNSUPPORTED, c.status); // the second retry waits twice as long
    c.tick(1000 + 3 * CONTROL_RETRY_FIRST_MS);
    TEST_ASSERT_EQUAL(CONTROL_READY, c.status);
    TEST_ASSERT_EQUAL(CONTROL_RETRY_FIRST_MS, c.retryAfter); // the next loss of the unit starts short again
}

// A unit that never gets ready is not asked more often than before: the wait grows up to the check interval
void test_a_unit_never_ready_is_tried_at_the_check_interval_in_the_end()
{
    memset(unit.ram + 0x30C0, 0, 32);
    CurveControl c = fresh();
    unsigned long now = 1000;
    c.tick(now);
    for (int i = 0; i < 10; i++)
    {
        now += c.retryAfter;
        c.tick(now);
    }
    TEST_ASSERT_EQUAL(CONTROL_UNSUPPORTED, c.status);
    TEST_ASSERT_EQUAL(CONTROL_CHECK_INTERVAL_MS, c.retryAfter);
}

void test_applies_then_saves()
{
    CurveControl c = fresh();
    c.identify(1000);
    c.changed = false;
    c.request(50);
    c.tick(2000);
    // both points of the curve in RAM at once, nothing in the memory yet
    TEST_ASSERT_EQUAL(2, unit.ramWrites);
    TEST_ASSERT_EQUAL(50 << 8, unit.word(0x187A));
    TEST_ASSERT_EQUAL(50 << 8, unit.word(0x18B8));
    TEST_ASSERT_EQUAL(0, unit.memoryWrites);
    TEST_ASSERT_EQUAL(50, c.target);
    TEST_ASSERT_EQUAL(50, c.targetLo);
    TEST_ASSERT_EQUAL(50, c.applied);
    TEST_ASSERT_TRUE(c.changed);
    TEST_ASSERT_EQUAL(-1, (int)c.wanted); // taken by the tick
    TEST_ASSERT_EQUAL(50, c.pendingA);     // and still pending its save
    c.tick(2000 + CONTROL_SAVE_DELAY_MS - 1);
    TEST_ASSERT_EQUAL(0, unit.memoryWrites);
    c.tick(2000 + CONTROL_SAVE_DELAY_MS);
    TEST_ASSERT_EQUAL(2, unit.memoryWrites);
    TEST_ASSERT_EQUAL((50 - 35) << 2 | 0x01, unit.memory[366]); // flag bits kept
    TEST_ASSERT_EQUAL((50 - 45) << 2 | 0x03, unit.memory[367]);
    TEST_ASSERT_EQUAL(50, c.saved);
    TEST_ASSERT_EQUAL(-1, c.pendingA);
    TEST_ASSERT_EQUAL(2, unit.ramWrites); // not written again
    TEST_ASSERT_EQUAL(0, unit.badWrites);
}

void test_reads_the_effective_target_after_a_write()
{
    CurveControl c = fresh();
    c.identify(1000);
    c.request(55);
    c.tick(2000);
    TEST_ASSERT_EQUAL(48, c.effective); // the board has not recomputed yet
    unit.setWord(0x1306, 51 << 8); // capped by the ceiling
    c.changed = false;
    c.tick(2000 + CONTROL_READ_AFTER_WRITE_MS - 1000);
    TEST_ASSERT_EQUAL(48, c.effective);
    c.tick(2000 + CONTROL_READ_AFTER_WRITE_MS);
    TEST_ASSERT_EQUAL(51, c.effective);
    TEST_ASSERT_EQUAL(51, c.ceiling);
    TEST_ASSERT_TRUE(c.changed);
}

void test_saves_at_most_every_five_minutes()
{
    CurveControl c = fresh();
    c.identify(1000);
    c.request(50);
    c.tick(2000);
    c.tick(2000 + CONTROL_SAVE_DELAY_MS);
    TEST_ASSERT_EQUAL(50, c.saved);
    unsigned long t = 2000 + CONTROL_SAVE_DELAY_MS + 1000;
    c.request(51);
    c.tick(t);
    TEST_ASSERT_EQUAL(51 << 8, unit.word(0x187A)); // applied at once
    c.tick(t + CONTROL_SAVE_DELAY_MS);
    TEST_ASSERT_EQUAL(50, c.saved); // not saved yet: too soon after the last save
    TEST_ASSERT_EQUAL(2, unit.memoryWrites);
    c.tick(2000 + CONTROL_SAVE_DELAY_MS + CONTROL_SAVE_INTERVAL_MS);
    TEST_ASSERT_EQUAL(51, c.saved);
    TEST_ASSERT_EQUAL(4, unit.memoryWrites);
}

void test_clamps_to_the_limits_of_the_unit()
{
    CurveControl c = fresh();
    c.identify(1000);
    c.request(70);
    c.tick(2000);
    TEST_ASSERT_EQUAL(55, c.target);
    TEST_ASSERT_EQUAL(55 << 8, unit.word(0x187A));
    c.request(20);
    c.tick(3000);
    TEST_ASSERT_EQUAL(45, c.target);
}

void test_a_value_already_saved_is_not_written_again()
{
    unit.memory[366] = (uint8_t)((50 - 35) << 2 | 0x01);
    unit.memory[367] = (uint8_t)((50 - 45) << 2 | 0x03);
    unit.setWord(0x187A, 50 << 8);
    unit.setWord(0x18B8, 50 << 8);
    CurveControl c = fresh();
    c.identify(1000);
    TEST_ASSERT_EQUAL(50, c.saved);
    c.request(50);
    c.tick(2000);
    c.tick(2000 + CONTROL_SAVE_DELAY_MS);
    TEST_ASSERT_EQUAL(0, unit.ramWrites);
    TEST_ASSERT_EQUAL(0, unit.memoryWrites);
    TEST_ASSERT_EQUAL(-1, (int)c.wanted);
}

void test_stops_when_the_interface_leaves_the_curve_mode()
{
    CurveControl c = fresh();
    c.identify(1000);
    unit.memory[278] = 0x00; // changed on the interface meanwhile
    c.request(50);
    c.tick(2000);
    TEST_ASSERT_EQUAL(0, unit.ramWrites);
    TEST_ASSERT_EQUAL(CONTROL_NOT_CURVE_MODE, c.status);
    TEST_ASSERT_EQUAL(-1, (int)c.wanted);
}

void test_reads_back_a_change_made_on_the_interface()
{
    CurveControl c = fresh();
    c.identify(1000);
    c.changed = false;
    unit.setWord(0x187A, 53 << 8);
    unit.setWord(0x18B8, 53 << 8);
    c.tick(1000 + CONTROL_READ_INTERVAL_MS);
    TEST_ASSERT_EQUAL(53, c.target);
    TEST_ASSERT_EQUAL(53, c.targetLo);
    TEST_ASSERT_TRUE(c.changed);
}

void test_leaving_water_identifies_with_its_own_curve()
{
    CurveControl c = fresh(CONTROL_LWT);
    TEST_ASSERT_TRUE(c.identify(1000));
    TEST_ASSERT_EQUAL(29, c.minTarget);
    TEST_ASSERT_EQUAL(45, c.maxTarget);
    TEST_ASSERT_EQUAL(36, c.target);   // high outdoor temperature point
    TEST_ASSERT_EQUAL(40, c.targetLo); // low outdoor temperature point
    TEST_ASSERT_EQUAL(37, c.effective);
    TEST_ASSERT_EQUAL(-1, c.ceiling); // none for the leaving water
    TEST_ASSERT_EQUAL(-1, c.saved);
    // the zone is not weather dependent: refused
    unit.memory[374] = 0x00;
    TEST_ASSERT_FALSE(c.identify(2000));
    TEST_ASSERT_EQUAL(CONTROL_NOT_CURVE_MODE, c.status);
}

void test_leaving_water_writes_its_own_words_and_bytes()
{
    CurveControl c = fresh(CONTROL_LWT);
    c.identify(1000);
    c.request(38);
    c.tick(2000);
    TEST_ASSERT_EQUAL(38 << 8, unit.word(0x18BA));
    TEST_ASSERT_EQUAL(38 << 8, unit.word(0x187C));
    TEST_ASSERT_EQUAL(48 << 8, unit.word(0x187A)); // the hot water curve untouched
    c.tick(2000 + CONTROL_SAVE_DELAY_MS);
    TEST_ASSERT_EQUAL((38 - 29) << 2 | 0x03, unit.memory[372]);
    TEST_ASSERT_EQUAL((38 - 29) << 2 | 0x03, unit.memory[373]);
    TEST_ASSERT_EQUAL(38, c.saved);
    TEST_ASSERT_EQUAL(0, unit.badWrites);
    c.request(60); // above the unit's own limit for the curve
    c.tick(3000 + CONTROL_SAVE_DELAY_MS);
    TEST_ASSERT_EQUAL(45, c.target);
}

// Every profile but the first (the one reset() builds): the same unit on that board writes that board's words
// and the same memory bytes, and nothing at the first board's addresses.
void test_every_other_software_writes_its_own_addresses()
{
    TEST_ASSERT_GREATER_THAN(1, CONTROL_PROFILE_COUNT);
    for (size_t i = 1; i < CONTROL_PROFILE_COUNT; i++)
    {
        const ControlProfile &p = CONTROL_PROFILES[i];
        if (p.dhw.ramA == 0)
            continue; // the meter and the counters only
        unit.reset();
        unit.board(p);
        CurveControl c = fresh();
        TEST_ASSERT_TRUE_MESSAGE(c.identify(1000), p.softwareId);
        TEST_ASSERT_EQUAL_STRING(p.softwareId, c.softwareId);
        TEST_ASSERT_EQUAL(45, c.minTarget);
        TEST_ASSERT_EQUAL(55, c.maxTarget);
        TEST_ASSERT_EQUAL(48, c.target);
        TEST_ASSERT_EQUAL(52, c.targetLo);
        TEST_ASSERT_EQUAL(48, c.effective);
        TEST_ASSERT_EQUAL(p.dhw.ramCeiling ? 51 : -1, c.ceiling); // not placed on 9051: none shown
        c.request(50);
        c.tick(2000);
        TEST_ASSERT_EQUAL_MESSAGE(50 << 8, unit.word(p.dhw.ramA), p.softwareId);
        TEST_ASSERT_EQUAL(50 << 8, unit.word(p.dhw.ramB));
        TEST_ASSERT_EQUAL(0, unit.word(CONTROL_PROFILES[0].dhw.ramA)); // nothing at the first board's addresses
        c.tick(2000 + CONTROL_SAVE_DELAY_MS);
        TEST_ASSERT_EQUAL((50 - 35) << 2 | 0x01, unit.memory[366]); // the same memory bytes as the first board
        TEST_ASSERT_EQUAL((50 - 45) << 2 | 0x03, unit.memory[367]);
        TEST_ASSERT_EQUAL(50, c.saved);

        CurveControl l = fresh(CONTROL_LWT);
        TEST_ASSERT_TRUE_MESSAGE(l.identify(1000), p.softwareId);
        TEST_ASSERT_EQUAL(29, l.minTarget);
        TEST_ASSERT_EQUAL(45, l.maxTarget);
        TEST_ASSERT_EQUAL(36, l.target);
        TEST_ASSERT_EQUAL(40, l.targetLo);
        TEST_ASSERT_EQUAL(37, l.effective);
        TEST_ASSERT_EQUAL(-1, l.ceiling);
        l.request(38);
        l.tick(2000);
        TEST_ASSERT_EQUAL_MESSAGE(38 << 8, unit.word(p.lwt.ramB), p.softwareId);
        TEST_ASSERT_EQUAL(38 << 8, unit.word(p.lwt.ramA));
        TEST_ASSERT_EQUAL(50 << 8, unit.word(p.dhw.ramA)); // the hot water curve untouched
        TEST_ASSERT_EQUAL_MESSAGE(0, unit.badWrites, p.softwareId);
    }
}

// The curve found before the first write is remembered, and a restore puts it back at once, both points, in the RAM
// and in the memory (no 30 s wait), then forgets it.
void test_restores_the_original_curve()
{
    CurveControl c = fresh();
    TEST_ASSERT_TRUE(c.identify(1000));
    TEST_ASSERT_EQUAL(-1, c.origA);
    c.requestRestore(); // nothing known yet: nothing happens
    c.tick(1500);
    TEST_ASSERT_EQUAL(0, unit.ramWrites);
    c.request(50);
    c.tick(2000);
    TEST_ASSERT_EQUAL(48, c.origA); // the curve as it was: 48 at high, 52 at low outdoor temperature
    TEST_ASSERT_EQUAL(52, c.origB);
    TEST_ASSERT_TRUE(c.origChanged);
    c.origChanged = false;
    c.request(51); // a second request keeps the original
    c.tick(3000);
    TEST_ASSERT_EQUAL(48, c.origA);
    TEST_ASSERT_FALSE(c.origChanged);
    c.tick(3000 + CONTROL_SAVE_DELAY_MS); // saved flat at 51
    TEST_ASSERT_EQUAL(51, c.saved);
    unsigned long t = 3000 + CONTROL_SAVE_DELAY_MS + CONTROL_SAVE_INTERVAL_MS;
    int writes = unit.memoryWrites;
    c.requestRestore();
    c.tick(t);
    TEST_ASSERT_EQUAL(48 << 8, unit.word(0x187A));
    TEST_ASSERT_EQUAL(52 << 8, unit.word(0x18B8));
    TEST_ASSERT_EQUAL(writes + 2, unit.memoryWrites); // the memory right away
    TEST_ASSERT_EQUAL((48 - 35) << 2 | 0x01, unit.memory[366]);
    TEST_ASSERT_EQUAL((52 - 45) << 2 | 0x03, unit.memory[367]);
    TEST_ASSERT_EQUAL(48, c.target);
    TEST_ASSERT_EQUAL(52, c.targetLo);
    TEST_ASSERT_EQUAL(-1, c.saved); // the points differ again
    TEST_ASSERT_EQUAL(-1, c.origA); // forgotten: the unit has its curve
    TEST_ASSERT_TRUE(c.origChanged);
    TEST_ASSERT_FALSE(c.restoring);
    TEST_ASSERT_EQUAL(0, unit.badWrites);
}

// A restore waits for the memory's 5 minute interval, but the RAM is written at once; the original given by
// the caller (from the saved configuration) is used like one captured here.
void test_restore_from_the_saved_original_keeps_the_memory_interval()
{
    CurveControl c = fresh();
    TEST_ASSERT_TRUE(c.identify(1000));
    c.request(50);
    c.tick(2000);
    c.tick(2000 + CONTROL_SAVE_DELAY_MS); // memory written now
    TEST_ASSERT_EQUAL(50, c.saved);
    c.setOriginal(46, 54); // as the caller would after a restart
    int writes = unit.memoryWrites;
    c.requestRestore();
    c.tick(3000 + CONTROL_SAVE_DELAY_MS);
    TEST_ASSERT_EQUAL(46 << 8, unit.word(0x187A));
    TEST_ASSERT_EQUAL(54 << 8, unit.word(0x18B8));
    TEST_ASSERT_EQUAL(writes, unit.memoryWrites); // too soon for the memory
    TEST_ASSERT_TRUE(c.restoring);
    TEST_ASSERT_EQUAL(46, c.origA);
    c.tick(2000 + CONTROL_SAVE_DELAY_MS + CONTROL_SAVE_INTERVAL_MS);
    TEST_ASSERT_EQUAL(writes + 2, unit.memoryWrites);
    TEST_ASSERT_EQUAL((46 - 35) << 2 | 0x01, unit.memory[366]);
    TEST_ASSERT_EQUAL((54 - 45) << 2 | 0x03, unit.memory[367]);
    TEST_ASSERT_FALSE(c.restoring);
    TEST_ASSERT_EQUAL(-1, c.origA);
    TEST_ASSERT_EQUAL(0, unit.badWrites);
}

// RAM only: the target is written in the RAM and never in the board's memory, however long it stays
void test_ram_only_never_writes_the_memory()
{
    CurveControl c = fresh();
    c.ramOnly = true;
    TEST_ASSERT_TRUE(c.identify(1000));
    c.request(50);
    c.tick(2000);
    TEST_ASSERT_EQUAL(50 << 8, unit.word(0x187A));
    TEST_ASSERT_EQUAL(50 << 8, unit.word(0x18B8));
    TEST_ASSERT_EQUAL(-1, (int)c.wanted); // done at once: nothing waits for a save
    TEST_ASSERT_EQUAL(50, c.held);
    c.request(53);
    c.tick(3000);
    c.tick(3000 + CONTROL_SAVE_DELAY_MS + CONTROL_SAVE_INTERVAL_MS);
    TEST_ASSERT_EQUAL(53 << 8, unit.word(0x187A));
    TEST_ASSERT_EQUAL(53, c.held);
    TEST_ASSERT_EQUAL(0, unit.memoryWrites);
    TEST_ASSERT_EQUAL((48 - 35) << 2 | 0x01, unit.memory[366]); // the unit's own curve, untouched
    TEST_ASSERT_EQUAL((52 - 45) << 2 | 0x03, unit.memory[367]);
    TEST_ASSERT_EQUAL(48, c.origA);
    TEST_ASSERT_EQUAL(0, unit.badWrites);
}

// A restart of the heat pump reloads its curve from the memory: the held target is written again at the next
// read-back, without capturing the reloaded curve as a new original
void test_ram_only_writes_the_target_again_after_the_unit_restarts()
{
    CurveControl c = fresh(CONTROL_LWT);
    c.ramOnly = true;
    TEST_ASSERT_TRUE(c.identify(1000));
    c.request(38);
    c.tick(2000);
    TEST_ASSERT_EQUAL(38 << 8, unit.word(0x187C));
    TEST_ASSERT_EQUAL(38 << 8, unit.word(0x18BA));
    c.origChanged = false;
    unit.setWord(0x187C, 36 << 8); // the unit restarted: its curve from the memory
    unit.setWord(0x18BA, 40 << 8);
    int writes = unit.ramWrites;
    c.tick(2000 + CONTROL_READ_INTERVAL_MS - 1);
    TEST_ASSERT_EQUAL(writes, unit.ramWrites); // not read back yet
    c.tick(2000 + CONTROL_READ_INTERVAL_MS);   // read back: the target is gone
    c.tick(2000 + CONTROL_READ_INTERVAL_MS + 10);
    TEST_ASSERT_EQUAL(38 << 8, unit.word(0x187C));
    TEST_ASSERT_EQUAL(38 << 8, unit.word(0x18BA));
    TEST_ASSERT_EQUAL(writes + 2, unit.ramWrites);
    TEST_ASSERT_EQUAL(36, c.origA); // still the curve from before the first write
    TEST_ASSERT_EQUAL(40, c.origB);
    TEST_ASSERT_FALSE(c.origChanged);
    TEST_ASSERT_EQUAL(0, unit.memoryWrites);
    TEST_ASSERT_EQUAL(0, unit.badWrites);
}

// A restore puts the curve back in the RAM; the memory still holds it, so it is not written, and the hold ends
void test_ram_only_restore_releases_without_writing_the_memory()
{
    CurveControl c = fresh();
    c.ramOnly = true;
    TEST_ASSERT_TRUE(c.identify(1000));
    c.request(50);
    c.tick(2000);
    c.requestRestore();
    c.tick(3000);
    TEST_ASSERT_EQUAL(48 << 8, unit.word(0x187A));
    TEST_ASSERT_EQUAL(52 << 8, unit.word(0x18B8));
    TEST_ASSERT_EQUAL(-1, c.held);
    TEST_ASSERT_EQUAL(-1, c.origA);
    TEST_ASSERT_FALSE(c.restoring);
    int writes = unit.ramWrites;
    c.tick(3000 + CONTROL_READ_INTERVAL_MS); // read back, nothing held: nothing written
    c.tick(3000 + CONTROL_READ_INTERVAL_MS + 10);
    TEST_ASSERT_EQUAL(writes, unit.ramWrites);
    TEST_ASSERT_EQUAL(0, unit.memoryWrites);
    TEST_ASSERT_EQUAL(0, unit.badWrites);
}

// A held target nobody sends again for the set time is released: the unit's curve comes back in the RAM, the
// memory is not written. A target sent again, the same value too, starts the count again.
void test_ram_only_hold_ends_when_nobody_refreshes_it()
{
    CurveControl c = fresh();
    c.ramOnly = true;
    c.holdTimeoutMs = 30 * 60000UL;
    TEST_ASSERT_TRUE(c.identify(1000));
    c.request(50);
    c.tick(2000);
    TEST_ASSERT_EQUAL(50, c.held);
    c.tick(2000 + 20 * 60000UL);
    TEST_ASSERT_EQUAL(50, c.held);
    TEST_ASSERT_FALSE(c.holdExpired);
    c.request(50); // the automation sends the same target again
    c.tick(2000 + 25 * 60000UL);
    c.tick(2000 + 50 * 60000UL); // 25 min after it: still held
    TEST_ASSERT_EQUAL(50, c.held);
    TEST_ASSERT_EQUAL(50 << 8, unit.word(0x187A));
    c.tick(2000 + 55 * 60000UL + 10); // 30 min after it
    TEST_ASSERT_TRUE(c.holdExpired);
    TEST_ASSERT_EQUAL(-1, c.held);
    TEST_ASSERT_EQUAL(48 << 8, unit.word(0x187A));
    TEST_ASSERT_EQUAL(52 << 8, unit.word(0x18B8));
    TEST_ASSERT_EQUAL(-1, c.origA);
    c.holdExpired = false;
    c.tick(2000 + 120 * 60000UL); // nothing held: nothing more happens
    TEST_ASSERT_FALSE(c.holdExpired);
    c.request(49); // Home Assistant is back
    c.tick(2000 + 121 * 60000UL);
    TEST_ASSERT_EQUAL(49, c.held);
    TEST_ASSERT_EQUAL(49 << 8, unit.word(0x187A));
    TEST_ASSERT_EQUAL(0, unit.memoryWrites);
    TEST_ASSERT_EQUAL(0, unit.badWrites);
}

// Without the setting a hold lasts; and a hold kept across a restart of ESPAltherma counts from that start
void test_ram_only_hold_timeout_off_and_after_a_restart()
{
    CurveControl c = fresh();
    c.ramOnly = true;
    TEST_ASSERT_TRUE(c.identify(1000));
    c.request(50);
    c.tick(2000);
    c.tick(2000 + 3 * 24 * 3600000UL);
    TEST_ASSERT_EQUAL(50, c.held); // three days later
    TEST_ASSERT_FALSE(c.holdExpired);
    CurveControl d = fresh(); // ESPAltherma restarted: the caller gives the hold back
    d.ramOnly = true;
    d.holdTimeoutMs = 30 * 60000UL;
    TEST_ASSERT_TRUE(d.identify(1000));
    d.held = 50;
    d.tick(2000);
    d.tick(2000 + 29 * 60000UL);
    TEST_ASSERT_EQUAL(50, d.held);
    d.tick(2000 + 30 * 60000UL);
    TEST_ASSERT_TRUE(d.holdExpired);
    TEST_ASSERT_EQUAL(-1, d.held);
    TEST_ASSERT_EQUAL(48 << 8, unit.word(0x187A)); // no curve recorded by this run: the memory's, never written
    TEST_ASSERT_EQUAL(52 << 8, unit.word(0x18B8));
    TEST_ASSERT_EQUAL(0, unit.memoryWrites);
    TEST_ASSERT_EQUAL(0, unit.badWrites);
}

// With the targets saved in the memory there is no hold: the setting does nothing
void test_hold_timeout_leaves_a_saved_target_alone()
{
    CurveControl c = fresh();
    c.holdTimeoutMs = 30 * 60000UL;
    TEST_ASSERT_TRUE(c.identify(1000));
    c.request(50);
    c.tick(2000);
    c.tick(2000 + CONTROL_SAVE_DELAY_MS);
    c.tick(2000 + 2 * 3600000UL);
    TEST_ASSERT_FALSE(c.holdExpired);
    TEST_ASSERT_EQUAL(50 << 8, unit.word(0x187A));
    TEST_ASSERT_EQUAL(50, c.saved);
    TEST_ASSERT_EQUAL(0, unit.badWrites);
}

// 17014004 keeps the main zone's setpoint mode in bits 3-4 of memory byte 278; the byte the other softwares check
// does not move there (read on an EHVX08S23D9W: 0x0A weather dependent in heating, 0x02 fixed, byte 374 the same)
void test_17014004_takes_the_leaving_water_mode_from_the_setpoint_mode_byte()
{
    const ControlProfile &p = FakeUnit::profileFor("17014004");
    TEST_ASSERT_EQUAL_STRING("17014004", p.softwareId);
    unit.board(p);
    unit.memory[374] = 0x73; // as on that unit: nothing in bits 2-3
    unit.memory[278] = 0x0A; // weather dependent in heating, the tank on a fixed setpoint
    CurveControl c = fresh(CONTROL_LWT);
    TEST_ASSERT_TRUE(c.identify(1000));
    TEST_ASSERT_EQUAL(36, c.target);
    c.request(38);
    c.tick(2000);
    TEST_ASSERT_EQUAL(38 << 8, unit.word(0x1762));
    TEST_ASSERT_EQUAL(38 << 8, unit.word(0x17A0));
    CurveControl h = fresh(CONTROL_DHW);
    TEST_ASSERT_FALSE(h.identify(1000)); // the tank's mode is bit 0 of the same byte
    unit.memory[278] = 0x02; // the main zone on a fixed setpoint
    CurveControl d = fresh(CONTROL_LWT);
    TEST_ASSERT_FALSE(d.identify(1000));
    unit.memory[278] = 0x03;
    CurveControl h2 = fresh(CONTROL_DHW);
    TEST_ASSERT_TRUE(h2.identify(1000));
    TEST_ASSERT_EQUAL(0, unit.badWrites);
}

// 17014002 keeps both setpoint modes where 17014004 does (read on an EHBH08DA9W: 0x0A with the main zone weather
// dependent and the tank fixed, 0x02 with the main zone fixed, 0x0B with the tank weather dependent; 374 stayed 0x77)
void test_17014002_takes_both_modes_from_the_setpoint_mode_byte()
{
    const ControlProfile &p = FakeUnit::profileFor("17014002");
    TEST_ASSERT_EQUAL_STRING("17014002", p.softwareId);
    unit.board(p);
    unit.memory[374] = 0x77;
    unit.memory[278] = 0x0A;
    CurveControl c = fresh(CONTROL_LWT);
    TEST_ASSERT_TRUE(c.identify(1000));
    c.request(38);
    c.tick(2000);
    TEST_ASSERT_EQUAL(38 << 8, unit.word(0x175A));
    TEST_ASSERT_EQUAL(38 << 8, unit.word(0x1798));
    CurveControl h = fresh(CONTROL_DHW);
    TEST_ASSERT_FALSE(h.identify(1000));
    unit.memory[278] = 0x02;
    CurveControl d = fresh(CONTROL_LWT);
    TEST_ASSERT_FALSE(d.identify(1000));
    unit.memory[278] = 0x0B;
    CurveControl h2 = fresh(CONTROL_DHW);
    TEST_ASSERT_TRUE(h2.identify(1000));
    TEST_ASSERT_EQUAL(0, unit.badWrites);
}

// Unticking RAM only saves the held target in the unit's memory, like a fresh request, and ends the hold
void test_ram_only_off_saves_the_held_target()
{
    CurveControl c = fresh();
    c.ramOnly = true;
    TEST_ASSERT_TRUE(c.identify(1000));
    c.request(50);
    c.tick(2000);
    TEST_ASSERT_EQUAL(50, c.held);
    TEST_ASSERT_TRUE(c.heldChanged); // the caller persists it
    c.heldChanged = false;
    c.ramOnly = false;
    c.tick(2500);
    TEST_ASSERT_EQUAL(-1, c.held);
    TEST_ASSERT_TRUE(c.heldChanged);
    TEST_ASSERT_EQUAL(0, unit.memoryWrites); // after the usual delay
    c.tick(2500 + CONTROL_SAVE_DELAY_MS);
    TEST_ASSERT_EQUAL(2, unit.memoryWrites);
    TEST_ASSERT_EQUAL(50, c.saved);
    TEST_ASSERT_EQUAL((50 - 35) << 2 | 0x01, unit.memory[366]);
    TEST_ASSERT_EQUAL((50 - 45) << 2 | 0x03, unit.memory[367]);
    unit.setWord(0x187A, 48 << 8); // a later RAM change is not chased any more
    unit.setWord(0x18B8, 52 << 8);
    int writes = unit.ramWrites;
    c.tick(2500 + CONTROL_SAVE_DELAY_MS + CONTROL_READ_INTERVAL_MS);
    c.tick(2500 + CONTROL_SAVE_DELAY_MS + CONTROL_READ_INTERVAL_MS + 10);
    TEST_ASSERT_EQUAL(writes, unit.ramWrites);
    TEST_ASSERT_EQUAL(0, unit.badWrites);
}

// Leaving the weather-dependent mode ends the hold: back in that mode later, the old target does not return
void test_ram_only_hold_ends_when_the_curve_mode_is_left()
{
    CurveControl c = fresh();
    c.ramOnly = true;
    TEST_ASSERT_TRUE(c.identify(1000));
    c.request(50);
    c.tick(2000);
    TEST_ASSERT_EQUAL(50, c.held);
    unit.memory[278] = 0x00; // absolute setpoint on the interface
    c.tick(1000 + CONTROL_CHECK_INTERVAL_MS);
    TEST_ASSERT_EQUAL(CONTROL_NOT_CURVE_MODE, c.status);
    TEST_ASSERT_EQUAL(-1, c.held);
    unit.memory[278] = 0x01; // weather dependent again, with the unit's curve in RAM
    unit.setWord(0x187A, 48 << 8);
    unit.setWord(0x18B8, 52 << 8);
    int writes = unit.ramWrites;
    c.tick(1000 + 2 * CONTROL_CHECK_INTERVAL_MS);
    TEST_ASSERT_EQUAL(CONTROL_READY, c.status);
    c.tick(1000 + 2 * CONTROL_CHECK_INTERVAL_MS + CONTROL_READ_INTERVAL_MS);
    c.tick(1000 + 2 * CONTROL_CHECK_INTERVAL_MS + CONTROL_READ_INTERVAL_MS + 10);
    TEST_ASSERT_EQUAL(writes, unit.ramWrites);
    TEST_ASSERT_EQUAL(48 << 8, unit.word(0x187A));
}

// No answer is what a restart of the heat pump looks like: the hold survives it and the target comes back
void test_ram_only_hold_survives_a_unit_that_does_not_answer()
{
    CurveControl c = fresh();
    c.ramOnly = true;
    TEST_ASSERT_TRUE(c.identify(1000));
    c.request(50);
    c.tick(2000);
    unit.answer = false;
    c.tick(1000 + CONTROL_CHECK_INTERVAL_MS);
    TEST_ASSERT_EQUAL(CONTROL_NO_ANSWER, c.status);
    TEST_ASSERT_EQUAL(50, c.held);
    unit.answer = true; // back, with its curve from the memory
    unit.setWord(0x187A, 48 << 8);
    unit.setWord(0x18B8, 52 << 8);
    c.tick(1000 + 2 * CONTROL_CHECK_INTERVAL_MS);
    TEST_ASSERT_EQUAL(CONTROL_READY, c.status);
    c.tick(1000 + 2 * CONTROL_CHECK_INTERVAL_MS + 10); // the lost target is seen
    c.tick(1000 + 2 * CONTROL_CHECK_INTERVAL_MS + 20); // and written again
    TEST_ASSERT_EQUAL(50 << 8, unit.word(0x187A));
    TEST_ASSERT_EQUAL(50 << 8, unit.word(0x18B8));
    TEST_ASSERT_EQUAL(0, unit.memoryWrites);
}

// Another hydro board software (a board replaced, a firmware update): the held target belonged to the old one
void test_ram_only_hold_ends_with_another_software()
{
    CurveControl c = fresh();
    c.ramOnly = true;
    TEST_ASSERT_TRUE(c.identify(1000));
    c.request(50);
    c.tick(2000);
    unit.board(FakeUnit::profileFor("20002203"));
    c.tick(1000 + CONTROL_CHECK_INTERVAL_MS);
    TEST_ASSERT_EQUAL_STRING("20002203", c.softwareId);
    TEST_ASSERT_EQUAL(-1, c.held);
    TEST_ASSERT_TRUE(c.heldChanged);
}

// A hold given back by the caller after an ESP restart is written again when the unit lost it
void test_ram_only_hold_from_the_saved_configuration()
{
    CurveControl c = fresh();
    c.ramOnly = true;
    TEST_ASSERT_TRUE(c.identify(1000));
    c.held = 50; // as the caller does from the configuration
    c.tick(1000 + CONTROL_READ_INTERVAL_MS);
    c.tick(1000 + CONTROL_READ_INTERVAL_MS + 10);
    TEST_ASSERT_EQUAL(50 << 8, unit.word(0x187A));
    TEST_ASSERT_EQUAL(50 << 8, unit.word(0x18B8));
    TEST_ASSERT_EQUAL(0, unit.memoryWrites);
    TEST_ASSERT_EQUAL(0, unit.badWrites);
}

// A held target outside the unit's limits (narrowed since, or a hand-edited configuration) is written clamped,
// and the hold follows the clamped value
void test_ram_only_hold_is_written_within_the_limits()
{
    CurveControl c = fresh();
    c.ramOnly = true;
    TEST_ASSERT_TRUE(c.identify(1000)); // hot water: 45..55
    c.held = 60;
    c.tick(1000 + CONTROL_READ_INTERVAL_MS);
    c.tick(1000 + CONTROL_READ_INTERVAL_MS + 10);
    TEST_ASSERT_EQUAL(55 << 8, unit.word(0x187A));
    TEST_ASSERT_EQUAL(55 << 8, unit.word(0x18B8));
    TEST_ASSERT_EQUAL(55, c.held);
    TEST_ASSERT_TRUE(c.heldChanged); // the caller saves the clamped value
    int writes = unit.ramWrites;
    c.tick(1000 + 2 * CONTROL_READ_INTERVAL_MS + 10); // read back: the RAM holds it, nothing more to write
    c.tick(1000 + 2 * CONTROL_READ_INTERVAL_MS + 20);
    TEST_ASSERT_EQUAL(writes, unit.ramWrites);
    TEST_ASSERT_EQUAL(0, unit.memoryWrites);
    TEST_ASSERT_EQUAL(0, unit.badWrites);
}

// RAM only: the leaving water range is the cold point's ([9-01]..[9-00], 29..55 here) instead of the mild point's
// 45, a rule of the interface for that setting which the memory never gets; the hot water range is unchanged.
// Unticking the box saves the held target within the memory's range.
void test_ram_only_opens_the_leaving_water_range_to_the_units_own()
{
    CurveControl c = fresh(CONTROL_LWT);
    TEST_ASSERT_TRUE(c.identify(1000));
    TEST_ASSERT_EQUAL(45, c.maxTarget);
    c.setRamOnly(true, 1500);
    TEST_ASSERT_EQUAL(29, c.minTarget);
    TEST_ASSERT_EQUAL(55, c.maxTarget);
    TEST_ASSERT_TRUE(c.changed);
    c.request(50);
    c.tick(2000);
    TEST_ASSERT_EQUAL(50 << 8, unit.word(0x187C));
    TEST_ASSERT_EQUAL(50 << 8, unit.word(0x18BA));
    TEST_ASSERT_EQUAL(50, c.held);
    TEST_ASSERT_EQUAL(0, unit.memoryWrites);
    c.setRamOnly(false, 3000); // back to the intersection: the held 50 is saved as 45
    TEST_ASSERT_EQUAL(45, c.maxTarget);
    c.tick(3100);
    c.tick(3100 + CONTROL_SAVE_DELAY_MS);
    TEST_ASSERT_EQUAL(-1, c.held);
    TEST_ASSERT_EQUAL(45 << 8, unit.word(0x187C));
    TEST_ASSERT_EQUAL(45 << 8, unit.word(0x18BA));
    TEST_ASSERT_EQUAL(45, c.saved);
    TEST_ASSERT_EQUAL(0, unit.badWrites);
    CurveControl d = fresh();
    d.ramOnly = true;
    TEST_ASSERT_TRUE(d.identify(1000)); // hot water: unchanged
    TEST_ASSERT_EQUAL(45, d.minTarget);
    TEST_ASSERT_EQUAL(55, d.maxTarget);
}

// The cooling curve and the additional zone's curve of 20002203 (doc/memory-20002203.md), as read on an EHBX08EF6V:
// cooling 17 at the high outdoor temperature and 20 at the low one ([9-03]..[9-02] 17..22), its target in the
// leaving water's word; the additional zone 35 / 50 (20..45 and 20..55), its target in a word of its own
static const ControlProfile &coolingUnit()
{
    const ControlProfile &p = FakeUnit::profileFor("20002203");
    unit.board(p);
    const uint8_t cooling[5] = {0xFF, 0x00, 6, 17, 8}, mild[5] = {0x00, 0x00, 26, 20, 8}, cold[5] = {0xFF, 0x00, 36, 20, 8};
    memcpy(unit.ram + p.cool.slotA, cooling, 5);
    memcpy(unit.ram + p.cool.slotB, cooling, 5);
    memcpy(unit.ram + p.add.slotA, mild, 5);
    memcpy(unit.ram + p.add.slotB, cold, 5);
    unit.setWord(p.cool.ramA, 17 << 8);
    unit.setWord(p.cool.ramB, 20 << 8);
    unit.setWord(p.cool.ramEffective, 22 << 8);
    unit.setWord(p.add.ramA, 35 << 8);
    unit.setWord(p.add.ramB, 50 << 8);
    unit.setWord(p.add.ramEffective, 35 << 8);
    unit.memory[378] = (uint8_t)((17 - 17) << 2 | 0x03);
    unit.memory[377] = (uint8_t)((20 - 17) << 2 | 0x03);
    unit.memory[358] = (uint8_t)((35 - 20) << 2 | 0x03);
    unit.memory[359] = (uint8_t)((50 - 20) << 2 | 0x03);
    return p;
}

void test_cooling_target_writes_its_own_curve_on_20002203()
{
    const ControlProfile &p = coolingUnit();
    CurveControl c = fresh(CONTROL_COOL);
    TEST_ASSERT_TRUE(c.identify(1000));
    TEST_ASSERT_EQUAL(17, c.minTarget);
    TEST_ASSERT_EQUAL(22, c.maxTarget);
    TEST_ASSERT_EQUAL(17, c.target);   // high outdoor temperature point, [1-09]
    TEST_ASSERT_EQUAL(20, c.targetLo); // low outdoor temperature point, [1-08]
    TEST_ASSERT_EQUAL(22, c.effective);
    c.request(19);
    c.tick(2000);
    TEST_ASSERT_EQUAL(19 << 8, unit.word(p.cool.ramA));
    TEST_ASSERT_EQUAL(19 << 8, unit.word(p.cool.ramB));
    TEST_ASSERT_EQUAL(48 << 8, unit.word(p.dhw.ramA)); // the other curves untouched
    TEST_ASSERT_EQUAL(36 << 8, unit.word(p.lwt.ramA));
    c.tick(2000 + CONTROL_SAVE_DELAY_MS);
    TEST_ASSERT_EQUAL((19 - 17) << 2 | 0x03, unit.memory[377]);
    TEST_ASSERT_EQUAL((19 - 17) << 2 | 0x03, unit.memory[378]);
    TEST_ASSERT_EQUAL(19, c.saved);
    TEST_ASSERT_EQUAL(0, unit.badWrites);
    // the main zone not weather dependent: refused, as the leaving water target
    unit.memory[374] = 0x00;
    TEST_ASSERT_FALSE(c.identify(3000 + CONTROL_SAVE_DELAY_MS));
    TEST_ASSERT_EQUAL(CONTROL_NOT_CURVE_MODE, c.status);
}

void test_additional_zone_target_writes_its_own_curve_on_20002203()
{
    const ControlProfile &p = coolingUnit();
    unit.memory[374] = 0x00; // its own setpoint mode is not known: the main zone's does not stop it
    CurveControl c = fresh(CONTROL_ADD);
    TEST_ASSERT_TRUE(c.identify(1000));
    TEST_ASSERT_EQUAL(20, c.minTarget);
    TEST_ASSERT_EQUAL(45, c.maxTarget); // the mild point's record, as for the main zone
    TEST_ASSERT_EQUAL(35, c.target);    // [0-00]
    TEST_ASSERT_EQUAL(50, c.targetLo);  // [0-01]
    TEST_ASSERT_EQUAL(35, c.effective);
    c.setRamOnly(true, 1500); // RAM only: the cold point's range, up to [9-06]
    TEST_ASSERT_EQUAL(55, c.maxTarget);
    c.request(48);
    c.tick(2000);
    TEST_ASSERT_EQUAL(48 << 8, unit.word(p.add.ramA));
    TEST_ASSERT_EQUAL(48 << 8, unit.word(p.add.ramB));
    TEST_ASSERT_EQUAL(48, c.held);
    TEST_ASSERT_EQUAL(0, unit.memoryWrites);
    c.requestRestore();
    c.tick(3000);
    TEST_ASSERT_EQUAL(35 << 8, unit.word(p.add.ramA));
    TEST_ASSERT_EQUAL(50 << 8, unit.word(p.add.ramB));
    TEST_ASSERT_EQUAL(0, unit.memoryWrites);
    TEST_ASSERT_EQUAL(0, unit.badWrites);
}

void test_cooling_and_additional_zone_only_where_mapped()
{
    const ControlKind kinds[] = {CONTROL_COOL, CONTROL_ADD};
    for (ControlKind kind : kinds)
    {
        CurveControl c = fresh(kind); // the default board, 18002904
        TEST_ASSERT_FALSE(c.identify(1000));
        TEST_ASSERT_EQUAL(CONTROL_UNSUPPORTED, c.status);
        c.request(20);
        c.tick(2000);
    }
    TEST_ASSERT_EQUAL(0, unit.ramWrites + unit.memoryWrites);
    // Only where an owner read the addresses on a unit: 20002203 for both, 20017704 for cooling (#719)
    for (size_t i = 0; i < CONTROL_PROFILE_COUNT; i++)
    {
        const ControlProfile &p = CONTROL_PROFILES[i];
        const bool first = strcmp(p.softwareId, "20002203") == 0;
        TEST_ASSERT_TRUE_MESSAGE(first || strcmp(p.softwareId, "20017704") == 0 || p.cool.ramA == 0, p.softwareId);
        TEST_ASSERT_TRUE_MESSAGE(first || p.add.ramA == 0, p.softwareId);
    }
    TEST_ASSERT_NOT_EQUAL(0, FakeUnit::profileFor("20002203").cool.ramA);
    TEST_ASSERT_NOT_EQUAL(0, FakeUnit::profileFor("20002203").add.ramA);
}

// A second request that arrives while the first one is being written is applied at the next tick
void test_request_arriving_during_a_tick_is_kept()
{
    CurveControl c = fresh();
    TEST_ASSERT_TRUE(c.identify(1000));
    c.request(50);
    c.tick(2000);
    TEST_ASSERT_EQUAL(-1, (int)c.wanted); // taken by the tick
    c.request(53);                         // as if it had arrived while the tick was writing
    c.tick(2100);
    TEST_ASSERT_EQUAL(53 << 8, unit.word(0x187A));
    c.tick(2100 + CONTROL_SAVE_DELAY_MS + CONTROL_SAVE_INTERVAL_MS);
    TEST_ASSERT_EQUAL(53, c.saved);
    TEST_ASSERT_EQUAL(0, unit.badWrites);
}

// One lost frame is asked for again: the control stays ready
void test_one_lost_reply_is_asked_again()
{
    CurveControl c = fresh();
    unit.loseReplies = 1;
    TEST_ASSERT_TRUE(c.identify(1000));
    TEST_ASSERT_EQUAL_STRING("18002904", c.softwareId);
    unit.loseReplies = 1;
    c.request(50);
    c.tick(2000);
    TEST_ASSERT_EQUAL(50 << 8, unit.word(0x187A));
    TEST_ASSERT_EQUAL(50 << 8, unit.word(0x18B8));
    TEST_ASSERT_EQUAL(CONTROL_READY, c.status);
    TEST_ASSERT_EQUAL(0, unit.badWrites);
}

// A unit that has the 'L' command is not read through registry 0x60 when its 'L' reply is lost: it answers
// that registry too, and looked like another board (the hold dropped, the control "unsupported")
void test_lost_software_reply_does_not_make_another_board_of_the_unit()
{
    unit.reg60[15] = 0x82;
    unit.reg60[14] = 0x94; // what a recent unit has there
    CurveControl c = fresh();
    c.ramOnly = true;
    TEST_ASSERT_TRUE(c.identify(1000));
    c.request(47);
    c.tick(2000);
    TEST_ASSERT_EQUAL(47, c.held);
    unit.loseReplies = 2; // 'L' and its second try
    TEST_ASSERT_FALSE(c.identify(3000));
    TEST_ASSERT_EQUAL(CONTROL_NO_ANSWER, c.status);
    TEST_ASSERT_EQUAL_STRING("18002904", c.softwareId);
    TEST_ASSERT_EQUAL(47, c.held);
    TEST_ASSERT_TRUE(c.identify(4000));
    TEST_ASSERT_EQUAL(47, c.held);

    // the first identification of all can still go to the registry; the next one corrects it without dropping a hold
    CurveControl f = fresh();
    f.ramOnly = true;
    unit.loseReplies = 2;
    TEST_ASSERT_FALSE(f.identify(1000));
    TEST_ASSERT_EQUAL_STRING("8294", f.softwareId);
    TEST_ASSERT_EQUAL(CONTROL_UNSUPPORTED, f.status);
    f.setHeld(47); // kept by the caller from before
    TEST_ASSERT_TRUE(f.identify(2000));
    TEST_ASSERT_EQUAL_STRING("18002904", f.softwareId);
    TEST_ASSERT_EQUAL(47, f.held);
}

// The unit's curve is recorded before the first write. The second point's write fails: the curve recorded is the
// unit's own, not the half-written one, and the restore puts it back
void test_original_curve_is_recorded_before_a_write_that_fails_halfway()
{
    CurveControl c = fresh();
    TEST_ASSERT_TRUE(c.identify(1000));
    unit.loseRamWrite = 1; // the first point goes in, the second is lost twice
    c.request(50);
    c.tick(2000);
    TEST_ASSERT_EQUAL(50 << 8, unit.word(0x187A));
    TEST_ASSERT_EQUAL(52 << 8, unit.word(0x18B8)); // half written
    TEST_ASSERT_EQUAL(48, c.origA);
    TEST_ASSERT_EQUAL(52, c.origB);
    TEST_ASSERT_TRUE(c.origChanged);
    c.request(50); // asked again: what is recorded does not move
    c.tick(3000);
    TEST_ASSERT_EQUAL(50 << 8, unit.word(0x18B8));
    TEST_ASSERT_EQUAL(48, c.origA);
    TEST_ASSERT_EQUAL(52, c.origB);
    c.requestRestore();
    c.tick(4000);
    TEST_ASSERT_EQUAL(48 << 8, unit.word(0x187A));
    TEST_ASSERT_EQUAL(52 << 8, unit.word(0x18B8));
    TEST_ASSERT_EQUAL(0, unit.badWrites);
}

// The RAM holds a flat curve left by an earlier hold the board no longer knows of (its settings were erased): the
// curve recorded is the one of the unit's memory. A RAM not loaded yet (zeros) and a memory that does not
// answer: nothing is recorded
void test_original_curve_comes_from_the_units_memory()
{
    unit.setWord(0x187A, 50 << 8);
    unit.setWord(0x18B8, 50 << 8);
    CurveControl c = fresh();
    c.ramOnly = true;
    TEST_ASSERT_TRUE(c.identify(1000));
    c.request(47);
    c.tick(2000);
    TEST_ASSERT_EQUAL(48, c.origA);
    TEST_ASSERT_EQUAL(52, c.origB);
    c.requestRestore();
    c.tick(3000);
    TEST_ASSERT_EQUAL(48 << 8, unit.word(0x187A));
    TEST_ASSERT_EQUAL(52 << 8, unit.word(0x18B8));
    TEST_ASSERT_EQUAL(0, unit.memoryWrites);

    CurveControl z = fresh();
    z.minA = 35; z.maxA = 55; z.minB = 45; z.maxB = 55;
    z.target = z.targetLo = 0;
    z.savedA = z.savedB = -1;
    TEST_ASSERT_FALSE(z.curveInRange(z.target, z.targetLo));
    TEST_ASSERT_TRUE(z.curveInRange(48, 52));
    TEST_ASSERT_FALSE(z.curveInRange(48, 44));
}

// A curve kept from before that this unit cannot hold is forgotten at the restore, and nothing is written
void test_restore_of_a_curve_out_of_range_writes_nothing()
{
    CurveControl c = fresh();
    TEST_ASSERT_TRUE(c.identify(1000));
    c.setOriginal(0, 0);
    c.requestRestore();
    c.tick(2000);
    TEST_ASSERT_EQUAL(0, unit.ramWrites + unit.memoryWrites);
    TEST_ASSERT_EQUAL(-1, c.origA);
    TEST_ASSERT_TRUE(c.origChanged);
}

// A hold with no curve recorded (the first target was what the RAM already had), then the RAM changed: the
// restore takes the curve of the memory, which this mode never writes
void test_restore_of_a_hold_without_a_recorded_curve_takes_the_memorys()
{
    unit.setWord(0x187A, 50 << 8);
    unit.setWord(0x18B8, 50 << 8);
    CurveControl c = fresh();
    c.ramOnly = true;
    TEST_ASSERT_TRUE(c.identify(1000));
    c.request(50); // already there: nothing written, nothing recorded
    c.tick(2000);
    TEST_ASSERT_EQUAL(50, c.held);
    TEST_ASSERT_EQUAL(-1, c.origA);
    TEST_ASSERT_EQUAL(0, unit.ramWrites);
    c.requestRestore();
    c.tick(3000);
    TEST_ASSERT_EQUAL(48 << 8, unit.word(0x187A));
    TEST_ASSERT_EQUAL(52 << 8, unit.word(0x18B8));
    TEST_ASSERT_EQUAL(-1, c.held);
    TEST_ASSERT_EQUAL(0, unit.memoryWrites);
}

// The option is switched off with a target from here in the unit: its own curve goes back, in the memory too
// when the target was saved there, and only then the control stops
void test_option_switched_off_puts_the_units_curve_back_first()
{
    CurveControl c = fresh();
    TEST_ASSERT_FALSE(c.leaving()); // nothing of ours: stops at once
    TEST_ASSERT_TRUE(c.identify(1000));
    TEST_ASSERT_FALSE(c.leaving());
    c.request(50);
    c.tick(2000);
    c.tick(2000 + CONTROL_SAVE_DELAY_MS); // saved in the memory
    TEST_ASSERT_EQUAL(50, c.saved);
    unsigned long t = 2000 + CONTROL_SAVE_DELAY_MS + CONTROL_SAVE_INTERVAL_MS;
    TEST_ASSERT_TRUE(c.leaving());
    c.tick(t);
    TEST_ASSERT_EQUAL(48 << 8, unit.word(0x187A));
    TEST_ASSERT_EQUAL(52 << 8, unit.word(0x18B8));
    TEST_ASSERT_EQUAL((uint8_t)((48 - 35) << 2 | 0x01), unit.memory[366]);
    TEST_ASSERT_EQUAL((uint8_t)((52 - 45) << 2 | 0x03), unit.memory[367]);
    TEST_ASSERT_FALSE(c.leaving());
    TEST_ASSERT_EQUAL(0, unit.badWrites);

    // a hold, and a unit that does not answer when the option goes off: it waits for the unit
    unit.reset();
    CurveControl h = fresh();
    h.ramOnly = true;
    TEST_ASSERT_TRUE(h.identify(1000));
    h.request(47);
    h.tick(2000);
    unit.answer = false;
    h.identify(3000);
    TEST_ASSERT_EQUAL(CONTROL_NO_ANSWER, h.status);
    TEST_ASSERT_TRUE(h.leaving());
    unit.answer = true;
    TEST_ASSERT_TRUE(h.identify(4000));
    TEST_ASSERT_TRUE(h.leaving());
    h.tick(5000);
    TEST_ASSERT_EQUAL(48 << 8, unit.word(0x187A));
    TEST_ASSERT_EQUAL(-1, h.held);
    TEST_ASSERT_FALSE(h.leaving());
    TEST_ASSERT_EQUAL(0, unit.memoryWrites);
}

// The lower RAM range belongs only to the verified software; persistent targets retain the field-setting range.
void test_dhw_low_range_only_on_verified_software_in_ram_only()
{
    for (size_t i = 0; i < CONTROL_PROFILE_COUNT; ++i)
    {
        const ControlProfile &p = CONTROL_PROFILES[i];
        if (!p.dhw.ramA) continue;
        unit.reset(); unit.board(p);
        CurveControl c = fresh();
        TEST_ASSERT_TRUE(c.identify(1000));
        TEST_ASSERT_EQUAL(45, c.minTarget);
        c.setRamOnly(true, 2000);
        const bool low25 = strcmp(p.softwareId, "20002203") == 0 || strcmp(p.softwareId, "20017704") == 0 ||
                           strcmp(p.softwareId, "17014002") == 0;
        TEST_ASSERT_EQUAL(low25 ? 25 : 45, c.minTarget);
        TEST_ASSERT_EQUAL(55, c.maxTarget);
        TEST_ASSERT_EQUAL(35, c.minA);
        TEST_ASSERT_EQUAL(45, c.minB);
        c.setRamOnly(false, 3000);
        TEST_ASSERT_EQUAL(45, c.minTarget);
        TEST_ASSERT_EQUAL(0, unit.ramWrites + unit.memoryWrites);
    }
}

void test_dhw_low_target_clamps_and_restores_without_persistent_writes()
{
    const ControlProfile &p = FakeUnit::profileFor("20002203");
    unit.board(p);
    CurveControl c = fresh(); c.ramOnly = true;
    TEST_ASSERT_TRUE(c.identify(1000));
    uint8_t a = unit.memory[366], b = unit.memory[367];
    c.request(20); c.tick(2000); // the effective target cannot go below 25 on the tested unit
    TEST_ASSERT_EQUAL(25, c.held);
    TEST_ASSERT_EQUAL(25 << 8, unit.word(p.dhw.ramA));
    TEST_ASSERT_EQUAL(25 << 8, unit.word(p.dhw.ramB));
    c.tick(2000 + CONTROL_SAVE_DELAY_MS);
    c.tick(2000 + CONTROL_SAVE_INTERVAL_MS);
    TEST_ASSERT_EQUAL(0, unit.memoryWrites);
    TEST_ASSERT_EQUAL(a, unit.memory[366]);
    TEST_ASSERT_EQUAL(b, unit.memory[367]);
    TEST_ASSERT_FALSE(c.persist(25, 25)); // below the encoding bases: never wrap into another stored value
    TEST_ASSERT_EQUAL(0, unit.memoryWrites);
    c.requestRestore(); c.tick(3000 + CONTROL_SAVE_INTERVAL_MS);
    TEST_ASSERT_EQUAL(48 << 8, unit.word(p.dhw.ramA));
    TEST_ASSERT_EQUAL(52 << 8, unit.word(p.dhw.ramB));
    TEST_ASSERT_EQUAL(-1, c.held);
    TEST_ASSERT_EQUAL(0, unit.memoryWrites);
    TEST_ASSERT_EQUAL(0, unit.badWrites);
}

void test_dhw_low_target_reaches_41_on_20017704()
{
    const ControlProfile &p = FakeUnit::profileFor("20017704");
    unit.board(p);
    CurveControl c = fresh();
    c.ramOnly = true;
    TEST_ASSERT_TRUE(c.identify(1000));
    TEST_ASSERT_EQUAL(25, c.minTarget);
    c.request(41);
    c.tick(2000);
    TEST_ASSERT_EQUAL(41, c.held);
    TEST_ASSERT_EQUAL(41 << 8, unit.word(p.dhw.ramA));
    TEST_ASSERT_EQUAL(41 << 8, unit.word(p.dhw.ramB));
    TEST_ASSERT_EQUAL(0, unit.memoryWrites);
    TEST_ASSERT_EQUAL(0, unit.badWrites);
}

// Unticking RAM only with a target held under the memory's minimum: the unit's curve comes back, as with the
// restore button, and the memory is not given a 45 nobody chose
void test_dhw_low_hold_gives_the_units_curve_back_when_ram_only_is_disabled()
{
    const ControlProfile &p = FakeUnit::profileFor("20002203");
    unit.board(p);
    CurveControl c = fresh(); c.ramOnly = true;
    TEST_ASSERT_TRUE(c.identify(1000));
    uint8_t a = unit.memory[366], b = unit.memory[367];
    c.request(25); c.tick(2000);
    TEST_ASSERT_EQUAL(25, c.held);
    c.setRamOnly(false, 3000);
    TEST_ASSERT_EQUAL(45, c.minTarget);
    c.tick(3100);
    c.tick(3200);
    TEST_ASSERT_EQUAL(48 << 8, unit.word(p.dhw.ramA));
    TEST_ASSERT_EQUAL(52 << 8, unit.word(p.dhw.ramB));
    TEST_ASSERT_EQUAL(-1, c.held);
    TEST_ASSERT_EQUAL(-1, c.origA); // nothing left to restore
    c.tick(3200 + CONTROL_SAVE_DELAY_MS);
    c.tick(3200 + CONTROL_SAVE_INTERVAL_MS);
    TEST_ASSERT_EQUAL(0, unit.memoryWrites);
    TEST_ASSERT_EQUAL(a, unit.memory[366]);
    TEST_ASSERT_EQUAL(b, unit.memory[367]);
    TEST_ASSERT_EQUAL(0, unit.badWrites);
}

// A held target the memory can hold is still saved there when RAM only is unticked
void test_dhw_hold_within_the_memory_range_is_saved_when_ram_only_is_disabled()
{
    const ControlProfile &p = FakeUnit::profileFor("20002203");
    unit.board(p);
    CurveControl c = fresh(); c.ramOnly = true;
    TEST_ASSERT_TRUE(c.identify(1000));
    c.request(47); c.tick(2000);
    TEST_ASSERT_EQUAL(47, c.held);
    c.setRamOnly(false, 3000);
    c.tick(3100);
    c.tick(3100 + CONTROL_SAVE_DELAY_MS);
    TEST_ASSERT_EQUAL(-1, c.held);
    TEST_ASSERT_EQUAL(47 << 8, unit.word(p.dhw.ramA));
    TEST_ASSERT_EQUAL(47, c.saved);
    TEST_ASSERT_EQUAL(2, unit.memoryWrites);
    TEST_ASSERT_EQUAL(0, unit.badWrites);
}

// 20017702: a reheat run aims for [6-0C] (0x37F2), so a hot water target held in RAM goes there too. Here the
// unit's [6-0C] is 47, not the curve's 48: the restore puts 47 back. A word the RAM lost, alone or with the curve
// after a restart of the heat pump, is written again; the memory is never written.
void test_dhw_reheat_setpoint_follows_a_target_held_in_ram_on_20017702()
{
    const ControlProfile &p = FakeUnit::profileFor("20017702");
    TEST_ASSERT_EQUAL_HEX16(0x37F2, p.dhw.ramReheat);
    unit.board(p);
    unit.setWord(0x37F2, 47 << 8);
    CurveControl c = fresh();
    c.ramOnly = true;
    TEST_ASSERT_TRUE(c.identify(1000));
    TEST_ASSERT_EQUAL(47, c.reheat);
    c.request(53);
    c.tick(2000);
    TEST_ASSERT_EQUAL(53 << 8, unit.word(p.dhw.ramA));
    TEST_ASSERT_EQUAL(53 << 8, unit.word(p.dhw.ramB));
    TEST_ASSERT_EQUAL(53 << 8, unit.word(0x37F2));
    TEST_ASSERT_EQUAL(53, c.held);
    TEST_ASSERT_EQUAL(48, c.origA);
    TEST_ASSERT_EQUAL(47, c.origReheat);
    unsigned long t = 2000 + CONTROL_READ_INTERVAL_MS;
    c.tick(t);
    TEST_ASSERT_EQUAL(53, c.reheat);
    unit.setWord(0x37F2, 47 << 8); // the reheat setpoint lost alone (a save on the interface's tank screen)
    t += CONTROL_READ_INTERVAL_MS;
    c.tick(t);     // read back: lost
    c.tick(t + 1); // written again
    TEST_ASSERT_EQUAL(53 << 8, unit.word(0x37F2));
    TEST_ASSERT_EQUAL(53 << 8, unit.word(p.dhw.ramA));
    unit.setWord(p.dhw.ramA, 48 << 8); // the heat pump restarted: everything from its memory
    unit.setWord(p.dhw.ramB, 52 << 8);
    unit.setWord(0x37F2, 47 << 8);
    t += CONTROL_READ_INTERVAL_MS;
    c.tick(t);
    c.tick(t + 1);
    TEST_ASSERT_EQUAL(53 << 8, unit.word(p.dhw.ramA));
    TEST_ASSERT_EQUAL(53 << 8, unit.word(p.dhw.ramB));
    TEST_ASSERT_EQUAL(53 << 8, unit.word(0x37F2));
    TEST_ASSERT_EQUAL(48, c.origA);
    TEST_ASSERT_EQUAL(47, c.origReheat);
    c.requestRestore();
    c.tick(t + 2);
    TEST_ASSERT_EQUAL(48 << 8, unit.word(p.dhw.ramA));
    TEST_ASSERT_EQUAL(52 << 8, unit.word(p.dhw.ramB));
    TEST_ASSERT_EQUAL(47 << 8, unit.word(0x37F2));
    TEST_ASSERT_EQUAL(-1, c.held);
    TEST_ASSERT_EQUAL(-1, c.origA);
    TEST_ASSERT_EQUAL(-1, c.origReheat);
    int writes = unit.ramWrites;
    c.tick(t + 2 + CONTROL_READ_INTERVAL_MS); // nothing held: nothing chased
    c.tick(t + 3 + CONTROL_READ_INTERVAL_MS);
    TEST_ASSERT_EQUAL(writes, unit.ramWrites);
    TEST_ASSERT_EQUAL(0, unit.memoryWrites);
    TEST_ASSERT_EQUAL(0, unit.badWrites);
}

// With the target saved in the memory the reheat setpoint is left alone: a restart of the heat pump would reload
// [6-0C] from its memory, and nothing would write it again
void test_dhw_reheat_setpoint_is_left_alone_with_the_target_saved_in_the_memory()
{
    const ControlProfile &p = FakeUnit::profileFor("20017702");
    unit.board(p);
    unit.setWord(0x37F2, 47 << 8);
    CurveControl c = fresh();
    TEST_ASSERT_TRUE(c.identify(1000));
    c.request(53);
    c.tick(2000);
    c.tick(2000 + CONTROL_SAVE_DELAY_MS);
    TEST_ASSERT_EQUAL(53 << 8, unit.word(p.dhw.ramA));
    TEST_ASSERT_EQUAL(53, c.saved);
    TEST_ASSERT_EQUAL(2, unit.memoryWrites);
    TEST_ASSERT_EQUAL(47 << 8, unit.word(0x37F2));
    TEST_ASSERT_EQUAL(-1, c.origReheat);
    c.requestRestore();
    c.tick(3000 + CONTROL_SAVE_DELAY_MS + CONTROL_SAVE_INTERVAL_MS);
    TEST_ASSERT_EQUAL(48 << 8, unit.word(p.dhw.ramA));
    TEST_ASSERT_EQUAL(47 << 8, unit.word(0x37F2));
    TEST_ASSERT_EQUAL(0, unit.badWrites);
}

// Unticking RAM only saves the held target in the memory as before, and puts the unit's reheat setpoint back
void test_dhw_reheat_setpoint_goes_back_when_ram_only_is_disabled()
{
    const ControlProfile &p = FakeUnit::profileFor("20017702");
    unit.board(p);
    unit.setWord(0x37F2, 47 << 8);
    CurveControl c = fresh();
    c.ramOnly = true;
    TEST_ASSERT_TRUE(c.identify(1000));
    c.request(53);
    c.tick(2000);
    TEST_ASSERT_EQUAL(53 << 8, unit.word(0x37F2));
    c.setRamOnly(false, 3000);
    c.tick(3100);
    TEST_ASSERT_EQUAL(47 << 8, unit.word(0x37F2));
    TEST_ASSERT_EQUAL(-1, c.origReheat);
    c.tick(3100 + CONTROL_SAVE_DELAY_MS);
    TEST_ASSERT_EQUAL(-1, c.held);
    TEST_ASSERT_EQUAL(53, c.saved);
    TEST_ASSERT_EQUAL(2, unit.memoryWrites);
    TEST_ASSERT_EQUAL(47 << 8, unit.word(0x37F2));
    TEST_ASSERT_EQUAL(0, unit.badWrites);
}

// ESPAltherma restarted during a hold: the reheat setpoint found then is the held one, not the unit's, and is not
// recorded; the one a restart of the heat pump reloads is
void test_dhw_reheat_setpoint_reloaded_by_the_unit_is_recorded_after_an_esp_restart()
{
    const ControlProfile &p = FakeUnit::profileFor("20017702");
    unit.board(p);
    unit.setWord(p.dhw.ramA, 53 << 8);
    unit.setWord(p.dhw.ramB, 53 << 8);
    unit.setWord(0x37F2, 53 << 8);
    CurveControl c = fresh();
    c.ramOnly = true;
    TEST_ASSERT_TRUE(c.identify(1000));
    c.held = 53; // as the caller sets it back after a restart
    c.setOriginal(48, 52);
    c.tick(1000 + CONTROL_READ_INTERVAL_MS);
    c.tick(1001 + CONTROL_READ_INTERVAL_MS);
    TEST_ASSERT_EQUAL(-1, c.origReheat);
    unit.setWord(p.dhw.ramA, 48 << 8); // the heat pump restarted
    unit.setWord(p.dhw.ramB, 52 << 8);
    unit.setWord(0x37F2, 47 << 8);
    unsigned long t = 1000 + 2 * CONTROL_READ_INTERVAL_MS;
    c.tick(t);
    c.tick(t + 1);
    TEST_ASSERT_EQUAL(53 << 8, unit.word(0x37F2));
    TEST_ASSERT_EQUAL(47, c.origReheat);
    c.requestRestore();
    c.tick(t + 2);
    TEST_ASSERT_EQUAL(47 << 8, unit.word(0x37F2));
    TEST_ASSERT_EQUAL(48 << 8, unit.word(p.dhw.ramA));
    TEST_ASSERT_EQUAL(0, unit.memoryWrites);
    TEST_ASSERT_EQUAL(0, unit.badWrites);
}

// ESPAltherma restarted during a hold and the heat pump did not: the unit still has the held target in [6-0C], and
// the value found before the first write comes back from the caller's configuration. A restore writes that one.
void test_dhw_reheat_setpoint_kept_by_the_caller_is_restored_after_an_esp_restart()
{
    const ControlProfile &p = FakeUnit::profileFor("20017702");
    unit.board(p);
    unit.setWord(p.dhw.ramA, 53 << 8);
    unit.setWord(p.dhw.ramB, 53 << 8);
    unit.setWord(0x37F2, 53 << 8);
    CurveControl c = fresh();
    c.ramOnly = true;
    TEST_ASSERT_TRUE(c.identify(1000));
    c.held = 53; // as the caller sets them back after a restart
    c.setOriginal(48, 52);
    c.setOriginalReheat(47);
    c.tick(1000 + CONTROL_READ_INTERVAL_MS);
    c.tick(1001 + CONTROL_READ_INTERVAL_MS);
    TEST_ASSERT_EQUAL(47, c.origReheat); // the held 53 the unit shows is not taken for its own value
    TEST_ASSERT_EQUAL(53 << 8, unit.word(0x37F2));
    c.requestRestore();
    c.tick(1002 + CONTROL_READ_INTERVAL_MS);
    TEST_ASSERT_EQUAL(47 << 8, unit.word(0x37F2));
    TEST_ASSERT_EQUAL(48 << 8, unit.word(p.dhw.ramA));
    TEST_ASSERT_EQUAL(52 << 8, unit.word(p.dhw.ramB));
    TEST_ASSERT_EQUAL(-1, c.origReheat);
    TEST_ASSERT_EQUAL(0, unit.memoryWrites);
    TEST_ASSERT_EQUAL(0, unit.badWrites);
}

void test_dhw_low_hold_returns_after_ram_is_reloaded_and_esp_restarts()
{
    const ControlProfile &p = FakeUnit::profileFor("20002203");
    unit.board(p);
    CurveControl c = fresh(); c.ramOnly = true;
    TEST_ASSERT_TRUE(c.identify(1000));
    c.request(25); c.tick(2000);
    unit.setWord(p.dhw.ramA, 48 << 8); unit.setWord(p.dhw.ramB, 52 << 8);
    c.tick(2000 + CONTROL_READ_INTERVAL_MS);
    c.tick(2010 + CONTROL_READ_INTERVAL_MS);
    TEST_ASSERT_EQUAL(25 << 8, unit.word(p.dhw.ramA));
    TEST_ASSERT_EQUAL(25 << 8, unit.word(p.dhw.ramB));
    unit.setWord(p.dhw.ramA, 48 << 8); unit.setWord(p.dhw.ramB, 52 << 8);
    CurveControl restarted = fresh(); restarted.ramOnly = true;
    TEST_ASSERT_TRUE(restarted.identify(1000));
    restarted.setHeld(25); // the caller restores this from RTC/config after an ESP restart
    restarted.tick(2000); restarted.tick(2010);
    TEST_ASSERT_EQUAL(25 << 8, unit.word(p.dhw.ramA));
    TEST_ASSERT_EQUAL(25 << 8, unit.word(p.dhw.ramB));
    TEST_ASSERT_EQUAL(0, unit.memoryWrites);
}

static LimitControl freshLimit()
{
    LimitControl c;
    c.exchange = fakeExchange;
    return c;
}

void test_power_limit_retries_early_with_backoff_and_keeps_restored_request()
{
    LimitControl c=freshLimit();c.restore(true,5,0);unit.answer=false;
    c.tick(1000);TEST_ASSERT_EQUAL(CONTROL_NO_ANSWER,c.status);
    c.tick(30999);TEST_ASSERT_EQUAL(1000,c.checkedAt);
    c.tick(31000);TEST_ASSERT_EQUAL(31000,c.checkedAt);
    c.tick(90999);TEST_ASSERT_EQUAL(31000,c.checkedAt);
    c.tick(91000);TEST_ASSERT_EQUAL(91000,c.checkedAt);
    unit.answer=true;c.tick(211000);TEST_ASSERT_EQUAL(CONTROL_READY,c.status);
    c.tick(211100);TEST_ASSERT_EQUAL_FLOAT(5,unit.getFloat(0x1880));
    TEST_ASSERT_EQUAL(1,unit.ram[0x2FE8]);
}

void test_power_limit_retry_at_time_zero_does_not_flood_the_bus_and_reset_is_immediate()
{
    LimitControl c=freshLimit();unit.answer=false;c.tick(0);c.tick(1);
    TEST_ASSERT_EQUAL(0,c.checkedAt);
    c.tick(CONTROL_RETRY_FIRST_MS);TEST_ASSERT_EQUAL(CONTROL_RETRY_FIRST_MS,c.checkedAt);
    unit.answer=true;c.reset();c.tick(CONTROL_RETRY_FIRST_MS+1);
    TEST_ASSERT_EQUAL(CONTROL_READY,c.status);
}

void test_power_limit_retry_is_capped_and_ready_failure_restarts_short_backoff()
{
    LimitControl c=freshLimit();unit.answer=false;c.tick(1000);
    unsigned long now=1000, delay=CONTROL_RETRY_FIRST_MS;
    for(int i=0;i<10;i++)
    {
        now+=delay;c.tick(now);TEST_ASSERT_EQUAL(now,c.checkedAt);
        delay=CurveControl::nextRetry(delay);
    }
    unit.answer=true;now+=delay;c.tick(now);TEST_ASSERT_EQUAL(CONTROL_READY,c.status);
    unit.answer=false;c.request(5);c.tick(++now);TEST_ASSERT_EQUAL(CONTROL_NO_ANSWER,c.status);
    unit.answer=true;c.tick(now+CONTROL_RETRY_FIRST_MS);TEST_ASSERT_EQUAL(CONTROL_READY,c.status);
}

void test_power_limit_rejects_unloaded_or_implausible_ram_without_writes()
{
    for (int fault=0;fault<7;fault++)
    {
        unit.reset();
        if (fault==0) memset(unit.ram,0,sizeof(unit.ram)); // correct software ID, RAM not loaded
        if (fault==1) unit.ram[0x2FE9]=0xFF;
        if (fault==2) unit.ram[0x2FE8]=3;
        if (fault==3) unit.setFloat(0x1880,NAN);
        if (fault==4) unit.setFloat(0x1880,INFINITY);
        if (fault==5) unit.setFloat(0x1880,0.0f);
        if (fault==6) {unit.ram[0x2FE9]=0;unit.ram[0x2FC8]=255;}
        LimitControl c=freshLimit();c.restore(true,5,0);
        TEST_ASSERT_FALSE(c.identify(1000));
        c.tick(2000);TEST_ASSERT_EQUAL(0,unit.ramWrites);
        TEST_ASSERT_FALSE(c.apply(5,3000));TEST_ASSERT_FALSE(c.release(3000));
        TEST_ASSERT_EQUAL(0,unit.ramWrites);
    }
}

void test_power_limit_revalidates_ram_before_new_write_and_release()
{
    LimitControl c=freshLimit();TEST_ASSERT_TRUE(c.identify(1000));
    memset(unit.ram,0,sizeof(unit.ram)); // unit restarts after successful identification
    c.request(5);c.tick(2000);TEST_ASSERT_EQUAL(0,unit.ramWrites);
    unit.reset();TEST_ASSERT_TRUE(c.identify(3000));c.request(5);c.tick(4000);
    int writes=unit.ramWrites;
    unit.ram[0x2FE8]=255;c.requestOn(false);c.tick(5000);
    TEST_ASSERT_EQUAL(writes,unit.ramWrites);
}

void test_power_limit_kind_change_drops_hold_instead_of_reinterpreting_kw_as_amps()
{
    LimitControl c=freshLimit();TEST_ASSERT_TRUE(c.identify(1000));c.request(5);c.tick(2000);
    int writes=unit.ramWrites;
    unit.ram[0x2FE9]=0; // installer changed the unit's limitation type to amperes
    c.tick(2000+LIMIT_READ_INTERVAL_MS);
    TEST_ASSERT_EQUAL(LIMIT_CURRENT,c.kind);TEST_ASSERT_FALSE(c.on);
    TEST_ASSERT_EQUAL_FLOAT(-1,c.value);TEST_ASSERT_EQUAL(writes,unit.ramWrites);
    TEST_ASSERT_EQUAL(50,unit.ram[0x2FC8]);
}

void test_power_limit_reapply_clamps_a_previously_held_value()
{
    LimitControl c=freshLimit();TEST_ASSERT_TRUE(c.identify(1000));c.request(5);c.tick(2000);
    c.value=30;unit.setFloat(0x1880,20);
    c.tick(2000+LIMIT_READ_INTERVAL_MS);
    TEST_ASSERT_EQUAL_FLOAT(LIMIT_MAX_KW,unit.getFloat(0x1880));
}

// The power limit: identified from the unit's own state, applied as limit 1 + "continuous", read back, released
void test_power_limit_applies_and_releases()
{
    LimitControl c = freshLimit();
    TEST_ASSERT_TRUE(c.identify(1000));
    TEST_ASSERT_EQUAL_STRING("18002904", c.softwareId);
    TEST_ASSERT_EQUAL(LIMIT_POWER, c.kind);
    TEST_ASSERT_EQUAL(0, c.enable);
    TEST_ASSERT_EQUAL_FLOAT(20.0f, c.limit);
    TEST_ASSERT_FALSE(c.on);
    c.request(3.0f);
    c.tick(2000);
    TEST_ASSERT_EQUAL(1, unit.ram[0x2FE8]);
    TEST_ASSERT_EQUAL_FLOAT(3.0f, unit.getFloat(0x1880));
    TEST_ASSERT_TRUE(c.on);
    TEST_ASSERT_EQUAL(0, c.origEnable);
    TEST_ASSERT_EQUAL_FLOAT(3.0f, c.applied);
    unit.setFloat(0x19F4, 3.0f); // the unit applies it
    c.tick(8000);                // read back 5 s after the write
    TEST_ASSERT_EQUAL_FLOAT(3.0f, c.active);
    c.request(0.2f); // under the floor: clamped, the compressor would stop below its minimum
    c.tick(9000);
    TEST_ASSERT_EQUAL_FLOAT(LIMIT_MIN_KW, unit.getFloat(0x1880));
    c.requestOn(false);
    c.tick(10000);
    TEST_ASSERT_EQUAL(0, unit.ram[0x2FE8]); // the installer's "none" is back
    TEST_ASSERT_FALSE(c.on);
    TEST_ASSERT_TRUE(c.released);
    TEST_ASSERT_EQUAL(0, unit.badWrites);
    TEST_ASSERT_EQUAL(0, unit.memoryWrites); // never the board's memory
}

// Switched on with no value (the switch in Home Assistant, the box of the page): the unit's own limit 1, the value
// the number shows while off. It was the minimum, 1 kW or 4 A.
void test_power_limit_switched_on_without_a_value_takes_the_units_own_limit()
{
    LimitControl c = freshLimit();
    TEST_ASSERT_TRUE(c.identify(1000));
    c.requestOn(true);
    c.tick(2000);
    TEST_ASSERT_TRUE(c.on);
    TEST_ASSERT_EQUAL(1, unit.ram[0x2FE8]);
    TEST_ASSERT_EQUAL_FLOAT(20.0f, unit.getFloat(0x1880));
    TEST_ASSERT_EQUAL_FLOAT(20.0f, c.value);
    // a value, off, then on again: the unit's own limit is back in between, and it is the one taken
    c.request(3.0f);
    c.tick(3000);
    TEST_ASSERT_EQUAL_FLOAT(3.0f, unit.getFloat(0x1880));
    c.requestOn(false);
    c.tick(4000);
    TEST_ASSERT_EQUAL_FLOAT(20.0f, unit.getFloat(0x1880));
    c.requestOn(true);
    c.tick(5000);
    TEST_ASSERT_EQUAL_FLOAT(20.0f, unit.getFloat(0x1880));
    TEST_ASSERT_EQUAL(1, unit.ram[0x2FE8]);
    // amperes: the unit's 50 A, not 4
    unit.reset();
    unit.ram[0x2FE9] = 0;
    LimitControl a = freshLimit();
    TEST_ASSERT_TRUE(a.identify(1000));
    a.requestOn(true);
    a.tick(2000);
    TEST_ASSERT_EQUAL(50, unit.ram[0x2FC8]);
    TEST_ASSERT_EQUAL(0, unit.badWrites);
}

// The installer set a limitation of his own (continuous at 16 A, or by the digital inputs): switching ours off
// puts his enable byte and his limit 1 back. It wrote "none" over a continuous one and left our value in limit 1.
void test_power_limit_off_puts_the_installers_limitation_back()
{
    unit.ram[0x2FE9] = 0; // amperes
    unit.ram[0x2FE8] = 1; // continuous
    unit.ram[0x2FC8] = 16;
    LimitControl c = freshLimit();
    TEST_ASSERT_TRUE(c.identify(1000));
    c.request(10.0f);
    c.tick(2000);
    TEST_ASSERT_EQUAL(10, unit.ram[0x2FC8]);
    TEST_ASSERT_EQUAL(1, c.origEnable);
    TEST_ASSERT_EQUAL_FLOAT(16.0f, c.origLimit);
    c.request(8.0f); // a second value does not change what is remembered
    c.tick(3000);
    TEST_ASSERT_EQUAL_FLOAT(16.0f, c.origLimit);
    c.requestOn(false);
    c.tick(4000);
    TEST_ASSERT_EQUAL(1, unit.ram[0x2FE8]);
    TEST_ASSERT_EQUAL(16, unit.ram[0x2FC8]);
    TEST_ASSERT_FALSE(c.on);
    TEST_ASSERT_EQUAL(-1, c.origEnable);
    TEST_ASSERT_EQUAL_FLOAT(-1, c.origLimit);

    unit.reset();
    unit.ram[0x2FE8] = 2; // by the digital inputs, kW
    unit.setFloat(0x1880, 6.5f);
    LimitControl d = freshLimit();
    TEST_ASSERT_TRUE(d.identify(1000));
    d.request(3.0f);
    d.tick(2000);
    TEST_ASSERT_EQUAL(1, unit.ram[0x2FE8]);
    d.requestOn(false);
    d.tick(3000);
    TEST_ASSERT_EQUAL(2, unit.ram[0x2FE8]);
    TEST_ASSERT_EQUAL_FLOAT(6.5f, unit.getFloat(0x1880));
    TEST_ASSERT_EQUAL(0, unit.badWrites);
}

// ESPAltherma restarted with a limit on. What it remembered of the unit comes back with it; with nothing
// remembered (a limit set by an older firmware), an enable byte at 1 is not taken for the unit's own
void test_power_limit_resumed_after_a_restart_keeps_what_was_remembered()
{
    unit.ram[0x2FE9] = 0;
    unit.ram[0x2FE8] = 1; // our own 1, still in the unit
    unit.ram[0x2FC8] = 10;
    LimitControl c = freshLimit();
    c.restore(true, 10.0f, 1, 16.0f);
    c.tick(1000);
    c.tick(1500);
    TEST_ASSERT_TRUE(c.on);
    TEST_ASSERT_EQUAL(1, c.origEnable);
    TEST_ASSERT_EQUAL_FLOAT(16.0f, c.origLimit);
    c.requestOn(false);
    c.tick(2000);
    TEST_ASSERT_EQUAL(1, unit.ram[0x2FE8]);
    TEST_ASSERT_EQUAL(16, unit.ram[0x2FC8]);

    unit.reset();
    unit.ram[0x2FE9] = 0;
    unit.ram[0x2FE8] = 1;
    unit.ram[0x2FC8] = 10;
    LimitControl o = freshLimit();
    o.restore(true, 10.0f, -1); // nothing remembered
    o.tick(1000);
    o.tick(1500);
    TEST_ASSERT_TRUE(o.on);
    TEST_ASSERT_EQUAL(-1, o.origEnable); // the 1 read now may be ours
    o.requestOn(false);
    o.tick(2000);
    TEST_ASSERT_EQUAL(0, unit.ram[0x2FE8]); // as before: none
    TEST_ASSERT_EQUAL(10, unit.ram[0x2FC8]);

    unit.reset(); // nothing remembered, but the unit restarted too: its enable byte is not 1, so it is its own
    unit.ram[0x2FE8] = 2;
    LimitControl r = freshLimit();
    r.restore(true, 5.0f, -1);
    r.tick(1000);
    r.tick(1500);
    TEST_ASSERT_EQUAL(2, r.origEnable);
    TEST_ASSERT_EQUAL_FLOAT(20.0f, r.origLimit);
    TEST_ASSERT_EQUAL(0, unit.badWrites);
}

// The limit went in but the enable byte did not: the limit counts as on, and the next read-back writes the byte
void test_power_limit_enable_byte_lost_is_written_again()
{
    LimitControl c = freshLimit();
    TEST_ASSERT_TRUE(c.identify(1000));
    unit.loseRamWrite = 1; // the limit goes through, the enable byte is lost
    c.request(4.0f);
    c.tick(2000);
    TEST_ASSERT_EQUAL_FLOAT(4.0f, unit.getFloat(0x1880));
    TEST_ASSERT_EQUAL(0, unit.ram[0x2FE8]);
    TEST_ASSERT_TRUE(c.on);
    TEST_ASSERT_EQUAL(0, c.origEnable);
    TEST_ASSERT_EQUAL_FLOAT(20.0f, c.origLimit);
    c.tick(2000 + LIMIT_READ_INTERVAL_MS + LIMIT_REAPPLY_MS);
    c.tick(2000 + 2 * LIMIT_READ_INTERVAL_MS + LIMIT_REAPPLY_MS);
    TEST_ASSERT_EQUAL(1, unit.ram[0x2FE8]);
    TEST_ASSERT_EQUAL(0, c.origEnable); // still the unit's own
    TEST_ASSERT_EQUAL(0, unit.badWrites);
}

// The option is switched off with a limit on: the unit's own limitation goes back first
void test_power_limit_option_switched_off_releases_first()
{
    unit.ram[0x2FE8] = 2;
    LimitControl c = freshLimit();
    TEST_ASSERT_FALSE(c.leaving());
    TEST_ASSERT_TRUE(c.identify(1000));
    c.request(3.0f);
    c.tick(2000);
    TEST_ASSERT_TRUE(c.leaving());
    c.tick(3000);
    TEST_ASSERT_EQUAL(2, unit.ram[0x2FE8]);
    TEST_ASSERT_EQUAL_FLOAT(20.0f, unit.getFloat(0x1880));
    TEST_ASSERT_FALSE(c.on);
    TEST_ASSERT_FALSE(c.leaving());
    TEST_ASSERT_EQUAL(0, unit.badWrites);
}

// After a restart of the heat pump its own settings are back: the limit is written again, once per minute at most
void test_power_limit_is_applied_again_after_the_unit_restarts()
{
    LimitControl c = freshLimit();
    TEST_ASSERT_TRUE(c.identify(1000));
    c.request(4.0f);
    c.tick(2000);
    unit.ram[0x2FE8] = 0; // the unit restarted
    unit.setFloat(0x1880, 20.0f);
    c.tick(2000 + LIMIT_READ_INTERVAL_MS); // read back: gone, but written only 2 minutes ago... re-apply allowed after 1 min
    TEST_ASSERT_EQUAL(1, unit.ram[0x2FE8]);
    TEST_ASSERT_EQUAL_FLOAT(4.0f, unit.getFloat(0x1880));
    TEST_ASSERT_EQUAL(0, c.origEnable); // still the installer's setting, not our own 1
    TEST_ASSERT_EQUAL(0, unit.badWrites);
}

// The limit saved by the caller (ESPAltherma restarted) is applied once the unit is ready; a unit set to
// current limits takes amps as a byte; an unmapped board is unsupported
void test_power_limit_restored_and_current_kind()
{
    LimitControl c = freshLimit();
    c.restore(true, 5.0f, 0);
    c.tick(1000); // identifies
    c.tick(1500); // applies the restored limit
    TEST_ASSERT_EQUAL(1, unit.ram[0x2FE8]);
    TEST_ASSERT_EQUAL_FLOAT(5.0f, unit.getFloat(0x1880));

    unit.reset();
    unit.ram[0x2FE9] = 0; // current kind
    LimitControl a = freshLimit();
    TEST_ASSERT_TRUE(a.identify(1000));
    TEST_ASSERT_EQUAL(LIMIT_CURRENT, a.kind);
    TEST_ASSERT_EQUAL_FLOAT(50.0f, a.limit);
    a.request(12.0f);
    a.tick(2000);
    TEST_ASSERT_EQUAL(12, unit.ram[0x2FC8]);
    TEST_ASSERT_EQUAL(1, unit.ram[0x2FE8]);

    unit.reset();
    unit.board(unit.profileFor("19016505")); // a board without the limitation addresses (mapped for its counters only)
    LimitControl u = freshLimit();
    TEST_ASSERT_FALSE(u.identify(1000));
    TEST_ASSERT_EQUAL(CONTROL_UNSUPPORTED, u.status);
    TEST_ASSERT_EQUAL(0, unit.badWrites);
}

// Every mapped board: the limit is written at that board's words and nothing at the first board's; a unit set
// to current limits reads the active limit from the board's own A float where it has one
void test_power_limit_on_every_mapped_board()
{
    int mapped = 0;
    for (size_t i = 1; i < CONTROL_PROFILE_COUNT; i++)
    {
        const ControlProfile &p = CONTROL_PROFILES[i];
        if (p.limit.ramEnable == 0)
            continue;
        mapped++;
        unit.reset();
        unit.board(p);
        LimitControl c = freshLimit();
        TEST_ASSERT_TRUE_MESSAGE(c.identify(1000), p.softwareId);
        TEST_ASSERT_EQUAL(LIMIT_POWER, c.kind);
        TEST_ASSERT_EQUAL_FLOAT(20.0f, c.limit);
        c.request(5.0f);
        c.tick(2000);
        TEST_ASSERT_EQUAL_FLOAT_MESSAGE(5.0f, unit.getFloat(p.limit.ramKw), p.softwareId);
        TEST_ASSERT_EQUAL(1, unit.ram[p.limit.ramEnable]);
        TEST_ASSERT_EQUAL(0, unit.ram[CONTROL_PROFILES[0].limit.ramEnable]); // nothing at the first board's addresses
        TEST_ASSERT_EQUAL_FLOAT(0.0f, unit.getFloat(CONTROL_PROFILES[0].limit.ramKw));
        unit.reset();
        unit.board(p);
        unit.ram[p.limit.ramKind] = 0; // current kind
        if (p.limit.ramActive)
        {
            unit.setFloat(p.limit.ramActive, 20.0f);
            unit.setFloat(p.limit.ramActiveAmp ? p.limit.ramActiveAmp : p.limit.ramActive, 50.0f);
        }
        LimitControl a = freshLimit();
        TEST_ASSERT_TRUE_MESSAGE(a.identify(1000), p.softwareId);
        TEST_ASSERT_EQUAL(LIMIT_CURRENT, a.kind);
        TEST_ASSERT_EQUAL_FLOAT(p.limit.ramActive ? 50.0f : -1.0f, a.active); // unknown where not mapped (20002202)
    }
    TEST_ASSERT_EQUAL(17, mapped); // 1900C604, 23001602, 20017701, 20017702, 20002202, 20007902, 17014002 and 9051 from their owners' dumps and reads included
    TEST_ASSERT_EQUAL(0, unit.badWrites);
}

// The 2014-2017 boards have no 'L' command: the software comes from registry 0x60, and the profile keyed on that
// word drives both controls. A board that answers neither is "no answer", as before.
void test_a_board_without_the_L_command_is_identified_by_registry_0x60()
{
    const ControlProfile &p = FakeUnit::profileFor("76F2");
    TEST_ASSERT_EQUAL_STRING("76F2", p.softwareId);
    unit.board(p);
    CurveControl c = fresh();
    TEST_ASSERT_TRUE(c.identify(1000));
    TEST_ASSERT_EQUAL(CONTROL_READY, c.status);
    TEST_ASSERT_EQUAL_STRING("76F2", c.softwareId);
    TEST_ASSERT_EQUAL(48, c.target);
    LimitControl l = freshLimit();
    TEST_ASSERT_TRUE(l.identify(1000));
    TEST_ASSERT_EQUAL_STRING("76F2", l.softwareId);
    TEST_ASSERT_EQUAL_FLOAT(20.0f, l.limit);
    // the word of an unknown software: unsupported, not "no answer"
    unit.reg60[15] = 0x45;
    unit.reg60[14] = 0x62;
    CurveControl u = fresh();
    TEST_ASSERT_FALSE(u.identify(1000));
    TEST_ASSERT_EQUAL(CONTROL_UNSUPPORTED, u.status);
    TEST_ASSERT_EQUAL_STRING("4562", u.softwareId);
}

// The installer settings of 20002203, read only, from the bytes of a unit (EHBX08EF6V, 9 November 2026, its
// settings export alongside): absolute ones from the minimum of their range, the curves relative to [9-01] and
// [9-03]. Read once the unit is ready, then every ten minutes. Nothing written.
static const struct
{
    uint16_t offset;
    uint8_t byte;
    int expected;
} SETTINGS_READ[] = {
    {366, 83, 55}, {367, 63, 60}, {368, 23, 15}, {369, 123, -10}, {370, 3, -40}, {371, 19, 14}, {372, 95, 38},
    {373, 43, 25}, {375, 43, 20}, {376, 43, 35}, {377, 15, 20}, {378, 3, 17}, {403, 87, 35}, {460, 75, 55},
    {461, 3, 15}, {462, 19, 22}, {463, 51, 17},
};

void test_the_installer_settings_are_read_on_20002203()
{
    unit.board(FakeUnit::profileFor("20002203"));
    for (const auto &r : SETTINGS_READ)
        unit.memory[r.offset] = r.byte;
    SettingsReader s;
    s.exchange = fakeExchange;
    TEST_ASSERT_FALSE(s.tick(1000, "20002203", false)); // not ready yet: nothing read
    TEST_ASSERT_FALSE(s.everRead);
    TEST_ASSERT_TRUE(s.tick(2000, "20002203", true));
    TEST_ASSERT_EQUAL(17, s.count());
    for (const auto &r : SETTINGS_READ)
    {
        int i = s.positionOf(r.offset);
        TEST_ASSERT_TRUE(i >= 0 && s.known[i]);
        TEST_ASSERT_EQUAL_MESSAGE(r.expected, s.value[i], s.map->defs[i].label);
    }
    // [9-01] 15 -> 18: the board re-encodes the curve relative to it (38 stays 38), read ten minutes later
    unit.memory[461] = (uint8_t)(3 << 2 | 3);
    unit.memory[372] = (uint8_t)(20 << 2 | 3);
    TEST_ASSERT_FALSE(s.tick(2000 + UNIT_SETTINGS_READ_INTERVAL_MS - 1, "20002203", true));
    TEST_ASSERT_EQUAL(15, s.value[s.positionOf(461)]);
    s.tick(2000 + UNIT_SETTINGS_READ_INTERVAL_MS, "20002203", true);
    TEST_ASSERT_EQUAL(18, s.value[s.positionOf(461)]);
    TEST_ASSERT_EQUAL(38, s.value[s.positionOf(372)]);
    // a byte not loaded: unknown, and the settings relative to it too
    unit.memory[461] = 0;
    s.tick(2000 + 2 * UNIT_SETTINGS_READ_INTERVAL_MS, "20002203", true);
    TEST_ASSERT_FALSE(s.known[s.positionOf(461)]);
    TEST_ASSERT_FALSE(s.known[s.positionOf(372)]);
    TEST_ASSERT_TRUE(s.known[s.positionOf(460)]);
    // another software: none
    TEST_ASSERT_TRUE(s.tick(3000 + 2 * UNIT_SETTINGS_READ_INTERVAL_MS, "18002904", true));
    TEST_ASSERT_EQUAL(0, s.count());
    TEST_ASSERT_EQUAL(0, unit.ramWrites + unit.memoryWrites);
}

// 9652, the first software of the boards of 19016505: the bytes of an owner's dumps (#604), read through a bi-zone
// module that stays silent after the software command. The two leaving water records are missing in the dump: here
// they are 25..55 and 25..45, the minimum that the memory's bytes and the curve on the interface agree on.
void test_software_9652_from_its_owners_dumps()
{
    const ControlProfile &p = FakeUnit::profileFor("9652");
    TEST_ASSERT_EQUAL_STRING("9652", p.softwareId);
    unit.hasL = false;
    unit.reg60[15] = 0x96; // "iu_sw": "5296" in the unit's report
    unit.reg60[14] = 0x52;
    memset(unit.ram, 0, sizeof(unit.ram));
    memset(unit.memory, 0, sizeof(unit.memory));
    const uint8_t records[35] = {0xFF, 0x00, 0x1A, 0x23, 0x08, 0xFF, 0x00, 0x10, 0x2D, 0x08, // the tank's, as dumped
                                 0xFF, 0x00, 0x1F, 0x19, 0x08, 0xFF, 0x00, 0x15, 0x19, 0x08, // missing in the dump
                                 0xFF, 0x00, 0x05, 0x12, 0x08,                               // missing too
                                 0xFF, 0x00, 0x12, 0x05, 0x08, 0xFF, 0x00, 0x12, 0x05, 0x08};
    memcpy(unit.ram + 0x4E04, records, sizeof(records));
    unit.memory[278] = 0x0A;
    unit.memory[366] = 0x53;
    unit.memory[367] = 0x3F;
    unit.memory[372] = 0x2B;
    unit.memory[373] = 0x07;
    unit.memory[374] = 0x77;
    unit.setWord(0x358A, 55 << 8);
    unit.setWord(0x35C8, 60 << 8);
    unit.setWord(0x358C, 26 << 8);
    unit.setWord(0x35CA, 35 << 8);
    unit.setWord(0x358E, 30 << 8); // the additional zone's curve, next to the main zone's
    unit.setWord(0x35CC, 44 << 8);
    unit.setWord(0x3022, 48 << 8);
    unit.setWord(0x3076, 0x1D1E); // 29.12
    unit.setU32(0x08D8, 98383);
    unit.setU32(0x08D4, 25227);
    unit.setU32(0x3854, 39911);

    CurveControl lwt = fresh(CONTROL_LWT);
    lwt.ramOnly = true;
    TEST_ASSERT_TRUE(lwt.identify(1000));
    TEST_ASSERT_EQUAL_STRING("9652", lwt.softwareId);
    TEST_ASSERT_EQUAL(26, lwt.target);
    TEST_ASSERT_EQUAL(35, lwt.targetLo);
    TEST_ASSERT_EQUAL(29, lwt.effective);
    TEST_ASSERT_EQUAL(25, lwt.minTarget);
    TEST_ASSERT_EQUAL(55, lwt.maxTarget);
    TEST_ASSERT_EQUAL(26, lwt.savedA); // the memory's curve, decoded with the ranges read: the interface's 26 / 35
    TEST_ASSERT_EQUAL(35, lwt.savedB);
    lwt.request(30);
    lwt.tick(2000);
    TEST_ASSERT_EQUAL(30 << 8, unit.word(0x358C));
    TEST_ASSERT_EQUAL(30 << 8, unit.word(0x35CA));
    TEST_ASSERT_EQUAL(30 << 8, unit.word(0x358E)); // the other zone's curve and the tank's stay as they were
    TEST_ASSERT_EQUAL(44 << 8, unit.word(0x35CC));
    TEST_ASSERT_EQUAL(55 << 8, unit.word(0x358A));
    TEST_ASSERT_EQUAL(60 << 8, unit.word(0x35C8));
    TEST_ASSERT_EQUAL(0, unit.memoryWrites);
    TEST_ASSERT_EQUAL(0, unit.badWrites);

    CurveControl dhw = fresh();
    TEST_ASSERT_FALSE(dhw.identify(1000));
    TEST_ASSERT_EQUAL(CONTROL_NOT_CURVE_MODE, dhw.status); // that tank is on a fixed setpoint
    unit.memory[278] = 0x0B;
    TEST_ASSERT_TRUE(dhw.identify(2000));
    TEST_ASSERT_EQUAL(45, dhw.minTarget);
    TEST_ASSERT_EQUAL(60, dhw.maxTarget);
    TEST_ASSERT_EQUAL(55, dhw.savedA);
    TEST_ASSERT_EQUAL(60, dhw.savedB);

    // records that make no sense at that place: no target offered, nothing written
    memset(unit.ram + 0x4E0E, 0, 10);
    CurveControl none = fresh(CONTROL_LWT);
    TEST_ASSERT_FALSE(none.identify(1000));
    TEST_ASSERT_EQUAL(CONTROL_UNSUPPORTED, none.status);

    LimitControl l = freshLimit();
    TEST_ASSERT_FALSE(l.identify(1000));
    TEST_ASSERT_EQUAL(CONTROL_UNSUPPORTED, l.status);

    MeterReader m;
    m.exchange = fakeExchange;
    m.tick(1000);
    TEST_ASSERT_EQUAL(CONTROL_READY, m.status);
    TEST_ASSERT_EQUAL_UINT32(98383, m.heatKWh);
}

// The same unit through its bi-zone module (#604): the memory's command gets no answer, its copy in the RAM is read
void test_the_memory_is_read_in_the_ram_when_its_command_gets_no_answer()
{
    const ControlProfile &p = FakeUnit::profileFor("9652");
    unit.board(p);
    unit.noMemoryCommand = true;
    CurveControl c = fresh(CONTROL_LWT);
    c.ramOnly = true;
    TEST_ASSERT_FALSE(c.identify(1000)); // nothing at that place: no target, as before
    TEST_ASSERT_EQUAL(CONTROL_NO_ANSWER, c.status);
    memcpy(unit.memory, "EHVZ08S18DA9W7", 14);
    memcpy(unit.ram + 0x0AA6, unit.memory, 512);
    TEST_ASSERT_TRUE(c.identify(2000));
    TEST_ASSERT_TRUE(c.memoryFromRam);
    TEST_ASSERT_EQUAL(36, c.savedA);
    TEST_ASSERT_EQUAL(40, c.savedB);
    c.request(38);
    c.tick(3000);
    TEST_ASSERT_EQUAL(38, c.held);
    TEST_ASSERT_EQUAL(36, c.origA); // the unit's own curve, for the restore
    c.requestRestore();
    c.tick(4000);
    TEST_ASSERT_EQUAL(36 << 8, unit.word(p.lwt.ramA));
    TEST_ASSERT_EQUAL(40 << 8, unit.word(p.lwt.ramB));
    TEST_ASSERT_EQUAL(0, unit.memoryWrites + unit.badWrites);
    unit.ram[0x0AA6 + 374] = 0; // the main zone put on a fixed setpoint
    TEST_ASSERT_FALSE(c.identify(5000));
    TEST_ASSERT_EQUAL(CONTROL_NOT_CURVE_MODE, c.status);
    MeterReader m;
    m.exchange = fakeExchange;
    m.tick(1000);
    TEST_ASSERT_EQUAL_STRING("EHVZ08S18DA9W7", m.model);
    // the command answers: the copy is not used
    unit.noMemoryCommand = false;
    TEST_ASSERT_TRUE(c.identify(6000));
    TEST_ASSERT_FALSE(c.memoryFromRam);
}

// 1900C604 and 23001602, with the bytes of their owners' dumps (#759, #756)
void test_software_1900C604_and_23001602_from_their_owners_dumps()
{
    struct Dump
    {
        const char *id;
        uint8_t records[20];
        uint8_t mode278, mode374, m366, m367, m372, m373;
        int dhwA, dhwB, lwtA, lwtB, lwtMax;
        float kw;
        uint8_t amp;
    };
    static const Dump dumps[] = {
        {"1900C604", {0xFF, 0, 0x1A, 0x23, 8, 0xFF, 0, 0x10, 0x2D, 8, 0xFF, 0, 0x12, 0x19, 8, 0xFF, 0, 0x12, 0x19, 8},
         0x08, 0x77, 20 << 2, 15 << 2, 13 << 2, 3 << 2, 55, 60, 28, 38, 42, 20.0f, 50},
        {"23001602", {0xFF, 0, 0x1A, 0x23, 8, 0xFF, 0, 0x10, 0x2D, 8, 0xFF, 0, 0x15, 0x19, 8, 0xFF, 0, 0x15, 0x19, 8},
         0x0A, 0x77, 0x53, 0x3F, 0x37, 0x03, 55, 60, 25, 38, 45, 5.0f, 16}};
    for (const Dump &d : dumps)
    {
        unit.reset();
        const ControlProfile &p = FakeUnit::profileFor(d.id);
        TEST_ASSERT_EQUAL_STRING(d.id, p.softwareId);
        unit.board(p);
        memcpy(unit.ram + p.dhw.slotA, d.records, 20);
        unit.memory[278] = d.mode278;
        unit.memory[374] = d.mode374;
        unit.memory[366] = d.m366;
        unit.memory[367] = d.m367;
        unit.memory[372] = d.m372;
        unit.memory[373] = d.m373;
        unit.setWord(p.dhw.ramA, d.dhwA << 8);
        unit.setWord(p.dhw.ramB, d.dhwB << 8);
        unit.setWord(p.lwt.ramA, d.lwtA << 8);
        unit.setWord(p.lwt.ramB, d.lwtB << 8);
        unit.setFloat(p.limit.ramKw, d.kw);
        unit.ram[p.limit.ramAmp] = d.amp;
        CurveControl c = fresh(CONTROL_LWT);
        c.ramOnly = true;
        TEST_ASSERT_TRUE_MESSAGE(c.identify(1000), d.id);
        TEST_ASSERT_EQUAL(25, c.minTarget);
        TEST_ASSERT_EQUAL(d.lwtMax, c.maxTarget);
        TEST_ASSERT_EQUAL(d.lwtA, c.savedA);
        TEST_ASSERT_EQUAL(d.lwtB, c.savedB);
        CurveControl h = fresh();
        TEST_ASSERT_FALSE(h.identify(1000)); // both tanks are on a fixed setpoint
        TEST_ASSERT_EQUAL(CONTROL_NOT_CURVE_MODE, h.status);
        unit.memory[278] |= 1;
        TEST_ASSERT_TRUE(h.identify(2000));
        TEST_ASSERT_EQUAL(d.dhwA, h.savedA);
        TEST_ASSERT_EQUAL(d.dhwB, h.savedB);
        LimitControl l = freshLimit();
        TEST_ASSERT_TRUE(l.identify(1000));
        TEST_ASSERT_EQUAL(LIMIT_POWER, l.kind);
        TEST_ASSERT_EQUAL_FLOAT(d.kw, l.limit);
        TEST_ASSERT_EQUAL(0, unit.ramWrites + unit.memoryWrites);
    }
}

// 66F2, the ground-source sibling of 76F2: the bytes of an owner's dump (#742). The range records sit 7 below
// 76F2's and the memory holds the curves at the usual indexes; with that unit's settings the leaving water target
// is ready (24..45 for a value saved in the memory, the unit's own 24..65 when held in the RAM), the hot water one
// is not (its tank is on a fixed setpoint), the power limit is not mapped and the meter reads. Nothing is written
// anywhere but the two curve words.
void test_software_66F2_from_its_owners_dump()
{
    const ControlProfile &p = FakeUnit::profileFor("66F2");
    TEST_ASSERT_EQUAL_STRING("66F2", p.softwareId);
    unit.hasL = false;
    unit.reg60[15] = 0x66;
    unit.reg60[14] = 0xF2;
    memset(unit.ram, 0, sizeof(unit.ram));
    memset(unit.memory, 0, sizeof(unit.memory));
    const uint8_t records[20] = {0xFF, 0x00, 0x1A, 0x23, 0x08, 0xFF, 0x00, 0x10, 0x2D, 0x08,
                                 0xFF, 0x00, 0x2A, 0x18, 0x08, 0xFF, 0x00, 0x16, 0x18, 0x08};
    memcpy(unit.ram + 0x2BEA, records, sizeof(records));
    unit.memory[278] = 0x0A;
    unit.memory[366] = 0x2B;
    unit.memory[367] = 0x3F;
    unit.memory[372] = 0x2F;
    unit.memory[373] = 0x1B;
    unit.memory[374] = 0x77;
    unit.setWord(0x15A4, 45 << 8);
    unit.setWord(0x15E2, 60 << 8);
    unit.setWord(0x15A6, 30 << 8);
    unit.setWord(0x15E4, 35 << 8);
    unit.setWord(0x103C, 48 << 8);
    unit.setWord(0x10A0, 0x21D9); // 33.85
    unit.setU32(0x084E, 99120);

    CurveControl lwt = fresh(CONTROL_LWT);
    TEST_ASSERT_TRUE(lwt.identify(1000));
    TEST_ASSERT_EQUAL_STRING("66F2", lwt.softwareId);
    TEST_ASSERT_EQUAL(30, lwt.target);
    TEST_ASSERT_EQUAL(35, lwt.targetLo);
    TEST_ASSERT_EQUAL(33, lwt.effective);
    TEST_ASSERT_EQUAL(24, lwt.minTarget);
    TEST_ASSERT_EQUAL(45, lwt.maxTarget);
    TEST_ASSERT_EQUAL(30, lwt.savedA); // the memory's curve, decoded with the ranges read
    TEST_ASSERT_EQUAL(35, lwt.savedB);

    CurveControl held = fresh(CONTROL_LWT);
    held.ramOnly = true;
    TEST_ASSERT_TRUE(held.identify(1000));
    TEST_ASSERT_EQUAL(24, held.minTarget);
    TEST_ASSERT_EQUAL(65, held.maxTarget);
    held.request(32);
    held.tick(2000);
    TEST_ASSERT_EQUAL(32 << 8, unit.word(0x15A6));
    TEST_ASSERT_EQUAL(32 << 8, unit.word(0x15E4));
    TEST_ASSERT_EQUAL(32, held.held);
    TEST_ASSERT_EQUAL(0, unit.memoryWrites);
    TEST_ASSERT_EQUAL(0, unit.badWrites);

    CurveControl dhw = fresh();
    TEST_ASSERT_FALSE(dhw.identify(1000));
    TEST_ASSERT_EQUAL(CONTROL_NOT_CURVE_MODE, dhw.status); // that tank is on a fixed setpoint
    unit.memory[278] = 0x0B;
    TEST_ASSERT_TRUE(dhw.identify(2000));
    TEST_ASSERT_EQUAL(45, dhw.minTarget);
    TEST_ASSERT_EQUAL(60, dhw.maxTarget);
    TEST_ASSERT_EQUAL(45, dhw.savedA);
    TEST_ASSERT_EQUAL(60, dhw.savedB);

    LimitControl l = freshLimit();
    TEST_ASSERT_FALSE(l.identify(1000));
    TEST_ASSERT_EQUAL(CONTROL_UNSUPPORTED, l.status);

    MeterReader m;
    m.exchange = fakeExchange;
    m.tick(1000);
    TEST_ASSERT_TRUE(m.known);
    TEST_ASSERT_EQUAL_UINT32(99120, m.heatKWh);
    TEST_ASSERT_FALSE(m.counterMapped(8));
    TEST_ASSERT_EQUAL(2, unit.ramWrites); // the two curve words of the held target, nothing else
}

// A board without the 'L' command that says nothing to it, and nothing to what comes right behind (an owner's
// unit read through its bi-zone module, #604): registry 0x60 is asked after a pause, and a second time after a
// longer one when the first was not enough.
void test_a_board_deaf_after_the_software_command_is_asked_again_after_a_pause()
{
    unit.board(FakeUnit::profileFor("76F2"));
    unit.silentL = true;
    unit.deafFor = CONTROL_ID_PAUSE_MS;
    CurveControl c = fresh();
    TEST_ASSERT_FALSE(c.identify(1000)); // without a way to wait, as before: no answer
    TEST_ASSERT_EQUAL(CONTROL_NO_ANSWER, c.status);
    TEST_ASSERT_EQUAL(0, c.idCommandBytes);
    TEST_ASSERT_EQUAL(0, c.idRegistryBytes);

    unit.deafLeft = 0;
    CurveControl d = fresh();
    d.pause = fakePause;
    TEST_ASSERT_TRUE(d.identify(1000));
    TEST_ASSERT_EQUAL_STRING("76F2", d.softwareId);
    TEST_ASSERT_EQUAL(CONTROL_ID_PAUSE_MS, unit.paused);

    // a board that needs longer: the second question finds it
    unit.paused = 0;
    unit.deafFor = CONTROL_ID_PAUSE_MS + CONTROL_ID_RETRY_PAUSE_MS;
    CurveControl e = fresh();
    e.pause = fakePause;
    TEST_ASSERT_TRUE(e.identify(1000));
    TEST_ASSERT_EQUAL_STRING("76F2", e.softwareId);
    TEST_ASSERT_EQUAL(CONTROL_ID_PAUSE_MS + CONTROL_ID_RETRY_PAUSE_MS, unit.paused);

    // and one that stays silent: two questions, then no answer, with what came back kept for the event
    unit.paused = 0;
    unit.deafFor = 60000;
    int before = unit.registryReads;
    CurveControl f = fresh();
    f.pause = fakePause;
    TEST_ASSERT_FALSE(f.identify(1000));
    TEST_ASSERT_EQUAL(CONTROL_NO_ANSWER, f.status);
    TEST_ASSERT_EQUAL(2, unit.registryReads - before);
    TEST_ASSERT_EQUAL(0, f.idRegistryBytes);
    TEST_ASSERT_EQUAL(0, unit.ramWrites + unit.memoryWrites);
}

// Once the word of a known software came from registry 0x60, the board is asked that registry first and the
// command it does not know is not sent again. A word that is no software known here does not earn that: a newer
// unit whose first replies were lost gives one too, and is asked the command at the next identification.
void test_a_known_board_without_the_L_command_is_not_sent_it_again()
{
    unit.board(FakeUnit::profileFor("76F2"));
    unit.silentL = true;
    unit.deafFor = CONTROL_ID_PAUSE_MS;
    CurveControl c = fresh();
    c.pause = fakePause;
    TEST_ASSERT_TRUE(c.identify(1000));
    int commands = unit.softwareCommands;
    unit.paused = 0;
    TEST_ASSERT_TRUE(c.identify(1000 + CONTROL_CHECK_INTERVAL_MS));
    TEST_ASSERT_EQUAL(commands, unit.softwareCommands);
    TEST_ASSERT_EQUAL(0, unit.paused);
    TEST_ASSERT_EQUAL_STRING("76F2", c.softwareId);

    // a unit with the command, whose reply was lost at the first identification: registry 0x60 answered with a word
    // that is no software of the older boards
    unit.reset();
    unit.reg60[15] = 0x45;
    unit.reg60[14] = 0x62;
    unit.loseReplies = 2; // the command and its second try
    CurveControl n = fresh();
    n.pause = fakePause;
    TEST_ASSERT_FALSE(n.identify(1000));
    TEST_ASSERT_EQUAL_STRING("4562", n.softwareId);
    TEST_ASSERT_TRUE(n.identify(31000));
    TEST_ASSERT_EQUAL_STRING("18002904", n.softwareId);
}

// The hold is part of what Home Assistant is told: setting it asks for a publication, as the applied curve
// does. It was published one request late (#604).
void test_a_new_hold_is_published()
{
    CurveControl c = fresh();
    c.ramOnly = true;
    TEST_ASSERT_TRUE(c.identify(1000));
    c.changed = false;
    c.setHeld(50);
    TEST_ASSERT_TRUE(c.changed);
    c.changed = false;
    c.setHeld(50); // the same hold: nothing new to tell
    TEST_ASSERT_FALSE(c.changed);
    c.setHeld(-1);
    TEST_ASSERT_TRUE(c.changed);
}

// A counter keeps its value while it is read again: it was marked unknown before each read, and a status built
// on another task meanwhile published null for it (#732). Still unknown once a read has failed.
static MeterReader *watched = nullptr;
static bool knownDuringRead = true;
static size_t watchingExchange(const uint8_t *frame, size_t len, uint8_t *reply, size_t maxLen, unsigned long)
{
    if (watched != nullptr && len == 5 && frame[1] == 0x52 && !watched->counterKnown[0])
        knownDuringRead = false;
    return unit.exchange(frame, len, reply, maxLen);
}

void test_a_counter_stays_known_while_it_is_read_again()
{
    const ControlProfile &p = FakeUnit::profileFor("18002904");
    unit.setU32(p.ramHeatKwh, 79084); // a meter that has loaded its count: the counters are read with it
    unit.setU32(p.counters.hoursHeating, 3240);
    MeterReader m;
    m.exchange = fakeExchange;
    m.tick(1000);
    TEST_ASSERT_TRUE(m.counterKnown[0]);
    watched = &m;
    knownDuringRead = true;
    m.exchange = watchingExchange;
    unit.setU32(p.counters.hoursHeating, 3241);
    m.tick(62000);
    watched = nullptr;
    TEST_ASSERT_TRUE(knownDuringRead);
    TEST_ASSERT_EQUAL_UINT32(3241, m.counter[0]);
    m.exchange = fakeExchange;
    unit.answer = false;
    m.tick(123000);
    TEST_ASSERT_FALSE(m.counterKnown[0]);
}

// The unit's own energy meter where the profile knows its address: a 32-bit count read once a minute, unknown
// after a failed read until the next one, not offered on the boards without the address. Nothing written.
void test_the_unit_energy_meter_is_read_where_mapped()
{
    unit.board(FakeUnit::profileFor("76F2"));
    const uint8_t count[4] = {0xEC, 0x34, 0x01, 0x00}; // 79084, little-endian
    memcpy(unit.ram + 0x084E, count, 4);
    MeterReader m;
    m.exchange = fakeExchange;
    m.tick(1000);
    TEST_ASSERT_EQUAL(CONTROL_READY, m.status);
    TEST_ASSERT_EQUAL_STRING("76F2", m.softwareId);
    TEST_ASSERT_TRUE(m.known);
    TEST_ASSERT_EQUAL_UINT32(79084, m.heatKWh);
    unit.ram[0x084E] = 0xED; // 79085
    m.tick(30000);           // not yet
    TEST_ASSERT_EQUAL_UINT32(79084, m.heatKWh);
    m.tick(61000);
    TEST_ASSERT_EQUAL_UINT32(79085, m.heatKWh);
    unit.answer = false;
    m.tick(122000);
    TEST_ASSERT_FALSE(m.known);
    TEST_ASSERT_EQUAL(CONTROL_READY, m.status);
    TEST_ASSERT_EQUAL(0, unit.ramWrites + unit.memoryWrites);
    // a board without a meter address: nothing else read
    unit.reset();
    unit.board(FakeUnit::profileFor("20017701"));
    MeterReader u;
    u.exchange = fakeExchange;
    u.tick(1000);
    TEST_ASSERT_EQUAL(CONTROL_UNSUPPORTED, u.status);
    TEST_ASSERT_EQUAL_STRING("20017701", u.softwareId);
    TEST_ASSERT_FALSE(u.known);
}

// The unit's model name: the first bytes of the hydro board's memory up to a 0, read with the meter's
// identification on any board (a meter mapped or not); kept only when it looks like a name, given up after a few
// tries. Nothing written.
void test_the_unit_model_name_is_read_from_the_memory()
{
    unit.board(FakeUnit::profileFor("20002203"));
    unit.setU32(0x08E6, 18720);
    memcpy(unit.memory, "EHBX08EF6V", 10);
    MeterReader m;
    m.exchange = fakeExchange;
    m.tick(1000);
    TEST_ASSERT_EQUAL(CONTROL_READY, m.status);
    TEST_ASSERT_EQUAL_STRING("EHBX08EF6V", m.model);
    // a board without a meter: the name all the same
    unit.reset();
    unit.board(FakeUnit::profileFor("20017701"));
    memcpy(unit.memory, "EHSXB08P50EF", 12);
    MeterReader u;
    u.exchange = fakeExchange;
    u.tick(1000);
    TEST_ASSERT_EQUAL(CONTROL_UNSUPPORTED, u.status);
    TEST_ASSERT_EQUAL_STRING("EHSXB08P50EF", u.model);
    // not loaded yet (zeros), then garbage: tried a few times, then left
    unit.reset();
    unit.board(FakeUnit::profileFor("20017701"));
    MeterReader g;
    g.exchange = fakeExchange;
    g.tick(1000);
    TEST_ASSERT_EQUAL_STRING("", g.model);
    unit.memory[0] = 0x12;
    unit.memory[1] = 0xFF;
    for (unsigned long t = 1000 + METER_READ_INTERVAL_MS; t < 1000 + 10 * METER_READ_INTERVAL_MS; t += METER_READ_INTERVAL_MS)
        g.tick(t);
    TEST_ASSERT_EQUAL_STRING("", g.model);
    TEST_ASSERT_EQUAL(UNIT_MODEL_TRIES, g.modelTries);
    memcpy(unit.memory, "EHVX08S23E", 10);
    g.tick(1000 + 11 * METER_READ_INTERVAL_MS);
    TEST_ASSERT_EQUAL_STRING("", g.model); // given up
    TEST_ASSERT_FALSE(unitModelLooksValid("ab12"));
    TEST_ASSERT_FALSE(unitModelLooksValid("EHB"));
    TEST_ASSERT_TRUE(unitModelLooksValid("EHVZ16S23DA9W"));
    TEST_ASSERT_EQUAL(0, unit.ramWrites + unit.memoryWrites);
}

// Every software mapped for the meter reads it and its counters at its own addresses, 32 bits each; a software
// mapped for the meter only has no counters
void test_every_mapped_software_reads_its_meter_and_counters()
{
    int mapped = 0;
    for (size_t i = 0; i < CONTROL_PROFILE_COUNT; i++)
    {
        const ControlProfile &p = CONTROL_PROFILES[i];
        if (p.ramHeatKwh == 0)
            continue;
        mapped++;
        unit.reset();
        unit.board(p);
        unit.setU32(p.ramHeatKwh, 70000 + i);
        for (size_t k = 0; k < UNIT_COUNTER_COUNT; k++)
            if (unitCounterAddress(p.counters, k))
                unit.setU32(unitCounterAddress(p.counters, k), 65536 * (k + 1) + i); // beyond 16 bits
        MeterReader m;
        m.exchange = fakeExchange;
        m.tick(1000);
        TEST_ASSERT_EQUAL_MESSAGE(CONTROL_READY, m.status, p.softwareId);
        TEST_ASSERT_EQUAL_STRING(p.softwareId, m.softwareId);
        TEST_ASSERT_EQUAL_UINT32(70000 + i, m.heatKWh);
        for (size_t k = 0; k < UNIT_COUNTER_COUNT; k++)
        {
            TEST_ASSERT_EQUAL_MESSAGE(unitCounterAddress(p.counters, k) != 0, m.counterMapped(k), p.softwareId);
            if (m.counterMapped(k))
            {
                uint32_t raw = 65536 * (k + 1) + i, expected = 0;
                TEST_ASSERT_TRUE(unitCounterDecode(UNIT_COUNTER_DEFS[k].kind, (const uint8_t *)&raw, expected));
                TEST_ASSERT_TRUE_MESSAGE(m.counterKnown[k], p.softwareId);
                TEST_ASSERT_EQUAL_UINT32(expected, m.counter[k]);
            }
            else
                TEST_ASSERT_FALSE(m.counterKnown[k]);
        }
        TEST_ASSERT_EQUAL(0, unit.ramWrites + unit.memoryWrites);
    }
    TEST_ASSERT_EQUAL(21, mapped); // the Hybrid (9051), 20007902, 17014004, 17014002, 66F2 and 9652 included
}

// 20002203: the heat produced, the compressor and pump hours and the compressor starts of the interface, 32-bit
// counts read together once a minute. Nothing written.
static MeterReader meterOn20002203()
{
    unit.board(FakeUnit::profileFor("20002203"));
    unit.setU32(0x08E6, 18720);
    unit.setU32(0x36B2, 3240); // compressor hours, space heating
    unit.setU32(0x3696, 251);  // space cooling
    unit.setU32(0x3650, 691);  // hot water
    unit.setU32(0x3692, 4552); // pump
    unit.setU32(0x3752, 2751); // compressor starts
    unit.setFloat(0x36C2, 12940.6f); // heat produced, space heating (kWh)
    unit.setFloat(0x3664, 4881.8f);  // hot water
    unit.setFloat(0x36A6, 915.0f);   // cooling
    unit.setU32(0x08E2, 4272);       // electricity used, all modes (kWh)
    unit.setU32(0x3722, 2708262);    // space heating (Wh)
    unit.setU32(0x3702, 1362763);    // hot water
    unit.setU32(0x36FA, 153516);     // cooling
    unit.setU32(0x371A, 47093);      // backup heater
    MeterReader m;
    m.exchange = fakeExchange;
    return m;
}

void test_the_unit_counters_are_read_with_the_meter()
{
    MeterReader m = meterOn20002203();
    m.tick(1000);
    TEST_ASSERT_EQUAL(CONTROL_READY, m.status);
    TEST_ASSERT_EQUAL_UINT32(18720, m.heatKWh);
    TEST_ASSERT_EQUAL_STRING("Unit meter: Compressor hours, space heating (h)", UNIT_COUNTER_DEFS[0].label);
    for (size_t i = 0; i < UNIT_COUNTER_BOILER; i++)
        TEST_ASSERT_TRUE(m.counterMapped(i) && m.counterKnown[i]);
    for (size_t i = UNIT_COUNTER_BOILER; i < UNIT_COUNTER_COUNT; i++) // no gas boiler on this unit
        TEST_ASSERT_FALSE(m.counterMapped(i) || m.counterKnown[i]);
    TEST_ASSERT_EQUAL_UINT32(3240, m.counter[0]);
    TEST_ASSERT_EQUAL_UINT32(251, m.counter[1]);
    TEST_ASSERT_EQUAL_UINT32(691, m.counter[2]);
    TEST_ASSERT_EQUAL_UINT32(4552, m.counter[3]);
    TEST_ASSERT_EQUAL_UINT32(2751, m.counter[4]);
    TEST_ASSERT_EQUAL(UNIT_COUNT, UNIT_COUNTER_DEFS[4].kind);
    unit.answer = false;
    m.tick(62000);
    TEST_ASSERT_FALSE(m.counterKnown[0]); // unknown until the next read
    TEST_ASSERT_EQUAL(0, unit.ramWrites + unit.memoryWrites);
}

// A heat pump just powered up answers before it has loaded its counts: they read 0. Nothing is published (a
// lifetime total at 0 and back would count twice in Home Assistant's statistics); the unit is tried again a minute
// later, and ready once the counts are there.
void test_a_unit_just_powered_up_publishes_no_zero()
{
    MeterReader m = meterOn20002203();
    unit.setU32(0x08E6, 0);
    unit.setU32(0x36B2, 0);
    m.tick(1000);
    TEST_ASSERT_EQUAL(CONTROL_NO_ANSWER, m.status);
    TEST_ASSERT_FALSE(m.known);
    TEST_ASSERT_FALSE(m.counterKnown[0]);
    m.tick(1000 + METER_READ_INTERVAL_MS - 1);
    TEST_ASSERT_EQUAL(CONTROL_NO_ANSWER, m.status); // not tried yet
    unit.setU32(0x08E6, 18720); // loaded
    unit.setU32(0x36B2, 3240);
    m.tick(1000 + METER_READ_INTERVAL_MS);
    TEST_ASSERT_EQUAL(CONTROL_READY, m.status);
    TEST_ASSERT_EQUAL_UINT32(18720, m.heatKWh);
    TEST_ASSERT_EQUAL_UINT32(3240, m.counter[0]);
    // the unit restarts while ESPAltherma runs on: its counts read 0 again, unknown, not 0
    unit.setU32(0x08E6, 0);
    m.tick(1000 + 2 * METER_READ_INTERVAL_MS);
    TEST_ASSERT_EQUAL(CONTROL_READY, m.status);
    TEST_ASSERT_FALSE(m.known);
    TEST_ASSERT_FALSE(m.counterKnown[0]);
}

// A lifetime count read lower than one already seen (a glitch) keeps the higher one
void test_lifetime_counts_never_go_back()
{
    MeterReader m = meterOn20002203();
    m.tick(1000);
    TEST_ASSERT_EQUAL(CONTROL_READY, m.status);
    unit.setU32(0x3752, 2750); // lower than the 2751 seen
    unit.setU32(0x08E6, 18719);
    m.tick(1000 + METER_READ_INTERVAL_MS);
    TEST_ASSERT_EQUAL_UINT32(2751, m.counter[4]);
    TEST_ASSERT_TRUE(m.counterKnown[4]);
    TEST_ASSERT_EQUAL_UINT32(18720, m.heatKWh);
    TEST_ASSERT_TRUE(m.known);
    unit.setU32(0x3752, 2752);
    m.tick(1000 + 2 * METER_READ_INTERVAL_MS);
    TEST_ASSERT_EQUAL_UINT32(2752, m.counter[4]);
}

// 20002203: the heat and the electricity of each mode, read with the meter and kept in Wh: the heat floats to the
// Wh, the electricity counts as they are, the total in whole kWh. Lifetime totals like the others.
void test_the_energy_of_each_mode_is_read_on_20002203()
{
    MeterReader m = meterOn20002203();
    m.tick(1000);
    TEST_ASSERT_EQUAL(CONTROL_READY, m.status);
    for (size_t i = 5; i < UNIT_COUNTER_BOILER; i++)
    {
        TEST_ASSERT_TRUE(m.counterMapped(i) && m.counterKnown[i]);
        TEST_ASSERT_TRUE(unitCounterIsEnergy(UNIT_COUNTER_DEFS[i].kind));
    }
    TEST_ASSERT_UINT32_WITHIN(1, 12940600, m.counter[5]);
    TEST_ASSERT_UINT32_WITHIN(1, 4881800, m.counter[6]);
    TEST_ASSERT_EQUAL_UINT32(915000, m.counter[7]);
    TEST_ASSERT_EQUAL_UINT32(4272000, m.counter[8]);
    TEST_ASSERT_EQUAL_UINT32(2708262, m.counter[9]);
    TEST_ASSERT_EQUAL_UINT32(1362763, m.counter[10]);
    TEST_ASSERT_EQUAL_UINT32(153516, m.counter[11]);
    TEST_ASSERT_EQUAL_UINT32(47093, m.counter[12]);
    TEST_ASSERT_EQUAL_STRING("Unit meter: Electricity used, backup heater (kWh)", UNIT_COUNTER_DEFS[12].label);
    // a float that is not a count: unknown, the last value kept
    unit.setU32(0x3664, 0x7FC00000); // NaN
    unit.setFloat(0x36A6, -1.0f);
    m.tick(1000 + METER_READ_INTERVAL_MS);
    TEST_ASSERT_FALSE(m.counterKnown[6]);
    TEST_ASSERT_FALSE(m.counterKnown[7]);
    TEST_ASSERT_EQUAL_UINT32(915000, m.counter[7]);
    TEST_ASSERT_TRUE(m.counterKnown[5]);
    // the other softwares: the heat of each mode and the electricity total where the meter is mapped, the
    // electricity of each mode nowhere else
    for (size_t p = 0; p < CONTROL_PROFILE_COUNT; p++)
    {
        const ControlProfile &q = CONTROL_PROFILES[p];
        if (strcmp(q.softwareId, "20002203") == 0)
            continue;
        for (size_t i = 5; i < 8; i++)
            TEST_ASSERT_EQUAL_MESSAGE(q.ramHeatKwh != 0, unitCounterAddress(q.counters, i) != 0, q.softwareId);
        // 66F2: the word of the electricity total reads 0 in every dump of the one unit seen, so it is left out
        bool noElectricity = strcmp(q.softwareId, "66F2") == 0;
        TEST_ASSERT_EQUAL_MESSAGE(q.ramHeatKwh != 0 && !noElectricity, unitCounterAddress(q.counters, 8) != 0, q.softwareId);
        for (size_t i = 9; i < UNIT_COUNTER_BOILER; i++)
            TEST_ASSERT_EQUAL_UINT16(0, unitCounterAddress(q.counters, i));
    }
    TEST_ASSERT_EQUAL(0, unit.ramWrites + unit.memoryWrites);
}

// The Altherma Hybrid: the water pressure its gas boiler measures, a float in bar the hydro board keeps, read with
// the meter. The value of the moment: unknown as soon as a read gives none, never the last one kept.
void test_the_hybrid_reads_the_water_pressure_of_its_boiler()
{
    const ControlProfile &p = FakeUnit::profileFor("9051");
    TEST_ASSERT_EQUAL_STRING("9051", p.softwareId);
    TEST_ASSERT_EQUAL_HEX16(0x1E5C, p.ramWaterBar);
    unit.board(p);
    unit.setU32(p.ramHeatKwh, 37019);
    const uint8_t at15[4] = {0x99, 0x99, 0xB9, 0x3F}; // the bytes of an owner's dump with 1.5 bar on the display
    memcpy(unit.ram + 0x1E5C, at15, 4);
    MeterReader m;
    m.exchange = fakeExchange;
    m.tick(1000);
    TEST_ASSERT_EQUAL(CONTROL_READY, m.status);
    TEST_ASSERT_TRUE(m.waterBarMapped());
    TEST_ASSERT_TRUE(m.waterBarKnown);
    TEST_ASSERT_FLOAT_WITHIN(0.001f, 1.45f, m.waterBar);
    const uint8_t at20[4] = {0xAE, 0x47, 0x01, 0x40}; // the same unit refilled: 2.0 on the display
    memcpy(unit.ram + 0x1E5C, at20, 4);
    m.tick(1000 + METER_READ_INTERVAL_MS);
    TEST_ASSERT_TRUE(m.waterBarKnown);
    TEST_ASSERT_FLOAT_WITHIN(0.001f, 2.02f, m.waterBar);
    // not a pressure: nothing heard from the boiler yet (0), not a number, negative, beyond the safety valve
    const uint32_t bad[] = {0, 0x7FC00000, 0xBF800000, 0x40900000};
    unsigned long t = 1000 + METER_READ_INTERVAL_MS;
    for (uint32_t raw : bad)
    {
        unit.setU32(0x1E5C, raw);
        m.tick(t += METER_READ_INTERVAL_MS);
        TEST_ASSERT_FALSE(m.waterBarKnown);
    }
    unit.setFloat(0x1E5C, 4.0f);
    m.tick(t += METER_READ_INTERVAL_MS);
    TEST_ASSERT_TRUE(m.waterBarKnown);
    // a unit just powered up has no counts yet: the pressure is read all the same
    unit.setU32(p.ramHeatKwh, 0);
    unit.setFloat(0x1E5C, 1.8f);
    m.tick(t += METER_READ_INTERVAL_MS);
    TEST_ASSERT_FALSE(m.known);
    TEST_ASSERT_TRUE(m.waterBarKnown);
    TEST_ASSERT_FLOAT_WITHIN(0.001f, 1.8f, m.waterBar);
    // no answer: unknown
    unit.answer = false;
    m.tick(t += METER_READ_INTERVAL_MS);
    TEST_ASSERT_FALSE(m.waterBarKnown);
    TEST_ASSERT_EQUAL(0, unit.ramWrites + unit.memoryWrites);
    // only the Hybrid has a boiler: mapped nowhere else, and nothing read there
    for (size_t i = 0; i < CONTROL_PROFILE_COUNT; i++)
        TEST_ASSERT_EQUAL_MESSAGE(strcmp(CONTROL_PROFILES[i].softwareId, "9051") == 0, CONTROL_PROFILES[i].ramWaterBar != 0,
                                  CONTROL_PROFILES[i].softwareId);
    unit.reset();
    unit.board(FakeUnit::profileFor("18002904"));
    unit.setU32(FakeUnit::profileFor("18002904").ramHeatKwh, 79084);
    unit.setFloat(0x1E5C, 1.5f);
    MeterReader other;
    other.exchange = fakeExchange;
    other.tick(1000);
    TEST_ASSERT_EQUAL(CONTROL_READY, other.status);
    TEST_ASSERT_FALSE(other.waterBarMapped());
    TEST_ASSERT_FALSE(other.waterBarKnown);
    // the Hybrid is one software: the two bytes of its registry the other way round are not another one
    for (size_t i = 0; i < CONTROL_PROFILE_COUNT; i++)
        TEST_ASSERT_TRUE(strcmp(CONTROL_PROFILES[i].softwareId, "5190") != 0);
}

// The Altherma Hybrid: the operating hours of its gas boiler in space heating and in hot water, two lifetime
// counts read with the compressor's. The figures are two owners' memory dumps, equal to their interfaces'.
void test_the_hybrid_reads_the_hours_of_its_boiler()
{
    const ControlProfile &p = FakeUnit::profileFor("9051");
    TEST_ASSERT_EQUAL(15, UNIT_COUNTER_COUNT);
    TEST_ASSERT_EQUAL(13, UNIT_COUNTER_BOILER);
    TEST_ASSERT_EQUAL_STRING("Unit meter: Boiler hours, space heating (h)", UNIT_COUNTER_DEFS[UNIT_COUNTER_BOILER].label);
    TEST_ASSERT_EQUAL_STRING("Unit meter: Boiler hours, hot water (h)", UNIT_COUNTER_DEFS[UNIT_COUNTER_BOILER + 1].label);
    TEST_ASSERT_EQUAL(UNIT_HOURS, UNIT_COUNTER_DEFS[UNIT_COUNTER_BOILER].kind);
    TEST_ASSERT_EQUAL(UNIT_HOURS, UNIT_COUNTER_DEFS[UNIT_COUNTER_BOILER + 1].kind);
    TEST_ASSERT_EQUAL_HEX16(0x180A, unitCounterAddress(p.counters, UNIT_COUNTER_BOILER));
    TEST_ASSERT_EQUAL_HEX16(0x1778, unitCounterAddress(p.counters, UNIT_COUNTER_BOILER + 1));
    TEST_ASSERT_EQUAL_HEX16(0, unitCounterAddress(p.counters, UNIT_COUNTER_COUNT)); // beyond the list: none
    unit.board(p);
    unit.setU32(p.ramHeatKwh, 10121);
    unit.setU32(0x17F6, 4616);       // the compressor's hours in space heating
    unit.setFloat(0x1806, 9591.8f);  // the heat of that mode, the four bytes before the boiler's hours
    unit.setU32(0x180A, 1544);       // an EHYHBH05AAV3: 1552 h on its interface a day later
    unit.setU32(0x1788, 107);        // the compressor's hours in hot water
    unit.setU32(0x1778, 234);        // 234 h on its interface
    MeterReader m;
    m.exchange = fakeExchange;
    m.tick(1000);
    TEST_ASSERT_EQUAL(CONTROL_READY, m.status);
    TEST_ASSERT_TRUE(m.counterMapped(UNIT_COUNTER_BOILER) && m.counterKnown[UNIT_COUNTER_BOILER]);
    TEST_ASSERT_TRUE(m.counterMapped(UNIT_COUNTER_BOILER + 1) && m.counterKnown[UNIT_COUNTER_BOILER + 1]);
    TEST_ASSERT_EQUAL_UINT32(1544, m.counter[UNIT_COUNTER_BOILER]);
    TEST_ASSERT_EQUAL_UINT32(234, m.counter[UNIT_COUNTER_BOILER + 1]);
    TEST_ASSERT_EQUAL_UINT32(4616, m.counter[0]); // the compressor's stay their own
    TEST_ASSERT_EQUAL_UINT32(107, m.counter[2]);
    TEST_ASSERT_UINT32_WITHIN(1, 9591800, m.counter[5]);
    // the other unit, an EHYHBX08AAV3: 1592 and 147 h on its interface two hours after the dump
    unit.setU32(0x180A, 1591);
    unit.setU32(0x1778, 147);
    m.tick(1000 + METER_READ_INTERVAL_MS);
    TEST_ASSERT_EQUAL_UINT32(1591, m.counter[UNIT_COUNTER_BOILER]);
    TEST_ASSERT_EQUAL_UINT32(234, m.counter[UNIT_COUNTER_BOILER + 1]); // a lifetime count never goes down
    // the electricity of each mode is not placed on this software
    for (size_t i = 9; i < UNIT_COUNTER_BOILER; i++)
        TEST_ASSERT_FALSE(m.counterMapped(i));
    TEST_ASSERT_EQUAL(0, unit.ramWrites + unit.memoryWrites);
    // only the Hybrid has a boiler
    for (size_t i = 0; i < CONTROL_PROFILE_COUNT; i++)
        for (size_t k = UNIT_COUNTER_BOILER; k < UNIT_COUNTER_COUNT; k++)
            TEST_ASSERT_EQUAL_MESSAGE(strcmp(CONTROL_PROFILES[i].softwareId, "9051") == 0,
                                      unitCounterAddress(CONTROL_PROFILES[i].counters, k) != 0, CONTROL_PROFILES[i].softwareId);
}

// What the controls hold is saved in the board's flash once unchanged for ten minutes, an hour at most after the
// first unsaved change while it keeps moving, and at once when asked (a hold that ends)
void test_held_values_are_saved_late_and_seldom()
{
    DeferredSave d;
    TEST_ASSERT_FALSE(d.due(0));
    d.touch(1000, false);
    TEST_ASSERT_FALSE(d.due(1000 + CONTROL_HOLD_SAVE_STABLE_MS - 1));
    TEST_ASSERT_TRUE(d.due(1000 + CONTROL_HOLD_SAVE_STABLE_MS));
    TEST_ASSERT_FALSE(d.due(1000 + 2 * CONTROL_HOLD_SAVE_STABLE_MS)); // once
    // an automation changing it every five minutes: one save an hour, not twelve
    int saves = 0;
    for (unsigned long t = 0; t < 4 * 3600000UL; t += 60000UL)
    {
        if (t % 300000UL == 0)
            d.touch(t, false);
        if (d.due(t))
            saves++;
    }
    TEST_ASSERT_EQUAL(3, saves); // at 1 h, 2 h 05 and 3 h 10: an hour after the first unsaved change each time
    d.touch(5 * 3600000UL, true);
    TEST_ASSERT_TRUE(d.due(5 * 3600000UL)); // a hold that ends: at once
}

// The event history takes a change at once when the last recorded one is older than ten minutes, counts the ones
// in between and tells them in one line afterwards
void test_frequent_changes_make_few_events()
{
    ChangeLog l;
    unsigned n = 0;
    TEST_ASSERT_TRUE(l.changed(30, 1000));
    TEST_ASSERT_FALSE(l.flush(2000, n));
    TEST_ASSERT_FALSE(l.changed(31, 120000));
    TEST_ASSERT_FALSE(l.changed(33, 240000));
    TEST_ASSERT_FALSE(l.flush(1000 + CONTROL_EVENT_EVERY_MS - 1, n));
    TEST_ASSERT_TRUE(l.flush(1000 + CONTROL_EVENT_EVERY_MS, n));
    TEST_ASSERT_EQUAL(2, n);
    TEST_ASSERT_EQUAL_FLOAT(33, l.last);
    TEST_ASSERT_FALSE(l.flush(1000 + 2 * CONTROL_EVENT_EVERY_MS, n)); // nothing counted since
    TEST_ASSERT_FALSE(l.changed(34, 1000 + CONTROL_EVENT_EVERY_MS + 5000)); // within ten minutes of the summary line
    TEST_ASSERT_TRUE(l.changed(35, 1000 + 3 * CONTROL_EVENT_EVERY_MS));    // a change by hand, long after: at once
}

int main(int, char **)
{
    UNITY_BEGIN();
    RUN_TEST(test_frame_bytes);
    RUN_TEST(test_identifies_the_unit);
    RUN_TEST(test_refuses_an_unknown_software);
    RUN_TEST(test_refuses_without_the_curve_mode);
    RUN_TEST(test_no_answer);
    RUN_TEST(test_a_unit_just_powered_up_is_tried_again_soon);
    RUN_TEST(test_the_installer_settings_are_read_on_20002203);
    RUN_TEST(test_a_unit_never_ready_is_tried_at_the_check_interval_in_the_end);
    RUN_TEST(test_applies_then_saves);
    RUN_TEST(test_reads_the_effective_target_after_a_write);
    RUN_TEST(test_saves_at_most_every_five_minutes);
    RUN_TEST(test_clamps_to_the_limits_of_the_unit);
    RUN_TEST(test_a_value_already_saved_is_not_written_again);
    RUN_TEST(test_stops_when_the_interface_leaves_the_curve_mode);
    RUN_TEST(test_reads_back_a_change_made_on_the_interface);
    RUN_TEST(test_leaving_water_identifies_with_its_own_curve);
    RUN_TEST(test_leaving_water_writes_its_own_words_and_bytes);
    RUN_TEST(test_every_other_software_writes_its_own_addresses);
    RUN_TEST(test_restores_the_original_curve);
    RUN_TEST(test_restore_from_the_saved_original_keeps_the_memory_interval);
    RUN_TEST(test_ram_only_never_writes_the_memory);
    RUN_TEST(test_ram_only_writes_the_target_again_after_the_unit_restarts);
    RUN_TEST(test_ram_only_restore_releases_without_writing_the_memory);
    RUN_TEST(test_ram_only_off_saves_the_held_target);
    RUN_TEST(test_ram_only_hold_ends_when_the_curve_mode_is_left);
    RUN_TEST(test_ram_only_hold_survives_a_unit_that_does_not_answer);
    RUN_TEST(test_ram_only_hold_ends_with_another_software);
    RUN_TEST(test_ram_only_hold_from_the_saved_configuration);
    RUN_TEST(test_ram_only_hold_is_written_within_the_limits);
    RUN_TEST(test_17014004_takes_the_leaving_water_mode_from_the_setpoint_mode_byte);
    RUN_TEST(test_17014002_takes_both_modes_from_the_setpoint_mode_byte);
    RUN_TEST(test_ram_only_hold_ends_when_nobody_refreshes_it);
    RUN_TEST(test_ram_only_hold_timeout_off_and_after_a_restart);
    RUN_TEST(test_hold_timeout_leaves_a_saved_target_alone);
    RUN_TEST(test_ram_only_opens_the_leaving_water_range_to_the_units_own);
    RUN_TEST(test_cooling_target_writes_its_own_curve_on_20002203);
    RUN_TEST(test_additional_zone_target_writes_its_own_curve_on_20002203);
    RUN_TEST(test_cooling_and_additional_zone_only_where_mapped);
    RUN_TEST(test_power_limit_retries_early_with_backoff_and_keeps_restored_request);
    RUN_TEST(test_power_limit_retry_at_time_zero_does_not_flood_the_bus_and_reset_is_immediate);
    RUN_TEST(test_power_limit_retry_is_capped_and_ready_failure_restarts_short_backoff);
    RUN_TEST(test_power_limit_rejects_unloaded_or_implausible_ram_without_writes);
    RUN_TEST(test_power_limit_revalidates_ram_before_new_write_and_release);
    RUN_TEST(test_power_limit_kind_change_drops_hold_instead_of_reinterpreting_kw_as_amps);
    RUN_TEST(test_power_limit_reapply_clamps_a_previously_held_value);
    RUN_TEST(test_dhw_low_range_only_on_verified_software_in_ram_only);
    RUN_TEST(test_dhw_low_target_clamps_and_restores_without_persistent_writes);
    RUN_TEST(test_dhw_low_target_reaches_41_on_20017704);
    RUN_TEST(test_dhw_low_hold_gives_the_units_curve_back_when_ram_only_is_disabled);
    RUN_TEST(test_dhw_hold_within_the_memory_range_is_saved_when_ram_only_is_disabled);
    RUN_TEST(test_dhw_reheat_setpoint_follows_a_target_held_in_ram_on_20017702);
    RUN_TEST(test_dhw_reheat_setpoint_is_left_alone_with_the_target_saved_in_the_memory);
    RUN_TEST(test_dhw_reheat_setpoint_goes_back_when_ram_only_is_disabled);
    RUN_TEST(test_dhw_reheat_setpoint_reloaded_by_the_unit_is_recorded_after_an_esp_restart);
    RUN_TEST(test_dhw_reheat_setpoint_kept_by_the_caller_is_restored_after_an_esp_restart);
    RUN_TEST(test_dhw_low_hold_returns_after_ram_is_reloaded_and_esp_restarts);
    RUN_TEST(test_power_limit_applies_and_releases);
    RUN_TEST(test_power_limit_switched_on_without_a_value_takes_the_units_own_limit);
    RUN_TEST(test_power_limit_off_puts_the_installers_limitation_back);
    RUN_TEST(test_power_limit_resumed_after_a_restart_keeps_what_was_remembered);
    RUN_TEST(test_power_limit_enable_byte_lost_is_written_again);
    RUN_TEST(test_power_limit_option_switched_off_releases_first);
    RUN_TEST(test_request_arriving_during_a_tick_is_kept);
    RUN_TEST(test_one_lost_reply_is_asked_again);
    RUN_TEST(test_lost_software_reply_does_not_make_another_board_of_the_unit);
    RUN_TEST(test_original_curve_is_recorded_before_a_write_that_fails_halfway);
    RUN_TEST(test_original_curve_comes_from_the_units_memory);
    RUN_TEST(test_restore_of_a_curve_out_of_range_writes_nothing);
    RUN_TEST(test_restore_of_a_hold_without_a_recorded_curve_takes_the_memorys);
    RUN_TEST(test_option_switched_off_puts_the_units_curve_back_first);
    RUN_TEST(test_power_limit_is_applied_again_after_the_unit_restarts);
    RUN_TEST(test_power_limit_restored_and_current_kind);
    RUN_TEST(test_power_limit_on_every_mapped_board);
    RUN_TEST(test_a_board_without_the_L_command_is_identified_by_registry_0x60);
    RUN_TEST(test_the_memory_is_read_in_the_ram_when_its_command_gets_no_answer);
    RUN_TEST(test_software_1900C604_and_23001602_from_their_owners_dumps);
    RUN_TEST(test_software_66F2_from_its_owners_dump);
    RUN_TEST(test_software_9652_from_its_owners_dumps);
    RUN_TEST(test_a_board_deaf_after_the_software_command_is_asked_again_after_a_pause);
    RUN_TEST(test_a_known_board_without_the_L_command_is_not_sent_it_again);
    RUN_TEST(test_a_new_hold_is_published);
    RUN_TEST(test_a_counter_stays_known_while_it_is_read_again);
    RUN_TEST(test_the_unit_energy_meter_is_read_where_mapped);
    RUN_TEST(test_the_unit_model_name_is_read_from_the_memory);
    RUN_TEST(test_every_mapped_software_reads_its_meter_and_counters);
    RUN_TEST(test_the_unit_counters_are_read_with_the_meter);
    RUN_TEST(test_the_hybrid_reads_the_water_pressure_of_its_boiler);
    RUN_TEST(test_the_hybrid_reads_the_hours_of_its_boiler);
    RUN_TEST(test_a_unit_just_powered_up_publishes_no_zero);
    RUN_TEST(test_lifetime_counts_never_go_back);
    RUN_TEST(test_the_energy_of_each_mode_is_read_on_20002203);
    RUN_TEST(test_held_values_are_saved_late_and_seldom);
    RUN_TEST(test_frequent_changes_make_few_events);
    return UNITY_END();
}
