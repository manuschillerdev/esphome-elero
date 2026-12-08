#pragma once

#include "control_link.h"
#include "nvs_config.h"
#include <nvs.h>
#include <array>
#include <cstdio>
#include <cstring>
#include <type_traits>

namespace esphome::elero {

struct DeviceRecord {
  NvsDeviceConfig config;
  ControlRoutes routes;
};

// Each key holds one slot. A versioned empty record hides the old slot after
// deletion. An absent key lets the registry read the old ESPHome preference.
class DeviceRecordStore {
 public:
  static esp_err_t load(size_t slot, DeviceRecord &record) {
    Handle handle;
    auto result = nvs_open(NAMESPACE, NVS_READONLY, &handle.value);
    if (result != ESP_OK) return result;
    const auto key = slot_key(slot);
    size_t size = 0;
    result = nvs_get_blob(handle.value, key.data(), nullptr, &size);
    if (result != ESP_OK) return result;
    if (size < sizeof(Header) || size > sizeof(Header) + ControlRoutes::MAX_LINKS * sizeof(ControlLink)) {
      return ESP_ERR_NVS_INVALID_LENGTH;
    }
    std::vector<uint8_t> bytes(size);
    result = nvs_get_blob(handle.value, key.data(), bytes.data(), &size);
    if (result != ESP_OK) return result;

    Header header;
    std::memcpy(&header, bytes.data(), sizeof(header));
    if (header.version != VERSION || header.reserved != 0 ||
        size != sizeof(header) + header.link_count * sizeof(ControlLink) ||
        (header.selected != ControlRoutes::NO_SELECTION && header.selected >= header.link_count)) {
      return ESP_ERR_NVS_INVALID_LENGTH;
    }
    const auto &config = header.config;
    if ((!is_tombstone(config) && !valid_config(config)) ||
        ((!config.is_cover() || config.version == 0) && header.link_count != 0) ||
        (config.is_cover() && (config.src_address != 0 || config.channel != 0))) {
      return ESP_ERR_NVS_INVALID_LENGTH;
    }

    ControlRoutes routes;
    for (size_t i = 0; i < header.link_count; ++i) {
      ControlLink link;
      std::memcpy(&link, bytes.data() + sizeof(header) + i * sizeof(link), sizeof(link));
      if (!routes.add(link)) return ESP_ERR_NVS_INVALID_LENGTH;
    }
    if (header.selected != ControlRoutes::NO_SELECTION) routes.select(routes.links()[header.selected]);
    record = {config, std::move(routes)};
    return ESP_OK;
  }

  // The released ESP32 ESPHome preference backend stores flash preferences
  // under their decimal uint32 key in this namespace. Reading the blob directly
  // distinguishes a free slot from a failed read or a different record size.
  static esp_err_t load_legacy(uint32_t key, NvsDeviceConfig &config) {
    Handle handle;
    auto result = nvs_open("esphome", NVS_READONLY, &handle.value);
    if (result != ESP_OK) return result;
    const auto name = slot_key(key);
    size_t size = sizeof(config);
    result = nvs_get_blob(handle.value, name.data(), &config, &size);
    if (result != ESP_OK) return result;
    if (size != sizeof(config) || (!is_tombstone(config) && !valid_config(config))) {
      return ESP_ERR_NVS_INVALID_LENGTH;
    }
    return ESP_OK;
  }

  static esp_err_t save(size_t slot, const NvsDeviceConfig &config, const ControlRoutes &routes) {
    const auto links = routes.links();
    const Header header{VERSION, static_cast<uint8_t>(links.size()), routes.selected_index(), 0, config};
    std::vector<uint8_t> bytes(sizeof(header) + links.size_bytes());
    std::memcpy(bytes.data(), &header, sizeof(header));
    if (!links.empty()) std::memcpy(bytes.data() + sizeof(header), links.data(), links.size_bytes());

    Handle handle;
    auto result = nvs_open(NAMESPACE, NVS_READWRITE, &handle.value);
    if (result != ESP_OK) return result;
    const auto key = slot_key(slot);
    result = nvs_set_blob(handle.value, key.data(), bytes.data(), bytes.size());
    if (result != ESP_OK) return result;
    return nvs_commit(handle.value);
  }

  static bool valid_config(const NvsDeviceConfig &config) {
    return config.is_valid() && (config.is_cover() || config.is_light() || config.is_remote()) &&
           config.dst_address <= 0xffffff && config.src_address <= 0xffffff &&
           config.name[NVS_NAME_MAX - 1] == '\0';
  }

 private:
  static constexpr const char *NAMESPACE = "elero_devices";
  static constexpr uint8_t VERSION = 1;

  struct Header {
    uint8_t version;
    uint8_t link_count;
    uint8_t selected;
    uint8_t reserved;
    NvsDeviceConfig config;
  };
  static_assert(sizeof(Header) == 68 && std::is_trivially_copyable_v<Header>);
  static_assert(std::is_trivially_copyable_v<ControlLink>);

  struct Handle {
    nvs_handle_t value{};
    ~Handle() { if (value) nvs_close(value); }
  };

  static bool is_tombstone(const NvsDeviceConfig &config) {
    return config.version == 0 && config.dst_address == 0;
  }

  static std::array<char, 16> slot_key(size_t slot) {
    std::array<char, 16> key;
    std::snprintf(key.data(), key.size(), "%u", static_cast<unsigned>(slot));
    return key;
  }
};

}  // namespace esphome::elero
