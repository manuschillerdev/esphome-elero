#include <cinttypes>
#include "elero_web_server.h"
#include "control_routes_json.h"
#include "web_json.h"
#include "rf_json.h"
#include "elero_web_ui.h"
#include "../elero/elero_packet.h"
#include "../elero/elero_strings.h"
#include "../elero/nvs_config.h"
#include "../elero/state_snapshot.h"
#include "esphome/core/log.h"
#include "esphome/core/application.h"
#include "esphome/components/logger/logger.h"
#include "esphome/components/json/json_util.h"
#include <charconv>
#include <cstdio>
#include <cstring>
#include <algorithm>
#include <set>

namespace esphome {
namespace elero {

static const char *const TAG = "elero.web";

// Global instance pointer for Mongoose's C callback
static EleroWebServer *g_server = nullptr;

static constexpr char INDEX_STREAM_MARKER = 'H';
static constexpr size_t INDEX_STREAM_OFFSET_POS = 8;
static constexpr size_t INDEX_STREAM_CHUNK_SIZE = 1024;
static constexpr size_t INDEX_STREAM_MAX_QUEUED = 4096;
static_assert(INDEX_STREAM_OFFSET_POS + sizeof(size_t) <= MG_DATA_SIZE,
              "mg_connection::data must fit index stream state");

static size_t load_index_stream_offset(struct mg_connection *c) {
  size_t offset = 0;
  memcpy(&offset, &c->data[INDEX_STREAM_OFFSET_POS], sizeof(offset));
  return offset;
}

static void store_index_stream_offset(struct mg_connection *c, size_t offset) {
  memcpy(&c->data[INDEX_STREAM_OFFSET_POS], &offset, sizeof(offset));
}

static void stream_index_body(struct mg_connection *c) {
  if (c == nullptr || c->is_closing || c->data[0] != INDEX_STREAM_MARKER) return;

  size_t offset = load_index_stream_offset(c);
  while (offset < ELERO_WEB_UI_GZ_LEN && c->send.len < INDEX_STREAM_MAX_QUEUED) {
    const size_t queued_space = INDEX_STREAM_MAX_QUEUED - c->send.len;
    const size_t remaining = ELERO_WEB_UI_GZ_LEN - offset;
    const size_t chunk_len = std::min({INDEX_STREAM_CHUNK_SIZE, queued_space, remaining});
    if (chunk_len == 0) break;

    if (!mg_send(c, ELERO_WEB_UI_GZ + offset, chunk_len)) {
      ESP_LOGW(TAG, "Failed to queue Web UI chunk at offset %zu", offset);
      c->is_closing = 1;
      return;
    }
    offset += chunk_len;
    store_index_stream_offset(c, offset);
  }

  if (offset >= ELERO_WEB_UI_GZ_LEN) {
    c->data[0] = 0;
    c->is_resp = 0;
    c->is_draining = 1;
  }
}

static uint32_t default_virtual_remote_address(const Elero &hub) {
  const uint32_t address = hub.gateway_address();
  return address != 0 ? address : 0x000001;
}

/// Parse hex string ("0xNN" or decimal) to uint8_t, returning default if missing/null
static uint8_t parse_hex_or(JsonObject root, const char *key, uint8_t def) {
  if (!root[key]) return def;
  if (root[key].is<const char *>()) {
    return (uint8_t) strtoul(root[key].as<const char *>(), nullptr, 0);
  }
  return root[key].as<uint8_t>();
}

/// Parse hex string ("0xNNNNNN" or decimal) to uint32_t, returning 0 if missing
static uint32_t parse_hex32(JsonObject root, const char *key) {
  if (!root[key]) return 0;
  if (root[key].is<const char *>()) {
    return (uint32_t) strtoul(root[key].as<const char *>(), nullptr, 0);
  }
  return root[key].as<uint32_t>();
}

static uint32_t parse_pairing_address(JsonVariantConst field) {
  const auto *text = field.as<const char *>();
  if (text == nullptr || strlen(text) != 8 || text[0] != '0' || text[1] != 'x') return 0;
  uint32_t address = 0;
  const auto result = std::from_chars(text + 2, text + 8, address, 16);
  return result.ec == std::errc{} && result.ptr == text + 8 ? address : 0;
}

/// Parse "cover"/"light"/"remote" into DeviceType enum. Returns false if invalid.
static bool parse_device_type(const char *str, DeviceType &out) {
  if (str == nullptr) return false;
  if (strcmp(str, device_type_str(DeviceType::COVER)) == 0) { out = DeviceType::COVER; return true; }
  if (strcmp(str, device_type_str(DeviceType::LIGHT)) == 0) { out = DeviceType::LIGHT; return true; }
  if (strcmp(str, device_type_str(DeviceType::REMOTE)) == 0) { out = DeviceType::REMOTE; return true; }
  return false;
}

// ═══════════════════════════════════════════════════════════════════════════════
// Component Lifecycle
// ═══════════════════════════════════════════════════════════════════════════════

void EleroWebServer::setup() {
  if (this->parent_ == nullptr) {
    ESP_LOGE(TAG, "Elero parent not set");
    this->mark_failed();
    return;
  }

  // Register log callback to forward logs to WebSocket clients.
  if (logger::global_logger != nullptr) {
    logger::global_logger->add_log_callback(
        this, [](void *instance, uint8_t level, const char *tag,
                 const char *message, size_t message_len) {
          static_cast<EleroWebServer *>(instance)->on_log(level, tag, message, message_len);
        });
  }

  if (g_server != nullptr) {
    ESP_LOGE(TAG, "Only one EleroWebServer instance is supported");
    this->mark_failed();
    return;
  }
  g_server = this;
  mg_mgr_init(&this->mgr_);

  char addr[32];
  snprintf(addr, sizeof(addr), "http://0.0.0.0:%d", this->port_);

  this->listener_ = mg_http_listen(&this->mgr_, addr, event_handler, nullptr);
  if (this->listener_ == nullptr) {
    ESP_LOGE(TAG, "Failed to bind to port %d", this->port_);
    this->mark_failed();
    return;
  }

  this->parent_->set_channel_removal_callback([this](ControlLink link, bool sent) {
    this->ws_broadcast("channel_removal_result", build_web_json([&](JsonObject root) {
      root["src_address"] = hex_str(link.transmitter());
      root["channel"] = link.channel();
      root["sent"] = sent;
    }));
  });

  ESP_LOGI(TAG, "Web UI at http://<ip>:%d/elero", this->port_);
}

void EleroWebServer::loop() {
  // Poll mongoose (non-blocking)
  mg_mgr_poll(&this->mgr_, 0);

  if (!this->enabled_ || this->ws_clients_.empty() || this->parent_ == nullptr) {
    return;
  }

  const auto &learn_in = this->parent_->learn_in();
  bool active = this->parent_->is_learn_in_active();
  bool busy = learn_in.is_busy();
  uint32_t src = learn_in.src_addr();
  uint8_t channel = learn_in.channel();
  LearnInState state = this->parent_->learn_in_state();

  if (state != this->last_learn_in_state_ ||
      active != this->last_learn_in_active_ ||
      busy != this->last_learn_in_busy_ ||
      src != this->last_learn_in_src_ ||
      channel != this->last_learn_in_channel_ ||
      learn_in.pairing_session() != this->last_pairing_session_) {
    this->last_learn_in_state_ = state;
    this->last_learn_in_active_ = active;
    this->last_learn_in_busy_ = busy;
    this->last_learn_in_src_ = src;
    this->last_learn_in_channel_ = channel;
    this->last_pairing_session_ = learn_in.pairing_session();
    this->ws_broadcast("learn_in_state", this->build_learn_in_state_json_());
  }
}

void EleroWebServer::dump_config() {
  ESP_LOGCONFIG(TAG, "Elero Web Server:");
  ESP_LOGCONFIG(TAG, "  Port: %d", this->port_);
  ESP_LOGCONFIG(TAG, "  URL: /elero");
  ESP_LOGCONFIG(TAG, "  WebSocket: /elero/ws");
}

// ═══════════════════════════════════════════════════════════════════════════════
// OutputAdapter — Device CRUD Events
// ═══════════════════════════════════════════════════════════════════════════════

void EleroWebServer::on_device_added(const Device &dev) {
  if (this->ws_clients_.empty() || !this->enabled_)
    return;
  this->ws_broadcast("device_upserted", this->build_device_upserted_json_(dev));
}

void EleroWebServer::on_config_changed(const Device &dev) {
  if (this->ws_clients_.empty() || !this->enabled_)
    return;
  this->ws_broadcast("device_upserted", this->build_device_upserted_json_(dev));
}

void EleroWebServer::on_device_removed(const Device &dev) {
  if (this->ws_clients_.empty() || !this->enabled_)
    return;
  std::string payload = build_web_json([&](JsonObject root) {
    root["address"] = hex_str(dev.config.dst_address);
    root["device_type"] = device_type_str(dev.config.type);
  });
  this->ws_broadcast("device_removed", payload);
}

void EleroWebServer::on_group_upserted(const NvsGroupConfig &group) {
  if (this->ws_clients_.empty() || !this->enabled_)
    return;
  this->ws_broadcast("group_upserted", this->build_group_json_(group));
}

void EleroWebServer::on_group_removed(const char *id) {
  if (this->ws_clients_.empty() || !this->enabled_)
    return;
  std::string payload = build_web_json([&](JsonObject root) {
    root["id"] = id == nullptr ? "" : id;
  });
  this->ws_broadcast("group_removed", payload);
}

void EleroWebServer::on_group_state_changed(const NvsGroupConfig &group, const GroupStateSnapshot &state) {
  if (this->ws_clients_.empty() || !this->enabled_) return;
  this->ws_broadcast("group_state_changed", build_web_json([&](JsonObject root) {
    root["id"] = group.id;
    state.to_json(root);
  }));
}

// ═══════════════════════════════════════════════════════════════════════════════
// State Changed (OutputAdapter — optimistic updates)
// ═══════════════════════════════════════════════════════════════════════════════

void EleroWebServer::on_state_changed(const Device &dev, uint16_t /*changes*/) {
  if (this->ws_clients_.empty() || !this->enabled_)
    return;

  uint32_t now = millis();
  std::string payload;

  if (dev.is_cover()) {
    auto snap = compute_cover_snapshot(dev, now);
    payload = build_web_json([&](JsonObject root) {
      root["address"] = hex_str(dev.config.dst_address);
      root["device_type"] = device_type_str(dev.config.type);
      snap.to_json(root);
    });
  } else if (dev.is_light()) {
    auto snap = compute_light_snapshot(dev, now);
    payload = build_web_json([&](JsonObject root) {
      root["address"] = hex_str(dev.config.dst_address);
      root["device_type"] = device_type_str(dev.config.type);
      snap.to_json(root);
    });
  } else {
    return;
  }

  this->ws_broadcast("state_changed", payload);
}

// ═══════════════════════════════════════════════════════════════════════════════
// RF Packet Handler
// ═══════════════════════════════════════════════════════════════════════════════

void EleroWebServer::on_rf_packet(const RfPacketInfo &pkt) {
  if (this->ws_clients_.empty() || !this->enabled_)
    return;
  this->ws_broadcast("rf", build_rf_json(pkt));
}

// ═══════════════════════════════════════════════════════════════════════════════
// Log Listener
// ═══════════════════════════════════════════════════════════════════════════════

void EleroWebServer::on_log(uint8_t level, const char *tag, const char *message, size_t message_len) {
  if (this->ws_clients_.empty() || !this->enabled_)
    return;

  // Only forward elero-related logs
  if (tag == nullptr || strncmp(tag, "elero", 5) != 0)
    return;

  // Strip ANSI escape sequences — ESPHome LogBuffer embeds color codes
  // (e.g. \033[0;36m) which are invalid control characters in JSON
  std::string msg;
  msg.reserve(message_len);
  bool in_escape = false;
  for (size_t i = 0; i < message_len; i++) {
    char c = message[i];
    if (!in_escape) {
      if (c == '\033') {
        in_escape = true;
      } else {
        msg += c;
      }
    } else if (isalpha(c)) {
      in_escape = false;
    }
  }

  std::string log_json = build_web_json([&](JsonObject root) {
    root["t"] = millis();
    root["level"] = level;
    root["tag"] = tag;
    root["msg"] = msg;
  });

  this->ws_broadcast("log", log_json);
}

// ═══════════════════════════════════════════════════════════════════════════════
// Mongoose Event Handler
// ═══════════════════════════════════════════════════════════════════════════════

void EleroWebServer::event_handler(struct mg_connection *c, int ev, void *ev_data) {
  auto *self = g_server;
  if (self == nullptr)
    return;

  if ((ev == MG_EV_POLL || ev == MG_EV_WRITE) && c->data[0] == INDEX_STREAM_MARKER) {
    stream_index_body(c);
  }

  if (ev == MG_EV_HTTP_MSG) {
    auto *hm = static_cast<struct mg_http_message *>(ev_data);

    // WebSocket upgrade
    if (mg_match(hm->uri, mg_str("/elero/ws"), nullptr)) {
      self->handle_ws_upgrade(c, hm);
      return;
    }

    // HTML UI
    if (mg_match(hm->uri, mg_str("/elero"), nullptr)) {
      if (!self->enabled_) {
        mg_http_reply(c, 503, "", "Web UI disabled");
        return;
      }
      self->handle_index(c);
      return;
    }

    // Redirect root to /elero
    if (mg_match(hm->uri, mg_str("/"), nullptr)) {
      mg_http_reply(c, 302, "Location: /elero\r\n", "");
      return;
    }

    mg_http_reply(c, 404, "", "Not found");
  }

  // WebSocket message received
  if (ev == MG_EV_WS_MSG) {
    auto *wm = static_cast<struct mg_ws_message *>(ev_data);
    self->handle_ws_message(c, wm);
  }

  // Connection closed - clean up WebSocket client
  if (ev == MG_EV_CLOSE && c->data[0] == 'W') {
    std::erase(self->ws_clients_, c);
    ESP_LOGD(TAG, "WebSocket client disconnected");
  }
}

// ═══════════════════════════════════════════════════════════════════════════════
// HTTP Route Handlers
// ═══════════════════════════════════════════════════════════════════════════════

void EleroWebServer::handle_index(struct mg_connection *c) {
  c->data[0] = INDEX_STREAM_MARKER;
  store_index_stream_offset(c, 0);
  mg_printf(c,
      "HTTP/1.1 200 OK\r\n"
      "Content-Type: text/html\r\n"
      "Content-Encoding: gzip\r\n"
      "Connection: close\r\n"
      "Content-Length: %lu\r\n\r\n",
      (unsigned long) ELERO_WEB_UI_GZ_LEN);
  stream_index_body(c);
}

// ═══════════════════════════════════════════════════════════════════════════════
// WebSocket Handlers
// ═══════════════════════════════════════════════════════════════════════════════

void EleroWebServer::handle_ws_upgrade(struct mg_connection *c, struct mg_http_message *hm) {
  mg_ws_upgrade(c, hm, nullptr);
  c->data[0] = 'W';  // Mark as WebSocket connection
  this->ws_clients_.push_back(c);

  ESP_LOGI(TAG, "WebSocket client connected, %zu total", this->ws_clients_.size());

  // Send config on connect
  if (this->enabled_) {
    this->ws_send(c, "config", this->build_config_json());
    this->ws_send(c, "learn_in_state", this->build_learn_in_state_json_());
  }
}

void EleroWebServer::handle_ws_message(struct mg_connection *c, struct mg_ws_message *wm) {
  if (!this->enabled_)
    return;

  std::string msg(wm->data.buf, wm->data.len);

  json::parse_json(msg, [this, c, &msg](JsonObject root) -> bool {
    std::string type = root["type"] | "";

    if (type == "cmd") {
      const char *address = root["address"];
      const char *action_str = root["action"];
      if (address == nullptr || action_str == nullptr) return false;

      uint32_t addr = (uint32_t) strtoul(address, nullptr, 0);
      auto *registry = this->parent_->get_registry();
      if (registry == nullptr) return false;

      Device *dev = registry->find(addr);
      if (dev == nullptr) {
        ESP_LOGW(TAG, "Command for unknown address 0x%06" PRIx32, addr);
        return true;
      }

      if (dev->is_cover()) {
        std::string error;
        if (!registry->command_cover_action(*dev, action_str, &error)) {
          this->ws_send(c, "error", build_web_json([&](JsonObject r) {
            r["msg"] = error.empty() ? "Cover action rejected or command queue full" : error;
          }));
        }
        return true;
      }
      uint8_t cmd_byte = elero_action_to_command(action_str);
      if (cmd_byte == packet::command::INVALID) {
        ESP_LOGW(TAG, "Unknown action: %s", action_str);
        return true;
      }

      if (!this->dispatch_device_command_(*dev, cmd_byte)) {
        this->ws_send(c, "error", "{\"msg\":\"Command queue full\"}");
      }
      return true;
    }

    if (type == "upsert_device") { this->handle_upsert_device_(c, root); return true; }
    if (type == "remove_device") { this->handle_remove_device_(c, root); return true; }
    if (type == "forget_link") { this->handle_forget_link_(c, root); return true; }
    if (type == "remove_channel") { this->handle_remove_channel_(c, root); return true; }
    if (type == "upsert_group") { this->handle_upsert_group_(c, root); return true; }
    if (type == "remove_group") { this->handle_remove_group_(c, root); return true; }
    if (type == "group_cmd") { this->handle_group_command_(c, root); return true; }
    if (type == "set_hub_config") { this->handle_set_hub_config_(c, root); return true; }
    if (type == "export_config") { this->handle_export_config_(c, root); return true; }
    if (type == "import_config") { this->handle_import_config_(c, root); return true; }
    if (type == "learn_in_start") { this->handle_learn_in_start_(c, root); return true; }
    if (type == "learn_in_confirm_up") { this->handle_learn_in_confirm_up_(c); return true; }
    if (type == "learn_in_confirm_down") { this->handle_learn_in_confirm_down_(c); return true; }
    if (type == "learn_in_cancel") { this->handle_learn_in_cancel_(c); return true; }
    if (type == "pair_gateway_start") { this->handle_pair_gateway_start_(c, root); return true; }
    if (type == "pair_gateway_action") { this->handle_pair_gateway_action_(c, root); return true; }
    if (type == "restart") { App.safe_reboot(); return true; }

    if (type == "raw") {
      uint32_t dst_addr = parse_hex32(root, "dst_address");
      uint32_t src_addr = parse_hex32(root, "src_address");
      uint8_t channel = parse_hex_or(root, "channel", 0);
      uint8_t raw_command = parse_hex_or(root, "command", 0);
      uint8_t msg_type = parse_hex_or(root, "msg_type", packet::msg_type::COMMAND);

      // Button broadcasts (0x44) don't need dst_address — they use channel addressing
      bool is_broadcast = (msg_type == packet::msg_type::BUTTON);
      if (src_addr == 0 || (!is_broadcast && dst_addr == 0)) {
        ESP_LOGW(TAG, "Raw TX missing required fields");
        return false;
      }

      // Route through registry for known devices (non-blocking, coordinated TX)
      auto *registry = this->parent_->get_registry();
      if (registry != nullptr) {
        Device *dev = registry->find(dst_addr);
        if (dev != nullptr) {
          if (!this->dispatch_device_command_(*dev, raw_command)) {
            this->ws_send(c, "error", "{\"msg\":\"Command queue full\"}");
          }
          return true;
        }
      }

      // Unknown address → raw TX (blocking, debug only)
      uint8_t payload_1 = parse_hex_or(root, "payload_1", packet::defaults::PAYLOAD_1);
      uint8_t payload_2 = parse_hex_or(root, "payload_2", packet::default_payload_2(msg_type));
      uint8_t type2_val = parse_hex_or(root, "type2", packet::defaults::TYPE2);
      uint8_t hop = parse_hex_or(root, "hop", packet::defaults::HOP);

      bool success = this->parent_->send_raw_command(
          dst_addr, src_addr, channel, raw_command,
          payload_1, payload_2, msg_type, type2_val, hop);
      ESP_LOGI(TAG, "Raw TX to 0x%06" PRIx32 " cmd=0x%02x: %s", dst_addr, raw_command, success ? "OK" : "FAIL");
      return true;
    }

    if (!type.empty()) {
      ESP_LOGW(TAG, "Unknown WebSocket message type: %s", type.c_str());
    }
    return false;
  });
}

// ═══════════════════════════════════════════════════════════════════════════════
// WebSocket Helpers
// ═══════════════════════════════════════════════════════════════════════════════

void EleroWebServer::ws_send(struct mg_connection *c, const char *event, const std::string &data) {
  if (c == nullptr || c->is_closing)
    return;
  std::string ws_msg = build_web_json([&](JsonObject root) {
    root["event"] = event;
    root["data"] = serialized(data);
  });
  mg_ws_send(c, ws_msg.c_str(), ws_msg.size(), WEBSOCKET_OP_TEXT);
}

void EleroWebServer::ws_broadcast(const char *event, const std::string &data) {
  for (auto *c : this->ws_clients_) {
    this->ws_send(c, event, data);
  }
}

// ═══════════════════════════════════════════════════════════════════════════════
// JSON Builders
// ═══════════════════════════════════════════════════════════════════════════════

std::string EleroWebServer::build_config_json() {
  return build_web_json([this](JsonObject root) {
    auto *registry = this->parent_->get_registry();
    bool has_nvs = registry != nullptr && registry->is_nvs_enabled();

    // hub — gateway identity and operating mode
    JsonObject hub = root["hub"].to<JsonObject>();
    hub["device"] = App.get_name();
    hub["version"] = this->parent_->get_version();
    hub["mode"] = registry ? hub_mode_str(registry->hub_mode()) : "native";
    hub["crud"] = has_nvs;
    // Assign std::string by value — ArduinoJson copies, so we don't depend on
    // the registry's std::string outliving the document.
    hub["name"] = registry ? registry->hub_display_name() : App.get_name();
    const auto gateway = this->parent_->gateway_address();
    if (gateway != 0) hub["gateway_address"] = hex_str(gateway);
    hub["default_src_address"] = hex_str(default_virtual_remote_address(*this->parent_));

    // radio — RF hardware configuration and capabilities
    auto *drv = this->parent_->get_driver();
    JsonObject radio = root["radio"].to<JsonObject>();
    radio["chipset"] = drv ? drv->radio_name() : "unknown";
    radio["rx_sensitivity"] = drv ? drv->rx_sensitivity_dbm() : -104;
    JsonObject freq = radio["freq"].to<JsonObject>();
    freq["freq2"] = hex_str8(this->parent_->get_freq2());
    freq["freq1"] = hex_str8(this->parent_->get_freq1());
    freq["freq0"] = hex_str8(this->parent_->get_freq0());

    JsonArray blinds = root["blinds"].to<JsonArray>();
    JsonArray lights_arr = root["lights"].to<JsonArray>();
    JsonArray remotes_arr = root["remotes"].to<JsonArray>();
    JsonArray groups_arr = root["groups"].to<JsonArray>();
    std::set<uint32_t> remote_addrs;

    if (registry != nullptr) {
      uint32_t now = millis();

      registry->for_each_active(DeviceType::COVER, [&](const Device &dev) {
        auto snap = compute_cover_snapshot(dev, now);
        JsonObject obj = blinds.add<JsonObject>();
        obj["address"] = hex_str(dev.config.dst_address);
        obj["name"] = dev.config.name;
        const auto route = dev.default_control_link();
        obj["channel"] = route ? route->channel() : 0;
        obj["remote"] = route ? hex_str(route->transmitter()) : "";
        write_control_routes(obj, dev.control_routes);
        obj["open_ms"] = dev.config.open_duration_ms;
        obj["close_ms"] = dev.config.close_duration_ms;
        obj["supports_tilt"] = dev.config.supports_tilt != 0;
        build_cover_commands_(dev.config, obj);
        obj["enabled"] = dev.config.is_enabled();
        obj["updated_at"] = dev.config.updated_at;
        snap.to_json(obj);
        for (const auto link : dev.control_routes.links()) remote_addrs.insert(link.transmitter());
      });

      registry->for_each_active(DeviceType::LIGHT, [&](const Device &dev) {
        auto snap = compute_light_snapshot(dev, now);
        JsonObject obj = lights_arr.add<JsonObject>();
        obj["address"] = hex_str(dev.config.dst_address);
        obj["name"] = dev.config.name;
        obj["channel"] = dev.config.channel;
        obj["remote"] = hex_str(dev.config.src_address);
        obj["dim_ms"] = dev.config.dim_duration_ms;
        obj["enabled"] = dev.config.is_enabled();
        obj["updated_at"] = dev.config.updated_at;
        snap.to_json(obj);
        if (dev.config.src_address != 0) remote_addrs.insert(dev.config.src_address);
      });

      registry->for_each_active(DeviceType::REMOTE, [&](const Device &dev) {
        JsonObject obj = remotes_arr.add<JsonObject>();
        obj["address"] = hex_str(dev.config.dst_address);
        obj["name"] = dev.config.name;
        obj["updated_at"] = dev.config.updated_at;
      });

      registry->for_each_group([&](const NvsGroupConfig &group) {
        JsonObject obj = groups_arr.add<JsonObject>();
        obj["id"] = group.id;
        obj["name"] = group.name;
        JsonObject state = obj["state"].to<JsonObject>();
        state["id"] = group.id;
        registry->group_snapshot(group, now).to_json(state);
        JsonArray ids = obj["device_ids"].to<JsonArray>();
        for (uint8_t i = 0; i < group.member_count; ++i) {
          ids.add(hex_str(group.device_ids[i]));
        }
      });

      // Add transmitters from saved links without a remote profile.
      for (uint32_t addr : remote_addrs) {
        if (registry->find(addr, DeviceType::REMOTE) == nullptr) {
          JsonObject obj = remotes_arr.add<JsonObject>();
          obj["address"] = hex_str(addr);
          obj["name"] = hex_str(addr);
        }
      }
    }

    // mode and crud are in hub object above
  });
}

std::string EleroWebServer::build_device_upserted_json_(const Device &dev) {
  return build_web_json([&](JsonObject root) {
    root["address"] = hex_str(dev.config.dst_address);
    root["device_type"] = device_type_str(dev.config.type);
    root["name"] = dev.config.name;
    root["enabled"] = dev.config.is_enabled();
    root["updated_at"] = dev.config.updated_at;

    if (!dev.config.is_remote()) {
      const auto route = dev.default_control_link();
      root["channel"] = route ? route->channel() : 0;
      root["remote"] = route ? hex_str(route->transmitter()) : "";
    }
    if (dev.config.is_cover()) {
      write_control_routes(root, dev.control_routes);
      root["open_ms"] = dev.config.open_duration_ms;
      root["close_ms"] = dev.config.close_duration_ms;
      root["supports_tilt"] = dev.config.supports_tilt != 0;
      build_cover_commands_(dev.config, root);
    }
    if (dev.config.is_light()) {
      root["dim_ms"] = dev.config.dim_duration_ms;
    }
  });
}

std::string EleroWebServer::build_group_json_(const NvsGroupConfig &group) const {
  return build_web_json([&](JsonObject root) {
    root["id"] = group.id;
    root["name"] = group.name;
    if (const auto *registry = this->parent_->get_registry(); registry != nullptr) {
      JsonObject state = root["state"].to<JsonObject>();
      state["id"] = group.id;
      registry->group_snapshot(group, millis()).to_json(state);
    }
    JsonArray ids = root["device_ids"].to<JsonArray>();
    for (uint8_t i = 0; i < group.member_count; ++i) {
      ids.add(hex_str(group.device_ids[i]));
    }
  });
}

std::string EleroWebServer::build_learn_in_state_json_() const {
  if (this->parent_ == nullptr) {
    return "{\"state\":\"idle\",\"active\":false,\"busy\":false}";
  }

  const auto &learn_in = this->parent_->learn_in();
  return build_web_json([&](JsonObject root) {
    root["state"] = learn_in_state_str(this->parent_->learn_in_state());
    root["active"] = this->parent_->is_learn_in_active();
    root["busy"] = learn_in.is_busy();
    if (learn_in.src_addr() != 0) {
      root["src_address"] = hex_str(learn_in.src_addr());
      root["channel"] = learn_in.channel();
    }
    if (learn_in.receiver() != 0) {
      root["receiver_address"] = hex_str(learn_in.receiver());
      root["pairing_session"] = learn_in.pairing_session();
    }
  });
}

// ═══════════════════════════════════════════════════════════════════════════════
// Device Config Parser (shared by save/update)
// ═══════════════════════════════════════════════════════════════════════════════

bool EleroWebServer::dispatch_device_command_(Device &dev, uint8_t cmd_byte) {
  auto *registry = this->parent_->get_registry();
  if (registry == nullptr) {
    ESP_LOGW(TAG, "No registry for command dispatch");
    return false;
  }

  if (dev.is_cover()) return registry->command_cover(dev, cmd_byte);
  if (dev.is_light()) return registry->command_light(dev, cmd_byte);
  return dev.sender.enqueue(cmd_byte);
}

bool EleroWebServer::parse_device_config_(JsonObject root, NvsDeviceConfig &config, std::string &error,
                                        bool preserve_commands) {
  if (!parse_device_type(root["device_type"] | "", config.type)) {
    error = "Invalid device_type";
    return false;
  }

  uint32_t dst_addr = parse_hex32(root, "dst_address");
  if (dst_addr == 0) {
    error = "Missing dst_address";
    return false;
  }
  config.dst_address = dst_addr;
  if (preserve_commands && config.is_cover() && this->parent_ != nullptr) {
    auto *registry = this->parent_->get_registry();
    const auto *existing = registry != nullptr ? registry->find(dst_addr, DeviceType::COVER) : nullptr;
    if (existing != nullptr) {
      config.set_step_mode(existing->config.is_step_mode());
      config.set_step_tilt(existing->config.is_step_tilt());
      config.supports_tilt = existing->config.supports_tilt;
      config.ha_device_class = existing->config.ha_device_class;
      config.command_up = existing->config.configured_command(packet::command::UP);
      config.command_down = existing->config.configured_command(packet::command::DOWN);
      config.command_stop = existing->config.configured_command(packet::command::STOP);
      config.command_check = existing->config.configured_command(packet::command::CHECK);
      config.command_tilt = existing->config.configured_command(packet::command::TILT);
    }
  }

  const char *name = root["name"];
  if (name != nullptr) {
    config.set_name(name);
  }

  // Enabled flag (defaults to true if not specified)
  config.set_enabled(root["enabled"] | true);

  // RF params (covers and lights only)
  if (!config.is_remote()) {
    config.src_address = parse_hex32(root, "src_address");
    if (!root["channel"].isUnbound()) {
      if (!root["channel"].is<uint8_t>()) {
        error = "Channel must be an integer from 0 to 255";
        return false;
      }
      config.channel = root["channel"].as<uint8_t>();
    }
    config.hop = parse_hex_or(root, "hop", packet::defaults::HOP);
    config.payload_1 = parse_hex_or(root, "payload_1", packet::defaults::PAYLOAD_1);
    config.payload_2 = parse_hex_or(root, "payload_2", packet::defaults::PAYLOAD_2);
    config.type_byte = parse_hex_or(root, "msg_type", packet::msg_type::COMMAND);
    config.type2 = parse_hex_or(root, "type2", packet::defaults::TYPE2);

    // Timing
    if (root["open_duration_ms"].is<uint32_t>()) config.open_duration_ms = root["open_duration_ms"].as<uint32_t>();
    if (root["close_duration_ms"].is<uint32_t>()) config.close_duration_ms = root["close_duration_ms"].as<uint32_t>();

    if (config.is_cover()) {
      if (root["ha_device_class"].is<uint8_t>()) config.ha_device_class = root["ha_device_class"].as<uint8_t>();
      if (!root["movement_mode"].isNull()) {
        if (!root["movement_mode"].is<const char *>()) {
          error = "Invalid movement_mode";
          return false;
        }
        const char *mode = root["movement_mode"].as<const char *>();
        if (strcmp(mode, "standard") != 0 && strcmp(mode, "step") != 0) {
          error = "Invalid movement_mode";
          return false;
        }
        config.set_step_mode(strcmp(mode, "step") == 0);
      }
      if (!root["tilt_mode"].isUnbound()) {
        if (!root["tilt_mode"].is<const char *>()) {
          error = "Invalid tilt_mode";
          return false;
        }
        const char *mode = root["tilt_mode"].as<const char *>();
        if (strcmp(mode, "preset") != 0 && strcmp(mode, "step") != 0) {
          error = "Invalid tilt_mode";
          return false;
        }
        config.set_step_tilt(strcmp(mode, "step") == 0);
      }
      config.supports_tilt = (root["supports_tilt"] | (config.supports_tilt != 0)) ? 1 : 0;
      struct CommandField { const char *key; uint8_t *value; };
      const CommandField commands[] = {
          {"command_up", &config.command_up}, {"command_down", &config.command_down},
          {"command_stop", &config.command_stop}, {"command_check", &config.command_check},
          {"command_tilt", &config.command_tilt},
      };
      for (const auto &field : commands) {
        if (root[field.key].isNull()) continue;
        unsigned long value;
        if (root[field.key].is<const char *>()) {
          const char *text = root[field.key].as<const char *>();
          char *end = nullptr;
          value = strtoul(text, &end, 0);
          if (end == text || *end != '\0') {
            error = std::string("Invalid command byte: ") + field.key;
            return false;
          }
        } else if (root[field.key].is<uint32_t>()) {
          value = root[field.key].as<uint32_t>();
        } else {
          error = std::string("Invalid command byte: ") + field.key;
          return false;
        }
        if (value > 255) {
          error = std::string("Command byte outside 0..255: ") + field.key;
          return false;
        }
        *field.value = static_cast<uint8_t>(value);
      }
      config.flags |= NvsDeviceConfig::FLAG_COMMAND_BYTES;
    }
    if (config.is_light()) {
      if (root["dim_duration_ms"].is<uint32_t>()) config.dim_duration_ms = root["dim_duration_ms"].as<uint32_t>();
    }
  }

  return true;
}

bool EleroWebServer::parse_group_config_(JsonObject root, NvsGroupConfig &config, std::string &error) {
  const char *id = root["id"];
  if (id == nullptr || id[0] == '\0') {
    error = "Missing group id";
    return false;
  }
  if (strlen(id) >= NVS_GROUP_ID_MAX) {
    error = "Group id is too long";
    return false;
  }
  config.set_id(id);

  const char *name = root["name"];
  if (name == nullptr || name[0] == '\0') {
    error = "Missing group name";
    return false;
  }
  if (strlen(name) >= NVS_NAME_MAX) {
    error = "Group name is too long";
    return false;
  }
  config.set_name(name);

  if (!root["device_ids"].is<JsonArray>()) {
    error = "Missing device_ids";
    return false;
  }
  JsonArray ids = root["device_ids"].as<JsonArray>();
  if (ids.size() == 0) {
    error = "Group requires at least 1 device";
    return false;
  }
  if (ids.size() > NVS_GROUP_MAX_MEMBERS) {
    error = "Too many group members";
    return false;
  }

  uint8_t count = 0;
  for (JsonVariant v : ids) {
    uint32_t addr = 0;
    if (v.is<const char *>()) {
      addr = (uint32_t) strtoul(v.as<const char *>(), nullptr, 0);
    } else {
      addr = v.as<uint32_t>();
    }
    if (addr == 0) {
      error = "Invalid device id";
      return false;
    }
    config.device_ids[count++] = addr;
  }
  config.member_count = count;
  return true;
}

// ═══════════════════════════════════════════════════════════════════════════════
// Device CRUD Handlers (MQTT mode)
// ═══════════════════════════════════════════════════════════════════════════════

void EleroWebServer::handle_upsert_device_(struct mg_connection *c, JsonObject root) {
  auto *registry = this->parent_->get_registry();
  if (registry == nullptr || !registry->is_nvs_enabled()) {
    this->ws_send(c, "error", "{\"msg\":\"Device CRUD requires elero_nvs or elero_mqtt\"}");
    return;
  }

  NvsDeviceConfig config{};
  std::string error;
  if (!parse_device_config_(root, config, error, true)) {
    this->ws_send(c, "error", build_web_json([&](JsonObject r) { r["msg"] = error; }));
    return;
  }

  if (registry->upsert(config) == nullptr) {
    this->ws_send(c, "error", "{\"msg\":\"Failed to upsert device\"}");
  }
}

void EleroWebServer::handle_forget_link_(struct mg_connection *c, JsonObject root) {
  auto *registry = this->parent_->get_registry();
  const auto receiver = parse_control_address(root["receiver_address"]);
  const auto link = parse_control_link(root);
  auto *cover = registry != nullptr && registry->is_nvs_enabled()
      ? registry->find(receiver, DeviceType::COVER) : nullptr;
  if (cover == nullptr || !link.valid() || !registry->forget_control_link(*cover, link)) {
    this->ws_send(c, "error", "{\"msg\":\"Cannot forget the saved link.\"}");
  }
}

void EleroWebServer::handle_remove_channel_(struct mg_connection *c, JsonObject root) {
  const auto link = parse_control_link(root);
  const auto addresses = root["expected_receivers"].as<JsonArrayConst>();
  if (!root["confirmed"].is<bool>() || !root["confirmed"].as<bool>() || !link.valid() ||
      addresses.size() == 0 || addresses.size() > DeviceRegistry::MAX_DEVICES) {
    this->ws_send(c, "error", "{\"msg\":\"Review and confirm the channel and its receivers.\"}");
    return;
  }
  std::array<uint32_t, DeviceRegistry::MAX_DEVICES> expected{};
  size_t count = 0;
  for (const auto field : addresses) {
    const auto receiver = parse_control_address(field);
    if (receiver == 0) {
      this->ws_send(c, "error", "{\"msg\":\"Invalid receiver address.\"}");
      return;
    }
    expected[count++] = receiver;
  }
  const char *error = this->parent_->remove_gateway_channel(link, {expected.data(), count});
  if (error != nullptr) {
    this->ws_send(c, "error", build_web_json([&](JsonObject out) { out["msg"] = error; }));
  }
}

void EleroWebServer::handle_remove_device_(struct mg_connection *c, JsonObject root) {
  auto *registry = this->parent_->get_registry();
  if (registry == nullptr || !registry->is_nvs_enabled()) {
    this->ws_send(c, "error", "{\"msg\":\"Device CRUD requires elero_nvs or elero_mqtt\"}");
    return;
  }

  uint32_t addr = parse_hex32(root, "dst_address");
  if (addr == 0) {
    this->ws_send(c, "error", "{\"msg\":\"Missing dst_address\"}");
    return;
  }

  DeviceType type;
  if (!parse_device_type(root["device_type"] | "", type)) {
    this->ws_send(c, "error", "{\"msg\":\"Invalid device_type\"}");
    return;
  }

  if (!registry->remove(addr, type)) {
    this->ws_send(c, "error", "{\"msg\":\"Failed to remove device\"}");
  }
}

void EleroWebServer::handle_upsert_group_(struct mg_connection *c, JsonObject root) {
  auto *registry = this->parent_->get_registry();
  if (registry == nullptr || !registry->is_nvs_enabled()) {
    this->ws_send(c, "error", "{\"msg\":\"Group CRUD requires elero_nvs or elero_mqtt\"}");
    return;
  }

  NvsGroupConfig config{};
  std::string error;
  if (!parse_group_config_(root, config, error)) {
    this->ws_send(c, "error", build_web_json([&](JsonObject r) { r["msg"] = error; }));
    return;
  }

  if (registry->upsert_group(config, &error) == nullptr) {
    this->ws_send(c, "error", build_web_json([&](JsonObject r) { r["msg"] = error.empty() ? "Failed to upsert group" : error; }));
  }
}

void EleroWebServer::handle_remove_group_(struct mg_connection *c, JsonObject root) {
  auto *registry = this->parent_->get_registry();
  if (registry == nullptr || !registry->is_nvs_enabled()) {
    this->ws_send(c, "error", "{\"msg\":\"Group CRUD requires elero_nvs or elero_mqtt\"}");
    return;
  }

  const char *id = root["id"];
  if (id == nullptr || id[0] == '\0') {
    this->ws_send(c, "error", "{\"msg\":\"Missing group id\"}");
    return;
  }
  if (!registry->remove_group(id)) {
    this->ws_send(c, "error", "{\"msg\":\"Failed to remove group\"}");
  }
}

void EleroWebServer::handle_group_command_(struct mg_connection *c, JsonObject root) {
  auto *registry = this->parent_->get_registry();
  if (registry == nullptr) {
    ESP_LOGW(TAG, "Group command rejected: registry unavailable");
    this->ws_send(c, "error", "{\"msg\":\"Registry unavailable\"}");
    return;
  }

  const char *id = root["id"];
  const char *action_str = root["action"];
  if (id == nullptr || id[0] == '\0' || action_str == nullptr) {
    ESP_LOGW(TAG, "Group command rejected: missing fields");
    this->ws_send(c, "error", "{\"msg\":\"Missing group command fields\"}");
    return;
  }
  uint8_t cmd_byte = elero_action_to_command(action_str);
  if (cmd_byte == packet::command::INVALID) {
    ESP_LOGW(TAG, "Group command rejected: invalid action '%s' for group '%s'", action_str, id);
    this->ws_send(c, "error", "{\"msg\":\"Invalid group action\"}");
    return;
  }

  ESP_LOGI(TAG, "Group command request: id='%s' action='%s' cmd=0x%02x", id, action_str, cmd_byte);
  std::string error;
  if (!registry->command_saved_group(id, cmd_byte, &error)) {
    const std::string msg = error.empty() ? "Failed to command group" : error;
    ESP_LOGW(TAG, "Group command rejected for '%s': %s", id, msg.c_str());
    this->ws_send(c, "error", build_web_json([&](JsonObject r) { r["msg"] = msg; }));
    return;
  }
  ESP_LOGI(TAG, "Group command accepted: id='%s' action='%s'", id, action_str);
}

// ═══════════════════════════════════════════════════════════════════════════════
// Backup / Restore (export_config / import_config)
// ═══════════════════════════════════════════════════════════════════════════════

// Keep ConfigSnapshot in asyncapi.yaml in sync with this version.
constexpr uint8_t SNAPSHOT_VERSION = 3;

void EleroWebServer::build_cover_commands_(const NvsDeviceConfig &cfg, JsonObject out) {
  out["movement_mode"] = cfg.is_step_mode() ? "step" : "standard";
  out["tilt_mode"] = cfg.is_step_tilt() ? "step" : "preset";
  out["command_up"] = hex_str8(cfg.configured_command(packet::command::UP));
  out["command_down"] = hex_str8(cfg.configured_command(packet::command::DOWN));
  out["command_stop"] = hex_str8(cfg.configured_command(packet::command::STOP));
  out["command_check"] = hex_str8(cfg.configured_command(packet::command::CHECK));
  out["command_tilt"] = hex_str8(cfg.configured_command(packet::command::TILT));
}

void EleroWebServer::build_device_snapshot_(const Device &dev, JsonObject out) {
  const auto &cfg = dev.config;
  out["device_type"] = device_type_str(cfg.type);
  out["dst_address"] = hex_str(cfg.dst_address);
  out["name"] = cfg.name;
  out["enabled"] = cfg.is_enabled();

  if (cfg.is_light()) {
    out["src_address"] = hex_str(cfg.src_address);
    out["channel"] = cfg.channel;
  }
  if (!cfg.is_remote()) {
    out["hop"] = hex_str8(cfg.hop);
    out["payload_1"] = hex_str8(cfg.payload_1);
    out["payload_2"] = hex_str8(cfg.payload_2);
    out["msg_type"] = hex_str8(cfg.type_byte);
    out["type2"] = hex_str8(cfg.type2);
  }
  if (cfg.is_cover()) {
    write_control_routes(out, dev.control_routes);
    out["open_duration_ms"] = cfg.open_duration_ms;
    out["close_duration_ms"] = cfg.close_duration_ms;
    out["supports_tilt"] = cfg.supports_tilt != 0;
    build_cover_commands_(cfg, out);
    out["ha_device_class"] = cfg.ha_device_class;
  }
  if (cfg.is_light()) {
    out["dim_duration_ms"] = cfg.dim_duration_ms;
  }
}

std::string EleroWebServer::build_config_snapshot_json_() {
  return build_web_json([this](JsonObject root) {
    auto *registry = this->parent_->get_registry();

    root["snapshot_version"] = SNAPSHOT_VERSION;
    root["exported_at"] = millis();

    JsonObject exporter = root["exporter"].to<JsonObject>();
    exporter["device"] = App.get_name();
    exporter["version"] = this->parent_->get_version();

    JsonObject hub = root["hub"].to<JsonObject>();
    // Only include the override if one is set; absence == "no override".
    if (registry != nullptr) {
      const std::string &display = registry->hub_display_name();
      // We want the persisted *override*, not the effective name. The display
      // name is override-or-default; if it equals the default, no override is set.
      const std::string &def = registry->hub_default_name();
      if (display != def) {
        hub["name_override"] = display;
      }
    }

    JsonArray devices = root["devices"].to<JsonArray>();
    JsonArray groups = root["groups"].to<JsonArray>();
    if (registry != nullptr) {
      registry->for_each_active([&](const Device &dev) {
        // Skip auto-discovered remotes that haven't been persisted yet.
        if (dev.config.updated_at == 0) return;
        JsonObject obj = devices.add<JsonObject>();
        this->build_device_snapshot_(dev, obj);
      });
      registry->for_each_group([&](const NvsGroupConfig &group) {
        JsonObject obj = groups.add<JsonObject>();
        obj["id"] = group.id;
        obj["name"] = group.name;
        JsonArray ids = obj["device_ids"].to<JsonArray>();
        for (uint8_t i = 0; i < group.member_count; ++i) {
          ids.add(hex_str(group.device_ids[i]));
        }
      });
    }
  });
}

void EleroWebServer::handle_export_config_(struct mg_connection *c, JsonObject /*root*/) {
  std::string snapshot = this->build_config_snapshot_json_();
  this->ws_send(c, "config_snapshot", snapshot);
  ESP_LOGI(TAG, "Sent config snapshot (%zu bytes)", snapshot.size());
}

void EleroWebServer::handle_import_config_(struct mg_connection *c, JsonObject root) {
  auto *registry = this->parent_->get_registry();
  if (registry == nullptr || !registry->is_nvs_enabled()) {
    this->ws_send(c, "error", "{\"msg\":\"Import requires elero_nvs or elero_mqtt\"}");
    return;
  }

  if (!root["snapshot"].is<JsonObject>()) {
    this->ws_send(c, "error", "{\"msg\":\"Missing 'snapshot' object\"}");
    return;
  }
  JsonObject snap = root["snapshot"].as<JsonObject>();

  uint32_t snap_version = snap["snapshot_version"] | 0;
  if (snap_version == 0 || snap_version > SNAPSHOT_VERSION) {
    char buf[96];
    snprintf(buf, sizeof(buf),
             "{\"msg\":\"Unsupported snapshot_version %u (max %u)\"}",
             (unsigned) snap_version, (unsigned) SNAPSHOT_VERSION);
    this->ws_send(c, "error", buf);
    return;
  }

  uint32_t added = 0;
  uint32_t updated = 0;
  uint32_t skipped = 0;
  uint32_t groups_added = 0;
  uint32_t groups_updated = 0;
  uint32_t groups_skipped = 0;
  bool hub_applied = false;

  // Collect errors as a serialized JSON array (built incrementally to avoid
  // building two ArduinoJson docs at once).
  std::string errors_json = "[";
  auto append_error = [&](int idx, const std::string &msg) {
    if (errors_json.size() > 1) errors_json += ',';
    std::string entry = build_web_json([&](JsonObject e) {
      e["index"] = idx;
      e["msg"] = msg;
    });
    errors_json += entry;
  };

  // Apply hub overrides (currently just name_override). set_hub_name_override
  // returns false when the value matches what's already persisted — avoid
  // claiming a no-op as a successful restore in the import_result toast.
  if (snap["hub"].is<JsonObject>()) {
    JsonObject hub_obj = snap["hub"].as<JsonObject>();
    if (hub_obj["name_override"].is<const char *>()) {
      const char *name = hub_obj["name_override"].as<const char *>();
      hub_applied = registry->set_hub_name_override(name == nullptr ? "" : name);
    }
  }

  // Apply each device through parse_device_config_ + upsert.
  if (snap["devices"].is<JsonArray>()) {
    JsonArray devs = snap["devices"].as<JsonArray>();
    int idx = -1;
    for (JsonVariant v : devs) {
      ++idx;
      if (!v.is<JsonObject>()) {
        append_error(idx, "Device entry is not an object");
        ++skipped;
        continue;
      }
      JsonObject obj = v.as<JsonObject>();
      NvsDeviceConfig cfg{};
      std::string error;
      if (!this->parse_device_config_(obj, cfg, error)) {
        append_error(idx, error);
        ++skipped;
        continue;
      }

      std::optional<ControlRoutes> routes;
      if (cfg.is_cover()) {
        routes = snap_version >= 3 ? read_control_routes(obj, error) : legacy_control_routes(cfg);
        if (!routes) {
          append_error(idx, error);
          ++skipped;
          continue;
        }
      }
      bool was_existing = (registry->find(cfg.dst_address, cfg.type) != nullptr);
      if (registry->upsert(cfg, std::move(routes)) == nullptr) {
        append_error(idx, "Failed to save device");
        ++skipped;
        continue;
      }
      if (was_existing) ++updated; else ++added;
    }
  }

  if (snap["groups"].is<JsonArray>()) {
    JsonArray group_arr = snap["groups"].as<JsonArray>();
    int idx = -1;
    for (JsonVariant v : group_arr) {
      ++idx;
      if (!v.is<JsonObject>()) {
        append_error(idx, "Group entry is not an object");
        ++groups_skipped;
        continue;
      }
      JsonObject obj = v.as<JsonObject>();
      NvsGroupConfig cfg{};
      std::string error;
      if (!this->parse_group_config_(obj, cfg, error)) {
        append_error(idx, error);
        ++groups_skipped;
        continue;
      }
      bool was_existing = (registry->find_group(cfg.id) != nullptr);
      if (registry->upsert_group(cfg, &error) == nullptr) {
        append_error(idx, error.empty() ? "Failed to upsert group" : error);
        ++groups_skipped;
        continue;
      }
      if (was_existing) ++groups_updated; else ++groups_added;
    }
  }

  errors_json += "]";

  std::string reply = build_web_json([&](JsonObject r) {
    r["added"] = added;
    r["updated"] = updated;
    r["skipped"] = skipped;
    r["groups_added"] = groups_added;
    r["groups_updated"] = groups_updated;
    r["groups_skipped"] = groups_skipped;
    r["hub_applied"] = hub_applied;
    r["errors"] = serialized(errors_json);
  });
  this->ws_send(c, "import_result", reply);
  ESP_LOGI(TAG, "Import: %u added, %u updated, %u skipped, %u groups added, %u groups updated, %u groups skipped, hub_applied=%d",
           (unsigned) added, (unsigned) updated, (unsigned) skipped,
           (unsigned) groups_added, (unsigned) groups_updated, (unsigned) groups_skipped, hub_applied);
}

void EleroWebServer::handle_set_hub_config_(struct mg_connection *c, JsonObject root) {
  auto *registry = this->parent_->get_registry();
  if (registry == nullptr) {
    this->ws_send(c, "error", "{\"msg\":\"Registry unavailable\"}");
    return;
  }
  // `name`: empty/missing clears the override and falls back to the YAML default.
  const char *name = root["name"] | "";
  registry->set_hub_name_override(name);

  // Broadcast updated config to all clients so frontends refresh.
  // Capture the name by value to keep the JSON build pure of registry lifetime.
  std::string display_name = registry->hub_display_name();
  this->ws_broadcast("hub_config", build_web_json([&display_name](JsonObject r) {
    r["name"] = display_name;
  }));
}

void EleroWebServer::handle_learn_in_start_(struct mg_connection *c, JsonObject root) {
  if (this->parent_ == nullptr) {
    this->ws_send(c, "error", "{\"msg\":\"Hub unavailable\"}");
    return;
  }

  LearnInStartRequest request{};
  request.src_addr = parse_hex32(root, "src_address");
  if (request.src_addr == 0) {
    request.src_addr = default_virtual_remote_address(*this->parent_);
  }
  request.channel = root["channel"] | 0;
  request.packets = parse_hex_or(root, "packets", packet::program::PACKETS);
  request.session_timeout_ms = root["session_timeout_ms"] | 300000;

  if (!this->parent_->start_learn_in(request)) {
    this->ws_send(c, "error", "{\"msg\":\"Failed to start learn-in\"}");
    return;
  }
  this->ws_broadcast("learn_in_state", this->build_learn_in_state_json_());
}

void EleroWebServer::handle_learn_in_confirm_up_(struct mg_connection *c) {
  if (this->parent_ == nullptr || !this->parent_->confirm_learn_in_up()) {
    this->ws_send(c, "error", "{\"msg\":\"Failed to confirm learn-in UP step\"}");
    return;
  }
  this->ws_broadcast("learn_in_state", this->build_learn_in_state_json_());
}

void EleroWebServer::handle_learn_in_confirm_down_(struct mg_connection *c) {
  if (this->parent_ == nullptr || !this->parent_->confirm_learn_in_down()) {
    this->ws_send(c, "error", "{\"msg\":\"Failed to confirm learn-in DOWN step\"}");
    return;
  }
  this->ws_broadcast("learn_in_state", this->build_learn_in_state_json_());
}

void EleroWebServer::handle_learn_in_cancel_(struct mg_connection *c) {
  if (this->parent_ == nullptr) {
    this->ws_send(c, "error", "{\"msg\":\"Hub unavailable\"}");
    return;
  }
  this->parent_->cancel_learn_in();
  this->ws_broadcast("learn_in_state", this->build_learn_in_state_json_());
}

void EleroWebServer::handle_pair_gateway_start_(struct mg_connection *c, JsonObject root) {
  const auto receiver = parse_pairing_address(root["receiver_address"]);
  const auto handheld = parse_pairing_address(root["handheld_address"]);
  const char *error = "Invalid blind, handheld link, or gateway channel.";
  if (this->parent_ && receiver != 0 && handheld != 0 &&
      root["handheld_channel"].is<uint8_t>() && root["gateway_channel"].is<uint8_t>()) {
    error = this->parent_->start_gateway_pairing(receiver, handheld, root["handheld_channel"].as<uint8_t>(),
                                                 root["gateway_channel"].as<uint8_t>());
  }
  if (error != nullptr) {
    this->ws_send(c, "error", build_web_json([&](JsonObject r) { r["msg"] = error; }));
  }
}

void EleroWebServer::handle_pair_gateway_action_(struct mg_connection *c, JsonObject root) {
  using Action = Elero::GatewayPairingAction;
  static constexpr std::pair<std::string_view, Action> actions[] = {
      {"confirm_up", Action::CONFIRM_UP}, {"confirm_down", Action::CONFIRM_DOWN},
      {"test_up", Action::TEST_UP}, {"test_down", Action::TEST_DOWN},
      {"stop", Action::STOP}, {"save", Action::SAVE}, {"cancel", Action::CANCEL},
  };
  const std::string_view name = root["action"] | "";
  const auto *action = std::find_if(std::begin(actions), std::end(actions),
                                    [name](const auto &entry) { return entry.first == name; });
  const char *error = "Invalid gateway pairing action.";
  if (this->parent_ && action != std::end(actions) && root["session"].is<uint32_t>() &&
      (root["select_as_default"].isNull() || root["select_as_default"].is<bool>())) {
    error = this->parent_->gateway_pairing_action(root["session"].as<uint32_t>(), action->second,
                                                  root["select_as_default"] | false);
  }
  if (error != nullptr) {
    this->ws_send(c, "error", build_web_json([&](JsonObject r) { r["msg"] = error; }));
  }
}

}  // namespace elero
}  // namespace esphome
