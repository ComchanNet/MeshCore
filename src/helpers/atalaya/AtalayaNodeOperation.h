#pragma once

#include <ArduinoJson.h>
#include <ctype.h>
#include <stdint.h>
#include "AtalayaSteps.h"

// One operation on another node, such as a repeater's console line or its enrollment, as a series of
// steps over the air. It does what Atalaya's other edge does (packages/driver-meshcore/src/edge), so
// that a repeater behaves the same behind either. Pure: it says which step is next, and is given the
// replies.
namespace atalaya {

static const char kRedacted[] = "\u2022\u2022\u2022\u2022\u2022\u2022";

// --- What console lines and replies hold, read as Atalaya's MeshCore driver reads them.

inline const char* skipSpaces(const char* s) { while (*s == ' ' || *s == '\t') s++; return s; }

inline bool wordAt(const char* s, const char* word) {
  const size_t n = strlen(word);
  return strncasecmp(s, word, n) == 0 && !isalnum((unsigned char)s[n]) && s[n] != '_';
}

// Never sent twice: a repeater that restarts or erases itself does not answer either.
inline bool repeatable(const char* line) {
  line = skipSpaces(line);
  if (wordAt(line, "reboot") || wordAt(line, "erase")) return false;
  return !(strncasecmp(line, "start", 5) == 0 && line[5] == ' ' && wordAt(skipSpaces(line + 5), "ota"));
}

// Lines whose reply can repeat a password or a key.
inline bool secretReply(const char* line) {
  line = skipSpaces(line);
  if (wordAt(line, "password")) return true;
  if ((strncasecmp(line, "get ", 4) != 0 && strncasecmp(line, "set ", 4) != 0)) return false;
  line = skipSpaces(line + 4);
  for (const char* name : {"guest.password", "ro.password", "web.password", "prv.key", "bridge.secret", "wifi.pwd", "alert.psk", "atalaya.key", "pin"})
    if (strncasecmp(line, name, strlen(name)) == 0) return true;
  if (strncasecmp(line, "mqtt", 4) != 0 || !isdigit((unsigned char)line[4])) return false;
  for (line += 4; isdigit((unsigned char)*line);) line++;
  return strncasecmp(line, ".password", 9) == 0 || strncasecmp(line, ".token", 6) == 0;
}

// The first version number in a reply, such as "v1.9.1-6cd8bde (Build: 03-Oct-2025)".
struct Version {
  int part[3] = {0, 0, 0};
  bool found = false, patch = false;

  explicit Version(const char* text) {
    for (const char* p = text; *p && !found; p++) {
      int used = 0;
      if (!isdigit((unsigned char)*p) || sscanf(p, "%4d.%4d%n", &part[0], &part[1], &used) != 2) {
        while (isdigit((unsigned char)p[0]) && isdigit((unsigned char)p[1])) p++;
        continue;
      }
      found = true;
      patch = p[used] == '.' && isdigit((unsigned char)p[used + 1]) && sscanf(p + used + 1, "%4d", &part[2]) == 1;
    }
    if (!found) part[0] = part[1] = part[2] = 0;
  }
  int compare(int a, int b, int c) const {
    return part[0] != a ? part[0] - a : part[1] != b ? part[1] - b : part[2] - c;
  }
};

class NodeOperation {
 public:
  enum class Did : uint8_t { Nothing, AskedForStep, Finished };

  explicit NodeOperation(ArduinoJson::Allocator* json) : _data(json) {}

  // The radio's own key, which a repeater is to know.
  void setSelf(const char* public_key) { snprintf(_self, sizeof(_self), "%s", public_key); }

