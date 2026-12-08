#include <gtest/gtest.h>
#include "elero_web/web_json.h"
#include "elero_web/control_routes_json.h"

using esphome::elero::build_web_json;

TEST(WebJson, FullDeviceListAndEnvelopeExceedEspHomeSerializationCap) {
  const std::string name = "Cover \"with quotes\" \\ ";
  const auto config = build_web_json([&](JsonObject root) {
    auto devices = root["blinds"].to<JsonArray>();
    for (int i = 0; i < 48; ++i) {
      auto dev = devices.add<JsonObject>();
      dev["name"] = name;
      dev["address"] = i + 1;
      dev["command_up"] = "0x21";
      dev["command_down"] = "0x44";
      dev["command_stop"] = "0x10";
      dev["command_check"] = "0x00";
      dev["command_tilt"] = "0x24";
    }
    auto groups = root["groups"].to<JsonArray>();
    auto group = groups.add<JsonObject>();
    group["id"] = "last-group";
    group["device_ids"].to<JsonArray>().add(48);
  });
  ASSERT_GT(config.size(), 5120u);
  const auto message = build_web_json([&](JsonObject root) {
    root["event"] = "config";
    root["data"] = serialized(config);
  });
  JsonDocument parsed;
  ASSERT_FALSE(deserializeJson(parsed, message));
  EXPECT_EQ(parsed["event"].as<std::string>(), "config");
  EXPECT_EQ(parsed["data"]["blinds"].size(), 48u);
  EXPECT_EQ(parsed["data"]["blinds"][47]["name"].as<std::string>(), name);
  EXPECT_EQ(parsed["data"]["blinds"][47]["command_down"].as<std::string>(), "0x44");
  EXPECT_EQ(parsed["data"]["groups"][0]["device_ids"][0].as<int>(), 48);
}

TEST(WebJson, EmptyDocumentRemainsValid) {
  EXPECT_EQ(build_web_json([](JsonObject) {}), "{}");
}

TEST(WebJson, CoverLinksRoundTripWithAndWithoutDefault) {
  using namespace esphome::elero;
  ControlRoutes routes;
  const auto channel_zero = ControlLink::from(0xAABBCC, 0);
  const auto alternate = ControlLink::from(0xDDEEFF, 83);
  ASSERT_TRUE(routes.add(alternate));
  ASSERT_TRUE(routes.add(channel_zero));
  for (const bool select : {false, true}) {
    if (select) ASSERT_TRUE(routes.select(channel_zero));
    const auto json = build_web_json([&](JsonObject root) { write_control_routes(root, routes); });
    JsonDocument document;
    ASSERT_FALSE(deserializeJson(document, json));
    EXPECT_EQ(document["links"][1]["src_address"], "0xaabbcc");
    EXPECT_EQ(document["links"][1]["channel"], 0);
    if (select) EXPECT_EQ(document["default_link"], 1);
    else EXPECT_TRUE(document["default_link"].isNull());
    std::string error;
    const auto parsed = read_control_routes(document.as<JsonObjectConst>(), error);
    ASSERT_TRUE(parsed) << error;
    EXPECT_EQ(parsed->links().size(), 2u);
    EXPECT_TRUE(parsed->contains(alternate));
    EXPECT_EQ(parsed->selected(), select ? std::optional{channel_zero} : std::nullopt);
  }
}

TEST(WebJson, InvalidCoverLinksAreRejected) {
  using namespace esphome::elero;
  for (const auto *json : {
      R"({"links":[{"src_address":"0xaabbcc","channel":0},{"src_address":"0xaabbcc","channel":0}],"default_link":0})",
      R"({"links":[],"default_link":0})",
      R"({"links":[{"src_address":"0xaabbcc","channel":0}],"default_link":0.1})",
      R"({"links":[{"src_address":"0xaabbcc","channel":256}],"default_link":null})",
      R"({"links":[{"src_address":"0xaabbcc"}],"default_link":null})",
      R"({"links":[]})",
  }) {
    JsonDocument document;
    ASSERT_FALSE(deserializeJson(document, json));
    std::string error;
    EXPECT_FALSE(read_control_routes(document.as<JsonObjectConst>(), error)) << json;
    EXPECT_FALSE(error.empty());
  }
}
