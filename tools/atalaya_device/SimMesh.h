#pragma once

#include <stdlib.h>
#include <deque>
#include <functional>
#include <map>
#include <string>
#include <vector>
#include "helpers/atalaya/AtalayaAir.h"

// The mesh behind a companion, for tests: repeaters that answer byte for byte as
// examples/simple_repeater does, over links that lose what the test wants lost.
namespace atalaya {

struct SimRepeater {
  std::string key;                     // 32 bytes
  std::string password = "password", guest_password = "hello", version = "v1.19.0-sim (Build: 01-Dec-2026)";
  bool admin = false, guest = false;   // what it saved for this companion
  bool keeps_admins = true;            // setperm and the admin login are remembered
  uint32_t last_seen = 0, last_request = 0;
  std::map<std::string, std::string> settings{{"name", "Hilltop"}, {"tx", "22"}, {"radio", "910.525,62.5,7,5"}};
  std::string board = "Simulated board";
  std::string way = "\xAB\xCD";         // the path a flooded message teaches, one byte a hop
  std::vector<std::string> neighbours; // rows as sent: a 32-byte key, u32 seconds, int8 SNR x 4
  int restarts = 0;
  std::vector<std::string> ran;
  bool strict = true;                  // answers a wrong password with nothing

  static std::string u16(uint32_t v) { return std::string{(char)v, (char)(v >> 8)}; }
  static std::string u32(uint32_t v) { return u16(v) + u16(v >> 16); }

  void addNeighbour(uint8_t first, uint32_t secs, int8_t snr4) { neighbours.push_back(std::string(32, (char)first) + u32(secs) + std::string(1, (char)snr4)); }

  // handleLoginReq()
  std::string login(uint32_t timestamp, const std::string& given) {
    if (!(given.empty() && (admin || guest))) {
      if (given == password) admin = true;
      else if (given == guest_password) { if (!admin) guest = true; }
      else return "";
      if (timestamp <= last_seen) return "";
      last_seen = timestamp;
    }
    const bool as_admin = admin && !(given == guest_password);
    std::string reply = u32(timestamp + 7) + std::string{0, 0, (char)(as_admin ? 1 : 0), (char)(as_admin ? 3 : 0)} + "rand" + std::string(1, (char)2);
    if (!keeps_admins) admin = false;
    return reply;
  }

  // handleRequest()
  std::string request(uint32_t tag, const std::string& r) {
    if (!(admin || guest) || tag <= last_request) return "";
    last_request = tag;
    if (r[0] == 1) {
      return u32(tag) + u16(4021) + u16(1) + u16((uint16_t)-104) + u16((uint16_t)-87) + u32(1000) + u32(200) + u32(33) + u32(86400) + u32(150) + u32(50) +
             u32(700) + u32(300) + u16(3) + u16((uint16_t)(-5 * 4 - 1)) + u16(4) + u16(5) + u32(44) + u32(6);
    }
    if (r[0] == 3) return u32(tag) + std::string("\x01\x74\x01\x92\x01\x67\xFF\xDD\x02\x68\x5B", 11);
    if (r[0] == 6) {
      const size_t count = (uint8_t)r[2], offset = (uint8_t)r[3] | (uint8_t)r[4] << 8, prefix = (uint8_t)r[6];
      std::string rows;
      size_t n = 0;
      for (size_t i = offset; i < neighbours.size() && n < count && rows.size() + prefix + 5 <= 130; i++, n++)
        rows += neighbours[i].substr(0, prefix) + neighbours[i].substr(32);
      return u32(tag) + u16(neighbours.size()) + u16(n) + rows;
    }
    return "";
  }

