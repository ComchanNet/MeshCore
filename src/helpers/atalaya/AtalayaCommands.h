#pragma once

#include <ArduinoJson.h>
#include <stdint.h>
#include "AtalayaMessages.h"
#include "AtalayaNodeOperation.h"
#include "AtalayaSelfPolicy.h"
#include "AtalayaSettings.h"
#include "AtalayaSteps.h"

// The commands Atalaya sends (cmd.request): their queue, one operation at a time, and what it is
// told about them. It never waits: pump() does what can be done now, so the connection stays alive
// meanwhile. Pure: the steps themselves run elsewhere, on the mesh loop (StepRunner).
namespace atalaya {

class Commands {
 public:
  static const uint8_t kMaxWaiting = 24;
  enum Added : int8_t { Finished = -2, Full = -1 };   // or the number of commands before it

  explicit Commands(ArduinoJson::Allocator* json) : _json(json), _results(json), _operation(json) {
    for (Job& j : _jobs) { j.used = false; j.request = JsonDocument(json); }
    strcpy(_jobs[kListing].id, "");
    memset(_done, 0, sizeof(_done));
    memset(_secrets, 0, sizeof(_secrets));
  }

  // What the owner lets Atalaya do to this device, and whether it may reach others through it.
  void allow(SelfAccess self, bool nodes) { _self_access = self; _nodes_allowed = nodes; }
  void setSelf(const char* public_key) { _operation.setSelf(public_key); }
  // What is known about newer firmware. It outlives this object.
  void setUpdate(const UpdateFacts* update) { _update = update; }

  // Takes a request whose id copyUuid() accepted. One that is here already keeps its place.
  int add(const char* id, JsonObjectConst request, uint32_t now) {
    if (isDone(id)) { dropSecret(id); return Finished; }
    int i = find(id);
    if (i < 0) {
      for (int k = 0; k < kMaxWaiting && i < 0; k++) if (!_jobs[k].used) i = k;
      if (i < 0) { dropSecret(id); return Full; }
      Job& j = _jobs[i];
      strcpy(j.id, id);
      j.priority = priorityOf(request["priority"] | "");
      j.timeout_ms = request["timeoutMs"] | 60000u;
      put(j, now);
      j.request["operations"] = request["operations"];
      j.for_other_node = !request["target"].isNull();
      if (j.for_other_node) j.request["target"] = request["target"];
      // The password is needed again when a login gets no reply: it goes when the command ends.
      bool enrolls = false;
      for (JsonObjectConst op : request["operations"].as<JsonArrayConst>()) enrolls = enrolls || strcmp(op["kind"] | "", "enrol") == 0;
      if (Secret* s = secret(id)) { if (enrolls) s->until = now + j.timeout_ms; else dropSecret(id); }
    }
    int before = 0;
    for (int k = 0; k < kMaxWaiting; k++) before += k != i && _jobs[k].used && (k == _running || comesBefore(_jobs[k], _jobs[i]));
    return before;
  }

  void cancel(const char* id) {
    const int i = find(id);
    if (i >= 0) _jobs[i].cancelled = true;
  }

  // The admin password for one enrollment, sent just before its command. In memory only. When there
  // is no room it is lost, and its command says so: the others may be in use.
  void setSecret(const char* id, const char* text, uint32_t now) {
    dropSecret(id);
    expireSecrets(now);
    Secret* s = nullptr;
    for (Secret& other : _secrets) if (!other.id[0]) s = &other;
    if (!s) return;
    strcpy(s->id, id);
    snprintf(s->text, sizeof(s->text), "%s", text);
    s->until = now + kSecretMs;
  }
  void expireSecrets(uint32_t now) {
    for (Secret& s : _secrets) if (s.id[0] && (int32_t)(now - s.until) >= 0) wipeMemory(&s, sizeof(s));
  }
  int secretsHeld() const {
    int n = 0;
    for (const Secret& s : _secrets) n += s.id[0] != 0;
    return n;
  }

