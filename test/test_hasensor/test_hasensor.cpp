#include <unity.h>
#include <ArduinoJson.h>
#include "../../src/homeassistant.cpp"

void test_compact_extra_metadata_preserves_discovery()
{
    const HaSensor sensors[] = {
        {"Stats: Heat output (kW)", ESP_SENSOR_POWER_KW},
        {"Unit meter: Heat produced (kWh)", ESP_SENSOR_ENERGY_KWH},
        {"E0: INV current (A)", -1, 105},
        {"Unit model", ESP_SENSOR_TEXT},
        {"Unit meter: Compressor hours (h)", ESP_SENSOR_HOURS},
        {"Boiler water pressure (bar)", ESP_SENSOR_BAR},
    };
    for (const HaSensor &sensor : sensors)
    {
        LabelDef original(-1, -1, sensor.convid, -1, sensor.dataType, sensor.label);
        std::string expected = makeSensorJson(original, false);
        TEST_ASSERT_EQUAL_STRING(expected.c_str(), makeSensorJson(sensor.definition(), false).c_str());
    }
    TEST_ASSERT_TRUE(sizeof(HaSensor) < sizeof(LabelDef));
    // the boiler's water pressure: a measurement in bar, "None" while the board has no value
    std::string bar = makeSensorJson(HaSensor("Boiler water pressure (bar)", ESP_SENSOR_BAR).definition(), false);
    TEST_ASSERT_NOT_NULL(strstr(bar.c_str(), "\"dev_cla\":\"pressure\""));
    TEST_ASSERT_NOT_NULL(strstr(bar.c_str(), "\"unit_of_meas\":\"bar\""));
    TEST_ASSERT_NOT_NULL(strstr(bar.c_str(), "\"stat_cla\":\"measurement\""));
    TEST_ASSERT_NOT_NULL(strstr(bar.c_str(), "is not none else None"));
}

void test_extra_components_are_removed_when_disabled()
{
    const HaSensor sensor[] = {{"Stats: Heat output (kW)", ESP_SENSOR_POWER_KW}};
    haExtraLabels = sensor;
    haExtraCount = 1;
    HaAnnounced announced;
    announced.sent(haComponents(nullptr, 0));
    haExtraCount = 0;
    std::vector<HaComponent> removed = announced.removed(haComponents(nullptr, 0));
    TEST_ASSERT_EQUAL(1, removed.size());
    TEST_ASSERT_EQUAL_STRING(makeJsonKey(sensor[0].label).c_str(), removed[0].key.c_str());
    haExtraLabels = nullptr;
}

// #729: every entity follows the will, given once at the root of the device payload, and none carries an
// expiry: the readings the board keeps through a heat pump restart (#714) must not read "unavailable".
static void appendTo(void *ctx, const char *data, size_t len) { static_cast<std::string *>(ctx)->append(data, len); }

void test_device_payload_gives_availability_once_and_no_expiry()
{
    const char *lwt = haLwtTopic;
    const char *attr = haAttrTopic;
    haLwtTopic = "cellar/LWT"; // a configured base topic, not the default
    haAttrTopic = "cellar/ATTR";
    const LabelDef labels[] = {
        LabelDef(0x60, 2, 105, 2, 1, "Leaving water temp. before BUH (R1T)"),
        LabelDef(0x30, 0, 307, 1, -1, "Compressor"), // a binary sensor
    };
    const std::vector<HaComponent> removed = {{"old_value", "sensor"}};
    std::string json;
    const size_t length = streamDeviceDiscoveryPayload(labels, 2, appendTo, &json, &removed);
    haLwtTopic = lwt;
    haAttrTopic = attr;

    TEST_ASSERT_EQUAL(length, json.size());
    TEST_ASSERT_NULL(strstr(json.c_str(), "exp_aft"));
    JsonDocument doc;
    TEST_ASSERT_TRUE(deserializeJson(doc, json) == DeserializationError::Ok);
    TEST_ASSERT_EQUAL_STRING("cellar/LWT", doc["avty_t"].as<const char *>());
    TEST_ASSERT_EQUAL_STRING("Online", doc["pl_avail"].as<const char *>());
    TEST_ASSERT_EQUAL_STRING("Offline", doc["pl_not_avail"].as<const char *>());
    TEST_ASSERT_EQUAL_STRING("cellar/ATTR", doc["stat_t"].as<const char *>());

    // Home Assistant merges each shared option on its own: one set in a component overrides the root's for that
    // entity, and "avty" next to the root's "avty_t" makes the component invalid
    const char *ownAvailability[] = {"avty_t", "avty", "avty_tpl", "avty_mode", "pl_avail", "pl_not_avail", "exp_aft"};
    JsonObject cmps = doc["cmps"].as<JsonObject>();
    bool sawBinary = false;
    size_t announced = 0;
    for (JsonPair cmp : cmps)
    {
        JsonObject c = cmp.value().as<JsonObject>();
        const char *key = cmp.key().c_str();
        for (const char *option : ownAvailability)
            TEST_ASSERT_TRUE_MESSAGE(c[option].isNull(), key);
        if (c["uniq_id"].isNull())
            continue; // a removed value: its platform only
        announced++;
        sawBinary |= c["p"] == "binary_sensor";
    }
    TEST_ASSERT_TRUE(sawBinary);
    TEST_ASSERT_EQUAL(6, announced); // WifiRSSI, FreeMem, Uptime and IP, then the two values
    TEST_ASSERT_FALSE(cmps["old_value"].isNull());
}

int main(int, char **)
{
    UNITY_BEGIN();
    RUN_TEST(test_compact_extra_metadata_preserves_discovery);
    RUN_TEST(test_extra_components_are_removed_when_disabled);
    RUN_TEST(test_device_payload_gives_availability_once_and_no_expiry);
    return UNITY_END();
}
