#include <gtest/gtest.h>
#include <string>
#include <vector>
#include "helpers/atalaya/AtalayaJsonMemory.h"
#include "helpers/atalaya/AtalayaLinkPolicy.h"
#include "helpers/atalaya/AtalayaMessages.h"
#include "helpers/atalaya/AtalayaOutbox.h"
#include "helpers/atalaya/AtalayaSettings.h"
#include "helpers/atalaya/AtalayaWebSocket.h"

using namespace atalaya;

static std::string url(const char* text) {
  Settings s;
  if (!parseUrl(text, s)) return "refused";
  char out[200];
  formatUrl(s, out, sizeof(out));
  return out;
}

TEST(Settings, TakesEncryptedAddresses) {
  EXPECT_EQ(url("wss://atalaya.example.com"), "wss://atalaya.example.com");
  EXPECT_EQ(url("https://atalaya.example.com/"), "wss://atalaya.example.com");
  EXPECT_EQ(url("https://10.0.0.2:8443"), "wss://10.0.0.2:8443");
  EXPECT_EQ(url("wss://a.example/proxy/ws"), "wss://a.example/proxy/ws");
  Settings s;
  ASSERT_TRUE(parseUrl("https://a.example", s));
  EXPECT_STREQ(s.path, "/api/edge/v1/ws");
  EXPECT_EQ(s.port, 443);
}

TEST(Settings, RefusesOthersAndKeepsWhatWasSet) {
  Settings s;
  ASSERT_TRUE(parseUrl("wss://kept.example", s));
  const std::string label(80, 'a');
  for (const std::string& bad : {std::string("ws://a.example"), std::string("http://a.example"), std::string("a.example"),
                                std::string("wss://"), std::string("wss://:443"), std::string("wss://a.example:"),
                                std::string("wss://a.example:0"), std::string("wss://a.example:65536"),
                                std::string("wss://a.example:+1"), std::string("wss://a.example:1x"),
                                std::string("wss://user@a.example"), std::string("wss://a b"),
                                std::string("wss://a.example/a b"), std::string("wss://a.example/\r\nX: y"),
                                "wss://" + label, "wss://a.example/" + label, std::string("")}) {
    EXPECT_FALSE(parseUrl(bad.c_str(), s)) << bad;
  }
  EXPECT_STREQ(s.host, "kept.example");
}

TEST(Settings, ChecksTheShapeOfAKey) {
  const std::string secret(43, 'A');
  const std::string key = "atl_edge_0123abcd_" + secret;
  EXPECT_TRUE(validKey(key.c_str()));
  EXPECT_FALSE(validKey((key + "A").c_str()));
  EXPECT_FALSE(validKey(key.substr(0, key.size() - 1).c_str()));
  EXPECT_FALSE(validKey(("atl_edge_0123ABCD_" + secret).c_str()));
  EXPECT_FALSE(validKey(("atl_edge_0123abcd-" + secret).c_str()));
  EXPECT_FALSE(validKey(("atl_edge_0123abcd_" + secret.substr(1) + "\n").c_str()));
  EXPECT_FALSE(validKey(""));
  Settings s;
  strcpy(s.key, key.c_str());
  char shown[40];
  formatKey(s, shown, sizeof(shown));
  EXPECT_STREQ(shown, "atl_edge_0123abcd_...");
}

TEST(LinkPolicy, BacksOffToAMinuteWithJitter) {
  for (uint32_t r : {0u, 12345u, 0xFFFFFFFFu}) {
    EXPECT_GE(backoffDelay(0, r), 500u);
    EXPECT_LE(backoffDelay(0, r), 1000u);
    EXPECT_GE(backoffDelay(200, r), 30000u);
    EXPECT_LE(backoffDelay(200, r), 60000u);
  }
  Backoff b;
  uint32_t last = 0;
  for (int i = 0; i < 6; i++) { const uint32_t w = b.next(0, 0); EXPECT_GT(w, last); last = w; }
  // One that drops at once does not start over, one that lasted does, also over the clock's end.
  b.up(1000);
  EXPECT_EQ(b.next(5000, 0), 30000u);
  b.up(0xFFFFFF00u);
  EXPECT_EQ(b.next(0xFFFFFF00u + kStableMs, 0), 500u);
}

