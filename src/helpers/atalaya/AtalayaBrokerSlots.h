#pragma once

#ifdef WITH_MQTT_BRIDGE

#include <ctype.h>
#include <stdint.h>
#include "../MQTTObserverValidation.h"
#include "../MQTTPacketFilter.h"
#include "../MQTTPrefsStorage.h"
#include "../MQTTPresets.h"
#include "AtalayaBrokers.h"

// Puts Atalaya's brokers into the device's own MQTT slots, beside those its owner filled. Atalaya
// uses only empty slots and remembers which it filled and with what: a slot changed since then is
// the owner's, and is left alone from then on. Pure.
namespace atalaya {

// Kept in the ESP32's own store, next to the edge's settings.
struct SlotOwners {
  struct Slot {
    char broker[kUuidSize];   // empty: not Atalaya's
    uint32_t hash;            // of what Atalaya put there
  };
  Slot slot[MQTT_PREFS_SLOT_COUNT];
};

struct BrokerPlan {
  uint8_t changed;                 // one bit for each slot to be saved and started again
  int8_t slot[kMaxBrokers];        // where each broker is, -1 where `error` says why it is nowhere
  const char* error[kMaxBrokers];
};

inline bool slotEmpty(const MQTTPrefs& p, int i) {
  return p.mqtt_slot_preset[i][0] == 0 || strcmp(p.mqtt_slot_preset[i], MQTT_PRESET_NONE) == 0;
}

// What makes a slot publish where it does. The packet filter is not part of it: the owner may
// change that and the slot stays Atalaya's.
inline uint32_t slotHash(const MQTTPrefs& p, int i) {
  uint32_t h = 2166136261u;
  auto text = [&h](const char* s) {
    do { h = (h ^ (uint8_t)*s) * 16777619u; } while (*s++);
  };
  text(p.mqtt_slot_preset[i]);
  text(p.mqtt_slot_host[i]);
  text(p.mqtt_slot_username[i]);
  text(p.mqtt_slot_password[i]);
  text(p.mqtt_slot_token[i]);
  text(p.mqtt_slot_topic[i]);
  text(p.mqtt_slot_audience[i]);
  text(p.mqtt_slot_iata[i]);
  h = (h ^ (p.mqtt_slot_port[i] & 0xFF)) * 16777619u;
  return (h ^ (p.mqtt_slot_port[i] >> 8)) * 16777619u;
}

inline void clearSlot(MQTTPrefs& p, int i) {
  memset(p.mqtt_slot_preset[i], 0, sizeof(p.mqtt_slot_preset[i]));
  strcpy(p.mqtt_slot_preset[i], MQTT_PRESET_NONE);
  memset(p.mqtt_slot_host[i], 0, sizeof(p.mqtt_slot_host[i]));
  p.mqtt_slot_port[i] = 0;
  memset(p.mqtt_slot_username[i], 0, sizeof(p.mqtt_slot_username[i]));
  memset(p.mqtt_slot_password[i], 0, sizeof(p.mqtt_slot_password[i]));
  memset(p.mqtt_slot_token[i], 0, sizeof(p.mqtt_slot_token[i]));
  memset(p.mqtt_slot_topic[i], 0, sizeof(p.mqtt_slot_topic[i]));
  memset(p.mqtt_slot_audience[i], 0, sizeof(p.mqtt_slot_audience[i]));
  memset(p.mqtt_slot_iata[i], 0, sizeof(p.mqtt_slot_iata[i]));
  p.mqtt_slot_packet_filter[i] = MQTTPacketFilter::kAllPacketTypes;
  p.mqtt_slot_neighbors[i] = 0;
}

// An address in one form, to tell whether two are the same: scheme and host in lower case, always
// with a port, no path when it is only "/". `port`: for an address without one.
inline void canonicalUrl(const char* url, uint16_t port, char* out, size_t size) {
  const char* host = strstr(url, "://");
  char scheme[8];
  if (host) {
    snprintf(scheme, sizeof(scheme), "%.*s", (int)(host - url), url);
    host += 3;
  } else {   // as MQTTBridge::setupSlot() reads a bare host
    strcpy(scheme, port == 8883 ? "mqtts" : port == 443 ? "wss" : "mqtt");
    host = url;
  }
  const char* path = strchr(host, '/');
  const size_t length = path ? (size_t)(path - host) : strlen(host);
  const char* bracket = (const char*)memchr(host, ']', length);
  const char* from = bracket ? bracket : host;
  const char* colon = (const char*)memchr(from, ':', length - (from - host));
  if (colon) port = (uint16_t)atoi(colon + 1);
  if (port == 0) {
    port = strcasecmp(scheme, "wss") == 0 ? 443 : strcasecmp(scheme, "ws") == 0 ? 80 : strcasecmp(scheme, "mqtts") == 0 ? 8883 : 1883;
  }
  const int n = snprintf(out, size, "%s://%.*s:%u", scheme, (int)(colon ? colon - host : length), host, (unsigned)port);
  for (char* p = out; *p; p++) *p = tolower((unsigned char)*p);
  if (path && path[1] && n > 0 && (size_t)n < size) snprintf(out + n, size - n, "%s", path);
}

// Where a slot publishes. Empty for an empty one.
inline void slotUrl(const MQTTPrefs& p, int i, char* out, size_t size) {
  out[0] = 0;
  if (slotEmpty(p, i)) return;
  if (strcmp(p.mqtt_slot_preset[i], MQTT_PRESET_CUSTOM) == 0) {
    if (p.mqtt_slot_host[i][0]) canonicalUrl(p.mqtt_slot_host[i], p.mqtt_slot_port[i], out, size);
  } else if (const MQTTPresetDef* preset = findMQTTPreset(p.mqtt_slot_preset[i])) {
    canonicalUrl(preset->server_url, 0, out, size);
  }
}

// The firmware's own entry for a broker, which brings the certificate it needs.
inline const MQTTPresetDef* presetFor(const Broker& b, const char* url) {
  if (b.auth != Broker::Token) return nullptr;
  for (int i = 0; i < MQTT_PRESET_COUNT; i++) {
    const MQTTPresetDef& d = MQTT_PRESETS[i];
    char its[160];
    if (d.auth_type != MQTT_AUTH_JWT || d.topic_style != MQTT_TOPIC_MESHCORE || !d.jwt_audience ||
        strcmp(d.jwt_audience, b.audience) != 0) continue;
    canonicalUrl(d.server_url, 0, its, sizeof(its));
    if (strcmp(its, url) == 0) return &d;
  }
  return nullptr;
}

inline void fillSlot(MQTTPrefs& p, int i, const Broker& b, const char* url, const char* region) {
  const MQTTPresetDef* preset = presetFor(b, url);
  if (preset && mqttAssignedPresetSlot(p.mqtt_slot_preset, preset->name, i) >= 0) preset = nullptr;
  const uint16_t filter = p.mqtt_slot_packet_filter[i];
  const uint8_t neighbors = p.mqtt_slot_neighbors[i];
  clearSlot(p, i);
  p.mqtt_slot_packet_filter[i] = filter;
  p.mqtt_slot_neighbors[i] = neighbors;
  strcpy(p.mqtt_slot_iata[i], region);
  if (preset) {
    snprintf(p.mqtt_slot_preset[i], sizeof(p.mqtt_slot_preset[i]), "%s", preset->name);
    return;
  }
  strcpy(p.mqtt_slot_preset[i], MQTT_PRESET_CUSTOM);
  strcpy(p.mqtt_slot_host[i], b.url);
  strcpy(p.mqtt_slot_username[i], b.username);
  strcpy(p.mqtt_slot_password[i], b.password);
  strcpy(p.mqtt_slot_audience[i], b.audience);
}

// Changes `prefs` and `owners` so that the device publishes to the brokers of `want`. `slots`: how
// many this board has; `active`: how many of them can be connected at once.
inline void planBrokers(const BrokerSet& want, int slots, int active, MQTTPrefs& prefs, SlotOwners& owners, BrokerPlan& plan) {
  uint32_t before[MQTT_PREFS_SLOT_COUNT];
  for (int i = 0; i < MQTT_PREFS_SLOT_COUNT; i++) {
    before[i] = slotHash(prefs, i);
    if (owners.slot[i].broker[0] && owners.slot[i].hash != before[i]) owners.slot[i] = SlotOwners::Slot();
  }

  char url[kMaxBrokers][160];
  for (int b = 0; b < want.count; b++) {
    plan.slot[b] = -1;
    plan.error[b] = want.broker[b].problem;
    if (plan.error[b]) continue;
    canonicalUrl(want.broker[b].url, 0, url[b], sizeof(url[b]));
    // One the owner set up already is not published to twice.
    for (int i = 0; i < slots && plan.slot[b] < 0; i++) {
      char its[160];
      if (owners.slot[i].broker[0]) continue;
      slotUrl(prefs, i, its, sizeof(its));
      if (strcmp(its, url[b]) == 0) plan.slot[b] = i;
    }
  }

  // Those Atalaya no longer wants go, the others keep their slot.
  bool ours[kMaxBrokers] = {false};
  for (int i = 0; i < MQTT_PREFS_SLOT_COUNT; i++) {
    if (!owners.slot[i].broker[0]) continue;
    int keep = -1;
    for (int b = 0; b < want.count; b++) {
      if (!plan.error[b] && plan.slot[b] < 0 && strcmp(want.broker[b].id, owners.slot[i].broker) == 0) keep = b;
    }
    if (keep >= 0) { plan.slot[keep] = i; ours[keep] = true; }
    else { clearSlot(prefs, i); owners.slot[i] = SlotOwners::Slot(); }
  }

  int used = 0;
  for (int i = 0; i < slots; i++) used += !slotEmpty(prefs, i);
  for (int b = 0; b < want.count; b++) {
    if (plan.error[b] || (plan.slot[b] >= 0 && !ours[b])) continue;
    for (int i = 0; i < slots && plan.slot[b] < 0 && used < active; i++) {
      if (slotEmpty(prefs, i)) { clearSlot(prefs, i); plan.slot[b] = i; used++; }
    }
    if (plan.slot[b] < 0) { plan.error[b] = "All of this device's MQTT slots are in use."; continue; }
    SlotOwners::Slot& owner = owners.slot[plan.slot[b]];
    fillSlot(prefs, plan.slot[b], want.broker[b], url[b], want.region);
    strcpy(owner.broker, want.broker[b].id);
    owner.hash = slotHash(prefs, plan.slot[b]);
  }

  plan.changed = 0;
  for (int i = 0; i < MQTT_PREFS_SLOT_COUNT; i++) if (slotHash(prefs, i) != before[i]) plan.changed |= 1 << i;
}

}  // namespace atalaya

#endif  // WITH_MQTT_BRIDGE
