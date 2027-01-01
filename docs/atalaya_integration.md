# Adding the Atalaya edge to your firmware

This guide is for firmware developers who want their devices to connect to an [Atalaya](https://github.com/ComchanNet/atalaya-ce)
server by themselves. It follows how the edge was built into the companion observer firmware. What the edge does for its
owner is in [Atalaya edge](atalaya_edge.md).

With it, a device logs in with an edge key, shows up in Atalaya with its own radio, and can be managed there: settings,
console, status and restart. It can also reach other repeaters over LoRa, take MQTT brokers and update its firmware. Each
of these three is optional.

## Which way fits your firmware

| Your firmware | What to do | State |
|---|---|---|
| A fork of the observer firmware, on an ESP32 with PSRAM | [Take the commits](#a-fork-of-the-observer-firmware) and turn it on for your board | Runs on the Heltec V4 |
| Another MeshCore companion on an ESP32 with PSRAM, without MQTT | [Steps 1 to 7](#step-1-copy-the-files) and [the changes for firmware without MQTT](#without-the-mqtt-observer) | Builds for the Heltec V4 Wi-Fi companion. Not tried on a device |
| A MeshCore repeater, room server or sensor | The same, for the device itself only: these cannot log in to other nodes as a companion does. Atalaya would show it as a companion, with a companion's settings | Not tried |
| Another chip or operating system, in C++17 | [Your own host around `Link`](#on-another-platform) | Runs as a program on Linux |
| Another language | [The protocol](#the-protocol) | Atalaya's edge for computers is written in TypeScript |

Atalaya knows only MeshCore as a radio technology. For another one, its server has to change first.

You need:

- **An Atalaya server that speaks protocol 7**, which is 27.01.01 or newer. An older one closes the connection, and the
  device says `version refused`.
- **PSRAM.** The edge takes about 120 KB of it, and 10 KB of internal RAM for its task's stack, plus what TLS needs.
  Without PSRAM, `AtalayaClient` says so and does not start.
- **A network, and the right time.** Without the time no certificate can be checked.
- **A hardware random number generator**, for WebSocket masks and message ids.
- **ArduinoJson 7.** The firmware uses 7.4.3 and builds with `platformio/espressif32@6.11.0`.

The code has MeshCore's MIT license. Keep the notice from `license.txt`.

## How it works

Two tasks share the work, and neither waits for the other.

```text
loop task (core 1)                               "Atalaya" task (core 0)
the mesh, radio, console and preferences         TLS, WebSocket, JSON and the queue of commands

AtalayaClient::loop()   <------ one Step ------  Link::run()
                        ------- StepReply ---->
                        -- copies of the settings, the radio's facts and heard nodes -->
```

The network task never calls the mesh, the radio or the preferences. When Atalaya wants something done there, the task
leaves one `Step` for the loop task and goes on answering the server until the reply is there.

| Part, in `src/helpers/atalaya/` | What it does | Knows Arduino |
|---|---|---|
| `AtalayaLink` | The connection: login, heartbeat, retries, messages | No |
| `AtalayaCommands`, `AtalayaNodeOperation` | Run the server's commands, a step at a time | No |
| `AtalayaAir` | One thing at a time over LoRa, beside what the phone app does | No |
| `AtalayaSelfPolicy` | Which console lines Atalaya may run | No |
| `AtalayaBrokers`, `AtalayaBrokerSlots` | MQTT brokers, and the observer's slots they go into | No |
| `AtalayaClient` | The ESP32 part: the task, TLS, settings in NVS, console commands | Yes |

`AtalayaClient` works on a `RadioSource`, which your mesh class implements. In the observer firmware that is `MyMesh` in
`examples/companion_radio/`. Search it for `WITH_ATALAYA_EDGE` to see every place that changed.

## A fork of the observer firmware

The commits up to `04a9e355` have everything but this fork's own releases. On the observer project's
`observer-firmware-dev` branch of December 31, 2026 (`0b967bb7`) only `platformio.ini` conflicts: keep both test
environments, then `git cherry-pick --continue`. On its older `observer-firmware` branch more conflicts, so update first.

```bash
git remote add comchannet https://github.com/ComchanNet/MeshCore.git
git fetch comchannet atalaya-edge
git cherry-pick 28a57bb2..04a9e355
```

Then add two lines to your board's companion observer environment, as in `variants/heltec_v4/platformio.ini`:

```ini
build_flags =
  -D WITH_ATALAYA_EDGE=1
build_src_filter =
  +<helpers/atalaya/*.cpp>
```

A new device then publishes to the observer's two default brokers. So that it publishes nowhere until its owner chooses
one, add these as well:

```ini
  -D MQTT_DEFAULT_SLOT1_PRESET='"none"'
  -D MQTT_DEFAULT_SLOT2_PRESET='"none"'
```

Its environment must embed the certificates already (`board_build.embed_files`), as those of the observer do. Go on with
[Decide what Atalaya may run](#step-6-decide-what-atalaya-may-run) and [Testing](#testing).

## Step 1: Copy the files

- `src/helpers/atalaya/`
- `src/helpers/esp32/TlsTrust.h`
- `src/helpers/UTF8Helpers.h`, if yours lacks it
- `scripts/generate_cert_bundle.py`, which makes the list of certificate authorities. It downloads them while building.

Try to leave everything but `AtalayaClient` and `AtalayaSelfPolicy.h` as it is. You can then take later fixes by copying
the files again, and the tests in `test/test_atalaya_*` still cover what you ship.

## Step 2: Set up the build

```ini
[env:your_board_companion_wifi]
extra_scripts =
  ${esp32_base.extra_scripts}
  pre:scripts/generate_cert_bundle.py
board_ssl_cert_source = adafruit-full
board_build.embed_files = src/certs/x509_crt_bundle.bin
build_flags =
  -D CONFIG_MBEDTLS_CERTIFICATE_BUNDLE=y
  -D WITH_ATALAYA_EDGE=1
build_src_filter =
  +<helpers/esp32/*.cpp>
  +<helpers/atalaya/*.cpp>
lib_deps =
  bblanchon/ArduinoJson @ 7.4.3
```

Add these to what your environment has. The board needs `BOARD_HAS_PSRAM`.

## Step 3: Network, time and TLS

- **Time.** The edge waits until the system clock is set, so start NTP. The observer does so for MQTT. Without it, one
  line after `WiFi.begin()` is enough: `configTime(0, 0, "pool.ntp.org");`
- **One certificate bundle.** The Arduino core keeps it in a single global, and loading it again frees what another
  connection may be reading. Other TLS clients that run at the same time must go through `TlsTrust` too: call
  `TlsTrust::ensureBundle()` in place of `setCACertBundle()`, or derive from `TlsTrust::Client`.
- **Watchdog.** Checking certificates can keep core 0 busy for more than the 5 seconds the watchdog allows. The client
  calls `TlsTrust::allowLongHandshakes()`, which raises that to 30 seconds for the whole firmware.

## Step 4: Implement `RadioSource`

```cpp
#ifdef WITH_ATALAYA_EDGE
#include <helpers/atalaya/AtalayaClient.h>
#endif

class MyMesh : public BaseChatMesh
#ifdef WITH_ATALAYA_EDGE
  , public AtalayaClient::RadioSource
#endif
{
  // ...
#ifdef WITH_ATALAYA_EDGE
  AtalayaClient _atalaya;
#endif
};
```

All of these are called from the loop task and must return quickly.

**The device itself**

| Method | What it does | Mind |
|---|---|---|
| `describeRadio` | Fills in key, name, firmware, board, radio settings, contact policy | Called every second. A change is sent to the server at once. Use `atalaya::copyText()` for text: a broken character or a control character would make the server end the connection |
| `readStats` | The numbers of a status request | |
| `runLine` | Runs one console line, writes at most `atalaya::kLineSize + 3` bytes, returns false for an unknown one | Run it as a **remote** admin: see below |
| `restartDevice` | Saves what is unsaved and restarts | Does not return |
| `keepRepeaters` | Sets the contact list to add only repeaters, and to replace the oldest when full | Atalaya asks for it on each connection. Leave it empty and Atalaya shows the device's own choice |
| `observer` | The MQTT observer, for brokers and updates | Only with MQTT |

`runLine` decides what Atalaya gets to see. MeshCore's console takes a timestamp of 0 as "from USB" and then shows
passwords. So never pass 0, and mark the line as not local:

```cpp
bool MyMesh::runLine(const char* line, char* reply) {
  const uint32_t now = getRTCClock()->getCurrentTime();
  return handleCommand(line, now ? now : 1, reply, false);
}
```

**Other nodes over LoRa** (`AirHost`)

| Method | What it does |
|---|---|
| `airLogin`, `airLine`, `airRequest` | Send a login, a console line or a request to a contact, and give MeshCore's estimate of the reply time |
| `airContact` | Finds a contact, adds it as a repeater if asked, sets its route, tells the route it has |
| `airNodes` | The contacts, a page at a time |
| `appLoginOpen`, `appRequestOpen` | Whether your phone app waits for a reply that must not be taken from it |

In `MyMesh.cpp` these are a few lines each around `sendLogin()`, `sendCommandData()`, `sendRequest()` and
`lookupContactByPubKey()`, and can be copied for any firmware built on `BaseChatMesh`. If the app can choose a scope for
what it sends, put the device's own one in place for Atalaya's messages, as `OwnScope` does there.

Firmware that cannot do this returns false from them all, leaves `airNodes` with `page.count = 0` and `page.next = 0`, and
makes `false` the default of `nodes` in both `Settings` and `AtalayaClient::begin()`. The server then sends it no
commands for other nodes.

## Step 5: Connect the hooks

| Where | What to add |
|---|---|
| End of `begin()`, once the network is started | `_atalaya.begin(*this);` |
| `loop()` | `_atalaya.loop();` |
| First line of `onContactResponse()` | `if (_atalaya.onResponse(contact.id.pub_key, data, len)) return;` |
| First line of `onCommandDataRecv()` | `if (_atalaya.onText(from.id.pub_key, text)) return;` |
| `onDiscoveredContact()` | When `_atalaya.wantsNodes()`, fill in an `atalaya::NodeFacts` and call `_atalaya.onHeard(node)` |
| The console | `if (!handled) handled = _atalaya.handleCommand(command, local, reply, size);` |

The two reply hooks come before the app's own handling. They return true only for replies to Atalaya, so the app misses
nothing of its own.

`local` must be true only for USB, the app and the device's own web page. The edge's settings can be changed from there
and nowhere else, so that nobody who can manage the device over the mesh, or through Atalaya, can move it to another server.

**Two logins to one repeater.** A login's reply does not say whom it is for. When the app wants to log in to a node that
Atalaya is logging in to, `_atalaya.loginOpen(key)` gives the milliseconds to wait. The observer firmware keeps the app's
login, tells the app the longer time, and sends it afterwards: see `sendHeldLogin()`. Without a phone app, return false
from `appLoginOpen` and `appRequestOpen` and leave this out.

## Step 6: Decide what Atalaya may run

`lineRule()` in `AtalayaSelfPolicy.h` refuses lines that would cut the device off, change the edge itself or hold up the
radio: `poweroff`, `set atalaya.*`, `ota update`, `ping` and a few more. **Go through your own console commands and add
those that do the same.** Anything not refused there can be run from Atalaya by the edge's owner.

`readsOnly()` lists what is allowed under `set atalaya.self read`. Add your commands that only read.

Atalaya reads settings with the companion console's own commands (`get radio`, `get tx`, `get name`, `gps` and so on). It
marks one as unsupported when the reply is `Unknown command` or starts with `Error: unsupported`, and leaves it out of the
page. For settings and versions to be understood:

- Answer as MeshCore does: `> value` to a `get`, `OK` to a `set`, `Error: ...` when it fails.
- Put MeshCore's version number first in your version, such as `v1.19.0-yourname.3`. Atalaya takes the first version
  number it finds and decides by it which settings the firmware has.

## Step 7: Restarts and firmware updates

**Restarts.** The server sends a command again when it never got the result, also after a restart. `AtalayaClient` saves
the command's id in NVS before it calls `restartDevice()` and refuses to run that one again. Keep this if you change the
client: without it, one lost message restarts the device over and over.

**Your own updates.** A download needs the memory and the network for itself. Before it, call `_atalaya.pause()`, which
waits up to 30 seconds for the connection to close. If it returns false, do not write the flash. If the update fails, call
`_atalaya.resume("ERR: why")`. The reason is shown in Atalaya. A successful update restarts the device, so nothing follows.

**"Update now" in Atalaya** needs firmware that finds its own updates. The client uses the observer's `ota check` and `ota
update`, and `lookForUpdate()` is the place to connect another way. Fill in `atalaya::UpdateFacts`: `able`, the newer
`version`, and `cable` if it cannot be installed over the network. Send your devices to your own releases, not to those of
the firmware you started from.

## Without the MQTT observer

As it is, `AtalayaClient` needs `CompanionObserver` and `MQTTBridge`. These changes take them out. Settings, console,
status, restarts and other nodes keep working, and the server offers neither brokers nor updates:

1. In `AtalayaClient.h`, remove `observer()` from `RadioSource`.
2. In `AtalayaClient.cpp`, remove the includes of `CompanionObserver.h`, `NetworkLink.h`, `MQTTBridge.h` and
   `AtalayaBrokerSlots.h`.
3. In `networkUp()`, return `WiFi.isConnected()`.
4. In `describe()`, remove the line that sets `max_brokers`. It stays 0.
5. In `loop()`, remove the call of `startUpdate()`.
6. Remove `loadSlotOwners()` and `saveSlotOwners()`, and empty three functions:

```cpp
void AtalayaClient::lookForUpdate() {}   // _update.able stays false
void AtalayaClient::applyBrokers(const BrokerSet&) {}
void AtalayaClient::describeBrokers() {}
```

If your firmware has MQTT of its own, keep `max_brokers` and write `applyBrokers()` and `describeBrokers()` for it instead.
Use only free connections, never change one the owner set up, and remember which ones are Atalaya's.

## On another platform

`Link` needs a `LinkHost` for the device and a `Socket` for the connection, both in `AtalayaLink.h`, and three buffers of
`Link::kBufferBytes`. Give it a thread that calls `link.run()` forever. [The smallest host](#the-smallest-host) is a whole
program, and `AtalayaClient.cpp` shows the same for FreeRTOS.

- `Socket::open()` must check the server's certificate and name, and give up within seconds. `write()` sends everything or
  fails. `read()` never waits: it returns 0 when there is nothing and a negative number when the connection is gone.
- `settings()` and `radio()` hand out copies with a number that rises with every change. They are called from the network
  thread, so guard them with a lock.
- `startStep()` hands the step to the thread that owns the radio and returns at once. `stepDone()` gives each reply once.
- `epochMillis()` returns 0 until the clock is set. `paused()` returns true while the edge must stay off the network.
- `jsonAllocator()` must wipe memory before freeing it, since messages can hold passwords. Derive it from `WipedMemory`.
- `lastRestart()` must survive the restart, as described in step 7.

## Rules to keep

- Off until the owner turns it on, with a key the owner typed in. One key is for one device: with two, each takes the
  connection from the other.
- Only encrypted connections, with the certificate checked. The key travels in the first request.
  `ATALAYA_ALLOW_PLAINTEXT` is for development.
- Never show the whole key, write it to a log or send it over the mesh.
- Keep the waiting times between connections. They grow to a minute, and are longer after a refused key or version.
- Leave the owner's switches in place: `atalaya.enabled`, `atalaya.self` and `atalaya.nodes`.
- Keep the device's identity. Atalaya knows the radio by its public key. With another key it is not used, because repeaters
  trust the old one.

## The protocol

For a client of your own. The full definition, as schemas, is
[`packages/protocol`](https://github.com/ComchanNet/atalaya-ce/tree/main/packages/protocol/src) in Atalaya.

1. Open a WebSocket to `wss://<server>/api/edge/v1/ws` with the header `Authorization: Bearer <edge key>`. HTTP 401 means
   that the key is wrong.
2. Send `hello` within 10 seconds, and only once. Text frames only, at most 64 KB each.
3. The server answers `welcome`, then `radio.sync` with the radio it has attached for you. Answer with `radio.sync.ack` and
   `radio.status`.
4. Send `ping` every `heartbeatMs`, and answer `ping` with `pong`.

Each message looks like this, with a new UUID as `id` and the time in milliseconds as `ts`:

```json
{
  "v": 1,
  "type": "hello",
  "id": "3f0c1b52-6a0e-4d0a-9a43-0f3f6d1c2b7e",
  "ts": 1798700000000,
  "payload": {
    "protocolVersion": 7,
    "agentVersion": "v1.19.0-yourname.3",
    "technologies": ["meshcore"],
    "serialPorts": [],
    "radioSetVersion": 0,
    "device": {
      "kind": "firmware",
      "role": "companion",
      "board": "Your board",
      "features": ["nodes"],
      "maxFrameBytes": 32768,
      "maxOperations": 100,
      "radio": {
        "publicKey": "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa",
        "name": "Hilltop",
        "firmware": "v1.19.0-yourname.3",
        "radio": { "freqMHz": 910.525, "bwKHz": 62.5, "sf": 7, "cr": 5, "txPowerDbm": 22 }
      }
    }
  }
}
```

`features` lists what you can do beyond the device itself: `nodes` for commands to other nodes, `update` for installing
newer firmware. The server sends no commands for what is missing.

| From the server | Answer |
|---|---|
| `cmd.request` | `cmd.ack`, then `cmd.progress` where it helps, then exactly one `cmd.result`. Without a `target` it is for the device itself: `cli`, `status`, `reboot`, `update` |
| `cmd.cancel` | End the command and send its `cmd.result` with the status `cancelled` |
| `credential.set` | The password for the enrollment that follows. Keep it in memory only and wipe it afterwards |
| `received` | It has the message with this id. Send `cmd.result`, `radio.test.result` and `credential.status` again until this comes, also on the next connection |
| `edge.revoke` | The key is no longer valid. A close follows |

A command that you have finished must not run again when its request comes a second time. A message that does not fit its
schema ends the connection, but unknown fields are ignored.

| Close code | Meaning | Try again |
|---|---|---|
| 1012 | The server restarts | After a second or so |
| 4000 | Another device connected with this key | After 5 minutes |
| 4001 | The key was revoked or replaced | Only with a new key |
| 4400 | A message was wrong. The close reason names the field | With growing waits |
| 4426 | The server does not speak this protocol version | After an hour |
| 4429 | Too many messages: more than 300 at once or 100 a second | After a minute |

## Testing

Start without a device:

1. `pio test -e native -f "test_atalaya_*"` runs the edge's own tests.
2. `pio run -e native_atalaya_device` builds the edge as a program with a console and simulated repeaters. How to start it is
   at the top of `tools/atalaya_device/main.cpp`. Atalaya's `apps/server/test/firmware-edge.test.ts` runs it against the real
   server code when `ATALAYA_FIRMWARE_DEVICE` is the path to it.

Then on a device. These cover what a computer cannot show:

- [ ] `get atalaya.status` goes from `waiting for time` to `online`, and the radio appears in Atalaya by itself.
- [ ] No restart while all MQTT brokers and the edge connect at the same time.
- [ ] `memory` stays level for a day or more, also when the server or Wi-Fi goes away and comes back.
- [ ] Passwords and keys do not show in Atalaya's console: try every command that can print one.
- [ ] A setting changed in Atalaya is on the device, and one changed on the device shows in Atalaya.
- [ ] A restart from Atalaya happens once.
- [ ] The phone app still works while Atalaya reads a repeater, and both can log in to the same one.
- [ ] A failed firmware update brings the edge back with a reason.
- [ ] `set atalaya.self read`, `atalaya.nodes off` and `atalaya.enabled off` do what they say.

| Status | Look at |
|---|---|
| `waiting for time` | NTP, or `describeRadio()` was not reached yet |
| `this build has no certificates` | `embed_files` and `generate_cert_bundle.py` |
| `the server's certificate could not be checked` | A private certificate, or an authority that is not in the bundle |
| `closed by the server, 4400 ...` | The field it names: often text that is too long |
| `this board has no memory for it` | PSRAM is missing or not turned on in the build |
| `another edge connected with this key` | Two devices share a key |

## The smallest host

A program for Linux that logs in and answers `ver`. It speaks plain `ws://`, so use it only with a server on your own
computer.

```cpp
// The smallest host of the Atalaya edge: a computer in place of a device. Development only: no TLS.
#include <arpa/inet.h>
#include <netdb.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>
#include <random>
#include <vector>
#include "helpers/atalaya/AtalayaJsonMemory.h"
#include "helpers/atalaya/AtalayaLink.h"

using namespace atalaya;

struct Host : LinkHost, Socket {
  Settings config;
  RadioFacts facts;
  int fd = -1;

  // --- time, randomness, network
  uint32_t millis() override {
    timespec t; clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint32_t)(t.tv_sec * 1000ULL + t.tv_nsec / 1000000);
  }
  int64_t epochMillis() override {
    timeval t; gettimeofday(&t, nullptr);
    return (int64_t)t.tv_sec * 1000 + t.tv_usec / 1000;
  }
  void random(uint8_t* out, size_t size) override {
    static std::random_device source;            // on a device: a hardware random generator
    while (size--) *out++ = (uint8_t)source();
  }
  void sleep(uint32_t ms) override { usleep(ms * 1000); }
  bool networkUp() override { return true; }
  bool paused() override { return false; }

  // --- what the edge works with. A number changes whenever the values do.
  uint32_t settings(Settings& out) override { out = config; return 1; }
  uint32_t settingsNumber() override { return 1; }
  uint32_t radio(RadioFacts& out) override { out = facts; return 1; }
  uint32_t radioNumber() override { return 1; }
  void report(const LinkStatus& s) override {
    static LinkState shown = LinkState::Off;
    if (s.state != shown) printf("%s %s\n", linkStateName(shown = s.state), s.error);
    fflush(stdout);
  }
  struct Memory : WipedMemory {
    void* take(size_t size) override { return malloc(size); }
    void give(void* block) override { free(block); }
  } memory;
  ArduinoJson::Allocator* jsonAllocator() override { return &memory; }

  // --- one step at a time. A device hands it to its mesh loop; this one is done at once.
  bool waiting = false;
  StepReply answer;
  bool startStep(const Step& step) override {
    if (waiting) return false;
    answer = StepReply();
    if (step.kind == Step::Status) answer.stats.uptime_s = millis() / 1000;
    else if (step.kind == Step::Line && strcmp(step.line, "ver") == 0) {
      answer.known = true;
      snprintf(answer.text, sizeof(answer.text), "%s", facts.firmware);
    }                                            // known stays false: the console lacks the line
    return waiting = true;
  }
  bool stepDone(StepReply& reply) override {
    if (!waiting) return false;
    reply = answer;
    waiting = false;
    return true;
  }
  void cancelStep() override {}

  // --- what this host does not have
  void restart(const char*) override { printf("restart\n"); }
  void update(const char*) override {}
  void lastRestart(char id[kUuidSize]) override { id[0] = 0; }   // a device keeps it in flash
  void keepRepeaters() override {}
  void wantBrokers(JsonObjectConst) override {}
  uint32_t brokers(BrokerReport&) override { return 0; }
  uint32_t brokersNumber() override { return 0; }
  bool nextHeard(NodeFacts&) override { return false; }
  bool missedNodes() override { return false; }

  // --- the socket. On a device: TLS that checks the server's certificate.
  bool open(const Settings& s, char* error, size_t size) override {
    addrinfo hints = {}, *found = nullptr;
    hints.ai_socktype = SOCK_STREAM;
    if (getaddrinfo(s.host, std::to_string(s.port).c_str(), &hints, &found) == 0) {
      fd = socket(found->ai_family, SOCK_STREAM, 0);
      if (connect(fd, found->ai_addr, found->ai_addrlen) != 0) close();
      freeaddrinfo(found);
    }
    if (fd < 0) snprintf(error, size, "the server did not answer");
    return fd >= 0;
  }
  int read(uint8_t* out, size_t size) override {
    const ssize_t n = recv(fd, out, size, MSG_DONTWAIT);
    if (n > 0) return (int)n;
    return n < 0 && errno == EAGAIN ? 0 : -1;    // 0: nothing now. Negative: gone
  }
  bool write(const uint8_t* data, size_t size) override {
    while (size) {
      const ssize_t n = send(fd, data, size, MSG_NOSIGNAL);
      if (n <= 0) return false;
      data += n; size -= n;
    }
    return true;
  }
  void close() override { if (fd >= 0) ::close(fd); fd = -1; }
};

int main(int argc, char** argv) {
  static Host host;
  const char* key = getenv("ATALAYA_API_KEY");
  if (argc != 3 || !parseUrl(argv[1], host.config) || !key || !validKey(key) || strlen(argv[2]) != 64) {
    fprintf(stderr, "usage: ATALAYA_API_KEY=atl_edge_... program ws://<server>:<port> <public key, 64 hex digits>\n");
    return 2;
  }
  strcpy(host.config.key, key);
  host.config.enabled = true;
  host.config.nodes = false;                     // it has no radio to reach other nodes with
  strcpy(host.facts.public_key, argv[2]);
  strcpy(host.facts.name, "Minimal device");
  strcpy(host.facts.firmware, "v0.1.0-minimal");
  strcpy(host.facts.board, "This computer");
  static char buffers[3][Link::kBufferBytes];
  Link link(host, host, buffers[0], buffers[1], buffers[2]);
  for (;;) link.run();
}
```

```bash
g++ -std=c++17 -DATALAYA_ALLOW_PLAINTEXT -I<MeshCore>/src -I<ArduinoJson>/src \
  main.cpp <MeshCore>/src/helpers/atalaya/AtalayaLink.cpp -o program
```
