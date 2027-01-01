#ifndef ESPALTHERMA_LIMITWATCH_H
#define ESPALTHERMA_LIMITWATCH_H

#include <math.h>

// A power limit from ESPAltherma that keeps the unit from heating. Under a limit that is too low for a start the
// unit asks for heat, leaves the compressor off, keeps the backup heater off too (the limit counts the whole unit)
// and raises no error: 70 minutes without heat on an owner's 10 kW unit at 1.6 kW, with nothing to tell him (#723).
// Pure logic: the caller gives what the unit reports at each poll. Nothing is changed on the unit; `blocked` is
// shown on the page and in Home Assistant, and written once in the event history.
#define LIMIT_WATCH_MS (15UL * 60 * 1000) // the compressor's own waiting time after a stop is a few minutes

struct LimitWatch
{
  bool blocked = false;
  bool changed = false; // `blocked` moved: the caller publishes it, and clears this
  bool counting = false;
  unsigned long since = 0;

  // limitOn: a limit from here is applied. heatAsked: the indoor unit's thermostat, 1 on, 0 off, -1 not known.
  // inv: the compressor's speed, NAN when not known.
  void update(bool limitOn, int heatAsked, float inv, unsigned long now)
  {
    bool held = limitOn && heatAsked == 1 && !isnan(inv) && inv == 0;
    if (!held)
    {
      counting = false;
      if (blocked)
      {
        blocked = false;
        changed = true;
      }
      return;
    }
    if (!counting)
    {
      counting = true;
      since = now;
    }
    else if (!blocked && now - since >= LIMIT_WATCH_MS)
    {
      blocked = true;
      changed = true;
    }
  }
};

#endif
