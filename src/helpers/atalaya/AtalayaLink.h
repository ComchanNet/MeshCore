#pragma once

#include <stdint.h>
#include "AtalayaBrokers.h"
#include "AtalayaCommands.h"
#include "AtalayaLinkPolicy.h"
#include "AtalayaMessages.h"
#include "AtalayaOutbox.h"
#include "AtalayaSettings.h"
#include "AtalayaSteps.h"
#include "AtalayaWebSocket.h"

// The edge's connection to Atalaya: one at a time, from the upgrade request to the close, and the
// wait before the next. It knows no Arduino, so the same code runs in the firmware's network task
// (AtalayaClient) and as a program on a computer (tools/atalaya_device), which the tests use.
namespace atalaya {

class Socket {
 public:
  virtual ~Socket() {}
  // Blocks, within the socket's own time limits. On failure it says why in `error`.
  virtual bool open(const Settings& s, char* error, size_t size) = 0;
  // Bytes read, 0 when there are none now, negative when the connection is gone.
  virtual int read(uint8_t* out, size_t size) = 0;
  virtual bool write(const uint8_t* data, size_t size) = 0;
  virtual void close() = 0;
};

class LinkHost : public StepRunner {
 public:
  virtual ~LinkHost() {}
  virtual uint32_t millis() = 0;
  virtual int64_t epochMillis() = 0;   // 0 while the clock is not set
  virtual void random(uint8_t* out, size_t size) = 0;
  virtual void sleep(uint32_t ms) = 0;
  virtual bool networkUp() = 0;
  // Copies the settings and returns their number, which changes with every change to them.
  virtual uint32_t settings(Settings& out) = 0;
  virtual uint32_t settingsNumber() = 0;
  // The same for the radio. 0: not known yet.
  virtual uint32_t radio(RadioFacts& out) = 0;
  virtual uint32_t radioNumber() = 0;
  virtual void report(const LinkStatus& status) = 0;
  // True while the edge must stay off the network, for a firmware update.
  virtual bool paused() = 0;
  virtual ArduinoJson::Allocator* jsonAllocator() = 0;
  // The device restarts soon after this. `command_id`: the command that asked for it, which
  // lastRestart() still knows afterwards (empty: none), so that it is not done a second time.
  virtual void restart(const char* command_id) = 0;
  // The same with new firmware, which it fetches first. When that fails, it goes on without a
  // restart, and RadioFacts say why.
  virtual void update(const char* command_id) = 0;
  virtual void lastRestart(char command_id[kUuidSize]) = 0;
  // The radio is to add only repeaters to its contacts by itself, and to replace the oldest contact
  // when the list is full. Contacts it has stay.
  virtual void keepRepeaters() = 0;
  // The MQTT brokers this device is to publish to, a radioObserverSchema. Null: none.
  virtual void wantBrokers(JsonObjectConst observer) = 0;
  // How they are doing, with a number that changes when it does. 0: nothing to report.
  virtual uint32_t brokers(BrokerReport& out) = 0;
  virtual uint32_t brokersNumber() = 0;
  // The next node that was heard. False: none.
  virtual bool nextHeard(NodeFacts& out) = 0;
  // True once after some were heard that nextHeard() does not have.
  virtual bool missedNodes() = 0;
};

class Link {
 public:
  static const size_t kBufferBytes = kMaxFrameBytes + 1;   // with the end of the text

  // Three buffers of kBufferBytes, which outlive the link.
  Link(LinkHost& host, Socket& socket, char* in, char* out, char* outbox);

  // One round: a connection and the wait after it, or a second of waiting for what is missing.
  void run();

 private:
  void connection();
  int upgrade();
  void online();
  // False: the connection is to end.
  bool handle(char* text, size_t length);
  bool onSync(JsonObjectConst payload);
  bool onRadioTest(JsonObjectConst payload);
  bool onCommand(JsonObjectConst payload);
  bool sendResult(JsonDocument& doc);
  bool runCommands();
  bool reportNodes();
  bool sendBrokerReport();
  void restartIfDue();
  bool sendRadioStatus();
  // Sends `doc`, whose envelope begin() wrote. `keep`: until the server confirms it.
  JsonObject begin(JsonDocument& doc, const char* type);
  bool send(JsonDocument& doc, bool keep = false);
  bool sendEmpty(const char* type);
  bool sendFrame(ws::Opcode op, const char* data, size_t length);
  void sendClose(uint16_t code);
  bool flushOutbox();
  bool interrupted();
  void wait(uint32_t ms, uint32_t number);
  void setState(LinkState state, const char* error = nullptr);
  uint32_t random32();

  LinkHost& _host;
  Socket& _socket;
  char* _in;
  char* _out;
  ws::FrameReader _reader;
  Outbox _outbox;
  Backoff _backoff;
  Heartbeat _heartbeat;
  LinkStatus _status;
  Settings _settings;
  uint32_t _settings_number = 0;
  RadioFacts _radio;
  uint32_t _radio_number = 0;
  char _radio_id[kUuidSize];      // what Atalaya calls this radio, empty while it does not use it
  uint8_t _wanted_hash_size = 0;
  bool _report_nodes = false;     // Atalaya wants to know what this radio hears
  bool _connected = false;        // frames can be sent
  bool _contacts_set = false;     // keepRepeaters() was asked for on this connection
  Commands _commands;
  // A restart Atalaya asked for: once the server has the result, or a little later.
  char _restart_command[kUuidSize];
  char _restart_result[kUuidSize];
  uint32_t _restart_at = 0;
  bool _restart_updates = false;
  uint32_t _brokers_number = 0;   // of the last report
  uint32_t _brokers_at = 0;
  bool _welcomed = false;
  Ending _ending;
};

}  // namespace atalaya
