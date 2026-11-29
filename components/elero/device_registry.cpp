/// @file device_registry.cpp
/// @brief DeviceRegistry implementation — CRUD, NVS, RF dispatch, loop, observer notification.

#include <algorithm>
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
    if (!dev.has_command_route()) return false;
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
    // A pending group can be owned by any member's sender.
    for (auto &other : slots_) {
        if (other.active) {
            other.sender.cancel_target(dev.config.src_address, dev.config.channel,
                                       dev.config.dst_address);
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

// A group's saved members are device addresses. Keep their order when pruning.
static bool prune_group_members(NvsGroupConfig &group, auto should_remove) {
    auto *end = group.device_ids + group.member_count;
    auto *kept = std::remove_if(group.device_ids, end, should_remove);
    if (kept == end) return false;
    std::fill(kept, end, 0);
    group.member_count = static_cast<uint8_t>(kept - group.device_ids);
    return true;
}

void DeviceRegistry::restore_all() {
    if (!prefs_initialized_) {
        init_preferences();
    }

    bool complete = true;
    size_t restored = 0;
    for (size_t i = 0; i < MAX_DEVICES; ++i) {
        NvsDeviceConfig cfg{};
        ControlLinks links;
        const auto result = DeviceRecordStore::restore(i, cfg, links);
        if (result != ESP_OK && result != ESP_ERR_NVS_NOT_FOUND) {
            complete = false;
            ESP_LOGE(TAG, "Cannot read device slot %zu", i);
            continue;
        }
        if (result == ESP_OK && cfg.is_valid()) {
            const auto *existing = find(cfg.dst_address, cfg.type);
            if (existing != nullptr && existing != &slots_[i]) {
                complete = false;
                ESP_LOGE(TAG, "Duplicate device 0x%06" PRIx32 " in slots %zu and %zu; device writes disabled",
                         cfg.dst_address, slot_index(*existing), i);
                continue;
            }
            init_device(slots_[i], cfg);
            slots_[i].additional_links = std::move(links);
            ++restored;
            ESP_LOGI(TAG, "Restored %s '%s' at 0x%06" PRIx32 " (slot %zu)",
                     device_type_str(cfg.type), cfg.name,
                     cfg.dst_address, i);
        }
    }

    device_index_complete_ = complete;
    size_t restored_groups = 0;
    for (size_t i = 0; i < MAX_GROUPS; ++i) {
        NvsGroupConfig group{};
        if (group_prefs_[i].load(&group) && group.is_valid()) {
            // A device deletion can reach flash before its group edit does.
            const bool pruned = complete && prune_group_members(group, [this](uint32_t address) {
                return address != 0 && find(address) == nullptr;
            });
            if (pruned && group.member_count == 0) {
                clear_group_slot_(groups_[i]);
                continue;
            }
            std::string error;
            if (!validate_group_(group, &error)) {
                ESP_LOGW(TAG, "Skipping invalid group '%s': %s", group.id, error.c_str());
                continue;
            }
            if (pruned) persist_group_(group, i);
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
             restored, restored_groups,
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

Device *DeviceRegistry::upsert(const NvsDeviceConfig &config, std::optional<ControlLinks> links) {
    Device *existing = find(config.dst_address, config.type);
    Device *slot = existing ? existing : find_free_slot_();
    if (!slot) {
        ESP_LOGE(TAG, "No free device slot for 0x%06" PRIx32, config.dst_address);
        return nullptr;
    }

    if (config.is_cover() && (config.src_address > 0xffffff || (config.src_address == 0 && config.channel != 0)))
        return nullptr;
    const auto route = ControlLink::from(config.src_address, config.channel);
    if (!links) {
        links = existing ? existing->control_links() : ControlLinks{};
        if (config.is_cover() && route.valid()) links->push_back(route);
    }
    // The header stores the selected route. Store every other pair once, in address/channel order.
    // A cover may be routeless (its last link was forgotten); its links then all
    // live in the additional list until a newly learned link becomes the route.
    if (config.is_cover() && route.valid()) {
        if (std::erase(*links, route) == 0) return nullptr;
    } else if (!links->empty() && !config.is_cover()) {
        return nullptr;
    }
    for (auto link : *links) {
        if (!link.valid()) return nullptr;
    }
    std::sort(links->begin(), links->end());
    links->erase(std::unique(links->begin(), links->end()), links->end());

    auto stored = config;
    const size_t idx = slot_index(*slot);
    if (nvs_enabled_ && !can_save_devices()) return nullptr;
    if (nvs_enabled_) {
        stored.updated_at = std::max<uint32_t>(1, millis());
        if (!DeviceRecordStore::save(idx, stored, *links)) return nullptr;
    }
    if (existing) {
        // Queued requests retain their original RF selectors. Cancel using the
        // old identity before replacing it, including groups owned by peers.
        // Tilt-only edits apply to later requests; accepted press/release cycles
        // and unrelated movement must finish with their captured settings.
        if (existing->config.src_address != config.src_address ||
            existing->config.channel != config.channel ||
            existing->config.is_step_mode() != config.is_step_mode() ||
            (existing->config.is_enabled() && !config.is_enabled())) {
            cancel_pending_commands_(*existing);
        }
        update_device_config(*existing, stored);
        if (existing->is_cover() && !existing->has_command_route()) {
            std::get<CoverDevice>(existing->logic).target_position = cover_sm::NO_TARGET;
        }
        existing->additional_links = std::move(*links);
        notify_config_changed_(*existing);
        // A capability change can add state topics without changing the motor's
        // state. Replay the snapshot after discovery, including false/zero values.
        if (existing->rf.last_seen_ms != 0) {
            notify_state_changed_(*existing, millis(), true);
        }
        ESP_LOGI(TAG, "Updated %s '%s' at 0x%06" PRIx32,
                 device_type_str(config.type), config.name, config.dst_address);
        return existing;
    }

    init_device(*slot, stored);
    slot->additional_links = std::move(*links);
    if (config.type == DeviceType::COVER) assign_poll_stagger_();
    notify_added_(*slot);
    notify_state_changed_(*slot, millis());
    ESP_LOGI(TAG, "Added %s '%s' at 0x%06" PRIx32 " (slot %zu)",
             device_type_str(config.type), config.name,
             config.dst_address, slot_index(*slot));
    return slot;
}

bool DeviceRegistry::command_device(Device &device, uint8_t command) {
    if (device.is_cover()) return command_cover(device, command);
    if (device.is_light()) return command_light(device, command);
    return false;
}

bool DeviceRegistry::add_control_link(Device &cover, ControlLink link) {
    if (!cover.active || !cover.is_cover() || !link.valid()) return false;
    if (cover.has_control_link(link)) return true;
    auto links = cover.control_links();
    links.push_back(link);
    return upsert(cover.config, std::move(links)) != nullptr;
}

bool DeviceRegistry::remove_control_link(Device &cover, ControlLink link) {
    if (!cover.active || !cover.is_cover() || !link.valid() ||
        link == cover.command_link()) return false;
    auto links = cover.control_links();
    auto it = std::find(links.begin(), links.end(), link);
    if (it == links.end()) return true;
    links.erase(it);
    return upsert(cover.config, std::move(links)) != nullptr;
}

Device *DeviceRegistry::record_learned_link(uint32_t receiver, ControlLink link, ControlLink trained_remote) {
    if (!can_save_devices() || receiver == 0 || receiver > 0xffffff || !link.valid()) return nullptr;
    Device *cover = find(receiver, DeviceType::COVER);
    NvsDeviceConfig config{};
    ControlLinks links;
    if (cover != nullptr) {
        config = cover->config;
        links = cover->control_links();
    } else {
        config.type = DeviceType::COVER;
        config.dst_address = receiver;
        snprintf(config.name, NVS_NAME_MAX, "Blind 0x%06" PRIx32, receiver);
    }
    if (cover == nullptr || !cover->has_command_route()) {
        config.src_address = link.transmitter();
        config.channel = link.channel();
    }
    links.push_back(link);
    if (trained_remote.valid()) links.push_back(trained_remote);
    return upsert(config, std::move(links));
}

bool DeviceRegistry::forget_control_link(ControlLink link, std::vector<uint32_t> &unsaved) {
    unsaved.clear();
    if (!can_save_devices() || !link.valid()) return false;
    for (auto &slot : slots_) {
        if (!slot.active || !slot.has_control_link(link)) continue;
        auto config = slot.config;
        auto links = slot.control_links();
        std::erase(links, link);
        if (link == slot.command_link()) {
            config.src_address = 0;
            config.channel = 0;
        }
        if (!upsert(config, std::move(links))) unsaved.push_back(slot.config.dst_address);
    }
    return unsaved.empty();
}

bool DeviceRegistry::remove(uint32_t address, DeviceType type) {
    Device *dev = find(address, type);
    if (!dev) return false;

    ESP_LOGI(TAG, "Removing %s at 0x%06" PRIx32, device_type_str(type), address);
    // Clear NVS (only when persistence is enabled)
    if (nvs_enabled_ && !can_save_devices()) return false;
    if (nvs_enabled_) {
        size_t idx = slot_index(*dev);
        NvsDeviceConfig empty{};
        empty.version = 0;  // Mark as invalid
        if (!DeviceRecordStore::save(idx, empty, {})) return false;
    }

    notify_removed_(*dev);
    deactivate_device(*dev);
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

bool DeviceRegistry::command_cover_action(Device &dev, const char *action_name) {
    if (!dev.active || !dev.is_cover() || action_name == nullptr) return false;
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

bool DeviceRegistry::step_cover(Device &dev, bool up) {
    if (!dev.active || !dev.is_cover() || !dev.has_command_route()) return false;
    // Explicit steps bypass movement mode and command overrides. Both phases
    // use channel addressing; no angle or lift position is inferred from a pulse.
    if (!dev.sender.enqueue_short_press(up ? packet::command::UP : packet::command::DOWN)) return false;
    auto &cover = std::get<CoverDevice>(dev.logic);
    cover.last_motion_command_us = esp_timer_get_time();
    cover.target_position = cover_sm::NO_TARGET;
    cover.poll.on_command_queued(millis());
    return true;
}

bool DeviceRegistry::command_cover(Device &dev, uint8_t cmd_byte) {
    if (!dev.is_cover()) return false;

    auto &cover = std::get<CoverDevice>(dev.logic);
    auto ctx = cover_context(dev.config);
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
        cover.last_motion_command_us = esp_timer_get_time();
        cover.state = cover_sm::on_command(cover.state, cmd_byte, now, ctx);
        cover.target_position = cover_sm::NO_TARGET;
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
    const auto ctx = cover_context(dev.config);
    if (!cover_sm::has_position_tracking(ctx)) return false;

    const uint32_t now = millis();
    if (target == cover_sm::POSITION_OPEN)
        return queue_cover_movement_(dev, packet::command::UP, cover_sm::NO_TARGET, now);
    if (target == cover_sm::POSITION_CLOSED)
        return queue_cover_movement_(dev, packet::command::DOWN, cover_sm::NO_TARGET, now);

    const auto &cover = std::get<CoverDevice>(dev.logic);
    const auto cmd = target > cover_sm::position(cover.state, now, ctx) ? packet::command::UP : packet::command::DOWN;
    return queue_cover_movement_(dev, cmd, target, now);
}

bool DeviceRegistry::command_cover_tilt(Device &dev) {
    return command_cover_action(dev, action::TILT);
}

bool DeviceRegistry::command_light(Device &dev, uint8_t cmd_byte) {
    if (!dev.is_light() || cmd_byte == packet::command::FULL_UP ||
        cmd_byte == packet::command::FULL_DOWN) return false;

    auto &light = std::get<LightDevice>(dev.logic);
    auto ctx = light_context(dev.config);
    uint32_t now = millis();

    if (cmd_byte == packet::command::CHECK) {
        return request_check(dev);
    }

    if (cmd_byte == packet::command::DOWN || cmd_byte == packet::command::STOP) {
        cancel_pending_commands_(dev);
    }
    if (!enqueue_or_warn_(dev, cmd_byte, packet::button::PACKETS,
                          packet::msg_type::BUTTON, "command_light")) return false;
    if (cmd_byte == packet::command::DOWN) {
        light.state = light_sm::on_turn_off(light.state);
    } else if (cmd_byte == packet::command::UP) {
        light.state = light_sm::on_turn_on(light.state, now, ctx);
    }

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

bool DeviceRegistry::command_group(Device *const *devices, size_t count, uint8_t cmd_byte) {
    if (count < 2 || count > packet::GROUP_MAX_DESTS || devices == nullptr) {
        ESP_LOGW(TAG, "command_group: invalid count %zu (need 2..%d)", count, packet::GROUP_MAX_DESTS);
        return false;
    }

    DeviceType group_type = devices[0] != nullptr ? devices[0]->config.type : DeviceType::COVER;
    uint32_t src_addr = devices[0] != nullptr ? devices[0]->config.src_address : 0;
    if (group_type != DeviceType::COVER &&
        (cmd_byte == packet::command::FULL_UP || cmd_byte == packet::command::FULL_DOWN)) return false;
    for (size_t i = 0; i < count; ++i) {
        if (devices[i] == nullptr || !devices[i]->active || !devices[i]->has_command_route()) {
            ESP_LOGW(TAG, "command_group: device[%zu] is not an active controllable device", i);
            return false;
        }
        if (devices[i]->config.type != group_type) {
            ESP_LOGW(TAG, "command_group: device[%zu] has mixed type", i);
            return false;
        }
        if (devices[i]->config.src_address != src_addr) {
            ESP_LOGW(TAG, "command_group: device[%zu] has different src_address (0x%06" PRIx32 " vs 0x%06" PRIx32 ")",
                     i, devices[i]->config.src_address, src_addr);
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
        const auto channel = devices[i]->config.channel;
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
            auto &light = std::get<LightDevice>(devices[i]->logic);
            auto ctx = light_context(devices[i]->config);
            if (cmd_byte == packet::command::DOWN) {
                light.state = light_sm::on_turn_off(light.state);
            } else if (cmd_byte == packet::command::UP) {
                light.state = light_sm::on_turn_on(light.state, now, ctx);
            }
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
                     pos += snprintf(buf + pos, sizeof(buf) - pos, "%d", devices[i]->config.channel);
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
        if (dev == nullptr || !dev->has_command_route() || !dev->config.is_enabled()) {
            if (error != nullptr) *error = "Group contains unknown, disabled or non-controllable device";
            return false;
        }
        members[i] = dev;

        size_t bucket_idx = 0;
        for (; bucket_idx < bucket_count; ++bucket_idx) {
            if (bucket_src_addrs[bucket_idx] == dev->config.src_address) break;
        }
        if (bucket_idx == bucket_count) {
            bucket_src_addrs[bucket_count] = dev->config.src_address;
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
            if (dev->config.src_address == bucket_src_addrs[b]) {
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
            command_cover(dev, packet::command::STOP);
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
    if (nvs_enabled_ && !device_index_complete_) return nullptr;
    for (auto &dev : slots_) {
        if (!dev.active) return &dev;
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
    uint32_t src_addrs[NVS_GROUP_MAX_MEMBERS]{};
    uint8_t src_counts[NVS_GROUP_MAX_MEMBERS]{};
    size_t src_count = 0;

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

        if (!dev->has_command_route()) continue;
        size_t src_idx = 0;
        for (; src_idx < src_count; ++src_idx) {
            if (src_addrs[src_idx] == dev->config.src_address) break;
        }
        if (src_idx == src_count) {
            src_addrs[src_count] = dev->config.src_address;
            src_counts[src_count] = 0;
            ++src_count;
        }
        ++src_counts[src_idx];
        if (src_counts[src_idx] > packet::GROUP_MAX_DESTS) {
            return fail("Too many group members for one remote");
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

        if (!prune_group_members(group, [address](uint32_t member) { return member == address; })) continue;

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
        if (member == nullptr || member->is_remote() || !member->config.is_enabled()) return {};
        if (i == 0) state.type = member->type();
        else if (member->type() != state.type) return {};
        if (member->is_cover()) {
            const auto snapshot = compute_cover_snapshot(*member, now);
            position_sum += snapshot.position;
            all_position &= member->has_command_route() && cover_sm::has_position_tracking(cover_context(member->config));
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
