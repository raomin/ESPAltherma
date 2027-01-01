#pragma once
#include "topics.h"

// The same thermostat follows the reported setpoint until the experimental
// control is ready. Only the latter has a command topic and curve attributes.
inline int climateDiscovery(char *json, size_t size, const MqttTopics &topics, int k,
                            bool writable, int low, int high)
{
  const char *names[TOPICS_CLIMATE_COUNT] = {"Hot water", "Leaving water"};
  char commands[220] = "";
  if (writable)
    snprintf(commands, sizeof(commands), "\"temperature_command_topic\":\"%s\",\"json_attr_t\":\"%s\",",
             topics.ctlSet[k], topics.ctlAttrs[k]);
  return snprintf(json, size,
    "{\"name\":\"%s\",\"uniq_id\":\"%s_climate\",\"def_ent_id\":\"climate.%s\","
    "\"temperature_state_topic\":\"%s\",\"current_temperature_topic\":\"%s\",%s"
    "\"temperature_unit\":\"C\",\"precision\":0.1,\"temp_step\":1,\"min_temp\":%d,\"max_temp\":%d,"
    "\"modes\":[\"heat\"],\"avty_t\":\"%s\",\"pl_avail\":\"Online\",\"pl_not_avail\":\"Offline\","
    "\"dev\":{\"ids\":\"%s\",\"name\":\"%s\"}}",
    names[k], topics.ctlUniq[k], topics.ctlUniq[k],
    writable ? topics.ctlState[k] : topics.climateReading[k], topics.climateCurrent[k], commands,
    writable ? low : 0, writable ? high : 90, topics.lwt, topics.deviceId, topics.deviceName);
}