  // `attempt`: which try this is when the caller tries again itself, else -1 and it does so here.
  // `secret`: the admin password for an enrollment, which must stay valid until the end.
  void begin(JsonObjectConst op, const uint8_t* key, int attempt, const char* secret, uint32_t now) {
    _now = now;
    const char* kind = op["kind"] | "";
    memcpy(_key, key, kNodeKeySize);
    _data.clear();
    _ok = false;
    _code = "error";
    _error[0] = 0;
    _own_tries = attempt < 0;
    _attempt = attempt < 0 ? 0 : attempt;
    _login_tries = 0;
    _pause_ms = 0;
    _pages = 0;
    if (strcmp(kind, "cli") == 0) {
      snprintf(_line, sizeof(_line), "%s", op["command"] | "");
      if (!repeatable(_line)) { _own_tries = true; _attempt = 0; }
      if (_attempt == 0) newTag();
      session(!_own_tries && _attempt > 0, Ask);
    } else if (strcmp(kind, "login") == 0) {
      if (strcmp(op["role"] | "", "admin") == 0) session(true, LoggedIn);
      else _stage = GuestLogin;
    } else if (strcmp(kind, "status") == 0) {
      _stage = Status;
    } else if (strcmp(kind, "telemetry") == 0) {
      _stage = Telemetry;
    } else if (strcmp(kind, "neighbours") == 0) {
      _start = _offset = op["offset"] | 0;
      _page_size = op["pageSize"] | 8;
      _prefix = op["prefixBytes"] | 4;
      _total = 0;
      _page_try = 0;
      _reread = false;
      _data["rows"].to<JsonArray>();
      session(false, Page);
    } else if (strcmp(kind, "reboot") == 0) {
      session(false, Reboot);
    } else if (strcmp(kind, "enrol") == 0) {
      _secret = secret;
      if (secret && secret[0]) _stage = EnrolLogin;
      else fail("auth", "The admin password did not reach the edge. Enter it again.");
    } else {
      fail("unsupported", "This device's firmware cannot do this yet.");
    }
  }

  // `reply`: to the step it asked for last. Null at first, and after Nothing.
  Did go(const StepReply* reply, uint32_t now, Step& step) {
    _now = now;
    if (reply) take(*reply);
    if (_stage == LoggedIn) { _data["role"] = "admin"; succeed(); }
    if (_stage == Over) return Did::Finished;
    if (_pause_ms) {
      if (now - _pause_from < _pause_ms) return Did::Nothing;
      _pause_ms = 0;
    }
    ask(step);
    return Did::AskedForStep;
  }

  bool ok() const { return _ok; }
  const char* code() const { return _code; }
  const char* error() const { return _error; }
  JsonVariantConst data() const { return _data.as<JsonVariantConst>(); }

  // The command ran out of time. True: what was read so far is a result.
  bool cutShort() {
    if (_stage == Over || _pages == 0) return false;
    finishPages("timeout", "The read ran out of time.");
    return true;
  }

  // News about whether the node trusts this radio, for credential.status. True once.
  bool takeTrust(JsonObject payload) {
    if (_trust == NoNews) return false;
    char key[2 * kNodeKeySize + 1];
    toHex(_key, kNodeKeySize, key);
    payload["publicKey"] = key;
    payload["trusted"] = _trust == Trusted;
    if (_trust == Trusted) { if (_firmware[0]) payload["firmware"] = _firmware; }
    else payload["reason"] = _error;
    _trust = NoNews;
    return true;
  }

  void forgetSessions() { memset(_sessions, 0, sizeof(_sessions)); }

 private:
  static const uint32_t kSessionMs = 10 * 60000;   // how long a login is trusted
  static const uint32_t kPauseMs = 5000;           // before a page is asked for again
  static const uint8_t kPageTries = 4, kMaxPages = 40, kMaxRows = 200;
  static const uint8_t kGetStatus = 1, kGetTelemetry = 3, kGetNeighbours = 6;   // REQ_TYPE_*

  enum Stage : uint8_t {
    Over, LoggedIn, Session, GuestLogin, Ask, Status, Telemetry, Page, Reboot,
    EnrolLogin, EnrolVersion, EnrolSetperm, EnrolCheck,
  };
  enum Trust : uint8_t { NoNews, Trusted, Untrusted };
  struct Known { uint8_t key[8]; uint32_t at; bool used; };

  void succeed() { _ok = true; _stage = Over; }
  void fail(const char* code, const char* error) {
    _ok = false;
    _code = code;
    if (error != _error) snprintf(_error, sizeof(_error), "%s", error);
    _stage = Over;
  }

  // --- sessions

  Known* known() {
    for (Known& k : _sessions) if (k.used && memcmp(k.key, _key, sizeof(k.key)) == 0) return &k;
    return nullptr;
  }
  void forget() { if (Known* k = known()) k->used = false; }
  void remember() {
    Known* k = known();
    if (!k) {   // a free place, else the oldest
      k = &_sessions[0];
      for (Known& other : _sessions) if (k->used && (!other.used || _now - other.at > _now - k->at)) k = &other;
    }
    k->used = true;
    k->at = _now;
    memcpy(k->key, _key, sizeof(k->key));
  }

