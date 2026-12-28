#pragma once

#include <ArduinoJson.h>
#include <stdint.h>
#include "../UTF8Helpers.h"

// What the edge says to Atalaya, as its protocol package (packages/protocol) defines it. Pure.
namespace atalaya {

// Version 7: the edge runs on the radio itself.
static const int kProtocolVersion = 7;
static const size_t kMaxFrameBytes = 32 * 1024;   // the largest message either way
static const int kMaxOperations = 100;
static const size_t kUuidSize = 37;

// The radio this device is, taken by the mesh loop and handed to the edge's task as a copy.
struct RadioFacts {
  char public_key[65] = {0};   // lower-case hex
  char name[33] = {0};
  char firmware[65] = {0};
  char board[49] = {0};
  float freq_mhz = 0, bw_khz = 0;
  uint8_t sf = 0, cr = 0;
  int8_t tx_power_dbm = 0;
  uint16_t max_contacts = 0;
  bool add_chat = false, add_repeater = false, add_room = false, add_sensor = false;
  bool overwrite_oldest = false;
  uint8_t path_hash_size = 1;
  uint8_t max_brokers = 0;     // MQTT connections it can hold at once, 0 without MQTT

  // Whether its contact list is kept as Atalaya wants it: see LinkHost::keepRepeaters().
  bool keepsRepeaters() const { return add_repeater && !add_chat && !add_room && !add_sensor && overwrite_oldest; }

  bool operator==(const RadioFacts& o) const {
    return strcmp(public_key, o.public_key) == 0 && strcmp(name, o.name) == 0 &&
           strcmp(firmware, o.firmware) == 0 && strcmp(board, o.board) == 0 && freq_mhz == o.freq_mhz &&
           bw_khz == o.bw_khz && sf == o.sf && cr == o.cr && tx_power_dbm == o.tx_power_dbm &&
           max_contacts == o.max_contacts && add_chat == o.add_chat && add_repeater == o.add_repeater &&
           add_room == o.add_room && add_sensor == o.add_sensor && overwrite_oldest == o.overwrite_oldest &&
           path_hash_size == o.path_hash_size && max_brokers == o.max_brokers;
  }
};

// Copies text so that it is valid in a JSON text frame. A name cut in the middle of a character, or
// a control character, would make the server close the connection, over and over. `lines`: a console
// reply, which may have more than one.
inline void copyText(char* out, size_t size, const char* text, bool lines = false) {
  if (size == 0) return;
  size_t used = 0;
  while (*text && used + 1 < size) {
    if (((uint8_t)*text < 0x20 || *text == 0x7F) && !(lines && *text == '\n')) { out[used++] = ' '; text++; continue; }
    // The length of one whole character, 0 when it is broken here.
    size_t n = 0;
    for (size_t max = 1; max <= 4 && !n; max++) n = mesh::validUtf8PrefixLength(text, max);
    if (n == 0) { out[used++] = '?'; text++; continue; }
    if (used + n >= size) break;
    memcpy(out + used, text, n);
    used += n;
    text += n;
  }
  out[used] = 0;
}

// Copies an id from the server. False unless it looks like a UUID, which the server requires back.
inline bool copyUuid(char out[kUuidSize], const char* id) {
  if (!id || strlen(id) != kUuidSize - 1) return false;
  for (int i = 0; i < 36; i++) {
    const bool dash = i == 8 || i == 13 || i == 18 || i == 23;
    if (dash ? id[i] != '-' : !isxdigit((unsigned char)id[i])) return false;
  }
  strcpy(out, id);
  return true;
}

inline void formatUuid(const uint8_t random[16], char out[kUuidSize]) {
  uint8_t b[16];
  memcpy(b, random, sizeof(b));
  b[6] = (b[6] & 0x0F) | 0x40;
  b[8] = (b[8] & 0x3F) | 0x80;
  size_t n = 0;
  for (int i = 0; i < 16; i++) {
    if (i == 4 || i == 6 || i == 8 || i == 10) out[n++] = '-';
    n += snprintf(out + n, kUuidSize - n, "%02x", b[i]);
  }
}

// A radio's own numbers, without the noise of a float: 910.525, not 910.525024.
inline double rounded(float value) { return (int64_t)((double)value * 1000 + 0.5) / 1000.0; }

// radioInfoSchema. `wanted_hash_size` is what the server asked for, 0 when it asked for nothing.
inline void writeRadioInfo(JsonObject info, const RadioFacts& r, uint8_t wanted_hash_size) {
  info["publicKey"] = r.public_key;
  info["name"] = r.name;
  info["firmware"] = r.firmware;
  info["model"] = r.board;
  JsonObject radio = info["radio"].to<JsonObject>();
  radio["freqMHz"] = rounded(r.freq_mhz);
  radio["bwKHz"] = rounded(r.bw_khz);
  radio["sf"] = r.sf;
  radio["cr"] = r.cr;
  radio["txPowerDbm"] = r.tx_power_dbm;
  JsonObject contacts = info["contacts"].to<JsonObject>();
  if (r.max_contacts) contacts["max"] = r.max_contacts;
  JsonArray add = contacts["autoAdd"].to<JsonArray>();
  if (r.add_repeater) add.add("repeater");
  if (r.add_chat) add.add("companion");
  if (r.add_room) add.add("room");
  if (r.add_sensor) add.add("sensor");
  contacts["overwriteOldest"] = r.overwrite_oldest;
  contacts["policy"] = r.keepsRepeaters() ? "applied" : "device";   // else as its owner set it
  info["pathHashSize"] = r.path_hash_size;
  if (wanted_hash_size && wanted_hash_size != r.path_hash_size) {
    info["settingsError"] = "This firmware does not take the path hash size from Atalaya yet.";
  }
}

inline void writeHello(JsonObject p, const RadioFacts& r, bool nodes) {
  p["protocolVersion"] = kProtocolVersion;
  p["agentVersion"] = r.firmware;
  p["technologies"].to<JsonArray>().add("meshcore");
  p["serialPorts"].to<JsonArray>();
  p["radioSetVersion"] = 0;   // the server sends the radios after every hello
  JsonObject device = p["device"].to<JsonObject>();
  device["kind"] = "firmware";
  device["role"] = "companion";
  device["board"] = r.board;
  JsonArray features = device["features"].to<JsonArray>();
  if (nodes) features.add("nodes");   // commands to other nodes, and reports of those it hears
  device["maxFrameBytes"] = kMaxFrameBytes;
  device["maxOperations"] = kMaxOperations;
  if (r.max_brokers) {   // what one of its MQTT slots holds (MQTTPrefs)
    JsonObject observer = device["observer"].to<JsonObject>();
    observer["maxBrokers"] = r.max_brokers;
    observer["maxUrlBytes"] = 63;
    observer["maxUsernameBytes"] = 31;
    observer["maxPasswordBytes"] = 63;
    observer["maxAudienceBytes"] = 63;
  }
  writeRadioInfo(device["radio"].to<JsonObject>(), r, 0);
}

}  // namespace atalaya
