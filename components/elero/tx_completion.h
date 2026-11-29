#pragma once

#include "tx_client.h"

namespace esphome::elero {

struct TxResult {
  TxClient *client{nullptr};  ///< nullptr for fire-and-forget (raw TX)
  bool success{false};
  uint32_t attempt{0};
};

}  // namespace esphome::elero
