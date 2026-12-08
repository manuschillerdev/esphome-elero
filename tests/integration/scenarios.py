#!/usr/bin/env python3
"""Run inside the test VM. Exercise real HA, firmware, NVS and RF packets."""

import argparse
import asyncio
import contextlib
import json
import os
import shutil
import signal
import socket
import time
import traceback
import xml.etree.ElementTree as ET
from collections import deque
from pathlib import Path

import aiohttp
from protocol import decode, encode, status

WORK = Path("/workspace")
EVIDENCE = WORK / "evidence"
HA_IMAGE = "ghcr.io/home-assistant/home-assistant:2026.11.0"
COVER = 0xA831E5
LIGHT = 0xA831E6
STEP = 0xA831E7
PLAIN = 0xA831E8
OTHER_LIGHT = 0xA831E9
CONTROLLER = "0xf0d008"
ACTIONS = ("Short press up", "Short press down", "Full up", "Full down")
ISOLATED_SCENARIOS = ("upgrade_in_place", "virtual_handset", "gateway_pairing_removal")


def device(address, name, kind="cover", **extra):
    return dict(
        dst_address=f"0x{address:06x}",
        src_address=CONTROLLER,
        channel=address - COVER + 1,
        device_type=kind,
        name=name,
        enabled=True,
        **extra,
    )


DEVICES = [
    device(COVER, "Test Blind", open_duration_ms=2000, close_duration_ms=2000, supports_tilt=True),
    device(LIGHT, "Test Light", "light", dim_duration_ms=2000),
    device(STEP, "Step Blind", movement_mode="step", supports_tilt=True, tilt_mode="step"),
    device(PLAIN, "Plain Blind", open_duration_ms=2000, close_duration_ms=2000),
    device(OTHER_LIGHT, "Group Light", "light", dim_duration_ms=2000),
]
GROUPS = [
    {"id": "test_group", "name": "Test Group", "device_ids": [f"0x{COVER:06x}", f"0x{PLAIN:06x}"]},
    {"id": "light_group", "name": "Light Group", "device_ids": [f"0x{LIGHT:06x}", f"0x{OTHER_LIGHT:06x}"]},
]
SNAPSHOT = {"snapshot_version": 2, "hub": {}, "devices": DEVICES, "groups": GROUPS}


async def command(*args, check=True):
    process = await asyncio.create_subprocess_exec(
        *args, stdout=asyncio.subprocess.PIPE, stderr=asyncio.subprocess.STDOUT
    )
    try:
        output, _ = await asyncio.wait_for(process.communicate(), 120)
    except BaseException:
        process.kill()
        await process.wait()
        raise
    text = output.decode(errors="replace")
    with (EVIDENCE / "commands.log").open("a") as log:
        log.write(f"{args!r}\n{text}\n")
    if check and process.returncode:
        raise AssertionError(text)
    return text


async def wait_for(probe, description, timeout=120):
    deadline = time.monotonic() + timeout
    last = None
    while time.monotonic() < deadline:
        try:
            last = await probe()
            if last:
                return last
        except (aiohttp.ClientError, TimeoutError, ConnectionError) as error:
            last = str(error)
        await asyncio.sleep(0.3)
    raise AssertionError(f"Timeout: {description}; last result: {last!r}")