TEST(LinkPolicy, ReadsHowAConnectionEnded) {
  EXPECT_EQ(endingForHttp(401).state, LinkState::KeyRefused);
  EXPECT_EQ(endingForHttp(401).wait_ms, 600000u);
  EXPECT_EQ(endingForHttp(429).wait_ms, 60000u);
  EXPECT_EQ(endingForHttp(502).wait_ms, 0u);
  EXPECT_EQ(endingForClose(4000).wait_ms, 300000u);
  EXPECT_EQ(endingForClose(4001).wait_ms, kNever);
  EXPECT_EQ(endingForClose(4426).state, LinkState::VersionRefused);
  EXPECT_EQ(endingForClose(4400).state, LinkState::Connecting);
  EXPECT_EQ(endingForClose(4400).wait_ms, 0u);
}

TEST(LinkPolicy, PingsAndNoticesSilenceAcrossTheClocksEnd) {
  Heartbeat h;
  const uint32_t t = 0xFFFFF000u;
  h.start(t, 25000);
  EXPECT_FALSE(h.pingDue(t + 24999));
  EXPECT_TRUE(h.pingDue(t + 25000));
  EXPECT_FALSE(h.pingDue(t + 25001));
  EXPECT_FALSE(h.silent(t + 60000));
  EXPECT_TRUE(h.silent(t + 60001));
  h.heard(t + 60001);
  EXPECT_FALSE(h.silent(t + 60002));
}

TEST(LinkPolicy, DescribesItselfWithinTheReply) {
  char out[80];
  LinkStatus s;
  formatLinkStatus(s, "", 0, out, sizeof(out));
  EXPECT_STREQ(out, "off");
  s.state = LinkState::NotSetUp;
  strcpy(s.error, "atalaya.key is missing");
  formatLinkStatus(s, "a.example", 0, out, sizeof(out));
  EXPECT_STREQ(out, "not set up: atalaya.key is missing");
  s.state = LinkState::Online;
  s.error[0] = 0;
  s.since = 1000;
  formatLinkStatus(s, "a.example", 62000, out, sizeof(out));
  EXPECT_STREQ(out, "online for 61s, a.example");
  s.state = LinkState::Connecting;
  strcpy(s.error, "no route");
  s.retrying = true;
  s.retry_at = 67000;
  formatLinkStatus(s, "a.example", 62000, out, sizeof(out));
  EXPECT_STREQ(out, "connecting for 61s, a.example, last error: no route, retry in 5s");
  char small[20];
  memset(small, 'x', sizeof(small));
  formatLinkStatus(s, "a.example", 62000, small, 12);
  EXPECT_EQ(strlen(small), 11u);
  EXPECT_EQ(small[12], 'x');
}

TEST(WebSocket, AnswersTheHandshakeOfTheRfc) {
  char accept[ws::kAcceptSize];
  ws::acceptFor("dGhlIHNhbXBsZSBub25jZQ==", accept);
  EXPECT_STREQ(accept, "s3pPLMBiTxaQ9kYGzzhZRbK+xOo=");
  const std::string ok = "HTTP/1.1 101 Switching Protocols\r\nupgrade: WebSocket\r\nConnection: Upgrade\r\n"
                         "sec-websocket-accept: s3pPLMBiTxaQ9kYGzzhZRbK+xOo= \r\n\r\n";
  EXPECT_EQ(ws::upgradeStatus(ok.c_str(), accept), 101);
  EXPECT_EQ(ws::upgradeStatus("HTTP/1.1 401 Unauthorized\r\n\r\n", accept), 401);
  EXPECT_EQ(ws::upgradeStatus("HTTP/1.1 101 OK\r\nUpgrade: websocket\r\n\r\n", accept), 0);
  EXPECT_EQ(ws::upgradeStatus("HTTP/1.1 101 OK\r\nUpgrade: websocket\r\n"
                              "X: Sec-WebSocket-Accept: s3pPLMBiTxaQ9kYGzzhZRbK+xOo=\r\n\r\n", accept), 0);
  EXPECT_EQ(ws::upgradeStatus("SSH-2.0-x\r\n\r\n", accept), 0);
}

static std::string serverFrame(uint8_t first, const std::string& body) {
  std::string f(1, (char)first);
  if (body.size() < 126) f += (char)body.size();
  else if (body.size() <= 0xFFFF) { f += (char)126; f += (char)(body.size() >> 8); f += (char)body.size(); }
  else { f += (char)127; for (int i = 7; i >= 0; i--) f += (char)((uint64_t)body.size() >> (8 * i)); }
  return f + body;
}