  // handleCommand(), as CommonCLI answers
  std::string command(uint32_t timestamp, std::string line) {
    if (!admin || timestamp < last_seen) return "";
    last_seen = timestamp;
    std::string tag;
    if (line.size() > 3 && line[2] == '|') { tag = line.substr(0, 3); line = line.substr(3); }
    ran.push_back(line);
    std::string reply = "Unknown command";
    if (line == "ver") reply = version;
    else if (line == "board") reply = board;
    else if (line == "advert") reply = "OK - Advert sent";
    else if (line == "powersaving") reply = "off";
    else if (line == "region") reply = "*^ F\n west F\n  bay F\n";
    else if (line == "region default") reply = " default scope is <null>";
    else if (line == "reboot") { restarts++; return ""; }
    else if (line.compare(0, 8, "setperm ") == 0) reply = "OK";
    else if (line.compare(0, 9, "password ") == 0) { password = line.substr(9); reply = "password now: " + password; }
    else if (line.compare(0, 4, "get ") == 0) reply = settings.count(line.substr(4)) ? "> " + settings[line.substr(4)] : "??: " + line.substr(4);
    else if (line.compare(0, 4, "set ") == 0) {
      const size_t space = line.find(' ', 4);
      const std::string name = line.substr(4, space == std::string::npos ? space : space - 4);
      if (space == std::string::npos || !settings.count(name)) reply = "unknown config: " + name;
      else { settings[name] = line.substr(space + 1); reply = name == "radio" ? "OK - reboot to apply" : "OK"; }
    }
    return tag + reply;
  }
};

// The companion's radio and contacts. deliver() hands over the replies that have arrived.
struct SimMesh : AirHost {
  struct Reply { uint32_t at; std::string key, data; bool text; };
  uint32_t now = 0, clock = 1800000000, last_unique = 0;
  uint32_t delay_ms = 300, estimate_ms = 1000;
  std::map<std::string, SimRepeater> repeaters;
  std::map<std::string, NodeRoute> contacts;
  size_t max_contacts = 100;
  std::deque<Reply> on_the_way;
  std::vector<std::string> sent;                       // "login", "ask ...", "request 1"
  std::function<bool(const std::string&)> lost = [](const std::string&) { return false; };         // before the repeater
  std::function<uint32_t(const std::string&)> later = [](const std::string&) { return 0u; };       // the reply comes later
  std::function<bool(const std::string&)> reply_lost = [](const std::string&) { return false; };
  bool radio_full = false;                             // its queue
  std::string app_login;                               // the app has one open with this node
  uint32_t app_tag = 0;
  std::vector<std::string> for_app;

  static std::string bytes(const uint8_t* key) { return std::string((const char*)key, kNodeKeySize); }
  uint32_t unique() { const uint32_t t = clock + now / 1000; return last_unique = t > last_unique ? t : last_unique + 1; }

  SimRepeater& add(const std::string& key) { SimRepeater& r = repeaters[key]; r.key = key; return r; }

  void answer(const std::string& what, const std::string& key, const std::string& data, bool text) {
    if (data.empty() || reply_lost(what)) return;
    std::string padded = data;
    if (!text) while (padded.size() % 16) padded += '\0';   // as the cipher's blocks arrive
    on_the_way.push_back({now + delay_ms + later(what), key, padded, text});
    // A flooded message taught the way back.
    NodeRoute& route = contacts[key];
    if (route.length == NodeRoute::kFlood) {
      const std::string& way = repeaters[key].way;
      route.length = way.size();
      memcpy(route.path, way.data(), way.size());
    }
  }
  SimRepeater* reach(const std::string& what, const uint8_t* key) {
    sent.push_back(what);
    const auto r = repeaters.find(bytes(key));
    return r == repeaters.end() || lost(what) ? nullptr : &r->second;
  }

