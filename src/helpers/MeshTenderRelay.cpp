#include "MeshTenderRelay.h"

#if defined(WITH_MQTT_BRIDGE) && defined(ESP_PLATFORM)

#include <Arduino.h>
#include <PsychicMqttClient.h>
#include <freertos/FreeRTOS.h>
#include <freertos/queue.h>
#include <mqtt_client.h>
#include <stdint.h>
#include <string.h>
#include <atomic>

#include "MeshTenderConfig.h"
#include "MeshTenderTx.h"
#include "MQTTPresets.h"

// Set by the build from .mise/config.toml (MISE_ENV=dev picks up overrides).
#ifndef MESHTENDER_SERVER_PUBKEY
#error "MESHTENDER_SERVER_PUBKEY is not set: build inside the mise environment (see MESHTENDER.md)"
#endif
static_assert(sizeof(MESHTENDER_SERVER_PUBKEY) == 65, "MESHTENDER_SERVER_PUBKEY must be 64 hex characters");

namespace MeshTenderRelay {

namespace {

using MeshTenderTx::Result;

static_assert(RUNTIME_MQTT_SLOTS <= MeshTenderConfig::kMaxSlots, "slot mask too small");

// Any RTC time before this can't be NTP time (same floor the bridge uses).
const uint32_t kMinValidEpoch = 1767225600UL;  // 2026-01-01 UTC
const unsigned long kSubscribeRetryMs = 10000;

struct FrameItem {
  uint8_t slot;
  uint16_t len;
  uint8_t buf[MeshTenderTx::kMaxFrameLen];
};

struct ResultItem {
  uint32_t request_id;
  Result result;
};

// esp-mqtt event task -> mesh loop. One deep, shared by all slots: MeshTender
// sends one frame at a time.
QueueHandle_t s_frames = nullptr;
// Event task and mesh loop -> bridge task, one queue per slot so each result
// goes back out on the slot its frame came in on.
QueueHandle_t s_results[RUNTIME_MQTT_SLOTS] = {};

// Which slots the owner has turned on. Written by the CLI (Core 1), read by
// the bridge task and the esp-mqtt event task.
std::atomic<uint8_t> s_tx_mask{0};

// Written by the bridge task before the data handler is first registered and
// read by the handler afterwards. The device key never changes.
char s_tx_topic[96] = {0};
size_t s_tx_topic_len = 0;

// Bridge task (Core 0) only; read by the CLI for display.
volatile bool s_subscribed[RUNTIME_MQTT_SLOTS] = {};
unsigned long s_last_subscribe_ms[RUNTIME_MQTT_SLOTS] = {};

// Mesh loop / CLI (Core 1) only.
FILESYSTEM* s_fs = nullptr;
MeshTenderConfig::State s_state = {0, {0}};
MeshTenderTx::ReplayRing s_ring;

// Status counters for the CLI. Single-word writes, read for display only.
volatile uint32_t s_relayed = 0;
volatile uint32_t s_rejected = 0;
volatile Result s_last_result = Result::Ok;
volatile bool s_has_last = false;

void postResult(int slot, uint32_t request_id, Result r) {
  if (r == Result::Ok) {
    s_relayed++;
  } else {
    s_rejected++;
  }
  s_last_result = r;
  s_has_last = true;
  if (slot < 0 || slot >= RUNTIME_MQTT_SLOTS || s_results[slot] == nullptr) return;
  ResultItem item = {request_id, r};
  if (xQueueSend(s_results[slot], &item, 0) != pdTRUE) {
    MESH_DEBUG_PRINTLN("MeshTender: result queue full, dropping result for %lu", (unsigned long)request_id);
  }
}

// esp-mqtt event task. Copy and return; the checks run on the mesh loop.
void onMqttData(void* arg, esp_event_base_t, int32_t, void* event_data) {
  const int slot = (int)(intptr_t)arg;
  esp_mqtt_event_handle_t event = (esp_mqtt_event_handle_t)event_data;
  if (event == nullptr || s_tx_topic_len == 0) return;
  if (slot < 0 || slot >= RUNTIME_MQTT_SLOTS || !(s_tx_mask.load() & (1u << slot))) return;
  // Only the first chunk carries the topic. A TX frame (<= 362 bytes) fits in
  // one event with the bridge's 896-byte client buffer; anything split is
  // larger than any valid frame.
  if (event->current_data_offset != 0) return;
  if ((size_t)event->topic_len != s_tx_topic_len ||
      memcmp(event->topic, s_tx_topic, s_tx_topic_len) != 0) {
    return;
  }
  if (event->retain) return;  // check 1: drop silently, no result

  const uint8_t* data = (const uint8_t*)event->data;
  const size_t len = event->data_len > 0 ? (size_t)event->data_len : 0;
  const uint32_t id = MeshTenderTx::peekRequestId(data, len);
  if (event->total_data_len != event->data_len || len > MeshTenderTx::kMaxFrameLen) {
    postResult(slot, id, Result::BadFrame);
    return;
  }
  if (s_frames == nullptr) return;

  FrameItem item;
  item.slot = (uint8_t)slot;
  item.len = (uint16_t)len;
  memcpy(item.buf, data, len);
  if (xQueueSend(s_frames, &item, 0) != pdTRUE) {
    postResult(slot, id, Result::Busy);
  }
}

class DeviceEnv : public MeshTenderTx::Env {
public:
  DeviceEnv(mesh::Mesh& mesh, ClientACL& acl) : _mesh(mesh), _acl(acl) {}

