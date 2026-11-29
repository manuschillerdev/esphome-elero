#pragma once

#include "../elero/learn_in_manager.h"
#include <ArduinoJson.h>
#include <charconv>
#include <string_view>

namespace esphome::elero {

inline uint32_t parse_learn_in_address(JsonVariantConst field) {
  std::string_view text = field | "";
  if (text.size() != 8 || !text.starts_with("0x")) return 0;
  uint32_t value{};
  const char *end = text.data() + text.size();
  const auto result = std::from_chars(text.data() + 2, end, value, 16);
  return result.ec == std::errc{} && result.ptr == end ? value : 0;
}

// Parse-only: admission rules (hub identity, saved link, removal confirmation)
// live at the hub entry point (Elero::start_learn_in) so all adapters decide
// identically.
inline const char *parse_training_request(JsonObject root, LearnInStartRequest &request) {
  const std::string_view mode = root["mode"] | "power_cycle";
  if (!root["receiver_address"].isNull()) {
    request.receiver = parse_learn_in_address(root["receiver_address"]);
    if (request.receiver == 0) return "Invalid receiver address";
  }
  if (mode == "power_cycle") return nullptr;
  if (mode != "train" && mode != "open_standby" && mode != "remove_link" && mode != "auto_pair") return "Unknown learn-in mode";

  if (!root["channel"].is<uint8_t>() || request.channel == 0 || request.receiver == 0)
    return "Select the receiver and channel";
  request.confirm_all_receivers = root["confirm_all_receivers"] | false;
  request.allow_unsaved_link = root["allow_unsaved_link"] | false;
  if (mode == "train") {
    request.mode = LearnInMode::TRAIN;
    return nullptr;
  }
  if (mode == "auto_pair") {
    request.remote_addr = parse_learn_in_address(root["remote_address"]);
    if (request.remote_addr == 0) return "Invalid remote address";
    if (!root["remote_channel"].is<uint8_t>() || (request.remote_channel = root["remote_channel"].as<uint8_t>()) == 0)
      return "Select the trained transmitter channel";
    request.remote_counter = root["remote_counter"] | 0;
    request.mode = LearnInMode::AUTO_PAIR;
    return nullptr;
  }
  request.mode = mode == "open_standby" ? LearnInMode::OPEN_STANDBY : LearnInMode::REMOVE_LINK;
  return nullptr;
}

}  // namespace esphome::elero
