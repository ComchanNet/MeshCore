#pragma once

#include <stdint.h>
#include <string.h>
#include "../UTF8Helpers.h"

namespace atalaya {

// Copies text so that it is valid in a JSON text frame. A name cut in the middle of a character, or
// a control character, would make the server close the connection, over and over. `lines`: a console
// reply, which may have more than one.
inline void copyText(char* out, size_t size, const char* text, bool lines = false) {
  if (size == 0) return;
  size_t used = 0;
  while (*text && used + 1 < size) {
    if (((uint8_t)*text < 0x20 || *text == 0x7F) && !(lines && *text == '\n')) { out[used++] = ' '; text++; continue; }
    // The length of one whole character, 0 when it is broken here.
    size_t n = 0;
    for (size_t max = 1; max <= 4 && !n; max++) n = mesh::validUtf8PrefixLength(text, max);
    if (n == 0) { out[used++] = '?'; text++; continue; }
    if (used + n >= size) break;
    memcpy(out + used, text, n);
    used += n;
    text += n;
  }
  out[used] = 0;
}

}  // namespace atalaya
