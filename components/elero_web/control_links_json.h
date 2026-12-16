#pragma once

#include "../elero/device.h"
#include "../elero/elero_strings.h"
#include "web_json.h"
#include <charconv>
#include <optional>
#include <string_view>

namespace esphome::elero {

inline void write_control_links(JsonObject obj, const Device &cover) {
  auto list = obj["links"].to<JsonArray>();
  cover.for_each_control_link([&](ControlLink link) {
    auto item = list.add<JsonObject>();
    item["src_address"] = hex_str(link.transmitter());
    item["channel"] = link.channel();
  });
}

// Preserve presence so the caller can distinguish an omitted list from an empty one.
inline bool read_control_links(JsonObject obj, const NvsDeviceConfig &cfg,
                               std::optional<ControlLinks> &links, std::string &error) {
  links.reset();
  if (obj["links"].isUnbound()) return true;
  if (!cfg.is_cover() || !obj["links"].is<JsonArray>()) {
    error = "links must be an array on a cover";
    return false;
  }
  links.emplace();
  const auto list = obj["links"].as<JsonArray>();
  for (JsonVariant item : list) {
    uint32_t address = 0;
    if (item["src_address"].is<uint32_t>()) {
      address = item["src_address"].as<uint32_t>();
    } else {
      std::string_view text = item["src_address"] | "";
      if (text.starts_with("0x") && text.size() == 8) {
        auto end = text.data() + text.size();
        auto parsed = std::from_chars(text.data() + 2, end, address, 16);
        if (parsed.ec != std::errc{} || parsed.ptr != end) address = 0;
      }
    }
    auto link = ControlLink::from(address, item["channel"] | uint8_t{0});
    if (!item["channel"].is<uint8_t>() || !link.valid()) {
      error = "Invalid transmitter address or channel in links";
      return false;
    }
    links->push_back(link);
  }
  return true;
}

// A snapshot describes the whole device. Older covers contain only the selected route.
inline ControlLinks snapshot_control_links(const NvsDeviceConfig &cfg, std::optional<ControlLinks> links) {
  if (links) return std::move(*links);
  const auto route = ControlLink::from(cfg.src_address, cfg.channel);
  if (cfg.is_cover() && route.valid()) return {route};
  return {};
}

}  // namespace esphome::elero
