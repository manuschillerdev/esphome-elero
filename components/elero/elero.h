#pragma once

#include "rf_transport.h"

#include "esphome/core/component.h"
#include "esphome/core/hal.h"
#include "esphome/core/preferences.h"
#include "radio_driver.h"
#include "cc1101.h"
#include "tx_client.h"
#include "elero_packet.h"
#include "elero_strings.h"
#include "device_type.h"
#include "learn_in_manager.h"
#include "channel_removal.h"
#include <string>
#include <atomic>

#ifdef USE_ESP32
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <freertos/queue.h>
#endif

// Forward declaration for new architecture registry
namespace esphome { namespace elero { class DeviceRegistry; } }

// Elero RF protocol implementation based on reverse-engineered specifications.
// Protocol documentation: https://github.com/QuadCorei8085/elero_protocol
// Additional protocol research: https://github.com/stanleypa/eleropy

namespace esphome {

#ifdef USE_SENSOR
namespace sensor {
class Sensor;
}
#endif

namespace elero {

/// Decoded RF packet info for WebSocket broadcast
struct RfPacketInfo {
  static optional<RfPacketInfo> decode(const uint8_t *buf, size_t size);

  uint32_t timestamp_ms;
  int64_t decoded_at_us{0};  ///< esp_timer_get_time() when decode completed (us, for latency tracking)
  uint32_t src;           ///< Source address (remote for commands, blind for status)
  uint32_t dst;           ///< Destination address (blind for commands, remote for status)
  bool raw_only{false};
  uint8_t destination_bytes{0};  ///< Size of the validated list in raw.
  uint8_t num_address_dests{0};
  uint32_t dst_addrs[packet::ELERO_MAX_ADDRESS_DESTS]{};
  uint8_t channel;
  uint8_t type;           ///< Message type byte (0x6a=command, 0xca=status, etc.)
  uint8_t type2;          ///< Secondary type byte
  uint8_t command;        ///< Command byte (for command/selector packets)
  uint8_t state;          ///< State byte (for status packets)
  uint8_t cnt;            ///< Rolling counter value from packet
  float rssi;
  uint8_t lqi;            ///< Link Quality Indicator (0-127)
  bool crc_ok;            ///< CRC status from CC1101 appended byte
  uint8_t hop;
  uint8_t payload[packet::COMMAND_BLOCK_SIZE];
  uint8_t trailing_length{0};  ///< In raw, immediately before the two radio status bytes.
  uint8_t raw_len;
  uint8_t raw[CC1101_FIFO_LENGTH];

  uint32_t backward_address() const { return packet::extract_addr(raw + packet::pkt_offset::BWD_ADDR); }
  uint32_t forward_address() const { return packet::extract_addr(raw + packet::pkt_offset::FWD_ADDR); }

  /// Valid after successful layout decoding.
  const uint8_t *encoded_block() const {
    return raw + packet::pkt_offset::FIRST_DEST + destination_bytes + packet::PREFIX_SIZE;
  }
};

// String conversion declarations (elero_state_to_string, etc.) are in elero_strings.h

}  // namespace elero
}  // namespace esphome

// Both receive structures carry the same decoded command block.
static_assert(sizeof(esphome::elero::RfPacketInfo::payload) == sizeof(esphome::elero::packet::ParseResult::payload),
              "RfPacketInfo::payload and ParseResult::payload must have the same size");

namespace esphome {
namespace elero {

class Elero : public Component, private RfTransportPort {
 public:
  void setup() override;
  void loop() override;

  static void IRAM_ATTR interrupt(Elero *arg);
  void dump_config() override;
  float get_setup_priority() const override { return setup_priority::DATA; }

  /// Dispatch a decoded packet (slow path — logging, registry, sensors).
  /// Called from main loop only (Core 1).
  void dispatch_packet(const RfPacketInfo &pkt);

  // Non-blocking TX API for CommandSender.
  // Posts command to RF task queue. Returns false for unsupported group size or a full queue.
  // Completion is notified asynchronously via TxClient::on_tx_complete() on Core 1.
  [[nodiscard]] bool request_tx(TxClient *client, const EleroCommand &cmd);

