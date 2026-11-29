# PR 121 hub review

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
