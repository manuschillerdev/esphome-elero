#pragma once

#include "../elero/learn_in_manager.h"
#include <ArduinoJson.h>
#include <charconv>
#include <string_view>

namespace esphome::elero {

// Parse-only: admission rules (saved link, removal confirmation) live at the
// hub entry point (Elero::start_learn_in) so all adapters decide identically.
inline const char *parse_training_request(JsonObject root, uint32_t owned, LearnInStartRequest &request) {
  if (root["mode"].isNull()) return nullptr;
  const std::string_view mode = root["mode"] | "";
  if (mode == "power_cycle") return nullptr;
  if (mode != "train" && mode != "open_standby" && mode != "remove_link" && mode != "auto_pair") return "Unknown learn-in mode";

  const std::string_view address = root["receiver_address"] | "";
  if (owned == 0 || request.src_addr != owned || !root["channel"].is<uint8_t>() || request.channel == 0 ||
      address.size() != 8 || !address.starts_with("0x")) return "Select the gateway remote, receiver and channel";
  const char *end = address.data() + address.size();
  auto parsed = std::from_chars(address.data() + 2, end, request.receiver, 16);
  if (parsed.ec != std::errc{} || parsed.ptr != end || request.receiver == 0) return "Invalid receiver address";
  request.packets = packet::program::PACKETS;
  request.confirm_all_receivers = root["confirm_all_receivers"] | false;
  request.allow_unsaved_link = root["allow_unsaved_link"] | false;
  if (mode == "train") {
    request.mode = LearnInMode::TRAIN;
    return nullptr;
  }
  if (mode == "auto_pair") {
    const std::string_view remote = root["remote_address"] | "";
    if (remote.size() != 8 || !remote.starts_with("0x")) return "Select the trained hand transmitter address";
    const char *remote_end = remote.data() + remote.size();
    auto remote_parsed = std::from_chars(remote.data() + 2, remote_end, request.remote_addr, 16);
    if (remote_parsed.ec != std::errc{} || remote_parsed.ptr != remote_end || request.remote_addr == 0)
      return "Invalid remote address";
    if (request.remote_addr == owned) return "The trained transmitter must differ from the gateway remote";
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