// What the reader makes of `bytes`, given in two parts split at `cut`.
static std::vector<std::string> readAll(const std::string& bytes, size_t cut, size_t size) {
  std::vector<char> buffer(size);
  ws::FrameReader r;
  r.begin(buffer.data(), size);
  std::vector<std::string> out;
  for (const std::string& part : {bytes.substr(0, cut), bytes.substr(cut)}) {
    for (size_t used = 0; used < part.size();) {
      ws::FrameReader::Event e;
      const size_t n = r.feed((const uint8_t*)part.data() + used, part.size() - used, e);
      EXPECT_GT(n, 0u);
      used += n;
      switch (e) {
        case ws::FrameReader::Event::None: break;
        case ws::FrameReader::Event::Message: out.push_back("message " + std::string(r.message(), r.length())); break;
        case ws::FrameReader::Event::Ping: out.push_back("ping " + std::string(r.control_data(), r.control_length())); break;
        case ws::FrameReader::Event::Pong: out.push_back("pong"); break;
        case ws::FrameReader::Event::Close: out.push_back("close " + std::to_string(r.closeCode()) + r.closeReason()); break;
        case ws::FrameReader::Event::Error: out.push_back("error " + std::to_string(r.error())); return out;
      }
    }
  }
  return out;
}

TEST(WebSocket, PutsMessagesTogetherHoweverTheyAreSplit) {
  const std::string large(300, 'z');
  const std::string bytes = serverFrame(0x01, "he") + serverFrame(0x89, "beat") + serverFrame(0x00, "") +
                            serverFrame(0x80, "llo") + serverFrame(0x81, "") + serverFrame(0x81, large) +
                            serverFrame(0x8A, "") + serverFrame(0x88, std::string("\x0F\xA1", 2) + "gone") ;
  const std::vector<std::string> want = {"ping beat", "message hello", "message ", "message " + large, "pong", "close 4001gone"};
  for (size_t cut = 0; cut <= bytes.size(); cut++) ASSERT_EQ(readAll(bytes, cut, 400), want) << cut;
}

TEST(WebSocket, RefusesWhatAServerMustNotSend) {
  typedef std::vector<std::string> Out;
  EXPECT_EQ(readAll(serverFrame(0x82, "x"), 0, 100), Out{"error 1003"});
  EXPECT_EQ(readAll(serverFrame(0xC1, "x"), 0, 100), Out{"error 1002"});
  EXPECT_EQ(readAll(serverFrame(0x80, "x"), 0, 100), Out{"error 1002"});
  EXPECT_EQ(readAll(serverFrame(0x01, "x") + serverFrame(0x81, "y"), 0, 100), Out{"error 1002"});
  EXPECT_EQ(readAll(serverFrame(0x09, "x"), 0, 100), Out{"error 1002"});
  EXPECT_EQ(readAll(serverFrame(0x89, std::string(126, 'x')), 0, 400), Out{"error 1002"});
  EXPECT_EQ(readAll(serverFrame(0x83, "x"), 0, 100), Out{"error 1002"});
  EXPECT_EQ(readAll(std::string("\x81\x81\0\0\0\0x", 7), 0, 100), Out{"error 1002"});
  // One byte is kept for the end of the text. Fragments count together.
  EXPECT_EQ(readAll(serverFrame(0x81, std::string(99, 'x')), 0, 100).size(), 1u);
  EXPECT_EQ(readAll(serverFrame(0x81, std::string(100, 'x')), 0, 100), Out{"error 1009"});
  EXPECT_EQ(readAll(serverFrame(0x01, std::string(60, 'x')) + serverFrame(0x80, std::string(40, 'x')), 0, 100), Out{"error 1009"});
  EXPECT_EQ(readAll(std::string("\x81\x7F\xFF\xFF\xFF\xFF\xFF\xFF\xFF\xFF", 10), 0, 100), Out{"error 1009"});
}

TEST(WebSocket, WritesMaskedFramesOfAnySize) {
  const uint8_t mask[4] = {1, 2, 3, 4};
  for (size_t size : {0u, 1u, 125u, 126u, 503u, 504u, 505u, 5000u, 65535u}) {
    std::string body, sent;
    for (size_t i = 0; i < size; i++) body += (char)(i * 7);
    ASSERT_TRUE(ws::writeFrame([&](const uint8_t* d, size_t n) { sent.append((const char*)d, n); return true; }, ws::Text, body.data(), size, mask));
    size_t at = 2, length = (uint8_t)sent[1] & 0x7F;
    EXPECT_EQ((uint8_t)sent[0], 0x81);
    EXPECT_TRUE(sent[1] & 0x80);
    if (length == 126) { length = (uint8_t)sent[2] << 8 | (uint8_t)sent[3]; at = 4; }
    ASSERT_EQ(length, size);
    ASSERT_EQ(sent.size(), at + 4 + size);
    std::string back;
    for (size_t i = 0; i < size; i++) back += (char)(sent[at + 4 + i] ^ mask[i & 3]);
    EXPECT_EQ(back, body);
  }
  EXPECT_FALSE(ws::writeFrame([](const uint8_t*, size_t) { return true; }, ws::Text, "", 65536, mask));
  EXPECT_FALSE(ws::writeFrame([](const uint8_t*, size_t) { return false; }, ws::Text, "x", 1, mask));
}

