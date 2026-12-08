#pragma once

#include <cinttypes>
#include "elero_packet.h"
#include "time_provider.h"
#include "tx_client.h"
#include "esphome/core/log.h"
#include <algorithm>
#include <deque>
#include <span>

namespace esphome {
namespace elero {

/// Non-blocking command queue and transmission logic for Elero cover and light components.
///
/// Standard movement and short steps use 0x44; continuous travel and STOP/CHECK use 0x6a.
/// Each queued request owns its command settings and recipients.
///
/// State machine:
///   IDLE ──enqueue()──▶ WAIT_DELAY ──request_tx()──▶ TX_PENDING
///                           ▲                            │
///                           └────on_tx_complete()────────┘
class CommandSender : public TxClient {
 public:
  enum class State : uint8_t {
    IDLE,
    WAIT_DELAY,
    TX_PENDING,
  };

  CommandSender() = default;

  template<typename Hub>
  void process_queue(uint32_t now, Hub *parent, const char *tag) {
    this->log_tag_ = tag;

    switch (this->state_) {
      case State::IDLE:
        if (this->command_queue_.empty()) {
          return;
        }
        this->state_ = State::WAIT_DELAY;
        [[fallthrough]];

      case State::WAIT_DELAY:
        if (now - this->last_tx_time_ < this->wait_ms_) {
          return;
        }

        if (this->command_queue_.empty()) {
          this->state_ = State::IDLE;
          return;
        }

        {
          auto cmd = this->command_queue_.front().command;
          cmd.counter = this->command_.counter;
          if (parent->request_tx(this, cmd)) {
            this->state_ = State::TX_PENDING;
            ESP_LOGV(tag, "TX queued for 0x%06" PRIx32 " cmd=0x%02x, packet %d/%d",
                     cmd.dst_addr, cmd.payload[4],
                     this->send_packets_ + 1, this->command_queue_.front().packets);
          } else {
            ESP_LOGVV(tag, "Radio busy for 0x%06" PRIx32 ", will retry", cmd.dst_addr);
          }
        }
        break;

      case State::TX_PENDING:
        // Queue waiting is not a hardware attempt. Driver FSMs own TX timeouts
        // and the RF task retains completion until Core 1 can receive it.
        break;
    }
  }

  void on_tx_complete(bool success) override {
    if (this->state_ != State::TX_PENDING) {
      ESP_LOGD(this->log_tag_, "Ignoring stale on_tx_complete for 0x%06" PRIx32 " (state=%d, success=%d)",
               this->command_.dst_addr, static_cast<int>(this->state_), success);
      return;
    }

    uint32_t now = get_time_provider().millis();
    this->last_tx_time_ = now;

    if (success) {
      this->send_retries_ = 0;
      ++this->send_packets_;

      uint8_t target_packets = this->command_queue_.empty()
          ? packet::button::PACKETS
          : this->command_queue_.front().packets;
      if (this->send_packets_ >= target_packets) {
        ESP_LOGV(this->log_tag_, "Command 0x%02x to 0x%06" PRIx32 " complete (%d packets)",
                 this->command_queue_.front().command.payload[4], this->command_.dst_addr, this->send_packets_);
        this->advance_queue_();
      } else {
        this->wait_ms_ = packet::button::INTER_PACKET_MS;
        this->state_ = State::WAIT_DELAY;
      }
    } else {
      ++this->send_retries_;
      ESP_LOGD(this->log_tag_, "TX retry %d/%d for 0x%06" PRIx32,
               this->send_retries_, packet::limits::SEND_RETRIES, this->command_.dst_addr);

      if (this->send_retries_ > packet::limits::SEND_RETRIES) {
        ESP_LOGE(this->log_tag_, "Max retries for 0x%06" PRIx32 ", dropping command 0x%02x",
                 this->command_.dst_addr, this->command_queue_.front().command.payload[4]);
        this->advance_queue_();
      } else {
        uint32_t backoff_ms = this->calculate_backoff_ms_();
        ESP_LOGD(this->log_tag_, "Backoff %" PRIu32 "ms before retry", backoff_ms);
        this->wait_ms_ = backoff_ms;
        this->state_ = State::WAIT_DELAY;
      }
    }
  }

  /// Enqueue a command byte for transmission.
  /// Callers are responsible for appending follow-up commands:
  ///   - Covers: enqueue(UP/DOWN) + enqueue(CHECK) to get "moving" status
  ///   - Lights: enqueue(UP/DOWN) + enqueue(RELEASE) to stop dimming
  /// Consecutive identical requests (including recipients) are collapsed.
  /// @param cmd_byte The command byte to send
  /// @param packets Number of RF packets (default: 3 for button protocol)
  /// @param type Packet type: BUTTON (0x44) or COMMAND (0x6a)
  /// @param channels Optional group selectors, copied into the request
  /// @param priority Preempt pending work using the reserved STOP slot
  /// @return true if queued successfully, false if queue is full
  [[nodiscard]] bool enqueue(uint8_t cmd_byte,
                             uint8_t packets = packet::button::PACKETS,
                             uint8_t type = packet::msg_type::BUTTON,
                             std::span<const uint8_t> channels = {},
                             bool priority = false) {
    return enqueue_(this->command_, cmd_byte, packets, type, channels, priority);
  }

