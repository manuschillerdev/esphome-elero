/// @file test_device_registry.cpp
/// @brief Unit tests for DeviceRegistry — command dispatch, RF routing, CRUD, loop logic.
///
/// Uses unity-build pattern: stubs are defined first, then production .cpp files are
/// #included directly so everything compiles in one translation unit.
///
/// ## What is NOT testable on host (requires ESP32 + CC1101 hardware):
///
/// - FreeRTOS scheduling and real SPI timing (transport orchestration is host-tested)
/// - ISR → atomic flag → task notification wakeup timing
/// - Cross-core queue backpressure (full RF event queue)
/// - drain_fifo_() — real CC1101 FIFO burst reads, multi-packet parsing from wire
/// - handle_tx_state_() — MARCSTATE polling, GDO0 interrupt detection, TX timeout
/// - Radio health watchdog — detecting stuck MARCSTATE without ISR
/// - SPI bus reliability and transaction isolation
///
/// These paths are validated through hardware testing and RF observability sensors.

#include <gtest/gtest.h>
#include <algorithm>
#include <initializer_list>
#include <vector>
#include <string>
#include <cstring>
#include <array>
#include <queue>
#include <map>
#include <limits>

// ═══════════════════════════════════════════════════════════════════════════════
// ESPHome stubs — must come before any production includes
// ═══════════════════════════════════════════════════════════════════════════════

#define ESP_LOGV(tag, format, ...) ((void)0)
#define ESP_LOGVV(tag, format, ...) ((void)0)
#define ESP_LOGD(tag, format, ...) ((void)0)
#define ESP_LOGI(tag, format, ...) ((void)0)
#define ESP_LOGW(tag, format, ...) ((void)0)
#define ESP_LOGE(tag, format, ...) ((void)0)
#define LOG_PIN(msg, pin) ((void)0)
#define ESP_LOGCONFIG(tag, format, ...) ((void)0)
#define USE_BUTTON
#define USE_LIGHT
#define USE_COVER
#define IRAM_ATTR

#ifndef UNIT_TEST
#define UNIT_TEST
#endif

#include "elero/time_provider.h"

// Provide implementations for stubs declared in header files
namespace esphome {

uint32_t millis() { return esphome::elero::get_time_provider().millis(); }
uint32_t fnv1_hash(const std::string &str) {
    uint32_t hash = 2166136261u;
    for (char c : str) { hash = (hash * 16777619u) ^ static_cast<uint8_t>(c); }
    return hash;
}

// ESPHome builds a default API key from the normalized display name.
uint32_t fnv1_hash_object_id(const char *name, size_t length) {
    std::string id(name, length);
    for (char &c : id) {
        if (c >= 'A' && c <= 'Z') c += 'a' - 'A';
        if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-')) c = '_';
    }
    return fnv1_hash(id);
}

class InternalGPIOPin {
 public:
  void setup() {}
  template<typename... Args> void attach_interrupt(Args &&...) {}
};

namespace gpio {
enum InterruptType { INTERRUPT_FALLING_EDGE };
}  // namespace gpio

namespace setup_priority {
constexpr float DATA = 0.0f;
}

}  // namespace esphome

// ═══════════════════════════════════════════════════════════════════════════════
// Unity build — real production code compiled here
// ═══════════════════════════════════════════════════════════════════════════════

#include "elero/rf_packet.cpp"
#include "elero_web/rf_json.h"
#include "elero_web/control_links_json.h"
#include "elero/cover_sm.cpp"
#include "elero/light_sm.cpp"
#include "elero/state_snapshot.cpp"
#include "elero/device_registry.cpp"
#include "elero_mqtt/mqtt_adapter.h"
#define ELERO_COVER_ACTION_BUTTON_COUNT 4  // Supplied by elero_nvs codegen on ESP32.
#include "elero_nvs/nvs_adapter.h"

// Stub Elero methods (device_registry.cpp includes elero.h)
namespace esphome {
namespace elero {

// A radio request completes on a later main-loop tick, after request_tx() returns.
struct RecordingRadio {
    std::vector<EleroCommand> commands;
    std::queue<TxResult> pending;

    bool request_tx(TxClient *client, const EleroCommand &cmd) {
        commands.push_back(cmd);
        pending.push({client, true, client->begin_tx_attempt()});
        return true;
    }

    void complete_pending() {
        while (!pending.empty()) {
            const auto result = pending.front();
            pending.pop();
            result.client->complete_tx_attempt(result.attempt, result.success);
        }
    }
};

static RecordingRadio radio;

bool Elero::request_tx(TxClient *client, const EleroCommand &cmd) {
    return radio.request_tx(client, cmd);
}

bool Elero::take_request(RfTaskRequest &) { return false; }
void Elero::publish_completion(const TxResult &) {}
void Elero::receive_frame(const uint8_t *, size_t) {}
void Elero::setup() {}
void Elero::loop() {}
void Elero::dump_config() {}
void Elero::dispatch_packet(const RfPacketInfo &) {}
bool Elero::send_raw_command(uint32_t, uint32_t, uint8_t, uint8_t, uint8_t, uint8_t, uint8_t, uint8_t, uint8_t,
                             std::span<const uint8_t>, std::span<const uint8_t>) { return false; }
void Elero::reinit_frequency(uint8_t, uint8_t, uint8_t) {}

}  // namespace elero

ESPPreferences *global_preferences = nullptr;

}  // namespace esphome

using namespace esphome::elero;
namespace pkt = esphome::elero::packet;

// ═══════════════════════════════════════════════════════════════════════════════
// Mock OutputAdapter — records notifications for assertion
// ═══════════════════════════════════════════════════════════════════════════════

struct MockAdapter : public OutputAdapter {
    void setup(DeviceRegistry &) override {}
    void loop() override {}

    void on_device_added(const Device &dev) override {
        added.push_back(dev.config.dst_address);
    }
    void on_device_removed(const Device &dev) override {
        removed.push_back(dev.config.dst_address);
    }
    void on_state_changed(const Device &dev, uint16_t ch) override {
        state_changed.push_back(dev.config.dst_address);
        last_changes.push_back(ch);
    }
    void on_config_changed(const Device &dev) override {
        config_changed.push_back(dev.config.dst_address);
    }
    void on_rf_packet(const RfPacketInfo &) override {
        rf_packets++;
    }
    void on_hub_config_changed() override {
        hub_config_changed++;
    }
    void on_group_upserted(const NvsGroupConfig &group) override {
        group_upserted.push_back(group.id);
    }
    void on_group_removed(const char *id) override {
        group_removed.push_back(id == nullptr ? "" : id);
    }

    std::vector<uint32_t> added;
    std::vector<uint32_t> removed;
    std::vector<uint32_t> state_changed;
    std::vector<uint16_t> last_changes;
    std::vector<uint32_t> config_changed;
    int rf_packets{0};
    int hub_config_changed{0};
    std::vector<std::string> group_upserted;
    std::vector<std::string> group_removed;

    void clear() {
        added.clear(); removed.clear(); state_changed.clear();
        last_changes.clear(); config_changed.clear();
        group_upserted.clear(); group_removed.clear();
        rf_packets = 0; hub_config_changed = 0;
    }
};

// ═══════════════════════════════════════════════════════════════════════════════
// Helpers
// ═══════════════════════════════════════════════════════════════════════════════

static NvsDeviceConfig make_cover_config(uint32_t addr, const char *name = "Test Cover") {
    NvsDeviceConfig cfg{};
    cfg.type = DeviceType::COVER;
    cfg.dst_address = addr;
    cfg.src_address = 0xF0D008;
    cfg.channel = 4;
    cfg.open_duration_ms = 10000;
    cfg.close_duration_ms = 10000;
    strncpy(cfg.name, name, NVS_NAME_MAX - 1);
    return cfg;
}

static NvsDeviceConfig make_light_config(uint32_t addr, const char *name = "Test Light") {
    NvsDeviceConfig cfg{};
    cfg.type = DeviceType::LIGHT;
    cfg.dst_address = addr;
    cfg.src_address = 0xF0D008;
    cfg.channel = 6;
    cfg.dim_duration_ms = 5000;
    strncpy(cfg.name, name, NVS_NAME_MAX - 1);
    return cfg;
}

static NvsGroupConfig make_group_config(const char *id, const char *name, std::initializer_list<uint32_t> members) {
    NvsGroupConfig cfg{};
    cfg.set_id(id);
    cfg.set_name(name);
    cfg.member_count = static_cast<uint8_t>(members.size());
    size_t idx = 0;
    for (uint32_t member : members) {
        cfg.device_ids[idx++] = member;
    }
    return cfg;
}

static RfPacketInfo make_status_pkt(uint32_t src, uint8_t state_byte, float rssi = -50.0f) {
    RfPacketInfo pkt{};
    pkt.timestamp_ms = esphome::millis();
    pkt.src = src;
    pkt.dst = 0xF0D008;
    pkt.decoded_at_us = esp_timer_get_time();
    pkt.type = pkt::msg_type::STATUS;
    pkt.state = state_byte;
    pkt.rssi = rssi;
    return pkt;
}

static RfPacketInfo make_command_pkt(uint32_t src, uint32_t dst, uint8_t cmd) {
    RfPacketInfo pkt{};
    pkt.timestamp_ms = esphome::millis();
    pkt.src = src;
    pkt.dst = dst;
    pkt.type = pkt::msg_type::COMMAND;
    pkt.command = cmd;
    pkt.channel = 4;
    pkt.rssi = -55.0f;
    return pkt;
}

static RfPacketInfo make_selector_pkt(uint32_t src, uint8_t channel, uint8_t type, uint8_t cmd) {
    RfPacketInfo pkt{};
    pkt.timestamp_ms = esphome::millis();
    pkt.src = src;
    pkt.dst = channel;
    pkt.type = type;
    pkt.command = cmd;
    pkt.channel = channel;
    pkt.rssi = -55.0f;
    return pkt;
}

// ═══════════════════════════════════════════════════════════════════════════════
// Fixture
// ═══════════════════════════════════════════════════════════════════════════════

class DeviceRegistryTest : public ::testing::Test {
 protected:
    esphome::ESPPreferences preferences_;
    MockTimeProvider mock_time_;
    MockAdapter adapter_;
    DeviceRegistry registry_;
    Elero hub_;

    void SetUp() override {
        esphome::global_preferences = &preferences_;
        radio = {};
        set_time_provider(&mock_time_);
        mock_time_.reset();
        registry_.set_hub(&hub_);
        registry_.add_adapter(&adapter_);
    }

    void TearDown() override {
        set_time_provider(nullptr);
        esphome::global_preferences = nullptr;
        esphome::App = {};
    }

    void tick_registry() {
        radio.complete_pending();
        registry_.loop(mock_time_.millis());
    }

    void restore_saved_devices(std::initializer_list<NvsDeviceConfig> configs) {
        {
            DeviceRegistry previous_boot;
            previous_boot.set_nvs_enabled(true);
            previous_boot.restore_all();
            for (const auto &cfg : configs) {
                ASSERT_NE(previous_boot.upsert(cfg), nullptr);
            }
        }
        registry_.set_nvs_enabled(true);
        registry_.restore_all();
    }

    Device *add_cover(uint32_t addr = 0xA831E5) {
        return registry_.upsert(make_cover_config(addr));
    }

    Device *add_light(uint32_t addr = 0xC41A2B) {
        return registry_.upsert(make_light_config(addr));
    }

    std::vector<EleroCommand> drain_commands(Device &dev) {
        RecordingRadio hub;
        for (int i = 0; dev.sender.is_busy() && i < 100; ++i) {
            mock_time_.advance(pkt::button::INTER_PACKET_MS);
            hub.complete_pending();
            dev.sender.process_queue(mock_time_.millis(), &hub, "test");
        }
        EXPECT_FALSE(dev.sender.is_busy());
        return hub.commands;
    }
};

#include "test_mqtt_cover.inc"

TEST_F(DeviceRegistryTest, NativeBootMigratesLightSettingsOnlyWhenTheAddressHasNoRecord) {
    using esphome::light::LightStateRTCState;
    auto west = make_light_config(0x100001, "Porch West");
    auto east = make_light_config(0x100002, "Porch East");
    auto seed = [](const char *name, uint32_t key, float brightness) {
        NvsLightState old;
        esphome::App.register_light(&old, name, key, 0);
        LightStateRTCState saved{};
        saved.brightness = brightness;
        ASSERT_TRUE(old.make_entity_preference<LightStateRTCState>().save(&saved));
    };
    seed(west.name, 0, 0.3f);
    seed(east.name, 0, 0.7f);
    // An existing record from the newer firmware takes precedence.
    seed(east.name, esphome::fnv1_hash("elero_light_" + hex_str(east.dst_address)), 0.5f);

    NvsAdapter native;
    NvsLightState west_slot, east_slot;
    registry_.add_adapter(&native);
    registry_.setup_adapters();
    restore_saved_devices({west, east});
    native.set_light_slot(registry_.slot_index(*registry_.find(west.dst_address)), &west_slot);
    native.set_light_slot(registry_.slot_index(*registry_.find(east.dst_address)), &east_slot);
    native.setup();

    LightStateRTCState restored{};
    ASSERT_TRUE(west_slot.make_entity_preference<LightStateRTCState>().load(&restored));
    EXPECT_FLOAT_EQ(restored.brightness, 0.3f);
    ASSERT_TRUE(east_slot.make_entity_preference<LightStateRTCState>().load(&restored));
    EXPECT_FLOAT_EQ(restored.brightness, 0.5f);
}

TEST_F(DeviceRegistryTest, NativeBootRegistersRestoredCoversAndRoutesStop) {
    NvsAdapter native;
    registry_.add_adapter(&native);
    registry_.setup_adapters();
    auto east = make_cover_config(0x120001, "East");
    auto west = make_cover_config(0x120002, "West");
    restore_saved_devices({east, west});
    native.setup();

    const auto &covers = esphome::App.covers;
    ASSERT_EQ(covers.size(), 2u);
    const auto selected = std::find_if(covers.begin(), covers.end(),
        [](const auto &cover) { return cover.name == "West"; });
    ASSERT_NE(selected, covers.end());
    esphome::cover::CoverCall stop;
    stop.stop = true;
    auto *entity = esphome::App.get_cover_by_key(selected->key);
    ASSERT_NE(entity, nullptr);
    entity->control(stop);

    for (int tick = 0; tick < 100; ++tick) {
        mock_time_.advance(pkt::button::INTER_PACKET_MS);
        tick_registry();
    }
    size_t stops = 0;
    for (const auto &cmd : radio.commands) {
        if (cmd.payload[4] == pkt::command::STOP) {
            ++stops;
            EXPECT_EQ(cmd.dst_addr, west.dst_address);
        }
    }
    EXPECT_EQ(stops, pkt::button::PACKETS);
}

// ═══════════════════════════════════════════════════════════════════════════════
// CRUD — only non-trivial paths
// ═══════════════════════════════════════════════════════════════════════════════

TEST_F(DeviceRegistryTest, UpsertDuplicate_UpdatesConfigInPlace) {
    auto *dev1 = add_cover(0xA831E5);
    adapter_.clear();
    auto cfg2 = make_cover_config(0xA831E5, "Updated Cover");
    auto *dev2 = registry_.upsert(cfg2);
    EXPECT_EQ(dev1, dev2);  // Same slot, not a new allocation
    EXPECT_STREQ(dev2->config.name, "Updated Cover");
    EXPECT_EQ(registry_.count_active(), 1u);
    EXPECT_EQ(adapter_.config_changed.size(), 1u);
}

TEST_F(DeviceRegistryTest, Remove_NotifiesBeforeDeactivation) {
    add_cover(0xA831E5);
    adapter_.clear();

    EXPECT_TRUE(registry_.remove(0xA831E5, DeviceType::COVER));
    EXPECT_EQ(registry_.count_active(), 0u);
    // If notify_removed_ wasn't called, MQTT adapter would leak discovery topics
    EXPECT_EQ(adapter_.removed.size(), 1u);
}

TEST_F(DeviceRegistryTest, SlotExhaustion_ReturnsNull) {
    for (uint32_t i = 0; i < DeviceRegistry::MAX_DEVICES; ++i) {
        ASSERT_NE(registry_.upsert(make_cover_config(0x100000 + i)), nullptr);
    }
    EXPECT_EQ(registry_.upsert(make_cover_config(0xFFFFFF)), nullptr);
}

// ═══════════════════════════════════════════════════════════════════════════════
// COMMAND DISPATCH — Cover
// These test the centralized command entry points that ALL adapters call.
// If these are wrong, every mode (native, MQTT, WebSocket) is broken.
// ═══════════════════════════════════════════════════════════════════════════════

