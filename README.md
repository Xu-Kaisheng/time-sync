<h1 align="center">tsync</h1>

<p align="center">
  <b>Master–slave time synchronization for wireless MCUs.</b><br>
  No hardware access, no radio calls: one source tree for every chip and every protocol.
</p>

<p align="center">
  <a href="https://github.com/Xu-Kaisheng/time-sync/actions/workflows/test.yml"><img alt="host tests" src="https://github.com/Xu-Kaisheng/time-sync/actions/workflows/test.yml/badge.svg"></a>
  <a href="LICENSE"><img alt="license" src="https://img.shields.io/badge/license-Apache--2.0-blue"></a>
  <img alt="language" src="https://img.shields.io/badge/language-C99-00599C?logo=c&logoColor=white">
  <img alt="public API" src="https://img.shields.io/badge/public%20API-11%20functions-6fe3d0">
  <img alt="dependencies" src="https://img.shields.io/badge/dependencies-none-brightgreen">
  <img alt="heap" src="https://img.shields.io/badge/heap-not%20used-brightgreen">
  <img alt="platform" src="https://img.shields.io/badge/platform-nRF54L15%20%7C%20Telink%20(planned)-8fa6c8">
  <img alt="hardware" src="https://img.shields.io/badge/hardware-first%20run%20on%20nRF54L15-yellow">
</p>

<p align="center">
  English · <a href="README.zh-CN.md">简体中文</a> · <a href="https://xu-kaisheng.github.io/time-sync/?lang=en">Interactive guide</a>
</p>

---

`tsync` maps a slave's local clock onto the master's clock, so that every board can stamp events
and schedule actions on one shared time axis. The application hands over **hardware-latched
timestamps**; messages, pairing, fitting, the state machine and time conversion are done by the library.

