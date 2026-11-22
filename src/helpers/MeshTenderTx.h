#pragma once

// MeshTender TX relay, protocol v1: frame parser and check pipeline.
//
// MeshTender builds and signs a MeshCore packet on its server, wraps it in a
// signed frame, and publishes it to meshtender/v1/<KEY>/tx. The observer checks
// the frame here and transmits the packet unchanged.
//
// Pure and host-testable: no Arduino, ESP or MQTT includes. Everything the
// checks need from the device (clock, ACL, signature verification) comes in
// through MeshTenderTx::Env.
//
// Frame layout (little-endian):
//   0   1   version = 0x01
//   1   1   flags = 0x00
//   2   4   request id (echoed in the result)
//   6   4   timestamp, Unix seconds
//   10  32  signer public key (MeshTender's server identity)
//   42  1   packet length N, 1..255
//   43  N   raw MeshCore packet (Packet::writeTo format)
//   43+N 64 Ed25519 signature over "MTTX" + target public key + frame[0 : 43+N]

#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

namespace MeshTenderTx {

static const uint8_t kVersion = 1;
static const size_t kKeyLen = 32;
static const size_t kSigLen = 64;
static const size_t kHeaderLen = 43;                      // up to and including N
static const size_t kOverhead = kHeaderLen + kSigLen;     // 107
static const size_t kMaxPacketLen = 255;                  // MAX_TRANS_UNIT
static const size_t kMaxFrameLen = kOverhead + kMaxPacketLen;  // 362
static const uint32_t kMaxSkewSecs = 60;
static const size_t kSignedPrefixLen = 4 + kKeyLen;       // "MTTX" + target key
static const size_t kMaxSignedLen = kSignedPrefixLen + kHeaderLen + kMaxPacketLen;  // 334

enum class Result : uint8_t {
  Ok,
  BadFrame,
  UnsupportedVersion,
  ClockUnsynced,
  Stale,
  NotAdmin,
  BadSignature,
  Replay,
  Busy,
  BadPacket,
};

// The error codes MeshTender sees in txresult. Part of the protocol.
static inline const char* resultCode(Result r) {
  switch (r) {
    case Result::Ok:                 return "ok";
    case Result::BadFrame:           return "bad_frame";
    case Result::UnsupportedVersion: return "unsupported_version";
    case Result::ClockUnsynced:      return "clock_unsynced";
    case Result::Stale:              return "stale";
    case Result::NotAdmin:           return "not_admin";
    case Result::BadSignature:       return "bad_signature";
    case Result::Replay:             return "replay";
    case Result::Busy:               return "busy";
    case Result::BadPacket:          return "bad_packet";
  }
  return "bad_frame";
}

// What the checks need from the device.
class Env {
public:
  virtual ~Env() {}
  virtual bool clockSynced() = 0;
  virtual uint32_t now() = 0;
  virtual bool isAdmin(const uint8_t* pub_key) = 0;
  virtual bool verify(const uint8_t* pub_key, const uint8_t* sig,
                      const uint8_t* msg, size_t msg_len) = 0;
};

// A parsed frame. Pointers point into the caller's buffer.
struct Frame {
  uint32_t request_id;
  uint32_t timestamp;
  const uint8_t* signer;
  const uint8_t* packet;
  uint8_t packet_len;
  const uint8_t* sig;
};

static inline uint32_t readU32(const uint8_t* p) {
  return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

// The request id, if the frame is long enough to carry one (else 0), so even a
// rejected frame can be answered with the id MeshTender chose.
static inline uint32_t peekRequestId(const uint8_t* buf, size_t len) {
  return (buf != nullptr && len >= 6) ? readU32(buf + 2) : 0;
}

// Remembers the first 8 bytes of the last 64 accepted signatures.
class ReplayRing {
public:
  static const int kSize = 64;
  static const size_t kPrefixLen = 8;

  ReplayRing() : _count(0), _next(0) { memset(_entries, 0, sizeof(_entries)); }

  bool contains(const uint8_t* sig) const {
    for (int i = 0; i < _count; i++) {
      if (memcmp(_entries[i], sig, kPrefixLen) == 0) return true;
    }
    return false;
  }

  void add(const uint8_t* sig) {
    memcpy(_entries[_next], sig, kPrefixLen);
    _next = (_next + 1) % kSize;
    if (_count < kSize) _count++;
  }

private:
  uint8_t _entries[kSize][kPrefixLen];
  int _count;
  int _next;
};

// Check 2 and 3: length, version, flags.
static inline Result parse(const uint8_t* buf, size_t len, Frame* out) {
  if (buf == nullptr || len < kHeaderLen) return Result::BadFrame;
  const uint8_t n = buf[kHeaderLen - 1];
  if (n == 0 || len != kOverhead + n) return Result::BadFrame;
  if (buf[0] != kVersion) return Result::UnsupportedVersion;
  if (buf[1] != 0) return Result::BadFrame;
  if (out) {
    out->request_id = readU32(buf + 2);
    out->timestamp = readU32(buf + 6);
    out->signer = buf + 10;
    out->packet_len = n;
    out->packet = buf + kHeaderLen;
    out->sig = buf + kHeaderLen + n;
  }
  return Result::Ok;
}

// The bytes the signature covers. `out` must hold kMaxSignedLen bytes.
static inline size_t buildSignedMessage(const uint8_t* target_pub_key, const uint8_t* frame,
                                        uint8_t packet_len, uint8_t* out) {
  memcpy(out, "MTTX", 4);
  memcpy(out + 4, target_pub_key, kKeyLen);
  const size_t body = kHeaderLen + packet_len;
  memcpy(out + kSignedPrefixLen, frame, body);
  return kSignedPrefixLen + body;
}

// Checks 2 to 7, in protocol order. Does not record the signature as seen:
// call ring.add(frame.sig) only once the packet is actually queued.
static inline Result check(const uint8_t* buf, size_t len, const uint8_t* target_pub_key,
                           Env& env, const ReplayRing& ring, Frame* out) {
  Frame f;
  Result r = parse(buf, len, &f);
  if (r != Result::Ok) return r;

  if (!env.clockSynced()) return Result::ClockUnsynced;
  const uint32_t now = env.now();
  const uint32_t skew = (f.timestamp > now) ? f.timestamp - now : now - f.timestamp;
  if (skew > kMaxSkewSecs) return Result::Stale;

  if (!env.isAdmin(f.signer)) return Result::NotAdmin;

  uint8_t msg[kMaxSignedLen];
  const size_t msg_len = buildSignedMessage(target_pub_key, buf, f.packet_len, msg);
  if (!env.verify(f.signer, f.sig, msg, msg_len)) return Result::BadSignature;

  if (ring.contains(f.sig)) return Result::Replay;

  if (out) *out = f;
  return Result::Ok;
}

// The txresult JSON. Returns the length written, or 0 if it didn't fit.
static inline size_t formatResult(char* out, size_t out_size, uint32_t request_id, Result r) {
  int n;
  if (r == Result::Ok) {
    n = snprintf(out, out_size, "{\"v\":1,\"id\":%lu,\"ok\":true}", (unsigned long)request_id);
  } else {
    n = snprintf(out, out_size, "{\"v\":1,\"id\":%lu,\"ok\":false,\"error\":\"%s\"}",
                 (unsigned long)request_id, resultCode(r));
  }
  return (n > 0 && (size_t)n < out_size) ? (size_t)n : 0;
}

}  // namespace MeshTenderTx