static std::string nextOf(Outbox& o, uint32_t now) {
  size_t n = 0;
  const char* f = o.next(now, n);
  return f ? std::string(f, n) : "-";
}

TEST(Outbox, KeepsAResultUntilItIsConfirmed) {
  char buffer[64];
  Outbox o;
  o.begin(buffer, sizeof(buffer));
  ASSERT_TRUE(o.add("a", "first", 5));
  ASSERT_TRUE(o.add("b", "second", 6));
  EXPECT_EQ(nextOf(o, 0), "first");
  EXPECT_EQ(nextOf(o, 0), "second");
  EXPECT_EQ(nextOf(o, 29999), "-");
  o.received("a");
  o.received("unknown");
  EXPECT_EQ(nextOf(o, 30000), "second");
  o.disconnected();
  EXPECT_EQ(nextOf(o, 30001), "second");
  o.received("b");
  EXPECT_EQ(o.count(), 0);
}

TEST(Outbox, GivesUpOnOneTheServerCannotTake) {
  char buffer[64];
  Outbox o;
  o.begin(buffer, sizeof(buffer));
  o.add("a", "bad", 3);
  for (int i = 0; i < Outbox::kMaxTries; i++) { EXPECT_EQ(nextOf(o, i), "bad"); o.disconnected(); }
  o.add("b", "good", 4);
  EXPECT_EQ(nextOf(o, 9), "good");
  EXPECT_EQ(o.count(), 1);
}

TEST(Outbox, DropsTheOldestWhenFull) {
  char buffer[10];
  Outbox o;
  o.begin(buffer, sizeof(buffer));
  EXPECT_FALSE(o.add("x", "12345678901", 11));
  o.add("a", "1234", 4);
  o.add("b", "5678", 4);
  o.add("c", "9012345", 7);
  EXPECT_EQ(o.count(), 1);
  EXPECT_EQ(nextOf(o, 0), "9012345");
  char many[100];
  o.begin(many, sizeof(many));
  for (int i = 0; i < 40; i++) o.add(std::to_string(i).c_str(), std::to_string(i + 100).c_str(), 3);
  EXPECT_EQ(o.count(), 16);
  EXPECT_EQ(nextOf(o, 0), "124");
}

TEST(Messages, MakesNamesSafeForATextFrame) {
  char out[12];
  copyText(out, sizeof(out), "Ridge \xE2\x9B\xB0");
  EXPECT_STREQ(out, "Ridge \xE2\x9B\xB0");
  copyText(out, sizeof(out), "Ridge \xE2\x9B");          // cut by a 31-byte name field
  EXPECT_STREQ(out, "Ridge ??");
  copyText(out, sizeof(out), "a\x01\n\x7F" "b");
  EXPECT_STREQ(out, "a   b");
  copyText(out, sizeof(out), "123456789\xE2\x9B\xB0");   // does not fit whole
  EXPECT_STREQ(out, "123456789");
}

TEST(Messages, TakesAndMakesUuids) {
  char id[kUuidSize];
  EXPECT_TRUE(copyUuid(id, "0b8f4c1e-3f55-4b3e-9d0c-6a1f5f0f7b11"));
  EXPECT_FALSE(copyUuid(id, "0b8f4c1e-3f55-4b3e-9d0c-6a1f5f0f7b1"));
  EXPECT_FALSE(copyUuid(id, "0b8f4c1e-3f55-4b3e-9d0c-6a1f5f0f7b1\""));
  EXPECT_FALSE(copyUuid(id, nullptr));
  uint8_t ff[16];
  memset(ff, 0xFF, sizeof(ff));
  formatUuid(ff, id);
  EXPECT_STREQ(id, "ffffffff-ffff-4fff-bfff-ffffffffffff");
}

