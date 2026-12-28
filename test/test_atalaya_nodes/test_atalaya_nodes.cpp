// Atalaya's commands to other nodes: the queue, the operations and the matching of replies, against
// repeaters that answer as the real ones do, on a clock the test moves.
#include <gtest/gtest.h>
#include <algorithm>
#include <set>
#include "../../tools/atalaya_device/SimMesh.h"
#include "helpers/atalaya/AtalayaCommands.h"

using namespace atalaya;

static const std::string kKey(32, '\x11'), kOtherKey(32, '\x22');
static const std::string kHex(64, '1');

struct Edge : StepRunner {
  SimMesh mesh;
  SimLoop loop{mesh};
  Commands commands{ArduinoJson::detail::DefaultAllocator::instance()};
  std::vector<JsonDocument> progress, trust, nodes, results;
  int next_id = 0;
  std::string last_id;
  std::function<void()> tick = [] {};

  Edge() { commands.setSelf(std::string(64, 'c').c_str()); mesh.now = 1000; }
  SimRepeater& trusted() { SimRepeater& r = mesh.add(kKey); r.admin = true; return r; }

  bool startStep(const Step& s) override { return loop.start(s); }
  bool stepDone(StepReply& r) override { return loop.done(r); }
  void cancelStep() override { loop.cancelled = true; }

  std::string id() { char v[kUuidSize]; snprintf(v, sizeof(v), "0b8f4c1e-3f55-4b3e-9d0c-6a1f5f0f%04x", ++next_id); return last_id = v; }
  int add(const std::string& operations, int timeout = 300000, const std::string& route = "", const char* priority = "read") {
    JsonDocument doc;
    const std::string text = "{\"operations\":" + operations + ",\"timeoutMs\":" + std::to_string(timeout) + ",\"priority\":\"" + priority +
                             "\",\"target\":{\"publicKey\":\"" + kHex + "\"" + (route.empty() ? "" : ",\"route\":" + route) + "}}";
    EXPECT_EQ(deserializeJson(doc, text), DeserializationError::Ok) << text;
    return commands.add(id().c_str(), doc.as<JsonObjectConst>(), mesh.now);
  }
  void turn() {
    mesh.now += 10;
    loop.loop();
    tick();
    JsonDocument doc;
    bool restart = false;
    const char* type = commands.pump(*this, mesh.now, doc.to<JsonObject>(), restart);
    if (!type) return;
    (strcmp(type, "cmd.progress") == 0 ? progress : strcmp(type, "credential.status") == 0 ? trust : strcmp(type, "node.discovered") == 0 ? nodes : results).push_back(doc);
  }
  JsonDocument result() {
    const size_t had = results.size();
    for (int i = 0; i < 100000 && results.size() == had; i++) turn();
    EXPECT_EQ(results.size(), had + 1) << "it never ended";
    return results.empty() ? JsonDocument() : results.back();
  }
  JsonDocument run(const std::string& operations, int timeout = 300000, const std::string& route = "") {
    add(operations, timeout, route);
    return result();
  }
  int sent(const std::string& what) const { int n = 0; for (auto& s : mesh.sent) n += s == what; return n; }
};

static std::string cli(const std::string& line, const std::string& more = "") { return "{\"kind\":\"cli\",\"command\":\"" + line + "\"" + more + "}"; }
static const std::string kRetry = ",\"retry\":{\"times\":3,\"delayMs\":5000}";

TEST(Nodes, RunsConsoleLinesAfterOneLogin) {
  Edge e;
  SimRepeater& r = e.trusted();
  JsonDocument d = e.run("[{\"kind\":\"login\",\"role\":\"admin\"}," + cli("get name") + "," + cli("set tx 20") + "]");
  EXPECT_EQ(d["status"], "succeeded");
  EXPECT_EQ(d["results"][0]["data"]["role"], "admin");
  EXPECT_EQ(d["results"][1]["data"], "> Hilltop");
  EXPECT_EQ(d["results"][2]["data"], "OK");
  EXPECT_EQ(r.settings["tx"], "20");
  EXPECT_EQ(e.sent("login"), 1);
  EXPECT_EQ(e.progress.size(), 3u);
  EXPECT_EQ(e.progress[1]["result"]["index"], 1);
  // It flooded, and the reply taught it the way.
  EXPECT_EQ(d["route"]["used"]["kind"], "flood");
  EXPECT_EQ(d["route"]["now"]["path"], "abcd");
  EXPECT_EQ(d["route"]["now"]["hashSize"], 1);

  // The next command trusts that login for a while, and then not.
  e.run("[" + cli("get tx") + "]");
  EXPECT_EQ(e.sent("login"), 1);
  e.mesh.now += 11 * 60000;
  e.run("[" + cli("get tx") + "]");
  EXPECT_EQ(e.sent("login"), 2);
}