TEST_F(DeviceRegistryTest, CoverUp_EnqueuesCommandPlusCheck) {
    auto *dev = add_cover();
    adapter_.clear();

    registry_.command_cover(*dev, pkt::command::UP);

    auto &cover = std::get<CoverDevice>(dev->logic);
    EXPECT_TRUE(std::holds_alternative<cover_sm::Opening>(cover.state));
    // UP + follow-up CHECK — if CHECK is missing, we never learn the blind is moving
    EXPECT_EQ(dev->sender.queue_size(), 2u);
    EXPECT_EQ(adapter_.state_changed.size(), 1u);
}

TEST_F(DeviceRegistryTest, CoverStop_ClearsQueueFirst) {
    auto *dev = add_cover();
    registry_.command_cover(*dev, pkt::command::UP);  // Queue: UP + CHECK

    registry_.command_cover(*dev, pkt::command::STOP);

    // STOP must clear the queue BEFORE enqueuing — otherwise UP packets leak through
    auto &cover = std::get<CoverDevice>(dev->logic);
    EXPECT_FALSE(cover_sm::is_moving(cover.state));
    EXPECT_EQ(dev->sender.queue_size(), 2u);  // Only STOP + CHECK remain
    EXPECT_EQ(cover.target_position, cover_sm::NO_TARGET);
}

TEST_F(DeviceRegistryTest, CoverDown_TracksLastDirection) {
    auto *dev = add_cover();
    registry_.command_cover(*dev, pkt::command::DOWN);

    auto &cover = std::get<CoverDevice>(dev->logic);
    // last_direction drives toggle logic in adapters
    EXPECT_EQ(cover.last_direction, cover_sm::Operation::CLOSING);
}

// ═══════════════════════════════════════════════════════════════════════════════
// COMMAND DISPATCH — Request Check
// ═══════════════════════════════════════════════════════════════════════════════

TEST_F(DeviceRegistryTest, RequestCheck_EnqueuesSingleCheck) {
    auto *dev = add_cover();
    registry_.request_check(*dev);

    EXPECT_EQ(dev->sender.queue_size(), 1u);
    auto &cover = std::get<CoverDevice>(dev->logic);
    EXPECT_FALSE(cover.poll.should_poll(mock_time_.millis(), true));
}

TEST_F(DeviceRegistryTest, RequestCheck_InactiveDeviceIsNoOp) {
    auto *dev = add_cover();
    dev->active = false;
    registry_.request_check(*dev);

    EXPECT_EQ(dev->sender.queue_size(), 0u);
}

TEST_F(DeviceRegistryTest, CoverCommand_CheckDelegatesToRequestCheck) {
    auto *dev = add_cover();
    registry_.command_cover(*dev, pkt::command::CHECK);

    // Should produce exactly 1 CHECK (via request_check), not 2
    EXPECT_EQ(dev->sender.queue_size(), 1u);
    auto &cover = std::get<CoverDevice>(dev->logic);
    EXPECT_FALSE(cover.poll.should_poll(mock_time_.millis(), true));
    // FSM should be unchanged (CHECK is not a movement command)
    EXPECT_TRUE(std::holds_alternative<cover_sm::Idle>(cover.state));
}

TEST_F(DeviceRegistryTest, LightCommand_CheckDelegatesToRequestCheck) {
    auto *dev = add_light();
    registry_.command_light(*dev, pkt::command::CHECK);

    EXPECT_EQ(dev->sender.queue_size(), 1u);
}

// ═══════════════════════════════════════════════════════════════════════════════
// COMMAND DISPATCH — Set Position
// ═══════════════════════════════════════════════════════════════════════════════

TEST_F(DeviceRegistryTest, NativeLightIgnoresReplacementInSameSlot) {
    auto *original = add_light();
    EspLightShell shell;
    esphome::light::LightState state;
    shell.set_device(original);
    shell.set_registry(&registry_);
    shell.set_light_state(&state);
    shell.setup();
    ASSERT_TRUE(registry_.remove(original->config.dst_address, DeviceType::LIGHT));
    auto *replacement = add_light(0xC00002);
    ASSERT_EQ(replacement, original);
    unsigned published = state.publications;
    shell.sync_and_publish(state_change::ALL);
    EXPECT_EQ(state.publications, published);
    shell.update_state(&state);
    EXPECT_FALSE(replacement->sender.has_pending_commands());
}

TEST_F(DeviceRegistryTest, SetPosition_IntermediateTarget) {
    auto *dev = add_cover();
    // Use 0.75 (not 0.5) — boot position is Idle{0.5}, so set_position(0.5) would be a no-op
    registry_.set_cover_position(*dev, 0.75f);

    auto &cover = std::get<CoverDevice>(dev->logic);
    EXPECT_FLOAT_EQ(cover.target_position, 0.75f);
    EXPECT_TRUE(std::holds_alternative<cover_sm::Opening>(cover.state));
}

TEST_F(DeviceRegistryTest, FullQueuePreservesAcceptedPositionAndReportsGroupFailure) {
    auto *first = add_cover();
    auto *second = add_cover(0xA00002);
    const auto group = make_group_config("pair", "Pair", {first->config.dst_address, second->config.dst_address});
    ASSERT_NE(registry_.upsert_group(group), nullptr);
    ASSERT_TRUE(registry_.set_cover_position(*first, 0.75f));
    for (unsigned i = 0; first->sender.queue_size() < pkt::limits::MAX_COMMAND_QUEUE; ++i)
        ASSERT_TRUE(first->sender.enqueue(i % 2 ? pkt::command::UP : pkt::command::DOWN));
    std::string error;
    EXPECT_FALSE(registry_.set_group_position("pair", 0.25f, &error));
    EXPECT_FALSE(error.empty());
    const auto &cover = std::get<CoverDevice>(first->logic);
    EXPECT_FLOAT_EQ(cover.target_position, 0.75f);
    EXPECT_TRUE(std::holds_alternative<cover_sm::Opening>(cover.state));
    EXPECT_FLOAT_EQ(std::get<CoverDevice>(second->logic).target_position, 0.25f);
}

TEST_F(DeviceRegistryTest, BufferedStatusCannotStopNewMovement) {
    auto *dev = add_cover();
    mock_time_.advance(100);
    auto report = make_status_pkt(dev->config.dst_address, pkt::state::STOPPED);
    mock_time_.advance(1);
    ASSERT_TRUE(registry_.command_cover(*dev, pkt::command::UP));
    registry_.on_rf_packet(report, report.timestamp_ms);
    auto &cover = std::get<CoverDevice>(dev->logic);
    EXPECT_TRUE(std::holds_alternative<cover_sm::Opening>(cover.state));
    EXPECT_LT(cover_sm::position(cover.state, mock_time_.millis(), cover_context(dev->config)), 1.0f);
    mock_time_.advance(1);
    report = make_status_pkt(dev->config.dst_address, pkt::state::STOPPED);
    registry_.on_rf_packet(report, report.timestamp_ms);
    EXPECT_TRUE(std::holds_alternative<cover_sm::Stopping>(cover.state));
}

TEST_F(DeviceRegistryTest, SetPosition_EndpointHasNoTarget) {
    // Full open/close: blind handles the endpoint itself, no intermediate stop needed
    auto *dev = add_cover();
    registry_.set_cover_position(*dev, 1.0f);

    auto &cover = std::get<CoverDevice>(dev->logic);
    EXPECT_EQ(cover.target_position, cover_sm::NO_TARGET);
}

TEST_F(DeviceRegistryTest, SetPosition_NoDurations_Rejected) {
    auto cfg = make_cover_config(0xA831E5);
    cfg.open_duration_ms = 0;
    cfg.close_duration_ms = 0;
    auto *dev = registry_.upsert(cfg);
    adapter_.clear();

    registry_.set_cover_position(*dev, 0.5f);
    // Without durations, position tracking is impossible — must be a no-op
    EXPECT_EQ(adapter_.state_changed.size(), 0u);
}

// ═══════════════════════════════════════════════════════════════════════════════
// COMMAND DISPATCH — Light
// ═══════════════════════════════════════════════════════════════════════════════

TEST_F(DeviceRegistryTest, LightOff_ClearsQueueBeforeEnqueue) {
    auto *dev = add_light();
    registry_.command_light(*dev, pkt::command::UP);  // On, queue has UP

    registry_.command_light(*dev, pkt::command::DOWN);

    auto &light = std::get<LightDevice>(dev->logic);
    EXPECT_FALSE(light_sm::is_on(light.state));
    // Same principle as cover STOP — clear first to prevent stale UP leaking
    EXPECT_EQ(dev->sender.queue_size(), 1u);
}

TEST_F(DeviceRegistryTest, SetBrightness_ZeroTurnsOff) {
    auto *dev = add_light();
    registry_.command_light(*dev, pkt::command::UP);

    registry_.set_light_brightness(*dev, 0.0f);
    EXPECT_FALSE(light_sm::is_on(std::get<LightDevice>(dev->logic).state));
}

TEST_F(DeviceRegistryTest, SetBrightness_PartialStartsDimming) {
    auto *dev = add_light();
    registry_.command_light(*dev, pkt::command::UP);  // On at 1.0

    registry_.set_light_brightness(*dev, 0.5f);

    auto &light = std::get<LightDevice>(dev->logic);
    EXPECT_TRUE(std::holds_alternative<light_sm::DimmingDown>(light.state));
}

TEST_F(DeviceRegistryTest, SetBrightness_NoDimSupport_InstantOn) {
    auto cfg = make_light_config(0xC41A2B);
    cfg.dim_duration_ms = 0;
    auto *dev = registry_.upsert(cfg);

    registry_.set_light_brightness(*dev, 0.5f);

    auto &light = std::get<LightDevice>(dev->logic);
    // Non-dimmable light: any nonzero brightness = full on, no dimming state
    EXPECT_TRUE(light_sm::is_on(light.state));
    EXPECT_FALSE(light_sm::is_dimming(light.state));
}

// ═══════════════════════════════════════════════════════════════════════════════
// RF DISPATCH — the primary RX path from Core 0 → registry
// ═══════════════════════════════════════════════════════════════════════════════

TEST_F(DeviceRegistryTest, RfStatus_UpdatesMetadataAndTransitionsFsm) {
    auto *dev = add_cover();
    adapter_.clear();
    mock_time_.advance(1000);

    auto rf = make_status_pkt(0xA831E5, pkt::state::MOVING_UP, -45.0f);
    registry_.on_rf_packet(rf, mock_time_.millis());

    // rf_meta updated (RSSI, state_raw, last_seen)
    EXPECT_FLOAT_EQ(dev->rf.last_rssi, -45.0f);
    EXPECT_EQ(dev->rf.last_state_raw, pkt::state::MOVING_UP);
    // FSM transitioned
    EXPECT_TRUE(cover_sm::is_moving(std::get<CoverDevice>(dev->logic).state));
}

TEST_F(DeviceRegistryTest, LightRfSnapshotsSerializeContractStateNames) {
    auto *dev = add_light();
    const std::array<std::pair<uint8_t, const char *>, 2> cases{{
        {0x10, "light_off"}, {0x11, "light_on"},
    }};
    for (const auto &[state, name] : cases) {
        registry_.on_rf_packet(make_status_pkt(dev->config.dst_address, state), mock_time_.millis());
        const auto snapshot = compute_light_snapshot(*dev, mock_time_.millis());
        JsonDocument doc;
        snapshot.to_json(doc.to<JsonObject>());
        EXPECT_STREQ(doc["state"].as<const char *>(), name);
        EXPECT_EQ(doc["is_on"].as<bool>(), state == 0x11);
    }
}

TEST_F(DeviceRegistryTest, RfStatus_TiltSetAndClearedByMovement) {
    auto *dev = add_cover();

    registry_.on_rf_packet(make_status_pkt(0xA831E5, pkt::state::TILT), mock_time_.millis());
    EXPECT_TRUE(std::get<CoverDevice>(dev->logic).tilted);

    // Movement clears tilt — this is stateful across packets and easy to break
    registry_.on_rf_packet(make_status_pkt(0xA831E5, pkt::state::MOVING_UP), mock_time_.millis());
    EXPECT_FALSE(std::get<CoverDevice>(dev->logic).tilted);
}

TEST_F(DeviceRegistryTest, RfStatus_DuplicateStateByte_StillPublishesRssiChange) {
    // Same state byte but different RSSI → snapshot diff catches the RSSI change.
    // No premature gating in dispatch_status_; the diff handles dedup.
    mock_time_.advance(1000);  // last_seen_ms == 0 means no RF observation yet.
    auto *dev = add_cover();
    registry_.on_rf_packet(make_status_pkt(0xA831E5, pkt::state::TOP), mock_time_.millis());
    adapter_.clear();

    registry_.on_rf_packet(make_status_pkt(0xA831E5, pkt::state::TOP, -40.0f), mock_time_.millis());

    // RSSI changed → adapter should be notified
    ASSERT_EQ(adapter_.last_changes.size(), 1u);
    EXPECT_EQ(adapter_.last_changes[0], state_change::RSSI);
    EXPECT_FLOAT_EQ(dev->rf.last_rssi, -40.0f);
}

TEST_F(DeviceRegistryTest, RfStatus_IdenticalPacket_Suppressed) {
    // Truly identical packet (same state, same RSSI) → diff sees no changes → suppressed.
    mock_time_.advance(1000);  // last_seen_ms == 0 means no RF observation yet.
    add_cover();
    registry_.on_rf_packet(make_status_pkt(0xA831E5, pkt::state::TOP, -50.0f), mock_time_.millis());
    adapter_.clear();

    registry_.on_rf_packet(make_status_pkt(0xA831E5, pkt::state::TOP, -50.0f), mock_time_.millis());

    EXPECT_EQ(adapter_.state_changed.size(), 0u);
}

TEST_F(DeviceRegistryTest, SceneAndDeletionReportsPreserveLightLevelAndFault) {
    auto *dev = add_light();
    ASSERT_NE(dev, nullptr);
    for (uint8_t state : {0x11, 0x06, 0x0c, 0x12, 0x13, 0x14, 0x15}) {
        registry_.on_rf_packet(make_status_pkt(dev->config.dst_address, state), mock_time_.millis());
        const auto snapshot = compute_light_snapshot(*dev, mock_time_.millis());
        EXPECT_TRUE(snapshot.is_on);
        EXPECT_FLOAT_EQ(snapshot.brightness, 1.0f);
        EXPECT_EQ(snapshot.is_problem, state != 0x11);
        EXPECT_STREQ(snapshot.state_string, elero_state_to_string(state));
    }
}

TEST_F(DeviceRegistryTest, BottomIntermediateReportPreservesTiltAndConfirmsClosed) {
    auto *dev = add_cover();
    ASSERT_NE(dev, nullptr);
    auto &cover = std::get<CoverDevice>(dev->logic);
    for (bool tilted : {false, true}) {
        cover.tilted = tilted;
        cover.state = cover_sm::Stopping{0.5f, mock_time_.millis()};
        registry_.on_rf_packet(make_status_pkt(dev->config.dst_address, 0x0f), mock_time_.millis());
        ASSERT_TRUE(std::holds_alternative<cover_sm::Idle>(cover.state));
        EXPECT_FLOAT_EQ(std::get<cover_sm::Idle>(cover.state).position, cover_sm::POSITION_CLOSED);
        EXPECT_EQ(cover.tilted, tilted);
    }
}

TEST_F(DeviceRegistryTest, RfStatus_NotifiesOnDifferentStateByte) {
    // Different state byte = real state change, must notify adapters.
    add_cover();
    registry_.on_rf_packet(make_status_pkt(0xA831E5, pkt::state::TOP), mock_time_.millis());
    adapter_.clear();

    registry_.on_rf_packet(make_status_pkt(0xA831E5, pkt::state::MOVING_DOWN), mock_time_.millis());

    EXPECT_GE(adapter_.state_changed.size(), 1u);
}

// ═══════════════════════════════════════════════════════════════════════════════
// RF DISPATCH — Echo filtering and remote auto-discovery
// ═══════════════════════════════════════════════════════════════════════════════

TEST_F(DeviceRegistryTest, RfCommand_DiscoversRemoteEphemerally) {
    registry_.set_nvs_enabled(true);
    registry_.restore_all();
    add_cover(0xA831E5);
    adapter_.clear();

    auto rf = make_command_pkt(0xBBBBBB, 0xA831E5, pkt::command::UP);
    registry_.on_rf_packet(rf, mock_time_.millis());

    ASSERT_EQ(adapter_.added.size(), 1u);
    auto *remote = registry_.find(0xBBBBBB, DeviceType::REMOTE);
    ASSERT_NE(remote, nullptr);
    // Ephemeral until user saves — updated_at stays 0 so MQTT adapter skips it
    EXPECT_EQ(remote->config.updated_at, 0u);
}

