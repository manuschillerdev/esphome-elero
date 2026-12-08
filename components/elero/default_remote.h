#pragma once

#include <string_view>
#include "control_link.h"
#include "elero_strings.h"

namespace esphome::elero {

inline constexpr const char *ELERO_DEFAULT_REMOTE_NAME = "Default remote";
inline constexpr const char *ELERO_NO_DEFAULT_REMOTE = "No default remote";
inline constexpr const char *ELERO_DEFAULT_REMOTE_ID = "default_remote";

inline std::string control_link_label(ControlLink link) {
  return hex_str(link.transmitter()) + " / channel " + std::to_string(link.channel());
}

inline std::optional<ControlLink> control_link_from_label(std::span<const ControlLink> links,
                                                          std::string_view label) {
  const auto it = std::find_if(links.begin(), links.end(), [label](ControlLink link) {
    return control_link_label(link) == label;
  });
  if (it == links.end()) return std::nullopt;
  return *it;
}

}  // namespace esphome::elero
