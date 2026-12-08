# esphome-elero

ESPHome component for controlling Elero wireless blinds and lights via an ESP32 with a CC1101, SX1262, or SX1276 868 MHz RF transceiver. Bidirectional -- sends commands and receives status feedback.

[![ESPHome](https://img.shields.io/badge/ESPHome-Component-blue)](https://esphome.io/)
[![License](https://img.shields.io/badge/License-MIT-blue)](LICENSE)

This branch requires **ESPHome 2026.10.2 or newer**. Local development uses Python 3.12;
install the pinned tools with `mise install`, then dependencies with `mise exec -- uv sync`.
Native API devices continue to come from NVS; existing device backups and configuration
remain supported. See [ESPHome compatibility](docs/ESPHOME-COMPATIBILITY.md) for migration details.

The web UI is bundled with the component. GitHub installations do not require
Node.js, pnpm, or a separate frontend download. Frontend contributors must rebuild
and commit `components/elero_web/elero_web_ui.h` alongside source changes;
CI verifies that the generated header matches the source.

Run the [Home Assistant integration suite](tests/integration/README.md) to test the native API and MQTT with emulated ESP32 firmware.

## Frontend mock development

In `components/elero_web/frontend/app`, run `mise exec node pnpm -- pnpm mock`
and `mise exec node pnpm -- pnpm dev` in separate terminals. Open
`http://localhost:3000`; Vite proxies `/elero/ws` to the mock on port 8080.
The mock validates commands and outgoing events against `asyncapi.yaml` and shares
one device model across clients. CRUD, groups, backup/restore, learn-in, movement,
dimming, errors, and restart are simulated. Configuration survives a simulated
restart and resets when the mock process exits. RF `raw` bytes are diagnostic
placeholders; motor timing and radio reliability still require hardware testing.

For remote activity and fault scenarios, enter newline-delimited JSON in the mock
terminal, for example `{"address":"0x333238","action":"up"}` or
`{"address":"0x333238","state":"blocking","rssi":-85}`. The `state` field accepts
any documented RF state name. Learn-in normally completes each transmission step
in 300 ms; start the mock with `MOCK_LEARN_IN_FAILURE=1` to simulate failure, or
send a short `session_timeout_ms` to exercise timeout. `MOCK_PORT` changes the
standalone server port; the default Vite proxy expects 8080.

## Quick Start

### 1. Choose your hardware

Pick a device config for your board:

- [ESP32 + CC1101](docs/devices/esp32-cc1101.md) -- generic ESP32 with external CC1101 module
- [ESP32-C6 + CC1101](docs/devices/esp32-c6-cc1101.md) -- ESP32-C6 with external CC1101 module
- [Heltec WiFi LoRa 32 V4](docs/devices/heltec-lora-v4.md) -- onboard SX1262 (experimental)
- [LILYGO LoRa32 V2.1](docs/devices/lilygo-lora32-sx1276.md) -- onboard SX1276 (experimental); [native API + ESP-IDF setup](docs/ESPHOME-2026-LILYGO.md)
- [LilyGO T-Embed](docs/devices/lilygo-t-embed.md) -- onboard CC1101

### 2. Choose your output adapter

Devices always live in NVS and are managed at runtime through the web UI. The adapter only decides how Home Assistant sees them:

**`elero_nvs:`** -- ESPHome native API. Recommended for HA-only setups.

```yaml
external_components:
  - source: github://manuschillerdev/esphome-elero

# ... board + SPI + elero config from your device page ...

api:
elero_nvs:
elero_web:
```

**`elero_mqtt:`** -- MQTT HA discovery. Use when you already run an MQTT broker, or when you want device CRUD to apply without rebooting.

```yaml
external_components:
  - source: github://manuschillerdev/esphome-elero

# ... board + SPI + elero config from your device page ...

mqtt:
  broker: !secret mqtt_broker

elero_mqtt:
  topic_prefix: elero
  discovery_prefix: homeassistant
  device_name: "Elero Gateway"

elero_web:
```

### 3. Flash, discover, and add devices

1. Flash your config (`uv run esphome run your-config.yaml`).
2. Open `http://<device-ip>/elero`.
3. Press buttons on your physical Elero remote -- RF packets appear in real time and remotes/blinds are auto-discovered.
4. Save discovered devices in the web UI.
5. (Optional) **Backup**: Hub → Backup & Restore → Download. Keep this JSON safe -- it's how you recover devices after flashing a replacement chip.

### Migrating from older versions (YAML-defined devices)

If you're upgrading from a version where devices were defined under `cover: - platform: elero` / `light: - platform: elero`, see [docs/MIGRATION-yaml-to-nvs.md](docs/MIGRATION-yaml-to-nvs.md). The TL;DR: run `uv run scripts/migrate_yaml_to_json.py old.yaml -o backup.json`, remove the `cover:` / `light:` blocks from YAML, flash, then upload the backup via the web UI.

Group transmissions support up to **31 destination channels per source address**
on CC1101, SX1262, and SX1276. See [radio framing and limits](docs/RADIO_FRAMING.md#supported-group-size).

Cover groups expose member-derived state and position through MQTT and the native
API. Motors with different command variants can coexist: each cover supports
`command_up`, `command_down`, `command_stop`, `command_check`, and `command_tilt`
overrides. In the expanded cover settings, open **Custom command bytes** to edit
all five values. Enter a hex byte (`0x00`–`0xFF`), then use **Save to NVS**.
**Reset command bytes** restores the defaults; save to apply them.
For example, Raffstore motors may need `command_up: "0x21"` and
`command_down: "0x44"`. Existing NVS devices and backups retain their defaults.
See the [per-device fields](docs/CONFIGURATION.md#per-device-fields-managed-in-the-ui).

### Step receivers and full travel

For Home Assistant's tilt controls, enable **Tilt** and select **HA tilt control →
Directional steps** in the expanded cover settings (`tilt_mode: step`). Each HA
tilt request sends one existing short press: DOWN below 50%, UP at 50% or above.
The percentage selects a direction; it does not set or measure an angle.
**Saved preset** (`tilt_mode: preset`) is the default for existing devices and
backups. The separate Saved tilt action still recalls the programmed preset.
Tilt control uses the shared registry and sender on CC1101, SX1262, and SX1276.

The cover editor has a **Movement mode** selector. Use **Step receiver** when
ordinary UP/DOWN only move the slats or make a short step. After saving, Open/Close
use receiver-addressed full travel (`0x21`/`0x41`). Standard mode keeps the configured
command bytes. The expanded panel has separate **Short press up/down**, **Full up/down**,
**Stop**, and **Intermediate** controls for hardware tests. Steps send a short
channel-button press and release; they do not measure or select a slat angle.
Home Assistant also gets four button entities per enabled cover: **Short press
up**, **Short press down**, **Full up**, and **Full down**, through native API or
MQTT discovery. These call the same registry actions as the web UI. A short
press can start full travel on a standard receiver. The feature distinction is
covered by [official remote manuals](docs/TESTING_STEP_RECEIVERS.md#official-remote-manual-evidence).
See the [hardware test guide](docs/TESTING_STEP_RECEIVERS.md) and
[configuration reference](docs/CONFIGURATION.md#step-receiver-movement-mode).

### Cover position and Apple Home

Percentage positioning is enabled only when **both** opening and closing travel
times are configured in the device editor. Measure each full travel separately;
the reported percentage is a time-based estimate, not a motor position reading.
With either time set to zero, Home Assistant and HomeKit get open/close/stop only.
The optional Tilt control recalls the motor's **saved tilt preset**; it does not
provide arbitrary slat-angle positioning. See the
[calibration and HomeKit notes](docs/CONFIGURATION.md#cover-position-and-tilt).

MQTT cover state is retained for Home Assistant restarts and discovery updates.
Changing a saved cover's capabilities republishes its known state immediately;
an unobserved cover waits for an RF report instead of publishing a guessed position.

## Virtual handset

Save an enabled remote in the Elero web UI. Save a cover or light that uses its
address and channel. Open the remote's device page in Home Assistant. Select a
channel, then press a button. A channel can control more than one receiver.
The selection resets when the gateway restarts. The **Last channel heard**
sensor shows the channel from the latest received remote packet.

Home Assistant automations can send the remote address, channel, and action in
one request. [Virtual handset configuration](docs/CONFIGURATION.md#virtual-handset)

For a cover with more than one saved remote link, use **Default remote** on
its Home Assistant device page. This selects the route for the cover's own
controls. The gateway saves your choice. [Default remote configuration](docs/CONFIGURATION.md#default-remote)

## Documentation

- [Configuration Reference](docs/CONFIGURATION.md) -- full parameter tables for all modes
- [Installation Guide](docs/INSTALLATION.md) -- step-by-step hardware setup
- [Backup &amp; Restore](docs/BACKUP-RESTORE.md) -- exporting/importing your NVS device list
- [Migration from YAML devices](docs/MIGRATION-yaml-to-nvs.md) -- upgrading from pre-0.11.0
- [Device Configs](docs/devices/) -- board-specific wiring and config
- [example.yaml](example.yaml) -- minimal working config

## Credits

Based on protocol research by [QuadCorei8085/elero_protocol](https://github.com/QuadCorei8085/elero_protocol) (MIT), [stanleypa/eleropy](https://github.com/stanleypa/eleropy) (GPLv3), and [andyboeh/esphome-elero](https://github.com/andyboeh/esphome-elero).