  // Reports the device's contacts, when nothing else is to be done.
  void listNodes(uint32_t now) {
    Job& j = _jobs[kListing];
    if (j.used) return;
    j.priority = 5;
    j.timeout_ms = 60000;
    put(j, now);
    j.request["operations"][0]["kind"] = "discover";
    j.for_other_node = false;
  }

  // The connection is gone: what it lists now would be lost, and it all goes out with the next one.
  void dropListing() {
    _jobs[kListing].used = false;
    if (_running != kListing) return;
    _running = -1;
    if (_in_flight) { _in_flight = false; _orphaned = true; }
  }

  // A command that is over, whatever its result was: it never runs again.
  void remember(const char* id) {
    if (!id[0] || isDone(id)) return;
    strcpy(_done[_next_done], id);
    _next_done = (_next_done + 1) % kRemembered;
  }

  // Something may happen within milliseconds. Not while a repeater is waited for.
  bool busy() const {
    if (_running < 0) return pick() >= 0;
    return !_paused && !((_in_flight || _orphaned) && _on_air);
  }

  // Forgets everything, for another server.
  void clear() {
    for (Job& j : _jobs) { j.used = false; j.request.clear(); }
    _running = -1;
    _results.clear();
    _operation.forgetSessions();
    wipeMemory(_secrets, sizeof(_secrets));
    _has_progress = _paused = false;
    if (_in_flight) { _in_flight = false; _orphaned = _unwanted = true; }
  }

  // Does what can be done now. Returns the type of a message to send, whose payload it has written
  // (without the radio's id where the message has one), or null. `restart`: the command asked for a
  // restart, to be done once the server has the result. With new firmware if restartUpdates().
  const char* pump(StepRunner& runner, uint32_t now, JsonObject out, bool& restart) {
    restart = false;
    expireSecrets(now);
    if (_unwanted) { runner.cancelStep(); _unwanted = false; }
    if (_orphaned && runner.stepDone(_reply)) _orphaned = false;   // nobody waits for it any more
    if (_running < 0) {
      _running = pick();
      if (_running < 0) return nullptr;
      begin();
    }
    if (_operation.takeTrust(out)) return "credential.status";
    if (_has_progress) {
      _has_progress = false;
      out["commandId"] = job().id;
      const JsonArrayConst all = _results.as<JsonArrayConst>();
      out["result"] = all[all.size() - 1];
      return "cmd.progress";
    }
    if (_phase == Phase::Closing) return close(runner, now, out, restart);
    if (job().cancelled || now - job().started_at >= job().timeout_ms) return cutShort(now, runner, out, restart);

    bool answered = false;
    if (_in_flight) {
      if (!runner.stepDone(_reply)) return nullptr;
      _in_flight = false;
      answered = true;
    }
    if (_phase == Phase::Reaching) {
      if (!answered) { reach(runner); return nullptr; }
      _has_route = _reply.outcome == StepReply::Done;
      _route = _reply.route;
      _phase = Phase::Running;
      answered = false;
    }

    const JsonArrayConst operations = job().request["operations"];
    if (_index >= operations.size()) return end(now, "succeeded", nullptr, runner, out, restart);
    const JsonObjectConst op = operations[_index];
    if (!answered && !_begun) _step_at = now;
    if (strcmp(op["kind"] | "", "discover") == 0) return discover(answered, now, runner, out, restart);
    return job().for_other_node ? onNode(op, answered, now, runner, out, restart)
                                : onDevice(op, answered, now, runner, out, restart);
  }

  bool restartUpdates() const { return _updates; }

 private:
  static const uint8_t kRemembered = 32;
  static const uint8_t kListing = kMaxWaiting;       // the place of its own of listNodes()
  static const uint8_t kSecrets = 3;
  static const uint8_t kMaxOptionalTimeouts = 2;     // in a row, before a node counts as gone
  static const uint32_t kSecretMs = 2 * 60000;       // how long a password waits for its command
  static const uint32_t kCloseMs = 8000;             // the server waits 10 s past the time limit
  static const size_t kMaxDataBytes = 16 * 1024;

