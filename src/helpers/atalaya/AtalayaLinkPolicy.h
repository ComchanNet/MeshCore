#pragma once

#include <stdint.h>
#include <stdio.h>
#include <string.h>

// When the edge tries again, and what it says about itself meanwhile. Pure: times are arguments.
namespace atalaya {

enum class LinkState : uint8_t {
  Off,
  NotSetUp,
  WaitingForNetwork,
  WaitingForTime,
  Connecting,
  Online,
  KeyRefused,
  VersionRefused,
};

inline const char* linkStateName(LinkState s) {
  switch (s) {
    case LinkState::Off: return "off";
    case LinkState::NotSetUp: return "not set up";
    case LinkState::WaitingForNetwork: return "waiting for network";
    case LinkState::WaitingForTime: return "waiting for time";
    case LinkState::Connecting: return "connecting";
    case LinkState::Online: return "online";
    case LinkState::KeyRefused: return "key refused";
    case LinkState::VersionRefused: return "version refused";
  }
  return "";
}

namespace CloseCode {
static const uint16_t Normal = 1000;
static const uint16_t GoingAway = 1001;
static const uint16_t ServiceRestart = 1012;
static const uint16_t Replaced = 4000;
static const uint16_t Revoked = 4001;
static const uint16_t UnsupportedVersion = 4426;
static const uint16_t TooManyMessages = 4429;
}  // namespace CloseCode

static const uint32_t kNever = 0xFFFFFFFFu;
static const uint32_t kStableMs = 30000;

// 1 s, 2 s, 4 s ... 60 s, each between half of that and all of it, so that the edges of a server
// that restarts do not come back together.
inline uint32_t backoffDelay(uint8_t attempt, uint32_t random) {
  const uint32_t ceiling = attempt >= 6 ? 60000 : 1000UL << attempt;
  return ceiling / 2 + random % (ceiling / 2 + 1);
}

// The delays of a link that may drop as soon as it opens: they grow until one has lasted a while.
class Backoff {
 public:
  void up(uint32_t now) { _up = true; _up_since = now; }
  void reset() { _attempt = 0; _up = false; }
  uint32_t next(uint32_t now, uint32_t random) {
    if (_up && now - _up_since >= kStableMs) _attempt = 0;
    _up = false;
    const uint32_t wait = backoffDelay(_attempt, random);
    if (_attempt < 6) _attempt++;
    return wait;
  }

 private:
  uint8_t _attempt = 0;
  bool _up = false;
  uint32_t _up_since = 0;
};

// How a connection ended: the state to show, and how long to wait. 0 means the usual backoff.
struct Ending {
  LinkState state = LinkState::Connecting;
  uint32_t wait_ms = 0;
  Ending() {}
  Ending(LinkState s, uint32_t ms) : state(s), wait_ms(ms) {}
};

// The server answered the upgrade request with another status than 101.
inline Ending endingForHttp(int status) {
  if (status == 401 || status == 403) return Ending(LinkState::KeyRefused, 10 * 60000UL);
  if (status == 429) return Ending(LinkState::Connecting, 60000);
  return Ending();
}

inline Ending endingForClose(uint16_t code) {
  switch (code) {
    case CloseCode::Replaced: return Ending(LinkState::Connecting, 5 * 60000UL);
    case CloseCode::Revoked: return Ending(LinkState::KeyRefused, kNever);
    // The server may be updated while this device is on a roof, so it asks again, seldom.
    case CloseCode::UnsupportedVersion: return Ending(LinkState::VersionRefused, 60 * 60000UL);
    case CloseCode::TooManyMessages: return Ending(LinkState::Connecting, 60000);
    default: return Ending();
  }
}

// A ping every `beat_ms`; a server silent for twice that and 10 s is gone.
class Heartbeat {
 public:
  void start(uint32_t now, uint32_t beat_ms) {
    _beat = beat_ms < 5000 ? 5000 : beat_ms > 120000 ? 120000 : beat_ms;
    _pinged = _heard = now;
  }
  void heard(uint32_t now) { _heard = now; }
  bool silent(uint32_t now) const { return now - _heard > _beat * 2 + 10000; }
  bool pingDue(uint32_t now) {
    if (now - _pinged < _beat) return false;
    _pinged = now;
    return true;
  }

 private:
  uint32_t _beat = 25000, _pinged = 0, _heard = 0;
};

struct LinkStatus {
  LinkState state = LinkState::Off;
  uint32_t since = 0;
  uint32_t retry_at = 0;     // only with `retrying`
  bool retrying = false;
  char error[72] = {0};
};

// The reply to `get atalaya.status`, at most `size` with its end.
inline void formatLinkStatus(const LinkStatus& s, const char* host, uint32_t now, char* out, size_t size) {
  char part[128];
  size_t used = 0;
  auto add = [&](const char* text) {
    const size_t n = strlen(text);
    const size_t fits = n < size - used ? n : size - used - 1;
    memcpy(out + used, text, fits);
    out[used += fits] = 0;
  };
  add(linkStateName(s.state));
  const bool wanted = s.state != LinkState::Off && s.state != LinkState::NotSetUp;
  if (wanted) {
    snprintf(part, sizeof(part), " for %lus, %s", (unsigned long)((now - s.since) / 1000), host);
    add(part);
  }
  if (s.error[0]) {
    add(wanted ? ", last error: " : ": ");
    add(s.error);
  }
  if (s.retrying && (int32_t)(s.retry_at - now) > 0) {
    snprintf(part, sizeof(part), ", retry in %lus", (unsigned long)((s.retry_at - now + 999) / 1000));
    add(part);
  }
}

}  // namespace atalaya
