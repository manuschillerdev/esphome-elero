#pragma once

#include "../elero/control_link.h"
#include "../elero/elero_strings.h"
#include "web_json.h"
#include <charconv>
#include <string_view>

namespace esphome::elero {

inline void write_control_routes(JsonObject object, const ControlRoutes &routes) {
  auto links = object["links"].to<JsonArray>();
  for (const auto link : routes.links()) {
    auto item = links.add<JsonObject>();
    item["src_address"] = hex_str(link.transmitter());
    item["channel"] = link.channel();
  }
  if (routes.selected()) object["default_link"] = routes.selected_index();
  else object["default_link"] = nullptr;
}

inline uint32_t parse_control_address(JsonVariantConst field) {
  if (field.is<uint32_t>()) {
    const auto address = field.as<uint32_t>();
    return address <= 0xffffff ? address : 0;
  }
  if (!field.is<const char *>()) return 0;
  const std::string_view text = field.as<const char *>();
  if (!text.starts_with("0x") || text.size() <= 2 || text.size() > 8) return 0;
  uint32_t address = 0;
  const auto end = text.data() + text.size();
  const auto result = std::from_chars(text.data() + 2, end, address, 16);
  return result.ec == std::errc{} && result.ptr == end ? address : 0;
}

inline ControlLink parse_control_link(JsonObjectConst fields) {
  if (!fields["channel"].is<uint8_t>()) return {};
  return ControlLink::from(parse_control_address(fields["src_address"]), fields["channel"].as<uint8_t>());
}

inline std::optional<ControlRoutes> read_control_routes(JsonObjectConst object, std::string &error) {
  const auto links = object["links"].as<JsonArrayConst>();
  if (links.isNull() || links.size() > ControlRoutes::MAX_LINKS) {
    error = "Invalid cover links array";
    return std::nullopt;
  }

  ControlRoutes routes;
  for (auto item : links) {
    if (!routes.add(parse_control_link(item.as<JsonObjectConst>()))) {
      error = "Each cover link must have a valid address and channel pair. Each pair must be different.";
      return std::nullopt;
    }
  }

  const auto selected = object["default_link"];
  if (selected.isUnbound() || (!selected.isNull() &&
      (!selected.is<uint8_t>() || selected.as<uint8_t>() >= routes.links().size()))) {
    error = "Invalid default_link index";
    return std::nullopt;
  }
  if (!selected.isNull()) routes.select(routes.links()[selected.as<uint8_t>()]);
  return routes;
}

}  // namespace esphome::elero