  enum class Phase : uint8_t { Reaching, Running, Closing };

  struct Job {
    bool used, cancelled, for_other_node;
    uint8_t priority;
    uint32_t order, started_at, timeout_ms;
    char id[kUuidSize];
    JsonDocument request;
  };
  struct Secret { char id[kUuidSize]; char text[65]; uint32_t until; };

  static uint8_t priorityOf(const char* name) {
    static const char* const kOrder[] = {"interactive", "apply", "read", "telemetry"};
    for (uint8_t i = 0; i < 4; i++) if (strcmp(name, kOrder[i]) == 0) return i;
    return 4;
  }
  static bool comesBefore(const Job& a, const Job& b) {
    return a.priority != b.priority ? a.priority < b.priority : a.order < b.order;
  }
  void put(Job& j, uint32_t now) {
    j.used = true;
    j.cancelled = false;
    j.order = _next_order++;
    j.started_at = now;
    j.request.clear();
  }
  Job& job() { return _jobs[_running]; }

  int find(const char* id) const {
    for (int i = 0; i < kMaxWaiting; i++) if (_jobs[i].used && strcmp(_jobs[i].id, id) == 0) return i;
    return -1;
  }
  bool isDone(const char* id) const {
    for (const char* d : _done) if (strcmp(d, id) == 0) return true;
    return false;
  }
  int pick() const {
    int best = -1;
    for (int i = 0; i <= kListing; i++) {
      if (_jobs[i].used && (best < 0 || comesBefore(_jobs[i], _jobs[best]))) best = i;
    }
    return best;
  }

  Secret* secret(const char* id) {
    for (Secret& s : _secrets) if (s.id[0] && strcmp(s.id, id) == 0) return &s;
    return nullptr;
  }
  void dropSecret(const char* id) { if (Secret* s = secret(id)) wipeMemory(s, sizeof(*s)); }

  void begin() {
    _phase = job().for_other_node ? Phase::Reaching : Phase::Running;
    _index = 0;
    _attempt = 0;
    _begun = _restart = _updates = _paused = _has_route = false;
    _route_error = nullptr;
    _optional_timeouts = 0;
    _results.clear();
    _results.to<JsonArray>();
  }

  bool give(StepRunner& runner) {
    _on_air = _step.overTheAir();
    _in_flight = !_orphaned && runner.startStep(_step);
    if (_in_flight) wipeMemory(_step.line, sizeof(_step.line));
    return _in_flight;
  }

  // --- results

  JsonObject add(uint32_t now, bool ok) {
    JsonObject r = _results.as<JsonArray>().add<JsonObject>();
    r["index"] = _index;
    r["ok"] = ok;
    r["durationMs"] = now - _step_at;
    return r;
  }
  void addFailure(uint32_t now, const char* code, const char* why) {
    JsonObject r = add(now, false);
    r["code"] = code;
    r["error"] = why;
  }
  void next() { _index++; _attempt = 0; _begun = _paused = false; }

  // --- the device's own contacts

  const char* discover(bool answered, uint32_t now, StepRunner& runner, JsonObject out, bool& restart) {
    if (!_nodes_allowed) {
      const char* why = noNodes();
      addFailure(now, "unsupported", why);
      return end(now, "failed", why, runner, out, restart);
    }
    if (!_begun) { _begun = true; _listed = 0; _from = 0; }
    if (!answered) {
      _step = Step();
      _step.kind = Step::Nodes;
      _step.from = _from;
      give(runner);
      return nullptr;
    }
    const NodePage* page = _reply.page;
    _from = page ? page->next : 0;
    if (_from == 0) {
      add(now, true)["data"]["nodes"] = _listed + (page ? page->count : 0);
      next();
    }
    if (!page || page->count == 0) return nullptr;
    _listed += page->count;
    JsonArray nodes = out["nodes"].to<JsonArray>();
    for (int i = 0; i < page->count; i++) writeNode(nodes.add<JsonObject>(), page->node[i]);
    return "node.discovered";
  }

