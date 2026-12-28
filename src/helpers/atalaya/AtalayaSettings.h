#pragma once

#include <ctype.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

// What the owner sets for the Atalaya edge, and the checks on it. Pure: no Arduino.
namespace atalaya {

static const char kWsPath[] = "/api/edge/v1/ws";
static const char kKeyPrefix[] = "atl_edge_";
static const size_t kKeyLength = 9 + 8 + 1 + 43;   // atl_edge_ + public prefix + _ + secret

// What Atalaya may do to the device itself: nothing, read it, or all of it.
enum class SelfAccess : uint8_t { Off, Read, Full };

static const char* const kSelfAccess[] = {"off", "read", "full"};

inline bool parseSelfAccess(const char* text, SelfAccess& out) {
  for (uint8_t i = 0; i < 3; i++) {
    if (strcmp(text, kSelfAccess[i]) == 0) { out = (SelfAccess)i; return true; }
  }
  return false;
}

struct Settings {
  char host[80] = {0};
  char path[80] = {0};
  uint16_t port = 443;
  bool tls = true;
  char key[kKeyLength + 1] = {0};
  bool enabled = false;
  SelfAccess self = SelfAccess::Full;
  bool nodes = true;         // Atalaya may reach other nodes with this radio

  bool hasUrl() const { return host[0] != 0; }
  bool hasKey() const { return key[0] != 0; }
};

// Takes wss://host[:port][/path] or https://..., and leaves `s` alone when it refuses. Only
// encrypted addresses: the key travels in the first request.
inline bool parseUrl(const char* url, Settings& s) {
  bool tls = true;
  if (strncmp(url, "wss://", 6) == 0) url += 6;
  else if (strncmp(url, "https://", 8) == 0) url += 8;
#ifdef ATALAYA_ALLOW_PLAINTEXT   // development only: a server on this computer
  else if (strncmp(url, "ws://", 5) == 0) { url += 5; tls = false; }
  else if (strncmp(url, "http://", 7) == 0) { url += 7; tls = false; }
#endif
  else return false;

  const char* slash = strchr(url, '/');
  const size_t authority = slash ? (size_t)(slash - url) : strlen(url);
  char host[sizeof(s.host)];
  if (authority == 0 || authority >= sizeof(host)) return false;
  memcpy(host, url, authority);
  host[authority] = 0;

  long port = tls ? 443 : 80;
  if (char* colon = strchr(host, ':')) {
    *colon = 0;
    const char* digits = colon + 1;
    if (!isdigit((unsigned char)*digits)) return false;
    char* end;
    port = strtol(digits, &end, 10);
    if (*end || port < 1 || port > 65535) return false;
  }
  if (!host[0]) return false;
  for (const char* p = host; *p; p++) {
    if (!isalnum((unsigned char)*p) && *p != '.' && *p != '-') return false;
  }

  const char* path = slash && slash[1] ? slash : kWsPath;
  if (strlen(path) >= sizeof(s.path)) return false;
  for (const char* p = path; *p; p++) {
    if (*p <= ' ' || *p > '~') return false;   // it goes into the request line as it is
  }

  strcpy(s.host, host);
  strcpy(s.path, path);
  s.port = (uint16_t)port;
  s.tls = tls;
  return true;
}

inline void formatUrl(const Settings& s, char* out, size_t size) {
  char port[8] = "";
  if (s.port != (s.tls ? 443 : 80)) snprintf(port, sizeof(port), ":%u", (unsigned)s.port);
  snprintf(out, size, "%s://%s%s%s", s.tls ? "wss" : "ws", s.host, port,
           strcmp(s.path, kWsPath) == 0 ? "" : s.path);
}

// atl_edge_<8 hex digits>_<43 base64url characters>
inline bool validKey(const char* key) {
  if (strlen(key) != kKeyLength || strncmp(key, kKeyPrefix, 9) != 0 || key[17] != '_') return false;
  for (int i = 9; i < 17; i++) {
    if (!isdigit((unsigned char)key[i]) && !(key[i] >= 'a' && key[i] <= 'f')) return false;
  }
  for (const char* p = key + 18; *p; p++) {
    if (!isalnum((unsigned char)*p) && *p != '_' && *p != '-') return false;
  }
  return true;
}

// The part of the key that Atalaya shows too. Never the secret.
inline void formatKey(const Settings& s, char* out, size_t size) {
  snprintf(out, size, "%s%.8s_...", kKeyPrefix, s.key + 9);
}

}  // namespace atalaya
