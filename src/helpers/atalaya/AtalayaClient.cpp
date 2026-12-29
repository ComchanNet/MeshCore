#ifdef WITH_ATALAYA_EDGE

#include "AtalayaClient.h"

#include <Arduino.h>
#include <Preferences.h>
#include <WiFi.h>
#include <esp_heap_caps.h>
#include <esp_random.h>
#include <lwip/sockets.h>
#include <new>
#include <sys/time.h>
#include "../CompanionObserver.h"
#include "../NetworkLink.h"
#include "../bridges/MQTTBridge.h"
#include "../esp32/TlsTrust.h"
#include "AtalayaBrokerSlots.h"
#include "AtalayaJsonMemory.h"
#include "AtalayaLink.h"

using namespace atalaya;

namespace {

const uint32_t kDescribeMs = 1000;
const uint32_t kStackBytes = 10 * 1024;
const uint32_t kConnectMs = 10000;       // also the limit of one blocked write
const uint32_t kHandshakeSecs = 12;
const uint32_t kPacketCountMs = 300000;  // how often packet counts alone are worth a message
const uint32_t kPauseMs = 30000;         // longer than a name lookup, a connection and a handshake

// In the ESP32's own store (NVS): each write survives a power cut or did not happen, and a factory
// reset erases it.
const char kStore[] = "atalaya";
const char kStoreUrl[] = "url";
const char kStoreKey[] = "key";
const char kStoreEnabled[] = "on";
const char kStoreSelf[] = "self";
const char kStoreNodes[] = "nodes";
const char kStoreSlots[] = "slots";      // SlotOwners
const char kStoreRestart[] = "restart";  // the command that asked for the last restart

struct Guard {
  explicit Guard(SemaphoreHandle_t lock) : _lock(lock) { xSemaphoreTake(_lock, portMAX_DELAY); }
  ~Guard() { xSemaphoreGive(_lock); }
  SemaphoreHandle_t _lock;
};

struct PsramJson : WipedMemory {
 protected:
  void* take(size_t size) override { return heap_caps_malloc_prefer(size, 2, MALLOC_CAP_SPIRAM, MALLOC_CAP_INTERNAL); }
  void give(void* block) override { heap_caps_free(block); }
};

class TlsClient : public TlsTrust::Client {
 public:
  void setLimits() { _timeout = kConnectMs; setHandshakeTimeout(kHandshakeSecs); }
  // The framework does not notice a peer that went away without a TLS goodbye.
  bool peerGone() {
    char c;
    return sslclient->socket < 0 || lwip_recv(sslclient->socket, &c, 1, MSG_PEEK | MSG_DONTWAIT) == 0;
  }
};

}  // namespace

// What loop() works with for Atalaya's other nodes. The queue is shared with the task, under _lock.
struct AtalayaClient::Mesh {
  static const uint8_t kHeard = 8;
  Air air;
  NodePage page;
  NodeFacts heard[kHeard];
  uint8_t heard_count = 0;
  std::atomic<bool> missed{false};
};

struct AtalayaClient::Runtime : LinkHost, Socket {
  AtalayaClient& c;
  TlsClient tls;
  PsramJson json;
  Link link;
  TaskHandle_t task = nullptr;

  Runtime(AtalayaClient& client, char* buffers)
      : c(client), link(*this, *this, buffers, buffers + Link::kBufferBytes, buffers + 2 * Link::kBufferBytes) {}

  static void run(void* self) {
    for (;;) static_cast<Runtime*>(self)->link.run();
  }

