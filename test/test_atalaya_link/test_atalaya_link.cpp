// The whole connection against a scripted server: a socket and a clock that the test moves.
#include <gtest/gtest.h>
#include <functional>
#include <string>
#include <vector>
#include "../../tools/atalaya_device/SimMesh.h"
#include "helpers/atalaya/AtalayaJsonMemory.h"
#include "helpers/atalaya/AtalayaLink.h"

using namespace atalaya;

static const char kRadio[] = "0b8f4c1e-3f55-4b3e-9d0c-6a1f5f0f7b11";
static const char kOther[] = "1b8f4c1e-3f55-4b3e-9d0c-6a1f5f0f7b11";
static const std::string kPublicKey(64, 'a');

struct World : LinkHost, Socket {
  // --- the device
  uint32_t now = 1000;
  int64_t epoch = 1800000000000LL;
  bool up = true, pause = false;
  Settings set;
  uint32_t set_number = 1;
  RadioFacts facts;
  uint32_t facts_number = 1;
  LinkStatus status;
  std::function<void()> on_sleep = [] {};
  std::vector<uint32_t> slept;

  // --- the server
  int http = 101;
  bool reachable = true, open_now = false, dead = false;
  int opened = 0;
  std::string to_device, request, wire;
  std::vector<JsonDocument> heard;
  std::vector<int> closes;
  bool confirm = true;
  std::function<void(JsonDocument&)> on_message = [](JsonDocument&) {};

  // --- the mesh loop
  SimLoop* sim = nullptr;   // with other nodes, in place of `console`
  bool step_waiting = false;
  std::vector<std::string> ran;
  std::function<void(StepReply&, const Step&)> console = [](StepReply& r, const Step& s) { r.known = true; snprintf(r.text, sizeof(r.text), "> %.150s", s.line); };
  Step step;
  std::string restarted, last_restart;
  int restarts = 0, broker_changes = 0;
  BrokerSet wanted;
  BrokerReport report_now;
  uint32_t report_number = 0;

  std::vector<char> in, out, box;
  Link link;

  World() : in(Link::kBufferBytes), out(Link::kBufferBytes), box(Link::kBufferBytes), link(*this, *this, in.data(), out.data(), box.data()) {
    parseUrl("wss://atalaya.example", set);
    strcpy(set.key, ("atl_edge_0123abcd_" + std::string(43, 'k')).c_str());
    set.enabled = true;
    strcpy(facts.public_key, kPublicKey.c_str());
    strcpy(facts.name, "Ridge");
    strcpy(facts.firmware, "v1.19.0");
    strcpy(facts.board, "Heltec V4 OLED");
    facts.add_repeater = facts.overwrite_oldest = true;   // nothing to change for keepRepeaters()
  }

  uint32_t millis() override { return now; }
  int64_t epochMillis() override { return epoch; }
  void random(uint8_t* o, size_t n) override { static uint8_t v = 0; while (n--) *o++ = ++v; }
  void sleep(uint32_t ms) override {
    now += ms;
    if (sim) { sim->mesh.now = now; sim->loop(); }
    on_sleep();
  }
  bool networkUp() override { return up; }
  uint32_t settings(Settings& o) override { o = set; return set_number; }
  uint32_t settingsNumber() override { return set_number; }
  uint32_t radio(RadioFacts& o) override { o = facts; return facts_number; }
  uint32_t radioNumber() override { return facts_number; }
  void report(const LinkStatus& s) override { status = s; }
  bool paused() override { return pause; }
  // As on a device. The sanitizers watch the ends of the blocks.
  struct Memory : WipedMemory {
    void* take(size_t size) override { return malloc(size); }
    void give(void* block) override { free(block); }
  } json;
  ArduinoJson::Allocator* jsonAllocator() override { return &json; }

  bool startStep(const Step& s) override { if (sim) return sim->start(s); if (step_waiting) return false; step_waiting = true; step = s; return true; }
  bool stepDone(StepReply& r) override {
    if (sim) return sim->done(r);
    if (!step_waiting) return false;
    step_waiting = false;
    ran.push_back(step.line);
    r = StepReply();
    console(r, step);
    return true;
  }
  void cancelStep() override { if (sim) sim->cancelled = true; }
  std::vector<NodeFacts> heard_nodes;
  bool missed = false;
  bool nextHeard(NodeFacts& o) override { if (heard_nodes.empty()) return false; o = heard_nodes.front(); heard_nodes.erase(heard_nodes.begin()); return true; }
  bool missedNodes() override { const bool m = missed; missed = false; return m; }
  void restart(const char* id) override { restarted = id; restarts++; }
  std::string updated;
  int updates = 0;
  void update(const char* id) override { updated = id; updates++; }
  void lastRestart(char id[kUuidSize]) override { strcpy(id, last_restart.c_str()); }
  int contacts_set = 0;
  void keepRepeaters() override {
    contacts_set++;
    if (facts.keepsRepeaters()) return;
    facts.add_repeater = facts.overwrite_oldest = true;
    facts.add_chat = facts.add_room = facts.add_sensor = false;
    facts_number++;
  }
  void wantBrokers(JsonObjectConst o) override { readBrokers(o, wanted); broker_changes++; }
  uint32_t brokers(BrokerReport& o) override { o = report_now; return report_number; }
  uint32_t brokersNumber() override { return report_number; }

