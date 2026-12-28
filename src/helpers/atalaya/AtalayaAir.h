#pragma once

#include <stdint.h>
#include <string.h>
#include "AtalayaSteps.h"

// One thing at a time over the air for Atalaya, on the mesh loop, next to what the phone app does
// with the same radio. It is offered every reply first and takes only its own: by the tag that a
// repeater sends back with each, or, for a login, whose reply has none, because nobody else has one
// open with that repeater. Pure.
namespace atalaya {

// The companion's side of it.
class AirHost {
 public:
  virtual ~AirHost() {}
  // `estimate`: the milliseconds a reply may take. False: it could not be sent.
  virtual bool airLogin(const uint8_t* key, const char* password, uint32_t& estimate) = 0;
  virtual bool airLine(const uint8_t* key, const char* line, uint8_t attempt, uint32_t& estimate) = 0;
  virtual bool airRequest(const uint8_t* key, const uint8_t* data, uint8_t size, uint32_t& tag, uint32_t& estimate) = 0;
  // The node's contact and its route. `add`: makes it one, as a repeater. False: it is none.
  virtual bool airContact(const uint8_t* key, bool add, const NodeRoute* set, NodeRoute& route) = 0;
  virtual void airNodes(uint16_t from, NodePage& page) = 0;
  // The app waits for the reply to its own login there, or to its request with this tag.
  virtual bool appLoginOpen(const uint8_t* key) = 0;
  virtual bool appRequestOpen(uint32_t tag) = 0;
};

class Air {
 public:
  static const uint32_t kMinReplyMs = 8000, kMaxReplyMs = 30000;
  static const uint32_t kRememberMs = 120000;   // how late a reply may be and still be known as ours

  Air() { memset(_sent_ones, 0, sizeof(_sent_ones)); }

  bool busy() const { return _open; }

  // Takes a step that goes over the air. Not while busy.
  void start(const Step& step) {
    _step = step;
    _open = true;
    _sent = false;
    _has_reply = false;
    _reply = StepReply();
    if (_step.kind == Step::Login) {
      if (!step.again) _late_login = false;
    } else if (!step.again) {
      _late = false;
      for (Sent& s : _sent_ones) s.current = false;
    }
  }

  // Its reply may still come, and is not for the app.
  void cancel(uint32_t now) {
    if (_open && _sent && !_has_reply && _step.kind == Step::Login) lateLogin(now);
    close();
  }

  // True once per step, when it is over.
  bool loop(AirHost& host, uint32_t now, StepReply& reply) {
    if (!_open) return false;
    if (!_sent && !_has_reply && !takeLate() && !send(host, now)) return false;
    if (!_has_reply) {
      if ((int32_t)(now - _until) < 0) return false;
      _reply.outcome = StepReply::NoReply;
      if (_step.kind == Step::Login) lateLogin(now);
    }
    reply = _reply;
    close();
    return true;
  }

  // How long the app's own login to this node has to wait for ours, 0: not at all.
  uint32_t loginOpen(const uint8_t* key, uint32_t now) const {
    const bool open = _open && _sent && !_has_reply && _step.kind == Step::Login && memcmp(key, _step.key, kNodeKeySize) == 0;
    return open && (int32_t)(_until - now) > 0 ? _until - now : 0;
  }

  // A response from a node, the tag first. True: it was ours.
  bool onResponse(AirHost& host, const uint8_t* key, const uint8_t* data, size_t size, uint32_t now) {
    if (size < 5) return false;
    uint32_t tag;
    memcpy(&tag, data, 4);
    if (Sent* s = findRequest(key, tag, now)) {
      if (s->current) take(Step::Request, nullptr, data + 4, size - 4);
      return true;
    }
    // A status reply is longer. What the app asked for has a tag of its own.
    const bool login = size >= 12 && size < 32 && (data[4] == 0 || memcmp(data + 4, "OK", 2) == 0);
    if (!login || host.appRequestOpen(tag)) return false;
    if (_open && _sent && !_has_reply && _step.kind == Step::Login && memcmp(key, _step.key, kNodeKeySize) == 0) {
      setData(_reply, data + 4, size - 4);
      _has_reply = true;
      return true;
    }
    if (memcmp(key, _late_key, sizeof(_late_key)) != 0 || (int32_t)(now - _late_until) >= 0 || host.appLoginOpen(key)) return false;
    setData(_late_login_reply, data + 4, size - 4);
    _late_login = true;
    return true;
  }

  // A console reply from a node. True: it was ours.
  bool onText(const uint8_t* key, const char* text, uint32_t now) {
    char tag[2] = {0, 0};
    if (isTagged(text)) memcpy(tag, text, 2);
    for (Sent& s : _sent_ones) {
      if (!s.used || !s.line || memcmp(s.key, key, kNodeKeySize) != 0 || memcmp(s.tag_text, tag, 2) != 0) continue;
      if ((int32_t)(now - s.until) >= 0) continue;
      if (!s.current && !tag[0]) continue;   // without a tag it may be anyone's
      if (s.current) take(Step::Ask, tag[0] ? text + 3 : text, nullptr, 0);
      return true;
    }
    return false;
  }

