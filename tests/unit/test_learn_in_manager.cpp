#include <gtest/gtest.h>
#include <iomanip>
#include <sstream>

#include "elero/learn_in_manager.h"
#include "elero/time_provider.h"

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
  }

  void TearDown() override {
    set_time_provider(nullptr);
  }

  void transmit_pairing_step(const char *expected_frame = nullptr) {
    for (int i = 0; i < 3; ++i) {
      manager_.loop(&hub_);
      ASSERT_NE(hub_.client, nullptr);
      if (expected_frame != nullptr) {
        uint8_t bytes[packet::FIFO_LENGTH]{};
        const auto count = packet::build_command_packet(hub_.last_cmd, bytes);
        std::ostringstream frame;
        frame << std::hex << std::setfill('0');
        for (size_t j = 0; j < count; ++j) {
          frame << std::setw(2) << static_cast<int>(bytes[j]);
        }
        EXPECT_EQ(frame.str(), expected_frame);
      }
      hub_.complete(true);
      // The next phase delay starts at the last successful packet.
      if (i < 2) mock_time_.advance(10);
    }
  }

  void start_and_send_pairing_phases() {
    ASSERT_TRUE(manager_.start_gateway_pairing(0x040506, 0x010203, 1));
    transmit_pairing_step("1d01701000010101020301020301020301010000000354f4aebc6cd5a492");
    EXPECT_EQ(manager_.state(), LearnInState::PAIR_P2);
    mock_time_.advance(2099);
    manager_.loop(&hub_);
    EXPECT_EQ(hub_.client, nullptr);
    mock_time_.advance(1);
    transmit_pairing_step("1d02f8100001010102030102030102030104050600000000000000000000");
    EXPECT_EQ(manager_.state(), LearnInState::PAIR_P3);
    mock_time_.advance(499);
    manager_.loop(&hub_);
    EXPECT_EQ(hub_.client, nullptr);
    mock_time_.advance(1);
    transmit_pairing_step("1d037810000101010203010203010203010405060401c3d62f3a498ec3b1");
    EXPECT_EQ(manager_.state(), LearnInState::PAIR_WAIT_DIRECTION);
  }

  MockTimeProvider mock_time_;
  LearnInManager manager_;
  FakeHub hub_;
};

TEST_F(LearnInManagerTest, GatewayLinkSavesOnlyAfterSuccessfulMoveStopAndUserConfirmation) {
  start_and_send_pairing_phases();
  const auto session = manager_.pairing_session();
  EXPECT_FALSE(manager_.confirm_down());
  EXPECT_FALSE(manager_.test_gateway_movement(session, 0x20));
  EXPECT_FALSE(manager_.confirm_gateway_direction(session + 1, true));

  ASSERT_TRUE(manager_.confirm_gateway_direction(session, true));
  transmit_pairing_step();
  EXPECT_EQ(hub_.last_cmd.type, 0x78);
  EXPECT_EQ(hub_.last_cmd.src_addr, 0x010203u);
  EXPECT_EQ(hub_.last_cmd.payload[4], 0x20);
  ASSERT_TRUE(manager_.confirm_gateway_direction(session, false));
  transmit_pairing_step();
  EXPECT_EQ(hub_.last_cmd.type, 0x78);
  EXPECT_EQ(hub_.last_cmd.src_addr, 0x010203u);
  EXPECT_EQ(hub_.last_cmd.payload[4], 0x40);

  auto unexpected_save = [](auto...) { ADD_FAILURE() << "Unverified gateway link"; return true; };
  EXPECT_FALSE(manager_.save_gateway_pairing(session, unexpected_save));
  ASSERT_TRUE(manager_.test_gateway_movement(session, 0x20));
  hub_.queue_accepts = false;
  manager_.loop(&hub_);
  EXPECT_EQ(manager_.state(), LearnInState::PAIR_TEST_MOVING);
  EXPECT_FALSE(manager_.stop_gateway_test(session, 0x10));
  hub_.queue_accepts = true;
  transmit_pairing_step();
  EXPECT_EQ(hub_.last_cmd.type, 0x6a);
  EXPECT_EQ(hub_.last_cmd.dst_addr, 0x040506u);
  EXPECT_EQ(hub_.last_cmd.src_addr, 0x010203u);
  EXPECT_EQ(hub_.last_cmd.channel, 1);
  EXPECT_EQ(hub_.last_cmd.payload[4], 0x20);
  EXPECT_FALSE(manager_.save_gateway_pairing(session, unexpected_save));

  ASSERT_TRUE(manager_.stop_gateway_test(session, 0x10));
  transmit_pairing_step();
  EXPECT_EQ(hub_.last_cmd.type, 0x6a);
  EXPECT_EQ(hub_.last_cmd.dst_addr, 0x040506u);
  EXPECT_EQ(hub_.last_cmd.src_addr, 0x010203u);
  EXPECT_EQ(hub_.last_cmd.channel, 1);
  EXPECT_EQ(hub_.last_cmd.payload[4], 0x10);
  ASSERT_EQ(manager_.state(), LearnInState::PAIR_CAN_SAVE);
  EXPECT_FALSE(manager_.save_gateway_pairing(session + 1, unexpected_save));

  EXPECT_FALSE(manager_.save_gateway_pairing(session, [](auto...) { return false; }));
  EXPECT_EQ(manager_.state(), LearnInState::PAIR_CAN_SAVE);
  EXPECT_TRUE(manager_.save_gateway_pairing(session, [](uint32_t receiver, uint32_t sender, uint8_t channel) {
    EXPECT_EQ(receiver, 0x040506u);
    EXPECT_EQ(sender, 0x010203u);
    EXPECT_EQ(channel, 1);
    return true;
  }));
  EXPECT_EQ(manager_.state(), LearnInState::COMPLETE);
  EXPECT_FALSE(manager_.save_gateway_pairing(session, unexpected_save));
}

