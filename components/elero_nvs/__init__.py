from typing import cast

import esphome.codegen as cg
import esphome.config_validation as cv
from esphome.const import CONF_DEVICES, CONF_ESPHOME
from esphome.core import CORE
from esphome.core.entity_helpers import register_device_class, register_unit_of_measurement

from ..elero import CONF_ELERO_ID, CONF_REGISTRY_ID, DeviceRegistry, OutputAdapter, elero_ns

DEPENDENCIES = ["elero"]
AUTO_LOAD = ["json", "cover", "light", "button", "select", "binary_sensor", "sensor", "text_sensor"]
CODEOWNERS = ["@manuschillerdev"]

NvsAdapter = elero_ns.class_("NvsAdapter", cg.Component, OutputAdapter)
NvsLightState = elero_ns.class_("NvsLightState", cg.Component)
# Keep in sync with DeviceRegistry::MAX_DEVICES.
MAX_DEVICES = 48
MAX_GROUPS = 16
# Keep in sync with ELERO_COVER_ACTIONS; a C++ assertion checks the count.
COVER_ACTION_BUTTON_COUNT = 4
HANDSET_ACTION_BUTTON_COUNT = 14
_LIGHT_SLOT_IDS = [f"light_slot_{i}_id" for i in range(MAX_DEVICES + MAX_GROUPS)]

CONF_NVS_ADAPTER_ID = "nvs_adapter_id"

CONFIG_SCHEMA = cv.Schema(
    {
        cv.GenerateID(CONF_ELERO_ID): cv.use_id(elero_ns.class_("Elero")),
        cv.GenerateID(CONF_REGISTRY_ID): cv.use_id(DeviceRegistry),
        cv.GenerateID(CONF_NVS_ADAPTER_ID): cv.declare_id(NvsAdapter),
        **{cv.GenerateID(key): cv.declare_id(NvsLightState) for key in _LIGHT_SLOT_IDS},
    }
)


async def to_code(config):
    registry = await cg.get_variable(config[CONF_REGISTRY_ID])

    # Enable NVS persistence on the unified device registry.
    cg.add(registry.set_nvs_enabled(True))
    cg.add_define("ELERO_COVER_ACTION_BUTTON_COUNT", COVER_ACTION_BUTTON_COUNT)

    # If elero_mqtt is loaded, it handles entity publishing via MQTT discovery.
    # Otherwise, create an NVS adapter that builds ESPHome entities from NVS at boot.
    if "elero_mqtt" not in CORE.loaded_integrations:
        cg.add(registry.set_hub_mode(cg.RawExpression("elero::HubMode::NATIVE")))

        # Ensure cover/light/button framework is enabled — ESPHome normally sets these
        # defines when it sees a `cover:`/`light:` block in YAML, but here entities
        # are created at runtime from NVS. Counts are pre-sized to MAX_DEVICES
        # since the actual count isn't known at codegen.
        cg.add_define("USE_COVER")
        cg.add_define("USE_LIGHT")
        cg.add_define("USE_BUTTON")
        cg.add_define("USE_SENSOR")
        cg.add_define("USE_BINARY_SENSOR")
        cg.add_define("USE_TEXT_SENSOR")
        cg.add_define("USE_ENTITY_DEVICE_CLASS")
        cg.add_define("USE_ENTITY_UNIT_OF_MEASUREMENT")
        cg.add_define("ELERO_RSSI_CLASS", register_device_class("signal_strength"))
        cg.add_define("ELERO_PROBLEM_CLASS", register_device_class("problem"))
        cg.add_define("ELERO_DBM_UNIT", register_unit_of_measurement("dBm"))
        for _ in range(MAX_DEVICES):
            CORE.register_platform_component("sensor", None)
            CORE.register_platform_component("text_sensor", None)
            CORE.register_platform_component("binary_sensor", None)
            CORE.register_platform_component("cover", None)
            CORE.register_platform_component("light", None)
        button_capacity = COVER_ACTION_BUTTON_COUNT
        if "api" in CORE.loaded_integrations:
            cg.add_define("ELERO_NATIVE_HANDSET")
            cg.add_define("ELERO_NATIVE_HANDSET_ACTION_COUNT", HANDSET_ACTION_BUTTON_COUNT)
            cg.add_define("USE_SELECT")
            cg.add_define("USE_DEVICES")
            cg.add_define("USE_API_USER_DEFINED_ACTIONS")
            cg.add_define("USE_API_CUSTOM_SERVICES")

            # ESPHome has one fixed-capacity device list for YAML devices and handsets.
            # Core codegen runs before this component and adds the YAML-only count.
            for define in tuple(CORE.defines):
                if define.name == "ESPHOME_DEVICE_COUNT":
                    CORE.defines.remove(define)
            yaml_devices = cast(dict[str, dict[str, list]], CORE.config)[CONF_ESPHOME][CONF_DEVICES]
            cg.add_define("ESPHOME_DEVICE_COUNT", len(yaml_devices) + MAX_DEVICES)

            button_capacity = HANDSET_ACTION_BUTTON_COUNT
            for _ in range(MAX_DEVICES):
                CORE.register_platform_component("select", None)
                CORE.register_platform_component("sensor", None)
        for _ in range(MAX_DEVICES * button_capacity):
            CORE.register_platform_component("button", None)
        for _ in range(MAX_GROUPS):
            CORE.register_platform_component("cover", None)
            CORE.register_platform_component("light", None)

        adapter = cg.new_Pvariable(config[CONF_NVS_ADAPTER_ID])
        cg.add(adapter.set_registry(registry))
        cg.add(registry.add_adapter(adapter))
        await cg.register_component(adapter, config)
        for index, key in enumerate(_LIGHT_SLOT_IDS):
            state = cg.new_Pvariable(config[key])
            cg.add(adapter.set_light_slot(index, state))
            await cg.register_component(state, {})
