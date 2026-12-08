#include <algorithm>
#include <cinttypes>
#include "learn_in_manager.h"

namespace esphome::elero {

static const char *const TAG = "elero.learn_in";
static constexpr uint32_t ELERO_GATEWAY_PAIRING_TIMEOUT_MS = 300000;

const char *learn_in_state_str(LearnInState state) {
  switch (state) {
    case LearnInState::IDLE:
      return "idle";
    case LearnInState::PROGRAMMING:
      return "programming";
    case LearnInState::WAIT_UP:
      return "wait_up";
    case LearnInState::CONFIRMING_UP:
      return "confirming_up";
    case LearnInState::WAIT_DOWN:
      return "wait_down";
    case LearnInState::CONFIRMING_DOWN:
      return "confirming_down";
    case LearnInState::COMPLETE:
      return "complete";
    case LearnInState::FAILED:
      return "failed";
    case LearnInState::CANCELLED:
      return "cancelled";
    case LearnInState::TIMED_OUT:
      return "timed_out";
    case LearnInState::PAIR_P1:
      return "pair_p1";
    case LearnInState::PAIR_P2:
      return "pair_p2";
    case LearnInState::PAIR_P3:
      return "pair_p3";
    case LearnInState::PAIR_WAIT_DIRECTION:
      return "pair_wait_direction";
    case LearnInState::PAIR_WAIT_UP:
      return "pair_wait_up";
    case LearnInState::PAIR_WAIT_DOWN:
      return "pair_wait_down";
    case LearnInState::PAIR_CONFIRMING:
      return "pair_confirming";
    case LearnInState::PAIR_TEST:
      return "pair_test";
    case LearnInState::PAIR_TEST_MOVING:
      return "pair_test_moving";
    case LearnInState::PAIR_NEED_STOP:
      return "pair_need_stop";
    case LearnInState::PAIR_STOPPING:
      return "pair_stopping";
    case LearnInState::PAIR_CAN_SAVE:
      return "pair_can_save";
  }
  return "unknown";
}

LearnInState LearnInManager::state() const {
  if (const auto *step = std::get_if<Sending>(&state_)) return step->phase;
  return std::get<LearnInState>(state_);
}

bool LearnInManager::is_active() const {
  switch (state()) {
    case LearnInState::WAIT_UP:
    case LearnInState::WAIT_DOWN:
    case LearnInState::PAIR_WAIT_DIRECTION:
    case LearnInState::PAIR_WAIT_UP:
    case LearnInState::PAIR_WAIT_DOWN:
    case LearnInState::PAIR_TEST:
    case LearnInState::PAIR_NEED_STOP:
    case LearnInState::PAIR_CAN_SAVE:
      return true;
    default:
      return is_busy();
  }
}

bool LearnInManager::start(const LearnInStartRequest &request) {
  if (is_active()) {
    ESP_LOGW(TAG, "Cannot start learn-in while state=%s", learn_in_state_str(state()));
    return false;
  }
  if (request.src_addr == 0) {
    ESP_LOGW(TAG, "Learn-in start rejected: src_addr missing");
    return false;
  }
  if (request.channel == 0) {
    ESP_LOGW(TAG, "Learn-in start rejected: channel missing");
    return false;
  }
  if (request.packets == 0) {
    ESP_LOGW(TAG, "Learn-in start rejected: packets must be > 0");
    return false;
  }

  command_ = {};
  command_.counter = 1;
  command_.src_addr = request.src_addr;
  command_.channel = request.channel;
  packets_per_step_ = request.packets;
  command_.payload[1] = packet::button::SINGLE_PAYLOAD_2;
  session_window_ = {get_time_provider().millis(), request.session_timeout_ms};
  begin_step_(packet::command::PROGRAM, LearnInState::PROGRAMMING, LearnInState::WAIT_UP);
  return true;
}

bool LearnInManager::confirm_up() {
  if (state() != LearnInState::WAIT_UP) {
    ESP_LOGW(TAG, "confirm_up rejected in state=%s", learn_in_state_str(state()));
    return false;
  }
  begin_step_(packet::command::UP, LearnInState::CONFIRMING_UP, LearnInState::WAIT_DOWN);
  return true;
}

bool LearnInManager::confirm_down() {
  if (state() != LearnInState::WAIT_DOWN) {
    ESP_LOGW(TAG, "confirm_down rejected in state=%s", learn_in_state_str(state()));
    return false;
  }
  begin_step_(packet::command::DOWN, LearnInState::CONFIRMING_DOWN, LearnInState::COMPLETE);
  return true;
}

void LearnInManager::begin_step_(uint8_t command, LearnInState phase, LearnInState on_success) {
  command_.payload[4] = command;
  if (phase == LearnInState::PROGRAMMING) {
    command_.type = packet::msg_type::PROGRAM;
    command_.type2 = packet::program::TYPE2;
    command_.hop = packet::program::HOP;
  } else {
    command_.type = packet::msg_type::BUTTON;
    command_.type2 = packet::button::TYPE2;
    command_.hop = packet::button::HOP;
  }
  state_ = Sending{phase, on_success, get_time_provider().millis()};
  ESP_LOGI(TAG, "Learn-in queued state=%s cmd=0x%02x src=0x%06" PRIx32 " ch=%u",
           learn_in_state_str(phase), command, command_.src_addr, command_.channel);
}

void LearnInManager::cancel() {
  if (receiver() != 0 || state() == LearnInState::IDLE) return;
  finish_(LearnInState::CANCELLED);
  ESP_LOGI(TAG, "Learn-in session cancelled");
}

bool LearnInManager::start_gateway_pairing(uint32_t receiver, uint32_t gateway_address,
                                            uint8_t channel) {
  if (is_active() || receiver == 0 || receiver > 0xffffff ||
      gateway_address == 0 || gateway_address > 0xffffff || channel == 0) return false;

  ++pairing_session_;
  command_ = {};
  command_.counter = 1;
  command_.dst_addr = receiver;
  command_.src_addr = gateway_address;
  command_.channel = channel;
  packets_per_step_ = packet::program::PACKETS;
  session_window_ = {get_time_provider().millis(), ELERO_GATEWAY_PAIRING_TIMEOUT_MS};
  begin_pairing_phase_(LearnInState::PAIR_P1);
  return true;
}

void LearnInManager::begin_pairing_phase_(LearnInState phase) {
  using enum LearnInState;
  using namespace packet;
  uint32_t delay_ms = 0;
  LearnInState next;
  command_.type2 = program::TYPE2;
  command_.hop = program::HOP;
  std::fill(std::begin(command_.payload), std::end(command_.payload), 0);
  switch (phase) {
    case PAIR_P1:
      command_.type = msg_type::PROGRAM;
      command_.payload[1] = button::SINGLE_PAYLOAD_2;
      command_.payload[4] = command::PROGRAM;
      command_.program_layout = ProgramLayout::PADDED_SELECTOR;
      next = PAIR_P2;
      break;
    case PAIR_P2:
      command_.type = program::PHASE_TWO_TYPE;
      command_.program_layout = ProgramLayout::ZERO_BLOCK;
      delay_ms = program::PHASE_TWO_DELAY_MS;
      next = PAIR_P3;
      break;
    case PAIR_P3:
      command_.type = program::TRAINING_TYPE;
      command_.payload[0] = 0x04;
      command_.payload[1] = 0x01;
      command_.program_layout = ProgramLayout::TRAINING_MARKER;
      delay_ms = program::PHASE_THREE_DELAY_MS;
      next = PAIR_WAIT_DIRECTION;
      break;
    default:
      return;
  }
  state_ = Sending{phase, next, get_time_provider().millis() + delay_ms};
}

bool LearnInManager::confirm_gateway_direction(uint32_t session, bool up) {
  using enum LearnInState;
  if (!gateway_session_active_(session)) return false;
  const LearnInState phase = state();
  const auto sending = up ? PAIR_WAIT_UP : PAIR_WAIT_DOWN;
  LearnInState next;
  switch (phase) {
    case PAIR_WAIT_DIRECTION:
      next = up ? PAIR_WAIT_DOWN : PAIR_WAIT_UP;
      break;
    case PAIR_WAIT_UP:
    case PAIR_WAIT_DOWN:
      next = sending == phase ? PAIR_TEST : phase;
      break;
    case PAIR_TEST:
      next = PAIR_TEST;
      break;
    default:
      return false;
  }

  command_.type = packet::program::TRAINING_TYPE;
  command_.payload[0] = 0;
  command_.payload[1] = 1;
  command_.payload[4] = up ? packet::command::UP : packet::command::DOWN;
  command_.program_layout = ProgramLayout::STANDARD;
  state_ = Sending{PAIR_CONFIRMING, next, get_time_provider().millis()};
  return true;
}

void LearnInManager::begin_pairing_test_(uint8_t command, LearnInState phase, LearnInState on_success) {
  const bool full_travel = packet::command::is_full_travel(command);
  command_.type = packet::msg_type::COMMAND;
  command_.type2 = full_travel ? packet::button::TYPE2 : packet::defaults::TYPE2;
  command_.hop = full_travel ? packet::button::HOP : packet::defaults::HOP;
  command_.payload[0] = packet::defaults::PAYLOAD_1;
  command_.payload[1] = packet::defaults::PAYLOAD_2;
  command_.payload[4] = command;
  command_.program_layout = ProgramLayout::STANDARD;
  state_ = Sending{phase, on_success, get_time_provider().millis()};
}

bool LearnInManager::test_gateway_movement(uint32_t session, uint8_t command) {
  using enum LearnInState;
  if (!gateway_session_active_(session) || (state() != PAIR_TEST && state() != PAIR_CAN_SAVE)) return false;
  begin_pairing_test_(command, PAIR_TEST_MOVING, PAIR_NEED_STOP);
  return true;
}

bool LearnInManager::stop_gateway_test(uint32_t session, uint8_t command) {
  using enum LearnInState;
  if (!gateway_session_active_(session) || state() != PAIR_NEED_STOP) return false;
  begin_pairing_test_(command, PAIR_STOPPING, PAIR_CAN_SAVE);
  return true;
}

bool LearnInManager::cancel_gateway_pairing(uint32_t session) {
  if (!gateway_session_active_(session)) return false;
  finish_(LearnInState::CANCELLED);
  return true;
}

bool LearnInManager::gateway_session_active_(uint32_t session) {
  return receiver() != 0 && session == pairing_session_ && is_active() &&
         !expire_(get_time_provider().millis());
}

bool LearnInManager::expire_(uint32_t now) {
  if (!session_window_.expired(now)) return false;
  finish_(LearnInState::TIMED_OUT);
  ESP_LOGW(TAG, "Learn-in session timed out");
  return true;
}

void LearnInManager::finish_(LearnInState state) {
  invalidate_tx_attempt();
  state_ = state;
}

bool LearnInManager::time_reached_(uint32_t now, uint32_t deadline) {
  return static_cast<int32_t>(now - deadline) >= 0;
}

void LearnInManager::on_tx_complete(bool success) {
  auto *step = std::get_if<Sending>(&state_);
  if (step == nullptr || step->next_attempt_ms) return;

  const uint32_t now = get_time_provider().millis();
  if (expire_(now)) return;
  if (success) {
    step->retries = 0;
    if (++step->sent_packets < packets_per_step_) {
      step->next_attempt_ms = now + packet::button::INTER_PACKET_MS;
      return;
    }

    command_.counter = command_.counter >= packet::limits::COUNTER_MAX ? 1 : command_.counter + 1;
    const auto next = step->on_success;
    if (next == LearnInState::PAIR_P2 || next == LearnInState::PAIR_P3) {
      begin_pairing_phase_(next);
    } else {
      finish_(next);
    }
    ESP_LOGI(TAG, "Learn-in step complete cmd=0x%02x -> state=%s",
             command_.payload[4], learn_in_state_str(state()));
    return;
  }

  if (++step->retries > packet::limits::SEND_RETRIES) {
    ESP_LOGE(TAG, "Learn-in failed in state=%s cmd=0x%02x",
             learn_in_state_str(step->phase), command_.payload[4]);
    finish_(LearnInState::FAILED);
    return;
  }
  const auto shift = std::min<uint8_t>(step->retries, 3);
  const auto backoff_ms = std::min<uint32_t>(packet::button::INTER_PACKET_MS << shift,
                                             packet::timing::MAX_BACKOFF_MS);
  step->next_attempt_ms = now + backoff_ms;
  ESP_LOGW(TAG, "Learn-in retry %u/%u for cmd=0x%02x", step->retries,
           packet::limits::SEND_RETRIES, command_.payload[4]);
}

}  // namespace esphome::elero
