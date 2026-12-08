#include <cinttypes>
#include "elero.h"
#include "elero_protocol.h"
#include "elero_packet.h"
#include "elero_strings.h"
#include "device.h"
#include "device_registry.h"
#include "esphome/core/log.h"
#include "esphome/core/hal.h"
#include "esphome/core/helpers.h"
#include <cstring>
#include <algorithm>

#ifdef USE_ESP32
#include <esp_mac.h>
#include <esp_timer.h>
#include <esp_task_wdt.h>
#endif

#ifdef USE_SENSOR
#include "esphome/components/sensor/sensor.h"
#endif

namespace esphome {
namespace elero {

static const char *const TAG = "elero";
static const char *const TAG_RF = "elero.rf";

uint32_t Elero::gateway_address() const {
#ifdef USE_ESP32
  uint8_t mac[6]{};
  if (esp_read_mac(mac, ESP_MAC_WIFI_STA) == ESP_OK) {
    return packet::extract_addr(mac + 3);
  }
#endif
  return 0;
}

const char *Elero::start_gateway_pairing(uint32_t receiver, uint32_t handheld,
                                         uint8_t handheld_channel, uint8_t gateway_channel) {
  if (channel_removal_.is_pending()) return "Wait for the channel removal to finish.";
  const uint32_t gateway = gateway_address();
  if (gateway == 0) return "The gateway address is not available.";
  if (gateway == handheld) return "Select the link for the physical handheld.";
  if (registry_ == nullptr || !registry_->can_save_devices()) {
    return "Device storage is not available.";
  }
  const auto *cover = registry_->find(receiver, DeviceType::COVER);
  if (cover == nullptr || !cover->control_routes.contains(ControlLink::from(handheld, handheld_channel))) {
    return "Select a saved blind and its working handheld link.";
  }
  const auto candidate = ControlLink::from(gateway, gateway_channel);
  if (cover->control_routes.contains(candidate)) return "This gateway link is already saved.";
  if (cover->control_routes.links().size() == ControlRoutes::MAX_LINKS) return "The blind has no space for another link.";
  if (!learn_in_.start_gateway_pairing(receiver, gateway, gateway_channel)) {
    return "Pairing cannot start. Check the channel and current session.";
  }
  return nullptr;
}

const char *Elero::gateway_pairing_action(uint32_t session, GatewayPairingAction action,
                                          bool select_as_default) {
  using enum GatewayPairingAction;
  auto *cover = registry_ ? registry_->find(learn_in_.receiver(), DeviceType::COVER) : nullptr;
  const char *invalid_action = "This action is not available in the current pairing step.";
  switch (action) {
    case CONFIRM_UP:
    case CONFIRM_DOWN:
      return learn_in_.confirm_gateway_direction(session, action == CONFIRM_UP) ? nullptr : invalid_action;
    case TEST_UP:
    case TEST_DOWN: {
      if (cover == nullptr) return "The blind is no longer saved.";
      const auto direction = action == TEST_UP ? packet::command::UP : packet::command::DOWN;
      return learn_in_.test_gateway_movement(session, cover->config.wire_command(direction)) ? nullptr : invalid_action;
    }
    case STOP: {
      if (cover == nullptr) return "Use the handheld to stop the blind.";
      const bool stopped = learn_in_.stop_gateway_test(session, cover->config.wire_command(packet::command::STOP));
      return stopped ? nullptr : invalid_action;
    }
    case SAVE: {
      const char *error = invalid_action;
      const bool saved = learn_in_.save_gateway_pairing(session, [&](uint32_t, uint32_t gateway, uint8_t channel) {
        error = "Could not save the gateway link.";
        return cover != nullptr && registry_->add_control_link(*cover, ControlLink::from(gateway, channel),
                                                               select_as_default);
      });
      return saved ? nullptr : error;
    }
    case CANCEL:
      return learn_in_.cancel_gateway_pairing(session) ? nullptr : invalid_action;
  }
  return invalid_action;
}

// String conversion functions (elero_state_to_string, elero_command_to_string,
// elero_action_to_command) are defined in elero_strings.cpp for testability.

void Elero::loop() {
#ifdef USE_ESP32
  // ─── Core 1: Drain FreeRTOS queues from RF task, run ESPHome dispatch ──────

  // 1. Drain TX completion results first so CommandSender timeouts don't sit
  // behind slow RX/logging work on the main loop.
  TxResult result{};
  while (xQueueReceive(this->tx_done_queue_handle_, &result, 0) == pdPASS) {
    if (result.success) {
      this->stat_tx_success_++;
    } else {
      this->stat_tx_fail_++;
    }
    if (result.client != nullptr) {
      result.client->complete_tx_attempt(result.attempt, result.success);
    }
  }

  // 2. Drain decoded RX packets from RF task
  RfPacketInfo pkt{};
  while (xQueueReceive(this->rx_queue_handle_, &pkt, 0) == pdPASS) {
    this->dispatch_packet(pkt);
  }

  uint32_t now = millis();

  // 3. Registry loop (state machines, command queues, adapter loops)
  if (this->registry_ != nullptr) {
    this->registry_->loop(now);
  }

  // 4. Learn-in / provisioning loop (transport-agnostic RF primitives)
  this->learn_in_.loop(this);

  // 5. Publish RF stats sensors (throttled to every 30s)
  this->publish_stats_();
#endif
}

// ─── receive_frame: parse driver output ───────
void Elero::receive_frame(const uint8_t *frame, size_t fifo_count) {
#ifdef USE_ESP32
  int64_t drain_start_us = esp_timer_get_time();
#endif

#ifdef ESPHOME_LOG_HAS_VERBOSE
  char hex[format_hex_pretty_size(packet::FIFO_LENGTH)];
  ESP_LOGV(TAG, "RAW RX %d bytes: %s", static_cast<int>(fifo_count),
           format_hex_pretty_to(hex, frame, fifo_count, '.'));
#endif

  // Parse multiple packets from the buffer
  size_t offset = 0;
  int pkt_count = 0;
  while (offset < fifo_count) {
    // Need at least PACKET_TOTAL_OVERHEAD bytes for the smallest valid packet
    if (offset + packet::PACKET_TOTAL_OVERHEAD > fifo_count) {
      break;
    }

    uint8_t pkt_len = frame[offset + packet::pkt_offset::LENGTH];
    size_t total = static_cast<size_t>(pkt_len) + packet::PACKET_TOTAL_OVERHEAD;

    // Incomplete packet at end of buffer
    if (offset + total > fifo_count) {
      ESP_LOGV(TAG, "Incomplete packet at offset %d: need %d bytes, have %d",
               static_cast<int>(offset), static_cast<int>(total),
               static_cast<int>(fifo_count - offset));
      break;
    }

    auto pkt = RfPacketInfo::decode(frame + offset, total);
    if (pkt) {
      pkt->timestamp_ms = millis();
#ifdef USE_ESP32
      pkt->decoded_at_us = esp_timer_get_time();
      if (xQueueSend(this->rx_queue_handle_, &(*pkt), 0) != pdPASS) {
        ESP_LOGW(TAG, "RX queue full, dropping packet cnt=%d", pkt->cnt);
        this->stat_rx_drops_.fetch_add(1, std::memory_order_relaxed);
      }
#endif
      ++pkt_count;
    }

    offset += total;
  }

  if (pkt_count > 1) {
    ESP_LOGD(TAG, "Decoded %d packets from single FIFO read (%d bytes)", pkt_count, static_cast<int>(fifo_count));
  }

#ifdef USE_ESP32
  if (pkt_count > 0) {
    int64_t drain_us = esp_timer_get_time() - drain_start_us;
    ESP_LOGD(TAG, "decode_fifo: %d pkt(s), %d bytes, %lldus", pkt_count, static_cast<int>(fifo_count), drain_us);
  }
#endif
}

// ─── ISR: route IRQ to correct flag based on radio mode ─────────────────────
void IRAM_ATTR Elero::interrupt(Elero *arg) {
  // GDO0/DIO1 fires for both RX (packet received) and TX (transmission complete).
  // Route to the correct flag based on current half-duplex mode.
  if (arg->driver_ && arg->driver_->mode() == RadioMode::TX) {
    arg->tx_done_.store(true, std::memory_order_release);
  } else {
    arg->rx_ready_.store(true, std::memory_order_release);
  }

#ifdef USE_ESP32
  // Wake RF task immediately (bypasses 1ms sleep)
  if (arg->rf_task_handle_ != nullptr) {
    BaseType_t woken = pdFALSE;
    vTaskNotifyGiveFromISR(arg->rf_task_handle_, &woken);
    portYIELD_FROM_ISR(woken);
  }
#endif
}

void Elero::dump_config() {
  ESP_LOGCONFIG(TAG, "Elero RF:");
  ESP_LOGCONFIG(TAG, "  Version: %s", this->version_);
  LOG_PIN("  IRQ Pin: ", this->irq_pin_);
  if (this->driver_) {
    this->driver_->dump_config();
  }
  if (this->registry_) {
    ESP_LOGCONFIG(TAG, "  Registered devices: %zu", this->registry_->count_active());
  }
}

void Elero::setup() {
  ESP_LOGI(TAG, "Setting up Elero Component...");

  // Initialize radio driver
  if (this->driver_ == nullptr) {
    ESP_LOGE(TAG, "No radio driver configured");
    this->mark_failed();
    return;
  }

  // Pass ISR flags to driver and initialize
  this->driver_->set_irq_flags(&this->rx_ready_, &this->tx_done_);
  if (!this->driver_->init()) {
    ESP_LOGE(TAG, "Radio driver initialization failed");
    this->mark_failed();
    return;
  }

  // Setup IRQ pin and attach interrupt
  this->irq_pin_->setup();
  auto edge = this->driver_->irq_rising_edge() ? gpio::INTERRUPT_RISING_EDGE
                                                : gpio::INTERRUPT_FALLING_EDGE;
  this->irq_pin_->attach_interrupt(Elero::interrupt, this, edge);

  // Clear any IRQs that fired during init() before the ISR was attached.
  // For SX1262: DIO1 goes HIGH on preamble detection during init → rising edge missed.
  this->rx_ready_.store(false, std::memory_order_release);
  this->tx_done_.store(false, std::memory_order_release);
  this->driver_->recover();  // Clears hardware IRQ flags + re-enters RX

  // New architecture: device registry lifecycle
  if (this->registry_ != nullptr) {
    // Load NVS-persisted state (devices + hub-level config) BEFORE adapters
    // run setup(), so MqttAdapter sees the effective hub display name when
    // it builds the gateway device block.
    if (this->registry_->is_nvs_enabled()) {
      this->registry_->init_preferences();
    }

    // Setup all output adapters (MQTT, etc.)
    this->registry_->setup_adapters();

    // Restore NVS-persisted devices (MQTT/NVS modes) — emits on_device_added
    // notifications which the adapters are now ready to receive.
    if (this->registry_->is_nvs_enabled()) {
      this->registry_->restore_all();
    }
  }

#ifdef USE_ESP32
  // ─── Create FreeRTOS queues and spawn RF task on Core 0 ────────────────────
  this->rx_queue_handle_ = xQueueCreate(32, sizeof(RfPacketInfo));
  this->tx_queue_handle_ = xQueueCreate(8, sizeof(RfTaskRequest));
  this->tx_done_queue_handle_ = xQueueCreate(8, sizeof(TxResult));

  if (this->rx_queue_handle_ == nullptr ||
      this->tx_queue_handle_ == nullptr ||
      this->tx_done_queue_handle_ == nullptr) {
    ESP_LOGE(TAG, "Failed to create FreeRTOS queues (heap exhausted?)");
    this->mark_failed();
    return;
  }

  BaseType_t task_created = xTaskCreatePinnedToCore(
      rf_task_func_,         // Task function
      "elero_rf",            // Name (for debugging)
      4096,                  // Stack size (bytes)
      this,                  // Parameter
      5,                     // Priority (above default ESPHome loop)
      &this->rf_task_handle_,  // Handle
      0                      // Core 0 (ESPHome runs on Core 1)
  );
  if (task_created != pdPASS) {
    ESP_LOGE(TAG, "Failed to create RF task (heap exhausted?)");
    this->mark_failed();
    return;
  }
  esp_task_wdt_add(this->rf_task_handle_);
  ESP_LOGI(TAG, "RF task started on Core 0 (priority 5, stack 4096, WDT registered)");
#endif
}

// ─── RF Task: Core 0 dedicated radio controller ─────────────────────────────
// Owns all SPI access after setup(). Communicates with main loop via FreeRTOS
// queues only. Woken by GDO0 ISR notification or 1ms timeout.
#ifdef USE_ESP32
void Elero::rf_task_func_(void *arg) {
  auto *self = static_cast<Elero *>(arg);
  uint32_t last_stack_check_ms = 0;
  RfTransport transport(*self->driver_, self->rx_ready_, self->tx_done_);
  for (;;) {
    if (transport.step(*self)) {
      ESP_LOGW(TAG, "TX complete (failed)");
      self->stat_tx_recover_.fetch_add(1, std::memory_order_relaxed);
    }

    // Stack watermark check (development aid, every 30s)
    const uint32_t now = millis();
    if (now - last_stack_check_ms > 30000) {
      last_stack_check_ms = now;
      ESP_LOGV(TAG, "RF task stack HWM: %u bytes free",
               static_cast<unsigned>(uxTaskGetStackHighWaterMark(nullptr) * sizeof(StackType_t)));
    }

    // Feed task watchdog (registered in setup)
    esp_task_wdt_reset();

    // Yield — sleep until ISR notification or 1ms timeout
    //    This ensures Core 0 IDLE task runs (prevents TWDT) while keeping
    //    the RF task responsive to both RX interrupts and TX requests.
    ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(1));
  }
}
#endif

bool Elero::take_request(RfTaskRequest &request) {
#ifdef USE_ESP32
  return xQueueReceive(this->tx_queue_handle_, &request, 0) == pdPASS;
#else
  return false;
#endif
}

bool Elero::publish_completion(const TxResult &result) {
#ifdef USE_ESP32
  return xQueueSend(this->tx_done_queue_handle_, &result, 0) == pdPASS;
#else
  return false;
#endif
}

void Elero::reinit_frequency(uint8_t freq2, uint8_t freq1, uint8_t freq0) {
#ifdef USE_ESP32
  // Post frequency change request to RF task (all SPI happens on Core 0)
  RfTaskRequest req{};
  req.type = RfTaskRequest::Type::REINIT_FREQ;
  req.freq = {freq2, freq1, freq0};
  if (xQueueSend(this->tx_queue_handle_, &req, 0) != pdPASS) {
    ESP_LOGW(TAG, "Frequency change failed: tx_queue full");
    return;
  }

  // Update atomic copies for get_freq*() accessors (immediate visibility on Core 1)
  this->freq2_.store(freq2);
  this->freq1_.store(freq1);
  this->freq0_.store(freq0);
  ESP_LOGI(TAG, "Frequency change queued: freq2=0x%02x freq1=0x%02x freq0=0x%02x", freq2, freq1, freq0);
#endif
}

bool Elero::request_tx(TxClient *client, const EleroCommand &cmd) {
  if (cmd.num_dests > packet::GROUP_MAX_DESTS) {
    ESP_LOGW(TAG, "TX rejected: too many destinations (%u)", cmd.num_dests);
    return false;
  }
#ifdef USE_ESP32
  ESP_LOGV(TAG_RF, "TX dst=0x%06" PRIx32 " src=0x%06" PRIx32 " cmd=0x%02x type=0x%02x cnt=%u",
           cmd.dst_addr, cmd.src_addr, cmd.payload[4], cmd.type, cmd.counter);

  // Post to RF task queue (non-blocking, no SPI)
  const auto request = RfTaskRequest::transmit(client, cmd);
  return xQueueSend(this->tx_queue_handle_, &request, 0) == pdPASS;
#else
  return false;
#endif
}

// ─── dispatch_packet: slow path — logging, registry, sensors ─────────────────
void Elero::dispatch_packet(const RfPacketInfo &pkt) {
  using namespace packet;
#ifdef USE_ESP32
  const int64_t dispatch_start_us = esp_timer_get_time();
#endif

#ifdef ESPHOME_LOG_HAS_VERBOSE
  if (pkt.raw_only) {
    ESP_LOGV(TAG_RF, "Raw RX type=0x%02x cnt=%u", pkt.type, pkt.cnt);
  } else if (pkt.type == msg_type::BUTTON_GROUP) {
    char selectors[format_hex_pretty_size(packet::GROUP_MAX_DESTS)];
    char encoded[format_hex_pretty_size(packet::COMMAND_BLOCK_SIZE)];
    char decoded[format_hex_pretty_size(packet::COMMAND_BLOCK_SIZE)];
    ESP_LOGV(TAG_RF, "RX group type=0x45 cnt=%u hop=0x%02x ch=%u src=0x%06" PRIx32 " bwd=0x%06" PRIx32
             " fwd=0x%06" PRIx32 " selectors=[%s] encoded=[%s] decoded=[%s]",
             pkt.cnt, pkt.hop, pkt.channel, pkt.src, pkt.backward_address(), pkt.forward_address(),
             format_hex_pretty_to(selectors, pkt.raw + packet::pkt_offset::FIRST_DEST, pkt.destination_bytes, ' '),
             format_hex_pretty_to(encoded, pkt.encoded_block(), packet::COMMAND_BLOCK_SIZE, ' '),
             format_hex_pretty_to(decoded, pkt.payload, packet::COMMAND_BLOCK_SIZE, ' '));
  } else {
    ESP_LOGV(TAG_RF, "RX src=0x%06" PRIx32 " dst=0x%06" PRIx32 " type=0x%02x cmd=0x%02x state=0x%02x cnt=%u",
             pkt.src, pkt.dst, pkt.type, pkt.command, pkt.state, pkt.cnt);
  }
#endif

  // Dispatch through unified device registry (state machines, adapters, observers)
  if (this->registry_ != nullptr) {
    this->registry_->on_rf_packet(pkt, pkt.timestamp_ms);
  }

#ifdef USE_ESP32
  int64_t dispatch_us = esp_timer_get_time() - dispatch_start_us;
  int64_t queue_transit_us = (pkt.decoded_at_us > 0) ? (dispatch_start_us - pkt.decoded_at_us) : 0;

  // Update stats counters (Core 1 only)
  this->stat_rx_packets_++;
  this->stat_last_rx_ms_ = pkt.timestamp_ms;
  this->stat_dispatch_latency_us_ = static_cast<float>(dispatch_us);
  this->stat_queue_transit_us_ = static_cast<float>(queue_transit_us);
#endif
}


bool Elero::send_raw_command(uint32_t dst_addr, uint32_t src_addr, uint8_t channel, uint8_t command,
                              uint8_t payload_1, uint8_t payload_2, uint8_t type, uint8_t type2, uint8_t hop,
                              std::span<const uint8_t> destinations, std::span<const uint8_t> trailing) {
#ifdef USE_ESP32
  static uint8_t raw_msg_cnt = 1;

  EleroCommand cmd{};
  cmd.counter = raw_msg_cnt;
  cmd.dst_addr = dst_addr;
  cmd.src_addr = src_addr;
  cmd.channel = channel;
  cmd.type = type;
  cmd.type2 = type2;
  cmd.hop = hop;
  cmd.payload[0] = payload_1;
  cmd.payload[1] = payload_2;
  cmd.payload[4] = command;
  if (!cmd.set_frame_data(destinations, trailing)) return false;

  // Fire-and-forget via RF task queue (no blocking, no completion callback)
  RfTaskRequest req{};
  req.type = RfTaskRequest::Type::TX;
  req.cmd = cmd;
  req.client = nullptr;  // No completion callback

  if (xQueueSend(this->tx_queue_handle_, &req, 0) == pdPASS) {
    ++raw_msg_cnt;
    if (raw_msg_cnt > packet::limits::COUNTER_MAX)
      raw_msg_cnt = 1;
    return true;
  }
  return false;
#else
  return false;
#endif
}

// ─── RF Stats Publishing ──────────────────────────────────────────────────────
void Elero::publish_stats_() {
#ifdef USE_SENSOR
  uint32_t now = millis();
  if (now - this->last_stats_publish_ms_ < 30000)
    return;
  this->last_stats_publish_ms_ = now;

  if (this->stats_tx_success_)
    this->stats_tx_success_->publish_state(this->stat_tx_success_);
  if (this->stats_tx_fail_)
    this->stats_tx_fail_->publish_state(this->stat_tx_fail_);
  if (this->stats_tx_recover_)
    this->stats_tx_recover_->publish_state(this->stat_tx_recover_.load(std::memory_order_relaxed));
  if (this->stats_rx_packets_)
    this->stats_rx_packets_->publish_state(this->stat_rx_packets_);
  if (this->stats_rx_drops_)
    this->stats_rx_drops_->publish_state(this->stat_rx_drops_.load(std::memory_order_relaxed));
  if (this->stats_fifo_overflows_)
    this->stats_fifo_overflows_->publish_state(this->driver_->overflow_count());
  if (this->stats_watchdog_)
    this->stats_watchdog_->publish_state(this->driver_->watchdog_count());
  if (this->stats_dispatch_latency_)
    this->stats_dispatch_latency_->publish_state(this->stat_dispatch_latency_us_);
  if (this->stats_queue_transit_)
    this->stats_queue_transit_->publish_state(this->stat_queue_transit_us_);
  if (this->stats_last_rx_age_)
    this->stats_last_rx_age_->publish_state(this->stat_last_rx_ms_ > 0 ? static_cast<float>(now - this->stat_last_rx_ms_) : -1.0f);
#endif
}

}  // namespace elero
}  // namespace esphome
