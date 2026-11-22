#include <gtest/gtest.h>

#include <ed_25519.h>

#include <set>
#include <string>
#include <vector>

#include "helpers/MeshTenderTx.h"

using namespace MeshTenderTx;

namespace {

const uint32_t kNow = 1790000000UL;  // 2026-09-21

struct Key {
  uint8_t pub[32];
  uint8_t prv[64];
  explicit Key(uint8_t seed_byte) {
    uint8_t seed[32];
    memset(seed, seed_byte, sizeof(seed));
    ed25519_create_keypair(pub, prv, seed);
  }
};

const Key& serverKey() { static Key k(0x11); return k; }
const Key& observerKey() { static Key k(0x22); return k; }
const Key& otherObserverKey() { static Key k(0x33); return k; }
const Key& strangerKey() { static Key k(0x44); return k; }

class FakeEnv : public Env {
public:
  bool synced = true;
  uint32_t clock = kNow;
  std::set<std::string> admins;
  int verify_calls = 0;

  FakeEnv() { addAdmin(serverKey().pub); }
  void addAdmin(const uint8_t* pub) { admins.insert(std::string((const char*)pub, 32)); }

  bool clockSynced() override { return synced; }
  uint32_t now() override { return clock; }
  bool isAdmin(const uint8_t* pub) override {
    return admins.count(std::string((const char*)pub, 32)) > 0;
  }
  bool verify(const uint8_t* pub, const uint8_t* sig, const uint8_t* msg, size_t len) override {
    verify_calls++;
    return ed25519_verify(sig, msg, len, pub) == 1;
  }
};

void putU32(std::vector<uint8_t>& v, size_t off, uint32_t x) {
  v[off] = x & 0xFF;
  v[off + 1] = (x >> 8) & 0xFF;
  v[off + 2] = (x >> 16) & 0xFF;
  v[off + 3] = (x >> 24) & 0xFF;
}

std::vector<uint8_t> packetOfLen(size_t n) {
  std::vector<uint8_t> p(n);
  for (size_t i = 0; i < n; i++) p[i] = (uint8_t)(i * 7 + 1);
  return p;
}

// A signed frame, the way MeshTender builds one.
std::vector<uint8_t> makeFrame(const std::vector<uint8_t>& packet, uint32_t id = 42,
                               uint32_t ts = kNow, const Key& signer = serverKey(),
                               const Key& target = observerKey(), uint8_t version = 1,
                               uint8_t flags = 0) {
  std::vector<uint8_t> f(kHeaderLen + packet.size() + kSigLen);
  f[0] = version;
  f[1] = flags;
  putU32(f, 2, id);
  putU32(f, 6, ts);
  memcpy(&f[10], signer.pub, 32);
  f[42] = (uint8_t)packet.size();
  memcpy(&f[kHeaderLen], packet.data(), packet.size());
  uint8_t msg[kMaxSignedLen];
  size_t len = buildSignedMessage(target.pub, f.data(), (uint8_t)packet.size(), msg);
  ed25519_sign(&f[kHeaderLen + packet.size()], msg, len, signer.pub, signer.prv);
  return f;
}

Result run(const std::vector<uint8_t>& frame, FakeEnv& env, const ReplayRing& ring,
           Frame* out = nullptr, const Key& self = observerKey()) {
  return check(frame.data(), frame.size(), self.pub, env, ring, out);
}

}  // namespace

TEST(MeshTenderTx, ValidFrameIsAcceptedAndParsed) {
  FakeEnv env;
  ReplayRing ring;
  auto packet = packetOfLen(20);
  auto frame = makeFrame(packet, 0xA1B2C3D4);
  Frame f;
  ASSERT_EQ(Result::Ok, run(frame, env, ring, &f));
  EXPECT_EQ(0xA1B2C3D4u, f.request_id);
  EXPECT_EQ(kNow, f.timestamp);
  EXPECT_EQ(20, f.packet_len);
  EXPECT_EQ(0, memcmp(packet.data(), f.packet, packet.size()));
  EXPECT_EQ(0, memcmp(serverKey().pub, f.signer, 32));
  EXPECT_EQ(frame.data() + kHeaderLen + 20, f.sig);
}

