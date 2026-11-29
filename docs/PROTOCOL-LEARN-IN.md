# Elero Learn-In Protocol — Hardware-Validated Reference

## 0. Sequence overview

```mermaid
sequenceDiagram
    participant UI as Operator (WS/UI)
    participant Hub as Hub (LearnInManager)
    participant RX as Receiver (blind)
    participant Rem as Trained Remote (passive)

    Note over Rem: never touched - its address is only emulated

    UI->>Hub: learn_in_start(auto_pair, receiver, remote_addr, remote_ch, new_ch)

    Note over Hub,RX: Phase 1 — standby under borrowed identity
    Hub->>RX: 6A / 00 04 / E1  (src = remote_addr, remote_ch) x3
    RX-->>Hub: CA STOPPED addressed to remote_addr
    Note over Hub: identity swap: src = hub_addr, channel = new_ch

    Note over Hub,RX: Phase 2 — pairing under hub identity
    Hub->>RX: P1  70 / 00 03 / 80 x3
    RX-->>Hub: D4 phase ack (short, blockless) ~0.1-0.3 s later
    Note over Hub: wait 2.1 s
    Hub->>RX: P2  F8 / 00 00 / zero block x3
    Note over Hub: wait 0.5 s
    Hub->>RX: P3  78 / 04 01 / 00 x3
    Note over RX: starts jogging (no RF status during jogs)

    Note over Hub,RX: Phase 3 — direction confirms (alternating, ~1.2 s apart, 2-3x each)
    Hub->>RX: 78 / 00 01 / 40 (DOWN) x3
    Hub->>RX: 78 / 00 01 / 20 (UP) x3
    Note over RX: link (hub_addr, new_ch) learned — silently

    Note over Hub,RX: Phase 4 — functional completion check
    Hub->>RX: UP  (src = hub_addr, new_ch)
    RX-->>Hub: CA MOVING_UP addressed to hub_addr  => paired
    Hub->>RX: STOP
    RX-->>Hub: CA STOPPED addressed to hub_addr
```

Optional, documented but never observed on the tested receiver: completion
`D4` (dest `000000`, fwd = hub) answered by the hub with `78 / 08 01 / 00`.

State machine view (`LearnInManager`, AUTO_PAIR):

```mermaid
flowchart TD
    A[learn_in_start auto_pair] --> V{valid? receiver, remote addr/ch, not busy}
    V -- no --> REJ[reject, stay IDLE]
    V -- yes --> S1[OPENING_STANDBY: TX 6A/E1 as remote_addr x3]
    S1 -->|standby burst sent| WAIT[WAIT_STANDBY]
    S1 -->|matching STOPPED after first successful send| SWAP[use gateway identity]
    WAIT -->|matching STOPPED| SWAP
    WAIT -->|session expires| TO
    S1 -->|retries exhausted| F[FAILED]
    SWAP --> P1[TRAIN_P1: TX 70/80 x3]
    P1 -->|+2.1 s| P2[TRAIN_P2: TX F8/zero x3]
    P2 -->|+0.5 s| P3[TRAIN_P3: TX 78/00 x3]
    P3 --> W[WATCH_MOVEMENT: receiver jogging]
    P1 -.->|short D4 phase ack| T1[telemetry log only]
    W -->|confirm_down| CD[TRAIN_DOWN: TX 78/40 x3]
    W -->|confirm_up| CU[TRAIN_UP: TX 78/20 x3]
    CD --> W
    CU --> W
    W -->|D4 dest=000000, fwd=hub, ch match, CRC ok, both dirs| ACK[ACKNOWLEDGING: TX 78/08 01/00 x3]
    ACK -->|link saved| AS[ACK_SENT]
    ACK -->|save fails| ERR[STORAGE_ERROR]
    W -->|300 s session exceeded| TO[TIMED_OUT]
    W -->|both directions sent| P[PROBING: send STOP]
    P --> VFY[VERIFYING]
    VFY -->|matching completion D4| ACK
    A -.->|cancel| X[CANCELLED]
    W -.->|cancel| X
```

> **Status of claims.** Every statement is tagged:
> **[HW]** = verified on real hardware (2026-11-29, receiver `0xe73438` "Speis",
> Heltec WiFi LoRa 32 V4 / SX1262 gateway, firmware from PR #121 + AUTO_PAIR PoC,
> captures in the session evidence log).
> **[REF]** = from reference implementations/manuals only (eleropy @05058c5,
> t-h-e/elero-hub-esphome @5b9964c, LumeroTel 2 manual), not observed by us.
> **[?]** = unknown / not yet determined.
>
> Where [HW] and [REF] conflict, the conflict is stated explicitly.

