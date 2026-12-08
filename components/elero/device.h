/// @file device.h
/// @brief Unified Device struct — one model for all device types and all output modes.
///
/// A Device composes:
///   NvsDeviceConfig (persistence format, used directly as config)
///   + RfMeta (shared RF metadata)
///   + CommandSender (shared TX queue — covers/lights use it, remotes don't)
///   + variant<CoverDevice, LightDevice, RemoteDevice> (type-specific state)
///
/// CommandSender lives OUTSIDE the variant because TxClient (its base) is
/// non-movable (hub holds pointer during TX). The variant must be movable.

#pragma once

#include "device_type.h"
#include "control_link.h"
#include "nvs_config.h"
#include "cover_sm.h"
#include "light_sm.h"
#include "poll_timer.h"
#include "command_sender.h"
#include <optional>
#include <variant>

namespace esphome::elero {

// ═══════════════════════════════════════════════════════════════════════════════
// RF METADATA (shared by all device types)
// ═══════════════════════════════════════════════════════════════════════════════

struct RfMeta {
    uint32_t last_seen_ms{0};
    float    last_rssi{0.0f};
    uint8_t  last_state_raw{0};
    uint8_t  last_operating_state{0};

    void record_status(uint8_t value) {
        last_state_raw = value;
        // Scene and deletion reports carry no motor, light, or fault state.
        if (value != packet::state::DELETE_IN_REMOTE &&
            !(value >= packet::state::SCENE_SET && value <= packet::state::SCENE_ERROR)) {
            last_operating_state = value;
        }
    }
};

// ═══════════════════════════════════════════════════════════════════════════════
// TYPE-SPECIFIC DEVICE LOGIC (variant arms — must be movable!)
// CommandSender is NOT here because TxClient is non-movable.
// ═══════════════════════════════════════════════════════════════════════════════

struct CoverDevice {
    cover_sm::State state{cover_sm::Idle{}}; ///< Default Idle{0.5} = unknown at boot
    PollTimer       poll;
    int64_t last_motion_command_us{0};  ///< Ignore status decoded before a newer local movement or STOP.
    float           target_position{cover_sm::NO_TARGET};  ///< NO_TARGET = no target, 0..1 = intermediate target
    cover_sm::Operation last_direction{cover_sm::Operation::OPENING};  ///< For toggle logic
    bool            tilted{false};

    /// Last-published state cache. Registry diffs against this to detect changes.
    /// Defaults guarantee non-zero diff on first publish.
    struct Published {
        int position_pct{-1};
        const char *ha_state{nullptr};
        cover_sm::Operation operation{cover_sm::Operation::IDLE};
        const char *state_string{nullptr};
        bool tilted{false};
        bool is_problem{false};
        const char *problem_type{nullptr};
        int rssi_rounded{-999};
    } published;
};

struct LightDevice {
    light_sm::State state{light_sm::Off{}};

    /// Last-published state cache. Registry diffs against this to detect changes.
    struct Published {
        bool is_on{false};
        int brightness_pct{-1};
        const char *state_string{nullptr};
        bool is_problem{false};
        const char *problem_type{nullptr};
        int rssi_rounded{-999};
    } published;
};

struct RemoteDevice {
    std::optional<uint8_t> handset_channel;  ///< Session selection, independent of received packets.
    uint8_t  last_command{0};
    uint32_t last_target{0};
    uint8_t  last_channel{0};

    /// Last-published state cache. Registry diffs against this to detect changes.
    /// Without dedup, every mesh-relayed echo of our own TX (which is indistinguishable
    /// from the physical remote we impersonate at the src-address level) would trigger a
    /// full publish — see docs/ELERO_GROUP_INVESTIGATION.md §8.1.
    /// Sentinel defaults guarantee non-zero diff on first publish.
    struct Published {
        uint8_t  last_command{0xFF};
        uint32_t last_target{0xFFFFFFFF};
        uint8_t  last_channel{0xFF};
        int      rssi_rounded{-999};
    } published;
};

using DeviceLogic = std::variant<CoverDevice, LightDevice, RemoteDevice>;

// ═══════════════════════════════════════════════════════════════════════════════
// THE DEVICE — one struct, replaces 6+ entity classes
// ═══════════════════════════════════════════════════════════════════════════════

struct Device {
    bool            active{false};       ///< false = empty slot
    NvsDeviceConfig config;              ///< Persistence format, used directly
    ControlRoutes   control_routes;      ///< Cover links and default selection
    RfMeta          rf;                  ///< Shared RF metadata
    DeviceLogic     logic;               ///< Type-specific state (movable)
    CommandSender   sender;              ///< TX queue (non-movable, shared by covers/lights)
    uint32_t        last_published_ms{0};///< Registry-side throttle for movement/dimming publishes