  /// Capture an explicit handset route while retaining this receiver's TX settings.
  [[nodiscard]] bool enqueue_on_route(uint32_t src, uint8_t channel, uint8_t command,
                                      uint8_t packets, uint8_t type, bool priority = false) {
    EleroCommand settings = this->command_;
    settings.src_addr = src;
    settings.channel = channel;
    if (packet::uses_one_byte_selector_envelope(type)) {
      return enqueue_(settings, command, packets, type, {&channel, 1}, priority);
    }
    return enqueue_(settings, command, packets, type, {}, priority);
  }

  /// Reserve both phases before accepting an explicit handset short press.
  [[nodiscard]] bool enqueue_short_press_on_route(uint32_t src, uint8_t channel, uint8_t command) {
    if (this->command_queue_.size() > packet::limits::MAX_COMMAND_QUEUE - 2) return false;
    return enqueue_on_route(src, channel, command, packet::button::PACKETS, packet::msg_type::BUTTON) &&
           enqueue_on_route(src, channel, packet::button::RELEASE, packet::button::PACKETS,
                            packet::msg_type::BUTTON);
  }

  /// Reserve both phases before accepting a short channel-button press.
  [[nodiscard]] bool enqueue_short_press(uint8_t command) {
    if (this->command_queue_.size() > packet::limits::MAX_COMMAND_QUEUE - 2) return false;
    if (!enqueue(command)) return false;
    return enqueue(packet::button::RELEASE);
  }

  void clear_queue() {
    this->command_queue_.clear();
    this->reset_attempt_();
  }

  /// Remove one target from queued work, preserving other group channels.
  /// A frame already handed to the RF task precedes the subsequent STOP;
  /// invalidating its completion prevents any further repetitions for it.
  void cancel_target(uint32_t src, uint8_t channel, uint32_t dst) {
    for (auto it = this->command_queue_.begin(); it != this->command_queue_.end();) {
      auto &cmd = it->command;
      bool changed = false;
      bool remove = false;
      if (packet::uses_one_byte_selector_envelope(cmd.type) && cmd.src_addr == src) {
        if (cmd.num_dests == 0) {
          changed = remove = cmd.channel == channel;
        } else {
          auto *end = std::remove(cmd.frame_data, cmd.frame_data + cmd.num_dests, channel);
          const auto count = static_cast<uint8_t>(end - cmd.frame_data);
          changed = count != cmd.num_dests;
          cmd.num_dests = count;
          remove = count == 0;
          if (changed && !remove) set_button_header_(cmd);
          std::fill(end, std::end(cmd.frame_data) - cmd.trailing_length, 0);
        }
      } else if (cmd.type == packet::msg_type::COMMAND) {
        changed = remove = cmd.dst_addr == dst;
      }
      if (changed && it == this->command_queue_.begin()) this->reset_attempt_();
      if (remove) it = this->command_queue_.erase(it);
      else ++it;
    }
    if (this->state_ == State::IDLE && !this->command_queue_.empty()) this->state_ = State::WAIT_DELAY;
  }

  State state() const { return this->state_; }
  bool is_busy() const { return this->state_ != State::IDLE || !this->command_queue_.empty(); }
  bool has_pending_commands() const { return !this->command_queue_.empty(); }
  bool has_pending_stop() const { return !this->command_queue_.empty() && this->command_queue_.front().priority; }
  bool has_pending_stop_on(uint32_t src, uint8_t channel) const {
    return std::ranges::any_of(this->command_queue_, [src, channel](const QueueEntry &entry) {
      return entry.priority && entry.command.src_addr == src && entry.command.channel == channel;
    });
  }
  size_t queue_size() const { return this->command_queue_.size(); }
  EleroCommand &command() { return this->command_; }
  const EleroCommand &command() const { return this->command_; }