TEST(MeshTenderTx, BoundaryPacketLengths) {
  FakeEnv env;
  ReplayRing ring;
  EXPECT_EQ(Result::Ok, run(makeFrame(packetOfLen(1)), env, ring));
  auto max = makeFrame(packetOfLen(255));
  EXPECT_EQ(kMaxFrameLen, max.size());
  EXPECT_EQ(Result::Ok, run(max, env, ring));

  // N = 0: a frame with no packet.
  auto empty = makeFrame(packetOfLen(1));
  empty[42] = 0;
  empty.erase(empty.begin() + kHeaderLen);
  EXPECT_EQ(Result::BadFrame, run(empty, env, ring));

  // N = 256 can't be encoded in the length byte; a 363-byte frame is too long
  // for any N.
  auto too_long = makeFrame(packetOfLen(255));
  too_long.push_back(0);
  EXPECT_EQ(Result::BadFrame, run(too_long, env, ring));
}

TEST(MeshTenderTx, TruncatedAndTrailingBytesAreBadFrames) {
  FakeEnv env;
  ReplayRing ring;
  auto frame = makeFrame(packetOfLen(10));
  auto truncated = frame;
  truncated.pop_back();
  EXPECT_EQ(Result::BadFrame, run(truncated, env, ring));
  auto trailing = frame;
  trailing.push_back(0);
  EXPECT_EQ(Result::BadFrame, run(trailing, env, ring));
  std::vector<uint8_t> header_only(frame.begin(), frame.begin() + kHeaderLen - 1);
  EXPECT_EQ(Result::BadFrame, run(header_only, env, ring));
  EXPECT_EQ(Result::BadFrame, check(nullptr, 0, observerKey().pub, env, ring, nullptr));
  EXPECT_EQ(0, env.verify_calls);
}

TEST(MeshTenderTx, VersionAndFlags) {
  FakeEnv env;
  ReplayRing ring;
  EXPECT_EQ(Result::UnsupportedVersion, run(makeFrame(packetOfLen(5), 1, kNow, serverKey(), observerKey(), 2), env, ring));
  EXPECT_EQ(Result::BadFrame, run(makeFrame(packetOfLen(5), 1, kNow, serverKey(), observerKey(), 1, 0x01), env, ring));
  // Length is checked before version.
  auto bad_both = makeFrame(packetOfLen(5), 1, kNow, serverKey(), observerKey(), 2);
  bad_both.push_back(0);
  EXPECT_EQ(Result::BadFrame, run(bad_both, env, ring));
}

TEST(MeshTenderTx, ClockMustBeSynced) {
  FakeEnv env;
  ReplayRing ring;
  env.synced = false;
  EXPECT_EQ(Result::ClockUnsynced, run(makeFrame(packetOfLen(5)), env, ring));
}

TEST(MeshTenderTx, SkewOfSixtySecondsIsTheLimit) {
  FakeEnv env;
  ReplayRing ring;
  EXPECT_EQ(Result::Ok, run(makeFrame(packetOfLen(5), 1, kNow + 60), env, ring));
  EXPECT_EQ(Result::Ok, run(makeFrame(packetOfLen(5), 2, kNow - 60), env, ring));
  EXPECT_EQ(Result::Stale, run(makeFrame(packetOfLen(5), 3, kNow + 61), env, ring));
  EXPECT_EQ(Result::Stale, run(makeFrame(packetOfLen(5), 4, kNow - 61), env, ring));
}

TEST(MeshTenderTx, SignerMustBeAdmin) {
  FakeEnv env;
  ReplayRing ring;
  auto frame = makeFrame(packetOfLen(5), 1, kNow, strangerKey());
  EXPECT_EQ(Result::NotAdmin, run(frame, env, ring));
  EXPECT_EQ(0, env.verify_calls);  // cheap checks first
  env.addAdmin(strangerKey().pub);
  EXPECT_EQ(Result::Ok, run(frame, env, ring));
}

TEST(MeshTenderTx, FrameSignedForAnotherObserverIsRejected) {
  FakeEnv env;
  ReplayRing ring;
  auto for_other = makeFrame(packetOfLen(5), 1, kNow, serverKey(), otherObserverKey());
  EXPECT_EQ(Result::BadSignature, run(for_other, env, ring));
  EXPECT_EQ(Result::Ok, run(for_other, env, ring, nullptr, otherObserverKey()));
}

