#pragma once

#include <span>
#include "elero_packet.h"
#include "cc1101.h"
#include "esphome/core/component.h"

namespace esphome::elero {

/// Decoded RF packet event. The packet decoder (elero_packet.cpp) is the only
/// component that interprets the wire format; consumers use these validated
/// fields and decoder-supplied byte offsets instead of re-reading raw bytes.
struct RfPacketInfo {
  static optional<RfPacketInfo> decode(const uint8_t *buf, size_t size);

  uint32_t timestamp_ms;
  int64_t decoded_at_us{0};  ///< esp_timer_get_time() when decode completed (us, for latency tracking)
  uint32_t src;           ///< Source address (remote for commands, blind for status)
  uint32_t dst;           ///< Destination address (blind for commands, remote for status)
  bool raw_only{false};
  uint8_t destination_bytes{0};  ///< Wire width of the validated list, including P1 selector padding.
  uint8_t num_address_dests{0};
  uint8_t selector_count{0};  ///< Validated selector list length (selector envelopes only)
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
  bool encrypted_block{true};  ///< False for the short 0xD4 phase ack (no block on the wire)
  uint8_t payload[packet::COMMAND_BLOCK_SIZE];
  uint8_t prefix_offset{0};    ///< In raw: start of the 2-byte prefix (only with encrypted_block)
  uint8_t tail_offset{0};      ///< In raw: start of the trailing bytes
  uint8_t trailing_length{0};  ///< In raw, immediately before the two radio status bytes.
  uint8_t raw_len;
  uint8_t raw[CC1101_FIFO_LENGTH];

  std::span<const uint8_t> selectors() const { return {raw + packet::pkt_offset::FIRST_DEST, selector_count}; }
  uint32_t backward_address() const { return packet::extract_addr(raw + packet::pkt_offset::BWD_ADDR); }
  uint32_t forward_address() const { return packet::extract_addr(raw + packet::pkt_offset::FWD_ADDR); }

  /// Valid after successful layout decoding.
  const uint8_t *encoded_block() const {
    return raw + packet::pkt_offset::FIRST_DEST + destination_bytes + packet::PREFIX_SIZE;
  }
};

}  // namespace esphome::elero