TEST_F(LearnInManagerTest, GatewayAcceptsDownFirstAndRequiresSuccessfulUpBeforeTesting) {
  start_and_send_pairing_phases();
  const auto session = manager_.pairing_session();

  ASSERT_TRUE(manager_.confirm_gateway_direction(session, false));
  transmit_pairing_step();
  EXPECT_EQ(hub_.last_cmd.payload[4], packet::command::DOWN);
  EXPECT_EQ(manager_.state(), LearnInState::PAIR_WAIT_UP);
  EXPECT_FALSE(manager_.test_gateway_movement(session, packet::command::UP));

  ASSERT_TRUE(manager_.confirm_gateway_direction(session, false));
  transmit_pairing_step();
  EXPECT_EQ(manager_.state(), LearnInState::PAIR_WAIT_UP);
  EXPECT_FALSE(manager_.test_gateway_movement(session, packet::command::UP));

  ASSERT_TRUE(manager_.confirm_gateway_direction(session, true));
  manager_.loop(&hub_);
  EXPECT_EQ(hub_.last_cmd.payload[4], packet::command::UP);
  hub_.complete(false);
  EXPECT_EQ(manager_.state(), LearnInState::PAIR_CONFIRMING);
  EXPECT_FALSE(manager_.test_gateway_movement(session, packet::command::UP));
  mock_time_.advance(2 * packet::button::INTER_PACKET_MS);
  transmit_pairing_step();
  EXPECT_EQ(manager_.state(), LearnInState::PAIR_TEST);
  EXPECT_TRUE(manager_.test_gateway_movement(session, packet::command::UP));
}

TEST_F(LearnInManagerTest, GatewayCancellationAndTimeoutRejectLateTransmitsAndSave) {
  ASSERT_TRUE(manager_.start_gateway_pairing(0x040506, 0x010203, 1));
  const auto old_session = manager_.pairing_session();
  manager_.loop(&hub_);
  ASSERT_NE(hub_.client, nullptr);
  manager_.cancel();  // A legacy request cannot cancel a gateway session.
  EXPECT_TRUE(manager_.is_active());
  EXPECT_FALSE(manager_.start({0x17A753, 5, 1}));
  EXPECT_TRUE(manager_.cancel_gateway_pairing(old_session));
  hub_.complete(true);
  EXPECT_EQ(manager_.state(), LearnInState::CANCELLED);
  EXPECT_EQ(hub_.request_count, 1);

  ASSERT_TRUE(manager_.start_gateway_pairing(0x040506, 0x010203, 1));
  EXPECT_FALSE(manager_.cancel_gateway_pairing(old_session));
  manager_.loop(&hub_);
  mock_time_.advance(300000);
  hub_.complete(true);
  EXPECT_EQ(manager_.state(), LearnInState::TIMED_OUT);

  LearnInManager restarted;
  EXPECT_FALSE(restarted.save_gateway_pairing(manager_.pairing_session(), [](auto...) {
    ADD_FAILURE() << "Save was accepted after restart";
    return true;
  }));
  EXPECT_EQ(restarted.state(), LearnInState::IDLE);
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

TEST_F(LearnInManagerTest, TimeoutDiscardsInFlightStep) {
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