TEST(Nodes, SetsTheRouteItIsGiven) {
  Edge e;
  e.trusted();
  JsonDocument d = e.run("[" + cli("get name") + "]", 60000, R"({"kind":"direct","path":"a1b2c3d4","hashSize":2})");
  EXPECT_EQ(d["route"]["used"]["path"], "a1b2c3d4");
  EXPECT_EQ(d["route"]["used"]["hashSize"], 2);
  EXPECT_EQ(e.mesh.contacts[kKey].length, 1 << 6 | 2);
  d = e.run("[" + cli("get name") + "]", 60000, R"({"kind":"direct","path":"","hashSize":3})");
  EXPECT_EQ(d["route"]["used"]["path"], "");
  EXPECT_EQ(d["route"]["used"]["hashSize"], 1);
  d = e.run("[" + cli("get name") + "]", 60000, R"({"kind":"direct","path":"a1b2c3","hashSize":2})");
  EXPECT_FALSE(d["route"]["error"].isNull());
  EXPECT_EQ(d["status"], "succeeded");
}

TEST(Nodes, AsksAgainAfterALostReplyAndTakesALateOne) {
  Edge e;
  e.trusted();
  int losses = 1;
  e.mesh.reply_lost = [&](const std::string& w) { return w == "ask set tx 9" && losses-- > 0; };
  JsonDocument d = e.run("[" + cli("set tx 9") + "]");
  EXPECT_EQ(d["status"], "succeeded");
  EXPECT_EQ(e.sent("ask set tx 9"), 2);
  EXPECT_EQ(e.sent("login"), 2);           // a lost reply and an ended session look the same

  // With `retry` each try goes out once.
  e.mesh.sent.clear();
  losses = 2;
  d = e.run("[" + cli("set tx 9", kRetry) + "]");
  EXPECT_EQ(d["status"], "succeeded");
  EXPECT_EQ(e.sent("ask set tx 9"), 3);

  // The reply to the first try, after it was given up, answers the second without sending it.
  e.mesh.sent.clear();
  e.mesh.reply_lost = [](const std::string&) { return false; };
  bool first = true;
  e.mesh.later = [&](const std::string& w) { if (w != "ask get name" || !first) return 0u; first = false; return 9000u; };
  d = e.run("[" + cli("get name", kRetry) + "," + cli("get tx") + "]");
  EXPECT_EQ(d["results"][0]["data"], "> Hilltop");
  EXPECT_EQ(d["results"][1]["data"], "> 9");
  EXPECT_EQ(e.sent("ask get name"), 1);
  EXPECT_TRUE(e.mesh.for_app.empty());     // and never reaches the app
}

TEST(Nodes, NeverRepeatsARestartOrAnErase) {
  for (const char* line : {"reboot", "erase", "start ota"}) {
    Edge e;
    e.trusted();
    e.mesh.reply_lost = [&](const std::string& w) { return w.compare(0, 4, "ask ") == 0; };
    JsonDocument d = e.run("[" + cli(line) + "]");
    EXPECT_EQ(d["status"], "failed");
    EXPECT_EQ(d["results"][0]["code"], "timeout");
    EXPECT_EQ(e.sent(std::string("ask ") + line), 1) << line;
  }
  EXPECT_FALSE(repeatable(" erase"));
  EXPECT_FALSE(repeatable("start  ota"));
  EXPECT_FALSE(repeatable("REBOOT now"));
  for (const char* line : {"rebooted", "start", "get reboot", "startota", "set name erase"}) EXPECT_TRUE(repeatable(line)) << line;

  Edge e;
  SimRepeater& r = e.trusted();
  JsonDocument d = e.run(R"([{"kind":"reboot"}])");
  EXPECT_EQ(d["status"], "succeeded");
  EXPECT_EQ(d["results"][0]["data"], "sent");
  EXPECT_EQ(r.restarts, 1);
  e.run("[" + cli("get tx") + "]");
  EXPECT_EQ(e.sent("login"), 2);            // the restart ended the session
}