  // Raw TX API (for WebSocket debugging/testing) — fire-and-forget via queue.
  [[nodiscard]] bool send_raw_command(uint32_t dst_addr, uint32_t src_addr, uint8_t channel,
                                      uint8_t command,
                                      uint8_t payload_1 = packet::defaults::PAYLOAD_1,
                                      uint8_t payload_2 = packet::defaults::PAYLOAD_2,
                                      uint8_t type = packet::msg_type::COMMAND,
                                      uint8_t type2 = packet::defaults::TYPE2,
                                      uint8_t hop = packet::defaults::HOP,
                                      std::span<const uint8_t> destinations = {},
                                      std::span<const uint8_t> trailing = {});

  [[nodiscard]] const char *remove_gateway_channel(ControlLink link, std::span<const uint32_t> expected_receivers);
  [[nodiscard]] bool is_channel_removal_pending(ControlLink link) const {
    return channel_removal_.is_pending(link);
  }
  void set_channel_removal_callback(ChannelRemoval::Callback callback) {
    channel_removal_.set_callback(std::move(callback));
  }

  // Learn-in / provisioning primitives.
  [[nodiscard]] bool start_learn_in(const LearnInStartRequest &request) {
    return !channel_removal_.is_pending() && learn_in_.start(request);
  }
  [[nodiscard]] bool confirm_learn_in_up() { return learn_in_.confirm_up(); }
  [[nodiscard]] bool confirm_learn_in_down() { return learn_in_.confirm_down(); }
  void cancel_learn_in() { learn_in_.cancel(); }
  [[nodiscard]] LearnInState learn_in_state() const { return learn_in_.state(); }
  [[nodiscard]] bool is_learn_in_active() const { return learn_in_.is_active(); }
  [[nodiscard]] const LearnInManager &learn_in() const { return learn_in_; }
  enum class GatewayPairingAction : uint8_t { CONFIRM_UP, CONFIRM_DOWN, TEST_UP, TEST_DOWN, STOP, SAVE, CANCEL };
  [[nodiscard]] uint32_t gateway_address() const;
  [[nodiscard]] const char *start_gateway_pairing(uint32_t receiver, uint32_t handheld,
                                                  uint8_t handheld_channel, uint8_t gateway_channel);
  [[nodiscard]] const char *gateway_pairing_action(uint32_t session, GatewayPairingAction action,
                                                   bool select_as_default);

#ifdef USE_SENSOR
  void set_stats_tx_success_sensor(sensor::Sensor *s) { stats_tx_success_ = s; }
  void set_stats_tx_fail_sensor(sensor::Sensor *s) { stats_tx_fail_ = s; }
  void set_stats_tx_recover_sensor(sensor::Sensor *s) { stats_tx_recover_ = s; }
  void set_stats_rx_packets_sensor(sensor::Sensor *s) { stats_rx_packets_ = s; }
  void set_stats_rx_drops_sensor(sensor::Sensor *s) { stats_rx_drops_ = s; }
  void set_stats_fifo_overflows_sensor(sensor::Sensor *s) { stats_fifo_overflows_ = s; }
  void set_stats_watchdog_sensor(sensor::Sensor *s) { stats_watchdog_ = s; }
  void set_stats_dispatch_latency_sensor(sensor::Sensor *s) { stats_dispatch_latency_ = s; }
  void set_stats_queue_transit_sensor(sensor::Sensor *s) { stats_queue_transit_ = s; }
  void set_stats_last_rx_age_sensor(sensor::Sensor *s) { stats_last_rx_age_ = s; }
#endif

  // ── Radio driver ──────────────────────────────────────────────────────────
  void set_driver(RadioDriver *d) { driver_ = d; }
  RadioDriver *get_driver() const { return driver_; }

  // ── IRQ pin (for ISR setup — driver doesn't own the pin, hub does) ────────
  void set_irq_pin(InternalGPIOPin *pin) { irq_pin_ = pin; }
  /// @deprecated Use set_irq_pin instead. Kept for backward YAML compatibility.
  void set_gdo0_pin(InternalGPIOPin *pin) { irq_pin_ = pin; }

  void set_freq0(uint8_t freq) { freq0_.store(freq); }
  void set_freq1(uint8_t freq) { freq1_.store(freq); }
  void set_freq2(uint8_t freq) { freq2_.store(freq); }