  bool open(const Settings&, char* error, size_t size) override {
    if (!reachable) { snprintf(error, size, "no route"); return false; }
    opened++;
    open_now = true;
    dead = false;
    request.clear(); wire.clear(); to_device.clear();
    return true;
  }
  int read(uint8_t* o, size_t n) override {
    if (dead) return -1;
    if (n > to_device.size()) n = to_device.size();
    if (n > 7) n = 7;   // never a whole message at once
    memcpy(o, to_device.data(), n);
    to_device.erase(0, n);
    return (int)n;
  }
  bool write(const uint8_t* d, size_t n) override {
    if (dead) return false;
    if (request.find("\r\n\r\n") == std::string::npos) {
      request.append((const char*)d, n);
      answerUpgrade();
      return true;
    }
    wire.append((const char*)d, n);
    while (takeFrame()) {}
    return true;
  }
  void close() override { open_now = false; }

  void answerUpgrade() {
    if (http == 0) return;
    if (http != 101) { to_device += "HTTP/1.1 " + std::to_string(http) + " No\r\n\r\n"; return; }
    const size_t at = request.find("Sec-WebSocket-Key: ") + 19;
    char accept[ws::kAcceptSize];
    ws::acceptFor(request.substr(at, 24).c_str(), accept);
    to_device += "HTTP/1.1 101 Switching Protocols\r\nUpgrade: websocket\r\nConnection: Upgrade\r\nSec-WebSocket-Accept: " + std::string(accept) + "\r\n\r\n";
  }
  bool takeFrame() {
    if (wire.size() < 6) return false;
    size_t at = 2, n = (uint8_t)wire[1] & 0x7F;
    if (n == 126) { n = (uint8_t)wire[2] << 8 | (uint8_t)wire[3]; at = 4; }
    if (wire.size() < at + 4 + n) return false;
    const int op = wire[0] & 0x0F;
    std::string body;
    for (size_t i = 0; i < n; i++) body += (char)(wire[at + 4 + i] ^ wire[at + (i & 3)]);
    wire.erase(0, at + 4 + n);
    if (op == ws::Close) { closes.push_back((uint8_t)body[0] << 8 | (uint8_t)body[1]); return true; }
    if (op != ws::Text) return true;
    JsonDocument doc;
    EXPECT_EQ(deserializeJson(doc, body), DeserializationError::Ok) << body;
    heard.push_back(doc);
    if (doc["type"] == "hello") say("welcome", "{\"edgeId\":\"x\",\"heartbeatMs\":25000,\"maxFrameBytes\":65536}");
    if (doc["type"] == "ping") say("pong", "{}");
    if (confirm && (doc["type"] == "cmd.result" || doc["type"] == "credential.status")) say("received", "{\"id\":\"" + doc["id"].as<std::string>() + "\"}");
    on_message(doc);
    return true;
  }
  void frame(uint8_t first, const std::string& body) {
    to_device += (char)first;
    if (body.size() < 126) to_device += (char)body.size();
    else { to_device += (char)126; to_device += (char)(body.size() >> 8); to_device += (char)body.size(); }
    to_device += body;
  }
  void say(const std::string& type, const std::string& payload) {
    frame(0x81, "{\"v\":1,\"type\":\"" + type + "\",\"id\":\"x\",\"ts\":1,\"payload\":" + payload + "}");
  }
  void hangUp(int code, const std::string& reason = "") { frame(0x88, std::string{(char)(code >> 8), (char)code} + reason); }
  int count(const char* type) { int n = 0; for (auto& d : heard) n += d["type"] == type; return n; }
  JsonDocument last(const char* type) { JsonDocument r; for (auto& d : heard) if (d["type"] == type) r = d; return r; }
  // Runs one connection, which ends once `until` holds.
  void runUntil(std::function<bool()> until) {
    const uint32_t limit = now + 3600000;
    bool done = false;
    on_sleep = [this, until, limit, &done] {
      if (done) return;
      done = until();
      if (!done && now > limit) { ADD_FAILURE() << "it never came to that"; done = true; }
      if (done) set_number++;
    };
    link.run();
    on_sleep = [] {};
  }
};

