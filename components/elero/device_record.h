#pragma once

#include "control_link.h"
#include "nvs_config.h"
#include "esphome/core/helpers.h"
#include "esphome/core/log.h"
#include <nvs.h>
#include <cstdio>
#include <cstring>
#include <type_traits>

namespace esphome::elero {

// One atomic blob per slot. Its fixed header is followed by zero or more additional
// remote/channel pairs. The selected route is already present in the header.
// A version-zero header is a tombstone, including for slots with legacy preferences.
class DeviceRecordStore {
 public:
  static esp_err_t restore(size_t slot, NvsDeviceConfig &config, ControlLinks &links) {
    const auto result = load(slot, config, links);
    if (result != ESP_ERR_NVS_NOT_FOUND) return result;
    const uint32_t legacy_key = fnv1_hash("elero_device") + slot;
    Handle handle;
    auto error = nvs_open("esphome", NVS_READONLY, &handle.value);
    if (error != ESP_OK) return error;
    char key[16];
    snprintf(key, sizeof(key), "%lu", static_cast<unsigned long>(legacy_key));
    size_t size = sizeof(config);
    error = nvs_get_blob(handle.value, key, &config, &size);
    if (error != ESP_OK) return error;
    if (size != sizeof(config)) return ESP_ERR_NVS_INVALID_LENGTH;
    if (config.version == 0) return ESP_ERR_NVS_NOT_FOUND;
    if (!config.is_valid()) return ESP_ERR_NVS_INVALID_LENGTH;
    // The legacy header already contains the first link and selected route.
    // Keep the device available if space is low. The next boot retries the copy.
    links.clear();
    if (!save(slot, config, links)) ESP_LOGW("elero.registry", "Device slot %zu migration pending", slot);
    return ESP_OK;
  }

  static bool save(size_t slot, const NvsDeviceConfig &config, const ControlLinks &links) {
    Handle handle;
    if (nvs_open("elero_devices", NVS_READWRITE, &handle.value) != ESP_OK) return false;
    static_assert(std::is_trivially_copyable_v<ControlLink>);
    char key[16];
    snprintf(key, sizeof(key), "v1_%u", static_cast<unsigned>(slot));
    const size_t bytes = links.size() * sizeof(ControlLink);
    std::vector<uint8_t> blob(sizeof(config) + bytes);
    std::memcpy(blob.data(), &config, sizeof(config));
    if (bytes != 0) std::memcpy(blob.data() + sizeof(config), links.data(), bytes);
    return nvs_set_blob(handle.value, key, blob.data(), blob.size()) == ESP_OK && nvs_commit(handle.value) == ESP_OK;
  }

 private:
  static esp_err_t load(size_t slot, NvsDeviceConfig &config, ControlLinks &links) {
    Handle handle;
    esp_err_t result = nvs_open("elero_devices", NVS_READONLY, &handle.value);
    if (result != ESP_OK) return result;
    char key[16];
    snprintf(key, sizeof(key), "v1_%u", static_cast<unsigned>(slot));
    size_t size = 0;
    result = nvs_get_blob(handle.value, key, nullptr, &size);
    if (result != ESP_OK) return result;
    if (size < sizeof(config) || (size - sizeof(config)) % sizeof(ControlLink) != 0)
      return ESP_ERR_NVS_INVALID_LENGTH;
    std::vector<uint8_t> blob(size);
    result = nvs_get_blob(handle.value, key, blob.data(), &size);
    if (result != ESP_OK) return result;
    std::memcpy(&config, blob.data(), sizeof(config));
    if (config.version != 0 && !config.is_valid()) return ESP_ERR_NVS_INVALID_LENGTH;
    links.resize((size - sizeof(config)) / sizeof(ControlLink));
    if (!links.empty()) std::memcpy(links.data(), blob.data() + sizeof(config), size - sizeof(config));
    return ESP_OK;
  }

  struct Handle {
    nvs_handle_t value{};
    ~Handle() { if (value) nvs_close(value); }
  };
};

}  // namespace esphome::elero