  static const char* noNodes() { return "This device's owner does not let Atalaya reach other nodes with it (atalaya.nodes)."; }

  // --- another node

  void reach(StepRunner& runner) {
    const JsonObjectConst target = job().request["target"];
    _step = Step();
    _step.kind = Step::Reach;
    _key_known = fromHex(target["publicKey"] | "", _key, sizeof(_key));
    if (!_nodes_allowed || !_key_known) { _phase = Phase::Running; return; }
    memcpy(_step.key, _key, sizeof(_key));
    const JsonObjectConst route = target["route"];
    if (!route.isNull()) {
      _step.set_route = readRoute(route, _step.route);
      if (!_step.set_route) _route_error = "This device cannot use that route.";
    }
    give(runner);
  }

  const char* onNode(JsonObjectConst op, bool answered, uint32_t now, StepRunner& runner, JsonObject out, bool& restart) {
    if (!_nodes_allowed || !_key_known) {
      const char* why = _nodes_allowed ? "That is not a node's public key." : noNodes();
      addFailure(now, "unsupported", why);
      return end(now, "failed", why, runner, out, restart);
    }
    const int times = op["retry"]["times"] | 0;
    if (_paused) {   // before the step is tried again
      if (now - _paused_at < (op["retry"]["delayMs"] | 0u)) return nullptr;
      _paused = false;
      _step_at = now;
    }
    if (!_begun) {
      const Secret* s = secret(job().id);
      _operation.begin(op, _key, times ? _attempt : -1, s ? s->text : nullptr, now);
      _begun = true;
    }
    if (_step_ready && !answered) { if (give(runner)) _step_ready = false; return nullptr; }
    const NodeOperation::Did did = _operation.go(answered ? &_reply : nullptr, now, _step);
    _reply = StepReply();
    if (did == NodeOperation::Did::Nothing) return nullptr;
    if (did == NodeOperation::Did::AskedForStep) { _step_ready = !give(runner); return nullptr; }

    if (_operation.ok()) {
      addData(now);
      _optional_timeouts = 0;
      next();
      _has_progress = true;
      return nullptr;
    }
    const bool lost = strcmp(_operation.code(), "timeout") == 0;
    if (_attempt < times && (lost || strcmp(_operation.code(), "unreachable") == 0)) {
      _attempt++;
      _begun = false;
      _last_code = _operation.code();
      snprintf(_error, sizeof(_error), "%s", _operation.error());
      _paused = true;
      _paused_at = now;
      return nullptr;
    }
    addFailure(now, _operation.code(), _operation.error());
    _has_progress = true;
    // An optional step may fail, such as a setting this firmware lacks, unless the node went quiet.
    const bool optional = strcmp(op["kind"] | "", "cli") == 0 && (op["optional"] | false);
    _optional_timeouts = optional && lost ? _optional_timeouts + 1 : 0;
    if (!optional || _optional_timeouts >= kMaxOptionalTimeouts) return end(now, "failed", _operation.error(), runner, out, restart);
    next();
    return nullptr;
  }

  void addData(uint32_t now) {
    JsonObject r = add(now, true);
    if (measureJson(_operation.data()) > kMaxDataBytes) r["data"]["truncated"] = true;
    else r["data"] = _operation.data();
  }

  // --- the device itself