static std::string sync(const char* id, const std::string& key, const char* kind = "onboard", const char* more = "") {
  return std::string("{\"version\":3,\"radios\":[{\"radioId\":\"") + id + "\",\"technology\":\"meshcore\",\"transport\":{\"kind\":\"" + kind +
         "\"},\"publicKey\":\"" + key + "\"" + more + "}]}";
}

TEST(Link, SaysWhatIsMissingBeforeItConnects) {
  World w;
  w.set.key[0] = 0;
  w.link.run();
  EXPECT_EQ(w.status.state, LinkState::NotSetUp);
  EXPECT_STREQ(w.status.error, "atalaya.key is missing");
  w.set.host[0] = 0; w.set_number++;
  w.link.run();
  EXPECT_STREQ(w.status.error, "atalaya.url is missing");
  w.set.enabled = false; w.set_number++;
  w.link.run();
  EXPECT_EQ(w.status.state, LinkState::Off);
  EXPECT_EQ(w.opened, 0);

  World n;
  n.up = false;
  n.link.run();
  EXPECT_EQ(n.status.state, LinkState::WaitingForNetwork);
  n.up = true; n.epoch = 5000;
  n.link.run();
  EXPECT_EQ(n.status.state, LinkState::WaitingForTime);
  EXPECT_EQ(n.opened, 0);
}

TEST(Link, LogsInAndShowsItsRadio) {
  World w;
  w.on_message = [&](JsonDocument& d) {
    if (d["type"] == "hello") w.say("radio.sync", sync(kRadio, kPublicKey));
  };
  w.runUntil([&] { return w.count("radio.status") == 1; });
  EXPECT_EQ(w.request.find("GET /api/edge/v1/ws HTTP/1.1\r\nHost: atalaya.example\r\n"), 0u);
  EXPECT_NE(w.request.find("\r\nAuthorization: Bearer atl_edge_0123abcd_"), std::string::npos);
  JsonDocument hello = w.last("hello");
  EXPECT_EQ(hello["payload"]["protocolVersion"], 7);
  EXPECT_EQ(hello["payload"]["device"]["radio"]["publicKey"], kPublicKey);
  EXPECT_EQ(hello["payload"]["device"]["features"][0], "nodes");
  EXPECT_TRUE(hello["payload"]["device"]["observer"].isNull());
  JsonDocument ack = w.last("radio.sync.ack");
  EXPECT_EQ(ack["payload"]["version"], 3);
  EXPECT_EQ(ack["payload"]["radios"][0]["state"], "connected");
  EXPECT_EQ(w.last("radio.status")["payload"]["radioId"], kRadio);
  EXPECT_EQ(w.status.state, LinkState::Online);
  EXPECT_EQ(w.closes.back(), 1001);
  EXPECT_FALSE(w.open_now);
  for (char c : w.in) ASSERT_EQ(c, 0);   // nothing the server sent stays behind
}

TEST(Link, RunsNoRadioButItsOwn) {
  World w;
  w.on_message = [&](JsonDocument& d) {
    if (d["type"] != "hello") return;
    w.say("radio.sync", sync(kRadio, std::string(64, 'b')));
    w.say("radio.sync", sync(kOther, kPublicKey, "usb"));
  };
  w.runUntil([&] { return w.count("radio.sync.ack") == 2; });
  for (auto& d : w.heard) {
    if (d["type"] == "radio.sync.ack") { EXPECT_EQ(d["payload"]["radios"][0]["state"], "error"); }
  }
  EXPECT_EQ(w.count("radio.status"), 0);
}

TEST(Link, ReportsAChangeOfItsRadioAndReconnectsForAnotherKey) {
  World w;
  w.on_message = [&](JsonDocument& d) {
    if (d["type"] == "hello") w.say("radio.sync", sync(kRadio, kPublicKey, "onboard", ",\"settings\":{\"pathHashSize\":2}"));
    if (d["type"] == "radio.status" && w.count("radio.status") == 1) { strcpy(w.facts.name, "Peak"); w.facts_number++; }
  };
  w.runUntil([&] { return w.count("radio.status") == 2; });
  JsonDocument s = w.last("radio.status");
  EXPECT_EQ(s["payload"]["info"]["name"], "Peak");
  EXPECT_TRUE(s["payload"]["info"]["settingsError"].is<const char*>());

  bool changed = false;
  w.on_message = [&](JsonDocument& d) {
    if (d["type"] == "hello" && !changed) { changed = true; strcpy(w.facts.public_key, std::string(64, 'c').c_str()); w.facts_number++; }
  };
  const uint32_t before = w.now;
  w.link.run();
  EXPECT_LT(w.now - before, 2000u);   // no wait: it comes back at once
  EXPECT_FALSE(w.open_now);
}

