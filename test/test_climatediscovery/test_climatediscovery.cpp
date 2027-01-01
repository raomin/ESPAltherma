#include <unity.h>
#include <ArduinoJson.h>
#include "climatediscovery.h"

void setUp() {}
void tearDown() {}

void test_read_only_water_targets()
{
  MqttTopics t;
  t.init("espaltherma");
  TEST_ASSERT_EQUAL_STRING("homeassistant/climate/espAltherma/dhw_target/config", t.cfgClimate[0]);
  TEST_ASSERT_EQUAL_STRING("homeassistant/climate/espAltherma/lwt_target/config", t.cfgClimate[1]);
  for (int k = 0; k < TOPICS_CLIMATE_COUNT; k++)
  {
    char json[1400];
    climateDiscovery(json, sizeof(json), t, k, false, 0, 90);
    JsonDocument doc;
    TEST_ASSERT_FALSE(deserializeJson(doc, json));
    TEST_ASSERT_EQUAL_STRING(k ? "climate.espaltherma_lwt_target" : "climate.espaltherma_dhw_target", doc["def_ent_id"].as<const char *>());
    TEST_ASSERT_EQUAL_STRING(t.climateReading[k], doc["temperature_state_topic"].as<const char *>());
    TEST_ASSERT_EQUAL_STRING(t.climateCurrent[k], doc["current_temperature_topic"].as<const char *>());
    TEST_ASSERT_TRUE(doc["temperature_command_topic"].isNull());
    TEST_ASSERT_TRUE(doc["json_attr_t"].isNull());
    TEST_ASSERT_EQUAL_STRING("heat", doc["modes"][0].as<const char *>());
  }
}

void test_adjustable_targets_share_number_topics_and_limits()
{
  MqttTopics t;
  t.init("heatpump/ground_floor/altherma_3");
  for (int k = 0; k < TOPICS_CLIMATE_COUNT; k++)
  {
    char json[1400];
    int n = climateDiscovery(json, sizeof(json), t, k, true, 25, 55);
    TEST_ASSERT_TRUE(n > 0 && n < (int)sizeof(json));
    JsonDocument doc;
    TEST_ASSERT_FALSE(deserializeJson(doc, json));
    TEST_ASSERT_EQUAL_STRING(t.ctlState[k], doc["temperature_state_topic"].as<const char *>());
    TEST_ASSERT_EQUAL_STRING(t.ctlSet[k], doc["temperature_command_topic"].as<const char *>());
    TEST_ASSERT_EQUAL_STRING(t.ctlAttrs[k], doc["json_attr_t"].as<const char *>());
    TEST_ASSERT_EQUAL_STRING(t.lwt, doc["avty_t"].as<const char *>());
    TEST_ASSERT_EQUAL_STRING(t.deviceId, doc["dev"]["ids"].as<const char *>());
    TEST_ASSERT_EQUAL_INT(25, doc["min_temp"].as<int>());
    TEST_ASSERT_EQUAL_INT(55, doc["max_temp"].as<int>());
    TEST_ASSERT_EQUAL_INT(1, doc["temp_step"].as<int>());
  }
}

int main()
{
  UNITY_BEGIN();
  RUN_TEST(test_read_only_water_targets);
  RUN_TEST(test_adjustable_targets_share_number_topics_and_limits);
  return UNITY_END();
}