TEST_F(DeviceRegistryTest, RfCommand_UpdatesExistingRemote) {
    registry_.set_nvs_enabled(true);
    registry_.restore_all();
    add_cover(0xA831E5);

    // First packet discovers remote
    registry_.on_rf_packet(make_command_pkt(0xBBBBBB, 0xA831E5, pkt::command::UP),
                           mock_time_.millis());
    adapter_.clear();

    // Second packet updates it — must NOT create a duplicate (would fill 48 slots)
    registry_.on_rf_packet(make_command_pkt(0xBBBBBB, 0xA831E5, pkt::command::DOWN),
                           mock_time_.millis());

    EXPECT_EQ(adapter_.added.size(), 0u);
    auto &rd = std::get<RemoteDevice>(registry_.find(0xBBBBBB, DeviceType::REMOTE)->logic);
    EXPECT_EQ(rd.last_command, pkt::command::DOWN);
}

TEST_F(DeviceRegistryTest, RfSelectorProgram_DiscoversRemote) {
    registry_.set_nvs_enabled(true);
    registry_.restore_all();
    adapter_.clear();

    registry_.on_rf_packet(make_selector_pkt(0xBBBBBB, 5, pkt::msg_type::PROGRAM,
                                             pkt::command::PROGRAM),
                           mock_time_.millis());

    ASSERT_EQ(adapter_.added.size(), 1u);
    auto *remote = registry_.find(0xBBBBBB, DeviceType::REMOTE);
    ASSERT_NE(remote, nullptr);
    auto &rd = std::get<RemoteDevice>(remote->logic);
    EXPECT_EQ(rd.last_command, pkt::command::PROGRAM);
    EXPECT_EQ(rd.last_target, 5u);
    EXPECT_EQ(rd.last_channel, 5);
}

// Regression: before RemoteDevice::Published was introduced, every packet from a
// tracked remote fired a full state-change publish (changes = ALL), so mesh-relayed
// echoes of our own TX caused a publish storm. See ELERO_GROUP_INVESTIGATION.md §8.1.
// Now: identical repeated packets must be deduped to zero notifications.
TEST_F(DeviceRegistryTest, RfCommand_IdenticalRemotePacket_DedupedToNoPublish) {
    registry_.set_nvs_enabled(true);
    registry_.restore_all();
    add_cover(0xA831E5);

    // First packet: discovery + initial notify (snapshot vs sentinel defaults diffs everything)
    registry_.on_rf_packet(make_command_pkt(0xBBBBBB, 0xA831E5, pkt::command::UP),
                           mock_time_.millis());
    adapter_.clear();

    // Identical second packet: same command, target, channel, RSSI bucket → zero notifications
    registry_.on_rf_packet(make_command_pkt(0xBBBBBB, 0xA831E5, pkt::command::UP),
                           mock_time_.millis());

    EXPECT_EQ(adapter_.state_changed.size(), 0u)
        << "Identical remote packet must not fire a publish (dedup regression)";
}

TEST_F(DeviceRegistryTest, RfCommand_ChangedRemoteField_Publishes) {
    registry_.set_nvs_enabled(true);
    registry_.restore_all();
    add_cover(0xA831E5);

    registry_.on_rf_packet(make_command_pkt(0xBBBBBB, 0xA831E5, pkt::command::UP),
                           mock_time_.millis());
    adapter_.clear();

    // Changed command byte → must publish
    registry_.on_rf_packet(make_command_pkt(0xBBBBBB, 0xA831E5, pkt::command::DOWN),
                           mock_time_.millis());
    EXPECT_EQ(adapter_.state_changed.size(), 1u);
}

// ═══════════════════════════════════════════════════════════════════════════════
// LOOP — integration tests for the main loop logic
// ═══════════════════════════════════════════════════════════════════════════════

TEST_F(DeviceRegistryTest, Loop_CoverAutoStopsAtTargetPosition) {
    auto *dev = add_cover();
    registry_.set_cover_position(*dev, 0.5f);

    auto &cover = std::get<CoverDevice>(dev->logic);
    ASSERT_FLOAT_EQ(cover.target_position, 0.5f);

    // 5000ms = 50% of 10000ms open_duration → position reaches target
    mock_time_.advance(5000);
    tick_registry();

    // Auto-stop fires: clears target, transitions to Stopping
    EXPECT_FALSE(cover_sm::is_moving(cover.state));
    EXPECT_EQ(cover.target_position, cover_sm::NO_TARGET);
}

TEST_F(DeviceRegistryTest, RemovingCommandRouteCancelsTimedTargetWhileCoverMoves) {
    registry_.set_nvs_enabled(true);
    registry_.restore_all();
    auto *dev = add_cover();
    registry_.on_rf_packet(make_status_pkt(dev->config.dst_address, pkt::state::BOTTOM), mock_time_.millis());
    ASSERT_TRUE(registry_.set_cover_position(*dev, 0.5f));
    mock_time_.advance(1000);
    tick_registry();

    std::vector<uint32_t> unsaved;
    ASSERT_TRUE(registry_.forget_control_link(dev->command_link(), unsaved));
    const auto &cover = std::get<CoverDevice>(dev->logic);
    EXPECT_EQ(cover.target_position, cover_sm::NO_TARGET);
    mock_time_.advance(4000);
    tick_registry();
    EXPECT_TRUE(cover_sm::is_moving(cover.state));
}

TEST_F(DeviceRegistryTest, Loop_CoverMovementTimeout) {
    auto *dev = add_cover();
    registry_.command_cover(*dev, pkt::command::UP);

    // 120001ms > TIMEOUT_MOVEMENT (120000ms) — blind must stop
    mock_time_.advance(120001);
    tick_registry();

    EXPECT_FALSE(cover_sm::is_moving(std::get<CoverDevice>(dev->logic).state));
}

TEST_F(DeviceRegistryTest, HiddenLightProcessesManualCommandAndFinishesDimming) {
    auto cfg = make_light_config(0xC00002);
    cfg.set_enabled(false);
    auto *dev = registry_.upsert(cfg);
    ASSERT_TRUE(registry_.command_light(*dev, pkt::command::UP));
    mock_time_.advance(pkt::button::INTER_PACKET_MS);
    tick_registry();
    EXPECT_EQ(dev->sender.state(), CommandSender::State::TX_PENDING);

    registry_.set_hub(nullptr);
    dev->sender.clear_queue();
    registry_.set_light_brightness(*dev, 0.5f);
    mock_time_.advance(cfg.dim_duration_ms);
    tick_registry();
    EXPECT_FALSE(light_sm::is_dimming(std::get<LightDevice>(dev->logic).state));
    const auto packets = drain_commands(*dev);
    ASSERT_FALSE(packets.empty());
    EXPECT_EQ(packets.back().payload[4], pkt::button::RELEASE);
}

TEST_F(DeviceRegistryTest, Loop_LightDimComplete_EnqueuesRelease) {
    auto *dev = add_light();
    registry_.command_light(*dev, pkt::command::UP);

    // Start dimming down
    auto &light = std::get<LightDevice>(dev->logic);
    auto ctx = light_context(dev->config);
    light.state = light_sm::on_set_brightness(light.state, 0.5f, mock_time_.millis(), ctx);
    ASSERT_TRUE(light_sm::is_dimming(light.state));
    dev->sender.clear_queue();

    // Advance past dim completion
    mock_time_.advance(dev->config.dim_duration_ms + 100);
    tick_registry();

    // RELEASE must be enqueued — without it, the physical light keeps dimming
    EXPECT_GE(dev->sender.queue_size(), 1u);
}

// ═══════════════════════════════════════════════════════════════════════════════
// POLL STAGGER — prevents RF collision when multiple blinds poll simultaneously
// ═══════════════════════════════════════════════════════════════════════════════

TEST_F(DeviceRegistryTest, PollStagger_AssignsIncreasingOffsets) {
    auto *dev1 = add_cover(0x111111);
    auto *dev2 = add_cover(0x222222);

    auto &c1 = std::get<CoverDevice>(dev1->logic);
    auto &c2 = std::get<CoverDevice>(dev2->logic);

    EXPECT_EQ(c1.poll.offset_ms, 0u);
    EXPECT_EQ(c2.poll.offset_ms, pkt::timing::POLL_OFFSET_SPACING);
}

// ═══════════════════════════════════════════════════════════════════════════════
// DIFF FUNCTIONS — verify change detection logic
// ═══════════════════════════════════════════════════════════════════════════════

TEST(DiffCoverTest, FirstDiff_DefaultPublished_ReturnsAllFlags) {
    CoverDevice::Published pub{};  // defaults: position_pct=-1, ha_state=nullptr, etc.
    CoverStateSnapshot snap{
        .position = 0.0f,
        .ha_state = "closed",
        .operation = cover_sm::Operation::IDLE,
        .tilted = false,
        .is_problem = false,
        .problem_type = "none",
        .rssi = -50.0f,
        .state_string = "bottom",
        .device_class = "shutter",
    };

    uint16_t changes = diff_and_update_cover(snap, pub);

    // Every field should differ from defaults
    EXPECT_NE(changes & state_change::POSITION, 0);
    EXPECT_NE(changes & state_change::HA_STATE, 0);
    EXPECT_NE(changes & state_change::STATE_STRING, 0);
    EXPECT_NE(changes & state_change::RSSI, 0);
    EXPECT_NE(changes & state_change::PROBLEM, 0);
}

TEST(DiffCoverTest, IdenticalSnapshot_ReturnsZero) {
    CoverDevice::Published pub{};
    CoverStateSnapshot snap{
        .position = 0.5f,
        .ha_state = "open",
        .operation = cover_sm::Operation::IDLE,
        .tilted = false,
        .is_problem = false,
        .problem_type = "none",
        .rssi = -40.0f,
        .state_string = "intermediate",
        .device_class = "shutter",
    };

    // First diff populates the cache
    diff_and_update_cover(snap, pub);
    // Second diff with same values
    uint16_t changes = diff_and_update_cover(snap, pub);

    EXPECT_EQ(changes, 0);
}

TEST(DiffCoverTest, SingleFieldChange_ReturnsOnlyThatFlag) {
    CoverDevice::Published pub{};
    CoverStateSnapshot snap{
        .position = 0.5f,
        .ha_state = "open",
        .operation = cover_sm::Operation::IDLE,
        .tilted = false,
        .is_problem = false,
        .problem_type = "none",
        .rssi = -40.0f,
        .state_string = "intermediate",
        .device_class = "shutter",
    };

    // Populate cache
    diff_and_update_cover(snap, pub);

    // Change only position
    snap.position = 0.52f;
    uint16_t changes = diff_and_update_cover(snap, pub);

    EXPECT_NE(changes & state_change::POSITION, 0);
    // No other flags should be set
    EXPECT_EQ(changes & ~state_change::POSITION, 0);
}

TEST(DiffCoverTest, RssiRounding_SameRounded_NoFlag) {
    CoverDevice::Published pub{};
    CoverStateSnapshot snap{
        .position = 0.0f,
        .ha_state = "closed",
        .operation = cover_sm::Operation::IDLE,
        .tilted = false,
        .is_problem = false,
        .problem_type = "none",
        .rssi = -40.3f,
        .state_string = "bottom",
        .device_class = "shutter",
    };

    diff_and_update_cover(snap, pub);

    // Change RSSI slightly — rounds to same integer
    snap.rssi = -40.4f;
    uint16_t changes = diff_and_update_cover(snap, pub);

    // RSSI rounds to -40 in both cases → no change
    EXPECT_EQ(changes & state_change::RSSI, 0);
}

TEST(DiffLightTest, FirstDiff_DefaultPublished_ReturnsAllFlags) {
    LightDevice::Published pub{};
    LightStateSnapshot snap{
        .is_on = false,
        .brightness = 0.0f,
        .is_problem = false,
        .problem_type = "none",
        .rssi = -50.0f,
        .state_string = "bottom",
    };

    uint16_t changes = diff_and_update_light(snap, pub);

    EXPECT_NE(changes & state_change::RSSI, 0);
    EXPECT_NE(changes & state_change::STATE_STRING, 0);
    EXPECT_NE(changes & state_change::PROBLEM, 0);
}

TEST(DiffLightTest, IdenticalSnapshot_ReturnsZero) {
    LightDevice::Published pub{};
    LightStateSnapshot snap{
        .is_on = true,
        .brightness = 0.8f,
        .is_problem = false,
        .problem_type = "none",
        .rssi = -45.0f,
        .state_string = "light_on",
    };

    diff_and_update_light(snap, pub);
    uint16_t changes = diff_and_update_light(snap, pub);

    EXPECT_EQ(changes, 0);
}

TEST(DiffLightTest, BrightnessChange_ReturnsBrightnessFlag) {
    LightDevice::Published pub{};
    LightStateSnapshot snap{
        .is_on = true,
        .brightness = 0.5f,
        .is_problem = false,
        .problem_type = "none",
        .rssi = -45.0f,
        .state_string = "light_on",
    };

    diff_and_update_light(snap, pub);

    snap.brightness = 0.7f;
    uint16_t changes = diff_and_update_light(snap, pub);

    EXPECT_NE(changes & state_change::BRIGHTNESS, 0);
    EXPECT_EQ(changes & ~state_change::BRIGHTNESS, 0);
}

// ═══════════════════════════════════════════════════════════════════════════════
// command_group() — multi-dest 0x44
// ═══════════════════════════════════════════════════════════════════════════════

static NvsDeviceConfig make_cover_config_ch(uint32_t addr, uint8_t channel,
                                             uint32_t src = 0xF0D008,
                                             const char *name = "Cover") {
    NvsDeviceConfig cfg{};
    cfg.type = DeviceType::COVER;
    cfg.dst_address = addr;
    cfg.src_address = src;
    cfg.channel = channel;
    cfg.open_duration_ms = 10000;
    cfg.close_duration_ms = 10000;
    strncpy(cfg.name, name, NVS_NAME_MAX - 1);
    return cfg;
}

TEST_F(DeviceRegistryTest, LegacyCoverRetainsRouteAndIndependentRemoteLinksAcrossRestart) {
    auto cfg = make_cover_config_ch(0xA00001, 1);
    cfg.src_address = 0xB00001;
    const ControlLink b = ControlLink::from(cfg.src_address, 1);
    const ControlLink c = ControlLink::from(0xC00002, 2);
    const ControlLink d = ControlLink::from(0xD00003, 3);
    ASSERT_TRUE(preferences_.make_preference<NvsDeviceConfig>(esphome::fnv1_hash("elero_device")).save(&cfg));
    registry_.set_nvs_enabled(true);
    registry_.restore_all();
    auto *cover = registry_.find(cfg.dst_address, DeviceType::COVER);
    ASSERT_NE(cover, nullptr);
    EXPECT_TRUE(cover->has_control_link(b));
    ASSERT_TRUE(registry_.add_control_link(*cover, c));
    ASSERT_TRUE(registry_.add_control_link(*cover, d));
    ASSERT_TRUE(registry_.add_control_link(*cover, c));
    EXPECT_EQ(cover->additional_links.size(), 2u);
    EXPECT_EQ(cover->command_link(), b);
    // A legacy client sends only the scalar route and a new name.
    auto invalid = cfg;
    invalid.src_address = 0;  // A nonzero channel needs a transmitter.
    EXPECT_EQ(registry_.upsert(invalid), nullptr);
    cfg.set_name("Renamed blind");
    ASSERT_EQ(registry_.upsert(cfg), cover);

    DeviceRegistry restored;
    restored.set_nvs_enabled(true);
    restored.restore_all();
    ASSERT_EQ(restored.count_active(DeviceType::COVER), 1u);
    auto *saved = restored.find(cfg.dst_address, DeviceType::COVER);
    ASSERT_NE(saved, nullptr);
    EXPECT_STREQ(saved->config.name, "Renamed blind");
    EXPECT_TRUE(saved->has_control_link(c));
    EXPECT_TRUE(saved->has_control_link(d));
    ASSERT_TRUE(restored.command_cover(*saved, pkt::command::STOP));
    const auto commands = drain_commands(*saved);
    ASSERT_FALSE(commands.empty());
    EXPECT_EQ(commands.front().src_addr, b.transmitter());
    EXPECT_EQ(commands.front().channel, b.channel());

    // A second blind can share the same transmitter and channel.
    auto other = cfg;
    other.dst_address++;
    auto *peer = restored.upsert(other);
    ASSERT_NE(peer, nullptr);
    ASSERT_TRUE(restored.add_control_link(*peer, c));
    ASSERT_TRUE(restored.remove_control_link(*saved, c));
    ASSERT_TRUE(restored.remove_control_link(*saved, c));
    EXPECT_FALSE(restored.remove_control_link(*saved, b));
    DeviceRegistry again;
    again.set_nvs_enabled(true);
    again.restore_all();
    saved = again.find(cfg.dst_address, DeviceType::COVER);
    peer = again.find(other.dst_address, DeviceType::COVER);
    ASSERT_NE(saved, nullptr);
    ASSERT_NE(peer, nullptr);
    EXPECT_FALSE(saved->has_control_link(c));
    EXPECT_TRUE(saved->has_control_link(d));
    EXPECT_TRUE(peer->has_control_link(c));
}