  // --- LinkHost
  uint32_t millis() override { return ::millis(); }
  int64_t epochMillis() override {
    struct timeval tv;
    gettimeofday(&tv, nullptr);
    return (int64_t)tv.tv_sec * 1000 + tv.tv_usec / 1000;
  }
  void random(uint8_t* out, size_t size) override { esp_fill_random(out, size); }
  void sleep(uint32_t ms) override { vTaskDelay(pdMS_TO_TICKS(ms)); }
  bool networkUp() override { return activeNetworkLink().isConnected(); }
  uint32_t settings(Settings& out) override { Guard g(c._lock); out = c._settings; return c._settings_number; }
  uint32_t settingsNumber() override { return c._settings_number; }
  uint32_t radio(RadioFacts& out) override { Guard g(c._lock); out = c._radio; return c._radio_number; }
  uint32_t radioNumber() override { return c._radio_number; }
  void report(const LinkStatus& status) override { Guard g(c._lock); c._status = status; }
  bool paused() override { return c._paused; }
  ArduinoJson::Allocator* jsonAllocator() override { return &json; }
  bool startStep(const Step& step) override {
    if (c._step_state != Free) return false;
    c._step = step;
    c._step_cancel = false;
    c._step_state = Asked;
    return true;
  }
  bool stepDone(StepReply& reply) override {
    if (c._step_state != Answered) return false;
    reply = c._step_reply;
    c._step_state = Free;
    return true;
  }
  void cancelStep() override { c._step_cancel = true; }
  bool nextHeard(NodeFacts& out) override {
    Guard g(c._lock);
    Mesh& m = *c._mesh;
    if (m.heard_count == 0) return false;
    out = m.heard[0];
    memmove(m.heard, m.heard + 1, --m.heard_count * sizeof(m.heard[0]));
    return true;
  }
  bool missedNodes() override { return c._mesh->missed.exchange(false); }
  void restart(const char* command_id) override {
    if (c._restart) return;
    strlcpy(c._restart_command, command_id, sizeof(c._restart_command));
    c._restart_updates = false;
    c._restart = true;
  }
  void update(const char* command_id) override {
    if (c._restart) return;
    strlcpy(c._restart_command, command_id, sizeof(c._restart_command));
    c._restart_updates = true;
    c._restart = true;
  }
  void lastRestart(char command_id[kUuidSize]) override { strcpy(command_id, c._last_restart); }
  void keepRepeaters() override { c._keep_repeaters = true; }
  void wantBrokers(JsonObjectConst observer) override {
    Guard g(c._lock);
    readBrokers(observer, *c._want);
    c._want_changed = true;
  }
  uint32_t brokers(BrokerReport& out) override { Guard g(c._lock); out = c._brokers; return c._brokers_number; }
  uint32_t brokersNumber() override { return c._brokers_number; }

  // --- Socket
  bool open(const Settings& s, char* error, size_t size) override {
    c._busy = true;                // before looking at _paused: pause() does it the other way round
    if (c._paused) return false;   // close() follows
    if (!tls.useBundle()) { strlcpy(error, "this build has no certificates", size); return false; }
    IPAddress address;
    if (!WiFi.hostByName(s.host, address)) { strlcpy(error, "could not find the server's address", size); return false; }
    tls.setLimits();
    if (tls.connect(address, s.port, s.host, nullptr, nullptr, nullptr)) return true;
    char detail[100] = "";
    const int code = tls.lastError(detail, sizeof(detail));
    if (code == -1) strlcpy(error, "the server did not answer", size);
    else if (code == MBEDTLS_ERR_X509_CERT_VERIFY_FAILED || code == MBEDTLS_ERR_X509_FATAL_ERROR)
      strlcpy(error, "the server's certificate could not be checked", size);
    else snprintf(error, size, "TLS error -0x%04x %s", (unsigned)-code, detail);
    return false;
  }
  int read(uint8_t* out, size_t size) override {
    const int waiting = tls.available();
    if (waiting < 0) return -1;
    if (waiting == 0) return tls.peerGone() ? -1 : 0;
    return tls.read(out, size);
  }
  bool write(const uint8_t* data, size_t size) override {
    while (size) {
      const size_t n = tls.write(data, size);
      if (n == 0) return false;
      data += n;
      size -= n;
    }
    return true;
  }
  void close() override {
    tls.stop();
    c._busy = false;
  }
};

