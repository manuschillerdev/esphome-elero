#pragma once

#include <cinttypes>
#include "control_link.h"
#include "elero_packet.h"
#include "rf_packet_info.h"
#include "time_provider.h"
#include "tx_client.h"
#include "esphome/core/log.h"
#include <cstdint>
#include <functional>
#include <optional>
#include <utility>
#include <variant>

#ifdef UNIT_TEST
#ifndef ESP_LOGV
#define ESP_LOGV(tag, format, ...) ((void)0)
#endif
#ifndef ESP_LOGVV
#define ESP_LOGVV(tag, format, ...) ((void)0)
#endif
#ifndef ESP_LOGD
#define ESP_LOGD(tag, format, ...) ((void)0)
#endif
#ifndef ESP_LOGI
#define ESP_LOGI(tag, format, ...) ((void)0)
#endif
#ifndef ESP_LOGW
#define ESP_LOGW(tag, format, ...) ((void)0)
#endif
#ifndef ESP_LOGE
#define ESP_LOGE(tag, format, ...) ((void)0)
#endif
#endif

namespace esphome::elero {

class Elero;

enum class LearnInMode : uint8_t { POWER_CYCLE, OPEN_STANDBY, TRAIN, REMOVE_LINK, AUTO_PAIR };

struct LearnInStartRequest {
  uint32_t src_addr{0};
  uint8_t channel{0};
  uint8_t packets{packet::program::PACKETS};
  uint32_t session_timeout_ms{300000};
  LearnInMode mode{LearnInMode::POWER_CYCLE};
  uint32_t receiver{0};
  // AUTO_PAIR: open standby by emulating this trained hand transmitter,
  // then pair src_addr/channel as usual.
  uint32_t remote_addr{0};
  uint8_t remote_channel{0};
  uint8_t remote_counter{0};  // Counter seed for the emulated frame; 0 starts at 1.
  bool confirm_all_receivers{false};  // REMOVE_LINK: operator accepted the multi-receiver blast radius
  bool allow_unsaved_link{false};     // OPEN_STANDBY/REMOVE_LINK without a saved device (e.g. auto-paired links)
};

/// Hub-side admission rules for pairing operations. The hub owns these so every
/// adapter (web, MQTT, native API) gets the same decisions; adapters only parse.
/// @param hub_identity the gateway's own address (MAC-derived)
/// @param saved_link reports whether a saved device covers (receiver, src_addr, channel)
template<typename SavedLink>
bool learn_in_request_allowed(const LearnInStartRequest &request, uint32_t hub_identity, SavedLink &&saved_link) {
  if (request.mode != LearnInMode::POWER_CYCLE && request.src_addr != hub_identity) return false;
  if (request.mode == LearnInMode::AUTO_PAIR && request.remote_addr == hub_identity) return false;
  if (request.mode == LearnInMode::REMOVE_LINK && !request.confirm_all_receivers) return false;
  if ((request.mode == LearnInMode::OPEN_STANDBY || request.mode == LearnInMode::REMOVE_LINK) &&
      !request.allow_unsaved_link && !saved_link(request.receiver, request.src_addr, request.channel))
    return false;
  return true;
}

enum class LearnInState : uint8_t {
  IDLE = 0,
  PROGRAMMING,
  WAIT_UP,
  CONFIRMING_UP,
  WAIT_DOWN,
  CONFIRMING_DOWN,
  COMPLETE,
  FAILED,
  CANCELLED,
  TIMED_OUT,
  OPENING_STANDBY,
  STANDBY_SENT,
  TRAIN_P1,
  TRAIN_P2,
  TRAIN_P3,
  WATCH_MOVEMENT,
  TRAIN_UP,
  TRAIN_DOWN,
  PROBING,
  VERIFYING,
  ACKNOWLEDGING,
  ACK_SENT,
  REMOVING_LINK,
  REMOVAL_SENT,
};

const char *learn_in_state_str(LearnInState state);

class LearnInManager : public TxClient {
 public:
  using AckSentCallback = std::function<void(uint32_t receiver, ControlLink link)>;
  void set_on_ack_sent(AckSentCallback callback) { on_ack_sent_ = std::move(callback); }
  /// First enrollment (POWER_CYCLE) completed; carries the learned receiver address.
  using CompleteCallback = std::function<void(uint32_t learned_receiver, ControlLink link)>;
  void set_on_complete(CompleteCallback callback) { on_complete_ = std::move(callback); }
  /// The RF removal command went out for this link; receivers in range dropped it.
  using RemovalSentCallback = std::function<void(ControlLink link)>;
  void set_on_removal_sent(RemovalSentCallback callback) { on_removal_sent_ = std::move(callback); }
  [[nodiscard]] bool start(const LearnInStartRequest &request);
  [[nodiscard]] bool confirm_up();
  [[nodiscard]] bool confirm_down();
  void cancel();
  /// Consumes the decoder's validated event; never re-reads the wire layout.
  /// @param last_other_air_ms air time of the hub's latest non-probe
  ///        transmission; a reply that followed it is not probe evidence
  void on_receiver_frame(const RfPacketInfo &pkt, uint32_t last_other_air_ms);
  [[nodiscard]] uint32_t receiver() const { return command_.dst_addr; }
  [[nodiscard]] LearnInMode mode() const { return mode_; }