TEST(Link, SendsAResultAgainUntilItIsConfirmed) {
  World w;
  w.confirm = false;
  w.on_message = [&](JsonDocument& d) {
    if (d["type"] == "hello" && w.opened == 1) w.say("cmd.request", std::string("{\"commandId\":\"") + kRadio + "\",\"operations\":[{\"kind\":\"cli\",\"command\":\"get name\"}],\"timeoutMs\":60000}");
    if (d["type"] == "cmd.result" && w.opened == 1) w.dead = true;
  };
  w.link.run();
  ASSERT_EQ(w.count("cmd.result"), 1);
  EXPECT_EQ(w.status.state, LinkState::Connecting);
  const std::string id = w.last("cmd.result")["id"];
  w.confirm = true;
  uint32_t until = 0;
  w.runUntil([&] { if (!until && w.count("cmd.result") == 2) until = w.now + 40000; return until && w.now > until; });
  EXPECT_EQ(w.count("cmd.result"), 2);
  EXPECT_EQ(w.last("cmd.result")["id"], id);
  EXPECT_EQ(w.last("cmd.result")["payload"]["status"], "succeeded");
  EXPECT_EQ(w.ran.size(), 1u);
}

static std::string request(const std::string& id, const std::string& operations) {
  return "{\"commandId\":\"" + id + "\",\"radioId\":\"" + kRadio + "\",\"operations\":" + operations + ",\"priority\":\"interactive\",\"timeoutMs\":60000}";
}

TEST(Link, AcknowledgesAndRunsACommandOnce) {
  World w;
  w.on_message = [&](JsonDocument& d) {
    if (d["type"] == "hello") w.say("cmd.request", request(kOther, R"([{"kind":"cli","command":"get name"}])"));
    if (d["type"] == "cmd.result" && w.count("cmd.result") == 1) {
      w.say("cmd.request", request(kOther, R"([{"kind":"cli","command":"get name"}])"));
      w.say("cmd.cancel", std::string("{\"commandId\":\"") + kOther + "\"}");
      w.say("ping", "{}");
    }
  };
  w.runUntil([&] { return w.count("pong") == 1; });
  EXPECT_EQ(w.last("cmd.ack")["payload"]["queuePosition"], 0);
  EXPECT_EQ(w.count("cmd.ack"), 1);
  EXPECT_EQ(w.count("cmd.result"), 1);
  EXPECT_EQ(w.last("cmd.result")["payload"]["results"][0]["data"], "> get name");
  EXPECT_EQ(w.ran.size(), 1u);
}

TEST(Link, RefusesAResultThatDoesNotFit) {
  World w;
  w.console = [](StepReply& r, const Step&) { r.known = true; memset(r.text, '"', kLineSize - 1); };
  std::string operations;
  for (int i = 0; i < 100; i++) operations += std::string(i ? "," : "[") + R"({"kind":"cli","command":"x"})";
  w.on_message = [&](JsonDocument& d) { if (d["type"] == "hello") w.say("cmd.request", request(kOther, operations + "]")); };
  w.runUntil([&] { return w.count("cmd.result") == 1; });
  EXPECT_EQ(w.last("cmd.result")["payload"]["status"], "failed");
  EXPECT_EQ(w.last("cmd.result")["payload"]["results"].size(), 0u);
}

