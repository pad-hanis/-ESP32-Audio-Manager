#pragma once

#include <Arduino.h>
#include <stdint.h>

// Shared project types are kept in a real header so Arduino IDE's
// automatic prototype generation sees complete declarations before it
// emits prototypes for functions that use these types.

struct AlarmItem
{
  uint32_t id;
  String name;
  String time;       // HH:MM
  String file;       // absolute path to an MP3 on the SD card
  uint8_t daysMask;  // bit 0=Saturday ... bit 6=Friday
  String date;       // YYYY-MM-DD for one-time alarms, empty for recurring alarms
  uint8_t repeatCount;
  float gain;
  bool enabled;
  String lastFired;  // persisted minute key to avoid duplicate firing after reset
  String endTime;
  uint8_t relayMask;
};

enum AudioCommandType : uint8_t
{
  AC_PLAY, AC_PAUSE, AC_STOP, AC_NEXT, AC_PREVIOUS, AC_PLAY_INDEX,
  AC_SEEK, AC_TOGGLE, AC_ALARM, AC_SET_VOLUME, AC_SELECT_INDEX
};

struct AudioCommand
{
  AudioCommandType type;
  int32_t value;
  uint32_t bytePosition;
  float gain;
  uint8_t repeats;
  bool acknowledge;
  char path[192];
};
