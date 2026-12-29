#include "AtalayaLink.h"

namespace atalaya {

namespace {
const uint32_t kAnswerMs = 15000;     // for the upgrade, and then for the welcome
const uint32_t kIdleMs = 50;
const uint32_t kBusyMs = 5;           // while a command runs
const uint32_t kRestartMs = 10000;    // the longest wait for the server to confirm the result
const uint32_t kBrokerReportMs = 5000;
const uint32_t kMinEpochSecs = 1700000000;
}  // namespace

Link::Link(LinkHost& host, Socket& socket, char* in, char* out, char* outbox)
    : _host(host), _socket(socket), _in(in), _out(out), _commands(host.jsonAllocator()) {
  _outbox.begin(outbox, kBufferBytes);
  _commands.setUpdate(&_radio.update);
  _radio_id[0] = _restart_command[0] = _restart_result[0] = 0;
}

uint32_t Link::random32() {
  uint32_t v;
  _host.random((uint8_t*)&v, sizeof(v));
  return v;
}

void Link::setState(LinkState state, const char* error) {
  if (_status.state != state || _status.since == 0) {
    _status.state = state;
    _status.since = _host.millis();
  }
  if (error) copyText(_status.error, sizeof(_status.error), error);
  _host.report(_status);
}

// Returns early when the settings change, so that a new key or address is tried at once.
void Link::wait(uint32_t ms, uint32_t number) {
  const uint32_t start = _host.millis();
  _status.retrying = ms != kNever && ms > 1000;
  _status.retry_at = start + ms;
  _host.report(_status);
  // A command over the air goes on meanwhile: its result waits in the outbox. Not for an edge that
  // was replaced or revoked.
  const bool working = _radio_id[0] && _ending.state == LinkState::Connecting;
  while ((ms == kNever || _host.millis() - start < ms) && _host.settingsNumber() == number) {
    if (working && !_host.paused()) runCommands();
    _commands.expireSecrets(_host.millis());
    restartIfDue();
    _host.sleep(250);
  }
  _status.retrying = false;
  _host.report(_status);
}

void Link::run() {
  const uint32_t before = _settings_number;
  _settings_number = _host.settings(_settings);
  _commands.allow(_settings.self, _settings.nodes);
  if (_settings_number != before) {
    // Another server, another key, or the owner wants it tried again.
    _backoff.reset();
    _outbox.clear();
    _commands.clear();
    char last[kUuidSize];
    _host.lastRestart(last);
    if (last[0]) _commands.remember(last);
    _status.error[0] = 0;
    _radio_id[0] = 0;
    _wanted_hash_size = 0;
    _report_nodes = false;
  }
  if (!_settings.enabled) { _status.error[0] = 0; setState(LinkState::Off); }
  else if (!_settings.hasUrl()) setState(LinkState::NotSetUp, "atalaya.url is missing");
  else if (!_settings.hasKey()) setState(LinkState::NotSetUp, "atalaya.key is missing");
  else if (_host.paused() || !_host.networkUp()) setState(LinkState::WaitingForNetwork);
  else if (_host.epochMillis() / 1000 < kMinEpochSecs || !(_radio_number = _host.radio(_radio))) {
    setState(LinkState::WaitingForTime);
  } else {
    connection();
    return;
  }
  wait(1000, _settings_number);
}

void Link::connection() {
  _ending = Ending();
  _welcomed = false;
  _reader.begin(_in, kBufferBytes);
  setState(LinkState::Connecting);

  char error[sizeof(_status.error)] = "";
  if (!_socket.open(_settings, error, sizeof(error))) {
    setState(LinkState::Connecting, error[0] ? error : "could not connect");
  } else {
    const int status = upgrade();
    if (status == 101) {
      _connected = true;
      _report_nodes = false;   // until the radios come, and then all its contacts
      online();
      _connected = false;
      _commands.dropListing();
      if (_ending.state != LinkState::Connecting) _commands.clear();
    } else if (!interrupted()) {
      _ending = endingForHttp(status);
      if (status) snprintf(error, sizeof(error), "the server answered HTTP %d", status);
      setState(_ending.state, status ? error : "the server did not answer as Atalaya does");
    }
  }
  _socket.close();
  _outbox.disconnected();
  // Whatever came in may hold a password (credential.set).
  memset(_in, 0, kBufferBytes);
  if (interrupted()) return;
  wait(_ending.wait_ms ? _ending.wait_ms : _backoff.next(_host.millis(), random32()), _settings_number);
}

// New settings, another identity, or a firmware update: this connection is no longer wanted.
bool Link::interrupted() {
  if (_host.paused() || _host.settingsNumber() != _settings_number) return true;
  if (_host.radioNumber() == _radio_number) return false;
  RadioFacts now;
  _host.radio(now);
  return strcmp(now.public_key, _radio.public_key) != 0;
}

int Link::upgrade() {
  uint8_t nonce[16];
  char key[ws::kKeySize], accept[ws::kAcceptSize];
  _host.random(nonce, sizeof(nonce));
  ws::base64(nonce, sizeof(nonce), key);
  ws::acceptFor(key, accept);
  char port[8] = "";
  if (_settings.port != (_settings.tls ? 443 : 80)) snprintf(port, sizeof(port), ":%u", (unsigned)_settings.port);
  const int n = snprintf(_out, kBufferBytes,
                         "GET %s HTTP/1.1\r\n"
                         "Host: %s%s\r\n"
                         "Upgrade: websocket\r\n"
                         "Connection: Upgrade\r\n"
                         "Sec-WebSocket-Key: %s\r\n"
                         "Sec-WebSocket-Version: 13\r\n"
                         "Authorization: Bearer %s\r\n"
                         "User-Agent: atalaya-edge/%s\r\n\r\n",
                         _settings.path, _settings.host, port, key, _settings.key, _radio.firmware);
  const bool sent = _socket.write((const uint8_t*)_out, n);
  memset(_out, 0, n);   // the key
  if (!sent) return 0;

  // One byte at a time: what follows the head belongs to the first frame.
  const uint32_t start = _host.millis();
  size_t used = 0;
  while (used < 2048) {
    const int got = _socket.read((uint8_t*)_in + used, 1);
    if (got < 0 || interrupted()) return 0;
    if (got == 0) {
      if (_host.millis() - start > kAnswerMs) return 0;
      _host.sleep(10);
      continue;
    }
    _in[++used] = 0;
    if (used >= 4 && memcmp(_in + used - 4, "\r\n\r\n", 4) == 0) return ws::upgradeStatus(_in, accept);
  }
  return 0;
}

void Link::online() {
  typedef ws::FrameReader::Event Event;
  const uint32_t opened = _host.millis();
  _heartbeat.start(opened, 25000);
  _contacts_set = false;
  {
    JsonDocument doc(_host.jsonAllocator());
    RadioFacts shown = _radio;
    if (_settings.self != SelfAccess::Full) shown.max_brokers = 0;   // its slots are not for Atalaya
    _commands.setSelf(_radio.public_key);
    writeHello(begin(doc, "hello"), shown, _settings.nodes, shown.update.able && _settings.self == SelfAccess::Full);
    if (!send(doc)) { setState(LinkState::Connecting, "the connection was lost"); return; }
  }

  uint8_t piece[256];
  for (;;) {
    if (interrupted()) { sendClose(CloseCode::GoingAway); return; }
    const uint32_t now = _host.millis();
    const int got = _socket.read(piece, sizeof(piece));
    if (got < 0) { setState(LinkState::Connecting, "the connection was lost"); return; }
    if (got == 0) {
      if (!_welcomed && now - opened > kAnswerMs) { setState(LinkState::Connecting, "the server sent no welcome"); return; }
      if (_heartbeat.silent(now)) { setState(LinkState::Connecting, "the server stopped answering"); return; }
      bool ok = true;
      if (_welcomed) {
        if (_heartbeat.pingDue(now)) ok = sendEmpty("ping");
        if (ok) ok = flushOutbox();
        if (ok && _host.radioNumber() != _radio_number) {   // renamed, another frequency, newer firmware
          _radio_number = _host.radio(_radio);
          ok = sendRadioStatus();
        }
        if (ok) ok = runCommands();
        if (ok) ok = sendBrokerReport();
        if (ok) ok = reportNodes();
        restartIfDue();
      }
      if (!ok) { setState(LinkState::Connecting, "the connection was lost"); return; }
      _host.sleep(_commands.busy() ? kBusyMs : kIdleMs);
      continue;
    }

    _heartbeat.heard(now);
    for (size_t used = 0; used < (size_t)got;) {
      Event event;
      used += _reader.feed(piece + used, got - used, event);
      bool ok = true;
      switch (event) {
        case Event::None:
          break;
        case Event::Message:
          ok = handle(_reader.message(), _reader.length());
          memset(_reader.message(), 0, _reader.length());
          break;
        case Event::Ping:
          ok = sendFrame(ws::Pong, _reader.control_data(), _reader.control_length());
          break;
        case Event::Pong:
          break;
        case Event::Close: {
          const uint16_t code = _reader.closeCode();
          _ending = endingForClose(code);
          if (code == CloseCode::ServiceRestart) _backoff.reset();
          char error[sizeof(_status.error)];
          if (code == CloseCode::Replaced) snprintf(error, sizeof(error), "another edge connected with this key");
          else if (code == CloseCode::Revoked) snprintf(error, sizeof(error), "the key was revoked or replaced in Atalaya");
          else snprintf(error, sizeof(error), "closed by the server, %u %s", (unsigned)code, _reader.closeReason());
          setState(_ending.state, error);
          sendClose(code == 1005 ? CloseCode::Normal : code);
          return;
        }
        case Event::Error:
          sendClose(_reader.error());
          setState(LinkState::Connecting, "the server sent something this firmware cannot take");
          return;
      }
      if (!ok) { setState(LinkState::Connecting, "the connection was lost"); return; }
    }
    wipeMemory(piece, got);   // maybe a part of a password
  }
}

bool Link::handle(char* text, size_t length) {
  JsonDocument doc(_host.jsonAllocator());
  if (deserializeJson(doc, (const char*)text, length) != DeserializationError::Ok) return true;   // as the Docker edge: ignored
  const char* type = doc["type"] | "";
  JsonObjectConst payload = doc["payload"];
  if (strcmp(type, "welcome") == 0) {
    _welcomed = true;
    _heartbeat.start(_host.millis(), payload["heartbeatMs"] | 25000);
    _backoff.up(_host.millis());
    _status.error[0] = 0;
    setState(LinkState::Online);
    return true;
  }
  if (strcmp(type, "ping") == 0) return sendEmpty("pong");
  if (strcmp(type, "received") == 0) { _outbox.received(payload["id"] | ""); return true; }
  if (strcmp(type, "radio.sync") == 0) return onSync(payload);
  if (strcmp(type, "radio.test") == 0) return onRadioTest(payload);
  if (strcmp(type, "cmd.request") == 0) return onCommand(payload);
  if (strcmp(type, "credential.set") == 0) {
    char id[kUuidSize];
    if (copyUuid(id, payload["commandId"] | "")) _commands.setSecret(id, payload["secret"] | "", _host.millis());
    return true;
  }
  if (strcmp(type, "cmd.cancel") == 0) { _commands.cancel(payload["commandId"] | ""); return true; }
  if (strcmp(type, "edge.revoke") == 0) {
    // Removed in Atalaya: its brokers go too. With a new key instead, the device stays what it was.
    if (strcmp(payload["reason"] | "", "revoked") == 0) _host.wantBrokers(JsonObjectConst());
    return true;   // the close that follows says why
  }
  return true;     // for a newer firmware
}

// The radios Atalaya wants this edge to run. It has one: its own, known by its key.
bool Link::onSync(JsonObjectConst payload) {
  JsonDocument doc(_host.jsonAllocator());
  JsonObject ack = begin(doc, "radio.sync.ack");
  ack["version"] = payload["version"] | 0;
  JsonArray radios = ack["radios"].to<JsonArray>();
  char before[kUuidSize];
  strcpy(before, _radio_id);
  const bool reported = _report_nodes;
  _report_nodes = false;
  _radio_id[0] = 0;
  _wanted_hash_size = 0;
  JsonObjectConst observer;
  for (JsonObjectConst r : payload["radios"].as<JsonArrayConst>()) {
    char id[kUuidSize];
    if (!copyUuid(id, r["radioId"] | "")) continue;
    JsonObject answer = radios.add<JsonObject>();
    answer["radioId"] = id;
    const bool onboard = strcmp(r["transport"]["kind"] | "", "onboard") == 0;
    if (onboard && strcmp(r["publicKey"] | "", _radio.public_key) == 0) {
      answer["state"] = "connected";
      strcpy(_radio_id, id);
      _wanted_hash_size = r["settings"]["pathHashSize"] | 0;
      observer = r["observer"];
      _report_nodes = _settings.nodes && (r["reportNodes"] | true);
    } else {
      answer["state"] = "error";
      answer["error"] = onboard ? "This device now has another key than this radio." : "This device has only its own radio.";
    }
  }
  if (_report_nodes && (!reported || strcmp(before, _radio_id) != 0)) _commands.listNodes(_host.millis());
  // Once for each connection, as an edge on a computer does it. In between, the app may change it.
  if (_radio_id[0] && !_contacts_set && _settings.self == SelfAccess::Full) {
    _contacts_set = true;
    _host.keepRepeaters();
  }
  _brokers_number = 0;   // reported again, whatever has changed
  _host.wantBrokers(_settings.self == SelfAccess::Full ? observer : JsonObjectConst());
  return send(doc) && sendRadioStatus();
}

bool Link::sendRadioStatus() {
  if (!_radio_id[0]) return true;
  JsonDocument doc(_host.jsonAllocator());
  JsonObject p = begin(doc, "radio.status");
  p["radioId"] = _radio_id;
  p["state"] = "connected";
  writeRadioInfo(p["info"].to<JsonObject>(), _radio, _wanted_hash_size);
  return send(doc);
}

bool Link::onRadioTest(JsonObjectConst payload) {
  char test[kUuidSize], radio[kUuidSize];
  if (!copyUuid(test, payload["testId"] | "") || !copyUuid(radio, payload["radioId"] | "")) return true;
  JsonDocument doc(_host.jsonAllocator());
  JsonObject p = begin(doc, "radio.test.result");
  p["testId"] = test;
  p["radioId"] = radio;
  if (strcmp(payload["transport"]["kind"] | "", "onboard") == 0) {
    p["ok"] = true;
    writeRadioInfo(p["info"].to<JsonObject>(), _radio, 0);
  } else {
    p["ok"] = false;
    p["step"] = "unsupported";
    p["error"] = "This device has only its own radio.";
  }
  return send(doc, true);
}

bool Link::onCommand(JsonObjectConst payload) {
  char id[kUuidSize];
  if (!copyUuid(id, payload["commandId"] | "")) return true;
  const int before = _commands.add(id, payload, _host.millis());
  if (before >= 0) {
    JsonDocument doc(_host.jsonAllocator());
    JsonObject p = begin(doc, "cmd.ack");
    p["commandId"] = id;
    p["queuePosition"] = before;
    return send(doc);
  }
  char last[kUuidSize];
  _host.lastRestart(last);
  if (before == Commands::Finished && strcmp(id, last) != 0) return true;   // its result is on its way

  JsonDocument doc(_host.jsonAllocator());
  JsonObject p = begin(doc, "cmd.result");
  p["commandId"] = id;
  p["status"] = "failed";
  JsonArray results = p["results"].to<JsonArray>();
  if (before == Commands::Full) {
    p["error"] = "Too many commands are waiting on this device.";
  } else {
    // The restart it asked for, whose result did not arrive before it.
    JsonObject r = results.add<JsonObject>();
    r["index"] = 0;
    r["ok"] = true;
    r["data"] = "sent";
    r["durationMs"] = 0;
    p["status"] = "succeeded";
  }
  return send(doc, true);
}

// As much as can be done without waiting.
bool Link::runCommands() {
  JsonDocument doc(_host.jsonAllocator());
  bool restart = false;
  const char* type = _commands.pump(_host, _host.millis(), begin(doc, "cmd.result"), restart);
  if (!type) return true;
  doc["type"] = type;
  if (strcmp(type, "cmd.progress") == 0) return send(doc);
  if (strcmp(type, "cmd.result") != 0) {   // about the radio's nodes
    if (!_radio_id[0]) return true;
    doc["payload"]["radioId"] = _radio_id;
    return send(doc, strcmp(type, "credential.status") == 0);
  }
  if (restart) {
    copyUuid(_restart_command, doc["payload"]["commandId"] | "");
    copyUuid(_restart_result, doc["id"] | "");
    _restart_at = _host.millis() + kRestartMs;
    _restart_updates = _commands.restartUpdates();
  }
  return sendResult(doc);
}

// What the radio hears, as it hears it. All its contacts, when some of it was missed.
bool Link::reportNodes() {
  NodeFacts node;
  if (!_radio_id[0] || !_report_nodes) return true;
  if (_host.missedNodes()) _commands.listNodes(_host.millis());
  if (!_host.nextHeard(node)) return true;
  JsonDocument doc(_host.jsonAllocator());
  JsonObject p = begin(doc, "node.advert");
  p["radioId"] = _radio_id;
  writeNode(p["node"].to<JsonObject>(), node);
  return send(doc);
}

bool Link::sendResult(JsonDocument& doc) {
  if (doc.overflowed() || measureJson(doc) > kMaxFrameBytes) {
    JsonObject p = doc["payload"];
    p["status"] = "failed";
    p["results"].to<JsonArray>();
    p["error"] = "The result is too large for this device to send.";
  }
  return send(doc, true);
}

void Link::restartIfDue() {
  if (!_restart_command[0]) return;
  if (_outbox.holds(_restart_result) && (int32_t)(_host.millis() - _restart_at) < 0) return;
  if (_restart_updates) _host.update(_restart_command);
  else _host.restart(_restart_command);
  _restart_command[0] = 0;
}

bool Link::sendBrokerReport() {
  const uint32_t number = _host.brokersNumber();
  if (!_radio_id[0] || number == 0 || number == _brokers_number) return true;
  if (_brokers_number != 0 && _host.millis() - _brokers_at < kBrokerReportMs) return true;
  BrokerReport report;
  _brokers_number = _host.brokers(report);
  _brokers_at = _host.millis();
  JsonDocument doc(_host.jsonAllocator());
  JsonObject p = begin(doc, "observer.status");
  p["radioId"] = _radio_id;
  writeBrokerReport(p["brokers"].to<JsonArray>(), report);
  return send(doc);
}

JsonObject Link::begin(JsonDocument& doc, const char* type) {
  uint8_t bytes[16];
  char id[kUuidSize];
  _host.random(bytes, sizeof(bytes));
  formatUuid(bytes, id);
  doc["v"] = 1;
  doc["type"] = type;
  doc["id"] = id;
  doc["ts"] = _host.epochMillis();
  return doc["payload"].to<JsonObject>();
}

bool Link::send(JsonDocument& doc, bool keep) {
  const size_t length = measureJson(doc);
  // Out of memory or too large: dropping one message beats sending half of it.
  if (doc.overflowed() || length > kMaxFrameBytes) return true;
  serializeJson(doc, _out, kBufferBytes);
  if (keep && _outbox.add(doc["id"] | "", _out, length)) return !_connected || flushOutbox();
  if (!_connected) return true;
  return sendFrame(ws::Text, _out, length);
}

bool Link::sendEmpty(const char* type) {
  JsonDocument doc(_host.jsonAllocator());
  begin(doc, type);
  return send(doc);
}

bool Link::flushOutbox() {
  size_t length;
  while (const char* frame = _outbox.next(_host.millis(), length)) {
    if (!sendFrame(ws::Text, frame, length)) return false;
  }
  return true;
}

bool Link::sendFrame(ws::Opcode op, const char* data, size_t length) {
  uint8_t mask[4];
  _host.random(mask, sizeof(mask));
  return ws::writeFrame([this](const uint8_t* d, size_t n) { return _socket.write(d, n); }, op, data, length, mask);
}

void Link::sendClose(uint16_t code) {
  const char body[2] = {(char)(code >> 8), (char)(code & 0xFF)};
  sendFrame(ws::Close, body, sizeof(body));
}

}  // namespace atalaya
