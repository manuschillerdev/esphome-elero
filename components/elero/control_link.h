#pragma once

#include <compare>
#include <cstdint>
#include <vector>

namespace esphome::elero {

// A transmitter address is 24 bits. Store the address and its channel in one NVS word.
class ControlLink {
 public:
  constexpr ControlLink() = default;
  static constexpr ControlLink from(uint32_t transmitter, uint8_t channel) {
    return ControlLink(transmitter <= 0xffffff ? (transmitter << 8) | channel : 0);
  }
  constexpr uint32_t transmitter() const { return value_ >> 8; }
  constexpr uint8_t channel() const { return static_cast<uint8_t>(value_); }
  constexpr bool valid() const { return transmitter() != 0 && channel() != 0; }
  constexpr auto operator<=>(const ControlLink &) const = default;
 private:
  explicit constexpr ControlLink(uint32_t value) : value_(value) {}
  uint32_t value_{0};
};
static_assert(sizeof(ControlLink) == 4);

using ControlLinks = std::vector<ControlLink>;

}  // namespace esphome::elero