TEST(Nodes, SaysWhenItIsNotTrusted) {
  Edge e;
  e.mesh.add(kKey);
  JsonDocument d = e.run("[" + cli("get name") + "]");
  EXPECT_EQ(d["results"][0]["code"], "timeout");      // a repeater ignores a stranger
  EXPECT_EQ(e.sent("login"), 2);
  EXPECT_TRUE(e.trust.empty());

  Edge g;
  g.mesh.add(kKey).guest = true;
  d = g.run("[" + cli("get name", ",\"optional\":true") + "," + cli("get tx") + "]");
  EXPECT_EQ(d["results"][0]["code"], "untrusted");
  ASSERT_GE(g.trust.size(), 1u);
  EXPECT_EQ(g.trust[0]["trusted"], false);
  EXPECT_EQ(g.trust[0]["publicKey"], kHex);
  EXPECT_NE(std::string(g.trust[0]["reason"] | "").find("guest"), std::string::npos);
  EXPECT_EQ(g.run(R"([{"kind":"login","role":"guest"}])")["results"][0]["data"]["role"], "guest");
}

TEST(Nodes, GivesUpOnANodeThatWentQuiet) {
  Edge e;
  e.trusted();
  std::string ops = "[" + cli("get name");
  for (int i = 0; i < 6; i++) ops += "," + cli("get tx", ",\"optional\":true" + (i ? "" : std::string()));
  int asked = 0;
  e.mesh.lost = [&](const std::string& w) { return w == "ask get tx" && ++asked; };
  JsonDocument d = e.run(ops + "]");
  EXPECT_EQ(d["status"], "failed");
  EXPECT_EQ(d["results"].size(), 3u);

  // One that answers is asked for everything.
  e.mesh.lost = [](const std::string&) { return false; };
  d = e.run("[" + cli("get nothing", ",\"optional\":true") + "," + cli("get other", ",\"optional\":true") + "," + cli("get tx") + "]");
  EXPECT_EQ(d["status"], "succeeded");
  EXPECT_EQ(d["results"][0]["code"], "unsupported");
}

TEST(Nodes, ReadsStatusAndSensors) {
  Edge e;
  e.trusted();
  JsonDocument d = e.run(R"([{"kind":"login","role":"admin"},{"kind":"status"},{"kind":"telemetry"}])");
  ASSERT_EQ(d["status"], "succeeded");
  JsonObjectConst s = d["results"][1]["data"];
  EXPECT_EQ(s["batteryMv"], 4021);
  EXPECT_EQ(s["noiseFloor"], -104);
  EXPECT_EQ(s["lastRssi"], -87);
  EXPECT_EQ(s["lastSnr"], -5.25);
  EXPECT_EQ(s["packetsRecv"], 1000);
  EXPECT_EQ(s["packetsSent"], 200);
  EXPECT_EQ(s["txAirtimeS"], 33);
  EXPECT_EQ(s["uptimeS"], 86400);
  EXPECT_EQ(s["sentFlood"], 150);
  EXPECT_EQ(s["sentDirect"], 50);
  EXPECT_EQ(s["recvFlood"], 700);
  EXPECT_EQ(s["recvDirect"], 300);
  EXPECT_EQ(s["errEvents"], 3);
  EXPECT_EQ(s["directDups"], 4);
  EXPECT_EQ(s["floodDups"], 5);
  EXPECT_EQ(s["rxAirtimeS"], 44);
  EXPECT_EQ(s["recvErrors"], 6);
  std::string lpp;
  serializeJson(d["results"][2]["data"]["lpp"], lpp);
  EXPECT_EQ(lpp, R"([{"channel":1,"type":"voltage","value":4.02},{"channel":1,"type":"temperature","value":-3.5},{"channel":2,"type":"humidity","value":45.5}])");
}

