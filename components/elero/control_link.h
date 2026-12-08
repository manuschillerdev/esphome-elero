#pragma once

#include <algorithm>
#include <compare>
#include <cstdint>
#include <limits>
#include <optional>
#include <span>
#include <vector>

namespace esphome::elero {

class ControlLink {
 public:
  constexpr ControlLink() = default;
  static constexpr ControlLink from(uint32_t transmitter, uint8_t channel) {
    return ControlLink(transmitter <= 0xffffff ? (transmitter << 8) | channel : 0);
  }
  constexpr uint32_t transmitter() const { return value_ >> 8; }
  constexpr uint8_t channel() const { return static_cast<uint8_t>(value_); }
  constexpr bool valid() const { return transmitter() != 0; }
  constexpr auto operator<=>(const ControlLink &) const = default;

 private:
  explicit constexpr ControlLink(uint32_t value) : value_(value) {}
  uint32_t value_{0};
};
static_assert(sizeof(ControlLink) == 4);

// The index refers to a distinct member of the list. An empty index means the
// receiver has no default, even if it still has other links.
class ControlRoutes {
 public:
  static constexpr uint8_t NO_SELECTION = std::numeric_limits<uint8_t>::max();
  static constexpr size_t MAX_LINKS = NO_SELECTION;

  std::span<const ControlLink> links() const { return links_; }
  uint8_t selected_index() const { return selected_; }
  std::optional<ControlLink> selected() const {
    if (selected_ == NO_SELECTION) return std::nullopt;
    return links_[selected_];
  }

  bool contains(ControlLink link) const {
    return std::find(links_.begin(), links_.end(), link) != links_.end();
  }

  bool add(ControlLink link) {
    if (!link.valid() || contains(link) || links_.size() == MAX_LINKS) return false;
    links_.push_back(link);
    return true;
  }

  bool select(ControlLink link) {
    const auto it = std::find(links_.begin(), links_.end(), link);
    if (it == links_.end()) return false;
    selected_ = static_cast<uint8_t>(it - links_.begin());
    return true;
  }

  bool forget(ControlLink link) {
    const auto it = std::find(links_.begin(), links_.end(), link);
    if (it == links_.end()) return false;
    const auto index = static_cast<uint8_t>(it - links_.begin());
    if (index == selected_) selected_ = NO_SELECTION;
    else if (selected_ != NO_SELECTION && index < selected_) --selected_;
    links_.erase(it);
    return true;
  }

 private:
  std::vector<ControlLink> links_;
  uint8_t selected_{NO_SELECTION};
};

}  // namespace esphome::elero
