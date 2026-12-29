#pragma once

#include <ArduinoJson.h>
#include <stdint.h>
#include <string.h>
#include "AtalayaSteps.h"

namespace atalaya {

// Memory for messages. One may hold a password, so each block is wiped before it is given back.
// The size is kept in front of the block: the ESP32's heap_caps_get_allocated_size() rounds it up,
// past the end of what may be written.
class WipedMemory : public ArduinoJson::Allocator {
 public:
  void* allocate(size_t size) override {
    if (size > SIZE_MAX - kHead) return nullptr;
    uint8_t* block = static_cast<uint8_t*>(take(size + kHead));
    if (!block) return nullptr;
    memcpy(block, &size, sizeof(size));
    return block + kHead;
  }
  void deallocate(void* p) override {
    if (!p) return;
    uint8_t* block = static_cast<uint8_t*>(p) - kHead;
    wipeMemory(block, sizeOf(p) + kHead);
    give(block);
  }
  void* reallocate(void* p, size_t size) override {
    void* moved = allocate(size);
    if (!p) return moved;
    const size_t had = sizeOf(p);
    if (!moved) return size <= had ? p : nullptr;   // ArduinoJson counts on making a block smaller
    memcpy(moved, p, had < size ? had : size);
    deallocate(p);
    return moved;
  }

 protected:
  virtual void* take(size_t size) = 0;
  virtual void give(void* block) = 0;

 private:
  static const size_t kHead = 8;   // keeps what follows aligned
  static_assert(sizeof(size_t) <= 8, "the size fits in front of the block");
  static size_t sizeOf(const void* p) {
    size_t size;
    memcpy(&size, static_cast<const uint8_t*>(p) - kHead, sizeof(size));
    return size;
  }
};

}  // namespace atalaya