  void set_version(const char *version) { version_ = version; }
  const char *get_version() const { return version_; }

  // Unified device registry
  void set_registry(DeviceRegistry *reg) { registry_ = reg; }
  DeviceRegistry *get_registry() const { return registry_; }

  void reinit_frequency(uint8_t freq2, uint8_t freq1, uint8_t freq0);
  uint8_t get_freq0() const { return freq0_.load(); }
  uint8_t get_freq1() const { return freq1_.load(); }
  uint8_t get_freq2() const { return freq2_.load(); }

 private:
  // ─── Protocol-level methods (stay on Elero — not hardware) ─────────────────
  bool take_request(RfTaskRequest &request) override;
  bool publish_completion(const TxResult &result) override;
  void receive_frame(const uint8_t *frame, size_t size) override;

  // ─── RF task entry point ───────────────────────────────────────────────────
#ifdef USE_ESP32
  static void rf_task_func_(void *arg);
#endif

  // ─── ISR-shared state ──────────────────────────────────────────────────────
  std::atomic<bool> rx_ready_{false};   ///< ISR→RF task: RX packet available
  std::atomic<bool> tx_done_{false};    ///< ISR→RF task: TX transmission complete

  // Latest accepted frequency request (Core 1); safe to read across cores.
  std::atomic<uint8_t> freq0_{defaults::FREQ0};
  std::atomic<uint8_t> freq1_{defaults::FREQ1};
  std::atomic<uint8_t> freq2_{defaults::FREQ2};

  // ─── Main loop-exclusive state ─────────────────────────────────────────────
  RadioDriver *driver_{nullptr};         ///< Radio hardware driver (CC1101, SX1262, etc.)
  InternalGPIOPin *irq_pin_{nullptr};    ///< Radio IRQ pin (GDO0 for CC1101, DIO1 for SX1262)

  // Unified device registry
  DeviceRegistry *registry_{nullptr};
  LearnInManager learn_in_;
  ChannelRemoval channel_removal_;

  const char *version_{"unknown"};

  // ─── RF Stats (mixed core access) ──────────────────────────────────────────
  // Core 0 atomics (incremented on RF task, read on Core 1)
  std::atomic<uint32_t> stat_tx_recover_{0};
  std::atomic<uint32_t> stat_rx_drops_{0};

  // Core 1 only (incremented and read on main loop)
  uint32_t stat_tx_success_{0};
  uint32_t stat_tx_fail_{0};
  uint32_t stat_rx_packets_{0};
  uint32_t stat_last_rx_ms_{0};
  float stat_dispatch_latency_us_{0};
  float stat_queue_transit_us_{0};
  uint32_t last_stats_publish_ms_{0};

  void publish_stats_();

#ifdef USE_SENSOR
  // Internal diagnostic sensors (optional, created by codegen when auto_stats: true)
  sensor::Sensor *stats_tx_success_{nullptr};
  sensor::Sensor *stats_tx_fail_{nullptr};
  sensor::Sensor *stats_tx_recover_{nullptr};
  sensor::Sensor *stats_rx_packets_{nullptr};
  sensor::Sensor *stats_rx_drops_{nullptr};
  sensor::Sensor *stats_fifo_overflows_{nullptr};
  sensor::Sensor *stats_watchdog_{nullptr};
  sensor::Sensor *stats_dispatch_latency_{nullptr};
  sensor::Sensor *stats_queue_transit_{nullptr};
  sensor::Sensor *stats_last_rx_age_{nullptr};
#endif

  // ─── FreeRTOS IPC (cross-core communication) ──────────────────────────────
#ifdef USE_ESP32
  TaskHandle_t rf_task_handle_{nullptr};
  QueueHandle_t rx_queue_handle_{nullptr};       ///< RF task -> main loop: RfPacketInfo
  QueueHandle_t tx_queue_handle_{nullptr};       ///< Main loop -> RF task: RfTaskRequest
  QueueHandle_t tx_done_queue_handle_{nullptr};  ///< RF task -> main loop: TxResult
#endif
};

}  // namespace elero
}  // namespace esphome