  // Logged in as admin, by a login unless one succeeded lately, and then on to `after`.
  void session(bool force, Stage after) {
    _after = after;
    _login_tries = 0;
    Known* k = known();
    if (!force && k && _now - k->at < kSessionMs) { _stage = after; return; }
    if (k) k->used = false;
    _stage = Session;
  }

  // --- steps

  void ask(Step& s) {
    s = Step();
    memcpy(s.key, _key, sizeof(s.key));
    s.again = _attempt > 0;
    switch (_stage) {
      case Session: case EnrolCheck:
        s.kind = Step::Login;
        s.again = _login_tries > 0;
        break;
      case GuestLogin:
        s.kind = Step::Login;
        break;
      case EnrolLogin:
        s.kind = Step::Login;
        s.again = _login_tries > 0;
        snprintf(s.line, sizeof(s.line), "%s", _secret);
        break;
      case Ask:
        s.kind = Step::Ask;
        s.attempt = _attempt;
        if (_tag[0]) snprintf(s.line, sizeof(s.line), "%s|%.160s", _tag, _line);
        else snprintf(s.line, sizeof(s.line), "%s", _line);
        break;
      case EnrolVersion:   // without a tag: old firmware may not know them, and has to say so
        s.kind = Step::Ask;
        s.again = _login_tries > 0;
        s.attempt = _login_tries;
        strcpy(s.line, "ver");
        break;
      case EnrolSetperm:
        s.kind = Step::Ask;
        s.again = _login_tries > 0;
        s.attempt = _login_tries;
        snprintf(s.line, sizeof(s.line), "%s|setperm %s 3", _tag, _self);
        break;
      case Reboot:
        s.kind = Step::Tell;
        strcpy(s.line, "reboot");
        break;
      case Status: case Telemetry:
        request(s, _stage == Status ? kGetStatus : kGetTelemetry, 9);
        break;
      case Page:
        request(s, kGetNeighbours, 11);
        s.again = _page_try > 0;
        s.line[2] = _page_size;
        s.line[3] = (char)(_offset & 0xFF);
        s.line[4] = (char)(_offset >> 8);
        s.line[6] = _prefix;
        break;
      case Over: case LoggedIn:
        break;
    }
  }

  // The last four bytes differ each time, so that the mesh does not take it for a repeat.
  void request(Step& s, uint8_t type, uint8_t size) {
    s.kind = Step::Request;
    s.size = size;
    s.line[0] = type;
    _salt = _salt * 1103515245u + 12345u + _now;
    memcpy(s.line + size - 4, &_salt, 4);
  }

  // The tag in front of a line, which the repeater repeats in front of its reply. None when the line
  // leaves no room.
  void newTag() {
    static const char kDigits[] = "0123456789abcdefghijklmnopqrstuvwxyz";
    _tags = (_tags == kNoTag ? _now : _tags + 1) % (36 * 36);
    const size_t n = strlen(_line);
    _tag[0] = n < 2 || n + 3 > 160 ? 0 : kDigits[_tags / 36];
    _tag[1] = kDigits[_tags % 36];
    _tag[2] = 0;
  }

  // --- replies

  void take(const StepReply& r) {
    const bool done = r.outcome == StepReply::Done;
    if (r.outcome == StepReply::NoContact) {
      _page_try = kPageTries;   // asking again would not help
      return failed("unreachable", "The radio refused to add this node to its contacts. Its contact list may be full.");
    }
    if (r.outcome == StepReply::NotSent && _stage != EnrolSetperm && _stage != EnrolCheck) {
      return failed("unreachable", "The radio refused to send this.");
    }
    switch (_stage) {
      case Session: return tookSession(r);
      case GuestLogin:
        if (!done) return fail("timeout", "No reply to the login.");
        if (isAdmin(r)) remember();
        _data["role"] = isAdmin(r) ? "admin" : "guest";
        return succeed();
      case Ask: return tookLine(r);
      case Status:
        if (!done) return fail("timeout", "No status reply from the repeater.");
        return readStatus(r);
      case Telemetry:
        if (!done) return fail("timeout", "No telemetry reply from the repeater.");
        return readTelemetry(r);
      case Page:
        if (!done) return failed("timeout", "No reply to the neighbors request.");
        return readPage(r);
      case Reboot:
        forget();
        _data.set("sent");
        return succeed();
      case EnrolLogin: case EnrolVersion: case EnrolSetperm: case EnrolCheck: return enrol(r);
      case Over: case LoggedIn: return;
    }
  }

