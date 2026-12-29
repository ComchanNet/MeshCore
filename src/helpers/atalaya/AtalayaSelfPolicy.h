#pragma once

#include <ctype.h>
#include <stdint.h>
#include <string.h>

// Which console lines Atalaya may run on this device itself, and what their replies mean. Pure.
namespace atalaya {

static const size_t kLineSize = 161;   // the longest line and reply of the console, with its end

enum class LineRule : uint8_t { Run, Restart, Refuse };

// The line as the console will see it: no spaces around it and no `xx|` prefix, which the console
// strips too. Checked and run in this one form, so that nothing hides behind a prefix. False: empty,
// too long, or more than one line.
inline bool cleanLine(const char* line, char out[kLineSize]) {
  for (;;) {
    while (*line == ' ') line++;
    if (strlen(line) > 3 && line[2] == '|') line += 3;
    else break;
  }
  size_t n = strlen(line);
  while (n && line[n - 1] == ' ') n--;
  if (n == 0 || n >= kLineSize) return false;
  for (size_t i = 0; i < n; i++) if ((uint8_t)line[i] < 0x20 || line[i] == 0x7F) return false;
  memcpy(out, line, n);
  out[n] = 0;
  return true;
}

inline bool startsWithWord(const char* line, const char* word) {
  const size_t n = strlen(word);
  return strncmp(line, word, n) == 0 && (line[n] == 0 || line[n] == ' ');
}

// `why`: the reason of a refusal.
inline LineRule lineRule(const char* line, const char** why) {
  if (strcmp(line, "reboot") == 0) return LineRule::Restart;
  *why = nullptr;
  if (startsWithWord(line, "poweroff") || startsWithWord(line, "shutdown")) {
    *why = "Nobody could turn this device on again from Atalaya.";
  } else if (strncmp(line, "set atalaya.", 12) == 0) {
    *why = "The connection to Atalaya is set up only on the device itself: over USB, in the app or in its web client.";
  } else if (strncmp(line, "ota update", 10) == 0) {   // the console looks no further either
    *why = "Atalaya updates this device from its radio's page, when there is newer firmware.";
  } else if (startsWithWord(line, "ping") || startsWithWord(line, "tls.bundletest") ||
             startsWithWord(line, "test")) {
    *why = "This command stops the radio while it runs. Use the device's own console.";
  }
  return *why ? LineRule::Refuse : LineRule::Run;
}

// Lines that only read, for a device whose owner allows no more.
inline bool readsOnly(const char* line) {
  for (const char* known : {"ver", "board", "memory", "gps", "neighbors", "ota check"}) if (strcmp(line, known) == 0) return true;
  return strncmp(line, "get ", 4) == 0;
}

enum class ReplyKind : uint8_t { Ok, Unsupported, Error };

inline const char* findNoCase(const char* text, const char* what) {
  const size_t n = strlen(what);
  for (; *text; text++) if (strncasecmp(text, what, n) == 0) return text;
  return nullptr;
}

// The same reading as classifyReply in Atalaya's MeshCore driver.
inline ReplyKind replyKind(const char* reply) {
  while (*reply == '>' || *reply == ' ') reply++;
  if (strncmp(reply, "??", 2) == 0 || strncasecmp(reply, "unknown", 7) == 0 || findNoCase(reply, "unknown command") ||
      findNoCase(reply, "unknown config") || findNoCase(reply, "unknown param") ||
      strncasecmp(reply, "board not supported", 19) == 0 || strncasecmp(reply, "bridge not supported", 20) == 0) {
    return ReplyKind::Unsupported;
  }
  size_t n = strncasecmp(reply, "error", 5) == 0 ? 5 : strncasecmp(reply, "err", 3) == 0 ? 3 : 0;
  if (n == 0 || isalnum((unsigned char)reply[n]) || reply[n] == '_') return ReplyKind::Ok;
  while (reply[n] == ' ' || reply[n] == ':' || reply[n] == '-' || reply[n] == ',') n++;
  if (strncasecmp(reply + n, "gps provider not found", 22) == 0 || strncasecmp(reply + n, "gps toggle not found", 20) == 0)
    return ReplyKind::Unsupported;
  if (strncasecmp(reply + n, "not ", 4) == 0) n += 4;
  const bool unsupported = strncasecmp(reply + n, "unsupported", 11) == 0 || strncasecmp(reply + n, "supported", 9) == 0;
  return unsupported ? ReplyKind::Unsupported : ReplyKind::Error;
}

}  // namespace atalaya