TEST(Link, UpdatesOnceTheServerHasTheResultAndSaysWhyItFailed) {
  World w;
  w.facts.update.able = true;
  strcpy(w.facts.update.version, "v1.19.0.2");
  bool answered = false;
  w.on_message = [&](JsonDocument& d) {
    if (d["type"] == "hello") {
      EXPECT_EQ(d["payload"]["device"]["features"][1], "update");
      w.say("radio.sync", sync(kRadio, kPublicKey));
      w.say("cmd.request", request(kOther, R"([{"kind":"update","from":"v1.19.0","to":"v1.19.0.2"}])"));
    }
    if (d["type"] == "cmd.result") { answered = true; EXPECT_EQ(d["payload"]["status"], "succeeded"); EXPECT_EQ(w.updates, 0); }
  };
  w.runUntil([&] { return w.updates == 1; });
  EXPECT_TRUE(answered);
  EXPECT_EQ(w.updated, kOther);
  EXPECT_EQ(w.restarts, 0);

  // It stays away while it installs. When that fails, it comes back with the reason.
  w.on_message = [](JsonDocument&) {};
  w.pause = true;
  const int opened = w.opened;
  w.link.run();
  EXPECT_EQ(w.opened, opened);
  strcpy(w.facts.update.failed, "manifest HTTP 404");
  w.facts_number++;
  w.pause = false;
  w.runUntil([&] { return w.count("hello") == 2; });
  EXPECT_EQ(w.last("hello")["payload"]["device"]["radio"]["update"]["failed"], "manifest HTTP 404");

  // Its owner lets Atalaya only read it: shown, but nothing to press.
  World reads;
  reads.set.self = SelfAccess::Read;
  reads.facts.update = w.facts.update;
  reads.runUntil([&] { return reads.count("hello") == 1; });
  EXPECT_EQ(reads.last("hello")["payload"]["device"]["features"].size(), 1u);
  EXPECT_EQ(reads.last("hello")["payload"]["device"]["radio"]["update"]["version"], "v1.19.0.2");
}

TEST(Link, RestartsOnceTheServerHasTheResult) {
  World w;
  uint32_t result_at = 0;
  w.on_message = [&](JsonDocument& d) {
    if (d["type"] == "hello") w.say("cmd.request", request(kOther, R"([{"kind":"reboot"}])"));
    if (d["type"] == "cmd.result") { result_at = w.now; EXPECT_EQ(w.restarts, 0); }
  };
  w.runUntil([&] { return w.restarts == 1; });
  EXPECT_EQ(w.restarted, kOther);
  EXPECT_LT(w.now - result_at, 1000u);

  World lost;   // the server never confirms, and the connection is gone
  lost.confirm = false;
  lost.on_message = [&](JsonDocument& d) {
    if (d["type"] == "hello" && lost.opened == 1) lost.say("cmd.request", request(kOther, R"([{"kind":"reboot"}])"));
    if (d["type"] == "cmd.result") { result_at = lost.now; lost.dead = true; lost.reachable = false; }
  };
  for (int i = 0; i < 20 && !lost.restarts; i++) lost.link.run();
  EXPECT_EQ(lost.restarts, 1);
  EXPECT_GE(lost.now - result_at, 10000u);

  // After it, the server sends the command again: answered, not done again.
  World after;
  after.last_restart = kOther;
  after.on_message = [&](JsonDocument& d) { if (d["type"] == "hello") after.say("cmd.request", request(kOther, R"([{"kind":"reboot"}])")); };
  after.runUntil([&] { return after.count("cmd.result") == 1; });
  EXPECT_EQ(after.last("cmd.result")["payload"]["status"], "succeeded");
  EXPECT_EQ(after.restarts, 0);
}

TEST(Link, KeepsOnlyRepeatersOnTheContactListOncePerConnection) {
  auto policy = [](JsonDocument d) { return d["payload"]["info"]["contacts"]["policy"].as<std::string>(); };
  auto world = [](World& w, const std::string& key) {
    w.facts.add_chat = w.facts.add_room = w.facts.add_sensor = true;
    w.facts.overwrite_oldest = false;
    w.on_message = [&w, key](JsonDocument& d) {
      if (d["type"] == "hello") w.say("radio.sync", sync(kRadio, key));
      if (d["type"] == "radio.sync.ack" && w.count("radio.sync.ack") == 1) w.say("radio.sync", sync(kRadio, key));
    };
  };
  World w;
  world(w, kPublicKey);
  w.runUntil([&] { return w.count("radio.sync.ack") == 2 && policy(w.last("radio.status")) == "applied"; });
  EXPECT_EQ(w.contacts_set, 1);
  JsonDocument now = w.last("radio.status");
  EXPECT_EQ(now["payload"]["info"]["contacts"]["autoAdd"].size(), 1u);
  EXPECT_EQ(now["payload"]["info"]["contacts"]["autoAdd"][0], "repeater");
  EXPECT_EQ(now["payload"]["info"]["contacts"]["overwriteOldest"], true);

  // The app changes it meanwhile: that is shown, and set again with the next connection.
  w.on_message = [&](JsonDocument& d) {
    if (d["type"] == "hello") w.say("radio.sync", sync(kRadio, kPublicKey));
    if (d["type"] == "radio.status" && w.contacts_set == 2 && policy(d) == "applied") { w.facts.add_chat = true; w.facts_number++; w.contacts_set = 10; }
  };
  w.runUntil([&] { return w.contacts_set == 10 && policy(w.last("radio.status")) == "device"; });
  w.on_message = [&](JsonDocument& d) { if (d["type"] == "hello") w.say("radio.sync", sync(kRadio, kPublicKey)); };
  w.runUntil([&] { return w.contacts_set == 11 && policy(w.last("radio.status")) == "applied"; });

  // Not when its owner lets Atalaya only read it, nor for a radio it is not.
  World read;
  world(read, kPublicKey);
  read.set.self = SelfAccess::Read;
  read.runUntil([&] { return read.count("radio.sync.ack") == 2; });
  EXPECT_EQ(read.contacts_set, 0);
  EXPECT_EQ(policy(read.last("radio.status")), "device");
  World other;
  world(other, std::string(64, 'b'));
  other.runUntil([&] { return other.count("radio.sync.ack") == 2; });
  EXPECT_EQ(other.contacts_set, 0);
}

