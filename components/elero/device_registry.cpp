/// @file device_registry.cpp
/// @brief DeviceRegistry implementation — CRUD, NVS, RF dispatch, loop, observer notification.

#include <cinttypes>
#include <esp_timer.h>
#include "device_registry.h"
#include "device_record.h"
#include "state_snapshot.h"
#include "elero.h"
#include "overloaded.h"
#include "esphome/core/log.h"
#include "esphome/core/helpers.h"
#include "esphome/core/hal.h"
#include <cstring>
#include <cmath>

namespace esphome::elero {

static const char *const TAG = "elero.registry";

bool DeviceRegistry::enqueue_or_warn_(Device &dev, uint8_t cmd_byte,
                                      uint8_t packets, uint8_t type,
                                      const char *context, std::span<const uint8_t> channels) {
    if (!dev.default_control_link()) return false;
    type = dev.config.wire_packet_type(cmd_byte, type);
    if (dev.sender.enqueue(dev.config.wire_command(cmd_byte), packets, type,
                           channels, cmd_byte == packet::command::STOP)) {
        return true;
    }

    ESP_LOGW(TAG, "0x%06" PRIx32 ": failed to enqueue %s cmd=0x%02x",
             dev.config.dst_address, context, cmd_byte);
    return false;
}

bool DeviceRegistry::enqueue_check_(Device &dev, const char *context) {
    return enqueue_or_warn_(dev, packet::command::CHECK,
                            packet::limits::CHECK_PACKETS,
                            packet::msg_type::COMMAND, context);
}

void DeviceRegistry::cancel_pending_commands_(Device &dev) {
    dev.for_each_control_link([&](ControlLink link) {
        cancel_pending_commands_(link.transmitter(), link.channel(), dev.config.dst_address);
    });
}

void DeviceRegistry::cancel_pending_commands_(uint32_t transmitter, uint8_t channel, uint32_t receiver) {
    // A pending group or handset press can be owned by another receiver's sender.
    for (auto &other : slots_) {
        if (other.active) {
            other.sender.cancel_target(transmitter, channel, receiver);
        }
    }
}

// ═════════════════════════════════════════════════════════════════════════════
// LIFECYCLE
// ═════════════════════════════════════════════════════════════════════════════

void DeviceRegistry::init_preferences() {
    for (size_t i = 0; i < MAX_GROUPS; ++i) {
        group_prefs_[i] = global_preferences->make_preference<NvsGroupConfig>(
            fnv1_hash(nvs_pref_key::GROUP) + i);
    }
    hub_prefs_ = global_preferences->make_preference<NvsHubConfig>(
        fnv1_hash(nvs_pref_key::HUB));
    NvsHubConfig hub_cfg{};
    if (hub_prefs_.load(&hub_cfg) && hub_cfg.is_valid()) {
        hub_name_override_ = hub_cfg.name;
    }
    update_hub_display_name_();
    prefs_initialized_ = true;
}

void DeviceRegistry::set_default_hub_name(const std::string &name) {
    hub_default_name_ = name;
    update_hub_display_name_();
}

bool DeviceRegistry::set_hub_name_override(const std::string &name) {
    std::string trimmed = name;
    // Cap to NVS field length (minus null terminator)
    if (trimmed.size() >= NVS_HUB_NAME_MAX) {
        trimmed.resize(NVS_HUB_NAME_MAX - 1);
    }
    if (trimmed == hub_name_override_) return false;
    hub_name_override_ = trimmed;
    if (prefs_initialized_) {
        NvsHubConfig hub_cfg{};
        hub_cfg.set_name(hub_name_override_.c_str());
        if (!hub_prefs_.save(&hub_cfg)) {
            ESP_LOGW(TAG, "Failed to persist hub name to NVS");
        }
    }
    update_hub_display_name_();
    ESP_LOGI(TAG, "Hub display name set to '%s'", hub_display_name_.c_str());
    for (auto *a : adapters_) {
        a->on_hub_config_changed();
    }
    return true;
}

void DeviceRegistry::update_hub_display_name_() {
    hub_display_name_ = hub_name_override_.empty() ? hub_default_name_
                                                   : hub_name_override_;
}

void DeviceRegistry::restore_all() {
    if (!prefs_initialized_) {
        init_preferences();
    }

    const uint32_t legacy_first_key = fnv1_hash("elero_device");
    for (size_t i = 0; i < MAX_DEVICES; ++i) {
        DeviceRecord record;
        auto result = DeviceRecordStore::load(i, record);
        const bool legacy = result == ESP_ERR_NVS_NOT_FOUND;
        const uint32_t legacy_key = legacy_first_key + static_cast<uint32_t>(i);
        auto &cfg = record.config;
        if (legacy) result = DeviceRecordStore::load_legacy(legacy_key, cfg);
        if (result == ESP_ERR_NVS_NOT_FOUND) continue;
        if (result != ESP_OK) {
            invalid_device_slots_.set(i);
            if (legacy) {
                ESP_LOGE(TAG, "Cannot read legacy device slot %zu (esphome/%" PRIu32 ", error %d)",
                         i, legacy_key, result);
            } else {
                ESP_LOGE(TAG, "Cannot read device slot %zu (elero_devices/%zu, error %d)", i, i, result);
            }
            continue;
        }
        if (cfg.version == 0) continue;
        if (legacy && cfg.is_cover()) {
            record.routes = legacy_control_routes(cfg);
            cfg.src_address = 0;
            cfg.channel = 0;
        }
        cfg.updated_at = std::max<uint32_t>(1, cfg.updated_at);
        init_device(slots_[i], cfg, std::move(record.routes));
    }

    // Scan all readable records before hiding conflicts. A later copy can
    // have the same identity as more than one earlier slot.
    for (size_t i = 0; i < MAX_DEVICES; ++i) {
        const auto &left = slots_[i];
        if (!left.active) continue;
        for (size_t j = i + 1; j < MAX_DEVICES; ++j) {
            const auto &right = slots_[j];
            if (right.active && left.config.type == right.config.type &&
                left.config.dst_address == right.config.dst_address) {
                invalid_device_slots_.set(i);
                invalid_device_slots_.set(j);
                ESP_LOGE(TAG, "Duplicate %s 0x%06" PRIx32 " in device slots %zu and %zu",
                         device_type_str(left.config.type), left.config.dst_address, i, j);
            }
        }
    }
    for (size_t i = 0; i < MAX_DEVICES; ++i) {
        if (invalid_device_slots_.test(i) && slots_[i].active) deactivate_device(slots_[i]);
    }
    slots_restored_ = true;
    if (invalid_device_slots_.any()) {
        ESP_LOGE(TAG, "Device storage is read-only. Repair the listed records and restart, "
                     "or restore a backup on a gateway with empty storage");
    }

    size_t restored_groups = 0;
    for (size_t i = 0; i < MAX_GROUPS; ++i) {
        NvsGroupConfig group{};
        if (group_prefs_[i].load(&group) && group.is_valid()) {
            std::string error;
            if (!validate_group_(group, &error)) {
                ESP_LOGW(TAG, "Skipping invalid group '%s': %s", group.id, error.c_str());
                continue;
            }
            groups_[i] = group;
            ++restored_groups;
            ESP_LOGI(TAG, "Restored group '%s' (%s, %u members)",
                     group.name, group.id, group.member_count);
        }
    }

    // Notify adapters (discovery configs, subscriptions) and queue one CHECK
    // per cover to get real state from each blind. STATUS responses drive
    // state through the normal dispatch_status_ → notify_state_changed_ pipeline.
    uint32_t now = millis();
    uint32_t cover_idx = 0;
    for (auto &dev : slots_) {
        if (dev.active) {
            notify_added_(dev);
            if (dev.is_cover()) {
                bool queued = enqueue_check_(dev, "restore_all");
                auto &cover = std::get<CoverDevice>(dev.logic);
                cover.poll.offset_ms = cover_idx * packet::timing::POLL_OFFSET_SPACING;
                if (queued) {
                    cover.poll.on_poll_queued(now);
                }
                ++cover_idx;
            }
        }
    }

    ESP_LOGI(TAG, "Restored %zu devices and %zu groups from NVS (%zu covers, %zu lights, %zu remotes)",
             count_active(), restored_groups,
             count_active(DeviceType::COVER),
             count_active(DeviceType::LIGHT),
             count_active(DeviceType::REMOTE));
}

void DeviceRegistry::add_adapter(OutputAdapter *adapter) {
    adapters_.push_back(adapter);
}

void DeviceRegistry::setup_adapters() {
    for (auto *a : adapters_) {
        a->setup(*this);
    }
}


// ═════════════════════════════════════════════════════════════════════════════
// CRUD
// ═════════════════════════════════════════════════════════════════════════════

static bool cover_needs_stop(const Device &dev, std::optional<ControlLink> link = std::nullopt) {
    const auto *cover = std::get_if<CoverDevice>(&dev.logic);
    if (cover == nullptr) return false;

    if (cover->target_position != cover_sm::NO_TARGET && (!link || link == dev.default_control_link())) return true;
    return link ? dev.sender.has_pending_stop_on(link->transmitter(), link->channel()) : dev.sender.has_pending_stop();
}

static bool reject_edit_during_cover_stop(const Device &dev) {
    if (!cover_needs_stop(dev)) return false;
    ESP_LOGW(TAG, "0x%06" PRIx32 ": Wait until the cover stops before changing its route or movement settings",
             dev.config.dst_address);
    return true;
}

Device *DeviceRegistry::upsert(const NvsDeviceConfig &config, std::optional<ControlRoutes> routes) {
    if (!DeviceRecordStore::valid_config(config) || (routes && !config.is_cover())) return nullptr;

    Device *existing = find(config.dst_address, config.type);
    Device *slot = existing ? existing : find_free_slot_();
    if (!slot) {
        ESP_LOGE(TAG, "No free device slot for 0x%06" PRIx32, config.dst_address);
        return nullptr;
    }

    auto stored = config;
    if (!routes) {
        routes = existing ? existing->control_routes : ControlRoutes{};
        // The legacy edit form supplies one route. Keep any other known links.
        const auto link = ControlLink::from(config.src_address, config.channel);
        if (config.is_cover() && link.valid()) {
            if (!routes->contains(link) && !routes->add(link)) return nullptr;
            routes->select(link);
        }
    }
    if (config.is_cover()) {
        stored.src_address = 0;
        stored.channel = 0;
    }
    bool cancel_queued_work = false;
    if (existing) {
        auto route = routes->selected();
        const auto light_link = ControlLink::from(config.src_address, config.channel);
        if (config.is_light() && light_link.valid()) route = light_link;
        cancel_queued_work = existing->default_control_link() != route ||
            existing->config.is_step_mode() != config.is_step_mode() ||
            (existing->config.is_enabled() && !config.is_enabled());
        const bool changes_stop = cancel_queued_work ||
            existing->config.configured_command(packet::command::STOP) != config.configured_command(packet::command::STOP) ||
            existing->config.open_duration_ms != config.open_duration_ms ||
            existing->config.close_duration_ms != config.close_duration_ms;
        if (changes_stop && reject_edit_during_cover_stop(*existing)) return nullptr;
    }
    if (!save_device_(slot_index(*slot), stored, *routes)) return nullptr;

    if (existing) {
        // Cancel queued work using the old settings, including work queued
        // by another device on a shared channel.
        if (cancel_queued_work) cancel_pending_commands_(*existing);
        update_device_config(*existing, stored, std::move(*routes));
        notify_config_changed_(*existing);
        // A capability change can add state topics without changing the motor's state.
        if (existing->rf.last_seen_ms != 0) notify_state_changed_(*existing, millis(), true);
        if (!existing->is_remote()) notify_handset_routes_changed_();
        ESP_LOGI(TAG, "Updated %s '%s' at 0x%06" PRIx32,
                 device_type_str(stored.type), stored.name, stored.dst_address);
        return existing;
    }

    init_device(*slot, stored, std::move(*routes));
    if (stored.is_cover()) assign_poll_stagger_();
    notify_added_(*slot);
    notify_state_changed_(*slot, millis());
    if (!slot->is_remote()) notify_handset_routes_changed_();
    ESP_LOGI(TAG, "Added %s '%s' at 0x%06" PRIx32 " (slot %zu)",
             device_type_str(stored.type), stored.name, stored.dst_address, slot_index(*slot));
    return slot;
}

bool DeviceRegistry::add_control_link(Device &cover, ControlLink link, bool select) {
    if (!cover.active || !cover.is_cover() || find(cover.config.dst_address, DeviceType::COVER) != &cover) return false;
    auto routes = cover.control_routes;
    if (routes.contains(link)) return !select || select_control_link(cover, link);
    if (!routes.add(link)) return false;
    if (select) routes.select(link);
    return save_control_routes_(cover, std::move(routes));
}

bool DeviceRegistry::select_control_link(Device &cover, ControlLink link) {
    if (!cover.active || !cover.is_cover() || find(cover.config.dst_address, DeviceType::COVER) != &cover) return false;
    if (cover.control_routes.selected() == link) return true;
    auto routes = cover.control_routes;
    if (!routes.select(link)) return false;
    return save_control_routes_(cover, std::move(routes));
}

bool DeviceRegistry::forget_control_link(Device &cover, ControlLink link) {
    if (!cover.active || !cover.is_cover() || find(cover.config.dst_address, DeviceType::COVER) != &cover) return false;
    auto routes = cover.control_routes;
    if (!routes.forget(link)) return false;
    return save_control_routes_(cover, std::move(routes));
}

std::vector<uint32_t> DeviceRegistry::receivers_using_link(ControlLink link) const {
    std::vector<uint32_t> receivers;
    if (!link.valid()) return receivers;
    for_each_active([&](const Device &dev) {
        if (dev.config.updated_at == 0) return;
        const bool matches = dev.is_cover() ? dev.control_routes.contains(link) : dev.default_control_link() == link;
        if (matches) receivers.push_back(dev.config.dst_address);
    });
    std::sort(receivers.begin(), receivers.end());
    receivers.erase(std::unique(receivers.begin(), receivers.end()), receivers.end());
    return receivers;
}

bool DeviceRegistry::link_needed_for_cover_stop(ControlLink link) const {
    return std::ranges::any_of(slots_, [link](const Device &dev) {
        return dev.active && cover_needs_stop(dev, link);
    });
}

bool DeviceRegistry::save_control_routes_(Device &cover, ControlRoutes routes) {
    if (cover.default_control_link() != routes.selected() && reject_edit_during_cover_stop(cover)) return false;
    auto config = cover.config;
    const bool links_changed = !std::ranges::equal(cover.control_routes.links(), routes.links());
    if (!save_device_(slot_index(cover), config, routes)) return false;
    update_device_config(cover, config, std::move(routes));
    for (auto *adapter : adapters_) adapter->on_control_routes_changed(cover);
    if (links_changed) notify_handset_routes_changed_();
    return true;
}

bool DeviceRegistry::remove(uint32_t address, DeviceType type) {
    Device *dev = find(address, type);
    if (!dev || reject_edit_during_cover_stop(*dev)) return false;

    NvsDeviceConfig empty{};
    empty.version = 0;
    if (!save_device_(slot_index(*dev), empty, {})) return false;

    ESP_LOGI(TAG, "Removing %s at 0x%06" PRIx32, device_type_str(type), address);
    notify_removed_(*dev);
    deactivate_device(*dev);
    if (type != DeviceType::REMOTE) notify_handset_routes_changed_();
    prune_device_from_groups_(address);
    return true;
}

NvsGroupConfig *DeviceRegistry::upsert_group(const NvsGroupConfig &config, std::string *error) {
    if (!validate_group_(config, error)) return nullptr;

    NvsGroupConfig *existing = find_group(config.id);
    if (existing != nullptr) {
        *existing = config;
        persist_group_(*existing, static_cast<size_t>(existing - groups_.data()));
        notify_group_upserted_(*existing);
        ESP_LOGI(TAG, "Updated group '%s' (%s, %u members)",
                 existing->name, existing->id, existing->member_count);
        return existing;
    }

    NvsGroupConfig *slot = find_free_group_slot_();
    if (slot == nullptr) {
        if (error != nullptr) *error = "No free group slot";
        ESP_LOGE(TAG, "No free slot for group '%s'", config.id);
        return nullptr;
    }

    *slot = config;
    persist_group_(*slot, static_cast<size_t>(slot - groups_.data()));
    notify_group_upserted_(*slot);
    ESP_LOGI(TAG, "Added group '%s' (%s, %u members)",
             slot->name, slot->id, slot->member_count);
    return slot;
}

bool DeviceRegistry::remove_group(const char *id) {
    NvsGroupConfig *group = find_group(id);
    if (group == nullptr) return false;

    char removed_id[NVS_GROUP_ID_MAX]{};
    strncpy(removed_id, group->id, NVS_GROUP_ID_MAX - 1);
    ESP_LOGI(TAG, "Removing group '%s'", removed_id);
    notify_group_removed_(removed_id);
    clear_group_slot_(*group);
    return true;
}

NvsGroupConfig *DeviceRegistry::find_group(const char *id) {
    if (id == nullptr || id[0] == '\0') return nullptr;
    for (auto &group : groups_) {
        if (group.is_valid() && strncmp(group.id, id, NVS_GROUP_ID_MAX) == 0) {
            return &group;
        }
    }
    return nullptr;
}

const NvsGroupConfig *DeviceRegistry::find_group(const char *id) const {
    if (id == nullptr || id[0] == '\0') return nullptr;
    for (const auto &group : groups_) {
        if (group.is_valid() && strncmp(group.id, id, NVS_GROUP_ID_MAX) == 0) {
            return &group;
        }
    }
    return nullptr;
}

Device *DeviceRegistry::find(uint32_t address, DeviceType type) {
    for (auto &dev : slots_) {
        if (dev.active && dev.config.dst_address == address && dev.config.type == type) {
            return &dev;
        }
    }
    return nullptr;
}

Device *DeviceRegistry::find(uint32_t address) {
    for (auto &dev : slots_) {
        if (dev.active && dev.config.dst_address == address) {
            return &dev;
        }
    }
    return nullptr;
}

// ═════════════════════════════════════════════════════════════════════════════
// COMMAND DISPATCH
// ═════════════════════════════════════════════════════════════════════════════

bool DeviceRegistry::command_cover_action(Device &dev, const char *action_name, std::string *error) {
    if (!dev.active || !dev.is_cover() || action_name == nullptr) return false;
    if (!dev.default_control_link()) {
        if (error != nullptr) *error = SELECT_ROUTE_MESSAGE;
        ESP_LOGW(TAG, "0x%06" PRIx32 ": %s", dev.config.dst_address, SELECT_ROUTE_MESSAGE);
        return false;
    }
    if (strcmp(action_name, action::STEP_UP) == 0) return step_cover(dev, true);
    if (strcmp(action_name, action::STEP_DOWN) == 0) return step_cover(dev, false);
    const uint8_t command = elero_action_to_command(action_name);
    if (command == packet::command::INVALID) return false;
    return command_cover(dev, command);
}

bool DeviceRegistry::command_cover_action(uint32_t address, const char *action_name) {
    if (action_name == nullptr) return false;
    auto *dev = find_entity_cover_(address, strcmp(action_name, action::STOP) == 0);
    return dev != nullptr && command_cover_action(*dev, action_name);
}

Device *DeviceRegistry::find_entity_cover_(uint32_t address, bool allow_unpublished_stop) {
    auto *dev = find(address, DeviceType::COVER);
    if (dev == nullptr) return nullptr;
    // Entity-bound actions must not outlive publication. Explicit STOP remains
    // available; manual web controls use the Device& overload independently.
    if (!dev->config.is_enabled() && !allow_unpublished_stop) return nullptr;
    return dev;
}

bool DeviceRegistry::command_cover(uint32_t address, uint8_t cmd_byte) {
    auto *dev = find_entity_cover_(address, cmd_byte == packet::command::STOP);
    return dev != nullptr && command_cover(*dev, cmd_byte);
}

bool DeviceRegistry::set_cover_position(uint32_t address, float target) {
    auto *dev = find_entity_cover_(address);
    return dev != nullptr && set_cover_position(*dev, target);
}

bool DeviceRegistry::command_cover_tilt(uint32_t address, float target) {
    auto *dev = find_entity_cover_(address);
    if (dev == nullptr || !dev->config.supports_tilt ||
        !std::isfinite(target) || target < 0.0f || target > 1.0f) return false;

    if (dev->config.is_step_tilt()) {
        // HA's percentage selects a direction, never an absolute angle. Reuse
        // short press admission, release, and override bypass from one path.
        return command_cover_action(*dev, target >= 0.5f ? action::STEP_UP : action::STEP_DOWN);
    }
    return command_cover_tilt(*dev);
}

static void apply_cover_step(Device &dev, uint32_t now) {
    auto &cover = std::get<CoverDevice>(dev.logic);
    cover.last_motion_command_us = esp_timer_get_time();
    cover.target_position = cover_sm::NO_TARGET;
    cover.poll.on_command_queued(now);
}

bool DeviceRegistry::step_cover(Device &dev, bool up) {
    if (!dev.active || !dev.is_cover() || !dev.default_control_link()) return false;
    // Explicit steps bypass movement mode and command overrides. Both phases
    // use channel addressing; no angle or lift position is inferred from a pulse.
    if (!dev.sender.enqueue_short_press(up ? packet::command::UP : packet::command::DOWN)) return false;
    apply_cover_step(dev, millis());
    return true;
}

static void apply_cover_stop(Device &dev, uint32_t now) {
    auto &cover = std::get<CoverDevice>(dev.logic);
    cover.last_motion_command_us = esp_timer_get_time();
    cover.state = cover_sm::on_command(cover.state, packet::command::STOP, now, cover_context(dev.config));
    cover.target_position = cover_sm::NO_TARGET;
}

bool DeviceRegistry::command_cover(Device &dev, uint8_t cmd_byte) {
    if (!dev.active || !dev.is_cover()) return false;
    if (!dev.default_control_link()) {
        ESP_LOGW(TAG, "0x%06" PRIx32 ": %s", dev.config.dst_address, SELECT_ROUTE_MESSAGE);
        return false;
    }

    uint32_t now = millis();

    if (cmd_byte == packet::command::CHECK) {
        return request_check(dev);
    }

    if (cmd_byte == packet::command::STOP) {
        cancel_pending_commands_(dev);
        if (!enqueue_or_warn_(dev, cmd_byte, packet::button::PACKETS,
                                packet::msg_type::COMMAND,
                                "command_cover(stop)")) return false;
        (void) enqueue_check_(dev, "command_cover(stop)");
        apply_cover_stop(dev, now);
    } else {
        return queue_cover_movement_(dev, cmd_byte, cover_sm::NO_TARGET, now);
    }

    notify_state_changed_(dev, now);
    return true;
}

static void apply_cover_movement(Device &dev, uint8_t cmd, float target, uint32_t now) {
    auto &cover = std::get<CoverDevice>(dev.logic);
    cover.last_motion_command_us = esp_timer_get_time();
    cover.target_position = target;
    if (cmd == packet::command::FULL_UP) cmd = packet::command::UP;
    if (cmd == packet::command::FULL_DOWN) cmd = packet::command::DOWN;
    if (cmd == packet::command::UP) cover.last_direction = cover_sm::Operation::OPENING;
    if (cmd == packet::command::DOWN) cover.last_direction = cover_sm::Operation::CLOSING;
    cover.state = cover_sm::on_command(cover.state, cmd, now, cover_context(dev.config));
    cover.poll.on_command_queued(now);
}

bool DeviceRegistry::queue_cover_movement_(Device &dev, uint8_t cmd, float target, uint32_t now) {
    if (!enqueue_or_warn_(dev, cmd, packet::button::PACKETS,
                          packet::msg_type::BUTTON, "cover movement")) return false;

    (void) enqueue_check_(dev, "cover movement");
    apply_cover_movement(dev, cmd, target, now);
    notify_state_changed_(dev, now);
    return true;
}

bool DeviceRegistry::set_cover_position(Device &dev, float target) {
    if (!dev.active || !dev.is_cover() || !dev.config.is_enabled() ||
        !std::isfinite(target) || target < cover_sm::POSITION_CLOSED || target > cover_sm::POSITION_OPEN)
        return false;
    const auto link = dev.default_control_link();
    if (!link) {
        ESP_LOGW(TAG, "0x%06" PRIx32 ": %s", dev.config.dst_address, SELECT_ROUTE_MESSAGE);
        return false;
    }
    const auto ctx = cover_context(dev.config);
    if (!cover_sm::has_position_tracking(ctx)) return false;

    const uint32_t now = millis();
    if (target == cover_sm::POSITION_OPEN)
        return queue_cover_movement_(dev, packet::command::UP, cover_sm::NO_TARGET, now);
    if (target == cover_sm::POSITION_CLOSED)
        return queue_cover_movement_(dev, packet::command::DOWN, cover_sm::NO_TARGET, now);

    if (hub_ && hub_->is_channel_removal_pending(*link)) {
        ESP_LOGW(TAG, "0x%06" PRIx32 ": Wait until the radio channel removal finishes", dev.config.dst_address);
        return false;
    }

    const auto &cover = std::get<CoverDevice>(dev.logic);
    const auto cmd = target > cover_sm::position(cover.state, now, ctx) ? packet::command::UP : packet::command::DOWN;
    return queue_cover_movement_(dev, cmd, target, now);
}

bool DeviceRegistry::command_cover_tilt(Device &dev) {
    return command_cover_action(dev, action::TILT);
}

static void apply_light_command(Device &dev, uint8_t command, uint32_t now) {
    auto &light = std::get<LightDevice>(dev.logic);
    if (command == packet::command::DOWN) {
        light.state = light_sm::on_turn_off(light.state);
    } else if (command == packet::command::UP) {
        light.state = light_sm::on_turn_on(light.state, now, light_context(dev.config));
    }
}

bool DeviceRegistry::command_light(Device &dev, uint8_t cmd_byte) {
    if (!dev.is_light() || cmd_byte == packet::command::FULL_UP ||
        cmd_byte == packet::command::FULL_DOWN) return false;

    uint32_t now = millis();

    if (cmd_byte == packet::command::CHECK) {
        return request_check(dev);
    }

    if (cmd_byte == packet::command::DOWN || cmd_byte == packet::command::STOP) {
        cancel_pending_commands_(dev);
    }
    if (!enqueue_or_warn_(dev, cmd_byte, packet::button::PACKETS,
                          packet::msg_type::BUTTON, "command_light")) return false;
    apply_light_command(dev, cmd_byte, now);
    notify_state_changed_(dev, now);
    return true;
}

void DeviceRegistry::set_light_brightness(Device &dev, float brightness) {
    if (!dev.is_light()) return;

    auto &light = std::get<LightDevice>(dev.logic);
    auto ctx = light_context(dev.config);
    uint32_t now = millis();

    if (brightness <= 0.0f) {
        light.state = light_sm::on_turn_off(light.state);
        dev.sender.clear_queue();
        (void) enqueue_or_warn_(dev, packet::command::DOWN,
                                packet::button::PACKETS,
                                packet::msg_type::BUTTON,
                                "set_light_brightness(off)");
    } else if (!light_sm::supports_brightness(ctx)) {
        light.state = light_sm::on_turn_on(light.state, now, ctx);
        (void) enqueue_or_warn_(dev, packet::command::UP,
                                packet::button::PACKETS,
                                packet::msg_type::BUTTON,
                                "set_light_brightness(on)");
    } else {
        light.state = light_sm::on_set_brightness(light.state, brightness, now, ctx);
        if (std::holds_alternative<light_sm::DimmingUp>(light.state)) {
            (void) enqueue_or_warn_(dev, packet::command::UP,
                                    packet::button::PACKETS,
                                    packet::msg_type::BUTTON,
                                    "set_light_brightness(dim_up)");
        } else if (std::holds_alternative<light_sm::DimmingDown>(light.state)) {
            (void) enqueue_or_warn_(dev, packet::command::DOWN,
                                    packet::button::PACKETS,
                                    packet::msg_type::BUTTON,
                                    "set_light_brightness(dim_down)");
        } else if (light_sm::is_on(light.state)) {
            (void) enqueue_or_warn_(dev, packet::command::UP,
                                    packet::button::PACKETS,
                                    packet::msg_type::BUTTON,
                                    "set_light_brightness(on_state)");
        }
    }

    notify_state_changed_(dev, now);
}

Device *DeviceRegistry::find_handset_(uint32_t transmitter) {
    auto *remote = find(transmitter, DeviceType::REMOTE);
    if (remote != nullptr && remote->config.is_enabled() && remote->config.updated_at != 0) return remote;
    return nullptr;
}

std::vector<uint8_t> DeviceRegistry::handset_channels(uint32_t transmitter) const {
    std::vector<uint8_t> channels;
    for_each_handset_receiver_(slots_, transmitter, [&](const Device &, uint8_t channel) {
        if (std::find(channels.begin(), channels.end(), channel) == channels.end()) channels.push_back(channel);
    });
    std::sort(channels.begin(), channels.end());
    return channels;
}

std::optional<uint8_t> DeviceRegistry::handset_channel(uint32_t transmitter) {
    const auto *remote = find_handset_(transmitter);
    return remote != nullptr ? std::get<RemoteDevice>(remote->logic).handset_channel : std::nullopt;
}

bool DeviceRegistry::select_handset_channel(uint32_t transmitter, std::optional<uint8_t> channel) {
    auto *remote = find_handset_(transmitter);
    if (remote == nullptr) return false;
    if (channel.has_value()) {
        const auto channels = handset_channels(transmitter);
        if (!std::binary_search(channels.begin(), channels.end(), *channel)) return false;
    }
    auto &selected = std::get<RemoteDevice>(remote->logic).handset_channel;
    if (selected == channel) return true;
    selected = channel;
    for (auto *adapter : adapters_) adapter->on_handset_channel_changed(*remote);
    return true;
}

void DeviceRegistry::notify_handset_routes_changed_() {
    for_each_active(DeviceType::REMOTE, [&](const Device &dev) {
        const uint32_t transmitter = dev.config.dst_address;
        if (const auto selected = handset_channel(transmitter); selected.has_value()) {
            const auto channels = handset_channels(transmitter);
            if (!std::binary_search(channels.begin(), channels.end(), *selected)) {
                select_handset_channel(transmitter, std::nullopt);
            }
        }
    });
    for (auto *adapter : adapters_) adapter->on_handset_routes_changed();
}

struct DeviceRegistry::HandsetPlan {
    struct Target {
        Device *device;
        uint8_t command;
    };
    std::array<Target, MAX_DEVICES> targets{};
    size_t count{0};
    bool selector{false};
};

static bool handset_receiver_matches(const Device &dev, HandsetReceiver receiver) {
    switch (receiver) {
        case HandsetReceiver::COVER: return dev.is_cover();
        case HandsetReceiver::LIGHT: return dev.is_light();
        case HandsetReceiver::DIMMABLE_LIGHT: return dev.is_light() && dev.config.dim_duration_ms != 0;
        case HandsetReceiver::ANY: return true;
    }
    return false;
}

DeviceRegistry::HandsetPlan DeviceRegistry::plan_handset_(uint32_t transmitter, uint8_t channel,
                                                         const HandsetAction &action) {
    HandsetPlan plan;
    size_t linked_count = 0;
    size_t selector_count = 0;
    bool selectors_match = true;
    for_each_handset_receiver_(slots_, transmitter, [&](Device &dev, uint8_t linked_channel) {
        if (linked_channel != channel) return;
        ++linked_count;
        if (!handset_receiver_matches(dev, action.receiver)) return;
        const uint8_t command = action.short_press ? action.command : dev.config.wire_command(action.command);
        const bool targeted = action.command == packet::command::CHECK ||
            (dev.is_cover() && action.command == packet::command::STOP) ||
            (!action.short_press && dev.config.wire_packet_type(action.command, packet::msg_type::BUTTON) ==
                                       packet::msg_type::COMMAND);
        if (!targeted) {
            ++selector_count;
            if (plan.count != 0 && plan.targets[0].command != command) selectors_match = false;
        }
        plan.targets[plan.count++] = {&dev, command};
    });
    if (selector_count != 0) {
        // A selector reaches the entire channel. All known receivers must use
        // the same selector command before we can send it once for the channel.
        if (selector_count != linked_count || !selectors_match) plan.count = 0;
        plan.selector = true;
    }
    return plan;
}

bool DeviceRegistry::handset_supports_action(uint32_t transmitter, std::span<const uint8_t> channels,
                                            const HandsetAction &action) {
    return std::any_of(channels.begin(), channels.end(), [&](uint8_t channel) {
        return plan_handset_(transmitter, channel, action).count != 0;
    });
}

void DeviceRegistry::apply_handset_command_(Device &dev, uint32_t transmitter, uint8_t channel,
                                            const HandsetAction &action, uint32_t now) {
    if (dev.is_cover()) {
        auto &cover = std::get<CoverDevice>(dev.logic);
        if (action.command == packet::command::CHECK) {
            cover.poll.on_poll_queued(now);
            return;
        }
        if (action.short_press) {
            apply_cover_step(dev, now);
            return;
        }
        const auto check = packet::command::CHECK;
        (void) dev.sender.enqueue_on_route(transmitter, channel, dev.config.wire_command(check),
                                           packet::limits::CHECK_PACKETS, packet::msg_type::COMMAND);
        if (action.command == packet::command::STOP) {
            apply_cover_stop(dev, now);
        } else {
            apply_cover_movement(dev, action.command, cover_sm::NO_TARGET, now);
        }
    } else if (action.receiver == HandsetReceiver::LIGHT) {
        apply_light_command(dev, action.command, now);
    }
    notify_state_changed_(dev, now);
}

bool DeviceRegistry::command_handset(uint32_t transmitter, std::optional<uint8_t> channel, std::string_view action_id) {
    auto *remote = find_handset_(transmitter);
    if (remote == nullptr) return false;
    if (!channel.has_value()) channel = std::get<RemoteDevice>(remote->logic).handset_channel;
    if (!channel.has_value()) return false;
    const auto action = std::find_if(ELERO_HANDSET_ACTIONS.begin(), ELERO_HANDSET_ACTIONS.end(),
                                     [action_id](const HandsetAction &entry) { return entry.id == action_id; });
    if (action == ELERO_HANDSET_ACTIONS.end()) return false;
    const auto plan = plan_handset_(transmitter, *channel, *action);
    if (plan.count == 0) return false;

    const bool stop = action->command == packet::command::STOP;
    if (stop || action_id == action::OFF) {
        for (size_t i = 0; i < plan.count; ++i) {
            cancel_pending_commands_(*plan.targets[i].device);
        }
    }
    const uint32_t now = millis();
    const uint8_t packets = action->command == packet::command::CHECK ? packet::limits::CHECK_PACKETS
                                                                    : packet::button::PACKETS;
    const auto enqueue = [&](const HandsetPlan::Target &target, uint8_t type) {
        auto &sender = target.device->sender;
        if (action->short_press) return sender.enqueue_short_press_on_route(transmitter, *channel, target.command);
        return sender.enqueue_on_route(transmitter, *channel, target.command, packets, type, stop);
    };
    if (plan.selector && !enqueue(plan.targets[0], packet::msg_type::BUTTON)) return false;

    bool accepted = true;
    for (size_t i = 0; i < plan.count; ++i) {
        const auto &target = plan.targets[i];
        if (plan.selector || enqueue(target, packet::msg_type::COMMAND)) {
            apply_handset_command_(*target.device, transmitter, *channel, *action, now);
        } else {
            accepted = false;
        }
    }
    return accepted;
}

bool DeviceRegistry::command_group(Device *const *devices, size_t count, uint8_t cmd_byte) {
    if (count < 2 || count > packet::GROUP_MAX_DESTS || devices == nullptr) {
        ESP_LOGW(TAG, "command_group: invalid count %zu (need 2..%d)", count, packet::GROUP_MAX_DESTS);
        return false;
    }

    DeviceType group_type = devices[0] != nullptr ? devices[0]->config.type : DeviceType::COVER;
    const auto lead_route = devices[0] != nullptr ? devices[0]->default_control_link() : std::nullopt;
    if (!lead_route) return false;
    const auto src_addr = lead_route->transmitter();
    if (group_type != DeviceType::COVER &&
        (cmd_byte == packet::command::FULL_UP || cmd_byte == packet::command::FULL_DOWN)) return false;
    for (size_t i = 0; i < count; ++i) {
        if (devices[i] == nullptr || !devices[i]->active || devices[i]->is_remote()) {
            ESP_LOGW(TAG, "command_group: device[%zu] is not an active controllable device", i);
            return false;
        }
        if (devices[i]->config.type != group_type) {
            ESP_LOGW(TAG, "command_group: device[%zu] has mixed type", i);
            return false;
        }
        const auto route = devices[i]->default_control_link();
        if (!route || route->transmitter() != src_addr) {
            ESP_LOGW(TAG, "command_group: device[%zu] does not use remote 0x%06" PRIx32, i, src_addr);
            return false;
        }
    }

    // STOP/CHECK are per-device. A selector packet also cannot combine
    // motor variants that map this action to different wire commands.
    bool individual = cmd_byte == packet::command::CHECK || cmd_byte == packet::command::STOP;
    for (size_t i = 0; i < count; ++i) {
        individual |= devices[i]->config.wire_command(cmd_byte) != devices[0]->config.wire_command(cmd_byte);
        individual |= devices[i]->config.wire_packet_type(cmd_byte, packet::msg_type::BUTTON) == packet::msg_type::COMMAND;
    }
    if (individual) {
        bool accepted = true;
        for (size_t i = 0; i < count; ++i) {
            const bool queued = devices[i]->is_cover() ? command_cover(*devices[i], cmd_byte)
                                                       : command_light(*devices[i], cmd_byte);
            accepted = queued && accepted;
        }
        return accepted;
    }

    // Queue an owned selector list; the sender's single-device template stays unchanged.
    Device &lead = *devices[0];
    uint8_t channels[packet::GROUP_MAX_DESTS]{};
    size_t channel_count = 0;
    for (size_t i = 0; i < count; ++i) {
        const auto channel = devices[i]->default_control_link()->channel();
        if (std::find(channels, channels + channel_count, channel) == channels + channel_count) {
            channels[channel_count++] = channel;
        }
    }

    // Enqueue the command (3x press) via the lead device's sender.
    // RX/status handling remains per-device; for covers we follow up with
    // individual CHECK commands so each blind reports its own state.
    if (!enqueue_or_warn_(lead, cmd_byte, packet::button::PACKETS,
                          packet::msg_type::BUTTON, "command_group(lead)", {channels, channel_count})) {
        return false;
    }
    if (group_type == DeviceType::COVER) {
        for (size_t i = 0; i < count; ++i) {
            (void) enqueue_check_(*devices[i], "command_group(check)");
        }
    }

    uint32_t now = millis();
    for (size_t i = 0; i < count; ++i) {
        if (devices[i]->is_cover()) {
            apply_cover_movement(*devices[i], cmd_byte, cover_sm::NO_TARGET, now);
        } else if (devices[i]->is_light()) {
            apply_light_command(*devices[i], cmd_byte, now);
        }
        notify_state_changed_(*devices[i], now);
    }

    ESP_LOGI(TAG, "Group command 0x%02x via remote 0x%06" PRIx32 " to %zu %s devices (channels: %s)",
             cmd_byte, src_addr, count, device_type_str(group_type),
             [&]() {
                 static char buf[128];
                 size_t pos = 0;
                 for (size_t i = 0; i < count && pos < sizeof(buf) - 4; ++i) {
                     if (i > 0) buf[pos++] = ',';
                     pos += snprintf(buf + pos, sizeof(buf) - pos, "%d", devices[i]->default_control_link()->channel());
                 }
                 return buf;
             }());
    return true;
}

bool DeviceRegistry::command_saved_group(const char *id, uint8_t cmd_byte, std::string *error) {
    const NvsGroupConfig *group = find_group(id);
    if (group == nullptr) {
        if (error != nullptr) *error = "Unknown group";
        return false;
    }
    if (cmd_byte == packet::command::INVALID) {
        if (error != nullptr) *error = "Invalid command";
        return false;
    }

    Device *members[NVS_GROUP_MAX_MEMBERS]{};
    uint32_t bucket_src_addrs[NVS_GROUP_MAX_MEMBERS]{};
    uint8_t bucket_counts[NVS_GROUP_MAX_MEMBERS]{};
    size_t bucket_count = 0;

    for (uint8_t i = 0; i < group->member_count; ++i) {
        Device *dev = find(group->device_ids[i]);
        if (dev == nullptr || dev->is_remote() || !dev->config.is_enabled()) {
            if (error != nullptr) *error = "Group contains unknown, disabled or non-controllable device";
            return false;
        }
        const auto route = dev->default_control_link();
        if (!route) {
            if (error != nullptr) *error = SELECT_ROUTE_MESSAGE;
            return false;
        }
        const auto transmitter = route->transmitter();
        members[i] = dev;

        size_t bucket_idx = 0;
        for (; bucket_idx < bucket_count; ++bucket_idx) {
            if (bucket_src_addrs[bucket_idx] == transmitter) break;
        }
        if (bucket_idx == bucket_count) {
            bucket_src_addrs[bucket_count] = transmitter;
            bucket_counts[bucket_count] = 0;
            ++bucket_count;
        }
        ++bucket_counts[bucket_idx];
        if (bucket_counts[bucket_idx] > packet::GROUP_MAX_DESTS) {
            if (error != nullptr) *error = "Too many group members for one remote";
            return false;
        }
    }

    // Re-validate at command time so deleted/changed devices cannot create an
    // invalid protocol transaction.
    if (!validate_group_(*group, error)) return false;

    bool accepted = true;
    for (size_t b = 0; b < bucket_count; ++b) {
        Device *bucket_devices[packet::GROUP_MAX_DESTS]{};
        size_t count = 0;
        for (uint8_t i = 0; i < group->member_count; ++i) {
            Device *dev = members[i];
            if (dev->default_control_link()->transmitter() == bucket_src_addrs[b]) {
                bucket_devices[count++] = dev;
            }
        }

        bool queued;
        if (count == 1) {
            Device &dev = *bucket_devices[0];
            queued = dev.is_cover() ? command_cover(dev, cmd_byte) : command_light(dev, cmd_byte);
        } else {
            queued = command_group(bucket_devices, count, cmd_byte);
        }
        accepted = queued && accepted;
    }

    if (!accepted) {
        if (error != nullptr) {
            *error = "Command queue full for one or more group members; "
                     "other members may have accepted the command";
        }
        return false;
    }
    ESP_LOGI(TAG, "Saved group '%s' command 0x%02x dispatched in %zu remote bucket(s)",
             group->id, cmd_byte, bucket_count);
    return true;
}

bool DeviceRegistry::request_check(Device &dev) {
    if (!dev.active) return false;
    bool queued = enqueue_check_(dev, "request_check");
    if (queued && dev.is_cover()) {
        auto &cover = std::get<CoverDevice>(dev.logic);
        cover.poll.on_poll_queued(millis());
    }
    return queued;
}

// ═════════════════════════════════════════════════════════════════════════════
// RF DISPATCH
// ═════════════════════════════════════════════════════════════════════════════

void DeviceRegistry::on_rf_packet(const RfPacketInfo &pkt, uint32_t now) {
    // Notify all adapters of raw RF packet (web UI needs this)
    notify_rf_packet_(pkt);
    if (pkt.raw_only) return;

    if (packet::is_status_packet(pkt.type)) {
        // Status packets: src is the blind/light reporting status
        Device *dev = find(pkt.src);
        if (dev && dev->active) {
            // Raw packet observers above retain the original timestamp and RSSI.
            // An older report cannot describe the result of a newer command.
            if (const auto *cover = std::get_if<CoverDevice>(&dev->logic);
                cover && pkt.decoded_at_us < cover->last_motion_command_us) return;
            const bool first_report = dev->rf.last_seen_ms == 0;
            dev->rf.last_seen_ms = now;
            dev->rf.last_rssi = pkt.rssi;
            dev->rf.record_status(pkt.state);
            dispatch_status_(*dev, pkt.state, now, first_report);
        }
    } else if (packet::carries_command(pkt.type)) {
        // Remote commands/selector actions are passive — auto-discover the remote.
        // The blind's status response (via dispatch_status_) handles device state.
        track_remote_(pkt, now);
    }
}

void DeviceRegistry::dispatch_status_(Device &dev, uint8_t state_byte, uint32_t now, bool first_report) {
    std::visit(overloaded{
        [&](CoverDevice &cover) {
            auto ctx = cover_context(dev.config);
            cover.state = cover_sm::on_rf_status(cover.state, state_byte, now, ctx);
            cover.poll.on_rf_received(now);

            // Track tilt state from RF
            if (state_byte == packet::state::TILT ||
                state_byte == packet::state::TOP_TILT) {
                cover.tilted = true;
            } else if (state_byte == packet::state::TOP ||
                       state_byte == packet::state::BOTTOM ||
                       state_byte == packet::state::MOVING_UP ||
                       state_byte == packet::state::MOVING_DOWN ||
                       state_byte == packet::state::START_MOVING_UP ||
                       state_byte == packet::state::START_MOVING_DOWN) {
                cover.tilted = false;
            }
        },
        [&](LightDevice &light) {
            auto ctx = light_context(dev.config);
            light.state = light_sm::on_rf_status(light.state, state_byte, now, ctx);
        },
        [](RemoteDevice &) {},
    }, dev.logic);

    // The first RF report must publish even values matching registration-time
    // defaults: MQTT suppresses those defaults until a device is observed.
    // Subsequent reports use the normal diff to deduplicate unchanged values.
    notify_state_changed_(dev, now, first_report);
}


void DeviceRegistry::track_remote_(const RfPacketInfo &pkt, uint32_t now) {
    // Check if we already track this remote (active, any enabled state)
    Device *existing = find(pkt.src, DeviceType::REMOTE);
    if (existing) {
        existing->rf.last_seen_ms = now;
        existing->rf.last_rssi = pkt.rssi;
        auto &remote = std::get<RemoteDevice>(existing->logic);
        remote.last_command = pkt.command;
        remote.last_target = pkt.dst;
        remote.last_channel = pkt.channel;
        // Only broadcast state for enabled remotes (disabled = unpublished)
        if (existing->config.is_enabled()) {
            notify_state_changed_(*existing, now);
        }
        return;
    }

    // Auto-discover new remote
    NvsDeviceConfig cfg{};
    cfg.type = DeviceType::REMOTE;
    cfg.dst_address = pkt.src;
    cfg.channel = pkt.channel;
    snprintf(cfg.name, NVS_NAME_MAX, DEFAULT_REMOTE_NAME_FMT, pkt.src);

    Device *slot = find_free_slot_();
    if (!slot) {
        ESP_LOGW(TAG, "No free slot for remote 0x%06" PRIx32, pkt.src);
        return;
    }

    init_device(*slot, cfg);
    auto &remote = std::get<RemoteDevice>(slot->logic);
    remote.last_command = pkt.command;
    remote.last_target = pkt.dst;
    remote.last_channel = pkt.channel;
    slot->rf.last_seen_ms = now;
    slot->rf.last_rssi = pkt.rssi;
    // Don't persist — auto-discovered remotes are ephemeral until user saves.
    // updated_at remains 0, so adapters know not to publish to MQTT.
    notify_added_(*slot);
    // Prime the Published cache so subsequent identical packets dedupe to zero.
    // Without this, every echo/retransmit of the first observed packet would fire
    // a full publish — see ELERO_GROUP_INVESTIGATION.md §8.1.
    notify_state_changed_(*slot, now);
    ESP_LOGI(TAG, "Discovered remote 0x%06" PRIx32 " (slot %zu)", pkt.src, slot_index(*slot));
}

// ═════════════════════════════════════════════════════════════════════════════
// LOOP
// ═════════════════════════════════════════════════════════════════════════════

void DeviceRegistry::loop(uint32_t now) {
    for (auto &dev : slots_) {
        if (!dev.active) continue;
        if (dev.is_cover() && !dev.config.is_enabled()) {
            // Hidden covers accept manual commands without background polling.
            // Lights must also finish timed dimming and send RELEASE.
            if (hub_ != nullptr) dev.sender.process_queue(now, hub_, "elero.manual");
            continue;
        }

        std::visit(overloaded{
            [&](CoverDevice &cover) { loop_cover_(dev, cover, now); },
            [&](LightDevice &light) { loop_light_(dev, light, now); },
            [](RemoteDevice &) {},
        }, dev.logic);
    }

    notify_group_states_(now);

    // Drive adapter loops (MQTT reconnect, etc.)
    for (auto *a : adapters_) {
        a->loop();
    }
}

void DeviceRegistry::loop_cover_(Device &dev, CoverDevice &cover, uint32_t now) {
    auto ctx = cover_context(dev.config);

    // 1. Tick — check movement timeout and post-stop cooldown
    bool was_stopping = std::holds_alternative<cover_sm::Stopping>(cover.state);
    auto old_idx = cover.state.index();
    cover.state = cover_sm::on_tick(cover.state, now, ctx);
    bool state_type_changed = (cover.state.index() != old_idx);

    // 2. Poll if due — single packet suffices (blind is mains-powered, always
    //    listening). If missed, retry via normal poll interval.
    bool moving = cover_sm::is_moving(cover.state);
    if (!moving && !dev.sender.has_pending_commands()) cover.target_position = cover_sm::NO_TARGET;
    if (cover.poll.should_poll(now, moving)) {
        if (enqueue_check_(dev, "loop_cover(poll)")) {
            cover.poll.on_poll_queued(now);
        }
    }

    // 3. Post-stop verification — after Stopping cooldown expires, verify the
    //    blind's actual resting position (frozen estimate may drift).
    if (state_type_changed && was_stopping && std::holds_alternative<cover_sm::Idle>(cover.state)) {
        if (enqueue_check_(dev, "loop_cover(post_stop_check)")) {
            cover.poll.on_poll_queued(now);
        }
    }

    // 4. Intermediate position stop — if cover has position tracking and
    //    has reached its target position, stop it.
    if (moving && cover_sm::has_position_tracking(ctx) && cover.target_position >= cover_sm::POSITION_CLOSED) {
        float pos = cover_sm::position(cover.state, now, ctx);
        bool at_target = false;
        if (std::holds_alternative<cover_sm::Opening>(cover.state)) {
            at_target = pos >= cover.target_position;
        } else if (std::holds_alternative<cover_sm::Closing>(cover.state)) {
            at_target = pos <= cover.target_position;
        }
        // Don't send stop for fully open/closed — the blind handles those endpoints
        if (at_target && cover.target_position > cover_sm::POSITION_CLOSED && cover.target_position < cover_sm::POSITION_OPEN) {
            cancel_pending_commands_(dev);
            if (enqueue_or_warn_(dev, packet::command::STOP, packet::button::PACKETS,
                                 packet::msg_type::COMMAND, "loop_cover(target_stop)")) {
                (void) enqueue_check_(dev, "loop_cover(target_stop)");
                apply_cover_stop(dev, now);
                state_type_changed = true;
            }
        }
    }

    // 5. Process command queue
    if (hub_) {
        dev.sender.process_queue(now, hub_, "elero.cover");
    }

    // 6. Notify state changes
    if (state_type_changed) {
        notify_state_changed_(dev, now);
    } else if (moving &&
               (now - dev.last_published_ms) >= packet::timing::PUBLISH_THROTTLE_MS) {
        // Throttled position updates during movement
        notify_state_changed_(dev, now);
    }
}

void DeviceRegistry::loop_light_(Device &dev, LightDevice &light, uint32_t now) {
    auto ctx = light_context(dev.config);

    // 1. Tick — check dimming completion
    auto old_idx = light.state.index();
    light.state = light_sm::on_tick(light.state, now, ctx);
    bool state_type_changed = (light.state.index() != old_idx);

    // 2. Send RELEASE when dimming completes (freeze brightness on the receiver).
    //    Button packets use RELEASE (0x00) instead of STOP (0x10).
    if (state_type_changed && !light_sm::is_dimming(light.state) &&
        light_sm::is_on(light.state)) {
        (void) enqueue_or_warn_(dev, packet::button::RELEASE,
                                packet::button::PACKETS,
                                packet::msg_type::BUTTON,
                                "loop_light(release)");
    }

    // 3. Process command queue
    if (hub_) {
        dev.sender.process_queue(now, hub_, "elero.light");
    }

    // 4. Notify state changes
    if (state_type_changed) {
        notify_state_changed_(dev, now);
    } else if (light_sm::is_dimming(light.state) &&
               (now - dev.last_published_ms) >= packet::timing::PUBLISH_THROTTLE_MS) {
        notify_state_changed_(dev, now);
    }
}

// ═════════════════════════════════════════════════════════════════════════════
// ITERATION
// ═════════════════════════════════════════════════════════════════════════════

size_t DeviceRegistry::count_active() const {
    size_t n = 0;
    for (const auto &dev : slots_) {
        if (dev.active) ++n;
    }
    return n;
}

size_t DeviceRegistry::count_active(DeviceType type) const {
    size_t n = 0;
    for (const auto &dev : slots_) {
        if (dev.active && dev.config.type == type) ++n;
    }
    return n;
}

size_t DeviceRegistry::count_groups() const {
    size_t n = 0;
    for (const auto &group : groups_) {
        if (group.is_valid()) ++n;
    }
    return n;
}

// ═════════════════════════════════════════════════════════════════════════════
// PERSISTENCE
// ═════════════════════════════════════════════════════════════════════════════

bool DeviceRegistry::save_device_(size_t index, NvsDeviceConfig &config, const ControlRoutes &routes) {
    if (!nvs_enabled_) return true;
    if (!can_save_devices()) return false;
    config.updated_at = std::max<uint32_t>(1, millis());
    const auto result = DeviceRecordStore::save(index, config, routes);
    if (result == ESP_OK) return true;
    ESP_LOGE(TAG, "Cannot save device slot %zu (%d)", index, result);
    return false;
}

void DeviceRegistry::persist_group_(const NvsGroupConfig &group, size_t slot_idx) {
    if (!prefs_initialized_ || slot_idx >= MAX_GROUPS) return;
    if (!group_prefs_[slot_idx].save(&group)) {
        ESP_LOGW(TAG, "Failed to persist group '%s'", group.id);
    }
}

// ═════════════════════════════════════════════════════════════════════════════
// INTERNAL HELPERS
// ═════════════════════════════════════════════════════════════════════════════

Device *DeviceRegistry::find_free_slot_() {
    for (size_t i = 0; i < MAX_DEVICES; ++i) {
        if (!slots_[i].active && !invalid_device_slots_.test(i)) return &slots_[i];
    }
    return nullptr;
}

NvsGroupConfig *DeviceRegistry::find_free_group_slot_() {
    for (auto &group : groups_) {
        if (!group.is_valid()) return &group;
    }
    return nullptr;
}

bool DeviceRegistry::validate_group_(const NvsGroupConfig &config, std::string *error) const {
    auto fail = [error](const char *msg) {
        if (error != nullptr) *error = msg;
        return false;
    };

    if (config.id[0] == '\0') return fail("Missing group id");
    if (config.name[0] == '\0') return fail("Missing group name");
    if (config.member_count == 0) return fail("Group requires at least 1 device");
    if (config.member_count > NVS_GROUP_MAX_MEMBERS) return fail("Too many group members");

    DeviceType derived_type = DeviceType::REMOTE;
    uint32_t seen[NVS_GROUP_MAX_MEMBERS]{};
    size_t seen_count = 0;

    for (uint8_t i = 0; i < config.member_count; ++i) {
        uint32_t address = config.device_ids[i];
        if (address == 0) return fail("Group contains empty device id");
        for (size_t j = 0; j < seen_count; ++j) {
            if (seen[j] == address) return fail("Group contains duplicate device id");
        }
        seen[seen_count++] = address;

        const Device *dev = nullptr;
        for (const auto &slot : slots_) {
            if (slot.active && slot.config.dst_address == address) {
                dev = &slot;
                break;
            }
        }
        if (dev == nullptr) return fail("Group contains unknown device id");
        if (dev->is_remote()) return fail("Groups cannot contain remotes");
        if (i == 0) {
            derived_type = dev->config.type;
        } else if (dev->config.type != derived_type) {
            return fail("Group cannot mix cover and light devices");
        }
    }
    return true;
}

void DeviceRegistry::clear_group_slot_(NvsGroupConfig &group) {
    size_t idx = static_cast<size_t>(&group - groups_.data());
    NvsGroupConfig empty{};
    empty.version = 0;
    if (prefs_initialized_ && idx < MAX_GROUPS) {
        group_prefs_[idx].save(&empty);
    }
    group = empty;
}

void DeviceRegistry::prune_device_from_groups_(uint32_t address) {
    for (auto &group : groups_) {
        if (!group.is_valid()) continue;

        bool changed = false;
        uint8_t write = 0;
        for (uint8_t read = 0; read < group.member_count; ++read) {
            if (group.device_ids[read] == address) {
                changed = true;
                continue;
            }
            group.device_ids[write++] = group.device_ids[read];
        }
        if (!changed) continue;

        for (uint8_t i = write; i < group.member_count; ++i) {
            group.device_ids[i] = 0;
        }
        group.member_count = write;

        if (group.member_count == 0) {
            char removed_id[NVS_GROUP_ID_MAX]{};
            strncpy(removed_id, group.id, NVS_GROUP_ID_MAX - 1);
            notify_group_removed_(removed_id);
            clear_group_slot_(group);
        } else {
            persist_group_(group, static_cast<size_t>(&group - groups_.data()));
            notify_group_upserted_(group);
        }
    }
}

size_t DeviceRegistry::slot_index(const Device &dev) const {
    return static_cast<size_t>(&dev - slots_.data());
}

void DeviceRegistry::notify_added_(const Device &dev) {
    for (auto *a : adapters_) a->on_device_added(dev);
}

void DeviceRegistry::notify_removed_(const Device &dev) {
    for (auto *a : adapters_) a->on_device_removed(dev);
}

void DeviceRegistry::notify_state_changed_(Device &dev, uint32_t now, bool force) {
    uint16_t changes = 0;

    if (dev.is_cover()) {
        auto snap = compute_cover_snapshot(dev, now);
        changes = diff_and_update_cover(snap, std::get<CoverDevice>(dev.logic).published);
    } else if (dev.is_light()) {
        auto snap = compute_light_snapshot(dev, now);
        changes = diff_and_update_light(snap, std::get<LightDevice>(dev.logic).published);
    } else if (dev.is_remote()) {
        auto snap = compute_remote_snapshot(dev);
        changes = diff_and_update_remote(snap, std::get<RemoteDevice>(dev.logic).published);
    }

    if (force) changes = state_change::ALL;

    if (changes == 0) {
        ESP_LOGVV(TAG, "0x%06" PRIx32 ": notify suppressed (no changes)", dev.config.dst_address);
        return;
    }

    ESP_LOGD(TAG, "0x%06" PRIx32 ": publish [%s] (0x%04x)",
             dev.config.dst_address, state_change_str(changes), changes);

    dev.last_published_ms = now;
    for (auto *a : adapters_) a->on_state_changed(dev, changes);
}

void DeviceRegistry::notify_config_changed_(const Device &dev) {
    for (auto *a : adapters_) a->on_config_changed(dev);
}

void DeviceRegistry::notify_rf_packet_(const RfPacketInfo &pkt) {
    for (auto *a : adapters_) a->on_rf_packet(pkt);
}

void DeviceRegistry::notify_group_upserted_(const NvsGroupConfig &group) {
    for (auto *a : adapters_) a->on_group_upserted(group);
    notify_group_states_(millis(), true);
}

void DeviceRegistry::notify_group_removed_(const char *id) {
    for (auto *a : adapters_) a->on_group_removed(id);
}

GroupStateSnapshot DeviceRegistry::group_snapshot(const NvsGroupConfig &group, uint32_t now) const {
    GroupStateSnapshot state;
    if (!group.is_valid()) return state;
    float position_sum = 0.0f;
    bool all_position = true;
    bool opening = false, closing = false;
    for (uint8_t i = 0; i < group.member_count; ++i) {
        const Device *member = nullptr;
        for (const auto &dev : slots_) {
            if (dev.active && dev.config.dst_address == group.device_ids[i]) {
                member = &dev;
                break;
            }
        }
        if (member == nullptr || !member->config.is_enabled() || !member->default_control_link()) return {};
        if (i == 0) state.type = member->type();
        else if (member->type() != state.type) return {};
        if (member->is_cover()) {
            const auto snapshot = compute_cover_snapshot(*member, now);
            position_sum += snapshot.position;
            all_position &= cover_sm::has_position_tracking(cover_context(member->config));
            opening |= snapshot.operation == cover_sm::Operation::OPENING;
            closing |= snapshot.operation == cover_sm::Operation::CLOSING;
        } else {
            const auto snapshot = compute_light_snapshot(*member, now);
            position_sum += snapshot.brightness;
            state.is_on |= snapshot.is_on;
            all_position = false;
        }
    }
    state.valid = true;
    state.supports_position = all_position;
    state.position_pct = static_cast<int>(std::lround(position_sum * PERCENT_SCALE / group.member_count));
    state.operation = opening ? cover_sm::Operation::OPENING
                             : closing ? cover_sm::Operation::CLOSING : cover_sm::Operation::IDLE;
    return state;
}

bool DeviceRegistry::set_group_position(const char *id, float target, std::string *error) {
    const auto *group = find_group(id);
    if (group == nullptr || !group_snapshot(*group, millis()).supports_position ||
        !std::isfinite(target) || target < 0.0f || target > 1.0f) {
        if (error != nullptr) *error = "Group position unavailable or invalid";
        ESP_LOGW(TAG, "Group position rejected for '%s'", id != nullptr ? id : "<null>");
        return false;
    }
    bool accepted = true;
    for (uint8_t i = 0; i < group->member_count; ++i) {
        if (!set_cover_position(*find(group->device_ids[i]), target)) accepted = false;
    }
    if (!accepted && error != nullptr) *error = "One or more group members rejected the position command";
    return accepted;
}

void DeviceRegistry::notify_group_states_(uint32_t now, bool force) {
    for (size_t i = 0; i < groups_.size(); ++i) {
        if (!groups_[i].is_valid()) {
            group_published_[i] = {};
            continue;
        }
        const auto snapshot = group_snapshot(groups_[i], now);
        if (!force && snapshot == group_published_[i]) continue;
        group_published_[i] = snapshot;
        for (auto *adapter : adapters_) adapter->on_group_state_changed(groups_[i], snapshot);
    }
}

void DeviceRegistry::force_republish_all() {
    uint32_t now = millis();
    notify_group_states_(now, true);
    for (auto &dev : slots_) {
        if (!dev.active) continue;
        // Skip devices we've never heard from via RF — their FSM state is
        // just the default (Idle{POSITION_CLOSED}), not reality. The boot
        // CHECK poll will query them and real STATUS responses will publish.
        if (dev.rf.last_seen_ms == 0) continue;

        // Resetting to defaults is insufficient: false tilt/off values can equal
        // the defaults and disappear from the diff. Explicitly send all fields.
        notify_state_changed_(dev, now, true);
    }
}

void DeviceRegistry::assign_poll_stagger_() {
    uint32_t cover_idx = 0;
    for (auto &dev : slots_) {
        if (!dev.active || !dev.is_cover()) continue;
        auto &cover = std::get<CoverDevice>(dev.logic);
        cover.poll.offset_ms = cover_idx * packet::timing::POLL_OFFSET_SPACING;
        ++cover_idx;
    }
}

}  // namespace esphome::elero