TEST_F(DeviceRegistryTest, StartupMigrationResumesAndKeepsDeletedBlindsDeleted) {
    const uint32_t key = esphome::fnv1_hash("elero_device");
    auto first = make_cover_config_ch(0xa00001, 1);
    auto second = make_cover_config_ch(0xa00002, 2);
    auto first_legacy = preferences_.make_preference<NvsDeviceConfig>(key);
    auto second_legacy = preferences_.make_preference<NvsDeviceConfig>(key + 1);
    ASSERT_TRUE(first_legacy.save(&first));
    ASSERT_TRUE(second_legacy.save(&second));
    // Simulate a reset after one slot was committed on the first boot.
    ASSERT_TRUE(DeviceRecordStore::save(0, first, {}));
    const auto committed = preferences_.blobs.at("v1_0");
    preferences_.fail_blob_save = true;
    registry_.set_nvs_enabled(true);
    registry_.restore_all();
    ASSERT_EQ(registry_.count_active(), 2u);
    ASSERT_EQ(preferences_.blobs.count("v1_1"), 0u);
    preferences_.fail_blob_save = false;
    DeviceRegistry retry;
    retry.set_nvs_enabled(true);
    retry.restore_all();
    ASSERT_EQ(preferences_.blobs.count("v1_1"), 1u);
    ASSERT_EQ(preferences_.blobs.at("v1_0"), committed);
    ASSERT_TRUE(retry.remove(first.dst_address, DeviceType::COVER));
    DeviceRegistry reboot;
    reboot.set_nvs_enabled(true);
    reboot.restore_all();
    ASSERT_EQ(reboot.count_active(), 1u);
    EXPECT_EQ(reboot.find(first.dst_address, DeviceType::COVER), nullptr);
    auto *survivor = reboot.find(second.dst_address, DeviceType::COVER);
    ASSERT_NE(survivor, nullptr);
    EXPECT_EQ(survivor->command_link(), ControlLink::from(second.src_address, 2));
    NvsDeviceConfig original{};
    ASSERT_TRUE(first_legacy.load(&original));
    EXPECT_EQ(original.dst_address, first.dst_address);
}

TEST_F(DeviceRegistryTest, UnreadableSlotPreventsDuplicateEnrollmentAndRecoversOnRestart) {
    auto cfg = make_cover_config_ch(0x040506, 1, 0xb00001);
    ASSERT_TRUE(DeviceRecordStore::save(0, cfg, {}));
    auto &record = preferences_.blobs.at("v1_0");
    const auto original = record;
    record.pop_back();  // The record cannot be decoded on this boot.
    registry_.set_nvs_enabled(true);
    registry_.restore_all();
    EXPECT_FALSE(registry_.can_save_devices());
    EXPECT_EQ(registry_.upsert(cfg), nullptr);
    EXPECT_EQ(registry_.record_learned_link(cfg.dst_address, ControlLink::from(1, 3)), nullptr);
    record = original;
    DeviceRegistry reboot;
    reboot.set_nvs_enabled(true);
    reboot.restore_all();
    ASSERT_TRUE(reboot.can_save_devices());
    ASSERT_NE(reboot.record_learned_link(cfg.dst_address, ControlLink::from(1, 3)), nullptr);
    EXPECT_EQ(reboot.count_active(DeviceType::COVER), 1u);
}

TEST_F(DeviceRegistryTest, DuplicateStoredIdentityKeepsBothRecordsForRecovery) {
    auto first = make_cover_config_ch(0x040506, 1, 0xb00001);
    auto second = make_cover_config_ch(first.dst_address, 3, 1);
    ASSERT_TRUE(DeviceRecordStore::save(0, first, {}));
    ASSERT_TRUE(DeviceRecordStore::save(1, second, {}));
    const auto blobs = preferences_.blobs;
    registry_.set_nvs_enabled(true);
    registry_.restore_all();
    EXPECT_FALSE(registry_.can_save_devices());
    EXPECT_EQ(registry_.count_active(DeviceType::COVER), 1u);
    EXPECT_FALSE(registry_.remove(first.dst_address, DeviceType::COVER));
    EXPECT_EQ(preferences_.blobs.at("v1_0"), blobs.at("v1_0"));
    EXPECT_EQ(preferences_.blobs.at("v1_1"), blobs.at("v1_1"));
}

TEST_F(DeviceRegistryTest, PairingNeedsDurableStorageAndRemoteCommandsStayOutOfTheSender) {
    EXPECT_EQ(registry_.record_learned_link(0x040506, ControlLink::from(1, 3)), nullptr);
    NvsDeviceConfig cfg{};
    cfg.type = DeviceType::REMOTE;
    cfg.dst_address = 0x040506;
    auto *remote = registry_.upsert(cfg);
    ASSERT_NE(remote, nullptr);
    EXPECT_FALSE(registry_.command_device(*remote, packet::command::STOP));
    EXPECT_FALSE(remote->sender.is_busy());
}

TEST_F(DeviceRegistryTest, CompleteFirstEnrollmentCreatesCoverWithLearnedLink) {
    registry_.set_nvs_enabled(true);
    registry_.restore_all();
    Device *dev = registry_.record_learned_link(0x112233, ControlLink::from(0xCB52A4, 1));
    ASSERT_NE(dev, nullptr);
    EXPECT_EQ(dev->config.dst_address, 0x112233u);
    EXPECT_EQ(dev->command_link(), ControlLink::from(0xCB52A4, 1));
    EXPECT_TRUE(dev->has_control_link(ControlLink::from(0xCB52A4, 1)));
    EXPECT_EQ(registry_.find(0x112233, DeviceType::COVER), dev);
}

TEST_F(DeviceRegistryTest, CompleteFirstEnrollmentAddsLinkToKnownCover) {
    registry_.set_nvs_enabled(true);
    registry_.restore_all();
    Device *cover = registry_.upsert(make_cover_config(0x112233));  // route 0xF0D008 ch4
    ASSERT_NE(cover, nullptr);
    Device *same = registry_.record_learned_link(0x112233, ControlLink::from(0xCB52A4, 1));
    EXPECT_EQ(same, cover);  // no duplicate device
    EXPECT_EQ(cover->command_link(), ControlLink::from(0xF0D008, 4));  // route preserved
    EXPECT_TRUE(cover->has_control_link(ControlLink::from(0xCB52A4, 1)));
}

TEST_F(DeviceRegistryTest, ForgetControlLinkRemovesItEverywhere) {
    registry_.set_nvs_enabled(true);
    registry_.restore_all();
    Device *a = registry_.upsert(make_cover_config(0x111111, "A"));
    Device *b = registry_.upsert(make_cover_config(0x222222, "B"));
    ASSERT_NE(a, nullptr); ASSERT_NE(b, nullptr);
    const auto shared = ControlLink::from(0xCB52A4, 1);
    ASSERT_TRUE(registry_.add_control_link(*a, shared));
    ASSERT_TRUE(registry_.add_control_link(*b, shared));
    std::vector<uint32_t> unsaved;
    EXPECT_TRUE(registry_.forget_control_link(shared, unsaved));
    EXPECT_TRUE(unsaved.empty());
    EXPECT_FALSE(a->has_control_link(shared));
    EXPECT_FALSE(b->has_control_link(shared));
    // Routes were untouched (both covers keep their own command links).
    EXPECT_EQ(a->command_link(), ControlLink::from(0xF0D008, 4));
    EXPECT_EQ(b->command_link(), ControlLink::from(0xF0D008, 4));
}

TEST_F(DeviceRegistryTest, RemovingSelectedRoutePreservesAlternateLinkWithoutSelectingIt) {
    registry_.set_nvs_enabled(true);
    registry_.restore_all();
    Device *cover = registry_.upsert(make_cover_config(0x112233));
    ASSERT_NE(cover, nullptr);
    ASSERT_TRUE(registry_.add_control_link(*cover, ControlLink::from(0xCB52A4, 1)));
    const auto route = cover->command_link();
    std::vector<uint32_t> unsaved;
    EXPECT_TRUE(registry_.forget_control_link(route, unsaved));
    EXPECT_TRUE(unsaved.empty());
    EXPECT_FALSE(cover->command_link().valid());
    EXPECT_TRUE(cover->has_control_link(ControlLink::from(0xCB52A4, 1)));
    EXPECT_FALSE(registry_.command_cover(*cover, packet::command::UP));
    EXPECT_FALSE(registry_.step_cover(*cover, true));
    EXPECT_FALSE(cover->has_control_link(route));
}

TEST_F(DeviceRegistryTest, RemovingSoleRoutePreservesCoverAndAllowsPairing) {
    registry_.set_nvs_enabled(true);
    registry_.restore_all();
    Device *cover = registry_.upsert(make_cover_config(0x112233));
    ASSERT_NE(cover, nullptr);
    const auto sole = cover->command_link();
    std::vector<uint32_t> unsaved;
    EXPECT_TRUE(registry_.forget_control_link(sole, unsaved));
    EXPECT_TRUE(unsaved.empty());
    EXPECT_FALSE(cover->command_link().valid());
    EXPECT_TRUE(cover->control_links().empty());
    const auto replacement = ControlLink::from(sole.transmitter(), 3);
    ASSERT_EQ(registry_.record_learned_link(cover->config.dst_address, replacement), cover);
    EXPECT_EQ(cover->command_link(), replacement);
}

TEST_F(DeviceRegistryTest, ChannelZeroConfigPersistsAndSends) {
    registry_.set_nvs_enabled(true);
    registry_.restore_all();
    constexpr uint32_t address = 0x040506;
    ASSERT_NE(registry_.upsert(make_cover_config_ch(address, 0, 0x010203)), nullptr);
    const auto additional = ControlLink::from(0xb00001, 3);
    ASSERT_NE(registry_.record_learned_link(address, additional), nullptr);
    DeviceRegistry reboot;
    reboot.set_nvs_enabled(true);
    reboot.restore_all();
    auto *cover = reboot.find(address, DeviceType::COVER);
    ASSERT_NE(cover, nullptr);
    EXPECT_TRUE(cover->has_control_link(additional));
    ASSERT_TRUE(reboot.command_cover(*cover, pkt::command::STOP));
    auto sent = drain_commands(*cover);
    ASSERT_FALSE(sent.empty());
    EXPECT_EQ(sent.front().src_addr, 0x010203);
    EXPECT_EQ(sent.front().channel, 0);
}

TEST_F(DeviceRegistryTest, FailedPairingWritePreservesBothLinksUntilRetry) {
    registry_.set_nvs_enabled(true);
    registry_.restore_all();
    constexpr uint32_t receiver = 0x040506;
    const auto gateway = ControlLink::from(0x010203, 3);
    const auto handheld = ControlLink::from(0xb00001, 2);
    preferences_.fail_blob_save = true;
    EXPECT_EQ(registry_.record_learned_link(receiver, gateway, handheld), nullptr);
    EXPECT_EQ(registry_.find(receiver, DeviceType::COVER), nullptr);
    preferences_.fail_blob_save = false;
    ASSERT_NE(registry_.record_learned_link(receiver, gateway, handheld), nullptr);
    DeviceRegistry reboot;
    reboot.set_nvs_enabled(true);
    reboot.restore_all();
    auto *cover = reboot.find(receiver, DeviceType::COVER);
    ASSERT_NE(cover, nullptr);
    EXPECT_EQ(cover->command_link(), gateway);
    EXPECT_TRUE(cover->has_control_link(handheld));
}

TEST_F(DeviceRegistryTest, FailedSharedRemovalIdentifiesReceiverForLocalRepair) {
    registry_.set_nvs_enabled(true);
    registry_.restore_all();
    const auto shared = ControlLink::from(0xf0d008, 4);
    auto *a = registry_.upsert(make_cover_config(0x111111));
    auto *b = registry_.upsert(make_cover_config(0x222222));
    ASSERT_NE(a, nullptr);
    ASSERT_NE(b, nullptr);
    struct FailSecondWrite : MockAdapter {
        void on_config_changed(const Device &) override { esphome::global_preferences->fail_blob_save = true; }
    } fault;
    registry_.add_adapter(&fault);
    std::vector<uint32_t> unsaved;
    EXPECT_FALSE(registry_.forget_control_link(shared, unsaved));
    EXPECT_EQ(unsaved, std::vector<uint32_t>{0x222222});
    EXPECT_FALSE(a->has_control_link(shared));
    EXPECT_TRUE(b->has_control_link(shared));

    preferences_.fail_blob_save = false;
    DeviceRegistry reboot;
    reboot.set_nvs_enabled(true);
    reboot.restore_all();
    auto *remaining = reboot.find(0x222222, DeviceType::COVER);
    ASSERT_NE(remaining, nullptr);
    auto repaired = remaining->config;
    repaired.src_address = 0;
    repaired.channel = 0;
    ASSERT_NE(reboot.upsert(repaired, ControlLinks{}), nullptr);
    EXPECT_FALSE(reboot.command_cover(*remaining, packet::command::UP));
    EXPECT_TRUE(drain_commands(*remaining).empty());
}

TEST_F(DeviceRegistryTest, ExplicitRouteEditsAndBackupRoundTripPreserveLinks) {
    auto cfg = make_cover_config_ch(0xA00001, 1);
    cfg.src_address = 0xB00001;
    const auto b = ControlLink::from(cfg.src_address, cfg.channel);
    ASSERT_NE(registry_.upsert(cfg), nullptr);
    cfg.src_address = 0xC00002; cfg.channel = 2;
    ASSERT_NE(registry_.upsert(cfg), nullptr);
    const auto c = ControlLink::from(cfg.src_address, cfg.channel);
    cfg.src_address = 0xD00003; cfg.channel = 3;
    const auto d = ControlLink::from(cfg.src_address, cfg.channel);
    auto *cover = registry_.upsert(cfg);
    ASSERT_NE(cover, nullptr);
    EXPECT_TRUE(cover->has_control_link(b));
    EXPECT_TRUE(cover->has_control_link(c));
    EXPECT_EQ(cover->command_link(), d);

    JsonDocument backup;
    write_control_links(backup.to<JsonObject>(), *cover);
    std::string wire;
    serializeJson(backup, wire);
    JsonDocument incoming;
    ASSERT_FALSE(deserializeJson(incoming, wire));
    std::optional<ControlLinks> links;
    std::string error;
    ASSERT_TRUE(read_control_links(incoming.as<JsonObject>(), cfg, links, error)) << error;
    ASSERT_TRUE(links);
    ASSERT_EQ(links->size(), 3u);
    DeviceRegistry imported;
    cover = imported.upsert(cfg, links);
    ASSERT_NE(cover, nullptr);
    EXPECT_TRUE(cover->has_control_link(b));
    EXPECT_TRUE(cover->has_control_link(c));
    EXPECT_EQ(cover->command_link(), d);
    links->erase(std::find(links->begin(), links->end(), d));
    EXPECT_EQ(imported.upsert(cfg, links), nullptr);
    EXPECT_EQ(cover->command_link(), d);

    incoming["links"][0]["channel"] = 256;
    EXPECT_FALSE(read_control_links(incoming.as<JsonObject>(), cfg, links, error));

    // Restore a single-route backup over this cover. The backup is authoritative.
    incoming.remove("links");
    ASSERT_TRUE(read_control_links(incoming.as<JsonObject>(), cfg, links, error));
    ASSERT_EQ(imported.upsert(cfg, snapshot_control_links(cfg, std::move(links))), cover);
    EXPECT_EQ(cover->control_links(), ControlLinks{d});
}

TEST_F(DeviceRegistryTest, FailedLinkWriteAndReusedSlotKeepTheirOwnConfiguration) {
    registry_.set_nvs_enabled(true);
    registry_.restore_all();
    auto *cover = add_cover();
    ASSERT_NE(cover, nullptr);
    const auto link = ControlLink::from(0xBACA01, 3);
    preferences_.fail_blob_save = true;
    EXPECT_FALSE(registry_.add_control_link(*cover, link));
    EXPECT_FALSE(cover->has_control_link(link));
    preferences_.fail_blob_save = false;
    ASSERT_TRUE(registry_.add_control_link(*cover, link));
    const auto address = cover->config.dst_address;
    ASSERT_TRUE(registry_.remove(address, DeviceType::COVER));
    DeviceRegistry restored;
    restored.set_nvs_enabled(true);
    restored.restore_all();
    EXPECT_EQ(restored.count_active(), 0u);
    auto *replacement = restored.upsert(make_cover_config_ch(address + 1, 2));
    ASSERT_NE(replacement, nullptr);
    EXPECT_FALSE(replacement->has_control_link(link));
    DeviceRegistry again;
    again.set_nvs_enabled(true);
    again.restore_all();
    EXPECT_EQ(again.find(address, DeviceType::COVER), nullptr);
    ASSERT_NE(again.find(address + 1, DeviceType::COVER), nullptr);
    EXPECT_FALSE(again.find(address + 1, DeviceType::COVER)->has_control_link(link));
}