TEST(Nodes, WalksTheNeighborTable) {
  Edge e;
  SimRepeater& r = e.trusted();
  for (int i = 0; i < 37; i++) r.addNeighbour(i + 1, 10 * i, (int8_t)(i - 40));
  JsonDocument d = e.run(R"([{"kind":"neighbours","pageSize":20,"prefixBytes":4}])");
  ASSERT_EQ(d["status"], "succeeded");
  JsonObjectConst n = d["results"][0]["data"];
  EXPECT_EQ(n["total"], 37);
  EXPECT_EQ(n["rows"].size(), 37u);
  EXPECT_EQ(n["complete"], true);
  EXPECT_EQ(n["pages"], 3);
  EXPECT_EQ(n["source"], "binary");
  EXPECT_EQ(n["rows"][0]["prefix"], "01010101");
  EXPECT_EQ(n["rows"][36]["heardSecsAgo"], 360);
  EXPECT_EQ(n["rows"][0]["snr"], -10);

  // The second page gets no reply at all: what was read still counts.
  e.mesh.sent.clear();
  e.mesh.lost = [](const std::string& w) { return w == "request 6 from 14"; };
  d = e.run(R"([{"kind":"neighbours","pageSize":20}])");
  n = d["results"][0]["data"];
  EXPECT_EQ(d["status"], "succeeded");
  EXPECT_EQ(n["complete"], false);
  EXPECT_EQ(n["stoppedCode"], "timeout");
  EXPECT_EQ(n["rows"].size(), 14u);
  EXPECT_EQ(e.sent("request 6 from 14"), 4);
  EXPECT_EQ(e.sent("login"), 3);

  // Nothing read: it failed.
  d = e.run(R"([{"kind":"neighbours","offset":14}])");
  EXPECT_EQ(d["results"][0]["code"], "timeout");

  // Out of time half-way.
  d = e.run(R"([{"kind":"neighbours","pageSize":20}])", 12000);
  EXPECT_EQ(d["status"], "succeeded");
  EXPECT_EQ(d["results"][0]["data"]["stoppedError"], "The read ran out of time.");
}

TEST(Nodes, EnrollsWithThePasswordAndForgetsIt) {
  Edge e;
  SimRepeater& r = e.mesh.add(kKey);
  std::set<std::string> lost_once;   // the first of each kind
  e.mesh.reply_lost = [&](const std::string& w) { return lost_once.insert(w).second; };
  const std::string id = "0b8f4c1e-3f55-4b3e-9d0c-6a1f5f0f0001";
  e.commands.setSecret(id.c_str(), "password", e.mesh.now);
  EXPECT_EQ(e.commands.secretsHeld(), 1);
  JsonDocument d = e.run(R"([{"kind":"enrol"}])");
  EXPECT_EQ(d["status"], "succeeded") << (d["error"] | "");
  EXPECT_EQ(d["results"][0]["data"]["role"], "admin");
  EXPECT_EQ(d["results"][0]["data"]["firmware"], "1.19.0");
  EXPECT_EQ(r.ran.back(), "setperm " + std::string(64, 'c') + " 3");
  ASSERT_EQ(e.trust.size(), 1u);
  EXPECT_EQ(e.trust[0]["trusted"], true);
  EXPECT_EQ(e.trust[0]["firmware"], "1.19.0");
  EXPECT_EQ(e.commands.secretsHeld(), 0);
  std::string all;
  for (auto* list : {&e.progress, &e.trust, &e.results}) for (auto& m : *list) {
    serializeJson(m, all);
    EXPECT_EQ(all.find("password"), std::string::npos) << all;
  }
}

