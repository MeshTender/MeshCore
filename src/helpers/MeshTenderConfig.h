#pragma once

// MeshTender's persisted settings and CLI syntax. Pure and host-testable; the
// device side (MeshTenderRelay) reads and writes the file.
//
// /meshtender.json holds:
//   tx_slots   the MQTT slots (1-based, as in `mqttN`) on which MeshTender may
//              send TX frames. Off for every slot until the owner turns it on
//              with `set mqttN.meshtender on`.
//   admin_key  the server key last added to the ACL as admin. Recording the
//              key rather than a flag means a build with a different key (dev
//              vs production) adds its own key once, while a key the owner
//              removed stays removed.
//
// Kept in our own file rather than upstream's MQTT prefs so upstream's prefs
// format, codec and migrations stay untouched. A missing or unreadable file
// means nothing enabled and nothing provisioned yet.

#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

namespace MeshTenderConfig {

static const char kPath[] = "/meshtender.json";
static const int kMaxSlots = 6;  // MAX_MQTT_SLOTS

struct State {
  uint8_t tx_mask;     // bit i = slot index i (mqtt(i+1))
  char admin_key[65];  // hex, or empty
};

static inline bool txEnabled(const State& s, int index) {
  return index >= 0 && index < kMaxSlots && (s.tx_mask & (1u << index)) != 0;
}

static inline void setTx(State* s, int index, bool on) {
  if (index < 0 || index >= kMaxSlots) return;
  if (on) {
    s->tx_mask |= (uint8_t)(1u << index);
  } else {
    s->tx_mask &= (uint8_t)~(1u << index);
  }
}

static inline bool adminNeeded(const State& s, const char* server_key_hex) {
  return strcasecmp(s.admin_key, server_key_hex) != 0;
}

static inline void setAdminKey(State* s, const char* server_key_hex) {
  strncpy(s->admin_key, server_key_hex, sizeof(s->admin_key) - 1);
  s->admin_key[sizeof(s->admin_key) - 1] = '\0';
}

static inline size_t formatState(const State& s, char* out, size_t out_size) {
  char slots[3 * kMaxSlots + 1] = {0};
  size_t used = 0;
  for (int i = 0; i < kMaxSlots; i++) {
    if (!txEnabled(s, i)) continue;
    used += (size_t)snprintf(slots + used, sizeof(slots) - used, "%s%d", used ? "," : "", i + 1);
  }
  int n = snprintf(out, out_size, "{\"v\":1,\"tx_slots\":[%s],\"admin_key\":\"%s\"}\n", slots,
                   s.admin_key);
  return (n > 0 && (size_t)n < out_size) ? (size_t)n : 0;
}

static inline State parseState(const char* json) {
  State s = {0, {0}};
  if (json == nullptr) return s;

  const char* p = strstr(json, "\"tx_slots\"");
  if (p != nullptr && (p = strchr(p, '[')) != nullptr) {
    p++;
    while (*p && *p != ']') {
      if (*p >= '1' && *p <= '9') {
        char* end;
        long slot = strtol(p, &end, 10);
        if (slot >= 1 && slot <= kMaxSlots) setTx(&s, (int)slot - 1, true);
        p = end;
      } else {
        p++;
      }
    }
  }

  p = strstr(json, "\"admin_key\"");
  if (p != nullptr && (p = strchr(p + 11, '"')) != nullptr) {
    p++;
    size_t len = strspn(p, "0123456789abcdefABCDEF");
    if (len == 64 && p[len] == '"') {
      memcpy(s.admin_key, p, len);
      s.admin_key[len] = '\0';
    }
  }
  return s;
}

// The commands MeshTender adds to the CLI. Slots are 1-based, as in mqttN.
enum class CommandKind : uint8_t {
  None,    // not ours
  Status,  // meshtender
  Get,     // get mqttN.meshtender
  Set,     // set mqttN.meshtender on|off
  BadSet,  // set mqttN.meshtender <anything else>
};

struct Command {
  CommandKind kind;
  int slot;  // 1-based
  bool on;
};

static inline Command parseCommand(const char* cmd) {
  Command c = {CommandKind::None, 0, false};
  if (cmd == nullptr) return c;
  if (strcmp(cmd, "meshtender") == 0) {
    c.kind = CommandKind::Status;
    return c;
  }
  const bool is_set = strncmp(cmd, "set mqtt", 8) == 0;
  const bool is_get = strncmp(cmd, "get mqtt", 8) == 0;
  if (!is_set && !is_get) return c;
  const char* p = cmd + 8;
  if (*p < '1' || *p > '9' || p[1] != '.') return c;
  const int slot = *p - '0';
  p += 2;
  static const char kKey[] = "meshtender";
  if (strncmp(p, kKey, sizeof(kKey) - 1) != 0) return c;
  p += sizeof(kKey) - 1;
  c.slot = slot;
  if (is_get) {
    if (*p != '\0') return c;
    c.kind = CommandKind::Get;
    return c;
  }
  if (*p != ' ') {
    c.kind = (*p == '\0') ? CommandKind::BadSet : CommandKind::None;
    return c;
  }
  p++;
  if (strcmp(p, "on") == 0) {
    c.kind = CommandKind::Set;
    c.on = true;
  } else if (strcmp(p, "off") == 0) {
    c.kind = CommandKind::Set;
    c.on = false;
  } else {
    c.kind = CommandKind::BadSet;
  }
  return c;
}

}  // namespace MeshTenderConfig
