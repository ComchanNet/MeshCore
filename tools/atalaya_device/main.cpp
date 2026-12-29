// The firmware's Atalaya edge as a program: the same AtalayaLink, with this computer's sockets in
// place of the ESP32's. For tests against a local Atalaya, without a device.
//
//   pio run -e native_atalaya_device
//   ATALAYA_URL=ws://localhost:3000 ATALAYA_API_KEY=... .pio/build/native_atalaya_device/program
//
// ATALAYA_PUBLIC_KEY (64 hex digits) and ATALAYA_NAME set the radio. It has no TLS, so only ws://.
// Each change of its state is one line on stdout. A line on stdin is a new name for the radio, or
// one of these, about the repeaters around it:
//   /advert <key> <name>   the radio hears this node
//   /down <key>, /up <key> the repeater leaves the air, and is back
//   /lose <what>           the next reply to this is lost: login, "ask set tx", "request 6"
//
// ATALAYA_REPEATERS=<key>:<name>,... puts repeaters around it, with the admin password "password".
// ATALAYA_NODES=off is `set atalaya.nodes off`.
//
// It has a small console (a name, some radio settings, a restart) and the MQTT slots of a device,
// which it fills but never connects. ATALAYA_SETTINGS=af=1,cad=off adds or changes settings.
// ATALAYA_SELF=read or off is `set atalaya.self`.
// ATALAYA_UPDATE=v1.20.0 is newer firmware it found. ATALAYA_UPDATE_FAILS=<why>: it cannot install it.
#define WITH_MQTT_BRIDGE 1
#define PROGMEM
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netdb.h>
#include <poll.h>
#include <signal.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>
#include <map>
#include <random>
#include <set>
#include <string>
#include <vector>
#include "SimMesh.h"
#include "helpers/atalaya/AtalayaBrokerSlots.h"
#include "helpers/atalaya/AtalayaJsonMemory.h"
#include "helpers/atalaya/AtalayaLink.h"

using namespace atalaya;

struct Computer : LinkHost, Socket {
  Settings set;
  RadioFacts facts;
  uint32_t facts_number = 1;
  std::string shown;
  std::random_device entropy;
  int fd = -1;
  // What the mesh loop has in the firmware.
  std::map<std::string, std::string> console{
      {"radio", "910.525,62.5,7,5"}, {"tx", "22"}, {"af", "1.0"}, {"int.thresh", "0"}, {"cad", "on"},
      {"radio.rxgain", "on"}, {"tz.offset", "0.0"}, {"wifi.ssid", "home"}, {"wifi.status", "connected"}};
  std::string gps = "off, 0 sats";
  bool answered = false;
  StepReply answer;
  std::string restarted_for;
  uint32_t updating_until = 0;
  MQTTPrefs prefs;
  SlotOwners owners;
  BrokerReport report_now;
  uint32_t report_number = 0;
  // The radio, for other nodes.
  SimMesh mesh;
  SimLoop loop{mesh};
  std::set<std::string> down;
  std::vector<std::string> to_lose;
  std::vector<NodeFacts> heard;
  bool on_the_mesh = false;   // the step goes there