  static bool isTagged(const char* text) {
    for (int i = 0; i < 2; i++) if (!(text[i] >= '0' && text[i] <= '9') && !(text[i] >= 'a' && text[i] <= 'z')) return false;
    return text[2] == '|';
  }

 private:
  // What was sent, for as long as a reply may come. `current`: one still answers the step.
  struct Sent {
    bool used, line, current;
    uint8_t key[kNodeKeySize];
    uint32_t tag;
    char tag_text[2];
    uint32_t until;
  };
  static const uint8_t kSent = 12;

  static void setData(StepReply& r, const uint8_t* data, size_t size) {
    r.size = (uint8_t)(size < sizeof(r.data) ? size : sizeof(r.data));
    memcpy(r.data, data, r.size);
  }

  Sent* findRequest(const uint8_t* key, uint32_t tag, uint32_t now) {
    for (Sent& s : _sent_ones) {
      if (s.used && !s.line && s.tag == tag && (int32_t)(now - s.until) < 0 && memcmp(s.key, key, kNodeKeySize) == 0) return &s;
    }
    return nullptr;
  }

  void take(Step::Kind kind, const char* text, const uint8_t* data, size_t size) {
    for (Sent& s : _sent_ones) s.current = false;   // a second reply to the same thing is not needed
    const bool waiting = _open && _step.kind == kind;
    StepReply& r = waiting ? _reply : _late_reply;
    r = StepReply();
    r.known = true;
    if (text) snprintf(r.text, sizeof(r.text), "%s", text);
    else setData(r, data, size);
    if (waiting) _has_reply = true;
    else _late = true;                              // for the next try
  }

  void lateLogin(uint32_t now) {
    memcpy(_late_key, _step.key, sizeof(_late_key));
    _late_until = now + kMaxReplyMs;
  }

  // The reply to the try before, which came after that was given up.
  bool takeLate() {
    if (!_step.again) return false;
    if (_step.kind == Step::Login ? !_late_login : !_late) return false;
    _reply = _step.kind == Step::Login ? _late_login_reply : _late_reply;
    _late = _late && _step.kind == Step::Login;
    _late_login = _late_login && _step.kind != Step::Login;
    return _has_reply = true;
  }

  // False: it has to wait. Otherwise it is sent, or over.
  bool send(AirHost& host, uint32_t now) {
    uint32_t estimate = 0, tag = 0;
    NodeRoute route;
    bool ok = false;
    // Two logins at once with one repeater: nobody could tell whose reply it is.
    if (_step.kind == Step::Login && host.appLoginOpen(_step.key)) return false;
    if (!host.airContact(_step.key, true, nullptr, route)) {
      _reply.outcome = StepReply::NoContact;
      return _has_reply = true;
    }
    if (_step.kind == Step::Login) ok = host.airLogin(_step.key, _step.line, estimate);
    else if (_step.kind == Step::Request) ok = host.airRequest(_step.key, (const uint8_t*)_step.line, _step.size, tag, estimate);
    else ok = host.airLine(_step.key, _step.line, _step.attempt, estimate);
    if (_step.kind == Step::Login) wipeMemory(_step.line, sizeof(_step.line));
    if (!ok) _reply.outcome = StepReply::NotSent;
    if (!ok || _step.kind == Step::Tell) return _has_reply = true;
    _sent = true;
    _until = now + replyWindow(estimate);
    if (_step.kind != Step::Login) {
      Sent& s = _sent_ones[_next_sent];
      _next_sent = (_next_sent + 1) % kSent;
      s.used = s.current = true;
      s.line = _step.kind == Step::Ask;
      memcpy(s.key, _step.key, sizeof(s.key));
      s.tag = tag;
      memset(s.tag_text, 0, sizeof(s.tag_text));
      if (s.line && isTagged(_step.line)) memcpy(s.tag_text, _step.line, 2);
      s.until = now + kRememberMs;
    }
    return true;
  }

  // The radio's estimate leaves little room for a busy repeater.
  static uint32_t replyWindow(uint32_t estimate) {
    if (estimate > kMaxReplyMs) return kMaxReplyMs;
    const uint32_t ms = estimate + estimate / 2 + 3000;
    return ms < kMinReplyMs ? kMinReplyMs : ms > kMaxReplyMs ? kMaxReplyMs : ms;
  }

  void close() {
    _open = _sent = _has_reply = false;
    wipeMemory(_step.line, sizeof(_step.line));
  }

  Step _step;
  StepReply _reply;
  bool _open = false, _sent = false, _has_reply = false;
  uint32_t _until = 0;
  Sent _sent_ones[kSent];
  uint8_t _next_sent = 0;
  StepReply _late_reply, _late_login_reply;
  bool _late = false, _late_login = false;
  uint8_t _late_key[kNodeKeySize] = {0};
  uint32_t _late_until = 0;
};

}  // namespace atalaya