 private:
  [[nodiscard]] bool enqueue_(const EleroCommand &settings, uint8_t cmd_byte, uint8_t packets,
                             uint8_t type, std::span<const uint8_t> channels, bool priority) {
    const bool selector = packet::uses_one_byte_selector_envelope(type);
    if (channels.empty() && selector && settings.type == type) {
      if (settings.num_dests > packet::GROUP_MAX_DESTS) return false;
      channels = {settings.frame_data, settings.num_dests};
    }
    if (!channels.empty() && !selector) return false;
    const size_t dest_size = channels.empty() ? (selector ? 1 : packet::ADDR_SIZE) : channels.size();
    if (dest_size > packet::MAX_VARIABLE_BYTES ||
        settings.trailing_length > packet::MAX_VARIABLE_BYTES - dest_size) return false;
    QueueEntry entry{settings, packets, priority};
    auto &cmd = entry.command;
    cmd.counter = 0;  // Assigned at transmission time, shared by all repetitions.
    cmd.payload[4] = cmd_byte;
    cmd.type = type;
    cmd.type2 = type == packet::msg_type::BUTTON ? packet::button::TYPE2 : packet::defaults::TYPE2;
    cmd.hop = type == packet::msg_type::BUTTON ? packet::button::HOP : packet::defaults::HOP;
    if (type == packet::msg_type::COMMAND && packet::command::is_full_travel(cmd_byte)) {
      // Captured VarioCom long presses retain button header fields while
      // switching from selector addressing to a 24-bit receiver address.
      cmd.type2 = packet::button::TYPE2;
      cmd.hop = packet::button::HOP;
    }
    cmd.num_dests = static_cast<uint8_t>(channels.size());
    std::fill(std::begin(cmd.frame_data), std::end(cmd.frame_data) - cmd.trailing_length, 0);
    std::copy(channels.begin(), channels.end(), cmd.frame_data);
    set_button_header_(cmd);
    if (!priority && !this->command_queue_.empty() && this->command_queue_.back() == entry) {
      return true;
    }
    // One reserved slot lets STOP preempt a full movement queue. The registry
    // cancels the previous STOP for this device before submitting another.
    if (this->command_queue_.size() >= packet::limits::MAX_COMMAND_QUEUE + (priority ? 1u : 0u)) {
      ESP_LOGW("elero.tx", "Command queue full, dropping cmd 0x%02x", cmd_byte);
      return false;
    }
    if (priority) {
      this->reset_attempt_();
      this->command_queue_.push_front(entry);
    } else {
      this->command_queue_.push_back(entry);
    }

    if (this->state_ == State::IDLE) {
      this->state_ = State::WAIT_DELAY;
    }
    return true;
  }

  // Ordinary button commands use canonical headers. Raw callers supply their own.
  static void set_button_header_(EleroCommand &cmd) {
    if (cmd.type != packet::msg_type::BUTTON && cmd.type != packet::msg_type::PROGRAM) return;
    cmd.payload[0] = packet::defaults::PAYLOAD_1;
    cmd.payload[1] = packet::default_payload_2(cmd.type, cmd.num_dests);
    if (cmd.type == packet::msg_type::BUTTON && cmd.num_dests != 0) {
      cmd.channel = cmd.num_dests == 1 ? cmd.frame_data[0] : packet::button::GROUP_CHANNEL;
    }
  }

  void reset_attempt_() {
    if (this->state_ == State::TX_PENDING || this->send_packets_ != 0) this->increase_counter_();
    this->send_packets_ = 0;
    this->send_retries_ = 0;
    this->last_tx_time_ = 0;
    this->wait_ms_ = 0;

    this->invalidate_tx_attempt();
    this->state_ = State::IDLE;
  }

  uint32_t calculate_backoff_ms_() const {
    uint8_t shift = (this->send_retries_ < 4) ? this->send_retries_ : 3;
    uint32_t backoff_ms = packet::button::INTER_PACKET_MS << shift;
    return (backoff_ms > packet::timing::MAX_BACKOFF_MS) ? packet::timing::MAX_BACKOFF_MS : backoff_ms;
  }

  void advance_queue_() {
    if (!this->command_queue_.empty()) {
      this->command_queue_.pop_front();
    }
    this->send_packets_ = 0;
    this->send_retries_ = 0;
    this->increase_counter_();
    this->state_ = this->command_queue_.empty() ? State::IDLE : State::WAIT_DELAY;
    this->wait_ms_ = packet::button::INTER_PACKET_MS;
  }

  void increase_counter_() {
    if (this->command_.counter >= packet::limits::COUNTER_MAX) {
      this->command_.counter = 1;
    } else {
      ++this->command_.counter;
    }
  }

  struct QueueEntry {
    EleroCommand command;
    uint8_t packets;
    bool priority;
    bool operator==(const QueueEntry &) const = default;
  };

  EleroCommand command_{1, 0, 0, 0, 0, 0, 0, {0}};
  std::deque<QueueEntry> command_queue_;

  State state_{State::IDLE};
  uint32_t last_tx_time_{0};
  uint32_t wait_ms_{packet::button::INTER_PACKET_MS};
  uint8_t send_packets_{0};
  uint8_t send_retries_{0};
  const char *log_tag_{"sender"};
};

}  // namespace elero
}  // namespace esphome
