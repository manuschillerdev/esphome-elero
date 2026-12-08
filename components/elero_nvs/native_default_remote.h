#pragma once

#include "esphome/core/defines.h"

#ifdef ELERO_NATIVE_DEVICES
#include "../elero/default_remote.h"
#include "../elero/device_registry.h"
#include "../elero/esp_cover_shell.h"
#include "esphome/components/select/select.h"
#include "esphome/core/application.h"
#include "esphome/core/device.h"

namespace esphome::elero {

class NativeSubdeviceCover final : public EspCoverShell {
 public:
  void assign_device(esphome::Device &device) { set_device_(&device); }
};

class NativeDefaultRemote final : public select::Select {
 public:
  NativeDefaultRemote(DeviceRegistry &registry, const Device &cover, const std::string &name,
                      const std::string &id)
      : registry_(registry), address_(cover.config.dst_address) {
    constexpr uint32_t config_category = ENTITY_CATEGORY_CONFIG << ENTITY_FIELD_ENTITY_CATEGORY_SHIFT;
    device_.set_device_id(fnv1_hash(id + "_device"));
    device_.set_name(name.c_str());
    App.register_device(&device_);
    set_device_(&device_);
    App.register_select(this, ELERO_DEFAULT_REMOTE_NAME, fnv1_hash(id + "_" + ELERO_DEFAULT_REMOTE_ID), config_category);
    sync(cover);
  }

  esphome::Device &device() { return device_; }

  void sync(const Device &cover) {
    if (cover.config.dst_address != address_ || !cover.is_cover()) return;
    const auto selected = cover.default_control_link();
    const auto links = cover.control_routes.links();
    size_t index = 0;
    std::vector<std::string> names;
    names.reserve(links.size() + 1);
    if (!selected) names.emplace_back(ELERO_NO_DEFAULT_REMOTE);
    for (const auto link : links) {
      if (link == selected) index = names.size();
      names.push_back(control_link_label(link));
    }
    FixedVector<const char *> options;
    options.init(names.size());
    for (const auto &name : names) options.push_back(name.c_str());
    traits.set_options(options);
    names_.swap(names);
    publish_state(index);
  }

 protected:
  void control(size_t index) override {
    auto *cover = registry_.find(address_, DeviceType::COVER);
    if (cover == nullptr || !cover->config.is_enabled() || index >= names_.size()) return;
    const auto link = control_link_from_label(cover->control_routes.links(), names_[index]);
    if (!link || !registry_.select_control_link(*cover, *link)) {
      ESP_LOGW("elero.default_remote", "Could not select the default remote for cover 0x%06" PRIx32, address_);
      sync(*cover);
    }
  }

 private:
  DeviceRegistry &registry_;
  uint32_t address_;
  esphome::Device device_;
  std::vector<std::string> names_;
};

}  // namespace esphome::elero

#endif  // ELERO_NATIVE_DEVICES