  const char* onDevice(JsonObjectConst op, bool answered, uint32_t now, StepRunner& runner, JsonObject out, bool& restart) {
    if (answered) {
      bool ok = true;
      if (_step.kind == Step::Status) writeStats(add(now, true)["data"].to<JsonObject>(), _reply.stats);
      else ok = takeLine(now);
      const bool optional = op["optional"] | false;
      if (!ok && !optional) return end(now, "failed", _results[_results.size() - 1]["error"] | "", runner, out, restart);
      next();
      return nullptr;
    }
    const char* kind = op["kind"] | "";
    const bool cli = strcmp(kind, "cli") == 0;
    _step = Step();
    const bool clean = cli && cleanLine(op["command"] | "", _clean);
    const bool reads = strcmp(kind, "status") == 0 || (clean && readsOnly(_clean));
    if (_self_access == SelfAccess::Off || (_self_access == SelfAccess::Read && !reads)) {
      const char* why = _self_access == SelfAccess::Off ? "This device's owner does not let Atalaya manage it (atalaya.self)."
                                                        : "This device's owner lets Atalaya only read it (atalaya.self).";
      addFailure(now, "unsupported", why);
      return end(now, "failed", why, runner, out, restart);
    }
    if (cli) {
      const char* why = "A console line is one line of at most 160 characters.";
      const LineRule rule = clean ? lineRule(_clean, &why) : LineRule::Refuse;
      if (rule == LineRule::Refuse) {
        addFailure(now, "unsupported", why);
        if (!(op["optional"] | false)) return end(now, "failed", why, runner, out, restart);
        next();
      } else if (rule == LineRule::Restart) {
        askRestart(now);
      } else {
        _step.kind = Step::Line;
        strcpy(_step.line, _clean);
        give(runner);
      }
      wipeMemory(_clean, sizeof(_clean));
    } else if (strcmp(kind, "status") == 0) {
      _step.kind = Step::Status;
      give(runner);
    } else if (strcmp(kind, "reboot") == 0) {
      askRestart(now);
    } else if (strcmp(kind, "update") == 0) {
      const char* why = !_update || !_update->able ? "This firmware cannot update itself."
                        : !_update->version[0]     ? "This device knows of no newer firmware."
                        : _update->cable           ? "This update needs a cable: it changes how the flash is laid out."
                                                   : nullptr;
      if (why) {
        addFailure(now, "unsupported", why);
        return end(now, "failed", why, runner, out, restart);
      }
      _updates = true;
      askRestart(now);
    } else {
      const char* why = "This device's firmware cannot do this yet.";
      addFailure(now, "unsupported", why);
      return end(now, "failed", why, runner, out, restart);
    }
    return nullptr;
  }

  void askRestart(uint32_t now) {
    add(now, true)["data"] = "sent";
    _restart = true;
    next();
  }

  // The console's answer to a line. False: the step failed.
  bool takeLine(uint32_t now) {
    char text[sizeof(_reply.text)];
    copyText(text, sizeof(text), _reply.known ? _reply.text : "Unknown command", true);
    const ReplyKind kind = replyKind(text);
    if (kind == ReplyKind::Ok) add(now, true)["data"] = text;
    else addFailure(now, kind == ReplyKind::Unsupported ? "unsupported" : "error", text);
    return kind == ReplyKind::Ok;
  }

  static void writeStats(JsonObject o, const DeviceStats& s) {
    o["batteryMv"] = s.battery_mv;
    o["txQueueLen"] = s.tx_queue;
    o["noiseFloor"] = s.noise_floor;
    o["lastRssi"] = s.last_rssi;
    o["lastSnr"] = s.last_snr;
    o["packetsRecv"] = s.packets_recv;
    o["packetsSent"] = s.packets_sent;
    o["txAirtimeS"] = s.tx_airtime_s;
    o["rxAirtimeS"] = s.rx_airtime_s;
    o["uptimeS"] = s.uptime_s;
    o["sentFlood"] = s.sent_flood;
    o["sentDirect"] = s.sent_direct;
    o["recvFlood"] = s.recv_flood;
    o["recvDirect"] = s.recv_direct;
    o["recvErrors"] = s.recv_errors;
    o["errEvents"] = s.err_events;
  }

  // --- the end

  const char* cutShort(uint32_t now, StepRunner& runner, JsonObject out, bool& restart) {
    const JsonArrayConst operations = job().request["operations"];
    if (job().for_other_node && _begun && _operation.cutShort()) {
      addData(now);
      next();
      if (_index >= operations.size()) return end(now, "succeeded", nullptr, runner, out, restart);
    } else if (_attempt > 0) {   // why the try before failed says more
      addFailure(now, _last_code, _error);
    }
    if (job().cancelled) return end(now, "cancelled", "Canceled.", runner, out, restart);
    return end(now, "timeout", "The command did not finish in time.", runner, out, restart);
  }

