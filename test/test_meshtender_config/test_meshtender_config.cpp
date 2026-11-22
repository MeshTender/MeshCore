#include <gtest/gtest.h>

#include "helpers/MeshTenderConfig.h"

using namespace MeshTenderConfig;

namespace {

const char* kKeyA = "a5ed2cccad241b25fb5f78213494a84ab6246dc9560f027c71f6cd377b5d78df";
const char* kKeyB = "3d8397163091e2e3a287f3023b264f9506d1ea5f51281f01bcc97232e4f00130";

}  // namespace

TEST(MeshTenderConfig, TxIsOffUntilEnabled) {
  State s = parseState(nullptr);
  for (int i = 0; i < kMaxSlots; i++) EXPECT_FALSE(txEnabled(s, i));
  setTx(&s, 1, true);
  setTx(&s, 3, true);
  EXPECT_TRUE(txEnabled(s, 1));
  EXPECT_TRUE(txEnabled(s, 3));
  EXPECT_FALSE(txEnabled(s, 0));
  setTx(&s, 1, false);
  EXPECT_FALSE(txEnabled(s, 1));
  EXPECT_TRUE(txEnabled(s, 3));
  setTx(&s, kMaxSlots, true);  // out of range: ignored
  setTx(&s, -1, true);
  EXPECT_EQ(1u << 3, s.tx_mask);
  EXPECT_FALSE(txEnabled(s, -1));
  EXPECT_FALSE(txEnabled(s, kMaxSlots));
}

TEST(MeshTenderConfig, StateRoundTrips) {
  char buf[160];
  for (uint8_t mask : {0x00, 0x01, 0x02, 0x05, 0x3F}) {
    for (const char* key : {"", kKeyA}) {
      State s = {mask, {0}};
      setAdminKey(&s, key);
      ASSERT_GT(formatState(s, buf, sizeof(buf)), 0u);
      State back = parseState(buf);
      EXPECT_EQ(mask, back.tx_mask) << buf;
      EXPECT_STREQ(key, back.admin_key) << buf;
    }
  }
  State s = {0x05, {0}};
  formatState(s, buf, sizeof(buf));
  EXPECT_STREQ("{\"v\":1,\"tx_slots\":[1,3],\"admin_key\":\"\"}\n", buf);
  EXPECT_EQ(0u, formatState(s, buf, 10));
}

TEST(MeshTenderConfig, MissingOrJunkStateMeansNothingSet) {
  for (const char* json : {"", "garbage", "{\"tx_slots\":[0,7,99]}", "{\"tx_slots\":2}",
                           "{\"admin_key\":\"abc\"}",
                           "{\"admin_key\":\"zz5ed2cccad241b25fb5f78213494a84ab6246dc9560f027c71f6cd377b5d78df\"}"}) {
    State s = parseState(json);
    EXPECT_EQ(0, s.tx_mask) << json;
    EXPECT_STREQ("", s.admin_key) << json;
  }
  State s = parseState("{ \"tx_slots\" : [ 2 , 6 ] , \"other\": 1 }");
  EXPECT_EQ((1u << 1) | (1u << 5), s.tx_mask);
}

TEST(MeshTenderConfig, AdminIsAddedOncePerServerKey) {
  State s = parseState(nullptr);
  EXPECT_TRUE(adminNeeded(s, kKeyA));
  setAdminKey(&s, kKeyA);
  EXPECT_FALSE(adminNeeded(s, kKeyA));  // owner removed it: stays removed
  EXPECT_FALSE(adminNeeded(s, "A5ED2CCCAD241B25FB5F78213494A84AB6246DC9560F027C71F6CD377B5D78DF"));
  EXPECT_TRUE(adminNeeded(s, kKeyB));   // a build with a different key adds its own
}

TEST(MeshTenderConfig, ParsesItsCommands) {
  Command c = parseCommand("meshtender");
  EXPECT_EQ(CommandKind::Status, c.kind);

  c = parseCommand("set mqtt2.meshtender on");
  EXPECT_EQ(CommandKind::Set, c.kind);
  EXPECT_EQ(2, c.slot);
  EXPECT_TRUE(c.on);

  c = parseCommand("set mqtt1.meshtender off");
  EXPECT_EQ(CommandKind::Set, c.kind);
  EXPECT_EQ(1, c.slot);
  EXPECT_FALSE(c.on);

  c = parseCommand("get mqtt3.meshtender");
  EXPECT_EQ(CommandKind::Get, c.kind);
  EXPECT_EQ(3, c.slot);

  EXPECT_EQ(CommandKind::BadSet, parseCommand("set mqtt2.meshtender yes").kind);
  EXPECT_EQ(CommandKind::BadSet, parseCommand("set mqtt2.meshtender").kind);
  EXPECT_EQ(CommandKind::BadSet, parseCommand("set mqtt2.meshtender ").kind);
}

TEST(MeshTenderConfig, LeavesOtherCommandsAlone) {
  for (const char* cmd : {"", "meshtenders", "set mqtt2.preset none", "get mqtt2.server",
                          "set mqtt0.meshtender on", "set mqttx.meshtender on",
                          "set mqtt10.meshtender on", "set mqtt2.meshtenderx on",
                          "get mqtt2.meshtender on", "set mqtt.meshtender on"}) {
    EXPECT_EQ(CommandKind::None, parseCommand(cmd).kind) << cmd;
  }
  EXPECT_EQ(CommandKind::None, parseCommand(nullptr).kind);
}

int main(int argc, char** argv) {
  ::testing::InitGoogleTest(&argc, argv);
  return RUN_ALL_TESTS();
}
