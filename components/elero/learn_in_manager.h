#pragma once

#include <cinttypes>
#include "elero_packet.h"
#include "time_provider.h"
#include "tx_client.h"
#include "esphome/core/log.h"
#include <cstdint>
#include <optional>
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

struct LearnInStartRequest {
  uint32_t src_addr{0};
  uint8_t channel{0};
  uint8_t packets{packet::program::PACKETS};
  uint32_t session_timeout_ms{300000};
};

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
  PAIR_P1,
  PAIR_P2,
  PAIR_P3,
  PAIR_WAIT_DIRECTION,
  PAIR_WAIT_UP,
  PAIR_WAIT_DOWN,
  PAIR_CONFIRMING,
  PAIR_TEST,
  PAIR_TEST_MOVING,
  PAIR_NEED_STOP,
  PAIR_STOPPING,
  PAIR_CAN_SAVE,
};

const char *learn_in_state_str(LearnInState state);

class LearnInManager : public TxClient {
 public:
  [[nodiscard]] bool start(const LearnInStartRequest &request);
  [[nodiscard]] bool confirm_up();
  [[nodiscard]] bool confirm_down();
  void cancel();

  [[nodiscard]] bool start_gateway_pairing(uint32_t receiver, uint32_t gateway_address,
                                           uint8_t channel);
  [[nodiscard]] bool confirm_gateway_direction(uint32_t session, bool up);
  [[nodiscard]] bool test_gateway_movement(uint32_t session, uint8_t command);
  [[nodiscard]] bool stop_gateway_test(uint32_t session, uint8_t command);
  [[nodiscard]] bool cancel_gateway_pairing(uint32_t session);

  template<typename Save>
  [[nodiscard]] bool save_gateway_pairing(uint32_t session, Save &&save) {
    if (!gateway_session_active_(session) || state() != LearnInState::PAIR_CAN_SAVE ||
        !save(receiver(), src_addr(), channel())) return false;
    finish_(LearnInState::COMPLETE);
    return true;
  }

  template<typename Hub>
  void loop(Hub *hub) {
    if (hub == nullptr || !is_active()) {
      return;
    }

    // A web request can start this session during the registry loop.
    const uint32_t now = get_time_provider().millis();
    if (expire_(now)) return;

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

  std::optional<TxStartWindow> tx_start_window() const override { return session_window_; }
  void on_tx_complete(bool success) override;

  [[nodiscard]] LearnInState state() const;
  [[nodiscard]] bool is_active() const;
  [[nodiscard]] bool is_busy() const { return std::holds_alternative<Sending>(state_); }
  [[nodiscard]] uint32_t src_addr() const { return command_.src_addr; }
  [[nodiscard]] uint8_t channel() const { return command_.channel; }
  [[nodiscard]] uint32_t receiver() const { return command_.dst_addr; }
  [[nodiscard]] uint32_t pairing_session() const { return pairing_session_; }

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
  void begin_pairing_phase_(LearnInState phase);
  void begin_pairing_test_(uint8_t command, LearnInState phase, LearnInState on_success);
  [[nodiscard]] bool expire_(uint32_t now);
  [[nodiscard]] bool gateway_session_active_(uint32_t session);
  void finish_(LearnInState state);

  EleroCommand command_{};
  std::variant<LearnInState, Sending> state_{LearnInState::IDLE};
  uint8_t packets_per_step_{packet::program::PACKETS};
  TxStartWindow session_window_;
  uint32_t pairing_session_{0};
};

}  // namespace esphome::elero
