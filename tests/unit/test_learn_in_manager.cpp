#include <gtest/gtest.h>
#include <array>
#include <cstdio>

#include "elero_web/learn_in_request.h"

#include "elero/learn_in_manager.h"
#include "elero/time_provider.h"
#include "elero/elero_protocol.h"

namespace esphome::elero {
namespace {

class FakeHub {
 public:
  bool queue_accepts{true};
  TxClient *client{nullptr};
  uint32_t attempt{0};
  EleroCommand last_cmd{};
  int request_count{0};

  bool request_tx(TxClient *tx_client, const EleroCommand &cmd) {
    ++request_count;
    if (!queue_accepts) {
      return false;
    }
    client = tx_client;
    attempt = client->begin_tx_attempt();
    last_cmd = cmd;
    return true;
  }

  void complete(bool success) {
    ASSERT_NE(client, nullptr);
    TxClient *current = client;
    client = nullptr;
    current->complete_tx_attempt(attempt, success);
  }
};

class LearnInManagerTest : public ::testing::Test {
 protected:
  void SetUp() override {
    set_time_provider(&mock_time_);
    manager_.set_on_paired([](uint32_t, ControlLink, ControlLink) { return true; });
    manager_.set_on_removal_sent([](ControlLink, std::vector<uint32_t> &) { return true; });
  }

  void TearDown() override {
    set_time_provider(nullptr);
  }

  // Fixture source: stanleypa/eleropy at 05058c5, eleroProtocol.generate_msg.
  // Shared remote 010203, receiver 040506, channel 1.
  bool start_web(const char *mode, bool confirm_all = false, uint32_t source = 0x010203) {
    JsonDocument json;
    auto root = json.to<JsonObject>();
    root["type"] = "learn_in_start";
    root["mode"] = mode;
    root["channel"] = 1;
    root["receiver_address"] = "0x040506";
    root["confirm_all_receivers"] = confirm_all;
    LearnInStartRequest request{source, 1};
    return !parse_training_request(root, request) && manager_.start(request);
  }

  static bool no_saved_link(uint32_t, uint32_t, uint8_t) { return false; }
  static bool saved_link(uint32_t receiver, uint32_t src, uint8_t channel) {
    return receiver == 0x040506 && src == 0x010203 && channel == 1;
  }

  // Deliver raw bytes through the decoder, as the hub's dispatch path does.
  void deliver_at(const uint8_t *raw, size_t len, uint32_t rx_ms) {
    auto frame = RfPacketInfo::decode(raw, len);
    ASSERT_TRUE(frame.has_value());
    frame->timestamp_ms = rx_ms;
    manager_.on_receiver_frame(*frame);
  }

  template<size_t N>
  void deliver_at(const std::array<uint8_t, N> &raw, uint32_t rx_ms) {
    deliver_at(raw.data(), raw.size(), rx_ms);
  }

  template<size_t N>
  void deliver(const uint8_t (&raw)[N]) {
    deliver_at(raw, N, mock_time_.millis());
  }

  template<size_t N>
  void deliver(const std::array<uint8_t, N> &raw) {
    deliver_at(raw.data(), raw.size(), mock_time_.millis());
  }

  // Transmit a step identified by fields instead of a pinned hex fixture.
  void transmit_step(uint8_t type, uint8_t command, uint8_t prefix0, uint8_t prefix1, uint8_t counter) {
    for (int i = 0; i < packet::program::PACKETS; ++i) {
      manager_.loop(&hub_);
      ASSERT_NE(hub_.client, nullptr);
      EXPECT_EQ(hub_.last_cmd.type, type);
      EXPECT_EQ(hub_.last_cmd.payload[4], command);
      EXPECT_EQ(hub_.last_cmd.payload[0], prefix0);
      EXPECT_EQ(hub_.last_cmd.payload[1], prefix1);
      EXPECT_EQ(hub_.last_cmd.counter, counter);
      hub_.complete(true);
      if (i + 1 < packet::program::PACKETS) mock_time_.advance(packet::button::INTER_PACKET_MS);
    }
  }

  static std::array<uint8_t, 32> make_d4_reply(uint32_t src, uint32_t fwd) {
    std::array<uint8_t, 32> reply{};
    reply[0] = 29;
    reply[packet::pkt_offset::TYPE] = 0xd4;
    reply[packet::pkt_offset::CHANNEL] = 1;
    packet::write_addr(reply.data() + packet::pkt_offset::SRC_ADDR, src);
    packet::write_addr(reply.data() + packet::pkt_offset::FWD_ADDR, fwd);
    reply[packet::pkt_offset::NUM_DESTS] = 1;
    reply.back() = packet::cc1101_status::CRC_OK_BIT;
    return reply;
  }

  // 0xCA status reply; the receiver uses its own reply channel, not the link channel.
  static std::array<uint8_t, 32> make_status_reply(uint32_t src, uint32_t fwd) {
    std::array<uint8_t, 32> reply{};
    reply[0] = 0x1d;
    reply[packet::pkt_offset::TYPE] = 0xca;
    reply[packet::pkt_offset::CHANNEL] = 2;
    packet::write_addr(reply.data() + packet::pkt_offset::SRC_ADDR, src);
    packet::write_addr(reply.data() + packet::pkt_offset::BWD_ADDR, src);
    packet::write_addr(reply.data() + packet::pkt_offset::FWD_ADDR, fwd);
    reply[packet::pkt_offset::NUM_DESTS] = 1;
    packet::write_addr(reply.data() + packet::pkt_offset::FIRST_DEST, fwd);
    auto *block = reply.data() + packet::pkt_offset::FIRST_DEST + packet::ADDR_SIZE + packet::PREFIX_SIZE;
    block[packet::payload_offset::STATE] = packet::state::STOPPED;
    protocol::msg_encode(block);
    reply[30] = 0x40;
    reply.back() = packet::cc1101_status::CRC_OK_BIT;
    return reply;
  }

  void transmit(const char *expected) {
    for (int i = 0; i < packet::program::PACKETS; ++i) {
      manager_.loop(&hub_);
      ASSERT_NE(hub_.client, nullptr);
      uint8_t bytes[64]{};
      const auto size = packet::build_command_packet(hub_.last_cmd, bytes);
      std::string actual;
      for (size_t pos = 0; pos < size; ++pos) {
        char hex[3];
        snprintf(hex, sizeof(hex), "%02x", bytes[pos]);
        actual += hex;
      }
      EXPECT_EQ(actual, expected);
      hub_.complete(true);
      if (i + 1 < packet::program::PACKETS) mock_time_.advance(packet::button::INTER_PACKET_MS);
    }
  }

