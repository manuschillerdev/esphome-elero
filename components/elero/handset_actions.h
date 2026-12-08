#pragma once

#include <array>
#include <cstdint>
#include "elero_packet.h"
#include "elero_strings.h"

namespace esphome::elero {

enum class HandsetReceiver : uint8_t { COVER, LIGHT, DIMMABLE_LIGHT, ANY };

struct HandsetAction {
    const char *id;
    const char *name;
    uint8_t command;
    HandsetReceiver receiver;
    bool short_press{false};
};

inline constexpr std::array ELERO_HANDSET_ACTIONS{
    HandsetAction{action::UP, "Up", packet::command::UP, HandsetReceiver::COVER},
    HandsetAction{action::DOWN, "Down", packet::command::DOWN, HandsetReceiver::COVER},
    HandsetAction{action::STOP, "Stop", packet::command::STOP, HandsetReceiver::ANY},
    HandsetAction{action::STEP_UP, "Short press up", packet::command::UP, HandsetReceiver::COVER, true},
    HandsetAction{action::STEP_DOWN, "Short press down", packet::command::DOWN, HandsetReceiver::COVER, true},
    HandsetAction{action::FULL_UP, "Full up", packet::command::FULL_UP, HandsetReceiver::COVER},
    HandsetAction{action::FULL_DOWN, "Full down", packet::command::FULL_DOWN, HandsetReceiver::COVER},
    HandsetAction{action::TILT, "Saved tilt", packet::command::TILT, HandsetReceiver::COVER},
    HandsetAction{action::INT, "Intermediate position", packet::command::INTERMEDIATE, HandsetReceiver::COVER},
    HandsetAction{action::ON, "On", packet::command::UP, HandsetReceiver::LIGHT},
    HandsetAction{action::OFF, "Off", packet::command::DOWN, HandsetReceiver::LIGHT},
    HandsetAction{action::DIM_UP, "Dim up", packet::command::UP, HandsetReceiver::DIMMABLE_LIGHT},
    HandsetAction{action::DIM_DOWN, "Dim down", packet::command::DOWN, HandsetReceiver::DIMMABLE_LIGHT},
    HandsetAction{action::CHECK, "Check status", packet::command::CHECK, HandsetReceiver::ANY},
};

inline constexpr const char *ELERO_HANDSET_NO_CHANNEL = "Select a channel";

}  // namespace esphome::elero
