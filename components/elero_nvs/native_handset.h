#pragma once

#include "esphome/core/defines.h"

#ifdef ELERO_NATIVE_DEVICES
#include <algorithm>
#include <memory>
#include "../elero/device_registry.h"
#include "esphome/components/api/custom_api_device.h"
#include "esphome/components/button/button.h"
#include "esphome/components/select/select.h"
#include "esphome/components/sensor/sensor.h"
#include "esphome/core/application.h"
#include "esphome/core/device.h"

namespace esphome::elero {

static_assert(ELERO_HANDSET_ACTIONS.size() == ELERO_NATIVE_HANDSET_ACTION_COUNT,
              "Native button capacity must match the handset actions");

class NativeHandsetChannel final : public select::Select {
 public:
  NativeHandsetChannel(DeviceRegistry &registry, uint32_t address, esphome::Device &device,
                       std::vector<uint8_t> channels)
      : registry_(registry), address_(address), channels_(std::move(channels)) {
    set_device_(&device);
    names_.reserve(channels_.size());
    for (auto channel : channels_) names_.push_back(std::to_string(channel));
    FixedVector<const char *> options;
    options.init(names_.size() + 1);
    options.push_back(ELERO_HANDSET_NO_CHANNEL);
    for (const auto &name : names_) options.push_back(name.c_str());
    traits.set_options(options);
  }

  std::span<const uint8_t> channels() const { return channels_; }

  void sync() {
    const auto channel = registry_.handset_channel(address_);
    const auto it = channel.has_value() ? std::find(channels_.begin(), channels_.end(), *channel) : channels_.end();
    publish_state(it == channels_.end() ? size_t{0} : static_cast<size_t>(it - channels_.begin()) + 1);
  }

 protected:
  void control(size_t index) override {
    if (index >= size()) return;
    const auto channel = index == 0 ? std::nullopt : std::optional<uint8_t>(channels_[index - 1]);
    registry_.select_handset_channel(address_, channel);
  }

 private:
  DeviceRegistry &registry_;
  uint32_t address_;
  std::vector<uint8_t> channels_;
  std::vector<std::string> names_;
};

class NativeHandsetButton final : public button::Button {
 public:
  NativeHandsetButton(DeviceRegistry &registry, uint32_t address, esphome::Device &device,
                      const char *action)
      : registry_(registry), address_(address), action_(action) {
    set_device_(&device);
  }

 protected:
  void press_action() override {
    if (!registry_.command_handset(address_, std::nullopt, action_)) {
      ESP_LOGW("elero.handset", "Handset press rejected on remote 0x%06" PRIx32, address_);
    }
  }

 private:
  DeviceRegistry &registry_;
  uint32_t address_;
  const char *action_;
};

class NativeHandsetLastChannel final : public sensor::Sensor {
 public:
  explicit NativeHandsetLastChannel(esphome::Device &device) { set_device_(&device); }
};

class NativeHandset {
 public:
  NativeHandset(DeviceRegistry &registry, uint32_t address, const std::string &name, const std::string &id)
      : address_(address), channel_(registry, address, device_, registry.handset_channels(address)),
        last_channel_(device_) {
    constexpr uint32_t diagnostic = ENTITY_CATEGORY_DIAGNOSTIC << ENTITY_FIELD_ENTITY_CATEGORY_SHIFT;
    device_.set_device_id(fnv1_hash(id));
    device_.set_name(name.c_str());
    App.register_device(&device_);
    App.register_select(&channel_, "Channel", fnv1_hash(id + "_channel"), 0);
    App.register_sensor(&last_channel_, "Last channel heard", fnv1_hash(id + "_last_channel"), diagnostic);
    last_channel_.set_accuracy_decimals(0);
    channel_.sync();

    for (const auto &action : ELERO_HANDSET_ACTIONS) {
      if (!registry.handset_supports_action(address, channel_.channels(), action)) continue;
      auto &button = buttons_.emplace_back(std::make_unique<NativeHandsetButton>(registry, address, device_, action.id));
      const uint32_t category = action.command == packet::command::CHECK ? diagnostic : 0;
      App.register_button(button.get(), action.name, fnv1_hash(id + "_" + action.id), category);
    }
  }

  void sync_channel(const Device &dev) {
    if (dev.config.dst_address == address_) channel_.sync();
  }

  void publish(const Device &dev, uint16_t changes) {
    if (!dev.is_remote() || dev.config.dst_address != address_ || !dev.config.is_enabled() ||
        dev.rf.last_seen_ms == 0 || !(changes & state_change::REMOTE_ACTIVITY)) return;
    last_channel_.publish_state(std::get<RemoteDevice>(dev.logic).last_channel);
  }

 private:
  uint32_t address_;
  esphome::Device device_;
  NativeHandsetChannel channel_;
  NativeHandsetLastChannel last_channel_;
  std::vector<std::unique_ptr<NativeHandsetButton>> buttons_;
};

class NativeHandsetService final : public api::CustomAPIDevice {
 public:
  void setup(DeviceRegistry &registry) {
    registry_ = &registry;
    register_service(&NativeHandsetService::press_, "elero_handset_press", {"remote", "channel", "action"});
  }

 private:
  void press_(int32_t remote, int32_t channel, std::string action) {
    if (remote <= 0 || remote > 0xFFFFFF || channel < 0 || channel > UINT8_MAX ||
        !registry_->command_handset(static_cast<uint32_t>(remote), static_cast<uint8_t>(channel), action)) {
      ESP_LOGW("elero.handset", "Handset request rejected");
    }
  }

  DeviceRegistry *registry_{nullptr};
};

}  // namespace esphome::elero

#endif  // ELERO_NATIVE_DEVICES
