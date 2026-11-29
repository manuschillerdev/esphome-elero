#include <algorithm>
#include <cinttypes>
#include "learn_in_manager.h"

namespace esphome::elero {

static const char *const TAG = "elero.learn_in";

// Delay between the emulated standby frame and P1 so the receiver can enter
// programming standby before the pairing sequence starts.
static constexpr uint32_t AUTO_PAIR_STANDBY_DELAY_MS = 1000;

// POWER_CYCLE: how long to wait for the fresh link's probe reply before
// reporting failure instead of a false success.
static constexpr uint32_t VERIFY_REPLY_TIMEOUT_MS = 5000;

// How long after a probe packet its reply is accepted. Correlates the reply
// with the probe; status replies carry no link-channel information.
static constexpr uint32_t PROBE_REPLY_WINDOW_MS = 2000;

const char *learn_in_state_str(LearnInState state) {
  switch (state) {
    case LearnInState::OPENING_STANDBY: return "opening_standby";
    case LearnInState::STANDBY_SENT: return "standby_sent";
    case LearnInState::TRAIN_P1: return "train_p1";
    case LearnInState::TRAIN_P2: return "train_p2";
    case LearnInState::TRAIN_P3: return "train_p3";
    case LearnInState::WATCH_MOVEMENT: return "watch_movement";
    case LearnInState::PROBING: return "probing";
    case LearnInState::VERIFYING: return "verifying";
    case LearnInState::TRAIN_UP: return "train_up";
    case LearnInState::TRAIN_DOWN: return "train_down";
    case LearnInState::ACKNOWLEDGING: return "acknowledging";
    case LearnInState::ACK_SENT: return "ack_sent";
    case LearnInState::REMOVING_LINK: return "removing_link";
    case LearnInState::REMOVAL_SENT: return "removal_sent";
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
  }
  return "unknown";
}

LearnInState LearnInManager::state() const {
  if (const auto *step = std::get_if<Sending>(&state_)) return step->phase;
  return std::get<LearnInState>(state_);
}

bool LearnInManager::is_active() const {
  return is_busy() || state() == LearnInState::WATCH_MOVEMENT || state() == LearnInState::WAIT_UP ||
         state() == LearnInState::WAIT_DOWN || state() == LearnInState::VERIFYING;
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

  if (request.mode != LearnInMode::POWER_CYCLE &&
      (request.receiver == 0 || request.receiver > 0xffffff || request.src_addr > 0xffffff)) return false;
  if (request.mode == LearnInMode::AUTO_PAIR &&
      (request.remote_addr == 0 || request.remote_addr > 0xffffff || request.remote_addr == request.src_addr ||
       request.remote_channel == 0)) {
    ESP_LOGW(TAG, "Auto-pair start rejected: trained transmitter address/channel invalid");
    return false;
  }

  command_ = {};
  mode_ = request.mode;
  this->last_aired_ms_ = 0;
  confirmed_directions_ = 0;
  receiver_answered_ = false;
  probe_window_armed_ = false;
  probe_window_start_ms_ = 0;
  probe_accept_until_ms_ = 0;
  learned_receiver_ = 0;
  verify_deadline_ms_ = 0;
  command_.dst_addr = request.receiver;
  command_.counter = 1;
  command_.src_addr = request.src_addr;
  command_.channel = request.channel;
  hub_src_addr_ = request.src_addr;
  hub_channel_ = request.channel;
  packets_per_step_ = request.packets;
  session_start_ms_ = get_time_provider().millis();
  session_timeout_ms_ = request.session_timeout_ms;
  session_deadline_ms_.store(session_start_ms_ + session_timeout_ms_, std::memory_order_relaxed);
  deadline_armed_.store(true, std::memory_order_relaxed);
  switch (mode_) {
    case LearnInMode::POWER_CYCLE:
      command_.payload[1] = packet::button::SINGLE_PAYLOAD_2;
      begin_step_(packet::command::PROGRAM, LearnInState::PROGRAMMING, LearnInState::WAIT_UP);
      break;
    case LearnInMode::OPEN_STANDBY: begin_training_step_(LearnInState::OPENING_STANDBY); break;
    case LearnInMode::AUTO_PAIR:
      // Open standby with the trained transmitter's identity, then swap back
      // to the gateway identity for the pairing sequence (see on_tx_complete).
      command_.src_addr = request.remote_addr;
      command_.channel = request.remote_channel;
      next_training_counter_ = request.remote_counter == 0 ? 1 : request.remote_counter;
      begin_training_step_(LearnInState::OPENING_STANDBY);
      break;
    case LearnInMode::TRAIN: begin_training_step_(LearnInState::TRAIN_P1); break;
    case LearnInMode::REMOVE_LINK: begin_training_step_(LearnInState::REMOVING_LINK); break;
  }
  return true;
}

bool LearnInManager::confirm_up() {
  if (state() == LearnInState::WATCH_MOVEMENT) {
    begin_training_step_(LearnInState::TRAIN_UP);
    return true;
  }
  if (state() != LearnInState::WAIT_UP) {
    ESP_LOGW(TAG, "confirm_up rejected in state=%s", learn_in_state_str(state()));
    return false;
  }
  begin_step_(packet::command::UP, LearnInState::CONFIRMING_UP, LearnInState::WAIT_DOWN);
  return true;
}

bool LearnInManager::confirm_down() {
  if (state() == LearnInState::WATCH_MOVEMENT) {
    begin_training_step_(LearnInState::TRAIN_DOWN);
    return true;
  }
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

void LearnInManager::begin_training_step_(LearnInState phase, uint32_t delay_ms) {
  using enum LearnInState;
  std::fill(std::begin(command_.payload), std::end(command_.payload), 0);
  command_.counter = next_training_counter_;
  next_training_counter_ = next_training_counter_ >= packet::limits::COUNTER_MAX ? 1 : next_training_counter_ + 1;
  command_.type = 0x78;
  command_.type2 = 0x10;
  command_.hop = 0;
  command_.payload[1] = 1;
  command_.programming_layout = ProgrammingLayout::TRAINING;
  LearnInState next = WATCH_MOVEMENT;
  switch (phase) {
    case OPENING_STANDBY:
      command_.type = packet::msg_type::COMMAND;
      command_.hop = 5;
      command_.payload[1] = 4;
      command_.payload[4] = 0xe1;
      next = STANDBY_SENT;
      break;
    case TRAIN_P1:
      command_.type = packet::msg_type::PROGRAM;
      command_.programming_layout = ProgrammingLayout::PADDED_SELECTOR;
      command_.payload[1] = 3;
      command_.payload[4] = 0x80;
      command_.payload[7] = packet::program::TRAINING_MARKER;
      next = TRAIN_P2;
      break;
    case TRAIN_P2:
      command_.type = 0xf8;
      command_.programming_layout = ProgrammingLayout::ZERO_BLOCK;
      command_.payload[1] = 0;
      next = TRAIN_P3;
      break;
    case TRAIN_P3:
      command_.payload[0] = 4;
      command_.payload[7] = packet::program::TRAINING_MARKER;
      break;
    case TRAIN_UP: command_.payload[4] = packet::command::UP; break;
    case TRAIN_DOWN: command_.payload[4] = packet::command::DOWN; break;
    case ACKNOWLEDGING:
      command_.payload[0] = 8;
      next = ACK_SENT;
      break;
    case REMOVING_LINK:
      command_.type = packet::msg_type::BUTTON_GROUP;
      command_.payload[4] = 0x92;
      command_.payload[5] = 8;
      next = REMOVAL_SENT;
      break;
    default: return;
  }
  state_ = Sending{phase, next, get_time_provider().millis() + delay_ms};
}

void LearnInManager::on_receiver_frame(const RfPacketInfo &pkt, uint32_t last_other_air_ms) {
  using namespace packet;
  // A D4 can arrive before the final TX repeat completes. Latch it in that step.
  const auto phase = state();
  const bool direction = phase == LearnInState::TRAIN_UP || phase == LearnInState::TRAIN_DOWN;
  if (mode_ == LearnInMode::OPEN_STANDBY || mode_ == LearnInMode::REMOVE_LINK) return;
  if (pkt.raw_only || !pkt.crc_ok) return;  // completion decisions need validated fields
  const uint32_t rx_ms = pkt.timestamp_ms;
  const bool past_deadline =
      deadline_armed_.load(std::memory_order_relaxed) &&
      time_reached_(rx_ms, session_deadline_ms_.load(std::memory_order_relaxed));
  const bool from_receiver = pkt.type == 0xd4 && pkt.src == receiver();

  // Probe-based completion. A reply is accepted only if it was received inside
  // the probe window [first probe air time, last air time + 2 s], before the
  // session deadline, and no unrelated command aired into the window before
  // this reply: a status reply identifies neither the command nor the link
  // channel that triggered it, so correlation comes from airtime ordering.
  const bool other_aired_into_window = last_other_air_ms != 0 &&
                                       time_reached_(last_other_air_ms, probe_window_start_ms_) &&
                                       last_other_air_ms != probe_window_start_ms_ &&
                                       time_reached_(rx_ms, last_other_air_ms);
  const bool probe_window = probe_window_armed_ && time_reached_(rx_ms, probe_window_start_ms_) &&
                            time_reached_(probe_accept_until_ms_, rx_ms) && !other_aired_into_window;
  const bool probe_phase = mode_ == LearnInMode::POWER_CYCLE
                               ? (phase == LearnInState::PROBING || phase == LearnInState::VERIFYING)
                               : confirmed_directions_ == 3;
  const bool probe_reply = probe_window && !past_deadline && probe_phase &&
                           pkt.type == msg_type::STATUS &&
                           (mode_ == LearnInMode::POWER_CYCLE || pkt.src == receiver()) &&
                           pkt.forward_address() == src_addr();
  if (probe_reply) {
    receiver_answered_ = true;
    if (mode_ == LearnInMode::POWER_CYCLE) {
      learned_receiver_ = pkt.src;
      ESP_LOGI(TAG, "New link answered probe; enrolled receiver is 0x%06" PRIx32, learned_receiver_);
      if (!is_busy()) finish_(LearnInState::COMPLETE);  // mid-probe: latched, completed when the step ends
      return;
    }
    ESP_LOGI(TAG, "New link answered probe; pairing complete");
    if (!is_busy()) begin_training_step_(LearnInState::ACKNOWLEDGING);
    return;
  }
  // A completion 0xD4 is accepted while watching, during a direction step, or
  // while probing (latched until the step finishes).
  if (past_deadline || (!direction && phase != LearnInState::WATCH_MOVEMENT && phase != LearnInState::PROBING)) {
    // Phase acknowledgements (short, blockless D4) during P1..P3: telemetry only.
    if (from_receiver && !past_deadline)
      ESP_LOGI(TAG, "Programming ack from receiver state=%s len=%u", learn_in_state_str(phase),
               static_cast<unsigned>(pkt.raw_len));
    return;
  }
  const uint8_t pending = phase == LearnInState::TRAIN_UP ? 1 : phase == LearnInState::TRAIN_DOWN ? 2 : 0;
  const auto *step = std::get_if<Sending>(&state_);
  // Ignore frames a not-yet-transmitted direction cannot have caused — unless
  // both directions are already confirmed; then this may be the completion.
  if (direction && confirmed_directions_ != 3 && step && step->next_attempt_ms && step->sent_packets == 0) return;
  if ((confirmed_directions_ | pending) != 3 || pkt.type != 0xd4 || pkt.channel != channel() ||
      pkt.src != receiver() || pkt.forward_address() != src_addr() || pkt.num_address_dests != 1 ||
      pkt.dst_addrs[0] != 0) {
    if (from_receiver)
      ESP_LOGD(TAG, "D4 not a completion: dirs=%u pending=%u len=%u ch=%u fwd=0x%06" PRIx32 " dests=%u dst=0x%06" PRIx32,
               confirmed_directions_, pending, static_cast<unsigned>(pkt.raw_len), pkt.channel,
               pkt.forward_address(), pkt.num_address_dests, pkt.dst_addrs[0]);
    return;
  }

  receiver_answered_ = true;
  if (!direction && phase != LearnInState::PROBING) begin_training_step_(LearnInState::ACKNOWLEDGING);
}

void LearnInManager::cancel() {
  // Only active sessions can be cancelled; a terminal result (ack_sent,
  // removal_sent, ...) is a record of what was transmitted and must survive.
  if (!is_active()) return;
  finish_(LearnInState::CANCELLED);
  ESP_LOGI(TAG, "Learn-in session cancelled");
}

void LearnInManager::finish_(LearnInState state) {
  invalidate_tx_attempt();
  state_ = state;
  // Keep the deadline armed across intermediate wait states so the radio task
  // still vetoes queued work after it; only terminal states disarm.
  if (state != LearnInState::WATCH_MOVEMENT && state != LearnInState::WAIT_UP &&
      state != LearnInState::WAIT_DOWN && state != LearnInState::VERIFYING)
    deadline_armed_.store(false, std::memory_order_relaxed);
  if (state == LearnInState::ACK_SENT && on_ack_sent_)
    on_ack_sent_(receiver(), ControlLink::from(hub_src_addr_, hub_channel_));
  if (state == LearnInState::COMPLETE && on_complete_ && learned_receiver_ != 0)
    on_complete_(learned_receiver_, ControlLink::from(hub_src_addr_, hub_channel_));
  if (state == LearnInState::REMOVAL_SENT && on_removal_sent_)
    on_removal_sent_(ControlLink::from(hub_src_addr_, hub_channel_));
}

void LearnInManager::begin_probe_() {
  std::fill(std::begin(command_.payload), std::end(command_.payload), 0);
  LearnInState on_success = LearnInState::WATCH_MOVEMENT;
  if (mode_ == LearnInMode::POWER_CYCLE) {
    // The receiver's address is not known during first enrollment: probe the
    // freshly learned channel with a selector-envelope STOP and learn the
    // address from the reply. The step counter already advanced with the
    // direction confirms.
    command_.type = packet::msg_type::BUTTON;
    command_.type2 = packet::button::TYPE2;
    command_.hop = packet::button::HOP;
    command_.payload[1] = packet::button::SINGLE_PAYLOAD_2;
    on_success = LearnInState::VERIFYING;
  } else {
    command_.counter = next_training_counter_;
    next_training_counter_ = next_training_counter_ >= packet::limits::COUNTER_MAX ? 1 : next_training_counter_ + 1;
    // Same frame shape as a normal targeted gateway command (bench-proven).
    command_.type = packet::msg_type::COMMAND;
    command_.type2 = packet::defaults::TYPE2;
    command_.hop = packet::defaults::HOP;
    command_.payload[1] = packet::defaults::PAYLOAD_2;
  }
  command_.payload[4] = packet::command::STOP;
  command_.programming_layout = ProgrammingLayout::STANDARD;
  state_ = Sending{LearnInState::PROBING, on_success, get_time_provider().millis()};
  ESP_LOGI(TAG, "Probing new link with STOP src=0x%06" PRIx32 " ch=%u", command_.src_addr, command_.channel);
}

bool LearnInManager::time_reached_(uint32_t now, uint32_t deadline) {
  return static_cast<int32_t>(now - deadline) >= 0;
}

void LearnInManager::on_tx_complete(bool success) {
  auto *step = std::get_if<Sending>(&state_);
  if (step == nullptr || step->next_attempt_ms) return;

  const uint32_t now = get_time_provider().millis();
  if (success) {
    step->retries = 0;
    if (step->phase == LearnInState::PROBING) {
      // Reply window from event times: first copy's air time through 2 s after
      // the last — never the callback's processing time (the main loop may lag).
      if (!probe_window_armed_) probe_window_start_ms_ = this->last_aired_ms_;
      probe_window_armed_ = true;
      probe_accept_until_ms_ = this->last_aired_ms_ + PROBE_REPLY_WINDOW_MS;
    }
    if (++step->sent_packets < packets_per_step_) {
      step->next_attempt_ms = now + packet::button::INTER_PACKET_MS;
      return;
    }

    if (mode_ == LearnInMode::POWER_CYCLE)
      command_.counter = command_.counter >= packet::limits::COUNTER_MAX ? 1 : command_.counter + 1;
    const auto next = step->on_success;
    if (step->phase == LearnInState::TRAIN_UP) confirmed_directions_ |= 1;
    if (step->phase == LearnInState::TRAIN_DOWN) confirmed_directions_ |= 2;
    if (step->phase == LearnInState::OPENING_STANDBY && mode_ == LearnInMode::AUTO_PAIR) {
      // Standby was accepted under the trained transmitter's identity.
      // Continue pairing under the gateway identity.
      ESP_LOGI(TAG, "Standby sent as trained transmitter 0x%06" PRIx32 " ch=%u, pairing as 0x%06" PRIx32 " ch=%u",
               command_.src_addr, command_.channel, hub_src_addr_, hub_channel_);
      command_.src_addr = hub_src_addr_;
      command_.channel = hub_channel_;
      begin_training_step_(LearnInState::TRAIN_P1, AUTO_PAIR_STANDBY_DELAY_MS);
    } else if (next == LearnInState::TRAIN_P2) begin_training_step_(next, 2100);
    else if (next == LearnInState::TRAIN_P3) begin_training_step_(next, 500);
    else if (next == LearnInState::WATCH_MOVEMENT && receiver_answered_)
      begin_training_step_(LearnInState::ACKNOWLEDGING);
    else if (step->phase == LearnInState::PROBING) {
      if (next == LearnInState::VERIFYING && receiver_answered_) {
        finish_(LearnInState::COMPLETE);  // reply already latched mid-probe
      } else {
        if (next == LearnInState::VERIFYING)
          verify_deadline_ms_ = now + VERIFY_REPLY_TIMEOUT_MS;
        finish_(next);
      }
    } else if (next == LearnInState::WATCH_MOVEMENT && confirmed_directions_ == 3 &&
               (mode_ == LearnInMode::TRAIN || mode_ == LearnInMode::AUTO_PAIR)) {
      // Both directions are confirmed and no completion frame was latched.
      // Probe the new link: receivers that never send a 0xD4 still answer a
      // command from a learned link, which is the functional completion proof.
      begin_probe_();
    } else if (next == LearnInState::COMPLETE) {
      // First enrollment: verify the fresh link before reporting success.
      begin_probe_();
    } else finish_(next);
    ESP_LOGI(TAG, "Learn-in step complete cmd=0x%02x -> state=%s",
             command_.payload[4], learn_in_state_str(state()));
    return;
  }

  if (++step->retries > packet::limits::SEND_RETRIES) {
    // A latched completion outweighs redundant repeat failures: the receiver
    // already confirmed, so acknowledge it instead of failing the session.
    if (receiver_answered_ && step->phase != LearnInState::ACKNOWLEDGING) {
      if (mode_ == LearnInMode::POWER_CYCLE) {
        ESP_LOGI(TAG, "Probe repeats failed but the receiver already answered; completing");
        finish_(LearnInState::COMPLETE);  // learned_receiver_ was latched with the reply
        return;
      }
      ESP_LOGI(TAG, "Direction repeats failed but receiver already answered; acknowledging");
      begin_training_step_(LearnInState::ACKNOWLEDGING);
      return;
    }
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
