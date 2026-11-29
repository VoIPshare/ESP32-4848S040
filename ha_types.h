#ifndef __HA_TYPES_H__
#define __HA_TYPES_H__

#include <stdint.h>

// In a header for the same reason as calendar_types.h: Arduino hoists the
// prototypes of homeassistant.ino's functions above the tab's content, so a
// struct they take must already be declared there.
struct HaEntity
{
  char id[48];
  char name[32];
  char raw[24];    // HA's state, e.g. "on", "21.5"
  char unit[12];
  char dclass[20]; // device_class (alarms: picks the banner text)
  char state[40];  // raw + unit, for the tile
  bool ok;
  int8_t active;   // alarms: -1 unknown, 0 normal, 1 alarming
};

#endif