## 1. Actors and identities

- A **link** is a `(transmitter_address, channel)` pair stored in the receiver.
  A receiver accepts commands only from learned links and addresses its status
  replies (`0xCA`) to the commanding identity. [HW]
- The protocol has **no cryptographic authentication**: identity is the 24-bit
  source address plus a counter-derived payload obfuscation that any sender can
  compute. Any radio that knows a paired transmitter's address and channel can
  issue commands as that transmitter. [HW] (we drove the blind as the physical
  TempoTel, including STOP, without touching it)
- **No rolling-counter replay protection** was observed on the tested receiver:
  frames with counter 1 were accepted while the genuine transmitter's counter
  was above 180. Counter values appear to be a *freshness/dedup aid at most* on
  this model. [HW for this receiver; ? for other models]

## 1a. Receiver lifecycle coverage

| Receiver state | Entry into programming | Flow | Status |
|---|---|---|---|
| Has a trained remote | Emulated standby (`6A`/`E1` as the remote) | `AUTO_PAIR` | [HW] verified 2026-11-29 |
| Already linked to the hub | Hub-identity standby | `OPEN_STANDBY` + `TRAIN` | [HW] standby acceptance observed |
| Virgin (no links) | **Mains power-cycle** (or P button on the unit) | `POWER_CYCLE` | unit-tested only — **not hardware-verified** |

