#pragma once

#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <strings.h>

// The client side of RFC 6455, for text messages. Pure: bytes in, bytes out.
namespace atalaya {
namespace ws {

enum Opcode : uint8_t { Continuation = 0, Text = 1, Binary = 2, Close = 8, Ping = 9, Pong = 10 };

inline void base64(const uint8_t* in, size_t len, char* out) {
  static const char digits[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
  for (size_t i = 0; i < len; i += 3) {
    const size_t left = len - i;
    const uint32_t v = (uint32_t)in[i] << 16 | (left > 1 ? in[i + 1] << 8 : 0) | (left > 2 ? in[i + 2] : 0);
    *out++ = digits[v >> 18];
    *out++ = digits[(v >> 12) & 63];
    *out++ = left > 1 ? digits[(v >> 6) & 63] : '=';
    *out++ = left > 2 ? digits[v & 63] : '=';
  }
  *out = 0;
}

// SHA-1 of at most 119 bytes, which the handshake asks for. It protects nothing: TLS does.
inline void sha1(const char* text, uint8_t out[20]) {
  const size_t len = strlen(text);
  uint8_t data[128] = {0};
  if (len > 119) { memset(out, 0, 20); return; }
  memcpy(data, text, len);
  data[len] = 0x80;
  const size_t total = len < 56 ? 64 : 128;
  data[total - 2] = (uint8_t)(len * 8 >> 8);
  data[total - 1] = (uint8_t)(len * 8);
  auto rol = [](uint32_t v, int n) { return v << n | v >> (32 - n); };
  uint32_t h[5] = {0x67452301, 0xEFCDAB89, 0x98BADCFE, 0x10325476, 0xC3D2E1F0};
  for (size_t block = 0; block < total; block += 64) {
    uint32_t w[80];
    for (int i = 0; i < 16; i++) {
      const uint8_t* p = data + block + i * 4;
      w[i] = (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3];
    }
    for (int i = 16; i < 80; i++) w[i] = rol(w[i - 3] ^ w[i - 8] ^ w[i - 14] ^ w[i - 16], 1);
    uint32_t a = h[0], b = h[1], c = h[2], d = h[3], e = h[4];
    for (int i = 0; i < 80; i++) {
      const uint32_t f = i < 20 ? (b & c) | (~b & d) : i < 40 ? b ^ c ^ d : i < 60 ? (b & c) | (b & d) | (c & d) : b ^ c ^ d;
      const uint32_t k = i < 20 ? 0x5A827999 : i < 40 ? 0x6ED9EBA1 : i < 60 ? 0x8F1BBCDC : 0xCA62C1D6;
      const uint32_t t = rol(a, 5) + f + e + k + w[i];
      e = d; d = c; c = rol(b, 30); b = a; a = t;
    }
    h[0] += a; h[1] += b; h[2] += c; h[3] += d; h[4] += e;
  }
  for (int i = 0; i < 20; i++) out[i] = (uint8_t)(h[i / 4] >> (24 - 8 * (i % 4)));
}

static const size_t kKeySize = 25;      // base64 of 16 bytes, with its end
static const size_t kAcceptSize = 29;   // base64 of 20 bytes, with its end

// What the server must answer to a Sec-WebSocket-Key.
inline void acceptFor(const char* key, char out[kAcceptSize]) {
  char text[kKeySize + 36];
  snprintf(text, sizeof(text), "%s258EAFA5-E914-47DA-95CA-C5AB0DC85B11", key);
  uint8_t hash[20];
  sha1(text, hash);
  base64(hash, sizeof(hash), out);
}

// The status of an upgrade response, given its head up to the blank line: 101 when the server
// really switched, the HTTP status when it said something else, 0 when it is neither.
inline int upgradeStatus(const char* head, const char* accept) {
  int status = 0;
  if (sscanf(head, "HTTP/1.%*d %3d", &status) != 1) return 0;
  if (status != 101) return status;
  bool accepted = false, upgraded = false;
  for (const char* line = strstr(head, "\r\n"); line; line = strstr(line, "\r\n")) {
    line += 2;
    const size_t length = strcspn(line, "\r\n");
    auto value = [&](const char* name) -> const char* {
      const size_t n = strlen(name);
      if (length <= n || strncasecmp(line, name, n) != 0 || line[n] != ':') return nullptr;
      const char* v = line + n + 1;
      while (*v == ' ' || *v == '\t') v++;
      return v;
    };
    auto is = [&](const char* v, const char* want, bool ignore_case) {
      const size_t n = strlen(want);
      if (ignore_case ? strncasecmp(v, want, n) != 0 : strncmp(v, want, n) != 0) return false;
      for (v += n; v < line + length; v++) if (*v != ' ' && *v != '\t') return false;
      return true;
    };
    if (const char* v = value("Sec-WebSocket-Accept")) accepted = is(v, accept, false);
    if (const char* v = value("Upgrade")) upgraded = is(v, "websocket", true);
  }
  return accepted && upgraded ? 101 : 0;
}

// Writes one unfragmented frame through `write(const uint8_t*, size_t) -> bool`, masked as a client
// must, in pieces of 512 bytes, so that a large message needs no second buffer.
template <class Write>
inline bool writeFrame(Write write, Opcode op, const char* data, size_t len, const uint8_t mask[4]) {
  uint8_t piece[512];
  size_t n = 0;
  piece[n++] = 0x80 | op;
  if (len < 126) {
    piece[n++] = 0x80 | (uint8_t)len;
  } else if (len <= 0xFFFF) {
    piece[n++] = 0x80 | 126;
    piece[n++] = (uint8_t)(len >> 8);
    piece[n++] = (uint8_t)len;
  } else {
    return false;   // the server takes 64 KB at most
  }
  memcpy(piece + n, mask, 4);
  n += 4;
  for (size_t i = 0; i < len; i++) {
    piece[n++] = (uint8_t)data[i] ^ mask[i & 3];
    if (n == sizeof(piece)) {
      if (!write(piece, n)) return false;
      n = 0;
    }
  }
  return n == 0 || write(piece, n);
}

// Puts the server's bytes together into messages. Give it bytes as they come.
class FrameReader {
 public:
  enum class Event : uint8_t { None, Message, Ping, Pong, Close, Error };

  // `buffer` holds one message and its end.
  void begin(char* buffer, size_t size) { _buffer = buffer; _size = size; reset(); }
  void reset() { _head = _need = 0; _left = _length = 0; _control_length = 0; _open = _in_body = _done = false; }

  // Takes bytes until something is complete, and says how many. What it returned stays valid until
  // the next call.
  size_t feed(const uint8_t* data, size_t size, Event& event) {
    event = Event::None;
    if (_done) { _length = 0; _done = false; }
    size_t used = 0;
    while (used < size || (_in_body && _left == 0)) {
      if (!_in_body) {
        _header[_head++] = data[used++];
        if (_head == 2) {
          if ((_error = check())) { event = Event::Error; return used; }
          const uint8_t short_length = _header[1];
          _need = 2 + (short_length == 126 ? 2 : short_length == 127 ? 8 : 0);
        }
        if (_head < 2 || _head < _need) continue;
        uint64_t length = _header[1];
        if (_need > 2) {
          length = 0;
          for (uint8_t i = 2; i < _need; i++) length = length << 8 | _header[i];
        }
        if (!control() && length >= _size - _length) {
          _error = 1009;
          event = Event::Error;
          return used;
        }
        _left = (size_t)length;
        if (control()) _control_length = 0;
        _in_body = true;
        continue;
      }
      const size_t n = _left < size - used ? _left : size - used;
      if (control()) {
        memcpy(_control + _control_length, data + used, n);
        _control_length += n;
      } else {
        memcpy(_buffer + _length, data + used, n);
        _length += n;
      }
      used += n;
      _left -= n;
      if (_left) return used;
      event = finish();
      if (event != Event::None) return used;
    }
    return used;
  }

  char* message() { return _buffer; }
  size_t length() const { return _length; }
  const char* control_data() const { return _control; }
  size_t control_length() const { return _control_length; }
  // With Close: the server's code, or 1005 when it gave none.
  uint16_t closeCode() const {
    return _control_length < 2 ? 1005 : (uint16_t)((uint8_t)_control[0] << 8 | (uint8_t)_control[1]);
  }
  const char* closeReason() const { return _control_length > 2 ? _control + 2 : ""; }
  // With Error: the code to close with.
  uint16_t error() const { return _error; }

 private:
  uint8_t opcode() const { return _header[0] & 0x0F; }
  bool control() const { return opcode() >= 8; }

  uint16_t check() const {
    const bool fin = _header[0] & 0x80;
    if (_header[0] & 0x70) return 1002;   // an extension nobody agreed on
    if (_header[1] & 0x80) return 1002;   // a server does not mask
    switch (opcode()) {
      case Continuation: return _open ? 0 : 1002;
      case Text: return _open ? 1002 : 0;
      case Binary: return 1003;
      case ws::Close: case ws::Ping: case ws::Pong: return fin && _header[1] <= 125 ? 0 : 1002;
      default: return 1002;
    }
  }

  Event finish() {
    const bool fin = _header[0] & 0x80;
    _in_body = false;
    _head = 0;
    if (control()) {
      _control[_control_length] = 0;
      return opcode() == ws::Close ? Event::Close : opcode() == ws::Ping ? Event::Ping : Event::Pong;
    }
    _open = !fin;
    if (!fin) return Event::None;
    _buffer[_length] = 0;
    _done = true;
    return Event::Message;
  }

  char* _buffer = nullptr;
  size_t _size = 0, _length = 0, _left = 0;
  uint8_t _header[10] = {0};
  uint8_t _head = 0, _need = 0;
  char _control[126] = {0};
  size_t _control_length = 0;
  uint16_t _error = 0;
  bool _open = false;      // a fragmented message is under way
  bool _in_body = false;
  bool _done = false;      // the message was handed out: the next one starts afresh
};

}  // namespace ws
}  // namespace atalaya
