#pragma once

#include "control_link.h"
#include "tx_client.h"
#include <functional>

namespace esphome::elero {

class DeviceRegistry;
class Elero;

// Owns one radio submission until the transport reports its result.
class ChannelRemoval final : public TxClient {
 public:
  using Callback = std::function<void(ControlLink, bool)>;

  const char *start(Elero &hub, const DeviceRegistry &registry, uint32_t gateway,
                    ControlLink requested, std::span<const uint32_t> expected_receivers);
  bool is_pending() const { return pending_.has_value(); }
  bool is_pending(ControlLink link) const { return pending_ == link; }
  void set_callback(Callback callback) { callback_ = std::move(callback); }

  void on_tx_complete(bool success) override;

 private:
  std::optional<ControlLink> pending_;
  uint8_t next_counter_{1};
  Callback callback_;
};

}  // namespace esphome::elero
