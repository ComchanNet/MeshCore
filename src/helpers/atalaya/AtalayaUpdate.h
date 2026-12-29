#pragma once

#include <stdint.h>
#include <string.h>
#include "AtalayaText.h"

// Newer firmware for this device: what `ota check` found, and when to look again. Pure.
namespace atalaya {

struct UpdateFacts {
  bool able = false;          // this build fetches its own updates
  bool cable = false;         // the one it found needs a cable
  char version[40] = {0};     // newer firmware than this, empty: none, or not looked yet
  int64_t checked_at = 0;     // when it last got an answer, in ms since 1970. 0: never
  char problem[100] = {0};    // why it could not look the last time
  char failed[140] = {0};     // why the last update did not happen

  bool operator==(const UpdateFacts& o) const {
    return able == o.able && cable == o.cable && strcmp(version, o.version) == 0 && checked_at == o.checked_at &&
           strcmp(problem, o.problem) == 0 && strcmp(failed, o.failed) == 0;
  }
};

inline const char* withoutErr(const char* reply) { return strncmp(reply, "ERR: ", 5) == 0 ? reply + 5 : reply; }

// Reads a reply of ESP32Board::otaCheck(). False: the check still runs, or could not start now.
inline bool readUpdateCheck(const char* reply, int64_t epoch_ms, UpdateFacts& facts) {
  if (reply[0] == '[') {   // "[12s ago] ..."
    const char* rest = strstr(reply, "] ");
    if (rest) reply = rest + 2;
  }
  if (strncmp(reply, "OTA check ", 10) == 0 || strstr(reply, "retry check later")) return false;
  const bool newer = strncmp(reply, "update available: ", 18) == 0;
  const char* to = newer ? strstr(reply, "-> ") : nullptr;
  if (to) {
    // "v1.19.0.2 (5acfdd7) (1 behind) [partition change: cable flash]"
    char version[sizeof(facts.version)];
    const size_t n = strcspn(to + 3, " ");
    const size_t length = n < sizeof(version) ? n : sizeof(version) - 1;
    memcpy(version, to + 3, length);
    version[length] = 0;
    copyText(facts.version, sizeof(facts.version), version);
    facts.cable = strstr(to, "cable flash") != nullptr;
  } else if (strncmp(reply, "up to date", 10) == 0) {
    facts.version[0] = 0;
    facts.cable = false;
  } else {
    copyText(facts.problem, sizeof(facts.problem), withoutErr(reply));
    return true;   // what it found before may still be so
  }
  facts.problem[0] = 0;
  facts.checked_at = epoch_ms;
  return true;
}

// When to look. The clock runs only while the edge is online: due() is not asked otherwise.
class UpdateWatch {
 public:
  static const uint32_t kFirstMs = 2 * 60000;        // after a start, when the brokers are connected
  static const uint32_t kPollMs = 3000;              // for the result of a check that runs
  static const uint32_t kEveryMs = 6 * 3600000;
  static const uint32_t kAgainMs = 3600000;          // after it could not look

  // True: check now, and hand over the reply. `channel`: another one has other firmware.
  bool due(uint32_t now, uint8_t channel) {
    if (!_started) { _started = true; _channel = channel; in(kFirstMs, now); }
    if (channel != _channel) { _channel = channel; in(0, now); }
    return now - _since >= _wait;
  }
  void took(const char* reply, uint32_t now, int64_t epoch_ms, UpdateFacts& facts) {
    const bool done = readUpdateCheck(reply, epoch_ms, facts);
    in(!done ? kPollMs : facts.problem[0] ? kAgainMs : kEveryMs, now);
  }
  // Something changed, or somebody asked: look soon.
  void soon(uint32_t now) { _started = true; in(kPollMs, now); }

 private:
  void in(uint32_t ms, uint32_t now) { _since = now; _wait = ms; }
  bool _started = false;
  uint8_t _channel = 0;
  uint32_t _since = 0, _wait = 0;
};

}  // namespace atalaya