> [!NOTE]
> **Status.** The library passes a host-side simulation (`make test`) and had its first run on
> three nRF54L15 boards over ESB on 2026-12-04: both slaves locked, and the median fit RMS over
> 150 s was 56 and 51 ns with round-trip screening. A logic analyzer on two common-second pins showed a
> median edge difference of 85 ns (maximum 170 ns, 60 edge pairs). Details and conditions are on the
> [interactive guide](https://xu-kaisheng.github.io/time-sync/?lang=en).

## Highlights

- **Hardware-agnostic.** The library touches no registers and sends no packets. It needs three callbacks: read the counter, lock and unlock interrupts.
- **Small.** 11 public functions. Three message kinds of 3 B / 3 B / 11 B. No heap, no threads, no timers of its own.
- **Integer interface.** Points in time are `uint64_t` ticks, durations are ns. Conversion is fixed-point and ISR-safe; only the fit uses `double`, in thread context.
- **Recovers by itself.** Frame loss, link loss, a master restart, sleep and long pauses are detected and handled inside the library. The application never has to notify it.
- **Testable on a PC.** The whole master–slave exchange runs in one process against two simulated clocks.

In the simulation (two 16 MHz 32-bit counters, 23 ppm apart, ±1 tick of timestamp jitter) the
slave's shared time stays within **1 tick (62.5 ns)** of the master. This is a simulation result
and says nothing about radio jitter on real hardware.

## How it works

One round is five steps and is always started by the slave. Steps 2 and 3 are the two ends of the
same acknowledgement packet; steps 4 and 5 fetch the time the master recorded.

```mermaid
sequenceDiagram
    participant S as Slave
    participant M as Master
    S->>M: 1. REQUEST (seq)
    M-->>S: ACK
    Note right of M: 2. hardware latches the ACK send time T2
    Note left of S: 3. hardware latches the ACK receive time T3
    S->>M: 4. POLL (seq)
    M->>S: 5. FOLLOW-UP (seq, T2)
    Note left of S: pair (T3, T2) → fit → convert
```

Each `(T3, T2)` pair is one observation. The slave fits a straight line through the last 64
observations and uses it to convert in both directions.

```mermaid
stateDiagram-v2
    direction LR
    [*] --> WARMUP
    WARMUP --> LOCKED: 64 points and a valid fit
    LOCKED --> HOLD: no new observation for a while
    HOLD --> LOCKED: new observation
    HOLD --> LOST: too long / error over limit
    LOST --> WARMUP: next accepted observation
```

## Quick start

Compile `src/tsync.c` and `src/tsync_model.c`, add `include/` to the include path, and include
`tsync.h`. Functions starting with `app_` and `APP_TYPE_TSYNC` are yours.

**Slave**

```c
#include "tsync.h"

/* Boot: once. */
static const tsync_config_t config = {
    .role             = TSYNC_ROLE_SLAVE,
    .tick_hz          = 16000000U,              /* frequency of your hardware counter */
    .counter_bits     = 32U,
    .sequence_seed    = 0x1234U,                /* use a random number in real code */
    .warmup_period_ms = 40U,
    .sync_period_ms   = 1000U,
    .read_count       = app_read_count,
    .lock_irq         = app_lock_irq,
    .unlock_irq       = app_unlock_irq,
};
(void)tsync_init_module(&config);

/* Main loop. */
for (;;) {
    uint8_t  packet[1U + TSYNC_MESSAGE_MAX_SIZE] = { APP_TYPE_TSYNC };
    uint32_t length;

    (void)tsync_feed_tick_ms(app_elapsed_ms());  /* milliseconds since the previous call */

    if (tsync_slave_encode_tx_payload(&packet[1], TSYNC_MESSAGE_MAX_SIZE, &length) == TSYNC_OK) {
        app_radio_send(packet, 1U + length);
    }
}

/* Radio callback: the packet above has left the antenna (optional, enables round-trip screening). */
(void)tsync_slave_set_tx_timestamp(app_read_capture());

/* Radio callback: the packet above was acknowledged. */
(void)tsync_slave_set_rx_timestamp(app_read_capture());

/* Radio callback: a packet with APP_TYPE_TSYNC arrived. */
(void)tsync_slave_decode_rx_payload(&rx[1], rx_length - 1U);
```

**Master**

```c
/* Boot: once. Main loop: tsync_feed_tick_ms(app_elapsed_ms()). */

/* Radio callback: a packet with APP_TYPE_TSYNC arrived from a slave. */
uint8_t  reply[1U + TSYNC_MESSAGE_MAX_SIZE] = { APP_TYPE_TSYNC };
uint32_t reply_length = 0U;

(void)tsync_master_decode_rx_payload(peer, &rx[1], rx_length - 1U,
                                     &reply[1], TSYNC_MESSAGE_MAX_SIZE, &reply_length);
if (reply_length > 0U) {
    app_send_reply(peer, reply, 1U + reply_length);
}

/* Radio callback: the ACK to that slave has been sent. */
(void)tsync_master_set_tx_timestamp(peer, app_read_capture());
```

**Using the shared time (either side)**

```c
uint64_t common;
uint64_t local;

/* Stamp an event: a hardware-captured count → shared timestamp. */
if (tsync_get_common_tick(app_read_drdy_capture(), &common) == TSYNC_OK) { /* ... */ }

/* Schedule an action: shared instant T → value for the local compare register. */
if (tsync_get_local_tick(T, &local) == TSYNC_OK) {
    app_set_compare((uint32_t)local);
}
```

How to latch timestamps in hardware on nRF54L15 (TIMER + DPPI), with wiring diagrams and `nrfx`
code, is in the [*Timestamps* section](https://xu-kaisheng.github.io/time-sync/?lang=en#stamp) of the interactive guide.

## API

| Function | Purpose | Thread | ISR |
|---|---|:---:|:---:|
| `tsync_init_module` | Initialize once at boot | ✓ | ✗ |
| `tsync_feed_tick_ms` | Feed the library the milliseconds that passed since the previous call | ✓ | ✗ |
| `tsync_get_common_tick` | Convert a locally captured count into the shared timestamp | ✓ | ✓ |
| `tsync_get_local_tick` | Get the local timestamp that corresponds to a shared timestamp | ✓ | ✓ |
| `tsync_get_status` | Snapshot: state, model version, RMS, age, error budget | ✓ | ✓ |
| `tsync_slave_encode_tx_payload` | Encode the next message for the master; the application transmits it | ✓ | ✗ |
| `tsync_slave_set_tx_timestamp` | Set the send time of a packet; optional, enables round-trip screening | ✓ | ✓ |
| `tsync_slave_set_rx_timestamp` | Set the receive time of an ACK | ✓ | ✓ |
| `tsync_slave_decode_rx_payload` | Decode a message from the master, then pair and fit | ✓ | ✗ |
| `tsync_master_decode_rx_payload` | Decode a message from a slave and produce the reply | ✓ | ✓ |
| `tsync_master_set_tx_timestamp` | Set the send time of an ACK | ✓ | ✓ |

ISR-safe functions only record data or do integer arithmetic; shared data is protected by the
lock callbacks. The three thread-only functions that run after boot must not preempt each other.
Parameters and return codes are documented in [`include/tsync.h`](include/tsync.h) (comments are in Chinese for now).

## What the application has to do

1. **Call `tsync_init_module` once at boot.**
2. **Call `tsync_feed_tick_ms` periodically from the main loop**, passing the milliseconds since the previous call, measured with any clock that is independent of the hardware counter (system uptime, RTC). Precision hardly matters.
3. **Latch timestamps in hardware** and pass the captured values in.
4. **Assign one type code to tsync**, put it in front of the library message, and hand packets with that code to the library unchanged.
5. **Transmit** what the library encodes. Radio transmission, retransmission, TDMA and joining stay in the application.

Everything else is the library's job, including recovery:

| Situation | What the library does | Application |
|---|---|---|
| A few frames are lost | Keeps the current model (`HOLD`); the lost round times out and is requested again | nothing |
| Link lost | After 5 s without an observation the model is dropped (`LOST`); warms up again when the link returns | nothing |
| Master restarted or replaced | After `TSYNC_OUTLIER_RESET_COUNT` (default 8) rejected observations in a row the model is dropped and warmed up again | nothing |
| Not called for a long time (sleep, paused task) | `tsync_feed_tick_ms` sees that the last alignment is more than 5 s old and drops the model at once, so no stale time is given | nothing |
| The timer was stopped | Longer than 5 s: same as above. Shorter: the next observations are rejected and the model is rebuilt after 8 of them | nothing |

`tsync_feed_tick_ms` exists because a wrapping counter alone cannot tell how many times it wrapped
while nobody was looking, so a very old model can look fresh. The library adds the fed intervals up
into a millisecond timestamp that never wraps, remembers the timestamp of the last alignment, and
compares the two on every call.

## Message format

Little-endian. The first byte is the library's own message kind; the application never parses it.

| Message | Direction | Bytes | Content |
|---|---|:---:|---|
| REQUEST | slave → master | 3 | `kind = 1`, `seq` (uint16) |
| POLL | slave → master | 3 | `kind = 2`, `seq` (uint16) |
| FOLLOW-UP | master → slave | 11 | `kind = 3`, `seq` (uint16), master TX tick (uint64) |

The master answers only when polled, so it never takes over the reply channel of other commands.
On ESB the reply has to be queued before the packet arrives, so a FOLLOW-UP may ride on a later
ACK; the library repeats the POLL every `TSYNC_POLL_INTERVAL_MS` until it arrives or the round times out.

## Build and test

```sh
make test
```

This builds `tests/test_tsync.c` with the host compiler and runs one master and one slave in a
single process. It covers warm-up and lock, conversion accuracy in both directions, counter wraps
on both sides, link loss, a master restart, a long pause, a stopped timer, seq pairing and timeouts.

## Repository layout

```
time-sync/
├── include/
│   └── tsync.h          public interface, the only header an application includes
├── src/
│   ├── tsync.c          messages, seq pairing, round scheduling, count extension, state machine
│   ├── tsync_model.h    internal: observation window, fit, fixed-point conversion
│   └── tsync_model.c
├── tests/
│   └── test_tsync.c     host-side simulation
├── docs/
│   └── index.html       interactive guide (single file, offline, English and Chinese)
└── Makefile             make test
```

Dependencies go one way only: `tsync.c → tsync_model.h → tsync.h`. No platform header (nrfx,
Zephyr, ...) is included anywhere. There is no platform port: the application configures its timer
and hardware capture itself.

## Conventions

- The module name is the file name: every symbol in `tsync_model.h` starts with `tsync_model_`.
- Functions are `module_verb_noun`; functions that belong to one side are `module_master_verb_noun` or `module_slave_verb_noun`; types are `module_noun_t`; macros and enum values are `MODULE_NOUN`.
- Only a fixed set of verbs is used:

| Verb | Meaning |
|---|---|
| `init` | One-time initialization; validates the configuration |
| `feed` | Periodic call that hands the library a piece of elapsed time |
| `encode` | Encodes one message to be sent into a buffer; the application transmits it |
| `decode` | Decodes and handles a message the application received |
| `get` | Computes or reads state and returns the result |
| `set` | Writes a value, such as a hardware-latched timestamp |
| `reset` / `add` | Internal modules only: clear state / feed one item of data in |

- The interface uses integers only: points in time are `uint64_t` ticks, hardware counts are `uint32_t`, durations and errors are ns. The tick frequency is whatever the application's timer runs at; the same value goes into `tsync_config_t.tick_hz`. Skew is Q40 fixed-point internally and never appears in the interface; `tsync_status_t.skew_ppb` is for diagnostics only.

## Known limitations

- **Only one board measurement so far.** One 60 s logic-analyzer capture on two pins, one 150 s run for the fit residual. Master-to-slave offset, link loss and master restart have not been tested on boards with this library.
- **The fixed master-to-slave offset is not compensated.** The fit sees a constant difference between the two clocks and cannot tell how much of it comes from the link and the transmit and receive paths. With the ESB firmware this library was derived from, two slaves were 12.259 and 12.368 µs later than the master on nRF54L15, with a slave-to-slave mean of 109 ns (2026-11-11, 28 edge sets). Slaves of the same model share the offset, so it cancels between them; mixing chips, or needing absolute master-to-slave alignment, requires a separate calibration.
- **Round-trip screening needs the send time.** A few acknowledgements are stamped about half a bit late on receive. The library drops them when the application also passes the send time of each packet (`tsync_slave_set_tx_timestamp`); without that call nothing is screened. The late stamps come from the receiver itself: the radio raises `ADDRESS` only after it has decoded the address, and according to Nordic there is no fixed relation between that event and the bits on air; it depends on signal quality ([DevZone thread](https://devzone.nordicsemi.com/f/nordic-q-a/83778/undocumented-tx---rx-radio-delay/570863), about nRF52840). The share of dropped rounds therefore changes with signal strength: 15–18% in the first board run with this library, 2.5–5.9% in an earlier setup. We have not measured the share against RSSI ourselves.
- **If the master is not called for more than one counter period** (268 s for 32 bits at 16 MHz), its shared time axis jumps. Slaves treat this like a master restart and synchronize again.
- **`sync_period_ms` must stay well below 5 s**, otherwise the model is declared `LOST` before the next round.
- **Both ends must count at the same nominal frequency.** The FOLLOW-UP carries the master's tick, and the fit accepts at most 200 ppm of skew.
- Header comments are in Chinese only.

## Documentation

- [Interactive guide](https://xu-kaisheng.github.io/time-sync/?lang=en) (`docs/index.html`): interactive architecture view, the five-step flow, hardware timestamp capture, the function reference, integration examples and measured results. Single file, works offline, language switch in the top-right corner.
- [`include/tsync.h`](include/tsync.h): the authoritative reference. If any document disagrees with the header, the header wins.

When the interface changes, update the header, both READMEs and `docs/index.html` together.

## License

[Apache-2.0](LICENSE). Commercial use, modification and closed-source integration are allowed; keep the license text and the copyright notice.

Copyright (c) 2026 Xu Kaisheng