TEST(Nodes, SaysWhyAnEnrollmentFailed) {
  struct Case { const char* secret; const char* version; bool keeps; const char* code; const char* says; };
  for (const Case& c : {Case{"", "v1.19.0", true, "auth", "did not reach"}, Case{"wrong", "v1.19.0", true, "timeout", "ignores a wrong one"},
                        Case{"hello", "v1.19.0", true, "auth", "guest access"}, Case{"password", "v1.8.2 (Build: x)", true, "unsupported", "v1.8.2 is too old"},
                        Case{"password", "v1.20", true, "", "v1.20.0 is newer"}, Case{"password", "Unknown command", true, "unsupported", "Could not read"},
                        Case{"password", "v1.10.0", false, "timeout", ""}}) {
    Edge e;
    SimRepeater& r = e.mesh.add(kKey);
    r.version = c.version;
    r.keeps_admins = c.keeps;
    if (c.secret[0]) e.commands.setSecret("0b8f4c1e-3f55-4b3e-9d0c-6a1f5f0f0001", c.secret, e.mesh.now);
    JsonDocument d = e.run(R"([{"kind":"enrol"}])");
    if (c.code[0]) {
      EXPECT_EQ(d["results"][0]["code"], c.code) << c.secret << c.version;
    } else {
      EXPECT_EQ(d["status"], "succeeded") << c.version;
    }
    EXPECT_NE(std::string(d["results"][0]["error"] | d["results"][0]["data"]["warning"] | "").find(c.says), std::string::npos) << c.says << ": " << (d["error"] | "");
    EXPECT_EQ(e.commands.secretsHeld(), 0);
  }
  Edge e;   // a password whose command never came
  e.commands.setSecret("0b8f4c1e-3f55-4b3e-9d0c-6a1f5f0f0001", "password", e.mesh.now);
  e.commands.expireSecrets(e.mesh.now + 119999);
  EXPECT_EQ(e.commands.secretsHeld(), 1);
  e.commands.expireSecrets(e.mesh.now + 120000);
  EXPECT_EQ(e.commands.secretsHeld(), 0);
  // More at once than there is room for: none takes the place of another.
  SimRepeater& r = e.mesh.add(kKey);
  for (int i = 1; i <= 4; i++) e.commands.setSecret(("0b8f4c1e-3f55-4b3e-9d0c-6a1f5f0f000" + std::to_string(i)).c_str(), i == 4 ? "wrong" : "password", e.mesh.now);
  for (int i = 1; i <= 4; i++) e.add(R"([{"kind":"enrol"}])");
  for (int i = 1; i <= 3; i++) EXPECT_EQ(e.result()["status"], "succeeded");
  EXPECT_EQ(e.result()["results"][0]["code"], "auth");
  EXPECT_TRUE(r.admin);
  EXPECT_EQ(e.commands.secretsHeld(), 0);
}

TEST(Nodes, HidesPasswordsInReplies) {
  Edge e;
  e.trusted().settings["guest.password"] = "sesame";
  JsonDocument d = e.run("[" + cli("password s3cret") + "," + cli("get guest.password") + "]");
  EXPECT_EQ(d["results"][0]["data"], kRedacted);
  EXPECT_EQ(d["results"][1]["data"], kRedacted);
  e.mesh.lost = [](const std::string&) { return true; };
  e.mesh.now += 11 * 60000;
  e.mesh.lost = [](const std::string& w) { return w != "login"; };
  d = e.run("[" + cli("password n3w") + "]");
  EXPECT_EQ(d["error"], "No reply to \"password\".");
  for (const char* line : {"set wifi.pwd x", "get prv.key", "SET mqtt2.password x", "set mqtt10.token x", "set pin 1", " password x"}) EXPECT_TRUE(secretReply(line)) << line;
  for (const char* line : {"get name", "passwords", "set mqtt.password x", "set mqtt1.server x", "get wifi.ssid"}) EXPECT_FALSE(secretReply(line)) << line;
}