void AtalayaClient::begin(RadioSource& source) {
  if (_lock) return;
  _lock = xSemaphoreCreateMutex();
  if (!_lock) return;
  _source = &source;
  Preferences store;
  if (store.begin(kStore, true)) {
    char url[sizeof(_settings.host) + sizeof(_settings.path) + 16] = "";
    if (store.isKey(kStoreUrl) && store.getString(kStoreUrl, url, sizeof(url))) parseUrl(url, _settings);
    if (store.isKey(kStoreKey)) store.getString(kStoreKey, _settings.key, sizeof(_settings.key));
    if (!validKey(_settings.key)) _settings.key[0] = 0;
    _settings.enabled = store.getBool(kStoreEnabled, false);
    const uint8_t self = store.getUChar(kStoreSelf, (uint8_t)SelfAccess::Full);
    if (self <= (uint8_t)SelfAccess::Full) _settings.self = (SelfAccess)self;
    _settings.nodes = store.getBool(kStoreNodes, true);
    if (store.isKey(kStoreRestart)) store.getString(kStoreRestart, _last_restart, sizeof(_last_restart));
    store.end();
  }
  if (_settings.enabled) start();
}

void AtalayaClient::start() {
  if (_runtime) return;
  TlsTrust::installAllocatorOnce();
  TlsTrust::allowLongHandshakes();
  // PSRAM only: three buffers this size would starve a board without it.
  char* buffers = (char*)heap_caps_malloc(3 * Link::kBufferBytes, MALLOC_CAP_SPIRAM);
  _want = (BrokerSet*)heap_caps_calloc(1, sizeof(BrokerSet), MALLOC_CAP_SPIRAM);
  void* mesh = heap_caps_malloc(sizeof(Mesh), MALLOC_CAP_SPIRAM);
  _mesh = mesh ? new (mesh) Mesh : nullptr;
  Runtime* runtime = buffers && _want && _mesh ? new (std::nothrow) Runtime(*this, buffers) : nullptr;
  // The stack is internal RAM: one in PSRAM resets some boards (see MQTTBridge::begin).
  if (!runtime || xTaskCreatePinnedToCore(Runtime::run, "Atalaya", kStackBytes, runtime, 1, &runtime->task, 0) != pdPASS) {
    delete runtime;
    heap_caps_free(buffers);
    heap_caps_free(_want);
    heap_caps_free(_mesh);
    _want = nullptr;
    _mesh = nullptr;
    _no_memory = true;
    return;
  }
  _no_memory = false;
  _runtime = runtime;
}

void AtalayaClient::loop() {
  if (!_runtime) return;
  if (_step_state == Asked || _step_state == Working) runStep();
  if (_keep_repeaters.exchange(false)) {
    _source->keepRepeaters();
    describe();   // so that Atalaya shows it at once
  }
  if (_want_changed) {
    BrokerSet* want = new (std::nothrow) BrokerSet;   // too large for this task's stack
    if (want) {
      {
        Guard g(_lock);
        *want = *_want;
        memset(_want, 0, sizeof(*_want));
        _want_changed = false;
      }
      applyBrokers(*want);
      memset(want, 0, sizeof(*want));
      delete want;
    }
  }
  if (_restart) {
    Preferences store;
    if (store.begin(kStore, false)) store.putString(kStoreRestart, _restart_command);
    store.end();
    if (_restart_updates) {
      _update.failed[0] = 0;
      _source->observer().startUpdate();   // soon: pause() follows, and resume() if it fails
    } else {
      _source->restartDevice();   // does not return
    }
    _restart = false;
  }
  if (_radio_number != 0 && millis() - _described_at < kDescribeMs) return;
  _described_at = millis();
  lookForUpdate();
  describe();
  describeBrokers();
}

void AtalayaClient::describe() {
  RadioFacts now;
  _source->describeRadio(now);
  now.max_brokers = CompanionObserver::maxBrokers();
  now.update = _update;
  // Only this task writes _radio, so it can read it without the lock.
  if (_radio_number != 0 && now == _radio) return;
  Guard g(_lock);
  _radio = now;
  _radio_number++;
}