TEST_F(DeviceRegistryTest, CommandGroup_TwoCovers_EnqueuesAndNotifies) {
    auto *dev1 = registry_.upsert(make_cover_config_ch(0xA00001, 1));
    auto *dev2 = registry_.upsert(make_cover_config_ch(0xA00002, 3));
    ASSERT_NE(dev1, nullptr);
    ASSERT_NE(dev2, nullptr);
    adapter_.clear();

    Device *devs[] = {dev1, dev2};
    registry_.command_group(devs, 2, pkt::command::UP);

    // Both devices should have state_changed notifications
    EXPECT_GE(adapter_.state_changed.size(), 2u);

    // Lead device should have the group command queued
    EXPECT_TRUE(dev1->sender.has_pending_commands());

    // Each device should have a CHECK queued
    EXPECT_TRUE(dev2->sender.has_pending_commands());
}

TEST_F(DeviceRegistryTest, CommandGroup_UpdatesFSMs) {
    auto *dev1 = registry_.upsert(make_cover_config_ch(0xA00001, 1));
    auto *dev2 = registry_.upsert(make_cover_config_ch(0xA00002, 3));
    adapter_.clear();

    Device *devs[] = {dev1, dev2};
    registry_.command_group(devs, 2, pkt::command::DOWN);

    // Both covers should be in Closing state
    auto &cover1 = std::get<CoverDevice>(dev1->logic);
    auto &cover2 = std::get<CoverDevice>(dev2->logic);
    EXPECT_TRUE(std::holds_alternative<cover_sm::Closing>(cover1.state));
    EXPECT_TRUE(std::holds_alternative<cover_sm::Closing>(cover2.state));
    EXPECT_EQ(cover1.last_direction, cover_sm::Operation::CLOSING);
    EXPECT_EQ(cover2.last_direction, cover_sm::Operation::CLOSING);
}

TEST_F(DeviceRegistryTest, CommandGroup_StopClearsTarget) {
    auto *dev1 = registry_.upsert(make_cover_config_ch(0xA00001, 1));
    auto *dev2 = registry_.upsert(make_cover_config_ch(0xA00002, 3));

    // First start movement
    Device *devs[] = {dev1, dev2};
    registry_.command_group(devs, 2, pkt::command::UP);

    // Then stop
    adapter_.clear();
    registry_.command_group(devs, 2, pkt::command::STOP);

    auto &cover1 = std::get<CoverDevice>(dev1->logic);
    auto &cover2 = std::get<CoverDevice>(dev2->logic);
    EXPECT_EQ(cover1.target_position, cover_sm::NO_TARGET);
    EXPECT_EQ(cover2.target_position, cover_sm::NO_TARGET);
}

TEST_F(DeviceRegistryTest, CommandGroup_QueuesRecipientsWithoutMutatingTemplate) {
    auto *dev1 = registry_.upsert(make_cover_config_ch(0xA00001, 1));
    auto *dev2 = registry_.upsert(make_cover_config_ch(0xA00002, 3));

    Device *devs[] = {dev1, dev2};
    registry_.command_group(devs, 2, pkt::command::UP);

    EXPECT_EQ(dev1->sender.command().num_dests, 0);
    const auto commands = drain_commands(*dev1);
    ASSERT_EQ(commands.size(), 4u);  // Three group presses, one targeted CHECK.
    const auto &cmd = commands.front();
    EXPECT_EQ(cmd.num_dests, 2);
    EXPECT_EQ(cmd.frame_data[0], 1);
    EXPECT_EQ(cmd.frame_data[1], 3);
    EXPECT_EQ(commands.back().type, pkt::msg_type::COMMAND);
    EXPECT_EQ(commands.back().num_dests, 0);
}

TEST_F(DeviceRegistryTest, CommandGroup_EnqueueFailureDoesNotChangeState) {
    auto *dev1 = registry_.upsert(make_cover_config_ch(0xA00001, 1));
    auto *dev2 = registry_.upsert(make_cover_config_ch(0xA00002, 3));
    ASSERT_NE(dev1, nullptr);
    ASSERT_NE(dev2, nullptr);

    for (int i = 0; i < pkt::limits::MAX_COMMAND_QUEUE; ++i) {
        uint8_t queued = (i % 2 == 0) ? pkt::command::UP : pkt::command::DOWN;
        ASSERT_TRUE(dev1->sender.enqueue(queued));
    }

    adapter_.clear();
    Device *devs[] = {dev1, dev2};
    EXPECT_FALSE(registry_.command_group(devs, 2, pkt::command::UP));

    EXPECT_TRUE(adapter_.state_changed.empty());
    EXPECT_EQ(dev1->sender.command().num_dests, 0);
    EXPECT_EQ(dev2->sender.queue_size(), 0u);
}

TEST_F(DeviceRegistryTest, CommandGroup_BackToBackGroupsAndIndividualKeepTheirTargets) {
    auto *a = registry_.upsert(make_cover_config_ch(0xA00001, 1));
    auto *b = registry_.upsert(make_cover_config_ch(0xA00002, 2));
    auto *c = registry_.upsert(make_cover_config_ch(0xA00003, 3));
    Device *first[] = {a, b};
    Device *second[] = {a, c};
    ASSERT_TRUE(registry_.command_group(first, 2, pkt::command::UP));
    ASSERT_TRUE(registry_.command_group(second, 2, pkt::command::DOWN));
    ASSERT_TRUE(registry_.command_cover(*a, pkt::command::UP));
    const auto commands = drain_commands(*a);
    ASSERT_EQ(commands.size(), 12u);
    for (size_t i = 0; i < commands.size(); ++i) {
        const auto &cmd = commands[i];
        if (i % 4 == 3) {
            EXPECT_EQ(cmd.type, pkt::msg_type::COMMAND);
            EXPECT_EQ(cmd.num_dests, 0);
        } else if (i < 8) {
            EXPECT_EQ(cmd.payload[4], i < 4 ? pkt::command::UP : pkt::command::DOWN);
            EXPECT_EQ(cmd.num_dests, 2);
            EXPECT_EQ(cmd.frame_data[0], 1);
            EXPECT_EQ(cmd.frame_data[1], i < 4 ? 2 : 3);
        } else {
            EXPECT_EQ(cmd.num_dests, 0);
            EXPECT_EQ(cmd.channel, 1);
        }
    }
}

TEST_F(DeviceRegistryTest, CommandGroup_RejectsCountBelow2) {
    auto *dev1 = registry_.upsert(make_cover_config_ch(0xA00001, 1));
    adapter_.clear();

    Device *devs[] = {dev1};
    registry_.command_group(devs, 1, pkt::command::UP);

    // Should not have notified anything
    EXPECT_TRUE(adapter_.state_changed.empty());
}

TEST_F(DeviceRegistryTest, GroupStopCancelsOverlappingGroupsAndPreservesOtherTargets) {
    auto *a = registry_.upsert(make_cover_config_ch(0xA00001, 1));
    auto *b = registry_.upsert(make_cover_config_ch(0xA00002, 2));
    auto *c = registry_.upsert(make_cover_config_ch(0xA00003, 3));
    auto *unrelated = registry_.upsert(make_cover_config_ch(0xA00004, 1, 0xABCDEF));
    Device *first[] = {a, b};
    Device *second[] = {b, c};
    Device *stopped[] = {a, c};
    ASSERT_TRUE(registry_.command_group(first, 2, pkt::command::UP));
    ASSERT_TRUE(registry_.command_group(second, 2, pkt::command::DOWN));
    ASSERT_TRUE(registry_.command_cover(*unrelated, pkt::command::UP));
    ASSERT_TRUE(registry_.command_group(stopped, 2, pkt::command::STOP));

    for (auto *dev : {a, b, c}) {
        const auto commands = drain_commands(*dev);
        ASSERT_FALSE(commands.empty());
        if (dev != b) {
            EXPECT_EQ(commands.front().payload[4], pkt::command::STOP);
            EXPECT_EQ(commands.front().type, pkt::msg_type::COMMAND);
            EXPECT_EQ(commands.front().dst_addr, dev->config.dst_address);
        }
        for (const auto &cmd : commands) {
            if (cmd.type != pkt::msg_type::BUTTON) continue;
            // Only B's un-cancelled movement remains, even in A's sender.
            EXPECT_EQ(cmd.num_dests, 1);
            EXPECT_EQ(cmd.channel, 2);
            EXPECT_EQ(cmd.frame_data[0], 2);
            uint8_t frame[pkt::FIFO_LENGTH]{};
            ASSERT_GT(pkt::build_command_packet(cmd, frame), 0u);
            EXPECT_EQ(frame[17], 2);  // Remaining selector actually encoded on wire.
        }
    }
    const auto commands = drain_commands(*unrelated);
    ASSERT_EQ(commands.size(), 4u);
    EXPECT_EQ(commands.front().payload[4], pkt::command::UP);
    EXPECT_EQ(commands.front().src_addr, 0xABCDEFu);
}

TEST_F(DeviceRegistryTest, IndividualStopPreemptsFullGroupQueueWithoutDroppingOtherChannels) {
    auto *a = registry_.upsert(make_cover_config_ch(0xA00001, 1));
    auto *b = registry_.upsert(make_cover_config_ch(0xA00002, 2));
    Device *members[] = {a, b};
    for (int i = 0; i < 5; ++i) {
        ASSERT_TRUE(registry_.command_group(members, 2, pkt::command::UP));
    }
    ASSERT_EQ(a->sender.queue_size(), pkt::limits::MAX_COMMAND_QUEUE);
    ASSERT_TRUE(registry_.command_cover(*a, pkt::command::STOP));
    ASSERT_TRUE(registry_.command_cover(*a, pkt::command::STOP));  // Repeated STOP stays bounded.
    const auto commands = drain_commands(*a);
    ASSERT_EQ(commands.size(), 19u);  // STOP x3, B's five presses x3, CHECK.
    EXPECT_EQ(commands.front().payload[4], pkt::command::STOP);
    for (const auto &cmd : commands) {
        if (cmd.type == pkt::msg_type::BUTTON) {
            EXPECT_EQ(cmd.channel, 2);
            EXPECT_EQ(cmd.num_dests, 1);
        }
    }
}

TEST_F(DeviceRegistryTest, StopAfterChannelUpdateDoesNotReplayOldMovement) {
    auto *dev = registry_.upsert(make_cover_config_ch(0xA00001, 1));
    ASSERT_TRUE(registry_.command_cover(*dev, pkt::command::UP));

    auto updated = dev->config;
    updated.channel = 2;
    ASSERT_EQ(registry_.upsert(updated), dev);
    ASSERT_TRUE(registry_.command_cover(*dev, pkt::command::STOP));

    const auto commands = drain_commands(*dev);
    ASSERT_EQ(commands.size(), 4u);  // STOP x3, CHECK.
    for (const auto &cmd : commands) {
        EXPECT_EQ(cmd.channel, 2);
        EXPECT_EQ(cmd.type, pkt::msg_type::COMMAND);
        EXPECT_NE(cmd.payload[4], pkt::command::UP);
    }
    EXPECT_EQ(commands.front().payload[4], pkt::command::STOP);
}

TEST_F(DeviceRegistryTest, SourceUpdateCancelsOldGroupTargetAndPreservesOtherMembers) {
    auto *lead = registry_.upsert(make_cover_config_ch(0xA00001, 1));
    auto *edited = registry_.upsert(make_cover_config_ch(0xA00002, 2));
    Device *members[] = {lead, edited};
    ASSERT_TRUE(registry_.command_group(members, 2, pkt::command::UP));

    // The old group request is already in flight when its member is edited.
    struct PendingHub {
        uint32_t attempt{0};
        bool request_tx(TxClient *client, const EleroCommand &) {
            attempt = client->begin_tx_attempt();
            return true;
        }
    } hub;
    mock_time_.advance(pkt::button::INTER_PACKET_MS);
    lead->sender.process_queue(mock_time_.millis(), &hub, "test");
    ASSERT_EQ(lead->sender.state(), CommandSender::State::TX_PENDING);

    auto updated = edited->config;
    updated.src_address = 0xABCDEF;
    ASSERT_EQ(registry_.upsert(updated), edited);
    lead->sender.complete_tx_attempt(hub.attempt, true);
    EXPECT_EQ(lead->sender.state(), CommandSender::State::WAIT_DELAY);
    ASSERT_TRUE(registry_.command_cover(*edited, pkt::command::STOP));

    const auto remaining = drain_commands(*lead);
    ASSERT_EQ(remaining.size(), 4u);  // Lead's UP x3, CHECK.
    for (const auto &cmd : remaining) {
        EXPECT_EQ(cmd.src_addr, lead->config.src_address);
        EXPECT_EQ(cmd.channel, 1);
        if (cmd.type == pkt::msg_type::BUTTON) {
            ASSERT_EQ(cmd.num_dests, 1);
            EXPECT_EQ(cmd.frame_data[0], 1);
        }
    }
    const auto stopped = drain_commands(*edited);
    ASSERT_EQ(stopped.size(), 4u);
    for (const auto &cmd : stopped) {
        EXPECT_EQ(cmd.src_addr, updated.src_address);
        EXPECT_EQ(cmd.type, pkt::msg_type::COMMAND);
        EXPECT_NE(cmd.payload[4], pkt::command::UP);
    }
    EXPECT_EQ(stopped.front().payload[4], pkt::command::STOP);
}

TEST_F(DeviceRegistryTest, RenamePreservesQueuedGroupMovement) {
    auto *lead = registry_.upsert(make_cover_config_ch(0xA00001, 1));
    auto *edited = registry_.upsert(make_cover_config_ch(0xA00002, 2));
    Device *members[] = {lead, edited};
    ASSERT_TRUE(registry_.command_group(members, 2, pkt::command::UP));

    auto updated = edited->config;
    updated.set_name("Renamed cover");
    ASSERT_EQ(registry_.upsert(updated), edited);

    const auto commands = drain_commands(*lead);
    ASSERT_EQ(commands.size(), 4u);
    EXPECT_EQ(commands.front().payload[4], pkt::command::UP);
    EXPECT_EQ(commands.front().num_dests, 2);
    EXPECT_EQ(commands.front().frame_data[0], 1);
    EXPECT_EQ(commands.front().frame_data[1], 2);
    EXPECT_EQ(drain_commands(*edited).size(), 1u);  // CHECK remains queued.
}

TEST_F(DeviceRegistryTest, GroupSelectorsAreDeduplicated) {
    auto *a = registry_.upsert(make_cover_config_ch(0xA00001, 1));
    auto *b = registry_.upsert(make_cover_config_ch(0xA00002, 1));
    Device *members[] = {a, b};
    ASSERT_TRUE(registry_.command_group(members, 2, pkt::command::UP));
    const auto commands = drain_commands(*a);
    ASSERT_EQ(commands.size(), 4u);
    EXPECT_EQ(commands.front().num_dests, 1);
    EXPECT_EQ(commands.front().channel, 1);
}

TEST_F(DeviceRegistryTest, SavedGroupReportsPartialQueueRejectionWithoutOptimisticStateForRejectedMembers) {
    auto *a = registry_.upsert(make_cover_config_ch(0xA00001, 1));
    auto *b = registry_.upsert(make_cover_config_ch(0xA00002, 2));
    auto *c = registry_.upsert(make_cover_config_ch(0xA00003, 3, 0xABCDEF));
    auto group = make_group_config("partial", "Partial", {0xA00001, 0xA00002, 0xA00003});
    ASSERT_NE(registry_.upsert_group(group), nullptr);
    for (int i = 0; i < pkt::limits::MAX_COMMAND_QUEUE; ++i) {
        ASSERT_TRUE(a->sender.enqueue(i % 2 ? pkt::command::DOWN : pkt::command::UP));
    }
    const auto old_state = std::get<CoverDevice>(a->logic).state.index();
    adapter_.clear();
    std::string error;
    EXPECT_FALSE(registry_.command_saved_group("partial", pkt::command::UP, &error));
    EXPECT_NE(error.find("queue full"), std::string::npos);
    EXPECT_EQ(std::get<CoverDevice>(a->logic).state.index(), old_state);
    EXPECT_EQ(b->sender.queue_size(), 0u);
    EXPECT_EQ(c->sender.queue_size(), 2u);  // Other remote still admitted.
    ASSERT_EQ(adapter_.state_changed.size(), 1u);

    // The same failure must propagate through a single-member remote bucket.
    auto config = b->config;
    config.src_address = 0x123456;
    registry_.upsert(config);
    EXPECT_FALSE(registry_.command_saved_group("partial", pkt::command::UP, &error));
    EXPECT_EQ(std::get<CoverDevice>(a->logic).state.index(), old_state);
}

