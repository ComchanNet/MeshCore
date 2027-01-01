# Atalaya edge

Companion observer firmware can connect to an Atalaya server by itself, without a
computer beside the radio. The device then shows up in Atalaya as an edge with its own radio.

**State of this version:** it logs in and attaches its radio, and Atalaya can manage the device itself: read and change
its settings, show its status, use its console, restart it, update its firmware, and choose the MQTT brokers it publishes to. Through its
radio Atalaya also manages your other repeaters.

Built into the Heltec V4 companion observer builds (`heltec_v4_companion_observer_mqtt` and `_web`). It is off until
you turn it on, and then runs beside the app, the MQTT brokers and the web client.

## Installing it

Download the files from this repository's [releases](https://github.com/ComchanNet/MeshCore/releases). The Atalaya server
must speak protocol 7. An older one refuses the device, whose status then says `version refused`.

- **The device already runs a companion observer:** flash the file without `merged` over USB. Its settings, contacts and
  identity stay. The first line makes it start from the place the second one writes to, also after an update over Wi-Fi.

  ```bash
  esptool.py --chip esp32s3 erase_region 0xe000 0x2000
  esptool.py --chip esp32s3 write_flash 0x10000 heltec_v4_companion_observer_mqtt-<version>.bin
  ```

- **Anything else:** flash the `merged` file. It erases some of the settings kept on the device, the Atalaya
  address and key among them.

  ```bash
  esptool.py --chip esp32s3 write_flash 0x0 heltec_v4_companion_observer_mqtt-<version>-merged.bin
  ```

Later versions install over Wi-Fi: from the radio's page in Atalaya, or on the device, where `ota check` says whether
there is one and `ota update` installs it. These builds take their updates from this repository only. `SHA256SUMS` in each release has the checksums.

## Setting it up

Create an edge in Atalaya and copy its key. Then, over USB, in the app's command line or in the web client:

```text
set atalaya.url wss://atalaya.example.com
set atalaya.key atl_edge_...
set atalaya.enabled on
```

Each takes effect at once, without a reboot, and survives reboots and firmware updates. A factory reset erases them.
They are refused over the mesh.

| Command | Answer |
|---------|--------|
| `get atalaya.status` | The state, for how long, the server, the last error and when it tries again |
| `get atalaya.url` | The address |
| `get atalaya.key` | The start of the key, never all of it |
| `get atalaya.enabled` | `on` or `off` |
| `set atalaya.self full`, `read` or `off` | What Atalaya may do to this device: everything below, only read it, or nothing. `full` unless you change it |
| `set atalaya.nodes on` or `off` | Whether Atalaya may use this radio to reach other nodes, and learns which ones it hears. `on` unless you change it |

The address must be encrypted (`wss://` or `https://`), and the server needs a certificate from a public authority. The
key is stored on the device: someone holding it can read it, as they can its other secrets. Revoke it in Atalaya if the
device is lost.

## What Atalaya can do

- **Settings and console.** Its lines run like those of a remote admin, one at a time, between the radio's own work.
  Passwords are not shown to it. The device refuses `set atalaya.*`, `poweroff` and `shutdown`, `ota update` (see below),
  and lines that would hold up the radio (`ping`, `tls.bundletest`, `test ...`).
- **Restart.** It restarts once Atalaya has the answer, or 10 seconds later, and never twice for one command.
- **Firmware updates.** The device looks for newer firmware two minutes after it connects and then every six hours, or an
  hour after it could not look, and tells Atalaya. It installs nothing by itself. When Atalaya asks for the update, the
  device answers, closes its connections, installs it and restarts, which takes about two minutes. If that fails it goes on
  with the firmware it has and says why. With `atalaya.self read` Atalaya sees that there is one but cannot install it.
  Only release builds look: one you build with `pio run` does not know where its firmware comes from.
- **MQTT brokers.** A new device has none: it publishes nowhere until you choose a broker, in Atalaya or on the device.
  One that ran another observer firmware keeps the brokers it had, `analyzer-us` and `analyzer-eu` if you never changed
  them; `set mqtt1.preset none` and `set mqtt2.preset none` remove those. Atalaya's go into slots that are empty. A slot
  you set yourself is never changed, and one you change after Atalaya filled it is yours from then on. They keep
  publishing while Atalaya is away, also after a restart. `set atalaya.enabled off`, `set atalaya.self read` or `off`,
  and revoking the key in Atalaya empty them. What is published stays the device's own setting.
- **Other repeaters.** It enrolls this radio as an admin on a repeater of yours, reads and changes its settings, reads its
  status, sensors and neighbors, and restarts it: one command at a time, over the same radio the app uses. A repeater
  that is not a contact yet becomes one. The password for enrolling is used once and kept only in memory.
  While Atalaya logs in to a repeater, the app's login to that same repeater waits, and the other way round. Everything
  else goes on side by side: Atalaya's replies are kept from the app, and the app gets all of its own. (One that comes
  very late, after Atalaya gave up on it, may show in the app as a console line.)
- **Contact list.** Each time it connects, the radio is set to add only repeaters to its contacts by itself, and to
  replace the oldest contact when the list is full (favorites stay). Contacts it already has are not removed, and you can
  still add others in the app. These are the app's own auto-add settings: a change made there holds until the next
  connection. `set atalaya.self read` or `off` leaves them to you.
- **Nodes it hears.** It reports its contacts and the adverts it hears, unless `atalaya.nodes` is `off`.

## States

| State | Meaning |
|-------|---------|
| `off` | Not turned on |
| `not set up` | The address or the key is missing |
| `waiting for network` | No Wi-Fi or Ethernet yet, or a firmware update is under way |
| `waiting for time` | The clock is not set by NTP yet, so no certificate can be checked |
| `connecting` | Connecting, or waiting to try again: 1 second at first, up to a minute |
| `online` | Connected |
| `key refused` | The key is wrong or was replaced. A new key is tried at once, the old one every 10 minutes, and not at all once Atalaya revoked it while connected |
| `version refused` | The server does not know this firmware's protocol version. Update Atalaya. Tried again every hour |

## For developers

To add the edge to firmware of your own, see [Adding the Atalaya edge to your firmware](atalaya_integration.md).

`src/helpers/atalaya/` holds the edge. Everything but `AtalayaClient` is free of Arduino and covered by
the `test/test_atalaya_*` suites.

- `AtalayaLink` is the connection. It runs in its own task on core 0 and only sees copies of the settings and the radio.
- `AtalayaCommands` queues and runs commands, a step at a time on the mesh loop. `AtalayaSelfPolicy` says which lines may run.
- `AtalayaNodeOperation` says what each operation on another node takes: logins, retries, pages, enrolling. `AtalayaAir`
  sends one thing at a time on the mesh loop and picks out its own replies. `MyMesh` offers it each reply first.
- `AtalayaBrokerSlots` decides which MQTT slot a broker goes into, and which slots are Atalaya's.
- `AtalayaClient` is the ESP32 part: settings in NVS, the task, TLS and the console commands. It runs on the mesh loop.
- `AtalayaUpdate` reads what `ota check` answers and says when to look again. The update itself is that of `ota update`.
- `TlsTrust` (`src/helpers/esp32/`) loads the CA bundle once for every TLS client, MQTT included.

`pio run -e native_atalaya_device` builds the same connection as a program for your computer, which Atalaya's own tests
can run: set `ATALAYA_FIRMWARE_DEVICE` to it. It can have simulated repeaters around it (`tools/atalaya_device/`).

Memory: about 120 KB of PSRAM and a 10 KB stack in internal RAM once turned on, and what TLS needs. Without PSRAM it does not start.