void AtalayaClient::lookForUpdate() {
  CompanionObserver& observer = _source->observer();
  _update.able = CompanionObserver::canUpdate();
  if (!_update.able || observer.isDeferredOtaUpdatePending()) return;
  { Guard g(_lock); if (_status.state != LinkState::Online) return; }
  if (!_update_watch.due(millis(), observer.updateChannel())) return;
  char reply[161] = "";
  observer.checkForUpdate(reply);   // answers at once: the check runs in a task of its own
  struct timeval tv;
  gettimeofday(&tv, nullptr);
  _update_watch.took(reply, millis(), (int64_t)tv.tv_sec * 1000 + tv.tv_usec / 1000, _update);
}

void AtalayaClient::runStep() {
  if (_step_state == Working) {   // over the air, for seconds
    if (_step_cancel) _mesh->air.cancel(millis());
    else if (!_mesh->air.loop(*_source, millis(), _step_reply)) return;
    _step_state = Answered;
    return;
  }
  _step_reply = StepReply();
  switch (_step.kind) {
    case Step::Line:
      _step_reply.known = _source->runLine(_step.line, _step_reply.text);
      if (strncmp(_step.line, "ota ", 4) == 0) _update_watch.soon(millis());
      break;
    case Step::Status: _source->readStats(_step_reply.stats); break;
    case Step::Nodes:
      _source->airNodes(_step.from, _mesh->page);
      _step_reply.page = &_mesh->page;
      break;
    case Step::Reach:
    case Step::RouteTo: {
      const bool reach = _step.kind == Step::Reach;
      _step_reply.known = _source->airContact(_step.key, reach, _step.set_route ? &_step.route : nullptr, _step_reply.route);
      if (!_step_reply.known) _step_reply.outcome = StepReply::NoContact;
      break;
    }
    default:
      _mesh->air.start(_step);
      wipeMemory(_step.line, sizeof(_step.line));
      _step_state = Working;
      return;
  }
  wipeMemory(_step.line, sizeof(_step.line));
  _step_state = Answered;
}

bool AtalayaClient::onResponse(const uint8_t* key, const uint8_t* data, size_t size) {
  return _runtime && _mesh->air.onResponse(*_source, key, data, size, millis());
}

bool AtalayaClient::onText(const uint8_t* key, const char* text) {
  return _runtime && _mesh->air.onText(key, text, millis());
}

uint32_t AtalayaClient::loginOpen(const uint8_t* key) const {
  return _runtime ? _mesh->air.loginOpen(key, millis()) : 0;
}

// While the edge is offline, or when they come too fast, the whole list is reported later instead.
void AtalayaClient::onHeard(const NodeFacts& node) {
  if (!wantsNodes()) return;
  Guard g(_lock);
  Mesh& m = *_mesh;
  for (int i = 0; i < m.heard_count; i++) if (memcmp(m.heard[i].key, node.key, sizeof(node.key)) == 0) { m.heard[i] = node; return; }
  if (_status.state != LinkState::Online || m.heard_count == Mesh::kHeard) m.missed = true;
  else m.heard[m.heard_count++] = node;
}

bool AtalayaClient::loadSlotOwners(SlotOwners& owners) {
  memset(&owners, 0, sizeof(owners));
  Preferences store;
  if (!store.begin(kStore, true)) return false;   // nothing was ever stored
  const bool read = store.isKey(kStoreSlots) && store.getBytes(kStoreSlots, &owners, sizeof(owners)) == sizeof(owners);
  store.end();
  if (!read) memset(&owners, 0, sizeof(owners));
  for (SlotOwners::Slot& s : owners.slot) s.broker[sizeof(s.broker) - 1] = 0;
  return read;
}

bool AtalayaClient::saveSlotOwners(const SlotOwners& owners) {
  Preferences store;
  const bool saved = store.begin(kStore, false) && store.putBytes(kStoreSlots, &owners, sizeof(owners)) == sizeof(owners);
  store.end();
  return saved;
}