    [[nodiscard]] DeviceType type() const {
        static_assert(std::is_same_v<std::variant_alternative_t<0, DeviceLogic>, CoverDevice>);
        static_assert(std::is_same_v<std::variant_alternative_t<1, DeviceLogic>, LightDevice>);
        static_assert(std::is_same_v<std::variant_alternative_t<2, DeviceLogic>, RemoteDevice>);
        return static_cast<DeviceType>(logic.index());
    }

    [[nodiscard]] bool is_cover() const {
        return std::holds_alternative<CoverDevice>(logic);
    }

    [[nodiscard]] bool is_light() const {
        return std::holds_alternative<LightDevice>(logic);
    }

    [[nodiscard]] bool is_remote() const {
        return std::holds_alternative<RemoteDevice>(logic);
    }

    template<typename F> void for_each_control_link(F &&fn) const {
        if (is_cover()) {
            for (const auto link : control_routes.links()) fn(link);
        } else if (const auto link = default_control_link()) {
            fn(*link);
        }
    }

    [[nodiscard]] std::optional<ControlLink> default_control_link() const {
        if (config.is_cover()) return control_routes.selected();
        if (config.is_light()) {
            const auto link = ControlLink::from(config.src_address, config.channel);
            if (link.valid()) return link;
        }
        return std::nullopt;
    }
};

// ═══════════════════════════════════════════════════════════════════════════════
// CONTEXT BUILDERS
// ═══════════════════════════════════════════════════════════════════════════════

inline cover_sm::Context cover_context(const NvsDeviceConfig &cfg) {
    return {cfg.open_duration_ms, cfg.close_duration_ms,
            packet::timing::TIMEOUT_MOVEMENT,
            packet::timing::POST_STOP_COOLDOWN_MS};
}

inline light_sm::Context light_context(const NvsDeviceConfig &cfg) {
    return {cfg.dim_duration_ms};
}

// ═══════════════════════════════════════════════════════════════════════════════
// DEVICE LIFECYCLE HELPERS
// ═══════════════════════════════════════════════════════════════════════════════

/// Convert a released cover record or backup to its single saved route.
inline ControlRoutes legacy_control_routes(const NvsDeviceConfig &config) {
    ControlRoutes routes;
    if (config.is_cover()) {
        const auto link = ControlLink::from(config.src_address, config.channel);
        if (routes.add(link)) routes.select(link);
    }
    return routes;
}

/// Configure a CommandSender's command template from device config.
/// Uses 0x6A targeted command packets (29 bytes, with dst_addr).
inline void configure_sender(Device &dev) {
    const auto &cfg = dev.config;
    const auto route = dev.default_control_link().value_or(ControlLink{});
    auto &cmd = dev.sender.command();
    cmd.dst_addr = cfg.dst_address;
    cmd.src_addr = route.transmitter();
    cmd.channel = route.channel();
    cmd.type = packet::msg_type::COMMAND;
    cmd.type2 = cfg.type2;
    cmd.hop = cfg.hop;
    cmd.payload[0] = cfg.payload_1;
    cmd.payload[1] = cfg.payload_2;
}

/// Initialize a device slot from config.
inline void init_device(Device &dev, const NvsDeviceConfig &cfg, ControlRoutes routes = {}) {
    dev.active = true;
    dev.config = cfg;
    dev.control_routes = std::move(routes);
    dev.rf = {};
    dev.last_published_ms = 0;

    switch (cfg.type) {
        case DeviceType::COVER: {
            dev.logic = CoverDevice{};
            auto &cover = std::get<CoverDevice>(dev.logic);
            cover.poll.interval_ms = packet::timing::DEFAULT_POLL_INTERVAL_MS;
            configure_sender(dev);
            break;
        }
        case DeviceType::LIGHT:
            dev.logic = LightDevice{};
            configure_sender(dev);
            break;
        case DeviceType::REMOTE:
            dev.logic = RemoteDevice{};
            break;
    }
}

/// Reset a device slot to empty (without assignment — Device is non-movable).
inline void deactivate_device(Device &dev) {
    dev.active = false;
    dev.config = NvsDeviceConfig{};
    dev.control_routes = {};
    dev.rf = {};
    dev.last_published_ms = 0;
    dev.logic = CoverDevice{};  // Reset variant to default
    dev.sender.clear_queue();
}

/// Update a device's config without destroying state.
inline void update_device_config(Device &dev, const NvsDeviceConfig &cfg, ControlRoutes routes) {
    dev.config = cfg;
    dev.control_routes = std::move(routes);
    configure_sender(dev);

    // poll interval is hardcoded (DEFAULT_POLL_INTERVAL_MS), no config update needed
}

}  // namespace esphome::elero
