#pragma once

#ifdef WITH_ATALAYA_EDGE

#include <atomic>
#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>
#include "AtalayaAir.h"
#include "AtalayaBrokers.h"
#include "AtalayaCommands.h"
#include "AtalayaLinkPolicy.h"
#include "AtalayaMessages.h"
#include "AtalayaSettings.h"
#include "AtalayaUpdate.h"

class CompanionObserver;
namespace atalaya { struct SlotOwners; }

// The Atalaya edge in the firmware: its settings, its console commands, and the task that holds the
// connection (AtalayaLink). See docs/atalaya_edge.md.
//
// Everything here is called from the loop task. The network task runs on core 0 and sees the
// settings and the radio only as copies under a lock: it never calls into the mesh, the radio or
// the preferences. What Atalaya wants done there (a console line, other MQTT brokers) it leaves for
// loop(). A device that never turned the edge on has no task and none of its buffers.
class AtalayaClient {
 public:
  class RadioSource : public atalaya::AirHost {
   public:
    // What this device is now. Called from loop().
    virtual void describeRadio(atalaya::RadioFacts& facts) = 0;
    virtual void readStats(atalaya::DeviceStats& stats) = 0;
    // Runs a console line as a remote admin's. `reply` holds atalaya::kLineSize + 3 bytes. False:
    // the console does not know it.
    virtual bool runLine(const char* line, char* reply) = 0;
    virtual void restartDevice() = 0;
    // See LinkHost::keepRepeaters().
    virtual void keepRepeaters() = 0;
    virtual CompanionObserver& observer() = 0;
  };

  // Loads the settings and starts the task if the edge is on. Call once the network was started.
  void begin(RadioSource& source);
  void loop();

  // Handles `get atalaya.*` and `set atalaya.*`. `local`: from USB, the app or the web client, the
  // only places that may change anything.
  bool handleCommand(const char* command, bool local, char* reply, size_t size);

  // For the mesh's events, and what the app does: see AtalayaAir. True: it was Atalaya's.
  bool onResponse(const uint8_t* key, const uint8_t* data, size_t size);
  bool onText(const uint8_t* key, const char* text);
  uint32_t loginOpen(const uint8_t* key) const;
  // A node was heard: one of the contacts or not.
  bool wantsNodes() const { return _runtime && _settings.nodes; }
  void onHeard(const atalaya::NodeFacts& node);

  // Closes the connection and waits until its memory is free. False: it took too long.
  bool pause();
  // `failed`: why the firmware update it was paused for did not happen.
  void resume(const char* failed);

 private:
  struct Runtime;
  void start();
  void set(const char* what, char* reply, size_t size);
  void get(const char* what, char* reply, size_t size);
  void describe();
  void lookForUpdate();
  void runStep();
  void applyBrokers(const atalaya::BrokerSet& want);
  void describeBrokers();
  bool loadSlotOwners(atalaya::SlotOwners& owners);
  bool saveSlotOwners(const atalaya::SlotOwners& owners);

  SemaphoreHandle_t _lock = nullptr;
  Runtime* _runtime = nullptr;
  RadioSource* _source = nullptr;
  uint32_t _described_at = 0;
  bool _no_memory = false;
  // Shared with the task, under _lock. The numbers rise with every change and can be read without it.
  atalaya::Settings _settings;
  atalaya::RadioFacts _radio;
  atalaya::LinkStatus _status;
  std::atomic<uint32_t> _settings_number{1};
  std::atomic<uint32_t> _radio_number{0};
  std::atomic<bool> _paused{false};
  std::atomic<bool> _busy{false};   // the task has, or is opening, a connection

  // One step for loop(), handed over by its state: whoever may write the rest sets the next one.
  // Asked and Working are loop()'s, the others the task's.
  enum StepState : uint8_t { Free, Asked, Working, Answered };
  std::atomic<uint8_t> _step_state{Free};
  atalaya::Step _step;
  atalaya::StepReply _step_reply;
  std::atomic<bool> _step_cancel{false};
  // In PSRAM, from start() on.
  struct Mesh;
  Mesh* _mesh = nullptr;

  // The command that asked for a restart, and the one that asked for the last (written in begin()).
  std::atomic<bool> _restart{false};
  std::atomic<bool> _restart_updates{false};   // with new firmware
  char _restart_command[atalaya::kUuidSize] = {0};
  char _last_restart[atalaya::kUuidSize] = {0};

  std::atomic<bool> _keep_repeaters{false};

  // Newer firmware, for loop() only: the task sees it in _radio.
  atalaya::UpdateFacts _update;
  atalaya::UpdateWatch _update_watch;

  // Brokers from the task, under _lock and only until loop() took them: they hold passwords.
  atalaya::BrokerSet* _want = nullptr;
  std::atomic<bool> _want_changed{false};
  // Where they went (-1: nowhere) and how they are doing. Written by loop(), the report under _lock.
  int8_t _broker_slot[atalaya::kMaxBrokers] = {0};
  atalaya::BrokerReport _brokers;
  std::atomic<uint32_t> _brokers_number{0};
  uint32_t _brokers_at = 0;
};

#endif  // WITH_ATALAYA_EDGE