  // A login's reply: its result, and whether the node gives this radio admin rights.
  static bool isAdmin(const StepReply& r) { return r.data[0] == 0 && (r.data[2] != 0 || (r.data[3] & 3) == 3); }

  void tookSession(const StepReply& r) {
    if (r.outcome == StepReply::NoReply) {
      if (_own_tries && _login_tries++ == 0) return;   // the same again
      return failed("timeout", "No reply to the login. The repeater may be out of range, or it may no longer trust this radio.");
    }
    if (!isAdmin(r)) {
      snprintf(_error, sizeof(_error), "The repeater gives this radio guest access only. Enroll the radio again with the admin password.");
      _trust = Untrusted;
      return failed("untrusted", _error);
    }
    remember();
    _stage = _after;
  }

  void tookLine(const StepReply& r) {
    if (r.outcome == StepReply::NoReply) {
      // A lost reply and a session that ended look the same: log in again, then ask again.
      if (_own_tries && _attempt == 0 && repeatable(_line)) { _attempt = 1; return session(true, Ask); }
      char error[80];
      noReplyTo(_line, error, sizeof(error));
      return fail("timeout", error);
    }
    char text[sizeof(r.text)];
    copyText(text, sizeof(text), r.text, true);
    const char* shown = secretReply(_line) ? kRedacted : text;
    const ReplyKind kind = replyKind(text);
    if (kind != ReplyKind::Ok) return fail(kind == ReplyKind::Unsupported ? "unsupported" : "error", shown);
    _data.set(shown);
    succeed();
  }

  // Names a line by its first two words, never with a password.
  static void noReplyTo(const char* line, char* out, size_t size) {
    line = skipSpaces(line);
    size_t n = strcspn(line, " ");
    if (!wordAt(line, "password")) { const size_t gap = strspn(line + n, " "); n += gap; n += strcspn(line + n, " "); }
    char clean[64], part[64];
    snprintf(part, sizeof(part), "%.*s", (int)(n < 40 ? n : 40), line);
    copyText(clean, sizeof(clean), part);
    snprintf(out, size, "No reply to \"%s\".", clean);
  }

  void readStatus(const StepReply& r) {
    if (r.size < 48) return fail("error", "The repeater sent a status that could not be read.");
    const uint8_t* d = r.data;
    auto u16 = [d](int at) { return (uint16_t)(d[at] | d[at + 1] << 8); };
    auto u32 = [d](int at) { return (uint32_t)d[at] | (uint32_t)d[at + 1] << 8 | (uint32_t)d[at + 2] << 16 | (uint32_t)d[at + 3] << 24; };
    JsonObject o = _data.to<JsonObject>();
    o["batteryMv"] = u16(0);
    o["txQueueLen"] = u16(2);
    o["noiseFloor"] = (int16_t)u16(4);
    o["lastRssi"] = (int16_t)u16(6);
    o["lastSnr"] = (int16_t)u16(42) / 4.0;
    o["packetsRecv"] = u32(8);
    o["packetsSent"] = u32(12);
    o["txAirtimeS"] = u32(16);
    if (r.size >= 52) o["rxAirtimeS"] = u32(48);
    o["uptimeS"] = u32(20);
    o["sentFlood"] = u32(24);
    o["sentDirect"] = u32(28);
    o["recvFlood"] = u32(32);
    o["recvDirect"] = u32(36);
    if (r.size >= 56) o["recvErrors"] = u32(52);   // older firmware leaves it out
    o["errEvents"] = u16(40);
    o["directDups"] = u16(44);
    o["floodDups"] = u16(46);
    succeed();
  }