  bool start_auto_pair(uint8_t remote_counter = 0) {
    JsonDocument json;
    auto root = json.to<JsonObject>();
    root["type"] = "learn_in_start";
    root["mode"] = "auto_pair";
    root["channel"] = 1;
    root["receiver_address"] = "0x040506";
    root["remote_address"] = "0x0a0b0c";
    root["remote_channel"] = 2;
    if (remote_counter != 0) root["remote_counter"] = remote_counter;
    LearnInStartRequest request{0x010203, 1};
    return !parse_training_request(root, request) && manager_.start(request);
  }

  void start_training(bool after_standby = false) {
    ASSERT_TRUE(start_web("train"));
    transmit(after_standby ? "1d02701000010101020301020301020301010000000383abdf5079afd3cd"
                          : "1d01701000010101020301020301020301010000000354f4aebc6cd5a492");
    mock_time_.advance(2099);
    manager_.loop(&hub_);
    ASSERT_EQ(hub_.client, nullptr);
    mock_time_.advance(1);
    transmit(after_standby ? "1d03f8100001010102030102030102030104050600000000000000000000"
                          : "1d02f8100001010102030102030102030104050600000000000000000000");
    mock_time_.advance(499);
    manager_.loop(&hub_);
    ASSERT_EQ(hub_.client, nullptr);
    mock_time_.advance(1);
    transmit(after_standby ? "1d047810000101010203010203010203010405060401dac895e3facd866f"
                          : "1d037810000101010203010203010203010405060401c3d62f3a498ec3b1");
    EXPECT_EQ(manager_.state(), LearnInState::WATCH_MOVEMENT);
  }

