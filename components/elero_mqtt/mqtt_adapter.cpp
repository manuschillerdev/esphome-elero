/// @file mqtt_adapter.cpp
/// @brief MQTT output adapter implementation.
///
/// Publishes HA discovery configs, state updates, and subscribes to command topics.
/// Reads all state from Device structs via the DeviceRegistry — no old entity classes.

#include <algorithm>
#include <charconv>
#include <cinttypes>
#include <cmath>
#include <cstring>
#include <optional>
#include "mqtt_adapter.h"
#include "../elero/device.h"
#include "../elero/cover_actions.h"
#include "../elero/default_remote.h"
#include "../elero/device_registry.h"
#include "../elero/state_snapshot.h"  // state_change:: flags, Published types
#include "../elero/elero_strings.h"
#include "esphome/core/log.h"
#include "esphome/core/application.h"
#include "esphome/core/hal.h"
#include "esphome/components/json/json_util.h"

namespace esphome {
namespace elero {

static const char *const TAG = "elero.mqtt.adapter";

// Enum options for HA device_class: enum sensors
static const char *const COVER_STATE_OPTIONS[] = {
    "top", "bottom", "intermediate", "tilt", "top_tilt", "bottom_tilt",
    "moving_up", "moving_down", "start_moving_up", "start_moving_down",
    "stopped", "blocking", "overheated", "timeout", "unknown",
    "delete_in_remote", "scene_set", "scene_started", "scene_stopped", "scene_error",
};
static const char *const LIGHT_STATE_OPTIONS[] = {
    "light_off", "light_on", "top", "bottom", "intermediate",
    "moving_up", "moving_down", "start_moving_up", "start_moving_down",
    "stopped", "blocking", "overheated", "timeout", "unknown",
    "delete_in_remote", "scene_set", "scene_started", "scene_stopped", "scene_error",
};

static std::optional<float> parse_percentage(const char *payload) {
    if (payload == nullptr) return {};
    const char *end = payload + strlen(payload);
    float percent;
    const auto result = std::from_chars(payload, end, percent);
    if (result.ec != std::errc{} || result.ptr != end || !std::isfinite(percent) ||
        percent < 0.0f || percent > PERCENT_SCALE) return {};
    return percent / PERCENT_SCALE;
}

static uint8_t mqtt_payload_to_command(const char *payload, DeviceType type) {
    if (payload == nullptr) return packet::command::INVALID;
    if (type == DeviceType::LIGHT) {
        if (strcmp(payload, action::ON) == 0 || strcmp(payload, ha_state::ON) == 0) {
            return packet::command::UP;
        }
        if (strcmp(payload, action::OFF) == 0 || strcmp(payload, ha_state::OFF) == 0) {
            return packet::command::DOWN;
        }
    }
    return elero_action_to_command(payload);
}

// ═══════════════════════════════════════════════════════════════════════════════
// LIFECYCLE
// ═══════════════════════════════════════════════════════════════════════════════

void MqttAdapter::setup(DeviceRegistry &registry) {
    registry_ = &registry;
    if (ctx_.mqtt == nullptr) ctx_.mqtt = &mqtt_adapter_;
    ctx_.device_id = App.get_name();

    // Hand the YAML default to the registry; effective name combines that with
    // the NVS override (loaded during init_preferences()).
    registry.set_default_hub_name(default_device_name_);
    ctx_.device_name = registry.hub_display_name();

    ESP_LOGD(TAG, "MQTT adapter setup: prefix=%s, discovery=%s, device=%s",
             ctx_.topic_prefix.c_str(), ctx_.discovery_prefix.c_str(),
             ctx_.device_name.c_str());

    if (ctx_.mqtt->is_connected()) {
        start_stale_collection_();
        mqtt_was_connected_ = true;
    }
}

void MqttAdapter::on_hub_config_changed() {
    if (registry_ == nullptr) return;
    ctx_.device_name = registry_->hub_display_name();
    if (!ctx_.mqtt->is_connected()) return;

    // Gateway-level entities embed the hub name; child device discoveries link
    // via stable `via_device` identifiers and do not need republishing here.
    publish_gateway_discovery_();
    registry_->for_each_group([this](const NvsGroupConfig &group) {
        publish_group_discovery_(group);
    });
}

void MqttAdapter::loop() {
    bool connected = ctx_.mqtt->is_connected();

    if (connected && !mqtt_was_connected_) {
        ESP_LOGI(TAG, "MQTT connected, starting stale discovery cleanup");
        for (auto address : removed_lights_) {
            const auto *light = registry_->find(address, DeviceType::LIGHT);
            if (light == nullptr || !light->config.is_enabled() || light->config.updated_at == 0) {
                clear_light_state_(address);
            }
        }
        removed_lights_.clear();
        start_stale_collection_();
    }

    if (!connected) {
        mqtt_was_connected_ = false;
        cleanup_state_ = CleanupState::IDLE;
        collected_topics_.clear();
        return;
    }

    mqtt_was_connected_ = true;

    if (cleanup_state_ == CleanupState::COLLECTING &&
        millis() - collect_start_ms_ > STALE_COLLECT_DELAY_MS) {
        finish_stale_cleanup_();
    }
}

// ═══════════════════════════════════════════════════════════════════════════════
// ADAPTER CALLBACKS
// ═══════════════════════════════════════════════════════════════════════════════

void MqttAdapter::on_device_added(const Device &dev) {
    if (!ctx_.mqtt->is_connected()) return;
    if (!dev.config.is_enabled()) return;
    // Only publish persisted devices (updated_at set by persist())
    if (dev.config.updated_at == 0) return;

    if (dev.is_cover()) {
        publish_cover_discovery_(dev);
        subscribe_cover_commands_(dev);
    } else if (dev.is_light()) {
        publish_light_discovery_(dev);
        subscribe_light_commands_(dev);
    } else if (dev.is_remote()) {
        publish_remote_discovery_(dev);
        subscribe_handset_commands_(dev);
    }
    // Initial state publish happens via notify_state_changed_ (called by registry after add)
    publish_gateway_state_();
}

void MqttAdapter::on_device_removed(const Device &dev) {
    if (!ctx_.mqtt->is_connected()) {
        if (dev.is_light()) {
            const auto address = dev.config.dst_address;
            if (std::find(removed_lights_.begin(), removed_lights_.end(), address) == removed_lights_.end()) {
                removed_lights_.push_back(address);
            }
        }
        return;
    }
    remove_all_discovery_(dev);
    publish_gateway_state_();
}

void MqttAdapter::remove_all_discovery_(const Device &dev) {
    uint32_t addr = dev.config.dst_address;

    if (dev.is_cover()) {
        clear_cover_state_(dev);
        ctx_.unsubscribe(DeviceType::COVER, addr, mqtt_topic::SET);
        ctx_.unsubscribe(DeviceType::COVER, addr, mqtt_topic::SET_POSITION);
        ctx_.unsubscribe(DeviceType::COVER, addr, mqtt_topic::TILT);
        ctx_.unsubscribe(DeviceType::COVER, addr, mqtt_topic::SET_DEFAULT_REMOTE);
        ctx_.publish(DeviceType::COVER, addr, mqtt_topic::DEFAULT_REMOTE, "", true);
        ctx_.remove_discovery(ha_discovery::SELECT, ctx_.object_id(DeviceType::COVER, addr, ELERO_DEFAULT_REMOTE_ID));

        for (const auto &action : ELERO_COVER_ACTIONS) {
            ctx_.remove_discovery(ha_discovery::BUTTON, ctx_.object_id(DeviceType::COVER, addr, action.action));
        }
        ctx_.remove_discovery(ha_discovery::COVER, ctx_.object_id(DeviceType::COVER, addr));
        ctx_.remove_discovery(ha_discovery::SENSOR, ctx_.object_id(DeviceType::COVER, addr, "rssi"));
        ctx_.remove_discovery(ha_discovery::SENSOR, ctx_.object_id(DeviceType::COVER, addr, "state"));
        ctx_.remove_discovery(ha_discovery::BINARY_SENSOR, ctx_.object_id(DeviceType::COVER, addr, "problem"));
    } else if (dev.is_light()) {
        clear_light_state_(addr);

        ctx_.remove_discovery(ha_discovery::LIGHT, ctx_.object_id(DeviceType::LIGHT, addr));
        ctx_.remove_discovery(ha_discovery::SENSOR, ctx_.object_id(DeviceType::LIGHT, addr, "rssi"));
        ctx_.remove_discovery(ha_discovery::SENSOR, ctx_.object_id(DeviceType::LIGHT, addr, "state"));
        ctx_.remove_discovery(ha_discovery::BINARY_SENSOR, ctx_.object_id(DeviceType::LIGHT, addr, "problem"));
    } else if (dev.is_remote()) {
        remove_handset_discovery_(addr);
        ctx_.remove_discovery(ha_discovery::SENSOR, ctx_.object_id(DeviceType::REMOTE, addr));
    }

    ESP_LOGD(TAG, "Removed discovery for 0x%06" PRIx32, addr);
}

void MqttAdapter::on_state_changed(const Device &dev, uint16_t changes) {
    if (!ctx_.mqtt->is_connected()) return;
    if (!dev.config.is_enabled()) return;
    if (dev.config.updated_at == 0) return;

    if (dev.is_cover()) {
        publish_cover_state_(dev, changes);
    } else if (dev.is_light()) {
        publish_light_state_(dev, changes);
    } else if (dev.is_remote()) {
        publish_remote_state_(dev);
    }
}

void MqttAdapter::on_config_changed(const Device &dev) {
    if (!ctx_.mqtt->is_connected()) return;
    publish_member_groups_(dev.config.dst_address, true);

    if (!dev.config.is_enabled()) {
        // Device was disabled — unpublish its discovery
        remove_all_discovery_(dev);
        return;
    }

    if (dev.is_cover()) {
        publish_cover_discovery_(dev);
        subscribe_cover_commands_(dev);
    } else if (dev.is_light()) {
        publish_light_discovery_(dev);
        subscribe_light_commands_(dev);
    } else if (dev.is_remote()) {
        publish_remote_discovery_(dev);
        subscribe_handset_commands_(dev);
    }
}

void MqttAdapter::on_control_routes_changed(const Device &dev) {
    if (!ctx_.mqtt->is_connected() || !dev.config.is_enabled()) return;
    // Route edits can originate inside an MQTT callback. The MQTT client is
    // iterating its subscriptions at that point, so publish without changing them.
    publish_default_remote_discovery_(dev);
    publish_member_groups_(dev.config.dst_address, false);
}

void MqttAdapter::on_group_upserted(const NvsGroupConfig &group) {
    if (!ctx_.mqtt->is_connected()) return;
    remove_group_discovery_(group.id);
    publish_group_discovery_(group);
    subscribe_group_commands_(group);
    publish_gateway_state_();
}

void MqttAdapter::on_group_removed(const char *id) {
    if (!ctx_.mqtt->is_connected()) return;
    remove_group_discovery_(id);
    publish_gateway_state_();
}

void MqttAdapter::on_group_state_changed(const NvsGroupConfig &group, const GroupStateSnapshot &state) {
    if (!ctx_.mqtt->is_connected()) return;
    ctx_.mqtt->publish(ctx_.group_topic(group.id, mqtt_topic::STATUS).c_str(), state.valid ? "online" : "offline", true);
    if (!state.valid) return;
    if (state.type == DeviceType::COVER) {
        const char *value = state.operation == cover_sm::Operation::OPENING ? "opening"
            : state.operation == cover_sm::Operation::CLOSING ? "closing"
            : state.position_pct == 0 ? "closed" : "open";
        ctx_.mqtt->publish(ctx_.group_topic(group.id, mqtt_topic::STATE).c_str(), value, true);
        if (state.supports_position) {
            const auto position = std::to_string(state.position_pct);
            ctx_.mqtt->publish(ctx_.group_topic(group.id, mqtt_topic::POSITION).c_str(), position.c_str(), true);
        }
    } else {
        ctx_.mqtt->publish(ctx_.group_topic(group.id, mqtt_topic::STATE).c_str(), state.is_on ? "ON" : "OFF", true);
    }
}

// ═══════════════════════════════════════════════════════════════════════════════
// COVER
// ═══════════════════════════════════════════════════════════════════════════════

void MqttAdapter::publish_cover_discovery_(const Device &dev) {
    uint32_t addr = dev.config.dst_address;
    auto oid = ctx_.object_id(DeviceType::COVER, addr);
    bool tilt = dev.config.supports_tilt != 0;
    bool has_position = cover_sm::has_position_tracking(cover_context(dev.config));

    // Also covers startup while MQTT was disconnected: discovery happens later
    // in republish_all_(). The initial 50% is not a motor position reading.
    if (dev.rf.last_seen_ms == 0) clear_cover_state_(dev);

    // A removed capability must not leave an obsolete value at the broker.
    if (!has_position) ctx_.publish(DeviceType::COVER, addr, mqtt_topic::POSITION, "", true);
    if (!tilt) ctx_.publish(DeviceType::COVER, addr, mqtt_topic::TILT_STATE, "", true);

    // Primary entity uses the configured device name directly. Avoid HA's
    // device-name prefix so dashboard cards stay short.
    std::string payload = json::build_json([&](JsonObject root) {
        root["name"] = dev.config.name;
        root["has_entity_name"] = false;
        root["unique_id"] = oid;
        root["command_topic"] = ctx_.topic(DeviceType::COVER, addr, mqtt_topic::SET);
        root["state_topic"] = ctx_.topic(DeviceType::COVER, addr, mqtt_topic::STATE);
        root["payload_open"] = action::OPEN;
        root["payload_close"] = action::CLOSE;
        root["payload_stop"] = action::STOP;
        root["optimistic"] = true;  // All buttons always enabled (blind has no reliable position feedback)
        if (has_position) {
            root["position_topic"] = ctx_.topic(DeviceType::COVER, addr, mqtt_topic::POSITION);
            root["position_open"] = 100;
            root["position_closed"] = 0;
            root["set_position_topic"] = ctx_.topic(DeviceType::COVER, addr, mqtt_topic::SET_POSITION);
        }
        root["device_class"] = ha_cover_class_str(static_cast<HaCoverClass>(dev.config.ha_device_class));
        root["json_attributes_topic"] = ctx_.topic(DeviceType::COVER, addr, mqtt_topic::ATTRIBUTES);
        if (tilt) {
            root["tilt_command_topic"] = ctx_.topic(DeviceType::COVER, addr, mqtt_topic::TILT);
            root["tilt_status_topic"] = ctx_.topic(DeviceType::COVER, addr, mqtt_topic::TILT_STATE);
        }
        ctx_.add_availability(root);
        JsonObject device = root["device"].to<JsonObject>();
        ctx_.add_child_device_block(device, DeviceType::COVER, addr, dev.config.name);
    });
    ctx_.publish_discovery(ha_discovery::COVER, oid, payload);

    // RSSI sensor
    auto rssi_oid = ctx_.object_id(DeviceType::COVER, addr, "rssi");
    std::string rssi_payload = json::build_json([&](JsonObject root) {
        root["name"] = "RSSI";
        root["has_entity_name"] = true;
        root["unique_id"] = rssi_oid;
        root["state_topic"] = ctx_.topic(DeviceType::COVER, addr, mqtt_topic::RSSI);
        root["unit_of_measurement"] = "dBm";
        root["device_class"] = "signal_strength";
        root["state_class"] = "measurement";
        root["entity_category"] = "diagnostic";
        ctx_.add_availability(root);
        JsonObject device = root["device"].to<JsonObject>();
        ctx_.add_child_device_block(device, DeviceType::COVER, addr, dev.config.name);
    });
    ctx_.publish_discovery(ha_discovery::SENSOR, rssi_oid, rssi_payload);

    // Blind state sensor (enum)
    auto state_oid = ctx_.object_id(DeviceType::COVER, addr, "state");
    std::string state_payload = json::build_json([&](JsonObject root) {
        root["name"] = "State";
        root["has_entity_name"] = true;
        root["unique_id"] = state_oid;
        root["state_topic"] = ctx_.topic(DeviceType::COVER, addr, mqtt_topic::DEVICE_STATE);
        root["device_class"] = "enum";
        root["entity_category"] = "diagnostic";
        root["icon"] = "mdi:state-machine";
        auto opts = root["options"].to<JsonArray>();
        for (auto *s : COVER_STATE_OPTIONS) opts.add(s);
        ctx_.add_availability(root);
        JsonObject device = root["device"].to<JsonObject>();
        ctx_.add_child_device_block(device, DeviceType::COVER, addr, dev.config.name);
    });
    ctx_.publish_discovery(ha_discovery::SENSOR, state_oid, state_payload);

    // Problem binary_sensor
    auto problem_oid = ctx_.object_id(DeviceType::COVER, addr, "problem");
    std::string problem_payload = json::build_json([&](JsonObject root) {
        root["name"] = "Problem";
        root["has_entity_name"] = true;
        root["unique_id"] = problem_oid;
        root["state_topic"] = ctx_.topic(DeviceType::COVER, addr, mqtt_topic::PROBLEM);
        root["device_class"] = "problem";
        root["entity_category"] = "diagnostic";
        ctx_.add_availability(root);
        JsonObject device = root["device"].to<JsonObject>();
        ctx_.add_child_device_block(device, DeviceType::COVER, addr, dev.config.name);
    });
    ctx_.publish_discovery(ha_discovery::BINARY_SENSOR, problem_oid, problem_payload);

    // Stateless actions use the existing cover command subscription. Discovery
    // adds no command queue, RF mapping, or per-button state in this adapter.
    for (const auto &action : ELERO_COVER_ACTIONS) {
        const auto button_oid = ctx_.object_id(DeviceType::COVER, addr, action.action);
        const auto payload = json::build_json([&](JsonObject root) {
            root["name"] = action.name;
            root["has_entity_name"] = true;
            root["unique_id"] = button_oid;
            root["command_topic"] = ctx_.topic(DeviceType::COVER, addr, mqtt_topic::SET);
            root["payload_press"] = action.action;
            root["retain"] = false;
            ctx_.add_availability(root);
            auto device = root["device"].to<JsonObject>();
            ctx_.add_child_device_block(device, DeviceType::COVER, addr, dev.config.name);
        });
        ctx_.publish_discovery(ha_discovery::BUTTON, button_oid, payload);
    }

    publish_default_remote_discovery_(dev);
    ESP_LOGD(TAG, "Published cover discovery for 0x%06" PRIx32, addr);
}

void MqttAdapter::publish_default_remote_discovery_(const Device &dev) {
    constexpr auto type = DeviceType::COVER;
    const uint32_t addr = dev.config.dst_address;
    const auto id = ctx_.object_id(type, addr, ELERO_DEFAULT_REMOTE_ID);
    const auto payload = json::build_json([&](JsonObject root) {
        root["name"] = ELERO_DEFAULT_REMOTE_NAME;
        root["has_entity_name"] = true;
        root["unique_id"] = id;
        root["entity_category"] = "config";
        root["state_topic"] = ctx_.topic(type, addr, mqtt_topic::DEFAULT_REMOTE);
        root["command_topic"] = ctx_.topic(type, addr, mqtt_topic::SET_DEFAULT_REMOTE);
        root["retain"] = false;
        root["optimistic"] = false;
        auto options = root["options"].to<JsonArray>();
        if (!dev.default_control_link()) options.add(ELERO_NO_DEFAULT_REMOTE);
        for (auto link : dev.control_routes.links()) options.add(control_link_label(link));
        ctx_.add_availability(root);
        ctx_.add_child_device_block(root["device"].to<JsonObject>(), type, addr, dev.config.name);
    });
    ctx_.publish_discovery(ha_discovery::SELECT, id, payload);
    publish_default_remote_state_(dev);
}

void MqttAdapter::publish_default_remote_state_(const Device &dev) {
    const auto selected = dev.default_control_link();
    const auto value = selected ? control_link_label(*selected) : ELERO_NO_DEFAULT_REMOTE;
    ctx_.publish(DeviceType::COVER, dev.config.dst_address, mqtt_topic::DEFAULT_REMOTE, value, true);
}

void MqttAdapter::subscribe_default_remote_(uint32_t address) {
    ctx_.subscribe(DeviceType::COVER, address, mqtt_topic::SET_DEFAULT_REMOTE,
                   [this, address](const char *, const char *payload) {
        auto *cover = registry_->find(address, DeviceType::COVER);
        if (cover == nullptr || !cover->config.is_enabled() || payload == nullptr) return;
        const auto link = control_link_from_label(cover->control_routes.links(), payload);
        if (!link || !registry_->select_control_link(*cover, *link)) {
            ESP_LOGW(TAG, "Could not select the default remote for cover 0x%06" PRIx32, address);
            publish_default_remote_state_(*cover);
        }
    });
}

void MqttAdapter::publish_cover_state_(const Device &dev, uint16_t changes) {
    if (!ctx_.mqtt->is_connected()) return;
    if (dev.rf.last_seen_ms == 0) return;

    uint32_t addr = dev.config.dst_address;
    const auto &pub = std::get<CoverDevice>(dev.logic).published;
    int topics = 0;

    if (changes & state_change::HA_STATE) {
        // HA subscribes after processing discovery, including on HA-only restarts.
        // Retain state so that subscribing never depends on another motor change.
        ctx_.publish(DeviceType::COVER, addr, mqtt_topic::STATE, pub.ha_state, true);
        ++topics;
    }

    if ((changes & state_change::POSITION) &&
        dev.config.open_duration_ms > 0 && dev.config.close_duration_ms > 0) {
        char pos_buf[8];
        snprintf(pos_buf, sizeof(pos_buf), "%d", pub.position_pct);
        ctx_.publish(DeviceType::COVER, addr, mqtt_topic::POSITION, pos_buf, true);
        ++topics;
    }

    if (changes & state_change::RSSI) {
        char rssi_buf[12];
        snprintf(rssi_buf, sizeof(rssi_buf), "%d", pub.rssi_rounded);
        ctx_.publish(DeviceType::COVER, addr, mqtt_topic::RSSI, rssi_buf, true);
        ++topics;
    }

    if (changes & state_change::STATE_STRING) {
        ctx_.publish(DeviceType::COVER, addr, mqtt_topic::DEVICE_STATE, pub.state_string, true);
        ++topics;
    }

    if (changes & state_change::PROBLEM) {
        ctx_.publish(DeviceType::COVER, addr, mqtt_topic::PROBLEM, pub.is_problem ? ha_state::ON : ha_state::OFF, true);
        ++topics;
    }

    if (changes & (state_change::PROBLEM | state_change::TILT | state_change::HA_STATE)) {
        std::string attrs = json::build_json([&](JsonObject root) {
            root["tilted"] = pub.tilted;
            root["device_class"] = ha_cover_class_str(static_cast<HaCoverClass>(dev.config.ha_device_class));
            root["problem_type"] = pub.problem_type;
        });
        ctx_.publish(DeviceType::COVER, addr, mqtt_topic::ATTRIBUTES, attrs, true);
        ++topics;
    }

    if ((changes & (state_change::TILT | state_change::HA_STATE)) && dev.config.supports_tilt != 0) {
        ctx_.publish(DeviceType::COVER, addr, mqtt_topic::TILT_STATE, pub.tilted ? "100" : "0", true);
        ++topics;
    }

    ESP_LOGV(TAG, "cover 0x%06" PRIx32 ": %d topics (pos=%d ha=%s state=%s rssi=%d)",
             addr, topics, pub.position_pct, pub.ha_state, pub.state_string, pub.rssi_rounded);
}

void MqttAdapter::clear_cover_state_(const Device &dev) {
    for (const char *suffix : {mqtt_topic::STATE, mqtt_topic::POSITION, mqtt_topic::RSSI,
                              mqtt_topic::DEVICE_STATE, mqtt_topic::PROBLEM,
                              mqtt_topic::ATTRIBUTES, mqtt_topic::TILT_STATE}) {
        ctx_.publish(DeviceType::COVER, dev.config.dst_address, suffix, "", true);
    }
}

void MqttAdapter::subscribe_cover_commands_(const Device &dev) {
    uint32_t addr = dev.config.dst_address;
    subscribe_default_remote_(addr);

    ctx_.subscribe(DeviceType::COVER, addr, mqtt_topic::SET,
        [this, addr](const char *, const char *payload) {
            if (!registry_->command_cover_action(addr, payload)) {
                ESP_LOGW(TAG, "Cover action rejected: %s", payload);
            }
        });

    // Position commands (only meaningful when durations are set)
    ctx_.subscribe(DeviceType::COVER, addr, mqtt_topic::SET_POSITION,
        [this, addr](const char *, const char *payload) {
            Device *d = registry_->find(addr, DeviceType::COVER);
            if (d == nullptr) return;

            const auto target = parse_percentage(payload);
            if (!target || !registry_->set_cover_position(*d, *target)) {
                ESP_LOGW(TAG, "Invalid position for 0x%06" PRIx32, addr);
            }
        });

    ctx_.subscribe(DeviceType::COVER, addr, mqtt_topic::TILT,
        [this, addr](const char *, const char *payload) {
            // Home Assistant sends STOP to the tilt topic for stop_cover_tilt.
            if (payload != nullptr && strcmp(payload, "STOP") == 0) {
                Device *cover = registry_->find(addr, DeviceType::COVER);
                if (cover != nullptr && cover->config.supports_tilt)
                    registry_->command_cover_action(*cover, action::STOP);
                return;
            }
            const auto target = parse_percentage(payload);
            if (!target || !registry_->command_cover_tilt(addr, *target)) {
                ESP_LOGW(TAG, "Invalid tilt request for 0x%06" PRIx32, addr);
            }
        });

    ESP_LOGD(TAG, "Subscribed to cover commands for 0x%06" PRIx32, addr);
}

// ═══════════════════════════════════════════════════════════════════════════════
// LIGHT
// ═══════════════════════════════════════════════════════════════════════════════

void MqttAdapter::publish_light_discovery_(const Device &dev) {
    uint32_t addr = dev.config.dst_address;
    auto oid = ctx_.object_id(DeviceType::LIGHT, addr);
    bool has_brightness = dev.config.dim_duration_ms > 0;

    // Primary entity uses the configured device name directly. Avoid HA's
    // device-name prefix so dashboard cards stay short.
    std::string payload = json::build_json([&](JsonObject root) {
        root["name"] = dev.config.name;
        root["has_entity_name"] = false;
        root["unique_id"] = oid;
        root["schema"] = "json";
        root["command_topic"] = ctx_.topic(DeviceType::LIGHT, addr, mqtt_topic::SET);
        root["state_topic"] = ctx_.topic(DeviceType::LIGHT, addr, mqtt_topic::STATE);
        if (has_brightness) {
            root["brightness"] = true;
            root["brightness_scale"] = static_cast<int>(PERCENT_SCALE);
        }
        root["json_attributes_topic"] = ctx_.topic(DeviceType::LIGHT, addr, mqtt_topic::ATTRIBUTES);
        ctx_.add_availability(root);
        JsonObject device = root["device"].to<JsonObject>();
        ctx_.add_child_device_block(device, DeviceType::LIGHT, addr, dev.config.name);
    });
    ctx_.publish_discovery(ha_discovery::LIGHT, oid, payload);

    // RSSI sensor
    auto rssi_oid = ctx_.object_id(DeviceType::LIGHT, addr, "rssi");
    std::string rssi_payload = json::build_json([&](JsonObject root) {
        root["name"] = "RSSI";
        root["has_entity_name"] = true;
        root["unique_id"] = rssi_oid;
        root["state_topic"] = ctx_.topic(DeviceType::LIGHT, addr, mqtt_topic::RSSI);
        root["unit_of_measurement"] = "dBm";
        root["device_class"] = "signal_strength";
        root["state_class"] = "measurement";
        root["entity_category"] = "diagnostic";
        ctx_.add_availability(root);
        JsonObject device = root["device"].to<JsonObject>();
        ctx_.add_child_device_block(device, DeviceType::LIGHT, addr, dev.config.name);
    });
    ctx_.publish_discovery(ha_discovery::SENSOR, rssi_oid, rssi_payload);

    // Light state sensor (enum)
    auto state_oid = ctx_.object_id(DeviceType::LIGHT, addr, "state");
    std::string state_payload = json::build_json([&](JsonObject root) {
        root["name"] = "State";
        root["has_entity_name"] = true;
        root["unique_id"] = state_oid;
        root["state_topic"] = ctx_.topic(DeviceType::LIGHT, addr, mqtt_topic::DEVICE_STATE);
        root["device_class"] = "enum";
        root["entity_category"] = "diagnostic";
        root["icon"] = "mdi:state-machine";
        auto opts = root["options"].to<JsonArray>();
        for (auto *s : LIGHT_STATE_OPTIONS) opts.add(s);
        ctx_.add_availability(root);
        JsonObject device = root["device"].to<JsonObject>();
        ctx_.add_child_device_block(device, DeviceType::LIGHT, addr, dev.config.name);
    });
    ctx_.publish_discovery(ha_discovery::SENSOR, state_oid, state_payload);

    // Problem binary_sensor
    auto problem_oid = ctx_.object_id(DeviceType::LIGHT, addr, "problem");
    std::string problem_payload = json::build_json([&](JsonObject root) {
        root["name"] = "Problem";
        root["has_entity_name"] = true;
        root["unique_id"] = problem_oid;
        root["state_topic"] = ctx_.topic(DeviceType::LIGHT, addr, mqtt_topic::PROBLEM);
        root["device_class"] = "problem";
        root["entity_category"] = "diagnostic";
        ctx_.add_availability(root);
        JsonObject device = root["device"].to<JsonObject>();
        ctx_.add_child_device_block(device, DeviceType::LIGHT, addr, dev.config.name);
    });
    ctx_.publish_discovery(ha_discovery::BINARY_SENSOR, problem_oid, problem_payload);

    ESP_LOGD(TAG, "Published light discovery for 0x%06" PRIx32, addr);
}

void MqttAdapter::clear_light_state_(uint32_t addr) {
    for (const char *suffix : {mqtt_topic::STATE, mqtt_topic::RSSI, mqtt_topic::DEVICE_STATE,
                               mqtt_topic::PROBLEM, mqtt_topic::ATTRIBUTES}) {
        ctx_.publish(DeviceType::LIGHT, addr, suffix, "", true);
    }
    ctx_.unsubscribe(DeviceType::LIGHT, addr, mqtt_topic::SET);
}

void MqttAdapter::publish_light_state_(const Device &dev, uint16_t changes) {
    if (!ctx_.mqtt->is_connected()) return;

    uint32_t addr = dev.config.dst_address;
    const auto &pub = std::get<LightDevice>(dev.logic).published;

    if (changes & state_change::BRIGHTNESS) {
        std::string payload = json::build_json([&](JsonObject root) {
            root["state"] = pub.is_on ? ha_state::ON : ha_state::OFF;
            if (dev.config.dim_duration_ms > 0) {
                root["brightness"] = pub.brightness_pct;
            }
        });
        ctx_.publish(DeviceType::LIGHT, addr, mqtt_topic::STATE, payload, true);
    }

    if (changes & state_change::RSSI) {
        char rssi_buf[12];
        snprintf(rssi_buf, sizeof(rssi_buf), "%d", pub.rssi_rounded);
        ctx_.publish(DeviceType::LIGHT, addr, mqtt_topic::RSSI, rssi_buf, true);
    }

    if (changes & state_change::STATE_STRING) {
        ctx_.publish(DeviceType::LIGHT, addr, mqtt_topic::DEVICE_STATE, pub.state_string, true);
    }

    if (changes & state_change::PROBLEM) {
        ctx_.publish(DeviceType::LIGHT, addr, mqtt_topic::PROBLEM, pub.is_problem ? ha_state::ON : ha_state::OFF, true);
    }

    if (changes & state_change::PROBLEM) {
        std::string attrs = json::build_json([&](JsonObject root) {
            root["problem_type"] = pub.problem_type;
        });
        ctx_.publish(DeviceType::LIGHT, addr, mqtt_topic::ATTRIBUTES, attrs, true);
    }

    ESP_LOGV(TAG, "light 0x%06" PRIx32 ": on=%d bri=%d state=%s rssi=%d",
             addr, pub.is_on, pub.brightness_pct, pub.state_string, pub.rssi_rounded);
}

void MqttAdapter::subscribe_light_commands_(const Device &dev) {
    uint32_t addr = dev.config.dst_address;

    ctx_.subscribe(DeviceType::LIGHT, addr, mqtt_topic::SET,
        [this, addr](const char *, const char *payload) {
            Device *d = registry_->find(addr, DeviceType::LIGHT);
            if (d == nullptr) return;

            // Try JSON payload first (HA light schema: {"state":"ON/OFF","brightness":N})
            bool handled = json::parse_json(payload, [&](JsonObject root) -> bool {
                if (root["state"].is<const char *>()) {
                    const char *state = root["state"];
                    if (strcmp(state, ha_state::OFF) == 0) {
                        registry_->command_light(*d, packet::command::DOWN);
                        return true;
                    }
                }
                if (root["brightness"].is<int>()) {
                    float brightness = static_cast<float>(root["brightness"].as<int>()) / PERCENT_SCALE;
                    registry_->set_light_brightness(*d, brightness);
                } else if (root["state"].is<const char *>()) {
                    registry_->command_light(*d, packet::command::UP);
                }
                return true;
            });

            // Fallback: plain string actions ("on", "off", "up", "down", etc.)
            if (!handled) {
                uint8_t cmd_byte = elero_action_to_command(payload);
                if (cmd_byte != packet::command::INVALID) {
                    registry_->command_light(*d, cmd_byte);
                } else {
                    ESP_LOGW(TAG, "Unknown light action: %s", payload);
                }
            }
        });

    ESP_LOGD(TAG, "Subscribed to light commands for 0x%06" PRIx32, addr);
}

// ═══════════════════════════════════════════════════════════════════════════════
// REMOTE
// ═══════════════════════════════════════════════════════════════════════════════

void MqttAdapter::publish_remote_discovery_(const Device &dev) {
    uint32_t addr = dev.config.dst_address;
    auto oid = ctx_.object_id(DeviceType::REMOTE, addr);
    auto st = ctx_.topic(DeviceType::REMOTE, addr, mqtt_topic::STATE);

    std::string payload = json::build_json([&](JsonObject root) {
        root["name"] = dev.config.name;
        root["has_entity_name"] = false;
        root["unique_id"] = oid;
        root["state_topic"] = st;
        root["value_template"] = "{{ value_json.rssi }}";
        root["unit_of_measurement"] = "dBm";
        root["device_class"] = "signal_strength";
        root["json_attributes_topic"] = st;
        root["json_attributes_template"] = "{{ value_json | tojson }}";
        ctx_.add_availability(root);
        JsonObject device = root["device"].to<JsonObject>();
        ctx_.add_child_device_block(device, DeviceType::REMOTE, addr, dev.config.name);
    });
    ctx_.publish_discovery(ha_discovery::SENSOR, oid, payload);

    publish_handset_discovery_(dev);
    ESP_LOGD(TAG, "Published remote discovery for 0x%06" PRIx32, addr);
}

void MqttAdapter::publish_handset_discovery_(const Device &dev) {
    constexpr auto type = DeviceType::REMOTE;
    const uint32_t addr = dev.config.dst_address;
    const auto channels = registry_->handset_channels(addr);
    const auto add_device = [&](JsonObject root) {
        root["has_entity_name"] = true;
        ctx_.add_availability(root);
        ctx_.add_child_device_block(root["device"].to<JsonObject>(), type, addr, dev.config.name);
    };
    const auto channel_id = ctx_.object_id(type, addr, "channel");
    const auto channel_payload = json::build_json([&](JsonObject root) {
        root["name"] = "Channel";
        root["unique_id"] = channel_id;
        root["state_topic"] = ctx_.topic(type, addr, mqtt_topic::HANDSET_CHANNEL);
        root["command_topic"] = ctx_.topic(type, addr, mqtt_topic::SET_HANDSET_CHANNEL);
        auto options = root["options"].to<JsonArray>();
        options.add(ELERO_HANDSET_NO_CHANNEL);
        for (auto channel : channels) options.add(std::to_string(channel));
        add_device(root);
    });
    ctx_.publish_discovery(ha_discovery::SELECT, channel_id, channel_payload);
    on_handset_channel_changed(dev);

    const auto seen_id = ctx_.object_id(type, addr, "last_channel");
    const auto seen_payload = json::build_json([&](JsonObject root) {
        root["name"] = "Last channel heard";
        root["unique_id"] = seen_id;
        root["entity_category"] = "diagnostic";
        root["state_topic"] = ctx_.topic(type, addr, mqtt_topic::STATE);
        root["value_template"] = "{{ value_json.last_channel }}";
        add_device(root);
    });
    ctx_.publish_discovery(ha_discovery::SENSOR, seen_id, seen_payload);

    for (const auto &action : ELERO_HANDSET_ACTIONS) {
        const auto id = ctx_.object_id(type, addr, action.id);
        if (!registry_->handset_supports_action(addr, channels, action)) {
            ctx_.remove_discovery(ha_discovery::BUTTON, id);
            continue;
        }
        const auto payload = json::build_json([&](JsonObject root) {
            root["name"] = action.name;
            root["unique_id"] = id;
            root["command_topic"] = ctx_.topic(type, addr, mqtt_topic::HANDSET_PRESS);
            root["payload_press"] = action.id;
            if (action.command == packet::command::CHECK) root["entity_category"] = "diagnostic";
            add_device(root);
        });
        ctx_.publish_discovery(ha_discovery::BUTTON, id, payload);
    }
}

void MqttAdapter::subscribe_handset_commands_(const Device &dev) {
    constexpr auto type = DeviceType::REMOTE;
    const uint32_t addr = dev.config.dst_address;
    ctx_.subscribe(type, addr, mqtt_topic::SET_HANDSET_CHANNEL,
        [this, addr](const char *, const char *payload) {
            if (payload == nullptr) return;
            const std::string_view value(payload);
            if (value == ELERO_HANDSET_NO_CHANNEL) {
                registry_->select_handset_channel(addr, std::nullopt);
                return;
            }
            uint8_t channel;
            const auto *end = value.data() + value.size();
            const auto result = std::from_chars(value.data(), end, channel);
            if (result.ec == std::errc{} && result.ptr == end) registry_->select_handset_channel(addr, channel);
        });
    ctx_.subscribe(type, addr, mqtt_topic::HANDSET_PRESS,
        [this, addr](const char *, const char *payload) {
            if (payload != nullptr && !registry_->command_handset(addr, std::nullopt, payload)) {
                ESP_LOGW(TAG, "Handset press rejected on remote 0x%06" PRIx32, addr);
            }
        });
    ctx_.subscribe(type, addr, mqtt_topic::SET, [this, addr](const char *, const char *payload) {
        if (payload == nullptr) return;
        const bool accepted = json::parse_json(payload, [&](JsonObject root) {
            const auto channel = root["channel"];
            const auto action = root["action"].as<JsonString>();
            return channel.is<uint8_t>() && !action.isNull() &&
                   registry_->command_handset(addr, channel.as<uint8_t>(), {action.c_str(), action.size()});
        });
        if (!accepted) ESP_LOGW(TAG, "Handset request rejected on remote 0x%06" PRIx32, addr);
    });
}

void MqttAdapter::remove_handset_discovery_(uint32_t addr) {
    constexpr auto type = DeviceType::REMOTE;
    ctx_.unsubscribe(type, addr, mqtt_topic::SET_HANDSET_CHANNEL);
    ctx_.unsubscribe(type, addr, mqtt_topic::HANDSET_PRESS);
    ctx_.unsubscribe(type, addr, mqtt_topic::SET);
    ctx_.publish(type, addr, mqtt_topic::HANDSET_CHANNEL, "", true);
    ctx_.remove_discovery(ha_discovery::SELECT, ctx_.object_id(type, addr, "channel"));
    ctx_.remove_discovery(ha_discovery::SENSOR, ctx_.object_id(type, addr, "last_channel"));
    for (const auto &action : ELERO_HANDSET_ACTIONS) {
        ctx_.remove_discovery(ha_discovery::BUTTON, ctx_.object_id(type, addr, action.id));
    }
}

void MqttAdapter::on_handset_routes_changed() {
    if (!ctx_.mqtt->is_connected()) return;
    registry_->for_each_active(DeviceType::REMOTE, [&](const Device &dev) {
        if (dev.config.is_enabled() && dev.config.updated_at != 0) publish_handset_discovery_(dev);
    });
}

void MqttAdapter::on_handset_channel_changed(const Device &dev) {
    if (!ctx_.mqtt->is_connected()) return;
    const auto address = dev.config.dst_address;
    const auto channel = registry_->handset_channel(address);
    const auto value = channel.has_value() ? std::to_string(*channel) : ELERO_HANDSET_NO_CHANNEL;
    ctx_.publish(DeviceType::REMOTE, address, mqtt_topic::HANDSET_CHANNEL, value, true);
}

void MqttAdapter::publish_remote_state_(const Device &dev) {
    if (!ctx_.mqtt->is_connected()) return;

    uint32_t addr = dev.config.dst_address;
    if (dev.rf.last_seen_ms == 0) return;
    const auto &remote = std::get<RemoteDevice>(dev.logic);

    std::string payload = json::build_json([&](JsonObject root) {
        root["rssi"] = dev.rf.last_rssi;
        root["address"] = hex_str(addr);
        root["title"] = dev.config.name;
        root["last_channel"] = remote.last_channel;
        root["last_command"] = hex_str8(remote.last_command);
        root["last_target"] = hex_str(remote.last_target);
    });

    ctx_.publish(DeviceType::REMOTE, addr, mqtt_topic::STATE, payload, false);
}

// ═══════════════════════════════════════════════════════════════════════════════
// GROUPS
// ═══════════════════════════════════════════════════════════════════════════════

bool MqttAdapter::group_type_(const NvsGroupConfig &group, DeviceType *type) const {
    if (registry_ == nullptr || !group.is_valid()) return false;

    bool found = false;
    DeviceType derived = DeviceType::REMOTE;
    for (uint8_t i = 0; i < group.member_count; ++i) {
        Device *dev = registry_->find(group.device_ids[i]);
        if (dev == nullptr || dev->is_remote() || !dev->active) return false;
        if (!found) {
            derived = dev->config.type;
            found = true;
        } else if (dev->config.type != derived) {
            return false;
        }
    }

    if (type != nullptr) *type = derived;
    return found && (derived == DeviceType::COVER || derived == DeviceType::LIGHT);
}

void MqttAdapter::publish_member_groups_(uint32_t address, bool refresh_subscriptions) {
    registry_->for_each_group([&](const NvsGroupConfig &group) {
        for (uint8_t i = 0; i < group.member_count; ++i) {
            if (group.device_ids[i] == address) {
                publish_group_discovery_(group);
                if (refresh_subscriptions) subscribe_group_commands_(group);
                break;
            }
        }
    });
}

void MqttAdapter::publish_group_discovery_(const NvsGroupConfig &group) {
    DeviceType type = DeviceType::COVER;
    if (!group_type_(group, &type)) {
        ESP_LOGW(TAG, "Skipping group discovery for '%s': invalid members", group.id);
        return;
    }

    const auto oid = ctx_.group_object_id(group.id);
    const auto command_topic = ctx_.group_topic(group.id, mqtt_topic::SET);
    const auto attributes_topic = ctx_.group_topic(group.id, mqtt_topic::ATTRIBUTES);
    const auto snapshot = registry_->group_snapshot(group, millis());

    std::string payload = json::build_json([&](JsonObject root) {
        root["name"] = group.name;
        root["has_entity_name"] = false;
        root["unique_id"] = oid;
        root["command_topic"] = command_topic;
        root["state_topic"] = ctx_.group_topic(group.id, mqtt_topic::STATE);
        root["json_attributes_topic"] = attributes_topic;
        if (type == DeviceType::COVER) {
            root["payload_open"] = action::OPEN;
            root["payload_close"] = action::CLOSE;
            root["payload_stop"] = action::STOP;
            if (snapshot.supports_position) {
                root["position_topic"] = ctx_.group_topic(group.id, mqtt_topic::POSITION);
                root["set_position_topic"] = ctx_.group_topic(group.id, mqtt_topic::SET_POSITION);
                root["position_open"] = 100;
                root["position_closed"] = 0;
            }
            Device *first = registry_ != nullptr ? registry_->find(group.device_ids[0]) : nullptr;
            if (first != nullptr) {
                root["device_class"] = ha_cover_class_str(static_cast<HaCoverClass>(first->config.ha_device_class));
            }
        } else {
            root["payload_on"] = ha_state::ON;
            root["payload_off"] = ha_state::OFF;
        }
        ctx_.add_availability(root, ctx_.group_topic(group.id, mqtt_topic::STATUS));
        JsonObject device = root["device"].to<JsonObject>();
        ctx_.add_hub_device_block(device);
    });

    ctx_.publish_discovery(type == DeviceType::COVER ? ha_discovery::COVER : ha_discovery::LIGHT,
                           oid, payload);
    publish_group_attributes_(group);
    on_group_state_changed(group, snapshot);
    ESP_LOGD(TAG, "Published %s group discovery for '%s'", device_type_str(type), group.id);
}

void MqttAdapter::publish_group_attributes_(const NvsGroupConfig &group) {
    DeviceType type = DeviceType::COVER;
    if (!group_type_(group, &type)) return;

    std::string payload = json::build_json([&](JsonObject root) {
        root["elero_kind"] = "group";
        root["device_type"] = device_type_str(type);
        root["member_count"] = static_cast<int>(group.member_count);
        auto ids = root["member_device_ids"].to<JsonArray>();
        auto names = root["member_names"].to<JsonArray>();
        for (uint8_t i = 0; i < group.member_count; ++i) {
            ids.add(hex_str(group.device_ids[i]));
            Device *dev = registry_ != nullptr ? registry_->find(group.device_ids[i]) : nullptr;
            names.add(dev != nullptr ? dev->config.name : "");
        }
    });

    ctx_.mqtt->publish(ctx_.group_topic(group.id, mqtt_topic::ATTRIBUTES).c_str(),
                       payload.c_str(), true);
}

void MqttAdapter::subscribe_group_commands_(const NvsGroupConfig &group) {
    DeviceType type = DeviceType::COVER;
    if (!group_type_(group, &type)) return;

    const std::string id = group.id;
    ctx_.mqtt->unsubscribe(ctx_.group_topic(group.id, mqtt_topic::SET).c_str());
    ctx_.mqtt->unsubscribe(ctx_.group_topic(group.id, mqtt_topic::SET_POSITION).c_str());
    if (registry_->group_snapshot(group, millis()).supports_position) {
        ctx_.mqtt->subscribe(ctx_.group_topic(group.id, mqtt_topic::SET_POSITION).c_str(),
            [this, id](const char *, const char *payload) {
                const auto target = parse_percentage(payload);
                if (!target || !registry_->set_group_position(id.c_str(), *target)) {
                    ESP_LOGW(TAG, "Invalid group position for '%s'", id.c_str());
                }
            });
    }
    ctx_.mqtt->subscribe(ctx_.group_topic(group.id, mqtt_topic::SET).c_str(),
        [this, id, type](const char *, const char *payload) {
            if (registry_ == nullptr) return;

            uint8_t cmd_byte = mqtt_payload_to_command(payload, type);
            if (cmd_byte == packet::command::INVALID) {
                ESP_LOGW(TAG, "Unknown group action for '%s': %s", id.c_str(), payload != nullptr ? payload : "<null>");
                return;
            }

            std::string error;
            if (!registry_->command_saved_group(id.c_str(), cmd_byte, &error)) {
                ESP_LOGW(TAG, "Group command failed for '%s': %s", id.c_str(),
                         error.empty() ? "unknown error" : error.c_str());
            }
        });

    ESP_LOGD(TAG, "Subscribed to group commands for '%s'", group.id);
}

void MqttAdapter::remove_group_discovery_(const char *id) {
    if (id == nullptr || id[0] == '\0') return;

    ctx_.mqtt->unsubscribe(ctx_.group_topic(id, mqtt_topic::SET).c_str());
    ctx_.mqtt->unsubscribe(ctx_.group_topic(id, mqtt_topic::SET_POSITION).c_str());
    const auto oid = ctx_.group_object_id(id);
    ctx_.remove_discovery(ha_discovery::COVER, oid);
    ctx_.remove_discovery(ha_discovery::LIGHT, oid);
    ctx_.mqtt->publish(ctx_.group_topic(id, mqtt_topic::ATTRIBUTES).c_str(), "", true);
    ctx_.mqtt->publish(ctx_.group_topic(id, mqtt_topic::STATE).c_str(), "", true);
    ctx_.mqtt->publish(ctx_.group_topic(id, mqtt_topic::POSITION).c_str(), "", true);
    ctx_.mqtt->publish(ctx_.group_topic(id, mqtt_topic::STATUS).c_str(), "", true);
    ESP_LOGD(TAG, "Removed group discovery for '%s'", id);
}

// ═══════════════════════════════════════════════════════════════════════════════
// SHARED HELPERS
// ═══════════════════════════════════════════════════════════════════════════════

// ═══════════════════════════════════════════════════════════════════════════════
// GATEWAY SENSOR — always published, keeps HA device alive with 0 child entities
// ═══════════════════════════════════════════════════════════════════════════════

void MqttAdapter::publish_gateway_discovery_() {
    auto oid = ctx_.device_id + "_gateway";
    auto st = ctx_.topic_prefix + "/gateway/state";

    std::string payload = json::build_json([&](JsonObject root) {
        root["name"] = "Active devices";
        root["has_entity_name"] = true;
        root["unique_id"] = oid;
        root["object_id"] = oid;
        root["state_topic"] = st;
        root["value_template"] = "{{ value_json.active_devices }}";
        root["unit_of_measurement"] = "devices";
        root["icon"] = "mdi:radio-tower";
        root["entity_category"] = "diagnostic";
        root["json_attributes_topic"] = st;
        root["json_attributes_template"] = "{{ value_json | tojson }}";
        ctx_.add_availability(root);
        JsonObject device = root["device"].to<JsonObject>();
        ctx_.add_hub_device_block(device);
    });

    ctx_.mqtt->publish(
        ctx_.discovery_topic(ha_discovery::SENSOR, oid).c_str(),
        payload.c_str(), true);
}

void MqttAdapter::publish_gateway_state_() {
    if (!ctx_.mqtt->is_connected() || registry_ == nullptr) return;

    size_t covers = registry_->count_active(DeviceType::COVER);
    size_t lights = registry_->count_active(DeviceType::LIGHT);
    size_t remotes = registry_->count_active(DeviceType::REMOTE);
    size_t groups = registry_->count_groups();

    std::string payload = json::build_json([&](JsonObject root) {
        root["active_devices"] = static_cast<int>(covers + lights + remotes);
        root["covers"] = static_cast<int>(covers);
        root["lights"] = static_cast<int>(lights);
        root["remotes"] = static_cast<int>(remotes);
        root["groups"] = static_cast<int>(groups);
    });

    ctx_.mqtt->publish(
        (ctx_.topic_prefix + "/gateway/state").c_str(),
        payload.c_str(), false);
}

// ═══════════════════════════════════════════════════════════════════════════════
// STALE DISCOVERY CLEANUP
// ═══════════════════════════════════════════════════════════════════════════════

void MqttAdapter::start_stale_collection_() {
    collected_topics_.clear();
    cleanup_state_ = CleanupState::COLLECTING;
    collect_start_ms_ = millis();

    // Subscribe to wildcard discovery topics to collect all retained messages
    for (size_t i = 0; i < DISCOVERY_DOMAIN_COUNT; ++i) {
        std::string topic = ctx_.discovery_prefix + "/" + DISCOVERY_DOMAINS[i] + "/+/config";
        const bool elero_select = strcmp(DISCOVERY_DOMAINS[i], ha_discovery::SELECT) == 0;
        ctx_.mqtt->subscribe(topic.c_str(),
            [this, elero_select](const char *topic, const char *payload) {
                if (cleanup_state_ != CleanupState::COLLECTING) return;
                if (payload == nullptr || payload[0] == '\0') return;

                // Only collect topics that belong to OUR device
                std::string device_id = ctx_.device_id;
                bool is_ours = json::parse_json(payload, [&](JsonObject root) -> bool {
                    JsonObject dev = root["device"];
                    if (dev.isNull()) return false;
                    JsonArray ids = dev["identifiers"];
                    if (ids.isNull() || ids.size() == 0) return false;
                    const char *id = ids[0];
                    if (id == nullptr) return false;
                    const std::string_view ident = id;
                    if (elero_select) {
                        return ident.starts_with(device_id + "_remote_") || ident.starts_with(device_id + "_cover_");
                    }
                    return ident == device_id || ident.starts_with(device_id + "_");
                });
                if (is_ours) {
                    collected_topics_.emplace_back(topic);
                }
            });
    }
}

void MqttAdapter::finish_stale_cleanup_() {
    // Unsubscribe from wildcard discovery topics
    for (size_t i = 0; i < DISCOVERY_DOMAIN_COUNT; ++i) {
        std::string topic = ctx_.discovery_prefix + "/" + DISCOVERY_DOMAINS[i] + "/+/config";
        ctx_.mqtt->unsubscribe(topic.c_str());
    }

    // Build set of discovery topics we expect to have
    std::vector<std::string> expected;
    collect_expected_topics_(expected);

    // Remove any collected topic not in the expected set
    const auto light_prefix = ctx_.discovery_prefix + "/light/" + ctx_.device_id + "_light_";
    size_t removed = 0;
    for (const auto &topic : collected_topics_) {
        bool is_expected = false;
        for (const auto &e : expected) {
            if (topic == e) { is_expected = true; break; }
        }
        if (!is_expected) {
            ESP_LOGI(TAG, "Removing stale discovery: %s", topic.c_str());
            // After a reboot the broker still has the discovery record for an offline deletion.
            if (topic.starts_with(light_prefix) && topic.size() == light_prefix.size() + 6 + strlen(mqtt_topic::CONFIG) &&
                topic.ends_with(mqtt_topic::CONFIG)) {
                const char *first = topic.data() + light_prefix.size();
                uint32_t address{};
                const auto parsed = std::from_chars(first, first + 6, address, 16);
                if (parsed.ec == std::errc{} && parsed.ptr == first + 6) clear_light_state_(address);
            }
            ctx_.mqtt->publish(topic.c_str(), "", true);
            ++removed;
        }
    }

    collected_topics_.clear();
    collected_topics_.shrink_to_fit();

    // Now publish the gateway and active discoveries
    publish_gateway_discovery_();
    publish_gateway_state_();
    republish_all_();

    cleanup_state_ = CleanupState::DONE;
    ESP_LOGI(TAG, "Stale cleanup complete: removed %zu, published %zu active",
             removed, expected.size());
}

void MqttAdapter::collect_expected_topics_(std::vector<std::string> &out) const {
    // Gateway sensor is always published
    out.push_back(ctx_.discovery_topic(ha_discovery::SENSOR, ctx_.device_id + "_gateway"));

    if (registry_ == nullptr) return;

    registry_->for_each_active([&](const Device &dev) {
        if (!dev.config.is_enabled() || dev.config.updated_at == 0) return;
        uint32_t addr = dev.config.dst_address;

        if (dev.is_cover()) {
            for (const auto &action : ELERO_COVER_ACTIONS) {
                out.push_back(ctx_.discovery_topic(ha_discovery::BUTTON,
                    ctx_.object_id(DeviceType::COVER, addr, action.action)));
            }
            out.push_back(ctx_.discovery_topic(ha_discovery::COVER, ctx_.object_id(DeviceType::COVER, addr)));
            out.push_back(ctx_.discovery_topic(ha_discovery::SELECT,
                ctx_.object_id(DeviceType::COVER, addr, ELERO_DEFAULT_REMOTE_ID)));
            out.push_back(ctx_.discovery_topic(ha_discovery::SENSOR, ctx_.object_id(DeviceType::COVER, addr, "rssi")));
            out.push_back(ctx_.discovery_topic(ha_discovery::SENSOR, ctx_.object_id(DeviceType::COVER, addr, "state")));
            out.push_back(ctx_.discovery_topic(ha_discovery::BINARY_SENSOR, ctx_.object_id(DeviceType::COVER, addr, "problem")));
        } else if (dev.is_light()) {
            out.push_back(ctx_.discovery_topic(ha_discovery::LIGHT, ctx_.object_id(DeviceType::LIGHT, addr)));
            out.push_back(ctx_.discovery_topic(ha_discovery::SENSOR, ctx_.object_id(DeviceType::LIGHT, addr, "rssi")));
            out.push_back(ctx_.discovery_topic(ha_discovery::SENSOR, ctx_.object_id(DeviceType::LIGHT, addr, "state")));
            out.push_back(ctx_.discovery_topic(ha_discovery::BINARY_SENSOR, ctx_.object_id(DeviceType::LIGHT, addr, "problem")));
        } else if (dev.is_remote()) {
            out.push_back(ctx_.discovery_topic(ha_discovery::SENSOR, ctx_.object_id(DeviceType::REMOTE, addr)));
            out.push_back(ctx_.discovery_topic(ha_discovery::SENSOR, ctx_.object_id(DeviceType::REMOTE, addr, "last_channel")));
            out.push_back(ctx_.discovery_topic(ha_discovery::SELECT, ctx_.object_id(DeviceType::REMOTE, addr, "channel")));
            const auto channels = registry_->handset_channels(addr);
            for (const auto &action : ELERO_HANDSET_ACTIONS) {
                if (registry_->handset_supports_action(addr, channels, action)) {
                    out.push_back(ctx_.discovery_topic(ha_discovery::BUTTON,
                        ctx_.object_id(DeviceType::REMOTE, addr, action.id)));
                }
            }
        }
    });

    registry_->for_each_group([&](const NvsGroupConfig &group) {
        DeviceType type = DeviceType::COVER;
        if (!group_type_(group, &type)) return;
        out.push_back(ctx_.discovery_topic(type == DeviceType::COVER ? ha_discovery::COVER : ha_discovery::LIGHT,
                                           ctx_.group_object_id(group.id)));
    });
}

// ═══════════════════════════════════════════════════════════════════════════════
// RECONNECT
// ═══════════════════════════════════════════════════════════════════════════════

void MqttAdapter::republish_all_() {
    if (registry_ == nullptr) return;

    // Re-publish discovery configs and re-subscribe to command topics (MQTT-specific)
    registry_->for_each_active([this](Device &dev) {
        if (!dev.config.is_enabled() || dev.config.updated_at == 0) return;

        if (dev.is_cover()) {
            publish_cover_discovery_(dev);
            subscribe_cover_commands_(dev);
        } else if (dev.is_light()) {
            publish_light_discovery_(dev);
            subscribe_light_commands_(dev);
        } else if (dev.is_remote()) {
            publish_remote_discovery_(dev);
            subscribe_handset_commands_(dev);
        }
    });

    registry_->for_each_group([this](const NvsGroupConfig &group) {
        publish_group_discovery_(group);
        subscribe_group_commands_(group);
    });

    // Force full state republish through the registry's snapshot→diff→notify pipeline.
    // The registry recomputes snapshots and notifies all adapters with every field.
    registry_->force_republish_all();

    ESP_LOGI(TAG, "Republished all discoveries after reconnect");
}

}  // namespace elero
}  // namespace esphome