TEST(Link, HandsOverTheBrokersAndReportsOnThem) {
  World w;
  w.facts.max_brokers = 5;
  const char* more = ",\"observer\":{\"region\":\"aus\",\"brokers\":[{\"brokerId\":\"2b8f4c1e-3f55-4b3e-9d0c-6a1f5f0f7b11\",\"url\":\"WS://b.example\",\"auth\":{\"kind\":\"none\"}}]}";
  std::vector<uint32_t> reports;
  w.on_message = [&](JsonDocument& d) {
    if (d["type"] == "hello") {
      EXPECT_EQ(d["payload"]["device"]["observer"]["maxBrokers"], 5);
      w.say("radio.sync", sync(kRadio, kPublicKey, "onboard", more));
    }
    if (d["type"] == "radio.sync.ack") { w.report_now.count = 1; strcpy(w.report_now.entry[0].id, w.wanted.broker[0].id); w.report_now.entry[0].state = BrokerReport::Connecting; w.report_now.entry[0].error[0] = 0; w.report_now.entry[0].published = 0; w.report_number = 1; }
    if (d["type"] == "observer.status") { reports.push_back(w.now); w.report_number++; }
  };
  w.runUntil([&] { return reports.size() == 3; });
  EXPECT_STREQ(w.wanted.region, "AUS");
  EXPECT_STREQ(w.wanted.broker[0].url, "ws://b.example");
  EXPECT_EQ(w.last("observer.status")["payload"]["brokers"][0]["state"], "connecting");
  EXPECT_GE(reports[2] - reports[1], 5000u);   // however often it changes

  w.on_message = [&](JsonDocument& d) { if (d["type"] == "hello") { w.say("edge.revoke", "{\"reason\":\"rotated\"}"); w.hangUp(4001); } };
  w.on_sleep = [&] { w.set_number++; };
  const int before = w.broker_changes;
  w.link.run();
  EXPECT_EQ(w.broker_changes, before);
  w.on_message = [&](JsonDocument& d) { if (d["type"] == "hello") { w.say("edge.revoke", "{\"reason\":\"revoked\"}"); w.hangUp(4001); } };
  w.on_sleep = [&] { if (w.closes.size() && !w.open_now) w.set_number++; };
  w.link.run();
  EXPECT_EQ(w.broker_changes, before + 1);
  EXPECT_EQ(w.wanted.count, 0);
}

TEST(Link, TakesNoBrokersWhenItsOwnerLetsAtalayaOnlyRead) {
  World w;
  w.facts.max_brokers = 5;
  w.set.self = SelfAccess::Read;
  w.on_message = [&](JsonDocument& d) {
    if (d["type"] == "hello") {
      EXPECT_TRUE(d["payload"]["device"]["observer"].isNull());
      w.say("radio.sync", sync(kRadio, kPublicKey, "onboard", ",\"observer\":{\"region\":\"aus\",\"brokers\":[{\"brokerId\":\"2b8f4c1e-3f55-4b3e-9d0c-6a1f5f0f7b11\",\"url\":\"ws://b.example\",\"auth\":{\"kind\":\"none\"}}]}"));
    }
  };
  w.runUntil([&] { return w.count("radio.status") == 1; });
  EXPECT_EQ(w.wanted.count, 0);
}

