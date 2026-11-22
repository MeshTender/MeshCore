#pragma once

// MeshTender TX relay: the device side.
//
// On any MQTT slot where the owner has turned it on (`set mqttN.meshtender on`),
// the observer subscribes to meshtender/v1/<KEY>/tx. MeshTender publishes
// signed TX frames there (see MeshTenderTx.h); this file checks them,
// transmits the packet unchanged, and reports the outcome on
// meshtender/v1/<KEY>/txresult on the same slot.
//
// On first boot it also adds MeshTender's server key (MESHTENDER_SERVER_PUBKEY,
// set by the build) to the ACL as an admin. Settings live in /meshtender.json
// (see MeshTenderConfig.h).
//
// Upstream files call in at a few hook points, each running in one context:
//   begin()           MyMesh::begin(), Core 1, after the ACL loads
//   loop()            MyMesh::loop(), Core 1, where the dispatcher lives
//   handleCommand()   MyMesh::handleCommand(), Core 1
//   onSlotConnected() MQTTBridge task, Core 0, after a slot connects
//   serviceSlot()     MQTTBridge task, Core 0, every loop for every slot
// The esp-mqtt event task only copies a frame into a one-deep queue; the mesh
// loop does the checks and the transmit; the bridge task subscribes and
// publishes results.

#if defined(WITH_MQTT_BRIDGE) && defined(ESP_PLATFORM)

#include <Mesh.h>
#include <helpers/ClientACL.h>
#include <helpers/IdentityStore.h>

class PsychicMqttClient;

namespace MeshTenderRelay {

void begin(FILESYSTEM* fs, ClientACL& acl, const mesh::LocalIdentity& self,
           bool (*acl_save_filter)(ClientInfo*) = nullptr);

void loop(mesh::Mesh& mesh, mesh::MeshTables& tables, ClientACL& acl, const mesh::LocalIdentity& self);

// Handles `meshtender`, `get mqttN.meshtender` and `set mqttN.meshtender on|off`.
// Returns true if the command was ours.
bool handleCommand(const char* command, char* reply);

void onSlotConnected(int index);

void serviceSlot(int index, PsychicMqttClient* client, bool connected, const char* device_id);

}  // namespace MeshTenderRelay

#endif