  bool clockSynced() override { return now() >= kMinValidEpoch; }
  uint32_t now() override { return _mesh.getRTCClock()->getCurrentTime(); }
  bool isAdmin(const uint8_t* pub_key) override {
    ClientInfo* c = _acl.getClient(pub_key, PUB_KEY_SIZE);
    return c != nullptr && c->isAdmin();
  }
  bool verify(const uint8_t* pub_key, const uint8_t* sig, const uint8_t* msg, size_t msg_len) override {
    return mesh::Identity(pub_key).verify(sig, msg, (int)msg_len);
  }

private:
  mesh::Mesh& _mesh;
  ClientACL& _acl;
};

MeshTenderConfig::State loadState(FILESYSTEM* fs) {
  char buf[160] = {0};
  if (fs->exists(MeshTenderConfig::kPath)) {
    File f = fs->open(MeshTenderConfig::kPath);
    if (f) {
      f.read((uint8_t*)buf, sizeof(buf) - 1);
      f.close();
    }
  }
  return MeshTenderConfig::parseState(buf);
}

bool saveState(FILESYSTEM* fs, const MeshTenderConfig::State& s) {
  if (fs == nullptr) return false;
  char buf[160];
  size_t len = MeshTenderConfig::formatState(s, buf, sizeof(buf));
  if (len == 0) return false;
  File f = fs->open(MeshTenderConfig::kPath, "w", true);
  if (!f) return false;
  bool ok = f.write((const uint8_t*)buf, len) == len;
  f.close();
  return ok;
}

}  // namespace

void begin(FILESYSTEM* fs, ClientACL& acl, const mesh::LocalIdentity& self,
           bool (*acl_save_filter)(ClientInfo*)) {
  s_fs = fs;
  if (s_frames == nullptr) s_frames = xQueueCreate(1, sizeof(FrameItem));
  for (int i = 0; i < RUNTIME_MQTT_SLOTS; i++) {
    if (s_results[i] == nullptr) s_results[i] = xQueueCreate(4, sizeof(ResultItem));
  }

  s_state = loadState(fs);
  s_tx_mask.store(s_state.tx_mask);

  if (MeshTenderConfig::adminNeeded(s_state, MESHTENDER_SERVER_PUBKEY)) {
    mesh::Identity server(MESHTENDER_SERVER_PUBKEY);
    if (acl.applyPermissions(self, server.pub_key, PUB_KEY_SIZE, PERM_ACL_ADMIN)) {
      acl.save(fs, acl_save_filter);
      MeshTenderConfig::setAdminKey(&s_state, MESHTENDER_SERVER_PUBKEY);
      if (saveState(fs, s_state)) {
        Serial.printf("MeshTender: added server key %.8s... as admin\n", MESHTENDER_SERVER_PUBKEY);
      } else {
        Serial.println("MeshTender: added server key as admin, but could not save /meshtender.json");
      }
    } else {
      Serial.println("MeshTender: could not add server key to the ACL");
    }
  }
}

void loop(mesh::Mesh& mesh, mesh::MeshTables& tables, ClientACL& acl, const mesh::LocalIdentity& self) {
  if (s_frames == nullptr) return;
  FrameItem item;
  if (xQueueReceive(s_frames, &item, 0) != pdTRUE) return;

  DeviceEnv env(mesh, acl);
  MeshTenderTx::Frame f;
  Result r = MeshTenderTx::check(item.buf, item.len, self.pub_key, env, s_ring, &f);
  uint32_t id = MeshTenderTx::peekRequestId(item.buf, item.len);

  if (r == Result::Ok) {
    // Transmit exactly the bytes MeshTender built: no sendFlood/sendDirect,
    // which would rewrite the route type and path.
    mesh::Packet* pkt = mesh.obtainNewPacket();
    if (pkt == nullptr) {
      r = Result::Busy;
    } else if (!pkt->readFrom(f.packet, f.packet_len)) {
      mesh.releasePacket(pkt);
      r = Result::BadPacket;
    } else {
      tables.markSeen(pkt);  // don't re-forward our own echo
      mesh.sendPacket(pkt, 1, 0);
      s_ring.add(f.sig);
    }
  }
  MESH_DEBUG_PRINTLN("MeshTender: MQTT%d request %lu -> %s", item.slot + 1, (unsigned long)id,
                     MeshTenderTx::resultCode(r));
  postResult(item.slot, id, r);
}

bool handleCommand(const char* command, char* reply) {
  using MeshTenderConfig::CommandKind;
  const MeshTenderConfig::Command c = MeshTenderConfig::parseCommand(command);
  if (c.kind == CommandKind::None) return false;

  if (c.kind == CommandKind::Status) {
    int used = snprintf(reply, 160, "tx:");
    bool any = false;
    for (int i = 0; i < RUNTIME_MQTT_SLOTS && used < 160; i++) {
      if (!MeshTenderConfig::txEnabled(s_state, i)) continue;
      used += snprintf(reply + used, 160 - used, " mqtt%d:%s", i + 1, s_subscribed[i] ? "sub" : "wait");
      any = true;
    }
    if (used < 160) {
      snprintf(reply + used, 160 - used, "%s | admin %s | ok %lu rej %lu last %s",
               any ? "" : " off", MeshTenderConfig::adminNeeded(s_state, MESHTENDER_SERVER_PUBKEY) ? "no" : "yes",
               (unsigned long)s_relayed, (unsigned long)s_rejected,
               s_has_last ? MeshTenderTx::resultCode(s_last_result) : "-");
    }
    return true;
  }
  if (c.kind == CommandKind::BadSet) {
    strcpy(reply, "Error: use 'set mqttN.meshtender on|off'");
    return true;
  }
  if (c.slot > RUNTIME_MQTT_SLOTS) {
    snprintf(reply, 160, "Error: this board has %d MQTT slots", RUNTIME_MQTT_SLOTS);
    return true;
  }
  const int index = c.slot - 1;
  if (c.kind == CommandKind::Get) {
    strcpy(reply, MeshTenderConfig::txEnabled(s_state, index) ? "> on" : "> off");
    return true;
  }

  // Set
  MeshTenderConfig::State next = s_state;
  MeshTenderConfig::setTx(&next, index, c.on);
  if (!saveState(s_fs, next)) {
    strcpy(reply, "Error: could not save /meshtender.json");
    return true;
  }
  s_state = next;
  s_tx_mask.store(s_state.tx_mask);  // the bridge task (un)subscribes on its next loop
  snprintf(reply, 160, "OK - MeshTender TX %s on mqtt%d", c.on ? "enabled" : "disabled", c.slot);
  return true;
}

void onSlotConnected(int index) {
  // A new session has no subscriptions: serviceSlot() subscribes again.
  if (index < 0 || index >= RUNTIME_MQTT_SLOTS) return;
  s_subscribed[index] = false;
  s_last_subscribe_ms[index] = 0;
}

void serviceSlot(int index, PsychicMqttClient* client, bool connected, const char* device_id) {
  if (index < 0 || index >= RUNTIME_MQTT_SLOTS) return;
  if (!connected || client == nullptr) {
    s_subscribed[index] = false;
    return;
  }
  if (device_id == nullptr || device_id[0] == '\0') return;

  if (s_tx_topic_len == 0) {
    int n = snprintf(s_tx_topic, sizeof(s_tx_topic), "meshtender/v1/%s/tx", device_id);
    if (n <= 0 || (size_t)n >= sizeof(s_tx_topic)) return;
    s_tx_topic_len = (size_t)n;
  }

  const bool want = (s_tx_mask.load() & (1u << index)) != 0;
  if (want && !s_subscribed[index]) {
    const unsigned long now = millis();
    if (s_last_subscribe_ms[index] == 0 || now - s_last_subscribe_ms[index] >= kSubscribeRetryMs) {
      s_last_subscribe_ms[index] = now;
      esp_mqtt_client_handle_t handle = client->getMqttClient();
      if (handle != nullptr) {
        // Registering the same handler again replaces the earlier registration,
        // so this is safe on every reconnect (and needed if the client was
        // recreated). The slot index rides along as the handler argument.
        esp_mqtt_client_register_event(handle, MQTT_EVENT_DATA, onMqttData, (void*)(intptr_t)index);
        s_subscribed[index] = client->subscribe(s_tx_topic, 1) >= 0;
        Serial.printf("MeshTender: MQTT%d %s %s\n", index + 1,
                      s_subscribed[index] ? "subscribed to" : "failed to subscribe to", s_tx_topic);
      }
    }
  } else if (!want && s_subscribed[index]) {
    client->unsubscribe(s_tx_topic);
    s_subscribed[index] = false;
    s_last_subscribe_ms[index] = 0;
    Serial.printf("MeshTender: MQTT%d unsubscribed from %s\n", index + 1, s_tx_topic);
  }

  if (s_results[index] == nullptr) return;
  char topic[100];
  int n = snprintf(topic, sizeof(topic), "meshtender/v1/%s/txresult", device_id);
  if (n <= 0 || (size_t)n >= sizeof(topic)) return;
  ResultItem item;
  while (xQueueReceive(s_results[index], &item, 0) == pdTRUE) {
    char json[96];
    size_t len = MeshTenderTx::formatResult(json, sizeof(json), item.request_id, item.result);
    if (len == 0) continue;
    if (client->publish(topic, 0, false, json, (int)len) < 0) {
      MESH_DEBUG_PRINTLN("MeshTender: MQTT%d failed to publish result", index + 1);
    }
  }
}

}  // namespace MeshTenderRelay

#endif