TEST(Messages, RoundsWhatAFloatAdds) {
  JsonDocument doc;
  RadioFacts r;
  r.freq_mhz = 910.525f;
  r.bw_khz = 62.5f;
  writeRadioInfo(doc.to<JsonObject>(), r, 2);
  std::string text;
  serializeJson(doc["radio"], text);
  EXPECT_EQ(text, "{\"freqMHz\":910.525,\"bwKHz\":62.5,\"sf\":0,\"cr\":0,\"txPowerDbm\":0}");
  EXPECT_TRUE(doc["settingsError"].is<const char*>());
}

// The replies of ESP32Board::otaCheck() and otaFromManifestImpl(), as they are.
TEST(Update, ReadsWhatACheckFound) {
  UpdateFacts f;
  for (const char* r : {"OTA check started; read again in a few seconds", "OTA check running; read again in a few seconds",
                        "ERR: OTA update busy; retry check later"}) {
    EXPECT_FALSE(readUpdateCheck(r, 5000, f)) << r;
    EXPECT_TRUE(f == UpdateFacts()) << r;
  }
  EXPECT_TRUE(readUpdateCheck("[3s ago] update available: v1.19.0.1 (1111111) -> v1.19.0.2 (5acfdd7) (1 behind)", 5000, f));
  EXPECT_STREQ(f.version, "v1.19.0.2");
  EXPECT_FALSE(f.cable);
  EXPECT_EQ(f.checked_at, 5000);

  EXPECT_TRUE(readUpdateCheck("[0s ago] ERR: manifest HTTP 404", 6000, f));
  EXPECT_STREQ(f.problem, "manifest HTTP 404");
  EXPECT_STREQ(f.version, "v1.19.0.2");   // still the last it knows
  EXPECT_EQ(f.checked_at, 5000);

  EXPECT_TRUE(readUpdateCheck("update available: v1.19.0 (1111111) -> v1.20.0.1 (5acfdd7) (new base) [partition change: cable flash]", 7000, f));
  EXPECT_STREQ(f.version, "v1.20.0.1");
  EXPECT_TRUE(f.cable);
  EXPECT_STREQ(f.problem, "");

  EXPECT_TRUE(readUpdateCheck("update available: 1111111 -> 5acfdd7", 8000, f));   // builds without a version
  EXPECT_STREQ(f.version, "5acfdd7");
  EXPECT_FALSE(f.cable);
  EXPECT_TRUE(readUpdateCheck(("update available: v1 (1) -> v" + std::string(60, '9') + " (2)").c_str(), 8000, f));
  EXPECT_EQ(strlen(f.version), sizeof(f.version) - 1);

  EXPECT_TRUE(readUpdateCheck("up to date: v1.20.0.1 (5acfdd7)", 9000, f));
  EXPECT_STREQ(f.version, "");
  EXPECT_EQ(f.checked_at, 9000);
}

TEST(Update, LooksAWhileAfterTheStartAndThenNowAndAgain) {
  UpdateWatch w;
  UpdateFacts f;
  uint32_t now = UINT32_MAX - 1000;   // the clock wraps meanwhile
  EXPECT_FALSE(w.due(now, 0));
  EXPECT_FALSE(w.due(now + UpdateWatch::kFirstMs - 1, 0));
  EXPECT_TRUE(w.due(now += UpdateWatch::kFirstMs, 0));
  w.took("OTA check started; read again in a few seconds", now, 1, f);
  EXPECT_FALSE(w.due(now + 1000, 0));
  EXPECT_TRUE(w.due(now += UpdateWatch::kPollMs, 0));
  w.took("[1s ago] ERR: manifest HTTP 404", now, 1, f);
  EXPECT_FALSE(w.due(now + UpdateWatch::kAgainMs - 1, 0));
  EXPECT_TRUE(w.due(now += UpdateWatch::kAgainMs, 0));
  w.took("up to date: v1 (1)", now, 1, f);
  EXPECT_FALSE(w.due(now + UpdateWatch::kEveryMs - 1, 0));
  EXPECT_TRUE(w.due(now + UpdateWatch::kEveryMs, 0));
  EXPECT_TRUE(w.due(now + 30u * 24 * 3600000, 0));   // it was offline for a month

  EXPECT_TRUE(w.due(now + 5, 2));   // `ota branch beta`
  w.took("up to date: v1 (1)", now + 5, 1, f);
  EXPECT_FALSE(w.due(now + 6, 2));
  w.soon(now + 10);
  EXPECT_TRUE(w.due(now + 10 + UpdateWatch::kPollMs, 2));
}