class Suite:
    def __init__(self, mode, session, *, peer=False, released_firmware=False):
        self.mode = mode
        self.image = mode + ("-peer" if peer else "")
        self.released_firmware = released_firmware
        self.port_offset = 100 if peer else 0
        self.node = "elero-peer" if peer else "elero-e2e"
        self.prefix = "elero-peer" if peer else "elero"
        self.flash = WORK / "runtime" / f"{self.image}.bin"
        self.session = session
        self.token = None
        self.counter = 0
        self.events = []
        self.pending_tx = deque()
        self.event_task = None
        self.entities = {}
        self.initial_states = {}
        self.case = "startup"
        self.processes = []
        self.log_files = []
        self.path = EVIDENCE / self.image
        self.path.mkdir(parents=True, exist_ok=True)

    def record(self, kind, data):
        entry = (
            json.dumps({"time": time.time(), "case": self.case, "gateway": self.node, "kind": kind, "data": data})
            + "\n"
        )
        with (self.path / "proof.jsonl").open("a") as log:
            log.write(entry)
        if self.case in ("legacy_replacement_two_gateways", "authenticated_connection") and kind in {
            "authentication",
            "firmware_response",
            "two_gateway_registry",
            "saved_automation",
            "ha_asserted_state",
            "asserted_tx",
            "other_gateway_commands",
            "broker_command_subscriptions",
        }:
            with (self.path / "gateway-checks.jsonl").open("a") as log:
                log.write(entry)

    async def http(self, method, path, data=None, *, auth=True, form=None, missing_ok=False):
        headers = {"Authorization": f"Bearer {self.token}"} if auth and self.token else {}
        async with self.session.request(
            method, "http://127.0.0.1:8123" + path, json=data, data=form, headers=headers
        ) as response:
            text = await response.text()
            if response.status == 404 and missing_ok:
                return None
            if response.status >= 400:
                raise AssertionError(f"HA {method} {path}: {response.status} {text}")
            return json.loads(text) if text else None

    async def radio(self, op, **data):
        request = dict(op=op, **data)
        async with self.session.post(f"http://127.0.0.1:{28060 + self.port_offset}", json=request) as response:
            result = await response.json()
        if not result.get("ok") or result.get("overflows"):
            raise AssertionError(f"Radio control failed: {request} {result}")
        if op != "ping":
            self.record("radio_control", {"request": request, "response": result})
        return result

    async def radio_ready(self):
        try:
            return await self.radio("ping")
        except AssertionError:
            # The model HTTP server can start before the emulator accepts its
            # device registration. Only this readiness probe retries that case.
            return False

    async def firmware(self, message, expected):
        async with self.session.ws_connect(f"http://127.0.0.1:{18080 + self.port_offset}/elero/ws") as ws:
            await ws.send_json(message)
            async with asyncio.timeout(45):
                async for response in ws:
                    if response.type != aiohttp.WSMsgType.TEXT:
                        continue
                    value = json.loads(response.data)
                    if value["event"] == "error":
                        if expected == "error":
                            return value["data"]
                        raise AssertionError(value)
                    if value["event"] == expected:
                        self.record("firmware_response", value)
                        return value["data"]
        raise AssertionError(f"Missing firmware response: {expected}")

    async def rx(self, address, value, **kwargs):
        self.counter = self.counter % 254 + 1
        frame = status(address, value, self.counter, channel=address - COVER + 1, **kwargs)
        await self.inject(frame)

    async def inject(self, frame):
        async def receiver_ready():
            observed = await self.radio("ping")
            return (
                observed
                if (observed["radio_state"] == 13 and observed["sim_ns"] - observed["last_tx_ns"] >= 150_000_000)
                else None
            )

        # Reports are scripted after the TX burst. Injecting between repeats
        # races the production driver's intentional RX flush before each TX.
        ready = await wait_for(receiver_ready, "radio RX after TX burst", timeout=30)
        before = ready["rx_reads"]
        await self.radio("rx", frame=frame)

        async def drained():
            observed = await self.radio("ping")
            return observed["rx_pending"] == 0 and observed["rx_reads"] >= before + len(frame)

        # A CC1101 FIFO is 64 bytes. Wait for the production driver to drain
        # this frame before delivering another; the model is not an RX queue.
        await wait_for(drained, "CC1101 RX FIFO drain", timeout=30)

    async def state(self, entity, predicate=None):
        value = await self.http("GET", f"/api/states/{entity}", missing_ok=True)
        if value is None:
            return None
        return value if predicate is None or predicate(value) else None

    async def expect_state(self, entity, value, *, timeout=10):
        result = await wait_for(
            lambda: self.state(entity, lambda state: state["state"] == value), f"{entity} = {value}", timeout=timeout
        )
        self.record("ha_asserted_state", result)
        return result

    async def service(self, entity, service, **data):
        request = dict(entity_id=entity, **data)
        self.record("ha_service", {"service": service, "request": request})
        return await self.http("POST", f"/api/services/{entity.split('.')[0]}/{service}", request)

    async def rx_state(self, address, feedback, entity, expected):
        """Require a new HA event after RX, as well as the resulting REST state.

        Use this for transitions: an unchanged state need not produce an event.
        """
        before = len(self.events)
        await self.rx(address, feedback)

        async def observed():
            for item in self.events[before:]:
                data = item.get("event", {}).get("data", {})
                state = data.get("new_state") or {}
                if data.get("entity_id") == entity and state.get("state") == expected:
                    return state
            return None

        self.record("ha_asserted_rx_event", await wait_for(observed, f"new RX state event: {entity} = {expected}"))
        return await self.expect_state(entity, expected)

    async def clear_tx(self):
        self.pending_tx.clear()
        for _ in range(40):
            if not (await self.radio("tx"))["frames"]:
                return
        raise AssertionError("TX stream did not drain")

    async def expect_tx(
        self,
        expected,
        *,
        address=None,
        destinations=None,
        packet_type=0x44,
        channel=None,
        timeout=20,
        source=int(CONTROLLER, 16),
    ):
        # Channel envelopes address receivers by channel selector, not RF address.
        if address is not None:
            channel = address - COVER + 1 if channel is None else channel
            destinations = [address] if packet_type == 0x6A else [channel]
        if destinations is None or channel is None:
            raise AssertionError("TX assertion requires an exact destination list and channel")
        seen = []

        async def probe():
            if not self.pending_tx:
                self.pending_tx.extend((await self.radio("tx"))["frames"])
            while self.pending_tx:
                parsed = decode(self.pending_tx.popleft())
                seen.append(parsed)
                if parsed["command"] != expected:
                    self.record("other_tx", parsed)
                    continue
                assert parsed["src"] == source, parsed
                assert parsed["destinations"] == destinations, parsed
                assert parsed["type"] == packet_type, parsed
                assert parsed["channel"] == channel, parsed
                self.record("asserted_tx", parsed)
                return parsed
            return None

        try:
            return await wait_for(probe, f"TX command 0x{expected:02x}", timeout=timeout)
        except AssertionError as error:
            raise AssertionError(f"{error}; decoded TX: {seen}") from error

    async def connect_events(self):
        ws = await self.session.ws_connect("http://127.0.0.1:8123/api/websocket")
        assert (await ws.receive_json())["type"] == "auth_required"
        await ws.send_json({"type": "auth", "access_token": self.token})
        assert (await ws.receive_json())["type"] == "auth_ok"
        await ws.send_json({"id": 1, "type": "subscribe_events", "event_type": "state_changed"})
        assert (await ws.receive_json())["success"]

        async def collect():
            try:
                async for message in ws:
                    if message.type == aiohttp.WSMsgType.TEXT:
                        event = json.loads(message.data)
                        self.events.append(event)
                        self.record("ha_event", event)
            finally:
                await ws.close()

        self.event_task = asyncio.create_task(collect())

    async def wait_mqtt_commands(self, cursor, configs, *, groups=(), extra_topics=()):
        topics: set[str] = set(extra_topics)
        for config in configs:
            if not config.get("enabled", True):
                continue
            kind = config["device_type"]
            if kind not in ("cover", "light"):
                continue
            address = int(config["dst_address"], 16)
            suffixes = ("set", "set_position", "tilt") if kind == "cover" else ("set",)
            topics.update(f"{self.prefix}/{kind}/{address:06x}/{suffix}" for suffix in suffixes)
        topics.update(f"{self.prefix}/group/{group['id']}/set" for group in groups)

        async def subscribed():
            lines = (await command("docker", "logs", "broker")).splitlines()[cursor:]
            acknowledged = set()
            for index, line in enumerate(lines):
                for topic in topics:
                    if f"{topic} (QoS 0)" in line and any(
                        f"Sending SUBACK to {self.node}-" in ack for ack in lines[index + 1 : index + 4]
                    ):
                        acknowledged.add(topic)
            return acknowledged == topics

        await wait_for(subscribed, "all firmware command subscriptions acknowledged", timeout=90)
        self.record("broker_command_subscriptions", sorted(topics))

    async def wait_mqtt_dispatch(self):
        # A broker SUBACK does not show that the firmware can process inbound
        # messages. Use ESPHome's ping response after the discovery burst.
        cursor = len((await command("docker", "logs", "broker")).splitlines())
        ping = f"esphome/ping/{self.node}"
        discovery = f"esphome/discover/{self.node}"

        async def responsive():
            lines = (await command("docker", "logs", "broker")).splitlines()[cursor:]
            forwarded = False
            for line in lines:
                if f"Sending PUBLISH to {self.node}-" in line and f"'{ping}'" in line:
                    forwarded = True
                if forwarded and f"Received PUBLISH from {self.node}-" in line and f"'{discovery}'" in line:
                    return True
            await command(
                "docker",
                "exec",
                "broker",
                "mosquitto_pub",
                "-u",
                "homeassistant",
                "-P",
                "public-ha-only",
                "-t",
                ping,
                "-n",
            )
            return False

        await wait_for(responsive, "firmware processed an ESPHome MQTT ping", timeout=60)
        self.record("mqtt_dispatch_ready", {"ping": ping, "response": discovery})

    async def ha_ws(self, kind, **fields):
        async with self.session.ws_connect("http://127.0.0.1:8123/api/websocket") as ws:
            assert (await ws.receive_json())["type"] == "auth_required"
            await ws.send_json({"type": "auth", "access_token": self.token})
            assert (await ws.receive_json())["type"] == "auth_ok"
            await ws.send_json({"id": 1, "type": kind, **fields})
            result = await ws.receive_json()
            assert result.get("success"), result
            return result["result"]

    def primary_entity_owner(self, kind, name):
        return name if self.mode == "mqtt" or kind == "cover" else "Elero E2E"

    async def inventory(self, extra=(), groups=()):
        """Check the live Elero inventory separately from retained HA registry rows."""
        domain = "mqtt" if self.mode == "mqtt" else "esphome"
        entries = [entry for entry in await self.ha_ws("config_entries/get") if entry["domain"] == domain]
        assert len(entries) == 1 and entries[0]["state"] == "loaded", entries
        entry_id = entries[0]["entry_id"]
        entities = [e for e in await self.ha_ws("config/entity_registry/list") if e["config_entry_id"] == entry_id]
        devices = {d["id"]: d for d in await self.ha_ws("config/device_registry/list")}
        states = {v["entity_id"]: v for v in await self.http("GET", "/api/states")}
        self.record("ha_registry_snapshot", {"entries": entries, "entities": entities, "devices": devices})
        live = [e for e in entities if e["entity_id"] in states and states[e["entity_id"]]["state"] != "unavailable"]
        expected = []
        for config in [*DEVICES, *extra]:
            name, kind = config["name"], config["device_type"]
            owner = name if self.mode == "mqtt" else "Elero E2E"
            if kind == "remote":
                if self.mode == "mqtt":
                    expected.append(("sensor", name, owner))
                else:
                    expected.extend(("sensor", f"{name} {label}", owner) for label in ("RSSI", "Last command"))
                expected.extend((("select", "Channel", name), ("sensor", "Last channel heard", name)))
                continue
            expected.append((kind, name, self.primary_entity_owner(kind, name)))
            if kind == "cover":
                expected.append(("select", "Default remote", name))
                expected.extend(
                    ("button", action if self.mode == "mqtt" else f"{name} {action}", owner) for action in ACTIONS
                )
            for entity_domain, label in (("sensor", "RSSI"), ("sensor", "State"), ("binary_sensor", "Problem")):
                expected.append((entity_domain, label if self.mode == "mqtt" else f"{name} {label}", owner))
        expected.extend([("cover", "Test Group", "Elero E2E"), ("light", "Light Group", "Elero E2E")])
        expected.extend((kind, name, "Elero E2E") for kind, name in groups)
        if self.mode == "mqtt":
            expected.append(("sensor", "Active devices", "Elero E2E"))

        def key(e):
            d = devices[e["device_id"]]
            return e["entity_id"].split(".")[0], e["original_name"], d["name"]

        observed = [key(e) for e in live]
        assert sorted(observed) == sorted(expected), {"expected": expected, "observed": observed}
        assert len({e["unique_id"] for e in entities}) == len(entities), entities
        result = {}
        for e in live:
            assert e["platform"] == domain and e["disabled_by"] is None and e["unique_id"], e
            d = devices[e["device_id"]]
            assert entry_id in d["config_entries"], d
            result[key(e)] = {field: e[field] for field in ("id", "entity_id", "unique_id", "device_id")}
        hub_ids = {
            e["device_id"]
            for e in live
            if e["entity_id"].split(".")[0] == "cover" and e["original_name"] == "Test Group"
        }
        assert len(hub_ids) == 1, hub_ids
        hub_id = hub_ids.pop()
        used_devices = {e["device_id"] for e in live}
        child_devices = sum(
            self.mode == "mqtt" or config["device_type"] in ("cover", "remote") for config in [*DEVICES, *extra]
        )
        assert len(used_devices) == 1 + child_devices, used_devices
        if self.mode == "mqtt":
            for device_id in used_devices - {hub_id}:
                assert devices[device_id]["via_device_id"] == hub_id, devices[device_id]
        self.record("ha_asserted_inventory", {"count": len(result), "entities": list(result.values())})
        return result

    async def wait_inventory(self, extra=(), groups=()):
        # Discovery and native enumeration update several HA entities in sequence.
        last = None

        async def complete():
            nonlocal last
            try:
                return await self.inventory(extra, groups)
            except AssertionError as error:
                last = str(error)
                return None

        try:
            return await wait_for(complete, "complete HA entity/device inventory", timeout=10)
        except AssertionError as error:
            raise AssertionError(f"{error}; last inventory: {last}") from error

    async def seed_receivers(self, *, transition_lights=False):
        for config in DEVICES:
            address = int(config["dst_address"], 16)
            if config["device_type"] == "light":
                if transition_lights:
                    await self.rx(address, 0x11)
                await self.rx(address, 0x10)
            else:
                await self.rx(address, 2)
        for key in ("cover", "step", "plain", "group"):
            await self.expect_state(self.entities[key], "closed")
        for key in ("light", "other_light"):
            await self.expect_state(self.entities[key], "off")

    async def test_entity_inventory(self):
        self.identity_baseline = await self.wait_inventory()

    async def test_action_buttons(self):
        inventory = await self.wait_inventory()
        for address, name in ((COVER, "Test Blind"), (STEP, "Step Blind"), (PLAIN, "Plain Blind")):
            for action, cmd in zip(ACTIONS, (0x20, 0x40, 0x21, 0x41), strict=True):
                owner = name if self.mode == "mqtt" else "Elero E2E"
                key = ("button", action if self.mode == "mqtt" else f"{name} {action}", owner)
                await self.clear_tx()
                await self.service(inventory[key]["entity_id"], "press")
                await self.expect_tx(cmd, address=address, packet_type=0x44 if action.startswith("Short") else 0x6A)
                if action.startswith("Short"):
                    await self.expect_tx(0, address=address)
                await self.rx(address, 2)
        # A restart must not add another set of action buttons.
        assert await self.wait_inventory() == inventory

    async def retained_discovery(self, address, expected, kind="cover"):
        text = await command(
            "docker",
            "exec",
            "broker",
            "mosquitto_sub",
            "-u",
            "homeassistant",
            "-P",
            "public-ha-only",
            "-t",
            "homeassistant/#",
            "--retained-only",
            "-W",
            "1",
            "-F",
            "%t %p",
            check=False,
        )
        rows = [line for line in text.splitlines() if f"_{kind}_{address:06x}" in line]
        assert len(rows) == expected, rows
        self.record("ha_asserted_retained_discovery", {"address": address, "expected": expected, "rows": rows})

    async def test_group_position(self):
        await self.seed_receivers()
        entity = self.entities["group"]
        assert (await self.state(entity))["attributes"]["supported_features"] & 4
        await self.clear_tx()
        await self.service(entity, "set_cover_position", position=50)
        reached = set()

        async def transmitted(reached=reached):
            for raw in (await self.radio("tx"))["frames"]:
                frame = decode(raw)
                cmd = frame["command"]
                if cmd not in (0x20, 0x10):
                    continue
                assert frame["src"] == int(CONTROLLER, 16), frame
                assert frame["type"] == (0x44 if cmd == 0x20 else 0x6A), frame
                assert len(frame["destinations"]) == 1, frame
                destination = frame["destinations"][0]
                address = destination if cmd == 0x10 else COVER + destination - 1
                assert address in (COVER, PLAIN) and frame["channel"] == address - COVER + 1, frame
                reached.add((cmd, address))
                self.record("asserted_group_position_tx", frame)
            return reached == {(cmd, address) for cmd in (0x20, 0x10) for address in (COVER, PLAIN)}

        await wait_for(transmitted, "UP and timed STOP for both group members", timeout=60)
        for target in (entity, self.entities["cover"], self.entities["plain"]):
            await wait_for(
                lambda target=target: self.state(
                    target, lambda state: abs(state["attributes"].get("current_position", -100) - 50) <= 3
                ),
                f"group member position: {target}",
            )

    async def test_light_group(self):
        inventory = await self.wait_inventory()
        entity = inventory[("light", "Light Group", "Elero E2E")]["entity_id"]
        feedback_errors = []
        for service, cmd, feedback, final in (
            ("turn_on", 0x20, 0x11, "on"),
            ("turn_off", 0x40, 0x10, "off"),
            ("toggle", 0x20, 0x11, "on"),
        ):
            await self.clear_tx()
            await self.service(entity, service)
            await self.expect_tx(cmd, destinations=[2, 5], channel=0)
            await self.rx(LIGHT, feedback)
            await self.rx(OTHER_LIGHT, feedback)
            try:
                await self.expect_state(entity, final, timeout=5)
            except AssertionError as error:
                feedback_errors.append(str(error))
                self.record("ha_light_group_feedback_failure", {"service": service, "error": str(error)})
        await self.seed_receivers()
        self.clean_after_failure = True
        assert not feedback_errors, feedback_errors

    async def test_integration_readd(self):
        before = await self.wait_inventory()
        domain = "mqtt" if self.mode == "mqtt" else "esphome"
        entry = next(e for e in await self.ha_ws("config_entries/get") if e["domain"] == domain)
        result = await self.http("DELETE", f"/api/config/config_entries/entry/{entry['entry_id']}")
        assert not result.get("require_restart"), result

        async def removed():
            entries = await self.ha_ws("config_entries/get")
            entities = await self.ha_ws("config/entity_registry/list")
            devices = await self.ha_ws("config/device_registry/list")
            states = await self.http("GET", "/api/states")
            old_ids = {v["entity_id"] for v in before.values()}
            old_registry_ids = {v["id"] for v in before.values()}
            old_device_ids = {v["device_id"] for v in before.values()}
            return (
                not any(e["domain"] == domain for e in entries)
                and not any(e["config_entry_id"] == entry["entry_id"] or e["id"] in old_registry_ids for e in entities)
                and not any(entry["entry_id"] in d["config_entries"] or d["id"] in old_device_ids for d in devices)
                and not any(state["entity_id"] in old_ids for state in states)
            )

        await wait_for(removed, "HA integration, entities and device associations removed")
        self.record(
            "ha_asserted_integration_removed", {"entry_id": entry["entry_id"], "entities": list(before.values())}
        )
        await self.add_integration()
        after = await self.wait_inventory()
        for key, kind, name in (
            ("cover", "cover", "Test Blind"),
            ("light", "light", "Test Light"),
            ("other_light", "light", "Group Light"),
            ("step", "cover", "Step Blind"),
            ("plain", "cover", "Plain Blind"),
            ("group", "cover", "Test Group"),
        ):
            owner = "Elero E2E" if key == "group" else self.primary_entity_owner(kind, name)
            self.entities[key] = after[(kind, name, owner)]["entity_id"]
        await self.seed_receivers(transition_lights=True)
        new = next(e for e in await self.ha_ws("config_entries/get") if e["domain"] == domain)
        assert new["entry_id"] != entry["entry_id"], new
        assert {key: value["unique_id"] for key, value in before.items()} == {
            key: value["unique_id"] for key, value in after.items()
        }, {"before": before, "after": after}
        self.identity_baseline = after
        self.record("ha_asserted_clean_integration_readd", {"old": entry["entry_id"], "new": new["entry_id"]})

    async def test_entity_lifecycle(self):
        baseline = await self.wait_inventory()
        configs = [
            device(COVER + 5, "Lifecycle Blind"),
            device(COVER + 6, "Lifecycle Light", "light", dim_duration_ms=2000),
            device(COVER + 7, "Lifecycle Remote", "remote"),
        ]

        async def apply(values, *, added=False):
            cursor = len((await command("docker", "logs", "broker")).splitlines()) if self.mode == "mqtt" else 0
            result = await self.firmware(
                {"type": "import_config", "snapshot": {"snapshot_version": 2, "devices": values}}, "import_result"
            )
            assert result["added" if added else "updated"] == len(values) and not result["errors"], result
            if self.mode == "mqtt":
                await self.wait_mqtt_commands(cursor, values)

        async def settle(values):
            if self.mode == "native":
                await self.restart_firmware()
                await self.seed_receivers()
            for config in values:
                await self.rx(int(config["dst_address"], 16), 0x10 if config["device_type"] == "light" else 2)

        async def discovery(enabled):
            if self.mode == "mqtt":
                for config, count in zip(configs, (9, 4, 3), strict=True):
                    await self.retained_discovery(
                        int(config["dst_address"], 16), count if enabled else 0, config["device_type"]
                    )

        await apply(configs, added=True)
        if self.mode == "native":
            assert await self.wait_inventory() == baseline
        await settle(configs)
        added = await self.wait_inventory(configs)
        temporary = {k: v for k, v in added.items() if k not in baseline}
        assert len(temporary) == (16 if self.mode == "mqtt" else 17), temporary
        snapshot = await self.firmware({"type": "export_config"}, "config_snapshot")
        assert all(
            any(
                d["dst_address"] == c["dst_address"] and d["device_type"] == c["device_type"]
                for d in snapshot["devices"]
            )
            for c in configs
        )
        await discovery(True)
        self.record("ha_lifecycle_phase", {"phase": "added", "types": [c["device_type"] for c in configs]})

        await apply([{**c, "enabled": False} for c in configs])
        if self.mode == "native":
            assert await self.wait_inventory(configs) == added
        await settle([])
        assert await self.wait_inventory() == baseline
        await discovery(False)
        for entity in temporary.values():
            state = await self.state(entity["entity_id"])
            assert state is None or state["state"] == "unavailable", state
        self.record("ha_lifecycle_phase", {"phase": "disabled"})

        await apply(configs)
        if self.mode == "native":
            assert await self.wait_inventory() == baseline
        await settle(configs)
        assert await self.wait_inventory(configs) == added
        await discovery(True)
        for config, service, cmd in ((configs[0], "open_cover", 0x20), (configs[1], "turn_on", 0x20)):
            owner = self.primary_entity_owner(config["device_type"], config["name"])
            entity = added[(config["device_type"], config["name"], owner)]["entity_id"]
            await self.clear_tx()
            await self.service(entity, service)
            await self.expect_tx(cmd, address=int(config["dst_address"], 16))
            await self.rx(int(config["dst_address"], 16), 1 if config["device_type"] == "cover" else 0x11)
            await self.expect_state(entity, "open" if config["device_type"] == "cover" else "on")
        self.record("ha_lifecycle_phase", {"phase": "enabled", "commands_verified": ["cover", "light"]})

        for config in configs:
            await self.firmware(
                {"type": "remove_device", "dst_address": config["dst_address"], "device_type": config["device_type"]},
                "device_removed",
            )
        if self.mode == "native":
            assert await self.wait_inventory(configs) == added
        await settle([])
        assert await self.wait_inventory() == baseline
        await discovery(False)
        for entity in temporary.values():
            state = await self.state(entity["entity_id"])
            assert state is None or state["state"] == "unavailable", state
        snapshot = await self.firmware({"type": "export_config"}, "config_snapshot")
        assert len(snapshot["devices"]) == len(DEVICES), snapshot
        self.record("ha_lifecycle_phase", {"phase": "deleted", "baseline_restored": True})

    async def test_rename(self):
        """Batch configuration changes, but check each entity's identity and name."""
        baseline = await self.wait_inventory()
        configs = [
            device(COVER + 5, "Rename Cover"),
            device(COVER + 6, "Rename Light", "light", dim_duration_ms=2000),
            device(COVER + 7, "Rename Remote", "remote"),
        ]
        renamed = [{**c, "name": c["name"].replace("Rename ", "Renamed ")} for c in configs]
        failures = []
        before = {}
        for values, added in ((configs, True), (renamed, False)):
            cursor = len((await command("docker", "logs", "broker")).splitlines()) if self.mode == "mqtt" else 0
            result = await self.firmware(
                {"type": "import_config", "snapshot": {"snapshot_version": 2, "devices": values}}, "import_result"
            )
            assert result["added" if added else "updated"] == len(values) and not result["errors"], result
            if self.mode == "native":
                assert await self.wait_inventory([] if added else configs) == (baseline if added else before)
                # Rename must work on natural reconnect, including HA metadata
                # caching. Reload only the initial add, not the rename itself.
                await self.restart_firmware(reload_api=added)
                await self.seed_receivers()
            else:
                await self.wait_mqtt_commands(cursor, values)
            for config in values:
                await self.rx(int(config["dst_address"], 16), 0x10 if config["device_type"] == "light" else 2)
            snapshot = await self.firmware({"type": "export_config"}, "config_snapshot")
            for config in values:
                restored = next(d for d in snapshot["devices"] if d["dst_address"] == config["dst_address"])
                assert restored["name"] == config["name"], restored
            if added:
                before = await self.wait_inventory(configs)
                continue
            # Registry metadata can arrive after the first state on reconnect.
            try:
                after = await self.wait_inventory(renamed)
                assert {v["id"] for v in before.values()} == {v["id"] for v in after.values()}
            except AssertionError as err:
                failures.append(f"Renamed registry inventory: {err}")
            # Inspect each surviving registry row to identify the affected field.
            entities = await self.ha_ws("config/entity_registry/list")
            by_id = {e["id"]: e for e in entities}
            states = {v["entity_id"]: v for v in await self.http("GET", "/api/states")}
            for old, new in zip(configs, renamed, strict=True):
                name = old["name"]
                originals = [
                    (k, v)
                    for k, v in before.items()
                    if k[2] == name
                    or (self.mode == "native" and k[2] == "Elero E2E" and (k[1] == name or k[1].startswith(name + " ")))
                ]
                assert originals, old
                errors = []
                for key, identity in originals:
                    current = by_id.get(identity["id"])
                    expected_name = key[1].replace(old["name"], new["name"], 1)
                    if (
                        current is None
                        or current["entity_id"] not in states
                        or states[current["entity_id"]]["state"] == "unavailable"
                    ):
                        errors.append(f"{key[0]} identity disappeared: {identity['entity_id']}")
                        continue
                    for field in ("entity_id", "device_id"):
                        if current[field] != identity[field]:
                            errors.append(f"{identity['entity_id']}: {field} {identity[field]!r} -> {current[field]!r}")
                    allowed_ids = {identity["unique_id"]}
                    suffix = "/" + key[1]
                    if self.mode == "native" and identity["unique_id"].endswith(suffix):
                        # HA migrates a name-based native unique_id on the same registry row.
                        allowed_ids.add(identity["unique_id"].removesuffix(suffix) + "/" + expected_name)
                    if current["unique_id"] not in allowed_ids:
                        errors.append(f"{identity['entity_id']}: unexpected unique_id {current['unique_id']!r}")
                    if current["original_name"] != expected_name:
                        errors.append(f"{key[0]} name {current['original_name']!r}, expected {expected_name!r}")
                self.record(
                    "ha_rename_check",
                    {"kind": old["device_type"], "before": [v for _, v in originals], "errors": errors},
                )
                failures.extend(f"{old['device_type']}: {error}" for error in errors)
        for config in configs:
            await self.firmware(
                {"type": "remove_device", "dst_address": config["dst_address"], "device_type": config["device_type"]},
                "device_removed",
            )
        if self.mode == "native":
            await self.restart_firmware()
            await self.seed_receivers()
        assert await self.wait_inventory() == baseline
        self.clean_after_failure = True
        assert not failures, failures

    async def test_cover_actions(self):
        entity = self.entities["cover"]
        await self.rx(COVER, 2)
        await self.expect_state(entity, "closed")
        await self.clear_tx()
        await self.service(entity, "toggle")
        await self.expect_tx(0x20, address=COVER)
        await self.rx(COVER, 1)
        await self.expect_state(entity, "open")
        await self.clear_tx()
        await self.service(entity, "toggle")
        await self.expect_tx(0x40, address=COVER)
        await self.rx(COVER, 2)
        await self.expect_state(entity, "closed")
        # Test the direct HA tilt services in addition to set_tilt_position.
        for key, address in (("cover", COVER), ("step", STEP)):
            for service, command, feedback in (
                ("open_cover_tilt", 0x24 if key == "cover" else 0x20, 4),
                ("close_cover_tilt", 0x24 if key == "cover" else 0x40, 2),
            ):
                await self.clear_tx()
                await self.service(self.entities[key], service)
                await self.expect_tx(command, address=address)
                if key == "step":
                    await self.expect_tx(0, address=address)
                await self.rx(address, feedback)
        # Only test STOP_TILT when HA actually advertises that feature.
        features = (await self.state(entity))["attributes"]["supported_features"]
        if features & 64:
            await self.clear_tx()
            await self.service(entity, "stop_cover_tilt")
            try:
                await self.expect_tx(0x10, address=COVER, packet_type=0x6A, timeout=5)
            except AssertionError:
                await self.seed_receivers()
                self.clean_after_failure = True
                raise

    async def test_light_actions(self):
        light = self.entities["light"]
        await self.rx(LIGHT, 0x10)
        await self.expect_state(light, "off")
        await self.clear_tx()
        await self.service(light, "toggle")
        await self.expect_tx(0x20, address=LIGHT)
        await self.rx(LIGHT, 0x11)
        await self.expect_state(light, "on")
        await self.clear_tx()
        await self.service(light, "toggle")
        await self.expect_tx(0x40, address=LIGHT)
        await self.rx(LIGHT, 0x10)
        await self.expect_state(light, "off")

        # Check both ends and the downward dimming path, not only 0 -> 50%.
        for brightness, command in ((255, 0x20), (64, 0x40)):
            await self.clear_tx()
            await self.service(light, "turn_on", brightness=brightness)
            await self.expect_tx(command, address=LIGHT)
            await self.expect_tx(0, address=LIGHT)
            await wait_for(
                lambda brightness=brightness: self.state(
                    light, lambda state: abs(state["attributes"].get("brightness", -100) - brightness) <= 5
                ),
                f"light brightness {brightness}",
            )
        await self.clear_tx()
        await self.service(light, "turn_on", brightness=0)
        await self.expect_tx(0x40, address=LIGHT)
        await self.rx(LIGHT, 0x10)
        await self.expect_state(light, "off")

    async def add_integration(self):
        flow = await self.http(
            "POST",
            "/api/config/config_entries/flow",
            {"handler": "mqtt" if self.mode == "mqtt" else "esphome", "show_advanced_options": False},
        )
        for _ in range(5):
            self.record("ha_config_flow", flow)
            if flow["type"] == "create_entry":
                return
            assert flow["type"] == "form", flow
            step = flow["step_id"]
            if self.mode == "mqtt" and step in ("user", "broker"):
                data = {
                    "broker": "127.0.0.1",
                    "port": 1883,
                    "protocol": "3.1.1",
                    "username": "homeassistant",
                    "password": "public-ha-only",
                    "other_settings": {"set_client_cert": False, "set_ca_cert": "off", "transport": "tcp"},
                }
            elif self.mode == "mqtt" and step == "options":
                data = {}
            elif self.mode == "native" and step == "user":
                data = {"host": "127.0.0.1", "port": 16053 + self.port_offset}
            elif self.mode == "native" and step == "encryption_key":
                data = {"noise_psk": "AAECAwQFBgcICQoLDA0ODxAREhMUFRYXGBkaGxwdHh8="}
            else:
                raise AssertionError(f"Unexpected HA config flow: {flow}")
            flow = await self.http("POST", f"/api/config/config_entries/flow/{flow['flow_id']}", data)
        raise AssertionError(f"Config flow did not complete: {flow}")

    async def start(self):
        setup_started = time.monotonic()
        for name in ("ha", "broker"):
            await command("docker", "rm", "-f", name, check=False)
        runtime = WORK / "runtime"
        if runtime.exists():
            shutil.rmtree(runtime)
        (runtime / "ha").mkdir(parents=True)
        (runtime / "ha" / "automations.yaml").write_text("[]\n")
        (runtime / "ha" / "configuration.yaml").write_text(
            "homeassistant:\n  name: Elero Integration Test\n  latitude: 48\n  longitude: 16\n"
            "  elevation: 0\n  unit_system: metric\n  time_zone: Europe/Vienna\n"
            "automation: !include automations.yaml\n"
            "http:\napi:\nwebsocket_api:\nconfig:\nonboarding:\nfrontend:\nlogger:\n  default: info\n"
        )
        (runtime / "mosquitto.conf").write_text(
            "listener 1883\nallow_anonymous false\npassword_file /mosquitto/config/passwords\npersistence false\nlog_type all\n"
        )
        await command(
            "docker",
            "run",
            "--rm",
            "-v",
            f"{runtime}:/fixture",
            "--entrypoint",
            "sh",
            "eclipse-mosquitto:2.0.22",
            "-ec",
            "mosquitto_passwd -b -c /fixture/passwords gateway public-fixture-only && "
            "mosquitto_passwd -b /fixture/passwords homeassistant public-ha-only && chown 1883:1883 /fixture/passwords",
        )
        await command(
            "docker",
            "run",
            "-d",
            "--name",
            "broker",
            "--network",
            "host",
            "-v",
            f"{runtime}/mosquitto.conf:/mosquitto/config/mosquitto.conf:ro",
            "-v",
            f"{runtime}/passwords:/mosquitto/config/passwords:ro",
            "eclipse-mosquitto:2.0.22",
        )
        self.new_flash()
        await self.launch_radio()
        await command(
            "docker", "run", "-d", "--name", "ha", "--network", "host", "-v", f"{runtime}/ha:/config", HA_IMAGE
        )
        await wait_for(self.radio_ready, "firmware test radio", timeout=240)
        await wait_for(lambda: self.http("GET", "/api/onboarding", auth=False), "HA onboarding", timeout=180)
        auth = await self.http(
            "POST",
            "/api/onboarding/users",
            {
                "name": "E2E",
                "username": "e2e",
                "password": "local-fixture-only",
                "client_id": "http://127.0.0.1:8123/",
                "language": "en",
            },
            auth=False,
        )
        tokens = await self.http(
            "POST",
            "/auth/token",
            auth=False,
            form={"grant_type": "authorization_code", "code": auth["auth_code"], "client_id": "http://127.0.0.1:8123/"},
        )
        self.token = tokens["access_token"]
        # Use HA's own onboarding handlers and configuration-entry flows.
        for step in ("core_config", "analytics"):
            await self.http("POST", f"/api/onboarding/{step}", {})
        result = await self.firmware({"type": "import_config", "snapshot": SNAPSHOT}, "import_result")
        assert result["added"] == len(DEVICES), result
        assert not result.get("errors"), result
        if self.mode == "native":
            # Native shells are constructed from NVS at boot.
            await self.restart_firmware()
        await self.add_integration()
        if self.mode == "mqtt":
            await self.wait_mqtt_commands(0, DEVICES, groups=GROUPS)

            async def light_state_subscriptions_ready():
                log = await command("docker", "logs", "broker")
                topics = [
                    f"elero/light/{int(device['dst_address'], 16):06x}/state (QoS "
                    for device in DEVICES
                    if device["device_type"] == "light"
                ]
                return all(topic in log for topic in topics)

            await wait_for(light_state_subscriptions_ready, "HA light state subscriptions")

        async def find_entities():
            states = await self.http("GET", "/api/states")
            for domain, name, key in (
                ("cover", "Test Blind", "cover"),
                ("light", "Test Light", "light"),
                ("light", "Group Light", "other_light"),
                ("cover", "Step Blind", "step"),
                ("cover", "Plain Blind", "plain"),
                ("cover", "Test Group", "group"),
            ):
                matches = [
                    state
                    for state in states
                    if state["entity_id"].startswith(domain + ".")
                    and name.lower() in state["attributes"].get("friendly_name", "").lower()
                ]
                if len(matches) != 1:
                    return False
                self.entities[key] = matches[0]["entity_id"]
                self.initial_states[key] = matches[0]
            self.record("discovered_entities", states)
            return True

        await wait_for(find_entities, "all HA entities", timeout=180)
        await self.connect_events()
        await self.seed_receivers()
        self.record("timing", {"phase": "fixture_start", "seconds": round(time.monotonic() - setup_started, 3)})

    def new_flash(self):
        suffix = "-released" if self.released_firmware else ""
        image = WORK / "tests" / f"{self.image}{suffix}.bin"
        binary = image.read_bytes()
        self.flash.write_bytes(binary.ljust(4 * 1024 * 1024, b"\xff"))

    async def launch_radio(self):
        offset = self.port_offset
        chip_args = []
        if offset:
            # QEMU eFuse layout: BLK1 starts at byte 24 (factory MAC, little endian).
            # BLK2 bit 128 is the S3 calibration block version.
            efuse = bytearray(336)
            efuse[24:30] = bytes.fromhex("020000000002")[::-1]
            efuse[64] = 1
            path = self.flash.with_suffix(".efuse")
            path.write_bytes(efuse)
            chip_args = ["--efuse", str(path)]
        for name, command_line in (
            ("model", ["python3", "-u", "/workspace/tests/espemu_radio.py"]),
            (
                "firmware",
                [
                    "/workspace/esp-emu",
                    "--chip",
                    "esp32s3",
                    "--firmware",
                    str(self.flash),
                    *chip_args,
                    "--save-state",
                    "--net",
                    f"user,hostfwd=tcp:127.0.0.1:{18080 + offset}-:80,hostfwd=tcp:127.0.0.1:{16053 + offset}-:6053",
                    "--cosim-tcp",
                    f"127.0.0.1:{28590 + offset}",
                    "--control-tcp",
                    f"127.0.0.1:{28591 + offset}",
                ],
            ),
        ):
            log = (self.path / f"{name}.log").open("a")
            self.log_files.append(log)
            process = await asyncio.create_subprocess_exec(
                *command_line,
                stdout=log,
                stderr=log,
                env={**os.environ, "ELERO_EVIDENCE": str(self.path), "ELERO_PORT_OFFSET": str(offset)},
            )
            self.processes.append(process)

    async def wait_preference_writes(self):
        # Preferences writes are buffered by ESPHome. A hard reset before the
        # configured write interval is a power-loss test, not a normal reboot.
        started = (await self.radio("ping"))["sim_ns"]

        async def flushed_interval():
            return (await self.radio("ping"))["sim_ns"] - started >= 2_000_000_000

        await wait_for(flushed_interval, "ESPHome preference write interval", timeout=60)

    async def wait_native_api_connection(self, log_offset):
        async def reconnected():
            with (self.path / "firmware.log").open() as log:
                log.seek(log_offset)
                return any("Home Assistant " in line and ": connected" in line for line in log)

        # Cached Home Assistant states do not establish a new API session.
        await wait_for(reconnected, "new Home Assistant API session", timeout=150)

    async def restart_firmware(self, *, reload_api=True, mqtt_topics=()):
        restart_started = time.monotonic()
        log_offset = (self.path / "firmware.log").stat().st_size
        await self.wait_preference_writes()
        cursor = len((await command("docker", "logs", "broker")).splitlines()) if self.mode == "mqtt" else 0
        # The emulator's hard reset preserves the emulated flash and exercises
        # the ROM, bootloader, NVS restore and adapter construction again.
        connection = socket.create_connection(("127.0.0.1", 28591 + self.port_offset), timeout=5)
        with connection:
            connection.sendall(b"reset\n")
            assert connection.recv(128).strip() == b"ok"
        await asyncio.sleep(1)
        await wait_for(self.radio_ready, "firmware after restart", timeout=240)
        snapshot = await wait_for(
            lambda: self.firmware({"type": "export_config"}, "config_snapshot"),
            "firmware web server after reset",
            timeout=120,
        )
        if self.mode == "mqtt":
            await self.wait_mqtt_commands(
                cursor, snapshot["devices"], groups=snapshot["groups"], extra_topics=mqtt_topics
            )
            if mqtt_topics:
                await self.wait_mqtt_dispatch()
        elif self.entities:
            if reload_api:
                entries = await self.ha_ws("config_entries/get")
                entry = next(e for e in entries if e["domain"] == "esphome")
                await self.http("POST", f"/api/config/config_entries/entry/{entry['entry_id']}/reload")

            await self.wait_native_api_connection(log_offset)
        self.record(
            "timing",
            {
                "phase": "firmware_restart",
                "seconds": round(time.monotonic() - restart_started, 3),
                "api_reload": self.mode == "native" and bool(self.entities) and reload_api,
            },
        )

    async def test_discovery(self):
        if self.mode == "mqtt":
            assert self.initial_states["cover"]["state"] in ("unavailable", "unknown"), self.initial_states["cover"]
        for address in (COVER, STEP, PLAIN):
            await self.rx(address, 2)
        await self.rx(LIGHT, 0x10)
        await self.expect_state(self.entities["cover"], "closed")
        await self.expect_state(self.entities["light"], "off")
        calibrated = await self.state(self.entities["cover"])
        untimed = await self.state(self.entities["step"])
        # HA CoverEntityFeature.SET_POSITION = 4, SUPPORT_TILT = 16.
        assert calibrated["attributes"]["supported_features"] & 4, calibrated
        assert calibrated["attributes"]["supported_features"] & 16, calibrated
        assert not untimed["attributes"]["supported_features"] & 4, untimed

    async def test_cover_round_trip(self):
        entity = self.entities["cover"]
        for service, cmd, feedback, final in (("open_cover", 0x20, 1, "open"), ("close_cover", 0x40, 2, "closed")):
            await self.clear_tx()
            await self.service(entity, service)
            await self.expect_tx(cmd, address=COVER)
            # HA's MQTT cover is optimistic. A contradictory receiver report
            # must override the requested state, or a service echo could pass.
            opposite_feedback = 2 if feedback == 1 else 1
            opposite_state = "closed" if feedback == 1 else "open"
            await wait_for(
                lambda opposite_state=opposite_state: self.state(
                    entity, lambda state: state["state"] != opposite_state
                ),
                "command changes cover state before receiver feedback",
            )
            await self.rx_state(COVER, opposite_feedback, entity, opposite_state)
            await self.rx_state(COVER, feedback, entity, final)
        await self.clear_tx()
        await self.service(entity, "open_cover")
        await self.expect_tx(0x20, address=COVER)
        await self.service(entity, "stop_cover")
        await self.expect_tx(0x10, address=COVER, packet_type=0x6A)
        await self.rx(COVER, 0x0D)
        await wait_for(
            lambda: self.state(entity, lambda state: state["state"] in ("open", "closed")),
            "cover is idle after STOPPED report",
        )

    async def test_external_status(self):
        await self.rx(COVER, 1)
        await self.expect_state(self.entities["cover"], "open")
        await self.rx(COVER, 2)
        await self.expect_state(self.entities["cover"], "closed")
        await self.rx(LIGHT, 0x11)
        await self.expect_state(self.entities["light"], "on")

    async def test_light_round_trip(self):
        for service, cmd, feedback, final in (("turn_on", 0x20, 0x11, "on"), ("turn_off", 0x40, 0x10, "off")):
            await self.clear_tx()
            await self.service(self.entities["light"], service)
            await self.expect_tx(cmd, address=LIGHT)
            entity = self.entities["light"]
            await self.expect_state(entity, final)
            opposite, opposite_state = (0x10, "off") if final == "on" else (0x11, "on")
            await self.rx_state(LIGHT, opposite, entity, opposite_state)
            await self.rx_state(LIGHT, feedback, entity, final)

    async def test_light_brightness(self):
        await self.rx(LIGHT, 0x10)
        await self.expect_state(self.entities["light"], "off")
        await self.clear_tx()
        await self.service(self.entities["light"], "turn_on", brightness=128)
        await self.expect_tx(0x20, address=LIGHT)
        await self.expect_tx(0, address=LIGHT)

        async def reached():
            return await self.state(
                self.entities["light"],
                lambda state: state["state"] == "on" and abs(state["attributes"].get("brightness", -100) - 128) <= 5,
            )

        self.record("ha_asserted_brightness", await wait_for(reached, "50 percent light brightness"))

    async def test_step_and_tilt(self):
        await self.clear_tx()
        await self.service(self.entities["step"], "open_cover")
        await self.expect_tx(0x21, address=STEP, packet_type=0x6A)
        await self.rx(STEP, 1)
        await self.expect_state(self.entities["step"], "open")
        await self.clear_tx()
        await self.service(self.entities["step"], "set_cover_tilt_position", tilt_position=0)
        await self.expect_tx(0x40, address=STEP)
        await self.expect_tx(0, address=STEP)
        await self.clear_tx()
        await self.service(self.entities["cover"], "set_cover_tilt_position", tilt_position=100)
        await self.expect_tx(0x24, address=COVER)
        await self.rx(COVER, 4)
        await wait_for(
            lambda: self.state(
                self.entities["cover"], lambda state: state["attributes"].get("current_tilt_position") == 100
            ),
            "HA tilt position after receiver report",
        )

    async def test_position(self):
        for target in (50,):
            await self.rx(COVER, 2)
            await self.expect_state(self.entities["cover"], "closed")
            await self.clear_tx()
            await self.service(self.entities["cover"], "set_cover_position", position=target)
            await self.expect_tx(0x20, address=COVER)
            await self.expect_tx(0x10, address=COVER, packet_type=0x6A)

            async def reached(target=target):
                return await self.state(
                    self.entities["cover"],
                    lambda state: abs(state["attributes"].get("current_position", -100) - target) <= 3,
                )

            self.record("ha_asserted_position", await wait_for(reached, f"position {target}"))

    async def test_invalid_input(self):
        await self.rx(COVER, 2)
        await self.expect_state(self.entities["cover"], "closed")
        await self.rx(COVER, 1, crc_ok=False)
        await self.radio("rx", frame=[255, 1, 2])
        await asyncio.sleep(2)
        assert (await self.state(self.entities["cover"]))["state"] == "closed"
        before = await self.firmware({"type": "export_config"}, "config_snapshot")
        result = await self.firmware({"type": "import_config", "snapshot": {"snapshot_version": 999}}, "error")
        assert "snapshot_version" in result["msg"], result
        snapshot = await self.firmware({"type": "export_config"}, "config_snapshot")
        assert {k: v for k, v in snapshot.items() if k != "exported_at"} == {
            k: v for k, v in before.items() if k != "exported_at"
        }, (before, snapshot)
        await self.rx(COVER, 1)
        await self.expect_state(self.entities["cover"], "open")

    async def test_group(self):
        entity = self.entities["group"]
        for service, cmd, packet_type, feedback, state in (
            ("open_cover", 0x20, 0x44, 1, "open"),
            ("close_cover", 0x40, 0x44, 2, "closed"),
            ("open_cover", 0x20, 0x44, 1, "open"),
            ("stop_cover", 0x10, 0x6A, 0x0D, "open"),
        ):
            await self.clear_tx()
            await self.service(entity, service)
            if packet_type == 0x44:
                await self.expect_tx(cmd, destinations=[1, 4], channel=0)
            else:
                reached = set()

                async def stopped(reached=reached):
                    for frame in (await self.radio("tx"))["frames"]:
                        parsed = decode(frame)
                        if parsed["command"] != 0x10:
                            continue
                        assert parsed["type"] == 0x6A and parsed["src"] == int(CONTROLLER, 16), parsed
                        assert parsed["destinations"] in ([COVER], [PLAIN]), parsed
                        address = parsed["destinations"][0]
                        assert parsed["channel"] == address - COVER + 1, parsed
                        reached.add(address)
                        self.record("asserted_group_stop_tx", parsed)
                    return reached == {COVER, PLAIN}

                await wait_for(stopped, "individual STOP for both group members", timeout=45)
            await self.rx(COVER, feedback)
            await self.rx(PLAIN, feedback)
            await self.expect_state(entity, state)

    async def test_tx_failure_recovery(self):
        await self.clear_tx()
        before = (await self.radio("ping"))["failed_strobes"]
        await self.radio("fail_tx", value=True)
        try:
            await self.service(self.entities["plain"], "open_cover")

            async def failed():
                return (await self.radio("ping"))["failed_strobes"] > before

            await wait_for(failed, "production driver sees STX failure", timeout=45)
        finally:
            await self.radio("fail_tx", value=False)
        await self.service(self.entities["plain"], "close_cover")
        await self.expect_tx(0x40, address=PLAIN)
        await self.rx(PLAIN, 2)
        await self.expect_state(self.entities["plain"], "closed")

    async def test_virtual_handset(self):
        # The saved remote supplies the transmitter. Two fixture blinds share
        # channel 1, while the independent light on channel 2 stays selectable.
        remote = {
            "dst_address": CONTROLLER,
            "src_address": CONTROLLER,
            "channel": 1,
            "device_type": "remote",
            "name": "Test Handheld",
            "enabled": True,
        }
        cursor = len((await command("docker", "logs", "broker")).splitlines()) if self.mode == "mqtt" else 0
        for value in [remote, {**DEVICES[3], "channel": 1}]:
            result = await self.firmware(
                {"type": "import_config", "snapshot": {"snapshot_version": 2, "devices": [value]}}, "import_result"
            )
            assert not result.get("errors"), result
        if self.mode == "native":
            await self.restart_firmware()
        else:
            base = f"{self.prefix}/remote/{int(CONTROLLER, 16):06x}"
            await self.wait_mqtt_commands(cursor, (), extra_topics=(f"{base}/channel/set", f"{base}/press"))
            await self.wait_mqtt_dispatch()

        async def controls():
            devices = await self.ha_ws("config/device_registry/list")
            ids = {d["id"] for d in devices if d["name"] == "Test Handheld"}
            rows = await self.ha_ws("config/entity_registry/list")
            controls = {
                r["original_name"].lower(): r["entity_id"]
                for r in rows
                if r.get("original_name") and r["device_id"] in ids
            }
            channel = next((e for name, e in controls.items() if e.startswith("select.") and "channel" in name), None)
            button = next(
                (e for name, e in controls.items() if e.startswith("button.") and name.endswith("full up")), None
            )
            if not channel or not button:
                return None
            value = await self.state(channel)
            if value and "1" in value["attributes"].get("options", []):
                return channel, button
            return None

        channel, button = await wait_for(controls, "handset controls on its device page", timeout=90)
        await self.service(channel, "select_option", option="1")
        await self.expect_state(channel, "1")
        await self.clear_tx()
        await self.service(button, "press")
        await self.service(channel, "select_option", option="2")
        expected = {COVER, PLAIN}
        seen = set()

        async def both():
            for frame in (await self.radio("tx"))["frames"]:
                pkt = decode(frame)
                if pkt["command"] != 0x21:
                    continue
                self.record("accepted_handset_packet", pkt)
                assert pkt["src"] == int(CONTROLLER, 16) and pkt["channel"] == 1, pkt
                assert pkt["type"] == 0x6A and set(pkt["destinations"]) <= expected, pkt
                seen.update(pkt["destinations"])
            return seen == expected

        await wait_for(both, "accepted full-up addressed both channel 1 receivers", timeout=30)
        await self.expect_state(channel, "2")

    async def test_gateway_pairing_removal(self):
        receiver, peer = (f"0x{value:06x}" for value in (COVER, PLAIN))
        channel = 44
        async with self.session.ws_connect(f"http://127.0.0.1:{18080 + self.port_offset}/elero/ws") as ws:

            async def event(name, **fields):
                async with asyncio.timeout(45):
                    async for message in ws:
                        if message.type != aiohttp.WSMsgType.TEXT:
                            continue
                        value = json.loads(message.data)
                        data = value["data"]
                        if value["event"] == "error" and name != "error":
                            raise AssertionError(value)
                        if value["event"] == name and all(data.get(key) == item for key, item in fields.items()):
                            self.record("firmware_response", value)
                            return data
                raise AssertionError(f"Missing {name}: {fields}")

            async def exchange(message, name, **fields):
                await ws.send_json(message)
                return await event(name, **fields)

            async def snapshot():
                config = await exchange({"type": "export_config"}, "config_snapshot")
                assert config["snapshot_version"] == 3, config
                return {entry["dst_address"]: entry for entry in config["devices"]}

            async def radio_frames():
                return (await self.radio("status"))["tx"]

            def on_link(frame):
                return frame[6] == channel and bytes(frame[7:10]) == bytes.fromhex(gateway[2:])

            async def assert_sent(cursor, packet_type, command):
                for frame in (await radio_frames())[cursor:]:
                    if frame[2] != packet_type or not on_link(frame):
                        continue
                    # The 0x78 and 0x45 frames use the same envelopes as 0x6A and 0x44.
                    packet = decode([*frame[:2], 0x44 if packet_type == 0x45 else 0x6A, *frame[3:]])
                    if packet["command"] != command:
                        continue
                    assert packet["destinations"] == ([channel] if packet_type == 0x45 else [COVER]), packet
                    self.record("asserted_gateway_tx", {**packet, "type": packet_type, "raw": frame})
                    return frame
                raise AssertionError(f"Missing RF type 0x{packet_type:02x} command 0x{command:02x}")

            async def assert_quiet(cursor):
                started = (await self.radio("ping"))["sim_ns"]

                async def elapsed():
                    return (await self.radio("ping"))["sim_ns"] - started >= 300_000_000

                await wait_for(elapsed, "radio observation interval", timeout=30)
                frames = [frame for frame in (await radio_frames())[cursor:] if on_link(frame)]
                self.record("asserted_gateway_radio_silence", {"channel": channel, "frames": frames})
                assert not frames, frames

            gateway = (await event("config"))["hub"]["gateway_address"]
            devices_before = await snapshot()
            cover_before = devices_before[receiver]
            original = cover_before["links"][cover_before["default_link"]]
            handheld = next(link for link in cover_before["links"] if link["src_address"] != gateway)
            candidate = {"src_address": gateway, "channel": channel}
            assert all(candidate not in device.get("links", []) for device in devices_before.values())

            start = {
                "type": "pair_gateway_start",
                "receiver_address": receiver,
                "handheld_address": handheld["src_address"],
                "handheld_channel": handheld["channel"],
                "gateway_channel": channel,
            }
            session = (await exchange(start, "learn_in_state", state="pair_wait_direction"))["pairing_session"]

            async def action(name, state, *, sent=None):
                cursor = len(await radio_frames()) if sent else None
                await exchange(
                    {"type": "pair_gateway_action", "action": name, "session": session},
                    "learn_in_state",
                    state=state,
                    pairing_session=session,
                )
                if sent:
                    await assert_sent(cursor, *sent)

            await action("confirm_down", "pair_wait_up", sent=(0x78, 0x40))
            await action("confirm_up", "pair_test", sent=(0x78, 0x20))
            await action("test_up", "pair_need_stop", sent=(0x6A, 0x20))
            await action("stop", "pair_can_save", sent=(0x6A, 0x10))
            assert (await snapshot())[receiver] == cover_before
            await action("save", "complete")
            saved = (await snapshot())[receiver]
            assert saved["links"] == [*cover_before["links"], candidate], saved
            assert saved["links"][saved["default_link"]] == original, saved

            session = (await exchange({**start, "gateway_channel": channel + 1}, "learn_in_state", state="pair_p1"))[
                "pairing_session"
            ]
            await action("cancel", "cancelled")
            assert (await snapshot())[receiver] == saved

            peer_before = devices_before[peer]
            peer_shared = {**peer_before, "links": [*peer_before["links"], candidate]}
            result = await exchange(
                {"type": "import_config", "snapshot": {"snapshot_version": 3, "devices": [peer_shared]}},
                "import_result",
            )
            assert result["updated"] == 1 and not result["errors"], result
            removal = {"type": "remove_channel", **candidate, "expected_receivers": [receiver, peer]}
            cursor = len(await radio_frames())
            await exchange({**removal, "confirmed": False}, "error")
            await assert_quiet(cursor)
            await exchange({**removal, "confirmed": True}, "channel_removal_result", sent=True, **candidate)
            frame = await assert_sent(cursor, 0x45, 0x92)
            key = (-frame[1] * 0x708F) & 0xFFFF
            assert frame[3:6] == [0x10, 0, 1] and frame[10:16] == frame[7:10] * 2, frame
            assert frame[18:20] == [0, 1] and frame[20:] == encode([key >> 8, key & 255, 0x92, 0x08, 0, 0, 0, 0]), frame
            after_radio = await snapshot()
            assert after_radio[receiver] == saved and after_radio[peer] == peer_shared, after_radio

            cursor = len(await radio_frames())
            await exchange(
                {"type": "forget_link", **candidate, "receiver_address": peer}, "device_upserted", address=peer
            )
            message = await exchange({**removal, "confirmed": True}, "error")
            assert "receiver list changed" in message["msg"], message
            await assert_quiet(cursor)
            after_forget = await snapshot()
            assert after_forget[receiver] == saved and after_forget[peer] == peer_before, after_forget

    async def test_upgrade_in_place(self):
        before = await self.firmware({"type": "export_config"}, "config_snapshot")
        original_id = self.entities["cover"]
        custom_id = "cover.rfc003_preserved_blind"
        rows = await self.ha_ws("config/entity_registry/list")
        original_row = next(row for row in rows if row["entity_id"] == original_id)
        registry_id = original_row["id"]
        await self.ha_ws("config/entity_registry/update", entity_id=original_id, new_entity_id=custom_id)
        self.entities["cover"] = custom_id
        await self.expect_state(custom_id, "closed")
        await self.clear_tx()
        await self.service(custom_id, "open_cover")
        await self.expect_tx(0x20, address=COVER)
        await self.wait_preference_writes()
        await self.stop_radio()
        if self.mode == "native":
            await self.expect_state(custom_id, "unavailable", timeout=120)
        # Replace only app0 in the emulator's committed flash image. The partition
        # table, NVS and OTA selection bytes stay in their previous locations.
        app = (WORK / "tests" / f"{self.image}-upgrade.bin").read_bytes()
        assert 0 < len(app) < 0x1C0000
        with self.flash.open("r+b") as flash:
            flash.seek(0x10000)
            flash.write(app)
        log_offset = (self.path / "firmware.log").stat().st_size
        broker_cursor = len((await command("docker", "logs", "broker")).splitlines()) if self.mode == "mqtt" else 0
        await self.launch_radio()
        await wait_for(self.radio_ready, "upgraded firmware on the same emulated chip", timeout=240)
        after = await self.firmware({"type": "export_config"}, "config_snapshot")

        def device_key(record):
            return record["dst_address"], record["device_type"]

        observed = {device_key(record): record for record in after["devices"]}
        assert set(observed) == {device_key(record) for record in before["devices"]}, after
        for record in before["devices"]:
            restored = observed[device_key(record)]
            for key in (
                "name",
                "enabled",
                "src_address",
                "channel",
                "open_duration_ms",
                "close_duration_ms",
                "dim_duration_ms",
                "supports_tilt",
                "movement_mode",
            ):
                if record["device_type"] == "cover" and key in ("src_address", "channel"):
                    continue  # Covered by the v3 link/default comparison below.
                if key in record:
                    assert restored[key] == record[key], (key, record, restored)
        assert before["snapshot_version"] == 2 and after["snapshot_version"] == 3, (before, after)
        for record in before["devices"]:
            if record["device_type"] == "cover":
                current = observed[device_key(record)]
                assert current["links"][current["default_link"]] == {
                    "src_address": record["src_address"],
                    "channel": record["channel"],
                }, current
        assert before["groups"] == after["groups"]
        if self.mode == "native":
            await self.wait_native_api_connection(log_offset)
        else:
            await self.wait_mqtt_commands(broker_cursor, after["devices"], groups=after["groups"])
            await self.wait_mqtt_dispatch()

        async def migrated_cover():
            rows = await self.ha_ws("config/entity_registry/list")
            row = next((row for row in rows if row["id"] == registry_id), None)
            if row is None or row["entity_id"] != custom_id:
                return None
            if self.mode == "native" and (not row["device_id"] or row["device_id"] == original_row["device_id"]):
                return None
            return row

        row = await wait_for(migrated_cover, "original cover registry row after reconnect", timeout=60)
        await self.seed_receivers()
        await self.clear_tx()
        await self.service(custom_id, "open_cover")
        await self.expect_tx(0x20, address=COVER)
        self.record("preserved_entity", {**row, "previous_device_id": original_row["device_id"], "api_reload": False})
        self.record("upgraded_devices", list(observed.values()))
        # Link an alternate transmitter, select it through HA, restart and
        # operate the original customized entity on its new default route.
        addr = "0xa1b2c3"
        config = next(record for record in after["devices"] if int(record["dst_address"], 16) == COVER)
        alt = {**config, "links": [*config["links"], {"src_address": addr, "channel": 8}]}
        result = await self.firmware(
            {"type": "import_config", "snapshot": {"snapshot_version": 3, "devices": [alt]}}, "import_result"
        )
        assert not result.get("errors") and result["updated"] == 1, result
        selector_topic = f"{self.prefix}/cover/{COVER:06x}/default_remote/set"
        await self.restart_firmware(mqtt_topics=(selector_topic,))
        label = "0xa1b2c3 / channel 8"

        async def route_selector():
            entities = await self.ha_ws("config/entity_registry/list")
            cover_row = next(e for e in entities if e["entity_id"] == custom_id)
            selectors = [
                e
                for e in entities
                if e["device_id"] == cover_row["device_id"]
                and e["entity_id"].startswith("select.")
                and "default remote" in str(e.get("original_name")).lower()
            ]
            if len(selectors) != 1:
                return None
            value = await self.state(selectors[0]["entity_id"])
            return value["entity_id"] if value and label in value["attributes"].get("options", []) else None

        selector = await wait_for(
            route_selector, "route selector on the same blind as the custom entity ID", timeout=60
        )
        await self.service(selector, "select_option", option=label)
        await self.expect_state(selector, label)
        await self.restart_firmware()
        await self.expect_state(selector, label)
        await self.seed_receivers()
        await self.clear_tx()
        await self.service(custom_id, "open_cover")
        await self.expect_tx(0x20, address=COVER, channel=8, source=int(addr, 16))
        self.record("new_default_confirmed", {"selector": selector, "cover": custom_id, "selected": label})

    async def test_backup_restore(self):
        before = await self.firmware({"type": "export_config"}, "config_snapshot")
        for entry in before["devices"]:
            await self.firmware(
                {"type": "remove_device", "dst_address": entry["dst_address"], "device_type": entry["device_type"]},
                "device_removed",
            )
        empty = await self.firmware({"type": "export_config"}, "config_snapshot")
        assert not empty["devices"] and not empty["groups"], empty
        restored = await self.firmware({"type": "import_config", "snapshot": before}, "import_result")
        assert restored["added"] == len(before["devices"]), restored
        assert restored["groups_added"] == len(before["groups"]) and not restored["errors"], restored
        await self.restart_firmware()
        after = await self.firmware({"type": "export_config"}, "config_snapshot")
        for key in ("devices", "groups", "hub"):
            assert after[key] == before[key], key
        await self.rx(COVER, 2)
        entity = self.entities["cover"]
        await self.expect_state(entity, "closed")
        await self.clear_tx()
        await self.service(entity, "open_cover")
        await self.expect_tx(0x20, address=COVER)
        await self.rx(COVER, 2)
        await self.expect_state(entity, "closed")
        await self.rx_state(COVER, 1, entity, "open")

    async def test_configuration_update(self):
        changed = {**DEVICES[0], "open_duration_ms": 0, "close_duration_ms": 0, "supports_tilt": False}
        for configuration, supports_position in ((changed, False), (DEVICES[0], True)):
            result = await self.firmware(
                {"type": "import_config", "snapshot": {"snapshot_version": 2, "devices": [configuration]}},
                "import_result",
            )
            assert result["updated"] == 1 and not result["errors"], result
            if self.mode == "native":
                await self.restart_firmware()
            await self.rx(COVER, 2)

            async def configured(supports_position=supports_position):
                state = await self.state(self.entities["cover"])
                if state is None:
                    return None
                features = state["attributes"]["supported_features"]
                return (
                    state
                    if bool(features & 4) == supports_position and bool(features & 16) == supports_position
                    else None
                )

            self.record("ha_asserted_capabilities", await wait_for(configured, "updated cover capabilities"))

    async def test_problem_states(self):
        inventory = await self.wait_inventory()
        key = (
            ("binary_sensor", "Problem", "Test Blind")
            if self.mode == "mqtt"
            else ("binary_sensor", "Test Blind Problem", "Elero E2E")
        )
        entity = inventory[key]["entity_id"]
        for value, problem in ((5, "blocking"), (6, "overheated"), (2, "none")):
            await self.rx(COVER, value)
            await self.expect_state(entity, "off" if problem == "none" else "on")
            if self.mode == "native":
                continue

            async def reported(problem=problem):
                return await self.state(
                    self.entities["cover"], lambda state: state["attributes"].get("problem_type") == problem
                )

            self.record("ha_asserted_problem", await wait_for(reported, f"problem {problem}"))

    async def test_persistence(self):
        identities = await self.wait_inventory()
        before = await self.firmware({"type": "export_config"}, "config_snapshot")
        await self.restart_firmware(reload_api=False)
        after = await self.firmware({"type": "export_config"}, "config_snapshot")
        assert before["devices"] == after["devices"]
        assert before["groups"] == after["groups"]
        await self.rx(COVER, 2)
        await self.expect_state(self.entities["cover"], "closed")
        assert await self.wait_inventory() == identities
        # Also prove commands still reach firmware after reconnection.
        await self.clear_tx()
        await self.service(self.entities["cover"], "open_cover")
        await self.expect_tx(0x20, address=COVER)
        await self.rx(COVER, 1)
        await self.expect_state(self.entities["cover"], "open")

    async def test_ha_restart(self):
        await self.rx(COVER, 2)
        await self.expect_state(self.entities["cover"], "closed")
        assert self.event_task is not None
        self.event_task.cancel()
        with contextlib.suppress(asyncio.CancelledError):
            await self.event_task
        await command("docker", "restart", "ha")
        await wait_for(lambda: self.http("GET", "/api/"), "HA restart", timeout=180)
        await self.expect_state(self.entities["cover"], "closed")
        await self.connect_events()
        if hasattr(self, "identity_baseline"):
            assert await self.wait_inventory() == self.identity_baseline
        await self.clear_tx()
        await self.service(self.entities["cover"], "open_cover")
        await self.expect_tx(0x20, address=COVER)
        await self.rx(COVER, 2)
        await self.expect_state(self.entities["cover"], "closed")
        await self.rx_state(COVER, 1, self.entities["cover"], "open")

    async def test_broker_restart(self):
        await self.rx(COVER, 2)
        await self.expect_state(self.entities["cover"], "closed")
        cursor = len((await command("docker", "logs", "broker")).splitlines())
        await command("docker", "stop", "broker")
        await self.expect_state(self.entities["cover"], "unavailable")
        await command("docker", "start", "broker")
        # The broker has no persistence, so discovery and state must be replayed.

        async def subscribed():
            lines = (await command("docker", "logs", "broker")).splitlines()[cursor:]
            topic = f"elero/cover/{COVER:06x}/set (QoS 0)"
            for index, line in enumerate(lines):
                if topic in line and any(
                    f"Sending SUBACK to {self.node}-" in ack for ack in lines[index + 1 : index + 4]
                ):
                    self.record("broker_subscription_restored", {"topic": topic})
                    return True
            return False

        # An online availability message can precede adapter subscriptions.
        # Wait for the actual broker acknowledgement before issuing a command.
        await wait_for(subscribed, "firmware command subscription restored", timeout=90)
        await self.expect_state(self.entities["cover"], "closed")
        await self.clear_tx()
        await self.service(self.entities["cover"], "open_cover")
        await self.expect_tx(0x20, address=COVER)
        await self.rx(COVER, 1)
        await self.expect_state(self.entities["cover"], "open")

    async def test_authenticated_connection(self):
        if self.mode == "mqtt":
            out = await command("docker", "exec", "broker", "mosquitto_sub", "-t", "elero/#", "-W", "1", check=False)
            assert "not authori" in out.lower(), out
            log = await command("docker", "logs", "broker")
            for user in ("gateway", "homeassistant"):
                assert f"u'{user}'" in log, user
            self.record("authentication", {"anonymous": out.strip(), "connected_users": ["gateway", "homeassistant"]})
        else:
            log = (self.path / "firmware.log").read_text(errors="replace")
            assert "Noise encryption: YES" in log
            self.record("authentication", {"native_api": "Noise encryption: YES"})
        await self.clear_tx()
        await self.service(self.entities["cover"], "stop_cover")
        await self.expect_tx(0x10, address=COVER, packet_type=0x6A)

    async def save_cover_automation(self, entity):
        rule = {
            "id": "restore_blind",
            "alias": "Restore blind",
            "triggers": [{"trigger": "event", "event_type": "elero_test_open"}],
            "actions": [{"action": "cover.open_cover", "target": {"entity_id": entity}}],
        }
        (WORK / "runtime/ha/automations.yaml").write_text(json.dumps([rule]))
        await self.http("POST", "/api/services/automation/reload", {})
        await self.expect_state("automation.restore_blind", "on")
        self.record("saved_automation", rule)

    async def test_legacy_replacement_two_gateways(self):
        original = self.entities["cover"]
        await self.save_cover_automation(original)
        await self.rx(COVER, 2)
        await self.expect_state(original, "closed")
        await self.clear_tx()
        await self.http("POST", "/api/events/elero_test_open", {})
        await self.expect_tx(0x20, address=COVER)
        await self.rx(COVER, 2)
        await self.expect_state(original, "closed")
        peer = Suite(self.mode, self.session, peer=True)
        peer.case, peer.token = self.case, self.token
        backup = json.loads((WORK / "tests/backup-rc1.json").read_text())
        assert backup["exporter"]["version"] == "0.11.0-rc.1"
        try:
            peer.new_flash()
            await peer.launch_radio()
            await wait_for(peer.radio_ready, "second CC1101")
            export = {"type": "export_config"}
            empty = await wait_for(lambda: peer.firmware(export, "config_snapshot"), "fresh replacement")
            assert empty["devices"] == [] and empty["groups"] == [] and empty["hub"] == {}, empty
            assert empty["exporter"]["device"] == "elero-peer", empty
            result = await peer.firmware({"type": "import_config", "snapshot": backup}, "import_result")
            assert (
                result["added"] == 4 and result["groups_added"] == 1 and result["hub_applied"] and not result["errors"]
            ), result
            if self.mode == "mqtt":
                await peer.wait_mqtt_commands(0, backup["devices"], groups=backup["groups"])
            await peer.restart_firmware()
            restored = await peer.firmware(export, "config_snapshot")
            expected = []
            for entry in backup["devices"]:
                saved = dict(entry)
                if saved["device_type"] == "cover":
                    link = {field: saved.pop(field) for field in ("src_address", "channel")}
                    saved.update(links=[link], default_link=0, movement_mode="standard", tilt_mode="preset")
                expected.append(saved)
            assert restored["snapshot_version"] == 3, restored
            assert restored["devices"] == expected, restored
            assert all(backup[k] == restored[k] for k in ("hub", "groups")), restored
            if self.mode == "native":
                await peer.add_integration()

            async def both_covers():
                rows = [
                    r
                    for r in await self.ha_ws("config/entity_registry/list")
                    if r["original_name"] == "Test Blind" and r["entity_id"].startswith("cover.")
                ]
                return rows if len(rows) == 2 else None

            rows = await wait_for(both_covers, "two Test Blind entities")
            first = next(r for r in rows if r["entity_id"] == original)
            second = next(r for r in rows if r["entity_id"] != original)
            for key in ("id", "unique_id", "device_id"):
                assert first[key] != second[key], rows
            devices = {d["id"]: d for d in await self.ha_ws("config/device_registry/list")}
            if self.mode == "mqtt":
                owners = [devices[r["device_id"]]["via_device_id"] for r in (first, second)]
                assert owners[0] and owners[1] and owners[0] != owners[1], owners
                assert first["config_entry_id"] == second["config_entry_id"], rows
            else:
                assert first["config_entry_id"] != second["config_entry_id"], rows
            self.record("two_gateway_registry", rows)
            replacement = second["entity_id"]
            await peer.rx(COVER, 2)
            await self.expect_state(replacement, "closed")
            await self.expect_state(original, "closed")
            await self.clear_tx()
            await peer.clear_tx()
            await self.http("POST", "/api/events/elero_test_open", {})
            await self.expect_tx(0x20, address=COVER)
            await self.rx(COVER, 1)
            await self.expect_state(original, "open")
            await self.expect_state(replacement, "closed")
            commands = [decode(frame)["command"] for frame in (await peer.radio("status"))["tx"]]
            peer.record("other_gateway_commands", commands)
            assert 0x20 not in commands, commands
            # The saved rule still targets the original registry entity. Take that
            # gateway offline and retarget the same rule to the restored cover.
            await self.stop_radio()
            await self.expect_state(original, "unavailable", timeout=120)
            await self.expect_state(replacement, "closed")
            await self.save_cover_automation(replacement)
            await self.http("POST", "/api/events/elero_test_open", {})
            await peer.expect_tx(0x20, address=COVER)
            await peer.rx(COVER, 1)
            await self.expect_state(replacement, "open")
            await self.expect_state(original, "unavailable")
            # Reconnect the original chip with its persisted flash while the peer stays online.
            cursor = len((await command("docker", "logs", "broker")).splitlines()) if self.mode == "mqtt" else 0
            await self.launch_radio()
            await wait_for(self.radio_ready, "original radio reconnect")
            if self.mode == "mqtt":
                await self.wait_mqtt_commands(cursor, DEVICES, groups=GROUPS)
            await self.rx(COVER, 2)
            await self.expect_state(original, "closed", timeout=120)
            await self.expect_state(replacement, "open")
            assert {r["id"] for r in await wait_for(both_covers, "reconnected identities")} == {r["id"] for r in rows}
            await self.clear_tx()
            await self.service(original, "stop_cover")
            await self.expect_tx(0x10, address=COVER, packet_type=0x6A)
        finally:
            await peer.stop_radio()

    async def close(self):
        if self.event_task:
            self.event_task.cancel()
            with contextlib.suppress(asyncio.CancelledError):
                await self.event_task
        await self.stop_radio()
        for name in ("ha", "broker"):
            text = await command("docker", "logs", name, check=False)
            (self.path / f"{name}.log").write_text(text)
            (self.path / f"{name}-{self.case}.log").write_text(text)
        (self.path / "containers.json").write_text(await command("docker", "inspect", "ha", "broker", check=False))

    async def stop_radio(self):
        for process in reversed(self.processes):
            if process.returncode is None:
                process.send_signal(signal.SIGINT)
                try:
                    await asyncio.wait_for(process.wait(), 20)
                except TimeoutError:
                    process.kill()
                    await process.wait()
        for log in self.log_files:
            log.close()
        self.processes.clear()
        self.log_files.clear()


