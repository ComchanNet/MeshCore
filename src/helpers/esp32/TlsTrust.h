#pragma once

#if defined(ESP_PLATFORM)

#include <Arduino.h>
#include <WiFiClientSecure.h>
#include <esp_heap_caps.h>
#include <esp_task_wdt.h>
#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>
#include <mbedtls/platform.h>

// What every TLS client of the firmware shares: the allocator, and the one CA bundle.
//
// The framework keeps the bundle in a single global, and loading it again frees the old one, which
// another task's handshake may be reading. So it is loaded once per boot, here, and clients attach
// to what is loaded. The exception is the OTA download, which runs after the others have stopped.
namespace TlsTrust {

// Embedded by board_build.embed_files. Weak, so that builds without it still link.
extern const uint8_t bundle_start[] asm("_binary_src_certs_x509_crt_bundle_bin_start") __attribute__((weak));
extern const uint8_t bundle_end[] asm("_binary_src_certs_x509_crt_bundle_bin_end") __attribute__((weak));

inline void* psramFirstCalloc(size_t n, size_t size) {
  if (n == 0 || size == 0) return nullptr;
  void* p = heap_caps_calloc(n, size, MALLOC_CAP_SPIRAM);
  return p ? p : heap_caps_calloc(n, size, MALLOC_CAP_INTERNAL);
}

// Moves mbedTLS to PSRAM on boards that have it. Call it from the loop task, before any TLS client.
inline void installAllocatorOnce() {
  static bool installed = false;
  if (installed) return;
  installed = true;
#if defined(BOARD_HAS_PSRAM)
  mbedtls_platform_set_calloc_free(psramFirstCalloc, heap_caps_free);
#endif
}

// Checking a server's certificates takes seconds of calculation without a pause, and the watchdog
// restarts the device once core 0 has not been idle for 5 seconds. A long chain, or two connections made
// at the same time, take longer than that. So whoever adds a TLS client on core 0 to the MQTT bridge's
// calls this first.
inline void allowLongHandshakes() {
#if ESP_ARDUINO_VERSION_MAJOR < 3
  esp_task_wdt_init(30, true);
#endif
}

// Loads the bundle if nobody has. False: this build carries none. Any task may call it.
inline bool ensureBundle() {
  static SemaphoreHandle_t lock = xSemaphoreCreateMutex();
  static bool loaded = false;
  if (bundle_start == nullptr || bundle_end == nullptr || bundle_end <= bundle_start || !lock) return false;
  xSemaphoreTake(lock, portMAX_DELAY);
  if (!loaded) {
    WiFiClientSecure loader;   // the call loads the global; the client only carries it there
#if ESP_ARDUINO_VERSION_MAJOR >= 3
    loader.setCACertBundle(bundle_start, (size_t)(bundle_end - bundle_start));
#else
    loader.setCACertBundle(bundle_start);
#endif
    loaded = true;
  }
  xSemaphoreGive(lock);
  return true;
}

// A TLS client that checks servers against the shared bundle.
class Client : public WiFiClientSecure {
 public:
  bool useBundle() {
    if (!ensureBundle()) return false;
#if ESP_ARDUINO_VERSION_MAJOR >= 3
    attach_ssl_certificate_bundle(sslclient.get(), true);
#endif
    _use_ca_bundle = true;
    return true;
  }
};

}  // namespace TlsTrust

#endif  // ESP_PLATFORM
