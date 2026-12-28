#pragma once

#include <ArduinoJson.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include "AtalayaMessages.h"
#include "AtalayaSelfPolicy.h"

// What the edge's task asks of the mesh loop, one step at a time, and what it gets back. Pure.
namespace atalaya {

static const size_t kNodeKeySize = 32;
static const size_t kAirDataSize = 184;   // the most one packet carries (MAX_PACKET_PAYLOAD)

// The device's own counters, as a repeater reports them to a status request.
struct DeviceStats {
  uint16_t battery_mv = 0, tx_queue = 0, err_events = 0;
  int16_t noise_floor = 0;
  float last_rssi = 0, last_snr = 0;
  uint32_t packets_recv = 0, packets_sent = 0, recv_errors = 0;
  uint32_t tx_airtime_s = 0, rx_airtime_s = 0, uptime_s = 0;
  uint32_t sent_flood = 0, sent_direct = 0, recv_flood = 0, recv_direct = 0;
};

// How the radio reaches a node, as a contact holds it (out_path_len, out_path): the top two bits of
// the length are the size of a hop's hash less one, the others count the hops.
struct NodeRoute {
  static const uint8_t kFlood = 0xFF;
  uint8_t length = kFlood;
  uint8_t path[64] = {0};
};

struct NodeFacts {
  uint8_t key[kNodeKeySize];
  char name[33];
  uint8_t type;               // ADV_TYPE_*
  uint32_t last_advert;       // seconds, 0: unknown
  int32_t lat, lon;           // millionths of a degree
};

struct NodePage {
  static const uint8_t kSize = 24;
  uint8_t count;
  uint16_t next;              // where the next page starts, 0: that was all
  NodeFacts node[kSize];
};

struct Step {
  enum Kind : uint8_t {
    Line, Status,             // on the device itself
    Nodes,                    // its contacts, from `from` on
    Reach,                    // makes the node a contact, sets the route if asked, and tells it
    RouteTo,                  // tells the route
    // Over the air:
    Login,                    // `line` is the password
    Ask,                      // a console line, with or without a tag ("ab|"), and its reply
    Tell,                     // one without a reply
    Request,                  // `size` bytes in `line`
  };
  Kind kind = Line;
  bool again = false;         // the one before got no reply: one to that try will do, too
  bool set_route = false;
  uint8_t attempt = 0;
  uint8_t size = 0;
  uint16_t from = 0;
  uint8_t key[kNodeKeySize] = {0};
  NodeRoute route;
  char line[kLineSize + 3] = {0};

  bool overTheAir() const { return kind >= Login; }
};

struct StepReply {
  enum Outcome : uint8_t { Done, NoReply, NotSent, NoContact };
  Outcome outcome = Done;
  bool known = false;         // the console knows the line; the node is a contact
  char text[kLineSize + 3] = {0};
  DeviceStats stats;
  NodeRoute route;
  uint8_t size = 0;
  uint8_t data[kAirDataSize] = {0};     // of a login or request, without the tag before it
  const NodePage* page = nullptr;       // valid until the next step
};

class StepRunner {
 public:
  virtual ~StepRunner() {}
  // Hands a step to the mesh loop. False: it still has the one before.
  virtual bool startStep(const Step& step) = 0;
  // True once for each step, when it is done.
  virtual bool stepDone(StepReply& reply) = 0;
  // Nobody waits for the step any more. stepDone() still follows, soon.
  virtual void cancelStep() = 0;
};

inline void wipeMemory(void* memory, size_t size) {
  volatile uint8_t* p = (volatile uint8_t*)memory;
  while (size--) *p++ = 0;
}

inline void toHex(const uint8_t* bytes, size_t size, char* out) {
  for (size_t i = 0; i < size; i++) snprintf(out + 2 * i, 3, "%02x", bytes[i]);
  out[2 * size] = 0;
}

inline bool fromHex(const char* text, uint8_t* out, size_t size) {
  if (strlen(text) != 2 * size) return false;
  for (size_t i = 0; i < size; i++) {
    uint8_t v = 0;
    for (int k = 0; k < 2; k++) {
      const char c = text[2 * i + k];
      if (!isxdigit((unsigned char)c)) return false;
      v = v << 4 | (uint8_t)(isdigit((unsigned char)c) ? c - '0' : (c | 0x20) - 'a' + 10);
    }
    out[i] = v;
  }
  return true;
}

// routeSchema. False: a length nobody can read, and nothing is written.
inline bool writeRoute(JsonObject o, const NodeRoute& r) {
  const uint8_t size = (r.length >> 6) + 1, hops = r.length & 63;
  if (r.length == NodeRoute::kFlood) { o["kind"] = "flood"; return true; }
  if (size > 3 || size * hops > (int)sizeof(r.path)) return false;
  char path[2 * sizeof(r.path) + 1];
  toHex(r.path, size * hops, path);
  o["kind"] = "direct";
  o["path"] = path;
  o["hashSize"] = hops ? size : 1;   // without hops the size means nothing
  return true;
}

inline bool readRoute(JsonObjectConst o, NodeRoute& r) {
  r = NodeRoute();
  const char* kind = o["kind"] | "";
  if (strcmp(kind, "flood") == 0) return true;
  const char* path = o["path"] | "";
  const int size = o["hashSize"] | 0;
  const size_t bytes = strlen(path) / 2;
  if (strcmp(kind, "direct") != 0 || size < 1 || size > 3 || bytes > sizeof(r.path) || bytes % size || bytes / size > 63) return false;
  if (!fromHex(path, r.path, bytes)) return false;
  r.length = (uint8_t)((size - 1) << 6 | bytes / size);
  return true;
}

// discoveredNodeSchema.
inline void writeNode(JsonObject o, const NodeFacts& n) {
  static const char* const kTypes[] = {"unknown", "companion", "repeater", "room", "sensor"};
  char key[2 * kNodeKeySize + 1], name[sizeof(n.name)];
  toHex(n.key, kNodeKeySize, key);
  copyText(name, sizeof(name), n.name);
  o["publicKey"] = key;
  if (!name[0]) key[8] = 0;
  o["name"] = name[0] ? name : key;
  o["type"] = kTypes[n.type < 5 ? n.type : 0];
  if (n.last_advert) o["lastAdvertAt"] = (int64_t)n.last_advert * 1000;
  if (n.lat || n.lon) {
    o["lat"] = n.lat / 1e6;
    o["lon"] = n.lon / 1e6;
  }
}

}  // namespace atalaya