TEST_F(DeviceRegistryTest, CommandGroup_RejectsNullDevices) {
    adapter_.clear();
    registry_.command_group(nullptr, 2, pkt::command::UP);
    EXPECT_TRUE(adapter_.state_changed.empty());
}

TEST_F(DeviceRegistryTest, CommandGroup_RejectsMixedSrcAddress) {
    auto *dev1 = registry_.upsert(make_cover_config_ch(0xA00001, 1, 0xF0D008));
    auto *dev2 = registry_.upsert(make_cover_config_ch(0xA00002, 3, 0xDEAD00));
    adapter_.clear();

    Device *devs[] = {dev1, dev2};
    registry_.command_group(devs, 2, pkt::command::UP);

    // Should reject — different src_address
    EXPECT_TRUE(adapter_.state_changed.empty());
}

TEST_F(DeviceRegistryTest, CommandGroup_RejectsLightDevice) {
    auto *dev1 = registry_.upsert(make_cover_config_ch(0xA00001, 1));
    auto *dev2 = add_light(0xC41A2B);
    adapter_.clear();

    Device *devs[] = {dev1, dev2};
    registry_.command_group(devs, 2, pkt::command::UP);

    // Should reject — dev2 is not a cover
    EXPECT_TRUE(adapter_.state_changed.empty());
}

TEST_F(DeviceRegistryTest, UpsertGroup_AcceptsSameTypeDeviceIds) {
    ASSERT_NE(registry_.upsert(make_cover_config_ch(0xA00001, 1)), nullptr);
    ASSERT_NE(registry_.upsert(make_cover_config_ch(0xA00002, 3)), nullptr);

    auto group = make_group_config("grp_test", "Test Group", {0xA00001, 0xA00002});
    std::string error;
    auto *saved = registry_.upsert_group(group, &error);

    ASSERT_NE(saved, nullptr) << error;
    EXPECT_EQ(registry_.count_groups(), 1u);
    EXPECT_STREQ(saved->id, "grp_test");
    EXPECT_EQ(saved->member_count, 2);
    ASSERT_EQ(adapter_.group_upserted.size(), 1u);
    EXPECT_EQ(adapter_.group_upserted[0], "grp_test");
}

TEST_F(DeviceRegistryTest, UpsertGroup_RejectsMixedDeviceTypes) {
    ASSERT_NE(registry_.upsert(make_cover_config(0xA00001)), nullptr);
    ASSERT_NE(registry_.upsert(make_light_config(0xB00002)), nullptr);

    auto group = make_group_config("grp_mixed", "Mixed", {0xA00001, 0xB00002});
    std::string error;

    EXPECT_EQ(registry_.upsert_group(group, &error), nullptr);
    EXPECT_EQ(registry_.count_groups(), 0u);
    EXPECT_NE(error.find("mix"), std::string::npos);
}

TEST_F(DeviceRegistryTest, CommandSavedGroup_PartitionsByRemote) {
    auto cfg1 = make_cover_config_ch(0xA00001, 1);
    cfg1.src_address = 0x111111;
    auto cfg2 = make_cover_config_ch(0xA00002, 3);
    cfg2.src_address = 0x111111;
    auto cfg3 = make_cover_config_ch(0xA00003, 5);
    cfg3.src_address = 0x222222;
    auto *dev1 = registry_.upsert(cfg1);
    auto *dev2 = registry_.upsert(cfg2);
    auto *dev3 = registry_.upsert(cfg3);
    ASSERT_NE(dev1, nullptr);
    ASSERT_NE(dev2, nullptr);
    ASSERT_NE(dev3, nullptr);

    auto group = make_group_config("grp_multi", "Multi", {0xA00001, 0xA00002, 0xA00003});
    std::string error;
    ASSERT_NE(registry_.upsert_group(group, &error), nullptr) << error;
    adapter_.clear();

    EXPECT_TRUE(registry_.command_saved_group("grp_multi", pkt::command::UP, &error)) << error;

    const auto first = drain_commands(*dev1);
    const auto second = drain_commands(*dev3);
    ASSERT_EQ(first.size(), 4u);
    ASSERT_EQ(second.size(), 4u);
    EXPECT_EQ(first.front().num_dests, 2);
    EXPECT_EQ(first.front().frame_data[0], 1);
    EXPECT_EQ(first.front().frame_data[1], 3);
    EXPECT_EQ(second.front().num_dests, 0);
    EXPECT_GE(adapter_.state_changed.size(), 3u);
}

TEST_F(DeviceRegistryTest, RestoreGroupAfterDeviceDeletionReachedFlashFirst) {
    const uint32_t kept = 0xA00001;
    const uint32_t deleted = 0xA00002;
    restore_saved_devices({make_cover_config(kept)});
    auto stale = make_group_config("pair", "Pair", {kept, deleted});
    auto saved = preferences_.make_preference<NvsGroupConfig>(esphome::fnv1_hash(nvs_pref_key::GROUP));
    ASSERT_TRUE(saved.save(&stale));

    DeviceRegistry reboot;
    reboot.set_nvs_enabled(true);
    reboot.restore_all();
    const auto *group = reboot.find_group("pair");
    ASSERT_NE(group, nullptr);
    EXPECT_EQ(group->member_count, 1u);
    EXPECT_EQ(group->device_ids[0], kept);
    ASSERT_TRUE(saved.load(&stale));
    EXPECT_EQ(stale.member_count, 1u);
}

TEST_F(DeviceRegistryTest, GroupMembersWithoutRoutesDoNotCountTowardRadioPacketLimit) {
    auto group = make_group_config("all", "All", {});
    for (uint32_t i = 0; i <= pkt::GROUP_MAX_DESTS; ++i) {
        auto config = make_cover_config_ch(0xA00001 + i, 0, 0);
        ASSERT_NE(registry_.upsert(config), nullptr);
        group.device_ids[group.member_count++] = config.dst_address;
    }
    ASSERT_NE(registry_.upsert_group(group), nullptr);
    EXPECT_FALSE(registry_.command_saved_group("all", pkt::command::UP));
}

TEST_F(DeviceRegistryTest, RemoveDevice_PrunesSavedGroups) {
    ASSERT_NE(registry_.upsert(make_cover_config_ch(0xA00001, 1)), nullptr);
    ASSERT_NE(registry_.upsert(make_cover_config_ch(0xA00002, 3)), nullptr);
    ASSERT_NE(registry_.upsert(make_cover_config_ch(0xA00003, 5)), nullptr);
    auto group = make_group_config("grp_prune", "Prune", {0xA00001, 0xA00002, 0xA00003});
    std::string error;
    ASSERT_NE(registry_.upsert_group(group, &error), nullptr) << error;
    adapter_.clear();

    EXPECT_TRUE(registry_.remove(0xA00003, DeviceType::COVER));

    const auto *saved = registry_.find_group("grp_prune");
    ASSERT_NE(saved, nullptr);
    EXPECT_EQ(saved->member_count, 2);
    ASSERT_EQ(adapter_.group_upserted.size(), 1u);
    EXPECT_EQ(adapter_.group_upserted[0], "grp_prune");
}

// ═══════════════════════════════════════════════════════════════════════════════
// Hub name override (NvsHubConfig)
// ═══════════════════════════════════════════════════════════════════════════════

TEST_F(DeviceRegistryTest, HubName_DefaultUsedWhenNoOverride) {
    registry_.set_default_hub_name("Elero Gateway");
    EXPECT_EQ(registry_.hub_display_name(), "Elero Gateway");
}

TEST_F(DeviceRegistryTest, HubName_OverrideTakesPrecedenceOverDefault) {
    registry_.set_default_hub_name("Elero Gateway");
    registry_.init_preferences();  // Activate NVS persistence path
    adapter_.clear();

    EXPECT_TRUE(registry_.set_hub_name_override("Living Room"));
    EXPECT_EQ(registry_.hub_display_name(), "Living Room");
    EXPECT_EQ(adapter_.hub_config_changed, 1);
}

TEST_F(DeviceRegistryTest, HubName_EmptyOverrideFallsBackToDefault) {
    registry_.set_default_hub_name("Elero Gateway");
    registry_.init_preferences();
    registry_.set_hub_name_override("Living Room");
    adapter_.clear();

    EXPECT_TRUE(registry_.set_hub_name_override(""));
    EXPECT_EQ(registry_.hub_display_name(), "Elero Gateway");
    EXPECT_EQ(adapter_.hub_config_changed, 1);
}

TEST_F(DeviceRegistryTest, HubName_IdenticalOverrideIsNoOp) {
    registry_.set_default_hub_name("Elero Gateway");
    registry_.init_preferences();
    registry_.set_hub_name_override("Living Room");
    adapter_.clear();

    EXPECT_FALSE(registry_.set_hub_name_override("Living Room"));
    EXPECT_EQ(adapter_.hub_config_changed, 0);  // No notification on no-op
}

TEST_F(DeviceRegistryTest, HubName_TruncatedToNvsBufferSize) {
    registry_.init_preferences();
    // 40 chars, NVS_HUB_NAME_MAX = 32 → max payload 31 chars + NUL.
    std::string long_name(40, 'A');
    EXPECT_TRUE(registry_.set_hub_name_override(long_name));
    EXPECT_EQ(registry_.hub_display_name().size(), NVS_HUB_NAME_MAX - 1);
    EXPECT_EQ(registry_.hub_display_name(), std::string(NVS_HUB_NAME_MAX - 1, 'A'));
}

TEST_F(DeviceRegistryTest, HubName_SetDefaultDoesNotOverrideExistingOverride) {
    registry_.init_preferences();
    registry_.set_hub_name_override("Living Room");

    // YAML default arrives later (e.g. set_default_hub_name called during adapter setup
    // after init_preferences has already loaded the override from NVS).
    registry_.set_default_hub_name("Elero Gateway");
    EXPECT_EQ(registry_.hub_display_name(), "Living Room");
}

// hub_default_name() / has_hub_name_override() are used by export_config to
// decide whether to include `hub.name_override` in the snapshot envelope.
TEST_F(DeviceRegistryTest, HubName_DefaultNameAccessor) {
    registry_.set_default_hub_name("Elero Gateway");
    EXPECT_EQ(registry_.hub_default_name(), "Elero Gateway");
    EXPECT_FALSE(registry_.has_hub_name_override());
}

TEST_F(DeviceRegistryTest, HubName_HasOverrideReflectsState) {
    registry_.set_default_hub_name("Elero Gateway");
    registry_.init_preferences();
    EXPECT_FALSE(registry_.has_hub_name_override());

    registry_.set_hub_name_override("Living Room");
    EXPECT_TRUE(registry_.has_hub_name_override());

    registry_.set_hub_name_override("");
    EXPECT_FALSE(registry_.has_hub_name_override());
}

// Step receiver controls: check the emitted wire format, not only enum values.
TEST_F(DeviceRegistryTest, StepMode_OpenCloseUseTargetedContinuousCommands) {
    auto config = make_cover_config(0xA831E5);
    config.set_step_mode(true);
    auto *dev = registry_.upsert(config);
    for (const auto command : {pkt::command::UP, pkt::command::DOWN}) {
        ASSERT_TRUE(registry_.command_cover(*dev, command));
        const auto emitted = drain_commands(*dev);
        ASSERT_EQ(emitted.size(), 4u);
        for (size_t i = 0; i < 3; ++i) {
            const auto &tx = emitted[i];
            EXPECT_EQ(tx.type, 0x6a);
            EXPECT_EQ(tx.type2, 0x10);
            EXPECT_EQ(tx.hop, 0x00);
            EXPECT_EQ(tx.num_dests, 0);
            uint8_t frame[64]{};
            const size_t length = pkt::build_command_packet(tx, frame);
            ASSERT_EQ(length, 30u);
            EXPECT_EQ(frame[16], 1);  // One full 24-bit destination, not a selector.
            EXPECT_EQ(frame[17], 0xa8);
            EXPECT_EQ(frame[18], 0x31);
            EXPECT_EQ(frame[19], 0xe5);
            frame[length] = 100;
            frame[length + 1] = 0x80;
            const auto decoded = pkt::parse_packet(frame, length + 2);
            ASSERT_TRUE(decoded.valid);
            EXPECT_EQ(decoded.command, command == pkt::command::UP ? 0x21 : 0x41);
        }
        EXPECT_EQ(emitted.back().type, 0x6a);
        EXPECT_EQ(emitted.back().payload[4], 0x00);  // Follow-up CHECK, not release.
    }
}

TEST_F(DeviceRegistryTest, ExplicitFullTravelKeepsLogicalDirection) {
    auto *dev = add_cover();
    ASSERT_TRUE(registry_.command_cover_action(*dev, "full_up"));
    EXPECT_TRUE(std::holds_alternative<cover_sm::Opening>(std::get<CoverDevice>(dev->logic).state));
    const auto up = drain_commands(*dev);
    ASSERT_FALSE(up.empty());
    EXPECT_EQ(up.front().type, 0x6a);
    EXPECT_EQ(up.front().payload[4], 0x21);
    ASSERT_TRUE(registry_.command_cover_action(*dev, "full_down"));
    EXPECT_TRUE(std::holds_alternative<cover_sm::Closing>(std::get<CoverDevice>(dev->logic).state));
    const auto down = drain_commands(*dev);
    ASSERT_FALSE(down.empty());
    EXPECT_EQ(down.front().type, 0x6a);
    EXPECT_EQ(down.front().payload[4], 0x41);
}

TEST_F(DeviceRegistryTest, StepMode_ShortPressBypassesOverridesAndIncludesRelease) {
    auto config = make_cover_config(0xA831E5);
    config.set_step_mode(true);
    config.flags |= NvsDeviceConfig::FLAG_COMMAND_BYTES;
    config.command_up = 0x21;
    config.command_down = 0x41;
    auto *dev = registry_.upsert(config);
    for (const auto action : {"step_up", "step_down"}) {
        ASSERT_TRUE(registry_.command_cover_action(*dev, action));
        const auto emitted = drain_commands(*dev);
        ASSERT_EQ(emitted.size(), 6u);
        for (size_t i = 0; i < emitted.size(); ++i) {
            EXPECT_EQ(emitted[i].type, 0x44);
            EXPECT_EQ(emitted[i].channel, 4);
            EXPECT_EQ(emitted[i].payload[4], i < 3 ? (strcmp(action, "step_up") == 0 ? 0x20 : 0x40) : 0x00);
        }
    }
}

TEST_F(DeviceRegistryTest, StepMode_PositionAndGroupUsePerReceiverFullTravel) {
    auto config = make_cover_config(0xA831E5);
    config.set_step_mode(true);
    auto *first = registry_.upsert(config);
    config.dst_address = 0xA831E6;
    auto *second = registry_.upsert(config);
    registry_.set_cover_position(*first, 1.0f);
    const auto position = drain_commands(*first);
    ASSERT_FALSE(position.empty());
    EXPECT_EQ(position.front().payload[4], 0x21);
    EXPECT_EQ(position.front().type, 0x6a);
    Device *members[] = {first, second};
    ASSERT_TRUE(registry_.command_group(members, 2, pkt::command::DOWN));
    for (auto *dev : members) {
        const auto emitted = drain_commands(*dev);
        ASSERT_EQ(emitted.size(), 4u);
        EXPECT_EQ(emitted.front().type, 0x6a);
        EXPECT_EQ(emitted.front().payload[4], 0x41);
        EXPECT_EQ(emitted.front().dst_addr, dev->config.dst_address);
        EXPECT_EQ(emitted.front().num_dests, 0);
    }
}

TEST_F(DeviceRegistryTest, StandardModeAndCustomCommandsRemainAvailable) {
    auto *dev = add_cover();
    ASSERT_TRUE(registry_.command_cover(*dev, pkt::command::UP));
    auto emitted = drain_commands(*dev);
    ASSERT_FALSE(emitted.empty());
    EXPECT_EQ(emitted.front().type, 0x44);
    EXPECT_EQ(emitted.front().payload[4], 0x20);
    auto config = dev->config;
    config.flags |= NvsDeviceConfig::FLAG_COMMAND_BYTES;
    config.command_up = 0x21;
    registry_.upsert(config);
    ASSERT_TRUE(registry_.command_cover(*dev, pkt::command::UP));
    emitted = drain_commands(*dev);
    ASSERT_FALSE(emitted.empty());
    EXPECT_EQ(emitted.front().type, 0x6a);
    EXPECT_EQ(emitted.front().payload[4], 0x21);
}

