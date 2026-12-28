#pragma once

#include <stdint.h>
#include <string.h>

// Results the server must not miss. Each stays here until the server confirms it (`received`): a
// frame given to a dead connection is gone without an error. Kept in memory only, so a power cut
// loses them, and the server then times the command out. Pure: the buffer and the time are given.
namespace atalaya {

class Outbox {
 public:
  static const uint32_t kConfirmMs = 30000;
  static const uint8_t kMaxTries = 5;
  static const size_t kIdSize = 37;

  void begin(char* buffer, size_t size) { _buffer = buffer; _size = size; _used = 0; _count = 0; }

  // Keeps a frame, dropping the oldest ones when there is no room. False: it can never fit.
  bool add(const char* id, const char* frame, size_t length) {
    if (length == 0 || length > _size || strlen(id) >= kIdSize) return false;
    while (_count == kMaxFrames || _used + length > _size) remove(0);
    Entry& e = _entries[_count++];
    strcpy(e.id, id);
    e.length = length;
    e.tries = 0;
    e.sent = false;
    memcpy(_buffer + _used, frame, length);
    _used += length;
    return true;
  }

  // The next frame to send now, or null. It counts as sent.
  const char* next(uint32_t now, size_t& length) {
    size_t offset = 0;
    for (uint8_t i = 0; i < _count;) {
      Entry& e = _entries[i];
      const bool waiting = e.sent && now - e.sent_at < kConfirmMs;
      if (!waiting && e.tries >= kMaxTries) { remove(i); continue; }   // the server cannot take it
      if (!waiting) {
        e.sent = true;
        e.sent_at = now;
        e.tries++;
        length = e.length;
        return _buffer + offset;
      }
      offset += e.length;
      i++;
    }
    return nullptr;
  }

  void received(const char* id) {
    for (uint8_t i = 0; i < _count; i++) {
      if (strcmp(_entries[i].id, id) == 0) { remove(i); return; }
    }
  }

  bool holds(const char* id) const {
    for (uint8_t i = 0; i < _count; i++) if (strcmp(_entries[i].id, id) == 0) return true;
    return false;
  }

  // The connection is gone: what it did not confirm goes out again on the next one.
  void disconnected() { for (uint8_t i = 0; i < _count; i++) _entries[i].sent = false; }

  void clear() { _count = 0; _used = 0; }
  uint8_t count() const { return _count; }

 private:
  static const uint8_t kMaxFrames = 16;
  struct Entry {
    char id[kIdSize];
    size_t length;
    uint32_t sent_at;
    uint8_t tries;
    bool sent;
  };

  void remove(uint8_t index) {
    size_t offset = 0;
    for (uint8_t i = 0; i < index; i++) offset += _entries[i].length;
    const size_t length = _entries[index].length;
    memmove(_buffer + offset, _buffer + offset + length, _used - offset - length);
    _used -= length;
    _count--;
    for (uint8_t i = index; i < _count; i++) _entries[i] = _entries[i + 1];
  }

  char* _buffer = nullptr;
  size_t _size = 0, _used = 0;
  Entry _entries[kMaxFrames];
  uint8_t _count = 0;
};

}  // namespace atalaya