  template<typename Hub>
  void loop(Hub *hub) {
    if (hub == nullptr || !is_active()) {
      return;
    }

    // A web request can start this session during the registry loop.
    const uint32_t now = get_time_provider().millis();
    if (now - session_start_ms_ >= session_timeout_ms_) {
      finish_(LearnInState::TIMED_OUT);
      ESP_LOGW("elero.learn_in", "Learn-in session timed out");
      return;
    }
    if (state() == LearnInState::VERIFYING && time_reached_(now, verify_deadline_ms_)) {
      ESP_LOGW("elero.learn_in", "Learn-in probe got no reply from the new link");
      finish_(LearnInState::FAILED);
      return;
    }

    auto *step = std::get_if<Sending>(&state_);
    if (step == nullptr || !step->next_attempt_ms ||
        !time_reached_(now, *step->next_attempt_ms)) return;

    if (hub->request_tx(this, command_)) {
      step->next_attempt_ms.reset();
      ESP_LOGD("elero.learn_in",
               "TX queued state=%s cmd=0x%02x packet %u/%u src=0x%06" PRIx32 " ch=%u",
               learn_in_state_str(step->phase), command_.payload[4], step->sent_packets + 1,
               packets_per_step_, command_.src_addr, command_.channel);
    }
  }

  void on_tx_complete(bool success) override;

  /// Vetoes queued work once the session deadline has passed, even if the
  /// radio task picks the request up before the main loop reports the timeout.
  /// Queued learn-in work expires with the session; the radio task enforces
  /// this request data without calling back into the manager.
  bool tx_deadline(uint32_t &not_after_ms) const override {
    if (!deadline_armed_.load(std::memory_order_relaxed)) return false;
    not_after_ms = session_deadline_ms_.load(std::memory_order_relaxed);
    return true;
  }

  [[nodiscard]] LearnInState state() const;
  [[nodiscard]] bool is_active() const;
  /// POWER_CYCLE only: receiver address learned from its probe reply.
  [[nodiscard]] uint32_t learned_receiver() const { return learned_receiver_; }
  [[nodiscard]] bool is_busy() const { return std::holds_alternative<Sending>(state_); }
  [[nodiscard]] uint32_t src_addr() const { return command_.src_addr; }
  [[nodiscard]] uint8_t channel() const { return command_.channel; }

 private:
  [[nodiscard]] static bool time_reached_(uint32_t now, uint32_t deadline);
  struct Sending {
    LearnInState phase;
    LearnInState on_success;
    // An accepted packet has no retry deadline until its completion arrives.
    std::optional<uint32_t> next_attempt_ms;
    uint8_t sent_packets{0};
    uint8_t retries{0};
  };

  void begin_step_(uint8_t command, LearnInState phase, LearnInState on_success);
  void finish_(LearnInState state);
  void begin_training_step_(LearnInState phase, uint32_t delay_ms = 0);
  /// Probe completion: a STOP from the new link. A status reply addressed to
  /// the gateway proves the receiver learned the link (some receivers never
  /// send the documented 0xD4 completion frame).
  void begin_probe_();
  AckSentCallback on_ack_sent_;
  CompleteCallback on_complete_;
  RemovalSentCallback on_removal_sent_;
  LearnInMode mode_{LearnInMode::POWER_CYCLE};
  std::atomic<uint32_t> session_deadline_ms_{0};  ///< read by the radio task
  std::atomic<bool> deadline_armed_{false};       ///< armed until a terminal state
  bool probe_window_armed_{false};
  uint32_t probe_window_start_ms_{0};     ///< first probe packet aired
  uint32_t probe_accept_until_ms_{0};     ///< probe replies accepted up to this rx time
  uint32_t learned_receiver_{0};
  uint32_t verify_deadline_ms_{0};  ///< POWER_CYCLE: give up on the probe reply
  uint32_t hub_src_addr_{0};   // AUTO_PAIR: pairing identity used after standby.
  uint8_t hub_channel_{0};
  uint8_t next_training_counter_{1};
  uint8_t confirmed_directions_{0};
  bool receiver_answered_{false};

  EleroCommand command_{1, 0, 0, 0, packet::msg_type::PROGRAM,
                        packet::program::TYPE2, packet::program::HOP, {0, packet::button::SINGLE_PAYLOAD_2}};
  std::variant<LearnInState, Sending> state_{LearnInState::IDLE};
  uint8_t packets_per_step_{packet::program::PACKETS};
  uint32_t session_start_ms_{0};
  uint32_t session_timeout_ms_{0};
};

}  // namespace esphome::elero