// Puts the brokers into the device's MQTT slots, and takes those out that are no longer wanted.
void AtalayaClient::applyBrokers(const BrokerSet& want) {
  CompanionObserver& observer = _source->observer();
  SlotOwners before, owners;
  loadSlotOwners(before);
  owners = before;
  BrokerPlan plan;
  bool saved = false;
  MQTTPrefs* next = new (std::nothrow) MQTTPrefs(*observer.prefs());
  if (next) {
    planBrokers(want, RUNTIME_MQTT_SLOTS, CompanionObserver::maxBrokers(), *next, owners, plan);
    const bool owners_changed = memcmp(&owners, &before, sizeof(owners)) != 0;
    if (!plan.changed) {
      saved = !owners_changed || saveSlotOwners(owners);
    } else {
      // A power cut between the two writes must not leave a slot that nobody clears again: a slot to
      // be emptied stays Atalaya's until it is empty. One that is noted but not filled is harmless.
      SlotOwners both = owners;
      for (int i = 0; i < MQTT_PREFS_SLOT_COUNT; i++) if (!both.slot[i].broker[0]) both.slot[i] = before.slot[i];
      saved = saveSlotOwners(both) && observer.replacePrefs(*next, plan.changed);
      if (!saved) saveSlotOwners(before);
      else if (memcmp(&both, &owners, sizeof(owners)) != 0) saveSlotOwners(owners);
    }
    memset((void*)next, 0, sizeof(*next));
    delete next;
  }
  Guard g(_lock);
  _brokers = BrokerReport();
  _brokers.count = want.count;
  for (int b = 0; b < want.count; b++) {
    BrokerReport::Entry& e = _brokers.entry[b];
    strcpy(e.id, want.broker[b].id);
    e.published = 0;
    const char* error = !saved ? "This device could not save its MQTT settings." : plan.error[b];
    e.state = error ? BrokerReport::Error : BrokerReport::Connecting;
    strlcpy(e.error, error ? error : "", sizeof(e.error));
    _broker_slot[b] = error ? -1 : plan.slot[b];
  }
  _brokers_number++;
  _brokers_at = millis();
}

void AtalayaClient::describeBrokers() {
  if (_brokers.count == 0) return;
  BrokerReport now = _brokers;   // only this task writes it
  for (int b = 0; b < now.count; b++) {
    MQTTBridge::SlotLink link;
    if (_broker_slot[b] < 0) continue;
    BrokerReport::Entry& e = now.entry[b];
    const bool known = MQTTBridge::getSlotLink(_broker_slot[b], &link);
    e.state = !known ? BrokerReport::Connecting : link.connected ? BrokerReport::Connected
            : link.failed ? BrokerReport::Error : BrokerReport::Connecting;
    copyText(e.error, sizeof(e.error), e.state == BrokerReport::Error ? link.error : "");
    e.published = known ? link.packets : 0;
  }
  if (now.sameStates(_brokers) && (now.sameCounts(_brokers) || millis() - _brokers_at < kPacketCountMs)) return;
  Guard g(_lock);
  _brokers = now;
  _brokers_number++;
  _brokers_at = millis();
}

bool AtalayaClient::pause() {
  _paused = true;
  const uint32_t start = millis();
  while (_busy) {
    if (millis() - start > kPauseMs) return false;
    delay(20);
  }
  return true;
}

void AtalayaClient::resume(const char* failed) {
  if (strncmp(failed, "OK", 2) == 0) _update_watch.soon(millis());   // up to date after all
  else copyText(_update.failed, sizeof(_update.failed), withoutErr(failed));
  if (_runtime) describe();   // before it connects again
  _paused = false;
}

bool AtalayaClient::handleCommand(const char* command, bool local, char* reply, size_t size) {
  const bool setting = strncmp(command, "set atalaya.", 12) == 0;
  if (!setting && strncmp(command, "get atalaya.", 12) != 0) return false;
  if (!_lock) {
    strlcpy(reply, "Error: not started", size);
  } else if (setting && !local) {
    strlcpy(reply, "Error: only from USB, the app or the web client", size);
  } else {
    // The value without what a terminal leaves at its end.
    char what[200];
    strlcpy(what, command + 12, sizeof(what));
    for (size_t n = strlen(what); n && (what[n - 1] == ' ' || what[n - 1] == '\r' || what[n - 1] == '\n');) what[--n] = 0;
    if (setting) set(what, reply, size);
    else get(what, reply, size);
    memset(what, 0, sizeof(what));
  }
  return true;
}