async def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--mode", choices=["all", "mqtt", "native"], default="all")
    parser.add_argument("--test")
    args = parser.parse_args()
    common_names = [name.removeprefix("test_") for name in vars(Suite) if name.startswith("test_")]
    available = [name for name in common_names if args.mode != "native" or name != "broker_restart"]
    if args.test and not any(args.test in name for name in available):
        parser.error(f"No scenarios match {args.test!r}")
    EVIDENCE.mkdir(parents=True, exist_ok=True)
    report = ET.Element("testsuite", name="homeassistant-integration")
    failures = 0
    modes = ("mqtt", "native") if args.mode == "all" else (args.mode,)
    async with aiohttp.ClientSession(timeout=aiohttp.ClientTimeout(total=15)) as session:
        for mode in modes:
            suite = None
            names = [
                "discovery",
                "authenticated_connection",
                "entity_inventory",
                "integration_readd",
                "action_buttons",
                "cover_round_trip",
                "external_status",
                "light_round_trip",
                "light_brightness",
                "step_and_tilt",
                "position",
                "invalid_input",
                "group",
                "group_position",
                "light_group",
                "tx_failure_recovery",
                "persistence",
                "backup_restore",
                "configuration_update",
                "ha_restart",
                "entity_lifecycle",
                "problem_states",
            ]
            if mode == "mqtt":
                names.append("broker_restart")
            names.extend(["cover_actions", "light_actions", "rename", "legacy_replacement_two_gateways"])
            names.extend(ISOLATED_SCENARIOS)
            try:
                reset_fixture = False
                for name in names:
                    if args.test and args.test not in name:
                        continue
                    isolated = name in ISOLATED_SCENARIOS
                    if suite is not None and (reset_fixture or isolated):
                        await suite.close()
                        suite = None
                    if suite is None:
                        print(f"[{mode}] Start real HA and ESP32 firmware for {name}", flush=True)
                        suite = Suite(mode, session, released_firmware=name == "upgrade_in_place")
                        await suite.start()
                    reset_fixture = isolated
                    suite.case = name
                    suite.clean_after_failure = False
                    case = ET.SubElement(report, "testcase", classname=mode, name=name)
                    started = time.monotonic()
                    try:
                        await getattr(suite, "test_" + name)()
                        print(f"[{mode}] PASS {name}", flush=True)
                    except Exception:
                        failures += 1
                        error = traceback.format_exc()
                        ET.SubElement(case, "failure").text = error
                        print(f"[{mode}] FAIL {name}\n{error}", flush=True)
                        # Rebuild HA and flash before continuing after a failure.
                        reset_fixture |= not suite.clean_after_failure
                    finally:
                        case.set("time", str(round(time.monotonic() - started, 3)))
            except Exception:
                failures += 1
                error = traceback.format_exc()
                case = ET.SubElement(report, "testcase", classname=mode, name="startup")
                ET.SubElement(case, "failure").text = error
                print(f"[{mode}] FAIL startup\n{error}", flush=True)
            finally:
                if suite is not None:
                    await suite.close()
                report.set("tests", str(len(report)))
                report.set("failures", str(failures))
                report.set("skipped", str(sum(case.find("skipped") is not None for case in report)))
                ET.ElementTree(report).write(EVIDENCE / "results.xml", encoding="unicode")
                summary = [
                    {
                        "mode": case.get("classname"),
                        "test": case.get("name"),
                        "passed": case.find("failure") is None and case.find("skipped") is None,
                        "skipped": case.find("skipped") is not None,
                        "seconds": case.get("time"),
                    }
                    for case in report
                ]
                (EVIDENCE / "results.json").write_text(json.dumps(summary, indent=2))
    return int(failures != 0)


if __name__ == "__main__":
    raise SystemExit(asyncio.run(main()))
