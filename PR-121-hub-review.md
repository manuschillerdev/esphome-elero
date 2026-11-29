# PR 121 hub review

## Open findings

Three independent reviewers checked commit `76c0c91` against `c7349f3`. The runs used production code with simulated flash, radio, or clock as required. The five cases below concern hub behavior.

### 1. Removing a route during a timed move reports a stop that the hub did not send

1. Save a closed blind at `0xa831e5` with transmitter `0x000001`, channel 3, and ten seconds of travel time. Publish `50` to `elero/cover/a831e5/set_position`.
2. One second later, send `learn_in_start` with mode `remove_link`, the same receiver and channel, and `confirm_all_receivers: true`.
3. At 5.2 seconds, deliver a `MOVING_UP` report from the blind. Read the registry state, retained MQTT position, and transmitted frames at 8.3 seconds.

Expected the registry to report motion or an unknown final position while the blind still reported upward travel. It reported idle, and MQTT retained 50%. The radio sent UP three times and REMOVE three times. It sent zero STOP frames. With the route retained, it sent STOP three times. The target-position code applies the STOP transition even when the hub cannot queue STOP. [Target-position handling](components/elero/device_registry.cpp#L993) · [Route removal](components/elero/device_registry.cpp#L318)

### 2. Main-loop timing changes whether a removed link survives restart

1. Start with one saved gateway link. Request removal with a 5,000 ms deadline. Make all three transmissions succeed. Start the last copy at 4,999 ms and deliver its success at 5,001 ms.
2. In one run, process the next main-loop pass at 5,002 ms. In a second run, add one pass at 5,000 ms. Reload the registry after each run.

Expected the same saved link state for the same radio events. The first run ended in `removal_sent` and the link was absent after restart. The second ended in `timed_out` and the link was present. The deadline can invalidate a transmission before the main loop processes its result. [Deadline handling](components/elero/learn_in_manager.h#L129) · [Transmission result](components/elero/learn_in_manager.cpp#L326) · [Hub event order](components/elero/elero.cpp#L35)

### 3. Power loss after deleting a cover can hide a group that still has members

1. Save covers A and B in one group. Flush the preference writes.
2. Delete A. Confirm that B and its one-member group are visible. Cut simulated power before the next preference flush and reload the registry.

Expected the group to remain available across restart. The PR restored only B and skipped the group. The same run on the merge base restored both covers and their original group. The PR commits A's deletion immediately and queues the group change for a later write. On restart, the saved group still refers to A. [Device deletion](components/elero/device_registry.cpp#L338) · [Group update](components/elero/device_registry.cpp#L1204) · [Startup validation](components/elero/device_registry.cpp#L143)

### 4. Removing all command routes can prevent group restore and backup import

1. Save one group with 31 covers using transmitter B on channel 1 and one cover using transmitter C on channel 2.
2. Remove both routes. Export the configuration, restart, and export again. Import the first backup.

Expected both exports and the import to retain the group and its 32 covers. Before restart the export contained one group with 32 members. After restart it contained 32 covers and zero groups. Import skipped the group with `Too many group members for one remote`. Group validation counts all 32 covers without a route against the same transmitter address, zero. [Group validation](components/elero/device_registry.cpp#L1149) · [Startup validation](components/elero/device_registry.cpp#L143)

### 5. A full registry accepts training for a receiver it cannot save

1. Fill all 48 device slots with distinct disabled covers. Start Web training for an unknown receiver, `0x040506`, using transmitter `0x000001` on channel 3.
2. Confirm UP and DOWN. Deliver the matching completion packet (`0xD4`). Record the radio traffic and pairing result, then reload the registry.

Expected the hub to reject this new receiver before the first transmission because it needs a free slot. An existing cover can use its current slot for another link. The hub accepted the request, sent 21 frames, then reported `storage_error`. The receiver was absent after restart. The hub checks general write access at start. The registry first checks for a free slot when saving the cover. [Pairing admission](components/elero/elero.cpp#L382) · [Slot allocation](components/elero/device_registry.cpp#L196)

## Hardware question for first enrollment

The hub can finish the power-cycle command sequence without learning which blind answered. The open question is whether a factory-reset blind sends the same address-bearing programming reply as a blind that already has a remote. The capture in section 4 came from a blind that already had a remote. [Recorded frame](docs/PROTOCOL-LEARN-IN.md#4-the-short-phase-ack-0xd4-new-finding)

**Expected if both types of blind use the same sequence.** The hub sends P1 on its selected channel. The blind replies with its address. The hub uses that address for P2 and P3 and keeps the channel from the start request. The first reply identifies the blind. Pairing still needs the direction steps.

**Observed in the hub replay.** The run used worktree changes on `6c56f58`, an empty registry, simulated radio and storage, and the production hub and decoder.

1. Start power-cycle pairing with transmitter `0x000001` on channel 3. Let the hub send P.
2. Deliver the short `0xD4` from the capture. Its source is `0xe73438` and its channel is zero.
3. Read the pairing state. Confirm UP and DOWN. Read the transmitted packets and reload the registry.

After the reply, the state was `wait_up` and the receiver address was zero. The radio sent three P packets (`0x70`) and six direction packets (`0x44`). The final state was `complete`. The restored registry had no cover for `0xe73438`. The replay establishes what the hub does with these bytes. Whether a factory-reset blind sends them and accepts the addressed sequence still needs a hardware run. [Hub code](components/elero/learn_in_manager.cpp#L107)

The replay produced this output.

```text
after short D4: wait_up receiver=0
transmitted types (hex): 70 70 70 44 44 44 44 44 44
```

**Reference evidence.** The eleropy author describes power cycling and sending Async as two ways to enter standby. The programming handler says that receivers answer P1 with an address in a `0xD4`. Its implementation reads the blind address from configuration. The ESPHome port also starts training with a configured address. [eleropy procedure](https://github.com/stanleypa/eleropy/blob/05058c5e19b3f236665e919b2ad34d9517e87e2a/README.md#L22-L27) · [eleropy handler](https://github.com/stanleypa/eleropy/blob/05058c5e19b3f236665e919b2ad34d9517e87e2a/main.py#L24-L43) · [ESPHome port](https://github.com/t-h-e/elero-hub-esphome/blob/5b9964c5666b009e71d92f845f918f7efdb94fdc/components/elero/EleroCover.cpp#L300-L303)

I ran the upstream encoder with transmitter `0x010203`, channel 5, counter 1, and two receiver addresses. The two P1 packets were identical. P2 and P3 each contained the selected receiver address. [Encoder](https://github.com/stanleypa/eleropy/blob/05058c5e19b3f236665e919b2ad34d9517e87e2a/eleroProtocol.py#L228-L250)

| Receiver | P1 destination bytes | P2 destination bytes | P3 destination bytes |
|---|---|---|---|
| `040506` | `050000` | `040506` | `040506` |
| `0a0b0c` | `050000` | `0a0b0c` | `0a0b0c` |
