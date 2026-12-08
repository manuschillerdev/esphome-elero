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

inline std::optional<ControlRoutes> read_control_routes(JsonObjectConst object, std::string &error) {
  const auto links = object["links"].as<JsonArrayConst>();
  if (links.isNull() || links.size() > ControlRoutes::MAX_LINKS) {
    error = "Invalid cover links array";
    return std::nullopt;
  }

  ControlRoutes routes;
  for (auto item : links) {
    uint32_t transmitter = 0;
    if (item["src_address"].is<const char *>()) {
      std::string_view text = item["src_address"].as<const char *>();
      const char *end = text.data() + text.size();
      if (text.starts_with("0x") && text.size() > 2 && text.size() <= 8) {
        const auto result = std::from_chars(text.data() + 2, end, transmitter, 16);
        if (result.ec != std::errc{} || result.ptr != end) transmitter = 0;
      }
    } else if (item["src_address"].is<uint32_t>()) {
      transmitter = item["src_address"].as<uint32_t>();
    }
    if (!item["channel"].is<uint8_t>() || !routes.add(ControlLink::from(transmitter, item["channel"].as<uint8_t>()))) {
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