  uint32_t millis() override {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint32_t)(t.tv_sec * 1000ULL + t.tv_nsec / 1000000);
  }
  int64_t epochMillis() override {
    struct timeval t;
    gettimeofday(&t, nullptr);
    return (int64_t)t.tv_sec * 1000 + t.tv_usec / 1000;
  }
  void random(uint8_t* out, size_t size) override { while (size--) *out++ = (uint8_t)entropy(); }
  void sleep(uint32_t ms) override {
    static std::string line;
    struct pollfd in = {STDIN_FILENO, POLLIN, 0};
    if (poll(&in, 1, 0) > 0 && (in.revents & POLLIN)) {
      char c;
      if (::read(STDIN_FILENO, &c, 1) == 1) {
        if (c != '\n') line += c;
        else { tell(line); line.clear(); }
        return;
      }
    }
    for (const uint32_t start = millis(); millis() - start < ms;) {
      const size_t sent = mesh.sent.size();
      mesh.now = millis();
      loop.loop();
      for (size_t i = sent; i < mesh.sent.size(); i++) say("air: " + mesh.sent[i]);
      for (const std::string& r : mesh.for_app) say("app: " + r);
      mesh.for_app.clear();
      if (loop.answered) return;
      usleep(2000);
    }
  }
  static void say(const std::string& line) { printf("%s\n", line.c_str()); fflush(stdout); }
  static std::string bytesOf(const std::string& hex) {
    uint8_t key[kNodeKeySize] = {0};
    fromHex(hex.substr(0, 64).c_str(), key, sizeof(key));
    return SimMesh::bytes(key);
  }
  void tell(const std::string& line) {
    if (line.compare(0, 6, "/down ") == 0) down.insert(bytesOf(line.substr(6)));
    else if (line.compare(0, 4, "/up ") == 0) down.erase(bytesOf(line.substr(4)));
    else if (line.compare(0, 6, "/lose ") == 0) to_lose.push_back(line.substr(6));
    else if (line.compare(0, 8, "/advert ") == 0) {
      const std::string key = bytesOf(line.substr(8));
      mesh.contacts[key];
      NodeFacts n;
      memset(&n, 0, sizeof(n));
      memcpy(n.key, key.data(), kNodeKeySize);
      copyText(n.name, sizeof(n.name), line.c_str() + 8 + 65);
      n.type = 2;
      n.last_advert = (uint32_t)(epochMillis() / 1000);
      heard.push_back(n);
    } else {
      copyText(facts.name, sizeof(facts.name), line.c_str());
      facts_number++;
    }
  }
  void addRepeater(const std::string& key, const std::string& name) {
    SimRepeater& r = mesh.add(bytesOf(key));
    r.version = "v1.19.0-sim (Build: 01-Dec-2026)";
    r.board = "Heltec V4.3 OLED";
    r.way = "";
    r.settings = {{"name", name}, {"lat", "37.7700004"}, {"lon", "-122.4199981"}, {"radio", "910.525,62.5,7,5"}, {"tx", "22"}, {"repeat", "on"},
                  {"advert.interval", "60"}, {"flood.advert.interval", "12"}, {"flood.max", "64"}, {"af", "1.0"}, {"rxdelay", "0.0"},
                  {"txdelay", "0.5"}, {"direct.txdelay", "0.3"}, {"allow.read.only", "on"}, {"path.hash.mode", "0"}, {"radio.rxgain", "on"},
                  {"radio.fem.rxgain", "off"}, {"guest.password", "hello"}};
    for (int i = 0; i < 17; i++) r.addNeighbour(0x30 + i, 60 + 100 * i, (int8_t)(20 - i));
    mesh.contacts[r.key];
  }
  bool networkUp() override { return true; }
  uint32_t settings(Settings& out) override { out = set; return 1; }
  uint32_t settingsNumber() override { return 1; }
  uint32_t radio(RadioFacts& out) override { out = facts; return facts_number; }
  uint32_t radioNumber() override { return facts_number; }
  void report(const LinkStatus& s) override {
    const std::string now = std::string(linkStateName(s.state)) + (s.error[0] ? std::string(": ") + s.error : "");
    if (now == shown) return;
    shown = now;
    printf("%s\n", now.c_str());
    fflush(stdout);
  }
  struct Memory : WipedMemory {
    void* take(size_t size) override { return malloc(size); }
    void give(void* block) override { free(block); }
  } json;
  ArduinoJson::Allocator* jsonAllocator() override { return &json; }

  bool startStep(const Step& step) override {
    if (step.kind != Step::Line && step.kind != Step::Status) return on_the_mesh = loop.start(step);
    on_the_mesh = false;
    if (answered) return false;
    answer = StepReply();
    answer.known = true;
    const std::string reply = step.kind == Step::Status ? "" : run(step.line);
    if (reply.empty() && step.kind == Step::Line) answer.known = false;
    snprintf(answer.text, sizeof(answer.text), "%s", reply.c_str());
    answer.stats.battery_mv = 4123;
    answer.stats.noise_floor = -101;
    answer.stats.uptime_s = millis() / 1000;
    answer.stats.packets_recv = 12;
    return answered = true;
  }
  void cancelStep() override { loop.cancelled = true; }
  bool nextHeard(NodeFacts& out) override {
    if (heard.empty()) return false;
    out = heard.front();
    heard.erase(heard.begin());
    return true;
  }
  bool missedNodes() override { return false; }
  bool stepDone(StepReply& reply) override {
    if (on_the_mesh) return loop.done(reply);
    if (!answered) return false;
    reply = answer;
    answered = false;
    return true;
  }
  // Empty: unknown.
  std::string run(const std::string& line) {
    printf("ran: %s\n", line.compare(0, 13, "set wifi.pwd ") == 0 ? "set wifi.pwd" : line.c_str());
    fflush(stdout);
    if (line == "ver") return std::string(facts.firmware) + " (Build: today)";
    if (line == "board") return facts.board;
    if (line == "get name") return std::string("> ") + facts.name;
    if (line == "gps") return "> " + gps;
    if (line == "gps on" || line == "gps off") { gps = line.substr(4) + ", 0 sats"; return "ok"; }
    if (line.compare(0, 9, "set name ") == 0) {
      copyText(facts.name, sizeof(facts.name), line.c_str() + 9);
      facts_number++;
      return "OK";
    }
    if (line.compare(0, 4, "get ") == 0) {
      const auto found = console.find(line.substr(4));
      return found == console.end() ? "" : "> " + found->second;
    }
    if (line.compare(0, 13, "set wifi.pwd ") == 0) return "OK";
    if (line.compare(0, 4, "set ") == 0) {
      const size_t space = line.find(' ', 4);
      if (space == std::string::npos || !console.count(line.substr(4, space - 4))) return "";
      console[line.substr(4, space - 4)] = line.substr(space + 1);
      return line.compare(4, 6, "radio ") == 0 ? "OK - reboot to apply" : "OK";
    }
    return "";
  }
  void restart(const char* id) override {
    restarted_for = id;
    printf("restart\n");
    fflush(stdout);
  }
  // Away for a moment, as while it installs, and back with the other firmware or the reason.
  void update(const char* id) override {
    say("update");
    restarted_for = id;
    updating_until = millis() + 300;
  }
  bool paused() override {
    if (!updating_until) return false;
    if ((int32_t)(millis() - updating_until) < 0) return true;
    updating_until = 0;
    const char* fails = getenv("ATALAYA_UPDATE_FAILS");
    if (fails) copyText(facts.update.failed, sizeof(facts.update.failed), fails);
    else { copyText(facts.firmware, sizeof(facts.firmware), facts.update.version); facts.update.version[0] = 0; }
    facts_number++;
    return false;
  }
  void lastRestart(char id[kUuidSize]) override { snprintf(id, kUuidSize, "%s", restarted_for.c_str()); }
  void keepRepeaters() override {
    if (facts.keepsRepeaters()) return;
    facts.add_repeater = facts.overwrite_oldest = true;
    facts.add_chat = facts.add_room = facts.add_sensor = false;
    facts_number++;
  }
  void wantBrokers(JsonObjectConst observer) override {
    BrokerSet want;
    BrokerPlan plan;
    readBrokers(observer, want);
    planBrokers(want, MQTT_PREFS_SLOT_COUNT, facts.max_brokers, prefs, owners, plan);
    report_now = BrokerReport();
    report_now.count = want.count;
    for (int b = 0; b < want.count; b++) {
      BrokerReport::Entry& e = report_now.entry[b];
      strcpy(e.id, want.broker[b].id);
      e.state = plan.error[b] ? BrokerReport::Error : BrokerReport::Connecting;
      snprintf(e.error, sizeof(e.error), "%s", plan.error[b] ? plan.error[b] : "");
      e.published = 0;
    }
    report_number++;
    std::string shown_slots;
    for (int i = 0; i < MQTT_PREFS_SLOT_COUNT; i++) {
      char url[160];
      slotUrl(prefs, i, url, sizeof(url));
      if (url[0]) shown_slots += " " + std::to_string(i + 1) + "=" + prefs.mqtt_slot_preset[i] + "," + url + "," + prefs.mqtt_slot_iata[i];
    }
    printf("slots:%s\n", shown_slots.c_str());
    fflush(stdout);
  }
  uint32_t brokers(BrokerReport& out) override { out = report_now; return report_number; }
  uint32_t brokersNumber() override { return report_number; }

  bool open(const Settings& s, char* error, size_t size) override {
    struct addrinfo hints = {}, *found = nullptr;
    hints.ai_socktype = SOCK_STREAM;
    if (getaddrinfo(s.host, std::to_string(s.port).c_str(), &hints, &found) != 0) {
      snprintf(error, size, "could not find the server's address");
      return false;
    }
    for (struct addrinfo* a = found; a && fd < 0; a = a->ai_next) {
      fd = socket(a->ai_family, a->ai_socktype, a->ai_protocol);
      if (fd >= 0 && connect(fd, a->ai_addr, a->ai_addrlen) != 0) { ::close(fd); fd = -1; }
    }
    freeaddrinfo(found);
    if (fd < 0) { snprintf(error, size, "the server did not answer"); return false; }
    return true;
  }
  int read(uint8_t* out, size_t size) override {
    const ssize_t n = recv(fd, out, size, MSG_DONTWAIT);
    if (n > 0) return (int)n;
    return n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK) ? 0 : -1;
  }
  bool write(const uint8_t* data, size_t size) override {
    while (size) {
      const ssize_t n = ::send(fd, data, size, MSG_NOSIGNAL);
      if (n <= 0) return false;
      data += n;
      size -= n;
    }
    return true;
  }
  void close() override { if (fd >= 0) ::close(fd); fd = -1; }
};