  // Cayenne LPP: a channel, a type and a value whose size the type gives. It ends at a type that is
  // not known here, whose size nobody can tell.
  void readTelemetry(const StepReply& r) {
    struct Type { uint8_t id, size; bool is_signed; uint16_t divisor; const char* name; };
    static const Type kTypes[] = {
        {2, 2, true, 100, "analog"},       {100, 4, false, 1, "100"},      {101, 2, true, 1, "101"},
        {102, 1, false, 1, "102"},         {103, 2, true, 10, "temperature"}, {104, 1, false, 2, "humidity"},
        {115, 2, false, 10, "pressure"},   {116, 2, true, 100, "voltage"}, {117, 2, true, 1000, "current"},
        {118, 4, false, 1, "118"},         {120, 1, false, 1, "percentage"}, {121, 2, true, 1, "altitude"},
        {125, 2, false, 1, "125"},         {128, 2, false, 1, "power"},    {130, 4, false, 1000, "130"},
        {136, 9, true, 1, "136"},
    };
    JsonArray lpp = _data["lpp"].to<JsonArray>();
    for (int at = 0; at + 2 <= r.size;) {
      const uint8_t channel = r.data[at], id = r.data[at + 1];
      at += 2;
      if (channel == 0 && id == 0) break;   // the padding of the packet
      const Type* type = nullptr;
      for (const Type& t : kTypes) if (t.id == id) type = &t;
      if (!type || at + type->size > r.size) break;
      JsonObject o = lpp.add<JsonObject>();
      o["channel"] = channel;
      o["type"] = type->name;
      if (id == 136) {
        JsonObject v = o["value"].to<JsonObject>();
        v["latitude"] = number(r.data + at, 3, true) / 10000.0;
        v["longitude"] = number(r.data + at + 3, 3, true) / 10000.0;
        v["altitude"] = number(r.data + at + 6, 3, true) / 100.0;
      } else {
        const int64_t v = number(r.data + at, type->size, type->is_signed);
        if (type->divisor == 1) o["value"] = v;
        else o["value"] = (double)v / type->divisor;
      }
      at += type->size;
    }
    succeed();
  }

  static int64_t number(const uint8_t* d, uint8_t size, bool is_signed) {
    int64_t v = is_signed && d[0] & 0x80 ? -1 : 0;
    while (size--) v = v * 256 + *d++;
    return v;
  }

  // --- the neighbor table, page by page, newest first

  // After a page that got no reply the pages before it are still worth sending: the server goes on
  // from there.
  void failed(const char* code, const char* error) {
    const bool in_page = _stage == Page || (_stage == Session && _after == Page && _page_try > 0);
    const bool worth_it = strcmp(code, "timeout") == 0 || strcmp(code, "unreachable") == 0;
    if (in_page && worth_it && _page_try + 1 < kPageTries) {
      _page_try++;
      session(true, Page);
      _pause_from = _now;
      _pause_ms = kPauseMs;
    } else if (in_page && _pages > 0) {
      finishPages(code, error);
    } else {
      fail(code, error);
    }
  }

  void readPage(const StepReply& r) {
    const uint8_t* d = r.data;
    const uint16_t total = r.size < 4 ? 0 : d[0] | d[1] << 8, count = r.size < 4 ? 0 : d[2] | d[3] << 8;
    const int row = _prefix + 5;
    if (r.size < 4 || 4 + count * row > r.size) {
      _page_try = kPageTries;
      return failed("error", "The repeater sent a neighbors reply that could not be read.");
    }
    JsonArray rows = _data["rows"];
    for (int i = 0; i < count; i++) {
      const uint8_t* at = d + 4 + i * row;
      char prefix[17];
      toHex(at, _prefix, prefix);
      const uint32_t secs = (uint32_t)at[_prefix] | (uint32_t)at[_prefix + 1] << 8 | (uint32_t)at[_prefix + 2] << 16 | (uint32_t)at[_prefix + 3] << 24;
      JsonObject o;
      for (JsonObject had : rows) if (strcmp(had["prefix"] | "", prefix) == 0) { o = had; break; }
      if (!o.isNull() && secs >= (o["heardSecsAgo"] | 0u)) continue;
      if (o.isNull()) {
        if (rows.size() >= kMaxRows) break;
        o = rows.add<JsonObject>();
        o["prefix"] = prefix;
      }
      o["heardSecsAgo"] = secs;
      o["snr"] = (int8_t)at[_prefix + 4] / 4.0;
    }
    _pages++;
    _total = total;
    _offset += count;
    _page_try = 0;
    const bool more = count > 0 && _offset < total;
    if (_pages < kMaxPages && rows.size() < kMaxRows) {
      if (more) return;
      // A neighbor heard meanwhile moves to the front and shifts the rest: read once more.
      if (_start == 0 && !_reread && rows.size() < total) { _reread = true; _offset = 0; return; }
    }
    finishPages(nullptr, nullptr);
  }

