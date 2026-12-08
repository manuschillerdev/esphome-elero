#include "channel_removal.h"
#include "device_registry.h"
#include "elero.h"

namespace esphome::elero {

const char *ChannelRemoval::start(Elero &hub, const DeviceRegistry &registry, uint32_t gateway,
                                  ControlLink requested, std::span<const uint32_t> expected_receivers) {
  if (!requested.valid() || requested.transmitter() != gateway) {
    return "Select a channel of this gateway.";
  }
  if (pending_) return "A channel removal is in progress.";

  const auto receivers = registry.receivers_using_link(requested);
  if (receivers.empty()) return "The gateway has no saved receiver on this channel.";
  if (!std::ranges::is_permutation(receivers, expected_receivers)) {
    return "The receiver list changed. Review the channel again.";
  }
  if (registry.link_needed_for_cover_stop(requested)) {
    return "Wait for the gateway to send STOP before removing this channel.";
  }

  EleroCommand command{};
  command.counter = next_counter_;
  command.src_addr = gateway;
  command.channel = requested.channel();
  command.type = packet::msg_type::BUTTON_GROUP;
  command.type2 = packet::button::TYPE2;
  command.hop = packet::button::HOP;
  command.payload[1] = packet::removal::PREFIX_2;
  command.payload[4] = packet::removal::COMMAND;
  command.payload[5] = packet::removal::COMMAND_2;
  if (!hub.request_tx(this, command)) return "The radio queue is full. Try again.";

  pending_ = requested;
  next_counter_ = next_counter_ >= packet::limits::COUNTER_MAX ? 1 : next_counter_ + 1;
  return nullptr;
}

void ChannelRemoval::on_tx_complete(bool success) {
  if (!pending_) return;
  const auto link = *pending_;
  pending_.reset();
  if (callback_) callback_(link, success);
}

const char *Elero::remove_gateway_channel(ControlLink link, std::span<const uint32_t> expected_receivers) {
  if (learn_in_.is_active()) return "Finish the pairing session first.";
  if (registry_ == nullptr || !registry_->is_nvs_enabled()) return "Device storage is not available.";
  return channel_removal_.start(*this, *registry_, gateway_address(), link, expected_receivers);
}

}  // namespace esphome::elero