TEST(MeshTenderTx, TamperedFrameFailsSignature) {
  FakeEnv env;
  ReplayRing ring;
  auto frame = makeFrame(packetOfLen(30));
  frame[kHeaderLen + 3] ^= 0x01;  // packet byte
  EXPECT_EQ(Result::BadSignature, run(frame, env, ring));
  frame = makeFrame(packetOfLen(30));
  frame[2] ^= 0x01;  // request id
  EXPECT_EQ(Result::BadSignature, run(frame, env, ring));
  frame = makeFrame(packetOfLen(30));
  frame.back() ^= 0x01;  // signature
  EXPECT_EQ(Result::BadSignature, run(frame, env, ring));
}

TEST(MeshTenderTx, AcceptedSignatureIsAReplay) {
  FakeEnv env;
  ReplayRing ring;
  Frame f;
  auto frame = makeFrame(packetOfLen(12));
  ASSERT_EQ(Result::Ok, run(frame, env, ring, &f));
  // check() doesn't record it; the caller does once the packet is queued.
  EXPECT_EQ(Result::Ok, run(frame, env, ring));
  ring.add(f.sig);
  EXPECT_EQ(Result::Replay, run(frame, env, ring));
  EXPECT_EQ(Result::Ok, run(makeFrame(packetOfLen(12), 43), env, ring));
}

TEST(MeshTenderTx, ReplayRingForgetsAfterSixtyFour) {
  ReplayRing ring;
  uint8_t first[64] = {1, 2, 3, 4, 5, 6, 7, 8};
  ring.add(first);
  for (int i = 0; i < ReplayRing::kSize - 1; i++) {
    uint8_t sig[64] = {0};
    sig[0] = 0xF0;
    sig[1] = (uint8_t)i;
    ring.add(sig);
    EXPECT_TRUE(ring.contains(first));
  }
  uint8_t last[64] = {0xEE};
  ring.add(last);
  EXPECT_FALSE(ring.contains(first));
  EXPECT_TRUE(ring.contains(last));
}

TEST(MeshTenderTx, PeekRequestId) {
  auto frame = makeFrame(packetOfLen(5), 0x01020304);
  EXPECT_EQ(0x01020304u, peekRequestId(frame.data(), frame.size()));
  EXPECT_EQ(0x01020304u, peekRequestId(frame.data(), 6));
  EXPECT_EQ(0u, peekRequestId(frame.data(), 5));
  EXPECT_EQ(0u, peekRequestId(nullptr, 100));
}

TEST(MeshTenderTx, SignedMessageLayout) {
  auto frame = makeFrame(packetOfLen(3));
  uint8_t msg[kMaxSignedLen];
  size_t len = buildSignedMessage(observerKey().pub, frame.data(), 3, msg);
  ASSERT_EQ(4u + 32u + 43u + 3u, len);
  EXPECT_EQ(0, memcmp(msg, "MTTX", 4));
  EXPECT_EQ(0, memcmp(msg + 4, observerKey().pub, 32));
  EXPECT_EQ(0, memcmp(msg + 36, frame.data(), 46));
}

TEST(MeshTenderTx, ResultJson) {
  char buf[96];
  ASSERT_GT(formatResult(buf, sizeof(buf), 7, Result::Ok), 0u);
  EXPECT_STREQ("{\"v\":1,\"id\":7,\"ok\":true}", buf);
  ASSERT_GT(formatResult(buf, sizeof(buf), 4294967295UL, Result::NotAdmin), 0u);
  EXPECT_STREQ("{\"v\":1,\"id\":4294967295,\"ok\":false,\"error\":\"not_admin\"}", buf);
  EXPECT_EQ(0u, formatResult(buf, 10, 7, Result::Ok));
}

TEST(MeshTenderTx, EveryResultHasAProtocolCode) {
  const Result all[] = {Result::Ok, Result::BadFrame, Result::UnsupportedVersion,
                        Result::ClockUnsynced, Result::Stale, Result::NotAdmin,
                        Result::BadSignature, Result::Replay, Result::Busy, Result::BadPacket};
  const char* expected[] = {"ok", "bad_frame", "unsupported_version", "clock_unsynced",
                            "stale", "not_admin", "bad_signature", "replay", "busy",
                            "bad_packet"};
  for (size_t i = 0; i < sizeof(all) / sizeof(all[0]); i++) {
    EXPECT_STREQ(expected[i], resultCode(all[i]));
  }
}

int main(int argc, char** argv) {
  ::testing::InitGoogleTest(&argc, argv);
  return RUN_ALL_TESTS();
}