  void finishPages(const char* code, const char* error) {
    _data["total"] = _total;
    _data["offset"] = _start;
    _data["complete"] = code == nullptr;
    _data["pages"] = _pages;
    _data["source"] = "binary";
    if (code) {
      _data["stoppedCode"] = code;
      _data["stoppedError"] = error;
    }
    succeed();
  }

  // --- enrolling: in with the password, this radio on the repeater's list, and in without it

  void enrol(const StepReply& r) {
    // Each step may be repeated, and is, once: on a real link a lost reply failed an enrollment that
    // the repeater had done.
    if (r.outcome == StepReply::NoReply && _login_tries++ == 0) return;
    const bool done = r.outcome == StepReply::Done;
    _login_tries = 0;
    if (_stage == EnrolLogin) {
      _secret = nullptr;
      if (!done) {
        return fail("timeout", "No reply to the admin login. Check the password (a repeater ignores a wrong one) and that the repeater is in range.");
      }
      if (!isAdmin(r)) return fail("auth", "That password gave guest access. Enter the repeater's admin password.");
      remember();
      _stage = EnrolVersion;
    } else if (_stage == EnrolVersion) {
      if (!done) return fail("timeout", "No reply to \"ver\".");
      const Version v(r.text);
      _firmware[0] = 0;
      if (!v.found) return fail("unsupported", "Could not read the repeater firmware version. Atalaya needs v1.9.1 or later.");
      snprintf(_firmware, sizeof(_firmware), v.patch ? "%d.%d.%d" : "%d.%d", v.part[0], v.part[1], v.part[2]);
      if (v.compare(1, 9, 1) < 0) {
        char error[120];
        snprintf(error, sizeof(error), "Repeater firmware v%d.%d.%d is too old. Upgrade it to v1.9.1 or later.", v.part[0], v.part[1], v.part[2]);
        return fail("unsupported", error);
      }
      strcpy(_line, "setperm");
      newTag();
      _stage = EnrolSetperm;
    } else if (_stage == EnrolSetperm) {
      // Older builds may not know setperm, and the login may already have saved the radio: the
      // login without a password decides.
      copyText(_setperm, sizeof(_setperm), done ? r.text : "no reply");
      forget();
      _stage = EnrolCheck;
    } else {
      if (!done || !isAdmin(r)) {
        char error[180];
        snprintf(error, sizeof(error), "The repeater did not keep this radio as an admin client (setperm answered \"%s\").", _setperm);
        return fail("untrusted", error);
      }
      remember();
      _trust = Trusted;
      _data["role"] = "admin";
      _data["firmware"] = _firmware;
      const Version v(_firmware);
      if (v.compare(1, 19, 0) > 0) {
        char warning[200];
        snprintf(warning, sizeof(warning),
                 "Repeater firmware v%d.%d.%d is newer than v1.19.0, the newest version this release knows. Some settings may not read correctly.",
                 v.part[0], v.part[1], v.part[2]);
        _data["warning"] = warning;
      }
      succeed();
    }
  }

  static const uint16_t kNoTag = 0xFFFF;

  JsonDocument _data;
  char _self[65] = {0};
  uint8_t _key[kNodeKeySize] = {0};
  Stage _stage = Over, _after = Over;
  Trust _trust = NoNews;
  bool _ok = false, _own_tries = true, _reread = false;
  const char* _code = "error";
  char _error[300] = {0};
  char _line[kLineSize] = {0};
  char _tag[3] = {0};
  uint16_t _tags = kNoTag;
  uint8_t _attempt = 0, _login_tries = 0;
  const char* _secret = nullptr;
  char _firmware[20] = {0}, _setperm[81] = {0};
  uint32_t _now = 0, _pause_from = 0, _pause_ms = 0, _salt = 0;
  uint8_t _page_try = 0, _pages = 0, _page_size = 8, _prefix = 4;
  uint16_t _start = 0, _offset = 0, _total = 0;
  Known _sessions[16] = {};
};

}  // namespace atalaya