  bool airLogin(const uint8_t* key, const char* password, uint32_t& estimate) override {
    if (radio_full) return false;
    estimate = estimate_ms;
    const uint32_t t = unique();
    const std::string what = password[0] ? "login with password" : "login";
    if (SimRepeater* r = reach(what, key)) answer(what, bytes(key), r->login(t, password), false);
    return true;
  }
  bool airLine(const uint8_t* key, const char* line, uint8_t, uint32_t& estimate) override {
    if (radio_full) return false;
    estimate = estimate_ms;
    const uint32_t t = unique();
    const std::string what = std::string("ask ") + (Air::isTagged(line) ? line + 3 : line);
    if (SimRepeater* r = reach(what, key)) answer(what, bytes(key), r->command(t, line), true);
    return true;
  }
  bool airRequest(const uint8_t* key, const uint8_t* data, uint8_t size, uint32_t& tag, uint32_t& estimate) override {
    if (radio_full) return false;
    estimate = estimate_ms;
    tag = unique();
    std::string what = "request " + std::to_string(data[0]);
    if (data[0] == 6) what += " from " + std::to_string(data[3] | data[4] << 8);
    if (SimRepeater* r = reach(what, key)) answer(what, bytes(key), r->request(tag, std::string((const char*)data, size)), false);
    return true;
  }
  bool airContact(const uint8_t* key, bool add_it, const NodeRoute* set, NodeRoute& route) override {
    if (!contacts.count(bytes(key))) {
      if (!add_it || contacts.size() >= max_contacts) return false;
      contacts[bytes(key)] = NodeRoute();
    }
    NodeRoute& mine = contacts[bytes(key)];
    if (set) mine = *set;
    route = mine;
    return true;
  }
  void airNodes(uint16_t from, NodePage& page) override {
    page.count = 0;
    page.next = 0;
    uint16_t i = 0;
    for (const auto& c : contacts) {
      if (i++ < from) continue;
      if (page.count == NodePage::kSize) { page.next = i - 1; return; }
      NodeFacts& n = page.node[page.count++];
      memset(&n, 0, sizeof(n));
      memcpy(n.key, c.first.data(), kNodeKeySize);
      const auto r = repeaters.find(c.first);
      if (r != repeaters.end()) snprintf(n.name, sizeof(n.name), "%s", r->second.settings["name"].c_str());
      n.type = 2;
    }
  }
  bool appLoginOpen(const uint8_t* key) override { return !app_login.empty() && app_login == bytes(key); }
  bool appRequestOpen(uint32_t tag) override { return app_tag && tag == app_tag; }

  void deliver(Air& air) {
    for (size_t i = 0; i < on_the_way.size();) {
      if ((int32_t)(now - on_the_way[i].at) < 0) { i++; continue; }
      const Reply r = on_the_way[i];
      on_the_way.erase(on_the_way.begin() + i);
      const uint8_t* key = (const uint8_t*)r.key.data();
      const bool ours = r.text ? air.onText(key, r.data.c_str(), now) : air.onResponse(*this, key, (const uint8_t*)r.data.data(), r.data.size(), now);
      if (!ours) for_app.push_back(r.data);
    }
  }
};

// What AtalayaClient's loop() does with a step.
struct SimLoop {
  SimMesh& mesh;
  Air air;
  NodePage page;
  bool asked = false, answered = false, cancelled = false;
  Step step;
  StepReply reply;

  explicit SimLoop(SimMesh& m) : mesh(m) {}
  bool start(const Step& s) {
    if (asked || answered) return false;
    asked = true;
    cancelled = false;
    step = s;
    if (s.overTheAir()) air.start(s);
    return true;
  }
  bool done(StepReply& r) {
    if (!answered) return false;
    r = reply;
    answered = false;
    return true;
  }
  void loop() {
    mesh.deliver(air);
    if (!asked) return;
    if (step.overTheAir()) {
      if (cancelled) air.cancel(mesh.now);
      else if (!air.loop(mesh, mesh.now, reply)) return;
    } else {
      reply = StepReply();
      if (step.kind == Step::Nodes) { mesh.airNodes(step.from, page); reply.page = &page; }
      else {
        reply.known = mesh.airContact(step.key, step.kind == Step::Reach, step.set_route ? &step.route : nullptr, reply.route);
        if (!reply.known) reply.outcome = StepReply::NoContact;
      }
    }
    asked = false;
    answered = true;
  }
};

}  // namespace atalaya