TEST_F(DeviceRegistryTest, MovementModeChangeCancelsQueuedOldFormat) {
    auto *dev = add_cover();
    ASSERT_TRUE(registry_.command_cover(*dev, pkt::command::UP));
    auto config = dev->config;
    config.set_step_mode(true);
    registry_.upsert(config);
    EXPECT_TRUE(drain_commands(*dev).empty());
    EXPECT_TRUE(dev->config.is_step_mode());
    EXPECT_EQ(sizeof(config), 64u);
    EXPECT_EQ(config.configured_command(pkt::command::UP), 0x20);
    EXPECT_EQ(config.wire_command(pkt::command::UP), 0x21);
    config.set_step_mode(false);
    EXPECT_EQ(config.wire_command(pkt::command::UP), 0x20);
}

TEST_F(DeviceRegistryTest, CoverActionsRejectUnknownAndNonCoverSteps) {
    auto *dev = add_cover();
    EXPECT_FALSE(registry_.command_cover_action(*dev, "invalid"));
    EXPECT_FALSE(registry_.command_cover_action(*dev, nullptr));
    auto *light = add_light();
    EXPECT_FALSE(registry_.command_cover_action(*light, "step_up"));
    EXPECT_FALSE(registry_.command_cover_action(*light, "full_up"));
    EXPECT_FALSE(registry_.command_light(*light, pkt::command::FULL_UP));
    EXPECT_EQ(light->sender.queue_size(), 0u);
}

TEST_F(DeviceRegistryTest, AcceptedGroupMoveReplacesTimedTargetsOnAllMembers) {
    Device *members[] = {add_cover(), add_cover(0xA00002)};
    for (auto *member : members) ASSERT_TRUE(registry_.set_cover_position(*member, 0.75f));
    ASSERT_TRUE(registry_.command_group(members, 2, pkt::command::UP));
    for (auto *member : members)
        EXPECT_EQ(std::get<CoverDevice>(member->logic).target_position, cover_sm::NO_TARGET);
}

TEST_F(DeviceRegistryTest, ManualActionsReplaceAnOldTimedPositionTarget) {
    registry_.set_hub(nullptr);
    uint32_t address = 0xA83000;
    for (const auto *action : {"full_up", "full_down", "step_up", "step_down"}) {
        auto *dev = add_cover(++address);
        registry_.set_cover_position(*dev, 0.5f);
        auto &cover = std::get<CoverDevice>(dev->logic);
        ASSERT_FLOAT_EQ(cover.target_position, 0.5f);
        (void) drain_commands(*dev);
        ASSERT_TRUE(registry_.command_cover_action(*dev, action));
        EXPECT_EQ(cover.target_position, cover_sm::NO_TARGET) << action;
        (void) drain_commands(*dev);
        mock_time_.advance(6000);
        tick_registry();
        const auto commands = drain_commands(*dev);
        for (const auto &command : commands) EXPECT_NE(command.payload[4], 0x10) << action;
    }
}

TEST_F(DeviceRegistryTest, RejectedManualActionsKeepTheTimedPositionTarget) {
    auto *dev = add_cover();
    registry_.set_cover_position(*dev, 0.5f);
    while (dev->sender.queue_size() < pkt::limits::MAX_COMMAND_QUEUE) {
        ASSERT_TRUE(dev->sender.enqueue(static_cast<uint8_t>(0x60 + dev->sender.queue_size())));
    }
    EXPECT_FALSE(registry_.command_cover_action(*dev, "full_up"));
    EXPECT_FALSE(registry_.command_cover_action(*dev, "step_down"));
    EXPECT_FLOAT_EQ(std::get<CoverDevice>(dev->logic).target_position, 0.5f);
}

TEST_F(DeviceRegistryTest, UnpublishedCoverStillAcceptsAndTransmitsExplicitStop) {
    auto *dev = add_cover();
    auto config = dev->config;
    config.set_enabled(false);
    registry_.upsert(config);
    ASSERT_TRUE(registry_.command_cover_action(config.dst_address, "stop"));
    for (int i = 0; dev->sender.is_busy() && i < 100; ++i) {
        mock_time_.advance(pkt::button::INTER_PACKET_MS);
        tick_registry();
    }
    EXPECT_FALSE(dev->sender.is_busy());
    ASSERT_EQ(radio.commands.size(), pkt::button::PACKETS + 1u);
    for (size_t i = 0; i < pkt::button::PACKETS; ++i) {
        EXPECT_EQ(radio.commands[i].dst_addr, config.dst_address);
        EXPECT_EQ(radio.commands[i].payload[4], pkt::command::STOP);
    }
    EXPECT_EQ(radio.commands.back().payload[4], pkt::command::CHECK);
    mock_time_.advance(300000);
    tick_registry();
    EXPECT_FALSE(dev->sender.is_busy());  // No autonomous polling while unpublished.
    EXPECT_FALSE(registry_.command_cover_action(config.dst_address, "full_up"));
}

TEST_F(DeviceRegistryTest, UnpublishedCoverRejectsTimedPositionPlans) {
    auto config = make_cover_config(0xA831E5);
    config.set_enabled(false);
    auto *dev = registry_.upsert(config);
    for (const float target : {0.0f, 0.5f, 1.0f}) {
        registry_.set_cover_position(*dev, target);
        EXPECT_EQ(dev->sender.queue_size(), 0u);
        EXPECT_EQ(std::get<CoverDevice>(dev->logic).target_position, cover_sm::NO_TARGET);
    }
    EXPECT_TRUE(registry_.command_cover_action(*dev, "full_up"));
}

TEST_F(DeviceRegistryTest, UnpublishedManualDrainDoesNotChangeLightBehaviour) {
    auto config = make_light_config(0xC41A2B);
    config.set_enabled(false);
    auto *dev = registry_.upsert(config);
    ASSERT_TRUE(registry_.command_light(*dev, pkt::command::UP));
    ASSERT_EQ(dev->sender.state(), CommandSender::State::WAIT_DELAY);
    tick_registry();
    EXPECT_EQ(dev->sender.state(), CommandSender::State::WAIT_DELAY);
}

TEST_F(DeviceRegistryTest, DisablingCancelsPreviouslyQueuedCoverCommands) {
    auto *dev = add_cover();
    ASSERT_TRUE(registry_.command_cover_action(*dev, "full_up"));
    EXPECT_GT(dev->sender.queue_size(), 0u);
    auto config = dev->config;
    config.set_enabled(false);
    registry_.upsert(config);
    EXPECT_EQ(dev->sender.queue_size(), 0u);
    EXPECT_TRUE(registry_.command_cover_action(*dev, "stop"));
}

class TestCoverShell : public EspCoverShell {
 public:
    using EspCoverShell::control;
};

TEST_F(DeviceRegistryTest, NativeCoverRejectsDisabledMovementButKeepsStopAndManualWebAccess) {
    auto *dev = add_cover();
    TestCoverShell shell;
    shell.set_registry(&registry_);
    shell.set_device(dev);
    auto config = dev->config;
    config.set_enabled(false);
    registry_.upsert(config);

    for (const float target : {0.0f, 0.5f, 1.0f}) {
        esphome::cover::CoverCall call;
        call.position = target;
        shell.control(call);
        EXPECT_EQ(dev->sender.queue_size(), 0u);
    }
    esphome::cover::CoverCall tilt;
    tilt.tilt = 1.0f;
    shell.control(tilt);
    EXPECT_EQ(dev->sender.queue_size(), 0u);
    esphome::cover::CoverCall toggle;
    toggle.toggle = true;
    shell.control(toggle);
    EXPECT_EQ(dev->sender.queue_size(), 0u);

    esphome::cover::CoverCall stop;
    stop.stop = true;
    shell.control(stop);
    auto emitted = drain_commands(*dev);
    ASSERT_FALSE(emitted.empty());
    EXPECT_EQ(emitted.front().payload[4], pkt::command::STOP);

    // Web manual commands deliberately use the Device& registry route.
    ASSERT_TRUE(registry_.command_cover_action(*dev, "full_up"));
    emitted = drain_commands(*dev);
    ASSERT_FALSE(emitted.empty());
    EXPECT_EQ(emitted.front().payload[4], pkt::command::FULL_UP);
}

TEST_F(DeviceRegistryTest, NativeCoverCommandsFollowCurrentConfigurationAndRejectSlotReuse) {
    auto *dev = add_cover();
    TestCoverShell shell;
    shell.set_registry(&registry_);
    shell.set_device(dev);
    auto config = dev->config;
    config.supports_tilt = 1;
    config.set_step_mode(true);
    config.src_address = 0x123456;
    config.channel = 8;
    registry_.upsert(config);

    esphome::cover::CoverCall open;
    open.position = 1.0f;
    shell.control(open);
    auto emitted = drain_commands(*dev);
    ASSERT_FALSE(emitted.empty());
    EXPECT_EQ(emitted.front().payload[4], pkt::command::FULL_UP);
    EXPECT_EQ(emitted.front().src_addr, config.src_address);
    EXPECT_EQ(emitted.front().channel, config.channel);
    esphome::cover::CoverCall position;
    position.position = 0.75f;
    shell.control(position);
    EXPECT_FLOAT_EQ(std::get<CoverDevice>(dev->logic).target_position, 0.75f);
    (void) drain_commands(*dev);
    esphome::cover::CoverCall tilt;
    tilt.tilt = 1.0f;
    shell.control(tilt);
    emitted = drain_commands(*dev);
    ASSERT_FALSE(emitted.empty());
    EXPECT_EQ(emitted.front().payload[4], pkt::command::TILT);

    ASSERT_TRUE(registry_.remove(config.dst_address, DeviceType::COVER));
    shell.control(open);
    EXPECT_EQ(dev->sender.queue_size(), 0u);
    auto *replacement = add_cover(0xA831E6);
    ASSERT_EQ(replacement, dev);
    for (auto call : {open, position, tilt}) shell.control(call);
    esphome::cover::CoverCall stop;
    stop.stop = true;
    shell.control(stop);
    esphome::cover::CoverCall toggle;
    toggle.toggle = true;
    shell.control(toggle);
    EXPECT_EQ(replacement->sender.queue_size(), 0u);
}

TEST_F(MqttCoverTest, NativeAndMqttDirectionalTiltUseTheSameShortPressPackets) {
    auto config = make_cover_config(0xA831E5);
    config.supports_tilt = 1;
    config.set_step_tilt(true);
    config.set_step_mode(true);
    config.flags |= NvsDeviceConfig::FLAG_COMMAND_BYTES;
    config.command_up = 0x21;
    config.command_down = 0x44;
    config.command_check = 0x66;
    config.command_tilt = 0x25;
    auto *dev = registry_.upsert(config);
    TestCoverShell shell;
    shell.set_registry(&registry_);
    shell.set_device(dev);
    auto &cover = std::get<CoverDevice>(dev->logic);
    const auto initial_state = cover.state.index();
    const float initial_position = cover_sm::position(cover.state, mock_time_.millis(), cover_context(config));

    for (const float target : {0.0f, 0.49f, 0.5f, 1.0f}) {
        SCOPED_TRACE(target);
        const uint8_t expected = target >= 0.5f ? pkt::command::UP : pkt::command::DOWN;
        cover.target_position = 0.75f;
        esphome::cover::CoverCall call;
        call.tilt = target;
        shell.control(call);
        const auto native = drain_commands(*dev);
        EXPECT_EQ(cover.target_position, cover_sm::NO_TARGET);
        cover.target_position = 0.75f;
        const std::string payload = std::to_string(target * 100.0f);
        broker_.deliver(SET_TILT_TOPIC, payload.c_str());
        const auto mqtt = drain_commands(*dev);
        EXPECT_EQ(cover.target_position, cover_sm::NO_TARGET);
        ASSERT_EQ(native.size(), 6u);
        ASSERT_EQ(mqtt.size(), native.size());
        for (size_t i = 0; i < native.size(); ++i) {
            const uint8_t command = i < 3 ? expected : pkt::button::RELEASE;
            EXPECT_EQ(native[i].payload[4], command);
            EXPECT_EQ(mqtt[i].payload[4], command);
            for (const auto *tx : {&native[i], &mqtt[i]}) {
                EXPECT_EQ(tx->type, 0x44);
                EXPECT_EQ(tx->type2, 0x10);
                EXPECT_EQ(tx->hop, 0x00);
                EXPECT_EQ(tx->src_addr, config.src_address);
                EXPECT_EQ(tx->channel, config.channel);
                uint8_t frame[64]{};
                ASSERT_EQ(pkt::build_command_packet(*tx, frame), 28u);
                EXPECT_EQ(frame[16], 1);
                EXPECT_EQ(frame[17], config.channel);
            }
        }
        // A short press does not manufacture an angle or a lift movement state.
        EXPECT_FALSE(cover.tilted);
        EXPECT_EQ(cover.state.index(), initial_state);
        EXPECT_FLOAT_EQ(cover_sm::position(cover.state, mock_time_.millis(), cover_context(config)), initial_position);
    }
    // Preset recall stays available independently and retains its custom byte.
    ASSERT_TRUE(registry_.command_cover_action(*dev, "tilt"));
    const auto preset = drain_commands(*dev);
    ASSERT_FALSE(preset.empty());
    EXPECT_EQ(preset.front().payload[4], 0x25);
}

TEST_F(MqttCoverTest, DefaultHaTiltStillRecallsTheSavedPreset) {
    auto config = make_cover_config(0xA831E5);
    config.supports_tilt = 1;
    EXPECT_FALSE(config.is_step_tilt());
    auto *dev = registry_.upsert(config);
    TestCoverShell shell;
    shell.set_registry(&registry_);
    shell.set_device(dev);
    for (const float target : {0.0f, 1.0f}) {
        esphome::cover::CoverCall call;
        call.tilt = target;
        shell.control(call);
        const auto native = drain_commands(*dev);
        broker_.deliver(SET_TILT_TOPIC, target == 0.0f ? "0" : "100");
        const auto mqtt = drain_commands(*dev);
        ASSERT_EQ(native.size(), 4u);
        ASSERT_EQ(mqtt.size(), 4u);
        EXPECT_EQ(native.front().payload[4], pkt::command::TILT);
        EXPECT_EQ(mqtt.front().payload[4], pkt::command::TILT);
    }
}

TEST_F(MqttCoverTest, HaTiltRejectsInvalidDisabledUnsupportedAndRemovedTargets) {
    auto config = make_cover_config(0xA831E5);
    config.supports_tilt = 1;
    config.set_step_tilt(true);
    auto *dev = registry_.upsert(config);
    TestCoverShell shell;
    shell.set_registry(&registry_);
    shell.set_device(dev);
    for (const float value : {-0.01f, 1.01f, std::numeric_limits<float>::infinity(),
                              std::numeric_limits<float>::quiet_NaN()}) {
        EXPECT_FALSE(registry_.command_cover_tilt(config.dst_address, value));
        esphome::cover::CoverCall call;
        call.tilt = value;
        shell.control(call);
        EXPECT_EQ(dev->sender.queue_size(), 0u);
    }
    for (const auto *payload : {"", "junk", "100junk", "-1", "101", "nan", "inf"}) {
        broker_.deliver(SET_TILT_TOPIC, payload);
        EXPECT_EQ(dev->sender.queue_size(), 0u);
    }
    broker_.deliver(SET_TILT_TOPIC, nullptr);
    EXPECT_EQ(dev->sender.queue_size(), 0u);
    config.supports_tilt = 0;
    registry_.upsert(config);
    EXPECT_FALSE(registry_.command_cover_tilt(config.dst_address, 1.0f));
    broker_.deliver(SET_TILT_TOPIC, "100");
    EXPECT_EQ(dev->sender.queue_size(), 0u);
    config.supports_tilt = 1;
    config.set_enabled(false);
    registry_.upsert(config);
    EXPECT_FALSE(registry_.command_cover_tilt(config.dst_address, 1.0f));
    esphome::cover::CoverCall call;
    call.tilt = 1.0f;
    shell.control(call);
    EXPECT_EQ(dev->sender.queue_size(), 0u);
    ASSERT_TRUE(registry_.remove(config.dst_address, DeviceType::COVER));
    auto *replacement = add_cover(0xA00001);
    ASSERT_EQ(replacement, dev);
    shell.control(call);
    EXPECT_EQ(replacement->sender.queue_size(), 0u);
    EXPECT_FALSE(registry_.command_cover_tilt(config.dst_address, 1.0f));
}

TEST_F(DeviceRegistryTest, RejectedTiltKeepsOldPlanAndNeverQueuesHalfAPress) {
    auto config = make_cover_config(0xA831E5);
    config.supports_tilt = 1;
    config.set_step_tilt(true);
    auto *dev = registry_.upsert(config);
    for (int i = 0; i < pkt::limits::MAX_COMMAND_QUEUE - 1; ++i) {
        ASSERT_TRUE(dev->sender.enqueue(i % 2 ? pkt::command::UP : pkt::command::DOWN));
    }
    auto &cover = std::get<CoverDevice>(dev->logic);
    cover.target_position = 0.75f;
    const auto count = dev->sender.queue_size();
    EXPECT_FALSE(registry_.command_cover_tilt(config.dst_address, 1.0f));
    EXPECT_EQ(dev->sender.queue_size(), count);
    EXPECT_EQ(cover.target_position, 0.75f);
    config.set_step_tilt(false);
    registry_.upsert(config);
    EXPECT_EQ(dev->sender.queue_size(), count);
    EXPECT_FALSE(dev->config.is_step_tilt());
    EXPECT_EQ(sizeof(config), 64u);
    EXPECT_EQ(config.version, 3);
}

