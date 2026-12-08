/// @file output_adapter.h
/// @brief Abstract interface for output adapters (WebSocket, MQTT, HA native API, Matter).
///
/// Adapters are thin, stateless translators. They:
/// - Read device state on demand (never cache it)
/// - Publish in their own format (MQTT topics, ESPHome entities, WS JSON, Matter attributes)
/// - Route commands FROM consumers back TO the registry
///
/// Adding a new output mode (e.g., Matter) = implementing this interface.
/// Zero changes to Layers 1-3.

#pragma once

#include "device.h"

namespace esphome::elero {

struct RfPacketInfo;  // Forward declaration (defined in elero.h)

class DeviceRegistry;  // Forward declaration
struct GroupStateSnapshot;

class OutputAdapter {
 public:
    virtual ~OutputAdapter() = default;

    /// Called once during ESPHome setup phase.
    /// @param registry The device registry (for CRUD, iteration, command routing)
    virtual void setup(DeviceRegistry &registry) = 0;

    /// Called every ESPHome loop iteration.
    virtual void loop() = 0;

    /// A device was added to the registry (activated from NVS or CRUD).
    virtual void on_device_added(const Device &dev) = 0;

    /// A device is about to be removed from the registry.
    virtual void on_device_removed(const Device &dev) = 0;

    /// A device's state changed (RF status update, command issued, timeout, etc.).
    /// @param changes Bitmask of state_change:: flags indicating which fields changed.
    virtual void on_state_changed(const Device &dev, uint16_t changes) = 0;

    virtual void on_handset_routes_changed() {}
    virtual void on_handset_channel_changed(const Device &dev) {}

    /// A device's config was updated (CRUD update, not state change).
    virtual void on_config_changed(const Device &dev) {}

    /// The saved links or default route changed.
    virtual void on_control_routes_changed(const Device &dev) { on_config_changed(dev); }

    /// A raw RF packet was decoded (for web UI forwarding, logging, etc.).
    /// Not all adapters need this — default is no-op.
    virtual void on_rf_packet(const RfPacketInfo &pkt) {}

    /// A saved group was created or updated. Adapters may expose this as a
    /// virtual group entity backed by registry group command dispatch.
    virtual void on_group_upserted(const NvsGroupConfig &group) {}

    /// A saved group was removed.
    virtual void on_group_removed(const char *id) {}

    /// Member-derived group state changed; registry owns computation and diff.
    virtual void on_group_state_changed(const NvsGroupConfig &group, const GroupStateSnapshot &state) {}

    /// Hub-level config changed (e.g., display name override). Adapters that
    /// embed the hub name in published metadata (MQTT discovery device block,
    /// WebSocket config event) should re-publish.
    virtual void on_hub_config_changed() {}
};

}  // namespace esphome::elero
