// Host implementation of the ESP-IDF blob calls used by DeviceRecordStore.
#pragma once
#include "esphome/core/preferences.h"
#include <string>

using nvs_handle_t = esphome::ESPPreferences *;
using esp_err_t = int;
constexpr int ESP_OK = 0;
constexpr int ESP_ERR_NVS_NOT_FOUND = 1;
constexpr int ESP_ERR_NVS_INVALID_LENGTH = 2;
constexpr int NVS_READONLY = 0;
constexpr int NVS_READWRITE = 1;
inline int nvs_open(const char *, int, nvs_handle_t *h) { *h = esphome::global_preferences; return *h ? ESP_OK : -1; }
inline void nvs_close(nvs_handle_t) {}
inline int nvs_commit(nvs_handle_t) { return ESP_OK; }
inline int nvs_get_blob(nvs_handle_t h, const char *key, void *dest, size_t *length) {
  if (!h) return -1;
  auto it = h->blobs.find(key);
  if (it == h->blobs.end() || it->second.empty()) return ESP_ERR_NVS_NOT_FOUND;
  if (dest && *length < it->second.size()) return ESP_ERR_NVS_INVALID_LENGTH;
  *length = it->second.size();
  if (dest) std::memcpy(dest, it->second.data(), *length);
  return ESP_OK;
}
inline int nvs_set_blob(nvs_handle_t h, const char *key, const void *src, size_t len) {
  if (!h || h->fail_blob_save) return -1;
  auto bytes = static_cast<const uint8_t *>(src);
  h->blobs[key].assign(bytes, bytes + len);
  return ESP_OK;
}