TEST_F(DeviceRegistryTest, TiltModeEditCompletesAnAcceptedPressReleaseCycle) {
    auto config = make_cover_config(0xA831E5);
    config.supports_tilt = 1;
    config.set_step_tilt(true);
    auto *dev = registry_.upsert(config);
    ASSERT_TRUE(registry_.command_cover_tilt(config.dst_address, 1.0f));
    struct RecordingHub {
        std::vector<EleroCommand> commands;
        TxClient *pending{nullptr};
        uint32_t attempt{0};
        bool request_tx(TxClient *client, const EleroCommand &command) {
            commands.push_back(command);
            pending = client;
            attempt = client->begin_tx_attempt();
            return true;
        }
    } hub;
    for (int i = 0; i < 3; ++i) {
        mock_time_.advance(pkt::button::INTER_PACKET_MS);
        dev->sender.process_queue(mock_time_.millis(), &hub, "test");
        ASSERT_NE(hub.pending, nullptr);
        hub.pending->complete_tx_attempt(hub.attempt, true);
        hub.pending = nullptr;
    }
    ASSERT_EQ(hub.commands.size(), 3u);
    for (const auto &tx : hub.commands) EXPECT_EQ(tx.payload[4], pkt::command::UP);
    ASSERT_EQ(dev->sender.queue_size(), 1u);

    config.set_step_tilt(false);
    registry_.upsert(config);
    const auto release = drain_commands(*dev);
    ASSERT_EQ(release.size(), 3u);
    for (const auto &tx : release) {
        EXPECT_EQ(tx.payload[4], pkt::button::RELEASE);
        EXPECT_EQ(tx.type, pkt::msg_type::BUTTON);
    }
    // The accepted cycle finishes; subsequent requests use the new mode.
    ASSERT_TRUE(registry_.command_cover_tilt(config.dst_address, 1.0f));
    const auto preset = drain_commands(*dev);
    ASSERT_FALSE(preset.empty());
    EXPECT_EQ(preset.front().payload[4], pkt::command::TILT);
}

TEST_F(DeviceRegistryTest, TiltCapabilityEditPreservesAnUnrelatedOpenCommand) {
    auto config = make_cover_config(0xA831E5);
    auto *dev = registry_.upsert(config);
    for (const uint8_t enabled : {1, 0}) {
        ASSERT_TRUE(registry_.command_cover(*dev, pkt::command::UP));
        auto &cover = std::get<CoverDevice>(dev->logic);
        ASSERT_TRUE(cover_sm::is_moving(cover.state));
        config.supports_tilt = enabled;
        registry_.upsert(config);
        const auto open = drain_commands(*dev);
        ASSERT_EQ(open.size(), 4u);
        for (size_t i = 0; i < 3; ++i) EXPECT_EQ(open[i].payload[4], pkt::command::UP);
        EXPECT_EQ(open.back().payload[4], pkt::command::CHECK);
        EXPECT_TRUE(cover_sm::is_moving(cover.state));
    }
}

TEST_F(DeviceRegistryTest, RepeatedOnReportsPreserveDimTargetAndScheduledRelease) {
    registry_.set_hub(nullptr);  // Inspect the queued commands after the deadline.
    for (bool dim_down : {false, true}) {
        SCOPED_TRACE(dim_down);
        const auto addr = dim_down ? 0xC00011u : 0xC00010u;
        auto *dev = add_light(addr);
        if (dim_down) {
            registry_.on_rf_packet(make_status_pkt(addr, pkt::state::LIGHT_ON), mock_time_.millis());
        }
        registry_.set_light_brightness(*dev, 0.5f);
        auto &light = std::get<LightDevice>(dev->logic);
        for (int i = 0; i < 2; ++i) {
            mock_time_.advance(500);
            registry_.on_rf_packet(make_status_pkt(addr, pkt::state::LIGHT_ON), mock_time_.millis());
            ASSERT_TRUE(light_sm::is_dimming(light.state));
        }
        mock_time_.advance(2000);
        registry_.loop(mock_time_.millis());
        ASSERT_TRUE(std::holds_alternative<light_sm::On>(light.state));
        EXPECT_FLOAT_EQ(std::get<light_sm::On>(light.state).brightness, 0.5f);
        const auto packets = drain_commands(*dev);
        EXPECT_EQ(std::count_if(packets.begin(), packets.end(), [](const auto &cmd) {
            return cmd.payload[4] == pkt::button::RELEASE;
        }), pkt::button::PACKETS);
    }
}

TEST_F(DeviceRegistryTest, ReceiverOffCancelsPendingDimRelease) {
    registry_.set_hub(nullptr);
    auto *dev = add_light();
    registry_.set_light_brightness(*dev, 0.5f);
    drain_commands(*dev);
    registry_.on_rf_packet(make_status_pkt(dev->config.dst_address, pkt::state::LIGHT_OFF),
                           mock_time_.millis());
    mock_time_.advance(5000);
    registry_.loop(mock_time_.millis());
    EXPECT_TRUE(std::holds_alternative<light_sm::Off>(std::get<LightDevice>(dev->logic).state));
    EXPECT_FALSE(dev->sender.is_busy());
}

TEST_F(DeviceRegistryTest, NewDimTargetReplacesOriginalReleaseDeadline) {
    registry_.set_hub(nullptr);
    auto *dev = add_light();
    registry_.set_light_brightness(*dev, 0.5f);
    drain_commands(*dev);
    mock_time_.advance(500);
    registry_.on_rf_packet(make_status_pkt(dev->config.dst_address, pkt::state::LIGHT_ON),
                           mock_time_.millis());
    registry_.set_light_brightness(*dev, 0.8f);
    drain_commands(*dev);
    mock_time_.advance(2000);
    registry_.loop(mock_time_.millis());
    const auto &state = std::get<LightDevice>(dev->logic).state;
    ASSERT_TRUE(light_sm::is_dimming(state));
    EXPECT_FALSE(dev->sender.is_busy());
    mock_time_.advance(2000);
    registry_.loop(mock_time_.millis());
    ASSERT_TRUE(std::holds_alternative<light_sm::On>(state));
    EXPECT_FLOAT_EQ(std::get<light_sm::On>(state).brightness, 0.8f);
    const auto released = drain_commands(*dev);
    ASSERT_EQ(released.size(), pkt::button::PACKETS);
    for (const auto &cmd : released) EXPECT_EQ(cmd.payload[4], pkt::button::RELEASE);
}

TEST_F(DeviceRegistryTest, PacketDisplayPreservesUnsupportedFramesWithoutDeviceUpdates) {
    auto *cover = add_cover();
    adapter_.clear();
    // A complete status header with an unsupported destination count.
    uint8_t raw[] = {0x10, 1, 0xca, 0, 0, 1, 1, 0xa8, 0x31, 0xe5,
                     0, 0, 1, 0, 0, 1, 0xff, 0x64, 0x80};
    const auto frame = RfPacketInfo::decode(raw, sizeof(raw));
    ASSERT_TRUE(frame.has_value());
    ASSERT_TRUE(frame->raw_only);
    registry_.on_rf_packet(*frame, 100);
    EXPECT_EQ(adapter_.rf_packets, 1);
    EXPECT_TRUE(adapter_.state_changed.empty());
    EXPECT_EQ(cover->rf.last_seen_ms, 0u);
    EXPECT_FALSE(cover->sender.is_busy());

    JsonDocument json;
    ASSERT_FALSE(deserializeJson(json, build_rf_json(*frame)));
    EXPECT_FALSE(json["decoded"].as<bool>());
    EXPECT_TRUE(json["state"].isNull());
    EXPECT_TRUE(json["command"].isNull());
    EXPECT_TRUE(json["dst"].isNull());
    EXPECT_STREQ(json["raw"], "10 01 ca 00 00 01 01 a8 31 e5 00 00 01 00 00 01 ff 64 80");

    raw[2] = 0xfe;
    const auto unknown = RfPacketInfo::decode(raw, sizeof(raw));
    ASSERT_TRUE(unknown.has_value());
    EXPECT_TRUE(unknown->raw_only);
    EXPECT_FALSE(RfPacketInfo::decode(raw, sizeof(raw) - 1).has_value());
}

TEST(PacketDisplay, ShortProgramResponseOmitsPhantomBlock) {
    // Captured short 0xD4 phase ack (2026-11-29 bench): the 7 bytes after the
    // destination are plain trailing data; no prefix or block exists on the wire.
    uint8_t raw[] = {0x1a, 0x03, 0xd4, 0x10, 0x00, 0x01, 0x00, 0xe7, 0x34, 0x38,
                     0xe7, 0x34, 0x38, 0xe7, 0x34, 0x38, 0x01, 0x81, 0xa1, 0x02,
                     0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x41, 0x80};
    const auto frame = RfPacketInfo::decode(raw, sizeof(raw));
    ASSERT_TRUE(frame.has_value());
    ASSERT_FALSE(frame->raw_only);
    EXPECT_FALSE(frame->encrypted_block);

    JsonDocument json;
    ASSERT_FALSE(deserializeJson(json, build_rf_json(*frame)));
    EXPECT_TRUE(json["decoded"].as<bool>());
    EXPECT_TRUE(json["prefix"].isNull());
    EXPECT_TRUE(json["decoded_bytes"].isNull());
    EXPECT_STREQ(json["trailing"], "00 00 00 00 00 00 00");
}

TEST(PacketDisplay, PaddedTrainingProgramUsesOneSelectorAndRetainsLegacyProgramTails) {
    // P1 generated by stanleypa/eleropy at 05058c5, counter 1.
    const uint8_t training[]{0x1d, 1, 0x70, 0x10, 0, 1, 1, 1, 2, 3, 1, 2, 3, 1, 2, 3,
                             1, 1, 0, 0, 0, 3, 0x54, 0xf4, 0xae, 0xbc, 0x6c, 0xd5, 0xa4, 0x92, 0x80, 0x80};
    const auto frame = RfPacketInfo::decode(training, sizeof(training));
    ASSERT_TRUE(frame.has_value());
    ASSERT_FALSE(frame->raw_only);
    EXPECT_EQ(frame->command, pkt::command::PROGRAM);
    EXPECT_EQ(frame->encoded_block()[0], 0x54);
    JsonDocument json;
    ASSERT_FALSE(deserializeJson(json, build_rf_json(*frame)));
    EXPECT_STREQ(json["prefix"], "00 03");
    EXPECT_STREQ(json["trailing"], "");
    EXPECT_STREQ(json["command"], "0x80");
    ASSERT_EQ(json["selectors"].size(), 1u);
    EXPECT_EQ(json["selectors"][0].as<unsigned>(), 1u);

    // Same total length as P1. This regular selector frame has two opaque trailing bytes.
    EleroCommand legacy{};
    legacy.type = pkt::msg_type::PROGRAM;
    legacy.channel = 1;
    legacy.counter = 1;
    legacy.payload[4] = pkt::command::PROGRAM;
    const uint8_t tail[]{0xab, 0xcd};
    ASSERT_TRUE(legacy.set_frame_data({}, tail));
    uint8_t raw[pkt::FIFO_LENGTH]{};
    const size_t size = pkt::build_command_packet(legacy, raw);
    ASSERT_EQ(size + pkt::CC1101_APPEND_SIZE, sizeof(training));
    raw[size + 1] = 0x80;
    const auto original = RfPacketInfo::decode(raw, size + pkt::CC1101_APPEND_SIZE);
    ASSERT_TRUE(original.has_value());
    ASSERT_FALSE(original->raw_only);
    EXPECT_EQ(original->command, pkt::command::PROGRAM);
    ASSERT_FALSE(deserializeJson(json, build_rf_json(*original)));
    EXPECT_STREQ(json["prefix"], "00 00");
    EXPECT_STREQ(json["trailing"], "ab cd");
    ASSERT_EQ(json["selectors"].size(), 1u);
}

TEST(PacketDisplay, GroupCopiesExposeRoutingFieldsAndReceivedBlock) {
    // Use distinct header addresses so a field read from the wrong offset fails.
    uint8_t raw[] = {
        0x1e, 0xe2, 0x45, 0x10, 0x15, 1, 0, 0xaa, 0xaa, 0xaa,
        0x11, 0x11, 0x11, 0x22, 0x22, 0x22, 4, 1, 2, 3, 7, 0, 4,
        0xe7, 0x11, 0x0d, 0x66, 0x2b, 0x11, 0xe0, 0x15, 0x64, 0x80};
    const auto frame = RfPacketInfo::decode(raw, sizeof(raw));
    ASSERT_TRUE(frame.has_value());
    JsonDocument json;
    ASSERT_FALSE(deserializeJson(json, build_rf_json(*frame)));
    EXPECT_STREQ(json["src"], "0xaaaaaa");
    EXPECT_STREQ(json["bwd"], "0x111111");
    EXPECT_STREQ(json["fwd"], "0x222222");
    EXPECT_STREQ(json["encoded_bytes"], "e7 11 0d 66 2b 11 e0 15");
    EXPECT_STREQ(json["decoded_bytes"], "00 00 10 00 00 00 00 40");

    raw[16] = 0xff;  // Unsupported selector count. Only the common header is valid.
    const auto invalid = RfPacketInfo::decode(raw, sizeof(raw));
    ASSERT_TRUE(invalid.has_value());
    ASSERT_TRUE(invalid->raw_only);
    ASSERT_FALSE(deserializeJson(json, build_rf_json(*invalid)));
    EXPECT_TRUE(json["bwd"].isNull());
    EXPECT_TRUE(json["fwd"].isNull());
    EXPECT_TRUE(json["encoded_bytes"].isNull());
}

TEST(PacketDisplay, AddressedAndSelectorFramesKeepDistinctFields) {
    // Anonymized two-receiver CHECK from issue 70, with radio status appended.
    const uint8_t check[] = {
        0x20, 0x01, 0x6a, 0x10, 0x00, 0x01, 0x45, 0xaa, 0xaa, 0xaa,
        0xaa, 0xaa, 0xaa, 0xaa, 0xaa, 0xaa, 0x02, 0x11, 0x11, 0x11,
        0x22, 0x22, 0x22, 0x02, 0x03, 0x54, 0xf4, 0x1e, 0xbc, 0x6c,
        0xde, 0xa4, 0xb2, 0x64, 0x80};
    auto frame = RfPacketInfo::decode(check, sizeof(check));
    ASSERT_TRUE(frame.has_value());
    JsonDocument json;
    ASSERT_FALSE(deserializeJson(json, build_rf_json(*frame)));
    ASSERT_TRUE(json["decoded"].as<bool>());
    EXPECT_STREQ(json["command"], "0x00");
    EXPECT_EQ(json["selectors"].size(), 0u);
    ASSERT_EQ(json["destinations"].size(), 2u);
    EXPECT_STREQ(json["destinations"][0], "0x111111");
    EXPECT_STREQ(json["destinations"][1], "0x222222");
    EXPECT_STREQ(json["prefix"], "02 03");
    EXPECT_STREQ(json["trailing"], "");

    // Reuse its command block with an ordered selector list and two tail bytes.
    uint8_t selectors[] = {
        0x1f, 0x01, 0x44, 0x10, 0x00, 0x01, 0x45, 0xaa, 0xaa, 0xaa,
        0xaa, 0xaa, 0xaa, 0xaa, 0xaa, 0xaa, 0x03, 7, 1, 3,
        0x00, 0x03, 0x54, 0xf4, 0x1e, 0xbc, 0x6c, 0xde, 0xa4, 0xb2,
        0xde, 0xad, 0x64, 0x80};
    const std::string decoded = json["decoded_bytes"].as<std::string>();
    EXPECT_EQ(decoded, "00 00 00 00 00 00 00 80");
    frame = RfPacketInfo::decode(selectors, sizeof(selectors));
    ASSERT_TRUE(frame.has_value());
    ASSERT_FALSE(deserializeJson(json, build_rf_json(*frame)));
    ASSERT_EQ(json["selectors"].size(), 3u);
    EXPECT_EQ(json["selectors"][0].as<int>(), 7);
    EXPECT_EQ(json["selectors"][1].as<int>(), 1);
    EXPECT_EQ(json["selectors"][2].as<int>(), 3);
    EXPECT_EQ(json["destinations"].size(), 0u);
    EXPECT_STREQ(json["prefix"], "00 03");
    EXPECT_EQ(json["decoded_bytes"].as<std::string>(), decoded);
    EXPECT_STREQ(json["trailing"], "de ad");
}