  MockTimeProvider mock_time_;
  LearnInManager manager_;
  FakeHub hub_;
};

TEST_F(LearnInManagerTest, StandbyPairAndRemoveGatewayChannel) {
  ASSERT_TRUE(start_web("open_standby"));
  transmit("1d016a1005010101020301020301020301040506000454f42fbc6cdea4b2");
  EXPECT_EQ(manager_.state(), LearnInState::STANDBY_SENT);
  start_training(true);

  // Synthetic D4 envelope with the same identity fields used by eleropy main.py.
  std::array<uint8_t, 32> reply{};
  reply[0] = 29;
  reply[packet::pkt_offset::TYPE] = 0xd4;
  reply[packet::pkt_offset::CHANNEL] = 1;
  packet::write_addr(reply.data() + packet::pkt_offset::SRC_ADDR, 0x040506);
  packet::write_addr(reply.data() + packet::pkt_offset::FWD_ADDR, 0x010203);
  reply[packet::pkt_offset::NUM_DESTS] = 1;
  reply.back() = packet::cc1101_status::CRC_OK_BIT;
  const auto parsed = packet::parse_packet(reply.data(), reply.size());
  ASSERT_TRUE(parsed.complete_frame);
  ASSERT_EQ(parsed.type, 0xd4);
  deliver(reply);
  ASSERT_EQ(manager_.state(), LearnInState::WATCH_MOVEMENT);
  ASSERT_TRUE(manager_.confirm_down());
  transmit("1d057810000101010203010203010203010405060001aa821504aa7266be");
  ASSERT_TRUE(manager_.confirm_up());
  transmit("1d067810000101010203010203010203010405060001f05d971bd06d7b67");

  // No completion frame arrived, so the manager probes the new link with STOP.
  transmit_step(packet::msg_type::COMMAND, packet::command::STOP, 0, packet::defaults::PAYLOAD_2, 7);
  EXPECT_EQ(manager_.state(), LearnInState::VERIFYING);

  // Wrong fields must not trigger the acknowledgement (decoded-event view).
  {
    auto decoded = RfPacketInfo::decode(reply.data(), reply.size());
    ASSERT_TRUE(decoded.has_value());
    const auto reject_keeps_watch = [&](void (*mutate)(RfPacketInfo &)) {
      RfPacketInfo other = *decoded;
      mutate(other);
      other.timestamp_ms = mock_time_.millis();
      manager_.on_receiver_frame(other);
      EXPECT_EQ(manager_.state(), LearnInState::VERIFYING);
    };
    reject_keeps_watch([](RfPacketInfo &p) { p.type ^= 0x80; });
    reject_keeps_watch([](RfPacketInfo &p) { p.channel ^= 0x80; });
    reject_keeps_watch([](RfPacketInfo &p) { p.src ^= 0x80; });
    reject_keeps_watch([](RfPacketInfo &p) { p.raw[packet::pkt_offset::FWD_ADDR] ^= 0x80; });
    reject_keeps_watch([](RfPacketInfo &p) { p.num_address_dests = 2; });
    reject_keeps_watch([](RfPacketInfo &p) { p.dst_addrs[0] ^= 0x80; });
    reject_keeps_watch([](RfPacketInfo &p) { p.crc_ok = false; });
    // Same identity, channel and destination, but the encrypted block is absent.
    auto short_frame = reply;
    short_frame[0] = 0x1a;
    short_frame[28] = packet::cc1101_status::CRC_OK_BIT;
    deliver_at(short_frame.data(), 29, mock_time_.millis());
    EXPECT_EQ(manager_.state(), LearnInState::VERIFYING);
  }
  deliver(reply);
  deliver(reply);
  transmit("1d0878100001010102030102030102030104050608017cef32288443fcc9");
  EXPECT_EQ(manager_.state(), LearnInState::ACK_SENT);
  EXPECT_FALSE(manager_.is_active());

  // Admission rules are hub-side now: removal needs the multi-receiver
  // confirmation, and standby/removal need a saved link unless allowed.
  LearnInStartRequest check{0x010203, 1};
  check.mode = LearnInMode::REMOVE_LINK;
  check.receiver = 0x040506;
  EXPECT_FALSE(learn_in_request_allowed(check, 0x010203, saved_link));  // unconfirmed
  check.confirm_all_receivers = true;
  EXPECT_TRUE(learn_in_request_allowed(check, 0x010203, saved_link));
  EXPECT_FALSE(learn_in_request_allowed(check, 0x010203, no_saved_link));
  check.allow_unsaved_link = true;
  EXPECT_TRUE(learn_in_request_allowed(check, 0x010203, no_saved_link));

  ASSERT_TRUE(start_web("remove_link", true));
  transmit("1b09451000010101020301020301020301010001693ef77c530419bc");
  EXPECT_EQ(manager_.state(), LearnInState::REMOVAL_SENT);
}

TEST_F(LearnInManagerTest, AutoPairEmulatesRemoteThenTrainsGateway) {
  unsigned acknowledgements = 0;
  manager_.set_on_paired([&](uint32_t receiver, ControlLink link, ControlLink remote) {
    EXPECT_EQ(receiver, 0x040506u);
    EXPECT_EQ(link, ControlLink::from(0x010203, 1));
    EXPECT_EQ(remote, ControlLink::from(0x0a0b0c, 2));
    ++acknowledgements;
    return true;
  });
  ASSERT_TRUE(start_auto_pair());
  EXPECT_EQ(manager_.src_addr(), 0x010203u);
  EXPECT_EQ(manager_.channel(), 1);
  // Standby frame carries the trained transmitter's identity (0x0a0b0c, ch 2).
  // The encrypted block matches the open_standby fixture: the block depends
  // only on the counter (1) and the command (0xE1), not on the addresses.
  transmit("1d016a100501020a0b0c0a0b0c0a0b0c01040506000454f42fbc6cdea4b2");

  EXPECT_EQ(manager_.state(), LearnInState::WAIT_STANDBY);
  mock_time_.advance(1500);
  manager_.loop(&hub_);
  ASSERT_EQ(hub_.client, nullptr);
  deliver(make_status_reply(0x040507, 0x0a0b0c));
  deliver(make_status_reply(0x040506, 0x010203));
  EXPECT_EQ(manager_.state(), LearnInState::WAIT_STANDBY);
  deliver(make_status_reply(0x040506, 0x0a0b0c));
  transmit("1d02701000010101020301020301020301010000000383abdf5079afd3cd");
  mock_time_.advance(2099);
  manager_.loop(&hub_);
  ASSERT_EQ(hub_.client, nullptr);
  mock_time_.advance(1);
  transmit("1d03f8100001010102030102030102030104050600000000000000000000");
  mock_time_.advance(499);
  manager_.loop(&hub_);
  ASSERT_EQ(hub_.client, nullptr);
  mock_time_.advance(1);
  transmit("1d047810000101010203010203010203010405060401dac895e3facd866f");
  EXPECT_EQ(manager_.state(), LearnInState::WATCH_MOVEMENT);

  ASSERT_TRUE(manager_.confirm_down());
  transmit("1d057810000101010203010203010203010405060001aa821504aa7266be");
  ASSERT_TRUE(manager_.confirm_up());
  transmit("1d067810000101010203010203010203010405060001f05d971bd06d7b67");

  // No completion frame arrived, so the manager probes the new link with STOP.
  transmit_step(packet::msg_type::COMMAND, packet::command::STOP, 0, packet::defaults::PAYLOAD_2, 7);
  EXPECT_EQ(manager_.state(), LearnInState::VERIFYING);

  // A completion frame addressed to the emulated transmitter must be ignored.
  auto reply = make_d4_reply(0x040506, 0x0a0b0c);
  deliver(reply);
  EXPECT_EQ(manager_.state(), LearnInState::VERIFYING);

  // Forwarded to the gateway address it triggers the acknowledgement.
  reply = make_d4_reply(0x040506, 0x010203);
  deliver(reply);
  EXPECT_EQ(acknowledgements, 0u);
  transmit("1d0878100001010102030102030102030104050608017cef32288443fcc9");
  manager_.complete_tx_attempt(hub_.attempt, true);  // Duplicate radio result.
  EXPECT_EQ(acknowledgements, 1u);
  EXPECT_EQ(manager_.state(), LearnInState::ACK_SENT);
  EXPECT_FALSE(manager_.is_active());
}

TEST_F(LearnInManagerTest, AutoPairValidatesRemoteFields) {
  JsonDocument json;
  auto root = json.to<JsonObject>();
  root["mode"] = "auto_pair";
  root["channel"] = 1;
  root["receiver_address"] = "0x040506";
  LearnInStartRequest request{0x010203, 1};
  EXPECT_NE(parse_training_request(root, request), nullptr);  // no remote address
  root["remote_address"] = "0x010203";  // the gateway's own address: fine syntax...
  root["remote_channel"] = 2;
  EXPECT_EQ(parse_training_request(root, request), nullptr);
  // ...but the hub's admission rules reject emulating the gateway itself.
  EXPECT_FALSE(learn_in_request_allowed(request, 0x010203, no_saved_link));
  root["remote_address"] = "0x0a0b0c";
  root["remote_channel"] = 0;
  EXPECT_NE(parse_training_request(root, request), nullptr);

  // Hub admission also rejects a foreign source address for pairing modes.
  LearnInStartRequest foreign{0x0a0b0c, 1};
  foreign.mode = LearnInMode::TRAIN;
  foreign.receiver = 0x040506;
  EXPECT_FALSE(learn_in_request_allowed(foreign, 0x010203, no_saved_link));

  // The manager itself rejects a missing trained transmitter identity.
  LearnInStartRequest direct{0x010203, 1};
  direct.mode = LearnInMode::AUTO_PAIR;
  direct.receiver = 0x040506;
  EXPECT_FALSE(manager_.start(direct));
}

TEST_F(LearnInManagerTest, StandbyReplyRequiresSuccessfulSendAndCancelsPendingRepeat) {
  ASSERT_TRUE(start_auto_pair());
  const auto stopped = make_status_reply(0x040506, 0x0a0b0c);
  manager_.loop(&hub_);
  deliver(stopped);
  EXPECT_EQ(manager_.state(), LearnInState::OPENING_STANDBY);
  hub_.complete(true);
  mock_time_.advance(packet::button::INTER_PACKET_MS);
  manager_.loop(&hub_);  // Second copy is in the transmit queue.
  deliver(stopped);
  EXPECT_EQ(manager_.state(), LearnInState::TRAIN_P1);
  hub_.complete(false);
  transmit_step(packet::msg_type::PROGRAM, packet::command::PROGRAM, 0, 3, 2);
  EXPECT_EQ(manager_.state(), LearnInState::TRAIN_P2);
}

TEST_F(LearnInManagerTest, AutoPairRemoteCounterSeed) {
  ASSERT_TRUE(start_auto_pair(7));
  manager_.loop(&hub_);
  ASSERT_NE(hub_.client, nullptr);
  EXPECT_EQ(hub_.last_cmd.counter, 7);
  EXPECT_EQ(hub_.last_cmd.src_addr, 0x0a0b0cu);
  EXPECT_EQ(hub_.last_cmd.channel, 2);
}

TEST_F(LearnInManagerTest, RemoveLinkAdmissionRulesLiveAtTheHub) {
  JsonDocument json;
  auto root = json.to<JsonObject>();
  root["mode"] = "remove_link";
  root["channel"] = 1;
  root["receiver_address"] = "0x040506";
  LearnInStartRequest request{0x010203, 1};
  // The web adapter now only parses syntax; admission is the hub's decision.
  EXPECT_EQ(parse_training_request(root, request), nullptr);
  EXPECT_EQ(request.mode, LearnInMode::REMOVE_LINK);
  EXPECT_FALSE(request.confirm_all_receivers);
  root["confirm_all_receivers"] = true;
  root["allow_unsaved_link"] = true;
  EXPECT_EQ(parse_training_request(root, request), nullptr);
  EXPECT_TRUE(request.confirm_all_receivers);
  EXPECT_TRUE(request.allow_unsaved_link);
  EXPECT_TRUE(learn_in_request_allowed(request, 0x010203, no_saved_link));
}

TEST_F(LearnInManagerTest, ShortPhaseAckDoesNotDisturbTraining) {
  ASSERT_TRUE(start_web("train"));
  transmit("1d01701000010101020301020301020301010000000354f4aebc6cd5a492");  // P1
  EXPECT_EQ(manager_.state(), LearnInState::TRAIN_P2);
  // Short phase ack (captured shape, src adjusted to our receiver) arrives before P2.
  const uint8_t ack[] = {0x1a, 0x03, 0xd4, 0x10, 0x00, 0x01, 0x00, 0x04, 0x05, 0x06,
                         0x04, 0x05, 0x06, 0x04, 0x05, 0x06, 0x01, 0x81, 0xa1, 0x02,
                         0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x41, 0x80};
  deliver(ack);
  EXPECT_EQ(manager_.state(), LearnInState::TRAIN_P2);
  mock_time_.advance(2100);
  transmit("1d02f8100001010102030102030102030104050600000000000000000000");  // P2 on schedule
  EXPECT_EQ(manager_.state(), LearnInState::TRAIN_P3);
}

// ─── Review findings (PR #121 hub review) ────────────────────────────────────

TEST_F(LearnInManagerTest, QueuedWorkCarriesSessionDeadline) {
  // The manager exposes the deadline as request data; the transport enforces
  // it (rf_transport drops expired requests without transmitting).
  LearnInStartRequest req{};
  req.src_addr = 0x010203;
  req.channel = 1;
  req.receiver = 0x040506;
  req.mode = LearnInMode::REMOVE_LINK;
  req.session_timeout_ms = 5000;
  ASSERT_TRUE(manager_.start(req));
  uint32_t deadline = 0;
  EXPECT_TRUE(manager_.tx_deadline(deadline));
  EXPECT_EQ(deadline, 5000u);
  manager_.loop(&hub_);
  ASSERT_NE(hub_.client, nullptr);
  transmit_step(packet::msg_type::BUTTON_GROUP, 0x92, 0, 1, 1);
  EXPECT_EQ(manager_.state(), LearnInState::REMOVAL_SENT);
  EXPECT_FALSE(manager_.tx_deadline(deadline));  // terminal state disarms
}

TEST_F(LearnInManagerTest, MissingCompletionFrameTimesOutWithoutSaving) {
  manager_.set_on_paired([](uint32_t, ControlLink, ControlLink) {
    ADD_FAILURE() << "Unexpected link save";
    return false;
  });
  LearnInStartRequest req{};
  req.src_addr = 0x010203;
  req.channel = 1;
  req.receiver = 0x040506;
  req.mode = LearnInMode::TRAIN;
  ASSERT_TRUE(manager_.start(req));
  transmit_step(0x70, 0x80, 0, 3, 1);  // P1
  mock_time_.advance(2100);
  transmit_step(0xf8, 0, 0, 0, 2);     // P2
  mock_time_.advance(500);
  transmit_step(0x78, 0, 4, 1, 3);     // P3
  EXPECT_EQ(manager_.state(), LearnInState::WATCH_MOVEMENT);

  // A status reply before any probe is ignored.
  deliver(make_status_reply(0x040506, 0x010203));
  EXPECT_EQ(manager_.state(), LearnInState::WATCH_MOVEMENT);

  ASSERT_TRUE(manager_.confirm_down());
  transmit_step(0x78, 0x40, 0, 1, 4);
  ASSERT_TRUE(manager_.confirm_up());
  transmit_step(0x78, 0x20, 0, 1, 5);

  // Both directions confirmed without a D4: the manager probes with STOP.
  transmit_step(packet::msg_type::COMMAND, packet::command::STOP, 0, packet::defaults::PAYLOAD_2, 6);
  EXPECT_EQ(manager_.state(), LearnInState::VERIFYING);

  // A reply addressed to somebody else does not complete the session.
  deliver(make_status_reply(0x040506, 0x040506));
  EXPECT_EQ(manager_.state(), LearnInState::VERIFYING);

  // Even a status from the requested receiver cannot identify the learned channel.
  deliver(make_status_reply(0x040506, 0x010203));
  EXPECT_EQ(manager_.state(), LearnInState::VERIFYING);
  mock_time_.advance(req.session_timeout_ms);
  manager_.loop(&hub_);
  EXPECT_EQ(manager_.state(), LearnInState::TIMED_OUT);
}

TEST_F(LearnInManagerTest, StorageFailureAfterAcknowledgementReportsReceiver) {
  start_training();
  ASSERT_TRUE(manager_.confirm_down());
  transmit_step(0x78, 0x40, 0, 1, 4);
  ASSERT_TRUE(manager_.confirm_up());
  transmit_step(0x78, 0x20, 0, 1, 5);
  transmit_step(packet::msg_type::COMMAND, packet::command::STOP, 0, packet::defaults::PAYLOAD_2, 6);

  manager_.set_on_paired([](uint32_t, ControlLink, ControlLink) { return false; });
  deliver(make_d4_reply(0x040506, 0x010203));
  transmit_step(0x78, 0, 8, 1, 7);

  EXPECT_EQ(manager_.state(), LearnInState::STORAGE_ERROR);
  EXPECT_EQ(manager_.unsaved_receivers(), std::vector<uint32_t>{0x040506});
}

TEST_F(LearnInManagerTest, CompletionLatchedDuringProbing) {
  LearnInStartRequest req{};
  req.src_addr = 0x010203;
  req.channel = 1;
  req.receiver = 0x040506;
  req.mode = LearnInMode::TRAIN;
  ASSERT_TRUE(manager_.start(req));
  transmit_step(0x70, 0x80, 0, 3, 1);
  mock_time_.advance(2100);
  transmit_step(0xf8, 0, 0, 0, 2);
  mock_time_.advance(500);
  transmit_step(0x78, 0, 4, 1, 3);
  ASSERT_TRUE(manager_.confirm_down());
  transmit_step(0x78, 0x40, 0, 1, 4);
  ASSERT_TRUE(manager_.confirm_up());
  transmit_step(0x78, 0x20, 0, 1, 5);

  // Probe starts; the completion D4 arrives while the probe is transmitting.
  EXPECT_EQ(manager_.state(), LearnInState::PROBING);
  manager_.loop(&hub_);
  hub_.complete(true);  // probe packet 1
  deliver(make_d4_reply(0x040506, 0x010203));
  EXPECT_EQ(manager_.state(), LearnInState::PROBING);  // latched, not immediate
  mock_time_.advance(packet::button::INTER_PACKET_MS);
  manager_.loop(&hub_);
  hub_.complete(true);  // probe packet 2
  mock_time_.advance(packet::button::INTER_PACKET_MS);
  manager_.loop(&hub_);
  hub_.complete(true);  // probe packet 3 -> acknowledge the latched completion
  transmit_step(0x78, 0x00, 8, 1, 7);
  EXPECT_EQ(manager_.state(), LearnInState::ACK_SENT);
}

TEST_F(LearnInManagerTest, RedundantDirectionPressDoesNotDiscardCompletion) {
  LearnInStartRequest req{};
  req.src_addr = 0x010203;
  req.channel = 1;
  req.receiver = 0x040506;
  req.mode = LearnInMode::TRAIN;
  ASSERT_TRUE(manager_.start(req));
  transmit_step(0x70, 0x80, 0, 3, 1);
  mock_time_.advance(2100);
  transmit_step(0xf8, 0, 0, 0, 2);
  mock_time_.advance(500);
  transmit_step(0x78, 0, 4, 1, 3);
  ASSERT_TRUE(manager_.confirm_down());
  transmit_step(0x78, 0x40, 0, 1, 4);
  ASSERT_TRUE(manager_.confirm_up());
  transmit_step(0x78, 0x20, 0, 1, 5);
  transmit_step(packet::msg_type::COMMAND, packet::command::STOP, 0, packet::defaults::PAYLOAD_2, 6);
  EXPECT_EQ(manager_.state(), LearnInState::VERIFYING);

  // Redundant press while the radio queue is full: the step waits for space.
  hub_.queue_accepts = false;
  ASSERT_TRUE(manager_.confirm_up());
  manager_.loop(&hub_);
  // The completion arrives before the redundant step has transmitted anything.
  // Both directions are already confirmed, so it must not be discarded.
  deliver(make_d4_reply(0x040506, 0x010203));
  hub_.queue_accepts = true;
  transmit_step(0x78, 0x20, 0, 1, 7);  // redundant UP finally goes out
  transmit_step(0x78, 0x00, 8, 1, 8);  // ... and the completion is acknowledged
  EXPECT_EQ(manager_.state(), LearnInState::ACK_SENT);
}

TEST_F(LearnInManagerTest, CompletionBeforeSecondDirectionTransmitsIsIgnored) {
  LearnInStartRequest req{};
  req.src_addr = 0x010203;
  req.channel = 1;
  req.receiver = 0x040506;
  req.mode = LearnInMode::TRAIN;
  ASSERT_TRUE(manager_.start(req));
  transmit_step(0x70, 0x80, 0, 3, 1);
  mock_time_.advance(2100);
  transmit_step(0xf8, 0, 0, 0, 2);
  mock_time_.advance(500);
  transmit_step(0x78, 0, 4, 1, 3);
  ASSERT_TRUE(manager_.confirm_down());
  transmit_step(0x78, 0x40, 0, 1, 4);

  // A D4 arriving before the second direction's first transmission cannot be
  // the completion of both directions: it must stay ignored.
  hub_.queue_accepts = false;
  ASSERT_TRUE(manager_.confirm_up());
  manager_.loop(&hub_);
  deliver(make_d4_reply(0x040506, 0x010203));
  hub_.queue_accepts = true;
  transmit_step(0x78, 0x20, 0, 1, 5);
  // Not latched: the session probes instead of acknowledging.
  EXPECT_EQ(manager_.state(), LearnInState::PROBING);
}

TEST_F(LearnInManagerTest, HubOwnsTrainingRepeatCountForWebAndDirectRequests) {
  for (bool use_web : {false, true}) {
    LearnInStartRequest request{0x010203, 1, 1};
    request.mode = LearnInMode::TRAIN;
    request.receiver = 0x040506;
    if (use_web) {
      JsonDocument json;
      ASSERT_FALSE(deserializeJson(json, R"({"mode":"train","receiver_address":"0x040506","channel":1,"packets":1})"));
      ASSERT_EQ(parse_training_request(json.as<JsonObject>(), request), nullptr);
      EXPECT_EQ(request.packets, 1);  // Wire input reaches the hub unchanged.
    }
    ASSERT_TRUE(manager_.start(request));
    for (int i = 0; i < packet::program::PACKETS; ++i) {
      ASSERT_EQ(manager_.state(), LearnInState::TRAIN_P1);
      manager_.loop(&hub_);
      hub_.complete(true);
      mock_time_.advance(packet::button::INTER_PACKET_MS);
    }
    EXPECT_EQ(manager_.state(), LearnInState::TRAIN_P2);
    manager_.cancel();
  }
}

TEST_F(LearnInManagerTest, QueuedDirectionWithNoSuccessfulCopiesCannotConfirmLink) {
  start_training();
  ASSERT_TRUE(manager_.confirm_down());
  transmit_step(0x78, 0x40, 0, 1, 4);
  ASSERT_TRUE(manager_.confirm_up());
  manager_.loop(&hub_);
  deliver(make_d4_reply(0x040506, 0x010203));
  for (int i = 0; i <= packet::limits::SEND_RETRIES; ++i) {
    ASSERT_NE(hub_.client, nullptr);
    hub_.complete(false);
    mock_time_.advance(packet::timing::MAX_BACKOFF_MS);
    manager_.loop(&hub_);
  }
  EXPECT_EQ(manager_.state(), LearnInState::FAILED);
  EXPECT_EQ(hub_.client, nullptr);
}

TEST_F(LearnInManagerTest, FailedRedundantRepeatStillAcknowledges) {
  LearnInStartRequest req{};
  req.src_addr = 0x010203;
  req.channel = 1;
  req.receiver = 0x040506;
  req.mode = LearnInMode::TRAIN;
  ASSERT_TRUE(manager_.start(req));
  transmit_step(0x70, 0x80, 0, 3, 1);
  mock_time_.advance(2100);
  transmit_step(0xf8, 0, 0, 0, 2);
  mock_time_.advance(500);
  transmit_step(0x78, 0, 4, 1, 3);
  ASSERT_TRUE(manager_.confirm_down());
  transmit_step(0x78, 0x40, 0, 1, 4);

  ASSERT_TRUE(manager_.confirm_up());
  manager_.loop(&hub_);
  hub_.complete(true);  // first UP copy went out
  // The receiver completes; the remaining UP copies are redundant.
  deliver(make_d4_reply(0x040506, 0x010203));
  mock_time_.advance(packet::button::INTER_PACKET_MS);
  manager_.loop(&hub_);
  for (int i = 0; i <= packet::limits::SEND_RETRIES; ++i) {
    hub_.complete(false);
    mock_time_.advance(packet::timing::MAX_BACKOFF_MS);
    manager_.loop(&hub_);
  }
  // Retry exhaustion on the redundant copies must not suppress the ack.
  transmit_step(0x78, 0x00, 8, 1, 6);
  EXPECT_EQ(manager_.state(), LearnInState::ACK_SENT);
}

TEST_F(LearnInManagerTest, DeadlineStaysArmedAcrossWaitStates) {
  LearnInStartRequest req{};
  req.src_addr = 0x010203;
  req.channel = 1;
  req.receiver = 0x040506;
  req.mode = LearnInMode::TRAIN;
  req.session_timeout_ms = 5000;
  ASSERT_TRUE(manager_.start(req));
  transmit_step(0x70, 0x80, 0, 3, 1);
  mock_time_.advance(2100);
  transmit_step(0xf8, 0, 0, 0, 2);
  mock_time_.advance(500);
  transmit_step(0x78, 0, 4, 1, 3);
  EXPECT_EQ(manager_.state(), LearnInState::WATCH_MOVEMENT);

  // Intermediate wait states keep the deadline armed for queued work.
  uint32_t deadline = 0;
  EXPECT_TRUE(manager_.tx_deadline(deadline));
  EXPECT_EQ(deadline, 5000u);
  mock_time_.current_time = 4900;  // just before the 5 s deadline
  ASSERT_TRUE(manager_.confirm_up());
  manager_.loop(&hub_);
  ASSERT_NE(hub_.client, nullptr);
  EXPECT_EQ(deadline, 5000u);
  mock_time_.current_time = 5001;  // past the deadline while queued
  hub_.complete(false);
  manager_.loop(&hub_);
  EXPECT_EQ(manager_.state(), LearnInState::TIMED_OUT);
}

TEST_F(LearnInManagerTest, RolloverDeadlineIsCarriedWrapped) {
  mock_time_.current_time = UINT32_MAX - 3000;
  LearnInStartRequest req{};
  req.src_addr = 0x010203;
  req.channel = 1;
  req.receiver = 0x040506;
  req.mode = LearnInMode::REMOVE_LINK;
  req.session_timeout_ms = 5000;  // deadline wraps past UINT32_MAX to 1999
  ASSERT_TRUE(manager_.start(req));
  // The wrapped value is carried as data; the transport compares wrap-safely.
  uint32_t deadline = 0;
  EXPECT_TRUE(manager_.tx_deadline(deadline));
  EXPECT_EQ(deadline, 1999u);
}

TEST_F(LearnInManagerTest, AckRetryExhaustionEndsSession) {
  manager_.set_on_paired([](uint32_t, ControlLink, ControlLink) { ADD_FAILURE() << "Failed ACK saved a link"; return false; });
  LearnInStartRequest req{};
  req.src_addr = 0x010203;
  req.channel = 1;
  req.receiver = 0x040506;
  req.mode = LearnInMode::TRAIN;
  ASSERT_TRUE(manager_.start(req));
  transmit_step(0x70, 0x80, 0, 3, 1);
  mock_time_.advance(2100);
  transmit_step(0xf8, 0, 0, 0, 2);
  mock_time_.advance(500);
  transmit_step(0x78, 0, 4, 1, 3);
  ASSERT_TRUE(manager_.confirm_down());
  transmit_step(0x78, 0x40, 0, 1, 4);
  ASSERT_TRUE(manager_.confirm_up());
  transmit_step(0x78, 0x20, 0, 1, 5);
  // Completion latched during the probe -> acknowledgement begins.
  EXPECT_EQ(manager_.state(), LearnInState::PROBING);
  manager_.loop(&hub_);
  hub_.complete(true);
  deliver(make_d4_reply(0x040506, 0x010203));
  mock_time_.advance(packet::button::INTER_PACKET_MS);
  manager_.loop(&hub_);
  hub_.complete(true);
  mock_time_.advance(packet::button::INTER_PACKET_MS);
  manager_.loop(&hub_);
  hub_.complete(true);
  EXPECT_EQ(manager_.state(), LearnInState::ACKNOWLEDGING);

  // The radio rejects every ack copy: the session must fail, not restart.
  const int requests_before = hub_.request_count;
  manager_.loop(&hub_);
  for (int i = 0; i <= packet::limits::SEND_RETRIES; ++i) {
    hub_.complete(false);
    mock_time_.advance(packet::timing::MAX_BACKOFF_MS);
    manager_.loop(&hub_);
  }
  EXPECT_EQ(manager_.state(), LearnInState::FAILED);
  manager_.loop(&hub_);
  EXPECT_EQ(hub_.request_count, requests_before + 1 + packet::limits::SEND_RETRIES);
}

TEST_F(LearnInManagerTest, ReplyAfterSessionDeadlineIsRejected) {
  LearnInStartRequest req{};
  req.src_addr = 0x010203;
  req.channel = 1;
  req.receiver = 0x040506;
  req.mode = LearnInMode::TRAIN;
  req.session_timeout_ms = 5000;
  ASSERT_TRUE(manager_.start(req));
  transmit_step(0x70, 0x80, 0, 3, 1);
  mock_time_.advance(2100);
  transmit_step(0xf8, 0, 0, 0, 2);
  mock_time_.advance(500);
  transmit_step(0x78, 0, 4, 1, 3);
  ASSERT_TRUE(manager_.confirm_down());
  transmit_step(0x78, 0x40, 0, 1, 4);
  ASSERT_TRUE(manager_.confirm_up());
  transmit_step(0x78, 0x20, 0, 1, 5);
  transmit_step(packet::msg_type::COMMAND, packet::command::STOP, 0, packet::defaults::PAYLOAD_2, 6);
  EXPECT_EQ(manager_.state(), LearnInState::VERIFYING);
  // Received after the 5 s session deadline, processed before the next timer check.
  deliver_at(make_d4_reply(0x040506, 0x010203), 5001);
  EXPECT_EQ(manager_.state(), LearnInState::VERIFYING);
}

TEST_F(LearnInManagerTest, RemovalSentCallbackFiresWithForgottenLink) {
  ControlLink forgotten;
  bool fired = false;
  manager_.set_on_removal_sent([&](ControlLink l, std::vector<uint32_t> &) { fired = true; forgotten = l; return true; });
  LearnInStartRequest req{};
  req.src_addr = 0x010203;
  req.channel = 1;
  req.receiver = 0x040506;
  req.mode = LearnInMode::REMOVE_LINK;
  ASSERT_TRUE(manager_.start(req));
  transmit_step(packet::msg_type::BUTTON_GROUP, 0x92, 0, 1, 1);
  EXPECT_EQ(manager_.state(), LearnInState::REMOVAL_SENT);
  EXPECT_TRUE(fired);
  EXPECT_EQ(forgotten, ControlLink::from(0x010203, 1));
}

TEST_F(LearnInManagerTest, CancelKeepsTerminalResult) {
  ASSERT_TRUE(start_web("remove_link", true));
  transmit_step(packet::msg_type::BUTTON_GROUP, 0x92, 0, 1, 1);
  EXPECT_EQ(manager_.state(), LearnInState::REMOVAL_SENT);
  manager_.cancel();
  EXPECT_EQ(manager_.state(), LearnInState::REMOVAL_SENT);  // late cancel is a no-op
}

TEST_F(LearnInManagerTest, MissingReplyTimesOutAndCancelStopsScheduledTraining) {
  start_training();
  mock_time_.advance(300000);
  manager_.loop(&hub_);
  EXPECT_EQ(manager_.state(), LearnInState::TIMED_OUT);
  ASSERT_TRUE(start_web("train"));
  manager_.loop(&hub_);
  ASSERT_NE(hub_.client, nullptr);
  manager_.cancel();
  hub_.complete(true);
  mock_time_.advance(3000);
  manager_.loop(&hub_);
  EXPECT_EQ(hub_.client, nullptr);
  EXPECT_EQ(manager_.state(), LearnInState::CANCELLED);
}

TEST_F(LearnInManagerTest, RejectsInvalidStartRequest) {
  LearnInStartRequest req{};
  EXPECT_FALSE(manager_.start(req));
  EXPECT_EQ(manager_.state(), LearnInState::IDLE);
}

TEST_F(LearnInManagerTest, StartDuringRegistryLoopUsesCurrentClock) {
  manager_.loop(&hub_);  // Idle at the start of the main loop.
  mock_time_.advance(1);
  ASSERT_TRUE(manager_.start({0x17A753, 5, 1}));  // Web request during registry processing.
  manager_.loop(&hub_);
  EXPECT_EQ(hub_.request_count, 1);
  EXPECT_EQ(manager_.state(), LearnInState::PROGRAMMING);
}

TEST_F(LearnInManagerTest, SessionTimeoutAtClockWrap) {
  mock_time_.current_time = UINT32_MAX - 99;
  LearnInStartRequest req{};
  req.src_addr = 1;
  req.channel = 1;
  req.session_timeout_ms = 100;
  ASSERT_TRUE(manager_.start(req));
  manager_.loop(&hub_);
  ASSERT_EQ(hub_.request_count, 1);
  mock_time_.advance(100);
  manager_.loop(&hub_);
  EXPECT_EQ(manager_.state(), LearnInState::TIMED_OUT);
}

TEST_F(LearnInManagerTest, FullLearnInFlowCompletes) {
  mock_time_.advance(25u * 86400000u);
  LearnInStartRequest req{};
  req.src_addr = 0x17A753;
  req.channel = 5;

  ASSERT_TRUE(manager_.start(req));
  EXPECT_EQ(manager_.state(), LearnInState::PROGRAMMING);

  for (int i = 0; i < packet::program::PACKETS; ++i) {
    manager_.loop(&hub_);
    ASSERT_EQ(hub_.last_cmd.type, packet::msg_type::PROGRAM);
    ASSERT_EQ(hub_.last_cmd.type2, packet::program::TYPE2);
    ASSERT_EQ(hub_.last_cmd.hop, packet::program::HOP);
    ASSERT_EQ(hub_.last_cmd.payload[4], packet::command::PROGRAM);
    hub_.complete(true);
    mock_time_.advance(packet::button::INTER_PACKET_MS);
  }
  EXPECT_EQ(manager_.state(), LearnInState::WAIT_UP);

  ASSERT_TRUE(manager_.confirm_up());
  for (int i = 0; i < packet::button::PACKETS; ++i) {
    manager_.loop(&hub_);
    ASSERT_EQ(hub_.last_cmd.type, packet::msg_type::BUTTON);
    ASSERT_EQ(hub_.last_cmd.type2, packet::button::TYPE2);
    ASSERT_EQ(hub_.last_cmd.hop, packet::button::HOP);
    ASSERT_EQ(hub_.last_cmd.payload[4], packet::command::UP);
    hub_.complete(true);
    mock_time_.advance(packet::button::INTER_PACKET_MS);
  }
  EXPECT_EQ(manager_.state(), LearnInState::WAIT_DOWN);

  ASSERT_TRUE(manager_.confirm_down());
  for (int i = 0; i < packet::button::PACKETS; ++i) {
    manager_.loop(&hub_);
    ASSERT_EQ(hub_.last_cmd.type, packet::msg_type::BUTTON);
    ASSERT_EQ(hub_.last_cmd.type2, packet::button::TYPE2);
    ASSERT_EQ(hub_.last_cmd.hop, packet::button::HOP);
    ASSERT_EQ(hub_.last_cmd.payload[4], packet::command::DOWN);
    hub_.complete(true);
    mock_time_.advance(packet::button::INTER_PACKET_MS);
  }
  EXPECT_EQ(manager_.state(), LearnInState::COMPLETE);
  // A status received after DOWN cannot identify the programmed link.
  deliver(make_status_reply(0x112233, 0x17A753));
  EXPECT_EQ(manager_.state(), LearnInState::COMPLETE);
  EXPECT_EQ(manager_.receiver(), 0u);
}

TEST_F(LearnInManagerTest, PowerCycleCompletesWithoutAReceiverOrAnotherCommand) {
  ASSERT_TRUE(manager_.start({0x17A753, 5}));
  transmit_step(packet::msg_type::PROGRAM, packet::command::PROGRAM, 0, packet::button::SINGLE_PAYLOAD_2, 1);
  ASSERT_TRUE(manager_.confirm_up());
  transmit_step(packet::msg_type::BUTTON, packet::command::UP, 0, packet::button::SINGLE_PAYLOAD_2, 2);
  ASSERT_TRUE(manager_.confirm_down());
  transmit_step(packet::msg_type::BUTTON, packet::command::DOWN, 0, packet::button::SINGLE_PAYLOAD_2, 3);
  EXPECT_EQ(manager_.state(), LearnInState::COMPLETE);
  mock_time_.advance(300000);
  manager_.loop(&hub_);
  EXPECT_EQ(manager_.state(), LearnInState::COMPLETE);
  EXPECT_EQ(manager_.receiver(), 0u);
  EXPECT_EQ(hub_.client, nullptr);
}

TEST_F(LearnInManagerTest, PowerCycleIgnoresOrdinaryStatus) {
  ASSERT_TRUE(manager_.start({0x17A753, 5}));
  manager_.loop(&hub_);
  hub_.complete(true);
  deliver(make_status_reply(0x112233, 0x17A753));
  EXPECT_EQ(manager_.state(), LearnInState::PROGRAMMING);
  EXPECT_EQ(manager_.receiver(), 0u);
}

TEST_F(LearnInManagerTest, ConfirmOrderIsEnforced) {
  LearnInStartRequest req{};
  req.src_addr = 0x17A753;
  req.channel = 5;

  ASSERT_TRUE(manager_.start(req));
  EXPECT_FALSE(manager_.confirm_down());
  EXPECT_FALSE(manager_.confirm_up());
}

TEST_F(LearnInManagerTest, RetriesAndFailsAfterMaxRetries) {
  LearnInStartRequest req{};
  req.src_addr = 0x17A753;
  req.channel = 5;

  ASSERT_TRUE(manager_.start(req));

  manager_.loop(&hub_);
  for (int i = 0; i <= packet::limits::SEND_RETRIES; ++i) {
    hub_.complete(false);
    mock_time_.advance(packet::timing::MAX_BACKOFF_MS);
    manager_.loop(&hub_);
  }

  EXPECT_EQ(manager_.state(), LearnInState::FAILED);
}

TEST_F(LearnInManagerTest, TimesOutSession) {
  LearnInStartRequest req{};
  req.src_addr = 0x17A753;
  req.channel = 5;
  req.session_timeout_ms = 100;

  ASSERT_TRUE(manager_.start(req));
  mock_time_.advance(101);
  manager_.loop(&hub_);

  EXPECT_EQ(manager_.state(), LearnInState::TIMED_OUT);
}


TEST_F(LearnInManagerTest, LateCompletionCannotCompleteRetriedStep) {
  ASSERT_TRUE(manager_.start({0x17A753, 5, 1}));
  manager_.loop(&hub_);
  const auto old_attempt = hub_.attempt;
  mock_time_.advance(5000);
  hub_.complete(false);
  manager_.loop(&hub_);
  mock_time_.advance(20);
  manager_.loop(&hub_);
  ASSERT_EQ(hub_.request_count, 2);
  manager_.complete_tx_attempt(old_attempt, true);
  EXPECT_EQ(manager_.state(), LearnInState::PROGRAMMING);
  hub_.complete(true);
  EXPECT_EQ(manager_.state(), LearnInState::WAIT_UP);
}

TEST_F(LearnInManagerTest, CancelledSessionCompletionCannotCompleteNewSession) {
  ASSERT_TRUE(manager_.start({0x17A753, 5, 1}));
  manager_.loop(&hub_);
  const auto old_attempt = hub_.attempt;
  manager_.cancel();
  ASSERT_TRUE(manager_.start({0x17A753, 5, 1}));
  manager_.loop(&hub_);
  manager_.complete_tx_attempt(old_attempt, true);
  EXPECT_EQ(manager_.state(), LearnInState::PROGRAMMING);
  hub_.complete(true);
  EXPECT_EQ(manager_.state(), LearnInState::WAIT_UP);
}

TEST_F(LearnInManagerTest, BusyUntilAcceptedPacketCompletes) {
  ASSERT_TRUE(manager_.start({0x17A753, 5, 1}));
  hub_.queue_accepts = false;
  manager_.loop(&hub_);
  EXPECT_TRUE(manager_.is_busy());
  EXPECT_EQ(hub_.client, nullptr);
  EXPECT_FALSE(manager_.confirm_up());

  hub_.queue_accepts = true;
  manager_.loop(&hub_);
  EXPECT_TRUE(manager_.is_busy());
  hub_.complete(true);
  EXPECT_FALSE(manager_.is_busy());
  EXPECT_TRUE(manager_.is_active());
  EXPECT_EQ(manager_.state(), LearnInState::WAIT_UP);
  EXPECT_FALSE(manager_.start({0x17A753, 5, 1}));
}

TEST_F(LearnInManagerTest, FinalRemovalTransmissionKeepsItsResultAcrossDeadline) {
  LearnInStartRequest request{.src_addr = 1, .channel = 3, .session_timeout_ms = 100,
                              .mode = LearnInMode::REMOVE_LINK, .receiver = 2};
  ASSERT_TRUE(manager_.start(request));
  for (int i = 1; i < packet::program::PACKETS; ++i) {
    manager_.loop(&hub_);
    hub_.complete(true);
    mock_time_.advance(packet::button::INTER_PACKET_MS);
  }
  manager_.loop(&hub_);
  ASSERT_TRUE(manager_.claim_tx_attempt(hub_.attempt));
  mock_time_.advance(100);
  manager_.loop(&hub_);
  hub_.complete(true);
  EXPECT_EQ(manager_.state(), LearnInState::REMOVAL_SENT);
}

TEST_F(LearnInManagerTest, TimeoutDiscardsQueuedStep) {
  ASSERT_TRUE(manager_.start({0x17A753, 5, 1, 100}));
  manager_.loop(&hub_);
  mock_time_.advance(100);
  manager_.loop(&hub_);
  hub_.complete(true);
  EXPECT_FALSE(manager_.is_busy());
  EXPECT_FALSE(manager_.is_active());
  EXPECT_EQ(manager_.state(), LearnInState::TIMED_OUT);
}

TEST_F(LearnInManagerTest, LongQueueWaitDoesNotRetryProgrammingStep) {
  ASSERT_TRUE(manager_.start({0x17A753, 5, 1}));
  manager_.loop(&hub_);
  mock_time_.advance(10000);
  manager_.loop(&hub_);
  EXPECT_EQ(hub_.request_count, 1);
  hub_.complete(true);
  EXPECT_EQ(manager_.state(), LearnInState::WAIT_UP);
}

}  // namespace
}  // namespace esphome::elero
