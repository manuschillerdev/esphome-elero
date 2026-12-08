# RFC-003 — Virtual remotes and pairing

## Goal

A user can operate a handset from Home Assistant through MQTT or the native ESPHome API. A user with a working blind and handheld can add the gateway, verify control, and keep both links after a restart.

This plan starts at [dev revision c7349f3](https://github.com/manuschillerdev/esphome-elero/tree/c7349f3). [PR #121](https://github.com/manuschillerdev/esphome-elero/pull/121) contains the pairing experiments and hardware evidence. Use the five sections below as the scope of five separate pull requests. The issues track ownership and status. An agent should claim its issue before it starts.

| Merge order | Work | Dependency |
|---|---|---|
| [1 (#122)](https://github.com/manuschillerdev/esphome-elero/issues/122) | Virtual handset | Can start on dev |
| [2 (#123)](https://github.com/manuschillerdev/esphome-elero/issues/123) | Save links and select a default | Can start on dev in parallel with 1 |
| [3 (#124)](https://github.com/manuschillerdev/esphome-elero/issues/124) | Pair the gateway | Uses the registry operations from 2 |
| [4 (#125)](https://github.com/manuschillerdev/esphome-elero/issues/125) | Select the default in Home Assistant | Uses 2. Can proceed in parallel with 3 |
| [5 (#126)](https://github.com/manuschillerdev/esphome-elero/issues/126) | Remove a radio channel | Uses 2. Lands last and needs its own hardware check |

## 1. Operate a virtual handset

One press uses one transmitter address, one channel, and one action. The gateway captures all three when it accepts the press. Selecting a channel sends nothing. A later selection cannot redirect an accepted command.

Expose a device page for each saved remote in both connection modes. Keep existing cover controls, remote diagnostics, and entity IDs. Keep the virtual channel selection in memory. Report the last channel heard from the physical handheld separately. An automation must be able to specify the remote, channel, and action in one request.

Use the existing actions that apply to the channel. Cover actions include up, down, stop, short press up/down, full up/down, saved tilt, and intermediate position. Light actions include on, off, stop, and dim up/down. Expose status checks as diagnostics. Section 3 owns programming. Both adapters call the same registry operation. Reuse the existing channel and receiver addressing rules. This change needs no new non-volatile storage (NVS) format. [Device actions](https://github.com/manuschillerdev/esphome-elero/blob/c7349f3/components/elero_web/frontend/app/asyncapi.yaml#L2031-L2037) · [Routing rules](https://github.com/manuschillerdev/esphome-elero/blob/c7349f3/components/elero/device_registry.cpp#L530-L589)

**Merge check.** Use the Home Assistant device page in each connection mode. Select a channel and press an action. Check the transmitter, channel, action, and intended receivers. Include a shared channel, a selection change after a press, and an existing cover automation. Use the earlier physical tests as evidence for the existing radio behavior. [Prior validation](https://github.com/manuschillerdev/esphome-elero/pull/83)

## 2. Save links and select a default route

A link identifies a receiver, a transmitter, and a channel. Each blind can have several distinct links and at most one default. Adding a link preserves the other links and the selected default. Forgetting the selected link clears the default and preserves the alternatives. With no default, a command to the blind must report that a route must be selected. A virtual handset can still use its own link.

DeviceRegistry owns these rules. A saved handset profile can supply a name. The registry can derive which receivers use a transmitter and channel from the links.

**Storage format.** Each new or changed device has one versioned record in non-volatile storage (NVS). A cover record contains the receiver settings, a list of transmitter and channel pairs, and the index of the selected pair. A reserved index marks a cover with no default. Each save writes one complete record. [ESP-IDF Programming Guide, `nvs_set_blob`](https://docs.espressif.com/projects/esp-idf/en/latest/esp32/api-reference/storage/nvs_flash.html#_CPPv412nvs_set_blob12nvs_handle_tPKcPKv6size_t)

**Compatibility.** The registry reads each released 64-byte device record and turns its cover route into one selected link. This includes channel zero on a valid transmitter. The old record stays on disk. A successful edit or deletion takes precedence when the new firmware reads that slot again. The new firmware reads backup versions 1 to 3. See the downgrade steps before you install older firmware. [Backup and restore](BACKUP-RESTORE.md#upgrading-and-downgrading)

**Merge check.** Verify the agreed upgrade behavior on a configured ESP32. For a compatible upgrade, check the saved device list, settings, and route, including a valid channel-zero route. Operate the same device before and after the upgrade. For an agreed breaking change, check the documented effect and user steps. With the new format, save two links, change the default, restart, and send a command. Export and restore a backup and check both links and the default. Test forgetting the default and interrupting a save. The recovered record must describe a complete selection. Repeat the virtual handset check with a blind that has a different default.

## 3. Pair the gateway with a blind that has a working handheld

The gateway saves the candidate link after the user verifies control of the intended blind. LearnInManager owns one temporary session. The current session and an event determine the next step. The web server forwards requests and reports progress. A restart ends the session. [Existing manual sequence](https://github.com/manuschillerdev/esphome-elero/blob/c7349f3/components/elero/learn_in_manager.cpp#L44-L87)

In the hub UI, select the blind and its working handheld link. Run the hardware-tested pairing sequence. Let the user operate the blind and send STOP through the candidate link. On Speis, successful pairing produced no final completion frame. An ordinary status reply does not identify the learned channel. After user confirmation, save the link through the registry. Keep the old default unless the user chooses the new one. Cancellation ends local progress. The receiver can already have learned the link. First pairing after a factory reset needs separate hardware evidence. [Completion evidence](https://github.com/manuschillerdev/esphome-elero/blob/77350446/docs/PROTOCOL-LEARN-IN.md#L214-L226)

**Merge check.** Pair Speis on target hardware. Verify control through the gateway and the physical handheld. Restart and repeat. Cancel another attempt. Interrupt an attempt before saving. In both cases check that the previous saved route still works. [Recorded hardware runs](https://github.com/manuschillerdev/esphome-elero/blob/77350446/docs/PROTOCOL-LEARN-IN.md#L280-L292)

## 4. Select the default remote in Home Assistant

Home Assistant shows the route that the gateway has saved. Put a Default remote selector on the blind's device page in both connection modes. Label each option with the transmitter and channel. Both adapters call the selection operation from section 2. Publish the choice after the save succeeds. Channel on the handset controls its next press. Default remote on the blind controls the gateway's next command to that blind.

**Merge check.** Select a different default in each connection mode. Restart and operate the blind. Check the route on the next command. Use the virtual handset on another channel and check that the blind keeps its default. Check that a failed save leaves the previous selection visible.

## 5. Remove a radio channel

Forget link edits the saved configuration of one blind. Remove channel sends a radio command for a saved channel of the gateway. Show the transmitter, channel, and known affected receivers before sending. Other receivers in range can share the link. Require confirmation and check the receiver list again before the gateway sends the command. Report the transmission result. Receivers send no acknowledgment. [Removal format and hardware result](https://github.com/manuschillerdev/esphome-elero/blob/77350446/docs/PROTOCOL-LEARN-IN.md#L228-L244)

**Hardware check.** Start with two receivers on the same gateway channel. Give each receiver a working link on an independent channel. Send a movement command on the shared channel and on each independent channel. Record the receivers that respond on each channel. Review the shared channel in the web UI and send the removal command. Expect the radio result to report a transmission. Repeat the movement commands. Expect both receivers to stop responding on the shared channel and to respond on each independent channel. Record which receivers respond. Then forget a saved link and check the packet trace for radio silence from that operation.