// A world with one repeater, which knows this radio.
struct MeshWorld : World {
  SimMesh mesh;
  SimLoop loop{mesh};
  const std::string repeater = std::string(32, '\x11');
  std::string more;
  MeshWorld() {
    sim = &loop;
    mesh.add(repeater).admin = true;
    on_message = [this](JsonDocument& d) { if (d["type"] == "hello") say("radio.sync", sync(kRadio, kPublicKey, "onboard", more.c_str())); };
  }
  void command(const char* id, const std::string& operations) {
    say("cmd.request", std::string("{\"commandId\":\"") + id + "\",\"radioId\":\"" + kRadio + "\",\"priority\":\"interactive\",\"timeoutMs\":60000,\"target\":{\"publicKey\":\"" +
                           std::string(64, '1') + "\"},\"operations\":" + operations + "}");
  }
};

TEST(Link, EnrollsARepeaterAndSaysSoUntilThatIsConfirmed) {
  MeshWorld w;
  w.mesh.repeaters[w.repeater].admin = false;
  w.confirm = false;
  bool asked = false;
  auto up = w.on_message;
  w.on_message = [&](JsonDocument& d) {
    up(d);
    if (d["type"] != "radio.status" || asked) return;
    asked = true;
    w.say("credential.set", std::string("{\"commandId\":\"") + kOther + "\",\"radioId\":\"" + kRadio + "\",\"secret\":\"password\"}");
    w.command(kOther, R"([{"kind":"enrol"}])");
  };
  w.runUntil([&] { return w.count("cmd.result") == 1; });
  EXPECT_EQ(w.last("cmd.result")["payload"]["status"], "succeeded");
  EXPECT_EQ(w.last("cmd.result")["payload"]["route"]["now"]["kind"], "direct");
  EXPECT_EQ(w.last("cmd.progress")["payload"]["result"]["index"], 0);
  JsonDocument trust = w.last("credential.status");
  EXPECT_EQ(trust["payload"]["radioId"], kRadio);
  EXPECT_EQ(trust["payload"]["trusted"], true);
  for (auto& d : w.heard) { std::string text; serializeJson(d, text); EXPECT_EQ(text.find("password"), std::string::npos) << text; }
}

TEST(Link, ReportsTheNodesItHears) {
  MeshWorld w;
  for (int i = 1; i <= 30; i++) w.mesh.contacts[std::string(32, (char)i)] = NodeRoute();
  NodeFacts node;
  memset(&node, 0, sizeof(node));
  memcpy(node.key, w.repeater.data(), 32);
  strcpy(node.name, "Hilltop");
  node.type = 2;
  w.heard_nodes.push_back(node);
  w.runUntil([&] { return w.count("node.discovered") == 2 && w.count("node.advert") == 1; });
  EXPECT_EQ(w.last("node.advert")["payload"]["node"]["name"], "Hilltop");
  EXPECT_EQ(w.last("node.advert")["payload"]["radioId"], kRadio);
  EXPECT_EQ(w.last("node.discovered")["payload"]["nodes"].size(), 6u);
  EXPECT_EQ(w.count("cmd.result"), 0);

  // Some were heard while nobody could take them: the whole list again.
  w.heard.clear();
  bool told = false;
  w.runUntil([&] { if (w.count("node.discovered") == 2 && !told) { told = true; w.missed = true; } return w.count("node.discovered") == 4; });

  // Not when Atalaya does not want them, or the owner does not.
  for (int i = 0; i < 2; i++) {
    MeshWorld q;
    q.mesh.contacts[q.repeater] = NodeRoute();
    q.heard_nodes.push_back(node);
    q.missed = true;
    if (i == 0) q.more = ",\"reportNodes\":false";
    else q.set.nodes = false;
    const uint32_t start = q.now;
    q.runUntil([&] { return q.now - start > 30000; });
    EXPECT_EQ(q.count("node.discovered") + q.count("node.advert"), 0);
    EXPECT_EQ(q.last("hello")["payload"]["device"]["features"].size(), i == 0 ? 1u : 0u);
  }
}

TEST(Link, FinishesACommandWhileTheConnectionIsLost) {
  MeshWorld w;
  bool asked = false;
  auto up = w.on_message;
  w.on_message = [&](JsonDocument& d) {
    up(d);
    if (d["type"] == "radio.status" && !asked) { asked = true; w.command(kOther, R"([{"kind":"login","role":"admin"},{"kind":"cli","command":"set tx 9"},{"kind":"cli","command":"get tx"}])"); }
  };
  uint32_t limit = w.now + 600000;
  // The first message on the air breaks the connection, and the server is away for some time.
  w.on_sleep = [&] {
    ASSERT_LT(w.now, limit);
    if (!w.mesh.sent.empty() && w.opened == 1) { w.dead = true; w.reachable = w.mesh.repeaters[w.repeater].ran.size() == 2; }
    if (w.count("cmd.result")) w.set_number++;
  };
  for (int i = 0; i < 20 && !w.count("cmd.result"); i++) w.link.run();
  JsonDocument r = w.last("cmd.result");
  EXPECT_EQ(r["payload"]["status"], "succeeded");
  EXPECT_EQ(r["payload"]["results"][2]["data"], "> 9");
  EXPECT_EQ(w.mesh.repeaters[w.repeater].ran.size(), 2u);
  EXPECT_EQ(w.opened, 2);
}

