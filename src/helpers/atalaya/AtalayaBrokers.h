#pragma once

#include <ArduinoJson.h>
#include <stdint.h>
#include "AtalayaMessages.h"

// The MQTT brokers a radio publishes to, as Atalaya sends them (radioObserverSchema) and as the
// device reports on them (observer.status). Pure. Where they are kept: AtalayaBrokerSlots.h.
namespace atalaya {

static const uint8_t kMaxBrokers = 8;   // MAX_OBSERVER_BROKERS

struct Broker {
  enum Auth : uint8_t { None, Password, Token };
  char id[kUuidSize];
  Auth auth;
  // As long as the fields of an MQTT slot (MQTTPrefs).
  char url[64];
  char username[32];
  char password[64];
  char audience[64];
  const char* problem;   // why this device cannot use it, null when it can
};

struct BrokerSet {
  char region[4];
  uint8_t count;
  Broker broker[kMaxBrokers];
};

inline bool copyWhole(char* out, size_t size, const char* text) {
  if (strlen(text) >= size) return false;
  strcpy(out, text);
  return true;
}

// Reads the brokers to publish to. Null: none.
inline void readBrokers(JsonObjectConst observer, BrokerSet& out) {
  memset(&out, 0, sizeof(out));
  const char* region = observer["region"] | "";
  const bool region_ok = strlen(region) == 3 && isalnum((unsigned char)region[0]) &&
                         isalnum((unsigned char)region[1]) && isalnum((unsigned char)region[2]);
  if (region_ok) for (int i = 0; i < 3; i++) out.region[i] = toupper((unsigned char)region[i]);
  for (JsonObjectConst o : observer["brokers"].as<JsonArrayConst>()) {
    if (out.count == kMaxBrokers) break;
    Broker& b = out.broker[out.count];
    if (!copyUuid(b.id, o["brokerId"] | "")) continue;
    out.count++;
    const JsonObjectConst auth = o["auth"];
    const char* kind = auth["kind"] | "";
    if (!region_ok) b.problem = "This device needs a region code of three letters.";
    else if (!copyWhole(b.url, sizeof(b.url), o["url"] | "") || !strstr(b.url, "://")) b.problem = "The address is too long for this device.";
    else if (strcmp(kind, "password") == 0) {
      b.auth = Broker::Password;
      if (!copyWhole(b.username, sizeof(b.username), auth["username"] | "")) b.problem = "The username is too long for this device.";
      else if (!copyWhole(b.password, sizeof(b.password), auth["password"] | "")) b.problem = "The password is too long for this device.";
    } else if (strcmp(kind, "token") == 0) {
      b.auth = Broker::Token;
      if (!copyWhole(b.audience, sizeof(b.audience), auth["audience"] | "")) b.problem = "The token's audience is too long for this device.";
      else if (!b.audience[0]) b.problem = "This device needs the token's audience.";
    } else if (strcmp(kind, "none") != 0) {
      b.problem = "This device's firmware does not know this way to log in.";
    }
    // The firmware compares schemes in lower case.
    for (char* p = b.url; *p && *p != ':'; p++) *p = tolower((unsigned char)*p);
  }
}

struct BrokerReport {
  enum State : uint8_t { Connecting, Connected, Error };
  struct Entry {
    char id[kUuidSize];
    State state;
    char error[96];
    uint32_t published;
  };
  uint8_t count = 0;
  Entry entry[kMaxBrokers];

  // Whether anything but the packet counts differs.
  bool sameStates(const BrokerReport& o) const {
    if (count != o.count) return false;
    for (int i = 0; i < count; i++) {
      const Entry &a = entry[i], &b = o.entry[i];
      if (strcmp(a.id, b.id) != 0 || a.state != b.state || strcmp(a.error, b.error) != 0) return false;
    }
    return true;
  }
  bool sameCounts(const BrokerReport& o) const {
    for (int i = 0; i < count; i++) if (entry[i].published != o.entry[i].published) return false;
    return true;
  }
};

inline void writeBrokerReport(JsonArray out, const BrokerReport& report) {
  static const char* const kStates[] = {"connecting", "connected", "error"};
  for (int i = 0; i < report.count; i++) {
    const BrokerReport::Entry& e = report.entry[i];
    JsonObject o = out.add<JsonObject>();
    o["brokerId"] = e.id;
    o["state"] = kStates[e.state];
    if (e.error[0]) o["error"] = e.error;
    o["published"] = e.published;
  }
}

}  // namespace atalaya
