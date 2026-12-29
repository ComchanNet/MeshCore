// Atalaya's commands on the device itself: which lines may run, what replies mean, and the queue.
#include <gtest/gtest.h>
#include <functional>
#include <string>
#include <vector>
#include "helpers/atalaya/AtalayaCommands.h"

using namespace atalaya;

static const std::string kA = "0b8f4c1e-3f55-4b3e-9d0c-6a1f5f0f7b11", kB = "1b8f4c1e-3f55-4b3e-9d0c-6a1f5f0f7b11";

static LineRule rule(const char* line) {
  char clean[kLineSize];
  const char* why = nullptr;
  if (!cleanLine(line, clean)) return LineRule::Refuse;
  const LineRule r = lineRule(clean, &why);
  EXPECT_EQ(r == LineRule::Refuse, why != nullptr) << line;
  return r;
}

TEST(SelfPolicy, RefusesWhatAtalayaMustNotDo) {
  for (const char* line : {"poweroff", " shutdown ", "ab|poweroff", "ab|cd| shutdown", "set atalaya.enabled off", "xx|set atalaya.key y",
                           "ota update", "ab|ota update", "ota updatenow", "ping 1.1.1.1", "tls.bundletest x", "test link.stall", "", "   ", "get name\nreboot"}) {
    EXPECT_EQ(rule(line), LineRule::Refuse) << line;
  }
  for (const char* line : {"reboot", " reboot ", "ab|reboot", "ab|cd|reboot"}) EXPECT_EQ(rule(line), LineRule::Restart) << line;
  for (const char* line : {"get name", "set name reboot", "get atalaya.status", "ota check", "ota branch", "set wifi.pwd a|b", "get radio", "a|b"})
    EXPECT_EQ(rule(line), LineRule::Run) << line;
  EXPECT_EQ(rule(std::string(160, 'a').c_str()), LineRule::Run);
  EXPECT_EQ(rule(std::string(161, 'a').c_str()), LineRule::Refuse);
}

TEST(SelfPolicy, KnowsWhatOnlyReads) {
  for (const char* line : {"ver", "get name", "ota check"}) EXPECT_TRUE(readsOnly(line)) << line;
  for (const char* line : {"ota branch beta", "ota update", "set name x", "reboot"}) EXPECT_FALSE(readsOnly(line)) << line;
}

TEST(SelfPolicy, ReadsReplies) {
  for (const char* r : {"OK", "> on", "> unknownish name? no", "Errors: 0", "error_count 3", ""}) {
    EXPECT_EQ(replyKind(r), std::string(r).find("> unknown") == 0 ? ReplyKind::Unsupported : ReplyKind::Ok) << r;
  }
  for (const char* r : {"Unknown command", "??: x", "ERR: unknown config: y", "Error: unsupported", "Error: not supported", "Board not supported", "Error, gps provider not found"})
    EXPECT_EQ(replyKind(r), ReplyKind::Unsupported) << r;
  for (const char* r : {"Error, bad chars", "Err - self-heal not supported here", "ERR: no", "> error: x", "Error"})
    EXPECT_EQ(replyKind(r), ReplyKind::Error) << r;
}

struct Device : StepRunner {
  Commands commands{ArduinoJson::detail::DefaultAllocator::instance()};
  uint32_t now = 1000;
  bool busy = false, stuck = false;
  std::vector<std::string> ran;
  std::function<std::string(const std::string&)> console = [](const std::string&) { return "OK"; };
  Step step;
  std::vector<std::string> ended;
  bool restart = false;

  bool startStep(const Step& s) override { if (busy) return false; busy = true; step = s; return true; }
  void cancelStep() override {}
  bool stepDone(StepReply& r) override {
    if (!busy || stuck) return false;
    busy = false;
    ran.push_back(step.kind == Step::Status ? "(status)" : step.line);
    const std::string text = step.kind == Step::Status ? "" : console(step.line);
    r.known = text != "?";
    snprintf(r.text, sizeof(r.text), "%s", text.c_str());
    r.stats.battery_mv = 4100;
    return true;
  }
  int add(const std::string& id, const std::string& operations, const char* more = "") {
    JsonDocument doc;
    EXPECT_EQ(deserializeJson(doc, "{\"operations\":" + operations + ",\"timeoutMs\":5000" + more + "}"), DeserializationError::Ok);
    return commands.add(id.c_str(), doc.as<JsonObjectConst>(), now);
  }
  JsonDocument run(int pumps = 200) {
    JsonDocument doc;
    for (int i = 0; i < pumps; i++) {
      now += 5;
      if (commands.pump(*this, now, doc.to<JsonObject>(), restart)) { ended.push_back(doc["commandId"]); return doc; }
    }
    return JsonDocument();
  }
};