void AtalayaClient::set(const char* what, char* reply, size_t size) {
  Settings next = _settings;   // only this task writes it
  Preferences store;
  bool saved = false;
  if (strncmp(what, "url ", 4) == 0) {
    if (!parseUrl(what + 4, next)) {
      strlcpy(reply, "Error: use wss://host or https://host", size);
      return;
    }
    char url[sizeof(next.host) + sizeof(next.path) + 16];
    formatUrl(next, url, sizeof(url));
    saved = store.begin(kStore, false) && store.putString(kStoreUrl, url) == strlen(url);
  } else if (strncmp(what, "key ", 4) == 0) {
    if (!validKey(what + 4)) {
      strlcpy(reply, "Error: that is not an Atalaya edge key", size);
      return;
    }
    strcpy(next.key, what + 4);
    saved = store.begin(kStore, false) && store.putString(kStoreKey, next.key) == strlen(next.key);
  } else if (strcmp(what, "enabled on") == 0 || strcmp(what, "enabled off") == 0) {
    next.enabled = strcmp(what, "enabled on") == 0;
    saved = store.begin(kStore, false) && store.putBool(kStoreEnabled, next.enabled) == 1;
  } else if (strncmp(what, "self ", 5) == 0 && parseSelfAccess(what + 5, next.self)) {
    saved = store.begin(kStore, false) && store.putUChar(kStoreSelf, (uint8_t)next.self) == 1;
  } else if (strcmp(what, "nodes on") == 0 || strcmp(what, "nodes off") == 0) {
    next.nodes = strcmp(what, "nodes on") == 0;
    saved = store.begin(kStore, false) && store.putBool(kStoreNodes, next.nodes) == 1;
  } else {
    strlcpy(reply, "Error: set atalaya.url, .key, .enabled on|off, .self full|read|off or .nodes on|off", size);
    return;
  }
  store.end();
  if (!saved) {
    strlcpy(reply, "Error: could not save", size);
    return;
  }
  {
    Guard g(_lock);
    _settings = next;
    _settings_number++;   // the task drops its connection and tries the new settings at once
  }
  if (!next.enabled || next.self != SelfAccess::Full) {   // its brokers go; the owner's stay
    BrokerSet* none = new (std::nothrow) BrokerSet();
    if (none) applyBrokers(*none);
    delete none;
  }
  if (next.enabled) start();
  if (_no_memory && next.enabled) strlcpy(reply, "Error: saved, but this board has no memory for it", size);
  else if (next.enabled && !next.hasUrl()) strlcpy(reply, "OK, atalaya.url is still missing", size);
  else if (next.enabled && !next.hasKey()) strlcpy(reply, "OK, atalaya.key is still missing", size);
  else strlcpy(reply, "OK", size);
}

void AtalayaClient::get(const char* what, char* reply, size_t size) {
  strlcpy(reply, "> ", size);
  char* out = reply + 2;
  size -= 2;
  if (strcmp(what, "status") == 0) {
    LinkStatus status;
    { Guard g(_lock); status = _status; }
    if (_no_memory) strlcpy(status.error, "this board has no memory for it", sizeof(status.error));
    formatLinkStatus(status, _settings.host, millis(), out, size);
  } else if (strcmp(what, "url") == 0) {
    if (_settings.hasUrl()) formatUrl(_settings, out, size);
    else strlcpy(out, "not set", size);
  } else if (strcmp(what, "key") == 0) {
    if (_settings.hasKey()) formatKey(_settings, out, size);
    else strlcpy(out, "not set", size);
  } else if (strcmp(what, "enabled") == 0) {
    strlcpy(out, _settings.enabled ? "on" : "off", size);
  } else if (strcmp(what, "self") == 0) {
    strlcpy(out, kSelfAccess[(uint8_t)_settings.self], size);
  } else if (strcmp(what, "nodes") == 0) {
    strlcpy(out, _settings.nodes ? "on" : "off", size);
  } else {
    strlcpy(reply, "Error: get atalaya.status, .url, .key, .enabled, .self or .nodes", size + 2);
  }
}

#endif  // WITH_ATALAYA_EDGE
