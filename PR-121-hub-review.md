# PR 121 hub review

## Open findings at `6316c48`

The reviewers ran these cases against the production hub and registry with simulated radio and flash.

### Cancel can discard a completed removal

1. Save cover `0xa831e5` on gateway `0x000001`, channel 3. Request link removal and confirm it for all receivers on that channel.
2. Let the radio send all three removal packets. Deliver the last successful transmission result after the hub has drained its event queue, while the registry is running its adapters. Process the Web Cancel command during that pass.
3. Restart and check the saved route. Repeat with the same radio events and let the hub process the final success before Cancel.

Expected both runs to report `removal_sent` and clear the route. Cancel processed first produced `cancelled` and the route survived restart. Success processed first produced `removal_sent` and the route was absent. The run verified transmission and storage. It did not measure physical reception. [Hub event order](components/elero/elero.cpp#L35) · [Cancel handler and registry callback](components/elero/learn_in_manager.cpp#L267)

### Existing group restore issue also occurs after training

1. Save a group of 32 covers. Give 31 covers gateway `0x000001` on channel 2. Leave cover `0x040506` without a selected route. Restart and verify all 32 group members.
2. Train that last cover on gateway `0x000001`, channel 3. Confirm UP and DOWN, then deliver its matching completion packet. Send STOP to the group and restart.
3. Repeat with the first 31 covers on a different transmitter.

Expected the saved group to retain its membership even if the hub rejects a command that exceeds the radio packet limit. Training ended in `ack_sent` and the new route survived. STOP returned `Too many group members for one remote`. Before restart the hub had one group. After restart it restored all 32 covers and zero groups. The control run restored all 32 covers and the group. Startup applies the per-transmitter command limit when it loads group membership. [Route selection](components/elero/device_registry.cpp#L327) · [Group validation](components/elero/device_registry.cpp#L1178) · [Group restore](components/elero/device_registry.cpp#L163)

A separate control on the merge base (`c7349f3`) used a Web configuration edit to change the last cover from a second transmitter to the shared transmitter. Both revisions exported 32 covers and one group before restart, then 32 covers and zero groups after restart. The group restore behavior predates this PR. Training now provides another way to reach it.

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