A virgin receiver has no paired transmitter to emulate, so standby cannot be
opened over RF — by design, initial enrollment requires physical access (mains
cycle or the receiver's P button). This physical gate is the protocol's entire
enrollment security boundary. [REF]

## 1b. First enrollment (`POWER_CYCLE`)

The current hub sends P on the selected channel, then sends UP and DOWN when
the operator confirms each direction. It reports `complete` when it has sent
DOWN. This shows that the hub sent the commands. Receiver acceptance after a
power cycle still needs a hardware test. An independently verified link can be
saved through the registry with `upsert_device`.

There is evidence for using the same addressed sequence as standby training.
The eleropy author lists a power cycle and the Async command as two ways to enter
standby. The programming handler says that a receiver in standby replies to P1
with its address in a `0xD4` packet. The handler uses a configured address for
P2 and P3. The encoder puts only the selected channel in the P1 destination
field. It puts the receiver address in P2 and P3.
[Standby procedure](https://github.com/stanleypa/eleropy/blob/05058c5e19b3f236665e919b2ad34d9517e87e2a/README.md#L22-L27)
· [Programming handler](https://github.com/stanleypa/eleropy/blob/05058c5e19b3f236665e919b2ad34d9517e87e2a/main.py#L24-L43)
· [Encoder](https://github.com/stanleypa/eleropy/blob/05058c5e19b3f236665e919b2ad34d9517e87e2a/eleroProtocol.py#L228-L250)

Our capture in section 4 shows a trained receiver sending its address after
P1, with channel zero in the reply. For first enrollment, this suggests using
the source of the programming reply as the receiver and keeping the channel
selected at start. The corresponding exchange with a factory-reset receiver
still needs a capture.

### Hub and storage decisions

| Input | Owner | Result |
|---|---|---|
| Startup reads every device slot | Registry | It can now create or change a saved cover. A read error or duplicate identity keeps device writes closed. A duplicate leaves both records intact for recovery. |
| Targeted training or removal request | Hub | Require a writable device registry before sending the first frame. |
| Standby send succeeds, then the target replies STOPPED to the handheld | Hub | Start P1 under the selected gateway identity. With no reply, the session expires. The captured P1-to-P2 and P2-to-P3 intervals still apply. |
| Both direction sends succeed and a full completion frame matches the route | Hub | Send the acknowledgement. A short frame cannot confirm the link. |
| Confirmed link reaches storage | Registry | Commit the complete cover record before publishing it. A write failure produces `storage_error`. |

## 2. Programming standby (`0x6A` / `E1`)

| Field | Value | Evidence |
|---|---|---|
| type / type2 / hop | `0x6A` / `0x10` / `0x05` | [HW] |
| sys / channel | `0x01` / the **link channel of the identity being used** | [HW] |
| src = bwd = fwd | address of a **currently paired** transmitter | [HW] |
| num_dests / dest | `0x01` / 3-byte receiver address | [HW] |
| prefix / command | `00 04` / `0xE1` (encrypted block, counter-dependent) | [HW] |

- Accepted from any paired identity — including a **spoofed** one. This is the
  cornerstone of hub-driven pairing: the hub opens standby *as the trained
  physical remote*, then pairs under its own address. [HW]
- The receiver answers standby with `0xCA` status frames (state `0x0D` STOPPED)
  addressed to the commanding identity. [HW]
- Equivalent physical action: hold UP+DOWN+P on a paired TempoTel/LumeroTel for
  3 s. [REF]

## 3. Pairing sequence (P1 → P2 → P3 → confirms)

Sent under the **new** identity (the one being learned). Frame bytes are pinned
in `tests/unit/test_learn_in_manager.cpp` against both the C++ and Python
reference generators. [REF for layout, HW for acceptance/timing]

| Step | type | prefix | Command / marker | Timing | Evidence |
|---|---|---|---|---|---|
| P1 | `0x70` | `00 03` | `0x80`, padded selector, block byte 5 = `0x02` | — | [HW] |
| P2 | `0xF8` | `00 00` | zero block (no encryption on wire) | 2.1 s after P1 | [HW] |
| P3 | `0x78` | `04 01` | `0x00`, block byte 5 = `0x02` | 0.5 s after P2 | [HW] |
| Confirm UP | `0x78` | `00 01` | `0x20` | while jogging | [HW] |
| Confirm DOWN | `0x78` | `00 01` | `0x40` | while jogging | [HW] |
| Completion ack (Pdone) | `0x78` | `08 01` | `0x00` | on completion frame | [REF] — never triggered [HW], see §5 |

### Confirm semantics

- After P3 the receiver **jogs** (repeated short up/down bursts). [HW]
- The receiver does **not** broadcast movement status during jogs; direction is
  not observable over RF. [HW — zero status frames in all jog windows across 3 runs]
- The working confirm procedure: **alternate UP/DOWN confirms, ~1–1.5 s apart,
  roughly 2–3× each way**. Non-matching presses simply do not register; the
  blind pauses briefly when one does. [REF procedure; HW: single DOWN+UP pair
  insufficient (run 2), 3× alternating sufficed (run 3)]
- After both directions are confirmed, the hub probes the new link with STOP
  (halts the jog; see §5). [HW]

## 4. The short phase-ack `0xD4` (new finding)

Observed in all pairing sessions, ~0.1–0.3 s after P1 completes: [HW]

```
1a 03 d4 10 00 01 00 e7 34 38 e7 34 38 e7 34 38 01 81 a1 02 00 00 00 00 00 00 00 <rssi> <lqi|crc>
```

- Length `0x1A` — 3 bytes shorter than a full address envelope; there is **no
  room for the 8-byte encrypted block**, and the tail (`01 81 a1 02 00×7`) is
  **byte-identical across counters** (`0x03` and `0x12`), proving it is not
  counter-encrypted. [HW]
- src = bwd = fwd = receiver; channel = 0; num_dests = 1; the 3 bytes at the
  destination offset read `81 a1 02` — meaning unknown. **[?]**
- Interpretation: a programming-phase acknowledgment ("P1 received"). Telemetry
  only. [HW for presence/timing; ? for exact semantics]
- Both reference decoders would reject this frame as too short
  (`len < 28 + dests_len`); our parser now accepts it as a blockless short form
  (`encrypted_block == false`). [REF + HW]

## 5. The completion `0xD4`

- [REF]: type `0xD4`, one destination `00 00 00`; eleropy/t-h-e reply with
  Pdone (`0x78` / prefix `08 01` / cmd `0x00`). Reference decoders require
  length ≥ `0x1B`.
- [HW]: **never observed** on the tested receiver, across three successful
  pairings (each followed by functional control on the new link). Either this
  receiver model completes silently, or the completion requires conditions we
  did not meet. **[?]**
- The hub accepts a matching completion frame after both direction steps.
  It sends Pdone and saves the link after transmission succeeds.
- With no completion frame, the hub sends STOP and waits until the session deadline. Status packets still update device state. They carry no command
  identifier or learned channel and cannot confirm a pairing.

## 6. Link removal (`0x45` / `92 08`)

| Field | Value | Evidence |
|---|---|---|
| type / type2 / hop | `0x45` / `0x10` / `0x00` | [HW] |
| src = bwd = fwd | the identity **being removed** | [HW] |
| channel / selector | the channel **being removed** (1-byte selector envelope) | [HW] |
| prefix / command | `00 01` / `0x92 0x08` (block bytes 4-5) | [HW] |

- **Identity-targeted, not receiver-targeted**: the frame carries no receiver
  address. Every receiver in range drops its link matching
  `(sender address, channel)`. [HW — the tested receiver dropped exactly the
  new link; an unrelated link on a different address+channel was unaffected]
- Fire-and-forget: the receiver sends **no acknowledgement**. [HW]
- Verified removal experiment (2026-11-29): baseline probe answered → removal →
  probe silence on the removed identity, while the same receiver kept answering
  the untouched identity. [HW]

## 7. Status replies (`0xCA`) and probing

- Replies are addressed to the **commanding identity**: fwd/dest = the src of
  the command that triggered them. [HW]
- State byte at decoded payload index 6 (`0x0A` moving up, `0x0B` moving down,
  `0x0D` stopped, ...). [HW — decoded captures match observed blind motion]
- `CHECK` (`0x00`) did **not** elicit a reply from the tested receiver;
  `UP`/`STOP` did. Use UP/STOP (or movement commands generally) as liveness
  probes, not CHECK. [HW — CHECK silent in 4/4 probes; UP/STOP answered in
  8/8 probes]
- Note: decoded payloads always start with `00 00` — `msg_decode` consumes the
  plaintext crypto-code bytes as the XOR keys for the rest of the block. [HW]

## 8. Rolling counter policy

- TX: per-step incrementing counter feeds the crypto code; receivers accept
  any in-range value (no monotonic enforcement observed). [HW]
- Practical implication: pairing/emulation does not require tracking the
  physical remote's counter. A configurable seed (`remote_counter`) remains
  available should other receiver models enforce monotonicity. **[?] for other
  models**

## 8a. Mesh relaying (observed in ambient traffic)

Relays re-emit frames with the **same counter**, rewriting `bwd`/`fwd` to the
previous/next hop and adding `0x10` to the hop byte per relay (observed:
`0x0A` direct, `0x1A` one relay, `0x2A` two relays). Example captured chain:
`src=0x4fca30` with `bwd/fwd = 803238→313238` (hop `0x1A`) then
`313238→7e3238` (hop `0x2A`). [HW — ambient captures]

Implication: validators that check `fwd` (e.g. the learn-in completion check)
assume last-hop delivery; a relayed completion could carry a mesh neighbor's
address in `fwd`. Not encountered on the test bench. **[?]**

## 9. Reproducibility

- Four pairing sessions were run. Session 1: standby accepted, sequence sent,
  gateway crashed transiently before confirmation completed. Session 2: full
  sequence, one confirm per direction, no completion, not functionally verified.
  Sessions 3 and 4: alternating confirms (3× each way) followed by functional
  verification — **new link answered UP/STOP probes in 2/2 verifications**.
  No transmission-side failure was observed in any session. [HW]
- Probe reliability: UP/STOP on a live link elicited a status reply in 9/9
  probes; CHECK elicited none in 4/4. [HW]
- Removal: 1/1, with controlled before/after probes (baseline answer → post-
  removal silence on the removed identity, liveness on the untouched identity).
  [HW]
- All frames, timings and replies are captured with UTC timestamps in the
  session evidence log; unit fixtures pin the exact wire bytes of every
  transmitted step and both observed `0xD4` forms (595 tests,
  `tests/unit/test_learn_in_manager.cpp`, `tests/unit/test_parse_roundtrip.cpp`).

## 10. Decode coverage

Across 168 captured frames during the bench session: only types `0x6A`,
`0xCA`, `0xD4` appeared; zero parser rejections; zero CRC failures. The only
previously-undecodable frames were the two short `0xD4` phase acks, now
parsed (and validated on-device after the fix). [HW]

## 11. Open questions

1. Meaning of the phase-ack tail `81 a1 02`. **[?]**
2. Whether/when the completion `0xD4` (dest `000000`) is emitted — other
   receiver models or a physical-remote-led procedure may produce it. **[?]**
3. Counter monotonicity enforcement on other receiver generations. **[?]**
4. Whether confirms must match the instantaneous jog phase on receivers other
   than the tested model ("confirm within 1 s" is documented for TempoTel 2).
   [REF — untested by us at that strictness]