TEST(Commands, UpdatesOnlyToFirmwareItFound) {
  Device d;
  UpdateFacts found;
  const auto update = [&](const std::string& id) { d.add(id, R"([{"kind":"update"}])"); return d.run(); };
  EXPECT_EQ(update(kA)["status"], "failed");   // it was never told
  d.commands.setUpdate(&found);
  EXPECT_STREQ(update(kB)["error"], "This firmware cannot update itself.");
  found.able = true;
  EXPECT_STREQ(update("2" + kA.substr(1))["error"], "This device knows of no newer firmware.");
  strcpy(found.version, "v1.19.0.2");
  found.cable = true;
  JsonDocument r = update("3" + kA.substr(1));
  EXPECT_EQ(r["results"][0]["code"], "unsupported");
  EXPECT_FALSE(d.restart);
  found.cable = false;

  // Its owner lets Atalaya only read it.
  d.commands.allow(SelfAccess::Read, true);
  EXPECT_EQ(update("4" + kA.substr(1))["status"], "failed");
  EXPECT_FALSE(d.restart);
  d.commands.allow(SelfAccess::Full, true);

  EXPECT_EQ(update("5" + kA.substr(1))["status"], "succeeded");
  EXPECT_TRUE(d.restart);
  EXPECT_TRUE(d.commands.restartUpdates());
  EXPECT_TRUE(d.ran.empty());   // nothing for the console

  d.add("6" + kA.substr(1), R"([{"kind":"reboot"}])");
  d.run();
  EXPECT_TRUE(d.restart);
  EXPECT_FALSE(d.commands.restartUpdates());
}

TEST(Commands, RunsTheStepsInOrder) {
  Device d;
  d.console = [](const std::string& l) { return l == "get name" ? "> Gipfel \xC3\xB6 \xFF" : "OK"; };
  EXPECT_EQ(d.add(kA, R"([{"kind":"login","role":"admin"}])"), 0);
  JsonDocument r = d.run();
  EXPECT_EQ(r["status"], "failed");
  EXPECT_EQ(r["results"][0]["code"], "unsupported");

  d.add(kB, R"([{"kind":"cli","command":"get name"},{"kind":"status"},{"kind":"cli","command":" ab|set af 1 "}])");
  r = d.run();
  EXPECT_EQ(r["status"], "succeeded");
  EXPECT_TRUE(r["error"].isNull());
  EXPECT_EQ(r["results"].size(), 3u);
  EXPECT_EQ(r["results"][0]["data"], "> Gipfel \xC3\xB6 ?");
  EXPECT_EQ(r["results"][1]["data"]["batteryMv"], 4100);
  EXPECT_EQ(r["results"][2]["index"], 2);
  EXPECT_EQ(d.ran, (std::vector<std::string>{"get name", "(status)", "set af 1"}));
  EXPECT_FALSE(d.restart);
  EXPECT_FALSE(d.commands.busy());
}

TEST(Commands, KeepsToWhatTheOwnerAllows) {
  Device d;
  d.commands.allow(SelfAccess::Read, true);
  d.add(kA, R"([{"kind":"cli","command":"get name"},{"kind":"cli","command":"ab|gps"},{"kind":"status"}])");
  EXPECT_EQ(d.run()["status"], "succeeded");
  int n = 0;
  for (const char* op : {R"({"kind":"cli","command":"set af 1","optional":true})", R"({"kind":"cli","command":"gps on"})",
                         R"({"kind":"cli","command":"ab|reboot"})", R"({"kind":"reboot"})"}) {
    const std::string id = "2b8f4c1e-3f55-4b3e-9d0c-6a1f5f0f7b1" + std::to_string(n++);
    d.add(id, std::string("[") + op + "]");
    JsonDocument r = d.run();
    EXPECT_EQ(r["status"], "failed") << op;
    EXPECT_NE(std::string(r["error"] | "").find("only read it"), std::string::npos) << op;
    EXPECT_FALSE(d.restart);
  }
  EXPECT_EQ(d.ran, (std::vector<std::string>{"get name", "gps", "(status)"}));
  d.commands.allow(SelfAccess::Off, true);
  d.add(kB, R"([{"kind":"status"}])");
  EXPECT_EQ(d.run()["results"][0]["code"], "unsupported");
  EXPECT_EQ(d.ran.size(), 3u);
}