TEST(Link, WaitsAsTheEndingAsks) {
  World w;
  auto waited = [&] { const uint32_t t = w.now; w.link.run(); return w.now - t; };
  w.http = 401;
  EXPECT_GE(waited(), 600000u);
  EXPECT_EQ(w.status.state, LinkState::KeyRefused);
  w.http = 502;
  EXPECT_LE(waited(), 2000u);
  EXPECT_STREQ(w.status.error, "the server answered HTTP 502");
  w.http = 0;
  EXPECT_GE(waited(), 15000u);
  w.http = 101;
  w.on_message = [&](JsonDocument& d) { if (d["type"] == "hello") w.hangUp(4000); };
  EXPECT_GE(waited(), 300000u);
  EXPECT_STREQ(w.status.error, "another edge connected with this key");
  w.on_message = [&](JsonDocument& d) { if (d["type"] == "hello") w.hangUp(4426, "Update the server"); };
  EXPECT_GE(waited(), 3600000u);
  EXPECT_EQ(w.status.state, LinkState::VersionRefused);
  EXPECT_STREQ(w.status.error, "closed by the server, 4426 Update the server");
  w.reachable = false;
  waited();
  EXPECT_STREQ(w.status.error, "no route");
}

TEST(Link, ARevokedKeyStaysOffUntilTheSettingsChange) {
  World w;
  w.on_message = [&](JsonDocument& d) { if (d["type"] == "hello") w.hangUp(4001); };
  const uint32_t week = w.now + 7 * 86400000u;
  w.on_sleep = [&] { if (w.now > week) w.set_number++; };
  w.link.run();
  EXPECT_GT(w.now, week);
  EXPECT_EQ(w.opened, 1);
  EXPECT_EQ(w.status.state, LinkState::KeyRefused);
}

TEST(Link, NoticesASilentServerAndKeepsAQuietOne) {
  World w;
  const uint32_t start = w.now;
  w.runUntil([&] { return w.now - start > 600000; });
  EXPECT_EQ(w.opened, 1);
  EXPECT_NEAR(w.count("ping"), 24, 2);

  World gone;
  gone.on_sleep = [&] { gone.to_device.clear(); };
  gone.on_message = [&](JsonDocument& d) { if (d["type"] == "ping") gone.to_device.clear(); };
  gone.link.run();
  EXPECT_FALSE(gone.open_now);
}

TEST(Link, LetsGoOfTheNetworkForAFirmwareUpdate) {
  World w;
  w.on_message = [&](JsonDocument& d) { if (d["type"] == "hello") w.pause = true; };
  w.link.run();
  EXPECT_FALSE(w.open_now);
  w.link.run();
  EXPECT_EQ(w.opened, 1);
  EXPECT_EQ(w.status.state, LinkState::WaitingForNetwork);
}

TEST(Link, SurvivesNonsense) {
  World w;
  w.on_message = [&](JsonDocument& d) {
    if (d["type"] != "hello") return;
    w.frame(0x81, "not json");
    w.frame(0x81, "[]");
    w.frame(0x81, "{\"type\":5,\"payload\":7}");
    w.say("radio.sync", "{\"radios\":[{\"radioId\":\"short\"},{},7]}");
    w.say("cmd.request", "{}");
    w.say("radio.test", "{\"testId\":\"\\\"\"}");
    w.say("something.new", "{\"a\":[1,2,3]}");
    w.say("ping", "{}");
  };
  w.runUntil([&] { return w.count("pong") == 1; });
  EXPECT_EQ(w.count("radio.sync.ack"), 1);
  EXPECT_EQ(w.last("radio.sync.ack")["payload"]["radios"].size(), 0u);

  World large;
  large.on_message = [&](JsonDocument& d) {
    if (d["type"] == "hello") large.frame(0x81, std::string(kMaxFrameBytes + 1, ' '));
  };
  large.link.run();
  EXPECT_EQ(large.closes.back(), 1009);
}

int main(int argc, char** argv) {
  ::testing::InitGoogleTest(&argc, argv);
  return RUN_ALL_TESTS();
}