TEST(Nodes, EndsInTimeAndMakesWayForTheNext) {
  Edge e;
  e.trusted();
  e.mesh.lost = [](const std::string&) { return true; };
  const uint32_t start = e.mesh.now;
  JsonDocument d = e.run("[" + cli("get name") + "]", 5000);
  EXPECT_EQ(d["status"], "timeout");
  EXPECT_LT(e.mesh.now - start, 5100u);
  EXPECT_EQ(d["route"]["now"]["kind"], "flood");

  d = e.run("[" + cli("get name", kRetry) + "]", 20000);    // why the try before failed says more
  EXPECT_EQ(d["status"], "timeout");
  EXPECT_NE(std::string(d["results"][0]["error"] | "").find("No reply to the login"), std::string::npos);

  e.mesh.lost = [](const std::string&) { return false; };
  e.mesh.later = [](const std::string&) { return 20000u; };
  e.add("[" + cli("get name") + "]");
  const std::string first = e.last_id;
  for (int i = 0; i < 5; i++) e.turn();
  EXPECT_EQ(e.add("[" + cli("get tx") + "]", 300000, "", "telemetry"), 1);
  EXPECT_EQ(e.add("[" + cli("ver") + "]", 300000, "", "interactive"), 1);
  const std::string urgent = e.last_id;
  e.commands.cancel(first.c_str());
  EXPECT_EQ(e.result()["status"], "cancelled");
  e.mesh.later = [](const std::string&) { return 0u; };
  EXPECT_EQ(e.result()["commandId"], urgent);
  EXPECT_EQ(e.result()["results"][0]["data"], "> 22");

  // Another server: nothing of the old goes on.
  e.mesh.later = [](const std::string&) { return 5000u; };
  e.add("[" + cli("get name") + "]");
  for (int i = 0; i < 20; i++) e.turn();
  e.commands.clear();
  e.mesh.later = [](const std::string&) { return 0u; };
  EXPECT_EQ(e.run("[" + cli("get tx") + "]")["results"][0]["data"], "> 22");
}

TEST(Nodes, SaysWhatTheRadioCouldNotDo) {
  Edge e;
  e.trusted();
  e.mesh.max_contacts = 0;
  JsonDocument d = e.run("[" + cli("get name") + "]");
  EXPECT_EQ(d["results"][0]["code"], "unreachable");
  EXPECT_NE(std::string(d["error"] | "").find("contact list may be full"), std::string::npos);
  EXPECT_TRUE(d["route"].isNull());
  e.mesh.max_contacts = 9;
  e.mesh.radio_full = true;
  bool freed = false;
  e.tick = [&] { if (!freed && e.mesh.now % 8000 == 0) { freed = true; e.mesh.radio_full = false; } };
  EXPECT_EQ(e.run("[" + cli("get name", kRetry) + "]")["status"], "succeeded");

  e.commands.allow(SelfAccess::Full, false);
  e.mesh.sent.clear();
  EXPECT_NE(std::string(e.run("[" + cli("get name") + "]")["error"] | "").find("atalaya.nodes"), std::string::npos);
  EXPECT_TRUE(e.mesh.sent.empty());
}

TEST(Nodes, ListsItsContactsInParts) {
  Edge e;
  for (int i = 0; i < 60; i++) e.mesh.contacts[std::string(32, (char)(i + 1))] = NodeRoute();
  JsonDocument request;
  deserializeJson(request, R"({"operations":[{"kind":"discover"}],"timeoutMs":30000})");
  e.commands.add(e.id().c_str(), request.as<JsonObjectConst>(), e.mesh.now);
  JsonDocument d = e.result();
  EXPECT_EQ(d["results"][0]["data"]["nodes"], 60);
  ASSERT_EQ(e.nodes.size(), 3u);
  std::set<std::string> keys;
  for (auto& m : e.nodes) for (JsonObjectConst n : m["nodes"].as<JsonArrayConst>()) { keys.insert(n["publicKey"].as<std::string>()); EXPECT_EQ(n["type"], "repeater"); EXPECT_EQ(n["name"].as<std::string>().size(), 8u); }
  EXPECT_EQ(keys.size(), 60u);
  // By itself it reports them, and nobody gets a result for that.
  e.commands.listNodes(e.mesh.now);
  for (int i = 0; i < 100; i++) e.turn();
  EXPECT_EQ(e.nodes.size(), 6u);
  EXPECT_EQ(e.results.size(), 1u);
  EXPECT_FALSE(e.commands.busy());
}

// --- side by side with the app

static Step login(const std::string& key = kKey) { Step s; s.kind = Step::Login; memcpy(s.key, key.data(), 32); return s; }