TEST(Commands, StopsAtAFailureUnlessTheStepIsOptional) {
  Device d;
  d.console = [](const std::string& l) { return l == "bad" ? "Error: no" : l == "new" ? "?" : "OK"; };
  d.add(kA, R"([{"kind":"cli","command":"new","optional":true},{"kind":"cli","command":"poweroff","optional":true},{"kind":"cli","command":"bad"},{"kind":"cli","command":"after"}])");
  JsonDocument r = d.run();
  EXPECT_EQ(r["status"], "failed");
  EXPECT_EQ(r["error"], "Error: no");
  EXPECT_EQ(r["results"].size(), 3u);
  EXPECT_EQ(r["results"][0]["code"], "unsupported");
  EXPECT_EQ(r["results"][1]["code"], "unsupported");
  EXPECT_EQ(r["results"][2]["code"], "error");
  EXPECT_EQ(d.ran, (std::vector<std::string>{"new", "bad"}));
}

TEST(Commands, RestartsOnlyAfterEverythingElseWorked) {
  Device d;
  d.add(kA, R"([{"kind":"cli","command":"reboot"},{"kind":"cli","command":"get name"}])");
  JsonDocument r = d.run();
  EXPECT_EQ(r["results"][0]["data"], "sent");
  EXPECT_TRUE(d.restart);
  EXPECT_EQ(d.ran, (std::vector<std::string>{"get name"}));
  d.console = [](const std::string&) { return "Error: no"; };
  d.add(kB, R"([{"kind":"reboot"},{"kind":"cli","command":"x"}])");
  EXPECT_EQ(d.run()["status"], "failed");
  EXPECT_FALSE(d.restart);
}

TEST(Commands, OrdersByPriorityAndNeverRunsOneTwice) {
  Device d;
  auto id = [](int i) { char s[kUuidSize]; snprintf(s, sizeof(s), "%08x-3f55-4b3e-9d0c-6a1f5f0f7b11", i); return std::string(s); };
  const std::string one = R"([{"kind":"cli","command":"x"}])";
  EXPECT_EQ(d.add(id(1), one, ",\"priority\":\"telemetry\""), 0);
  EXPECT_EQ(d.add(id(2), one, ",\"priority\":\"read\""), 0);
  EXPECT_EQ(d.add(id(3), one, ",\"priority\":\"interactive\""), 0);
  EXPECT_EQ(d.add(id(4), one, ",\"priority\":\"read\""), 2);
  EXPECT_EQ(d.add(id(4), one, ",\"priority\":\"read\""), 2);   // sent again: it keeps its place
  for (int i = 0; i < 4; i++) d.run();
  EXPECT_EQ(d.ended, (std::vector<std::string>{id(3), id(2), id(4), id(1)}));
  EXPECT_EQ(d.add(id(2), one), Commands::Finished);
  EXPECT_EQ(d.ran.size(), 4u);
  for (int i = 0; i < Commands::kMaxWaiting; i++) EXPECT_GE(d.add(id(10 + i), one), 0);
  EXPECT_EQ(d.add(id(99), one), Commands::Full);
}

TEST(Commands, EndsOnTimeAndOnRequest) {
  Device d;
  d.stuck = true;   // the mesh loop does not answer
  d.add(kA, R"([{"kind":"cli","command":"slow"}])");
  JsonDocument r = d.run(2000);
  EXPECT_EQ(r["status"], "timeout");
  EXPECT_EQ(r["results"].size(), 0u);
  // The late answer must not become the next command's.
  d.add(kB, R"([{"kind":"cli","command":"get name"}])");
  EXPECT_TRUE(d.run(20)["status"].isNull());
  d.console = [](const std::string& l) { return "> " + l; };
  d.stuck = false;
  r = d.run();
  EXPECT_EQ(r["results"][0]["data"], "> get name");

  Device c;
  c.stuck = true;
  c.add(kA, R"([{"kind":"cli","command":"x"}])");
  c.run(3);
  c.commands.cancel(kA.c_str());
  EXPECT_EQ(c.run()["status"], "cancelled");
  c.add(kB, R"([{"kind":"status"}])", ",\"target\":{\"publicKey\":\"aa\"}");
  EXPECT_EQ(c.run()["status"], "failed");
}

TEST(Commands, ForgetsAnotherServersCommands) {
  Device d;
  d.stuck = true;
  d.add(kA, R"([{"kind":"cli","command":"old"}])");
  d.run(3);
  d.commands.clear();
  EXPECT_FALSE(d.commands.busy());
  d.stuck = false;
  d.console = [](const std::string& l) { return "> " + l; };
  d.add(kB, R"([{"kind":"cli","command":"new"}])");
  EXPECT_EQ(d.run()["results"][0]["data"], "> new");
}

int main(int argc, char** argv) {
  ::testing::InitGoogleTest(&argc, argv);
  return RUN_ALL_TESTS();
}