  // The result goes out at once, or, for another node, once the route the radio has now is known: a
  // flooded reply may have taught it one.
  const char* end(uint32_t now, const char* status, const char* error, StepRunner& runner, JsonObject out, bool& restart) {
    _status = status;
    snprintf(_error, sizeof(_error), "%s", error ? error : "");
    _phase = Phase::Closing;
    _closing_at = now;
    _step_ready = _paused = false;
    if (_in_flight) {
      _in_flight = false;
      _orphaned = true;
      if (_on_air) runner.cancelStep();
    }
    if (_has_route || _has_progress) return nullptr;
    return finish(out, restart);
  }

  const char* close(StepRunner& runner, uint32_t now, JsonObject out, bool& restart) {
    if (_has_route && now - _closing_at < kCloseMs) {
      if (!_in_flight) {
        _step = Step();
        _step.kind = Step::RouteTo;
        memcpy(_step.key, _key, sizeof(_key));
        give(runner);
        return nullptr;
      }
      if (!runner.stepDone(_reply)) return nullptr;
      _in_flight = false;
      JsonObject route = out["route"].to<JsonObject>();
      writeRoute(route["used"].to<JsonObject>(), _route);
      if (_reply.outcome == StepReply::Done) writeRoute(route["now"].to<JsonObject>(), _reply.route);
      if (_route_error) route["error"] = _route_error;
    }
    if (_in_flight) { _in_flight = false; _orphaned = true; }
    return finish(out, restart);
  }

  const char* finish(JsonObject result, bool& restart) {
    Job& j = job();
    const bool own = _running == kListing;
    result["commandId"] = j.id;
    result["status"] = _status;
    if (_results.overflowed()) {   // out of memory: no half result
      result["status"] = "failed";
      result["results"].to<JsonArray>();
      result["error"] = "This device had no memory for the result.";
    } else {
      result["results"] = _results.as<JsonArrayConst>();
      if (_error[0]) result["error"] = _error;
    }
    restart = _restart && strcmp(_status, "succeeded") == 0;
    remember(j.id);
    dropSecret(j.id);
    j.used = false;
    j.request.clear();
    _results.clear();
    _running = -1;
    return own ? nullptr : "cmd.result";
  }

  ArduinoJson::Allocator* _json;
  Job _jobs[kMaxWaiting + 1];
  JsonDocument _results;
  NodeOperation _operation;
  uint32_t _next_order = 0;
  int _running = -1;
  Phase _phase = Phase::Running;
  uint16_t _index = 0;
  uint8_t _attempt = 0, _optional_timeouts = 0;
  bool _begun = false;          // the operation at _index
  Step _step;
  StepReply _reply;
  char _clean[kLineSize] = {0};
  uint32_t _step_at = 0;
  SelfAccess _self_access = SelfAccess::Full;
  bool _nodes_allowed = true;
  bool _in_flight = false;      // the mesh loop has a step
  bool _orphaned = false;       // it has one of a command that is over
  bool _unwanted = false;       // which is still to be canceled
  bool _on_air = false;         // the last step given goes over the air
  bool _step_ready = false;     // _step could not be given yet
  bool _paused = false;
  uint32_t _paused_at = 0;
  bool _has_progress = false;   // the last result is still to be reported
  bool _restart = false;
  bool _updates = false;        // with new firmware
  const UpdateFacts* _update = nullptr;
  uint16_t _from = 0, _listed = 0;
  uint8_t _key[kNodeKeySize] = {0};
  bool _key_known = false;
  bool _has_route = false;
  NodeRoute _route;             // when the command started
  const char* _route_error = nullptr;
  const char* _status = "";
  const char* _last_code = "";   // of the try before, whose reason _error holds meanwhile
  char _error[300] = {0};
  uint32_t _closing_at = 0;
  Secret _secrets[kSecrets];
  char _done[kRemembered][kUuidSize];
  uint8_t _next_done = 0;
};

}  // namespace atalaya
