#ifndef ESPALTHERMA_STATUSLED_H
#define ESPALTHERMA_STATUSLED_H

#include <stdint.h>

// The status light of the boards that have one RGB LED and no screen (the M5Stack Atom Lite): it breathes, and its
// colour says how the board is doing.
//   blue   all is well: on the network, the broker connected when one is set, the heat pump answering
//   amber  on the network, but the broker or the heat pump does not answer
//   red    no network (the setup access point is up, or the board is looking for its Wi-Fi)
// Pure logic: the caller gives the state and the time, and writes the colour to the LED.

enum StatusLedState
{
  STATUS_LED_OK,
  STATUS_LED_ATTENTION,
  STATUS_LED_OFFLINE
};

struct StatusLedColor
{
  uint8_t r, g, b;
};

#define STATUS_LED_PERIOD_MS 4000UL // one breath
#define STATUS_LED_PEAK 40          // of 255: the Atom's LED is bright, and it sits in a plant room at night
#define STATUS_LED_FLOOR 2          // never quite off: a dark LED reads as a dead board

inline StatusLedState statusLedState(bool online, bool brokerWanted, bool brokerUp, bool heatPumpAnswers)
{
  if (!online)
    return STATUS_LED_OFFLINE;
  if ((brokerWanted && !brokerUp) || !heatPumpAnswers)
    return STATUS_LED_ATTENTION;
  return STATUS_LED_OK;
}

// Brightness of the breath at that time: up for half the period, down for the other, eased at both ends (a
// straight ramp looks like a blink at the bottom)
inline uint8_t statusLedLevel(unsigned long ms)
{
  unsigned long half = STATUS_LED_PERIOD_MS / 2;
  unsigned long phase = ms % STATUS_LED_PERIOD_MS;
  unsigned long x = phase < half ? phase : STATUS_LED_PERIOD_MS - phase; // 0 .. half
  unsigned long level = STATUS_LED_FLOOR + (STATUS_LED_PEAK - STATUS_LED_FLOOR) * x * x / (half * half);
  return (uint8_t)level;
}

inline StatusLedColor statusLedColor(StatusLedState state, uint8_t level)
{
  switch (state)
  {
  case STATUS_LED_OK:
    return {0, 0, level};
  case STATUS_LED_ATTENTION:
    return {level, (uint8_t)(level * 2 / 5), 0};
  default:
    return {level, 0, 0};
  }
}

#endif