int main() {
  Computer computer;
  auto env = [](const char* name, const char* otherwise) { const char* v = getenv(name); return v ? v : otherwise; };
  const std::string key = env("ATALAYA_PUBLIC_KEY", std::string(64, 'a').c_str());
  if (!parseUrl(env("ATALAYA_URL", ""), computer.set) || computer.set.tls || !validKey(env("ATALAYA_API_KEY", "")) || key.size() != 64) {
    fprintf(stderr, "set ATALAYA_URL (ws://) and ATALAYA_API_KEY\n");
    return 2;
  }
  strcpy(computer.set.key, getenv("ATALAYA_API_KEY"));
  computer.set.enabled = true;
  RadioFacts& r = computer.facts;
  strcpy(r.public_key, key.c_str());
  copyText(r.name, sizeof(r.name), env("ATALAYA_NAME", "Virtual companion"));
  strcpy(r.firmware, "v1.19.0-virtual");
  strcpy(r.board, "Virtual device");
  r.freq_mhz = 910.525f;
  r.bw_khz = 62.5f;
  r.sf = 7;
  r.cr = 5;
  r.tx_power_dbm = 22;
  r.max_contacts = 350;
  r.add_chat = r.add_repeater = true;
  r.max_brokers = 5;
  if (const char* newer = getenv("ATALAYA_UPDATE")) {
    r.update.able = true;
    copyText(r.update.version, sizeof(r.update.version), newer);
    r.update.checked_at = computer.epochMillis();
  }
  parseSelfAccess(env("ATALAYA_SELF", "full"), computer.set.self);
  computer.set.nodes = strcmp(env("ATALAYA_NODES", "on"), "off") != 0;
  computer.mesh.delay_ms = 20;
  computer.mesh.clock = (uint32_t)(computer.epochMillis() / 1000) - computer.millis() / 1000;
  computer.mesh.lost = [&](const std::string&) { return !computer.down.empty() && computer.down.count(SimMesh::bytes(computer.loop.step.key)); };
  computer.mesh.reply_lost = [&](const std::string& what) {
    for (size_t i = 0; i < computer.to_lose.size(); i++) {
      if (what.compare(0, computer.to_lose[i].size(), computer.to_lose[i]) != 0) continue;
      computer.to_lose.erase(computer.to_lose.begin() + i);
      return true;
    }
    return false;
  };
  const std::string repeaters = std::string(env("ATALAYA_REPEATERS", "")) + ",";
  for (size_t at = 0, end; (end = repeaters.find(',', at)) != std::string::npos; at = end + 1)
    if (end - at > 65) computer.addRepeater(repeaters.substr(at, 64), repeaters.substr(at + 65, end - at - 65));
  memset((void*)&computer.prefs, 0, sizeof(computer.prefs));
  memset(&computer.owners, 0, sizeof(computer.owners));
  for (int i = 0; i < MQTT_PREFS_SLOT_COUNT; i++) clearSlot(computer.prefs, i);
  strcpy(computer.prefs.mqtt_slot_preset[0], "analyzer-us");   // as a new device has it
  std::string settings = env("ATALAYA_SETTINGS", "");
  for (size_t at = 0; at < settings.size();) {
    size_t end = settings.find(',', at);
    if (end == std::string::npos) end = settings.size();
    const std::string one = settings.substr(at, end - at);
    const size_t equals = one.find('=');
    if (equals != std::string::npos) computer.console[one.substr(0, equals)] = one.substr(equals + 1);
    at = end + 1;
  }
  std::vector<char> buffers(3 * Link::kBufferBytes);
  Link link(computer, computer, buffers.data(), buffers.data() + Link::kBufferBytes, buffers.data() + 2 * Link::kBufferBytes);
  for (;;) link.run();
}