TEST(Update, IsReportedWithTheRadio) {
  RadioFacts r;
  JsonDocument doc;
  writeHello(doc.to<JsonObject>(), r, true, false);
  EXPECT_TRUE(doc["device"]["radio"]["update"].isNull());   // a build that cannot
  EXPECT_EQ(doc["device"]["features"].size(), 1u);

  RadioFacts before = r;
  r.update.able = true;
  strcpy(r.update.version, "v1.19.0.2");
  r.update.checked_at = 1800000000000LL;
  EXPECT_FALSE(r == before);
  writeHello(doc.to<JsonObject>(), r, true, true);
  std::string text;
  serializeJson(doc["device"]["radio"]["update"], text);
  EXPECT_EQ(text, "{\"version\":\"v1.19.0.2\",\"checkedAt\":1800000000000}");
  EXPECT_EQ(doc["device"]["features"][1], "update");

  r.update.cable = true;
  strcpy(r.update.failed, "no space");
  strcpy(r.update.problem, "manifest HTTP 404");
  writeRadioInfo(doc.to<JsonObject>(), r, 0);
  EXPECT_EQ(doc["update"]["cable"], true);
  EXPECT_EQ(doc["update"]["failed"], "no space");
  EXPECT_EQ(doc["update"]["checkError"], "manifest HTTP 404");
}

// Every block has guard bytes behind it, as the ESP32 puts them, and must come back wiped.
struct GuardedMemory : WipedMemory {
  std::vector<std::pair<uint8_t*, size_t>> blocks;
  bool full = false;
  void* take(size_t size) override {
    if (full) return nullptr;
    uint8_t* block = static_cast<uint8_t*>(malloc(size + 4));
    memset(block + size, 0xAB, 4);
    blocks.push_back({block, size});
    return block;
  }
  void give(void* p) override {
    for (size_t i = 0; i < blocks.size(); i++) {
      if (blocks[i].first != p) continue;
      for (size_t n = 0; n < blocks[i].second; n++) EXPECT_EQ(blocks[i].first[n], 0) << "left behind";
      for (size_t n = 0; n < 4; n++) EXPECT_EQ(blocks[i].first[blocks[i].second + n], 0xAB) << "wrote past the end";
      blocks.erase(blocks.begin() + i);
      free(p);
      return;
    }
    ADD_FAILURE() << "not one of its blocks";
  }
};

TEST(JsonMemory, WipesEachBlockAndNothingBehindIt) {
  GuardedMemory memory;
  for (size_t size = 0; size < 70; size++) {
    void* p = memory.allocate(size);
    ASSERT_NE(p, nullptr);
    EXPECT_EQ(reinterpret_cast<uintptr_t>(p) % 8, 0u);
    memset(p, 0x55, size);
    memory.deallocate(p);
  }
  memory.deallocate(nullptr);
  EXPECT_TRUE(memory.blocks.empty());
}

TEST(JsonMemory, KeepsWhatABlockHeldWhenItsSizeChanges) {
  GuardedMemory memory;
  char* p = static_cast<char*>(memory.reallocate(nullptr, 7));
  memcpy(p, "secret", 7);
  p = static_cast<char*>(memory.reallocate(p, 101));
  EXPECT_STREQ(p, "secret");
  p = static_cast<char*>(memory.reallocate(p, 9));
  EXPECT_STREQ(p, "secret");
  memory.full = true;
  EXPECT_EQ(memory.reallocate(p, 200), nullptr);
  EXPECT_EQ(memory.reallocate(p, 7), p);
  EXPECT_STREQ(p, "secret");
  EXPECT_EQ(memory.allocate(SIZE_MAX), nullptr);
  memory.deallocate(p);
  EXPECT_TRUE(memory.blocks.empty());
}

TEST(JsonMemory, HoldsDocuments) {
  GuardedMemory memory;
  {
    JsonDocument doc(&memory);
    ASSERT_FALSE(deserializeJson(doc, "{\"password\":\"abc\",\"list\":[1,2.5,\"a longer text than before\"],\"x\":{\"y\":null}}"));
    for (int i = 0; i < 300; i++) doc["more"][i] = std::string(i % 23, 'x');
    doc.shrinkToFit();
    EXPECT_STREQ(doc["password"], "abc");
    EXPECT_EQ(doc["more"].size(), 300u);
  }
  EXPECT_TRUE(memory.blocks.empty());
}

int main(int argc, char** argv) {
  ::testing::InitGoogleTest(&argc, argv);
  return RUN_ALL_TESTS();
}