TEST(Air, LeavesTheAppItsReplies) {
  SimMesh mesh;
  SimLoop loop(mesh);
  mesh.now = 1000;
  mesh.add(kKey).admin = true;
  mesh.add(kOtherKey).admin = true;
  StepReply r;
  uint32_t estimate, tag;

  // Atalaya logs in while the app reads the same repeater's status and another's login.
  ASSERT_TRUE(loop.start(login()));
  loop.loop();
  EXPECT_GT(loop.air.loginOpen((const uint8_t*)kKey.data(), mesh.now), 0u);
  EXPECT_EQ(loop.air.loginOpen((const uint8_t*)kOtherKey.data(), mesh.now), 0u);
  const uint8_t status[9] = {1}, neighbours[11] = {6, 0, 5, 0, 0, 0, 4};
  mesh.airRequest((const uint8_t*)kKey.data(), status, 9, tag, estimate);
  mesh.airLogin((const uint8_t*)kOtherKey.data(), "", estimate);
  mesh.airLine((const uint8_t*)kKey.data(), "zz|get name", 0, estimate);
  mesh.airLine((const uint8_t*)kKey.data(), "get tx", 0, estimate);
  mesh.airRequest((const uint8_t*)kKey.data(), neighbours, 11, mesh.app_tag, estimate);   // no rows: it looks like a login
  // The login's own reply comes last.
  std::rotate(mesh.on_the_way.begin(), mesh.on_the_way.begin() + 1, mesh.on_the_way.end());
  mesh.now += 1000;
  loop.loop();
  EXPECT_EQ(mesh.for_app.size(), 5u);
  EXPECT_EQ(mesh.for_app[2], "zz|> Hilltop");
  ASSERT_TRUE(loop.done(r));
  EXPECT_EQ(r.outcome, StepReply::Done);
  EXPECT_EQ(r.data[2], 1);
}

TEST(Air, WaitsForTheAppsLoginToTheSameNode) {
  SimMesh mesh;
  SimLoop loop(mesh);
  mesh.now = 1000;
  mesh.add(kKey).admin = true;
  mesh.app_login = kKey;
  StepReply r;
  loop.start(login());
  for (int i = 0; i < 100; i++) { mesh.now += 100; loop.loop(); }
  EXPECT_TRUE(mesh.sent.empty());
  EXPECT_FALSE(loop.answered);
  mesh.app_login.clear();
  for (int i = 0; i < 10; i++) { mesh.now += 100; loop.loop(); }
  ASSERT_TRUE(loop.done(r));
  EXPECT_EQ(r.outcome, StepReply::Done);
}

TEST(Air, KeepsItsLateRepliesFromTheApp) {
  SimMesh mesh;
  SimLoop loop(mesh);
  mesh.now = 1000;
  mesh.add(kKey).admin = true;
  mesh.later = [](const std::string&) { return 15000u; };
  StepReply r;
  auto through = [&](Step s) { loop.start(s); for (int i = 0; i < 200; i++) { mesh.now += 100; loop.loop(); } return loop.done(r); };
  Step status;
  status.kind = Step::Request;
  memcpy(status.key, kKey.data(), 32);
  status.line[0] = 1;
  status.size = 9;
  ASSERT_TRUE(through(status));
  EXPECT_EQ(r.outcome, StepReply::NoReply);
  ASSERT_TRUE(through(login()));
  EXPECT_EQ(r.outcome, StepReply::NoReply);
  EXPECT_TRUE(mesh.on_the_way.empty());
  EXPECT_TRUE(mesh.for_app.empty());
  // Nor after a canceled login.
  mesh.later = [](const std::string&) { return 2000u; };
  loop.start(login());
  loop.loop();
  loop.cancelled = true;
  for (int i = 0; i < 40; i++) { mesh.now += 100; loop.loop(); }
  EXPECT_TRUE(loop.done(r));
  EXPECT_TRUE(mesh.on_the_way.empty());
  EXPECT_TRUE(mesh.for_app.empty());
  mesh.later = [](const std::string&) { return 15000u; };
  // But a login of the app's own, after that, is the app's.
  mesh.now += 31000;
  uint32_t estimate;
  mesh.airLogin((const uint8_t*)kKey.data(), "", estimate);
  mesh.app_login = kKey;
  mesh.now += 20000;
  loop.loop();
  EXPECT_EQ(mesh.for_app.size(), 1u);
}

int main(int argc, char** argv) {
  ::testing::InitGoogleTest(&argc, argv);
  return RUN_ALL_TESTS();
}
