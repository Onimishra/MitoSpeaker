# ARCHITECTURE.md — Device Firmware

This document captures the concurrency, communication, and state-ownership model for the Mito device firmware. Make changes here deliberately — this is the invariant that keeps the codebase coherent as it grows.

## Chosen model

**Actor-shaped modules on FreeRTOS, communicating by typed messages over a tiny in-house event bus, with a separate real-time pipeline for audio.**

This is a hybrid: preemptive tasks provide concurrency boundaries and real-time guarantees; the event/message pattern provides modularity and testability within each task.

## Why this, not something else

- **Super-loop / polling**: can't tolerate blocking SD reads and MP3 decode.
- **Cooperative state machines (Protothreads-style)**: every blocking call (SD reads, HTTP upload, MP3 decode) has to be manually torn apart into states. Painful at this scale.
- **Straight FreeRTOS "tasks + global state + mutexes"**: works but drifts into mutex spaghetti. Actors avoid that by owning state.
- **A full framework like QP/C**: great formalization but an extra dependency and overlaps with FreeRTOS primitives. Not worth it for ~8–10 modules.
- **Pure event-driven/actor**: weak fit for audio byte-streaming. We handle that by making audio its own thing and wrapping it in an actor-style control surface.

## Core concepts

### Actor

An **actor** is a module that:

- Runs on one FreeRTOS task (its "execution body").
- Owns a single input queue of messages (its "mailbox").
- Contains private state that is **only** mutated by the code reading from that queue.
- Never directly touches another actor's state. All cross-module effects are messages.
- Has an explicit state enum and logs state transitions at `ESP_LOG_INFO`.

If you need to ask "should this be its own actor?" — the question is whether it owns state or a resource that multiple other modules need to coordinate with. If yes, make it an actor.

### Message

All inter-module communication is via typed messages:

```c
typedef enum {
    MSG_RFID_CARD_INSERTED,
    MSG_RFID_CARD_REMOVED,
    MSG_BTN_NEXT_PRESSED,
    MSG_BTN_PREV_PRESSED,
    MSG_ENC_ROTATED,
    MSG_ENC_SHORT_PRESS,
    MSG_ENC_HELD_5S,
    MSG_ENC_HELD_10S,
    MSG_CHORD_HELD_5S,        // prev+next
    MSG_AUDIO_TRACK_ENDED,
    MSG_AUDIO_POSITION_TICK,  // emitted at ~1Hz for state persistence
    MSG_LED_VOLUME_SHOW,
    MSG_LED_TRACK_SHOW,
    MSG_LED_WEB_MODE,
    MSG_WEB_EXIT_REQUESTED,   // "Done" button in web UI
    MSG_SHUTDOWN_GRACEFUL,
    // ...
} msg_kind_t;

typedef struct {
    msg_kind_t kind;
    union {
        struct { uint8_t uid[10]; uint8_t len; } card;
        struct { int8_t delta; } rotation;
        struct { uint32_t position_ms; } position;
        // ... one struct per kind that needs payload
    } payload;
} msg_t;
```

Messages are value types. Queues carry `msg_t` by value (small, stack-allocated at publish time). No heap allocation in the hot path.

### Event bus

A tiny broker in `src/bus/`, with the public API in `include/bus.h`.
API:

```c
void bus_init(void);
void bus_subscribe(msg_kind_t kind, QueueHandle_t subscriber_queue);
bool bus_publish(const msg_t *msg);        // from task context
bool bus_publish_from_isr(const msg_t *msg, BaseType_t *hpw);
```

Internally: a static table `subscribers[NUM_MSG_KINDS]` where each cell is a short list of queue handles. `publish` iterates and `xQueueSend`s to each. No dynamic allocation; subscriber count per kind is a compile-time bound (say, 4).

This is ~50 LOC. Deliberately minimal — no topic hierarchy, no wildcarding, no priorities on events themselves (priorities come from task priority).

### Audio decoder and seek

The `audio/` actor's job from the outside is: "play this file path from this position". Inside, it uses a format-specific decoder and a format-specific probe for time-to-byte seek. Today that's MP3 (via `chmorgan/esp-libhelix-mp3`) with CBR-approximation seek and ID3v2 skip. When we add AAC / FLAC / Opus (later phase), the plan is to swap the decoder core to `espressif/esp_audio_codec` (which covers all the formats we care about) and keep extending our own probe-and-seek logic per format:

- MP3 CBR → bitrate × target_ms byte offset (current).
- MP3 VBR → XING / VBRI seek-table parse when we care about precision.
- AAC ADTS → same pattern as MP3.
- AAC/M4A → MP4 sample-table lookup (`stts` atom).
- FLAC → native seek table.

There is no off-the-shelf library that unifies time-based seek across these formats on ESP-IDF. `esp_audio_codec` explicitly states streaming-only (no seek). `esp_audio_simple_player` and ESP-ADF both offer more but pull in framework-scale dependencies that don't fit our actor model. So the operating principle is: **one stable public contract (`audio_play(path, start_ms)`), format-specific internals, added incrementally as formats are added**.

### Real-time audio pipeline

Audio is the only subsystem where message-passing adds unacceptable latency. It stays as a dedicated two-task pipeline with a `StreamBuffer` between (pattern validated in the speaker bring-up):

- **SD reader task**: pulls MP3 bytes from a file on SD into the StreamBuffer.
- **Decode + I2S task**: pulls MP3 bytes, decodes with Helix, writes PCM to I2S.

Both tasks are internal to the `audio/` module. The module exposes an **actor-style control surface** to the rest of the system: messages in (play, pause, seek, stop, set volume), messages out (track_ended, position_tick). So from outside, `audio/` looks like any other actor; internally it has its own concurrency shape.

## Actor roster

One task per actor unless noted. Priorities are ordinal (higher = more important), not literal FreeRTOS numbers.

| Actor | Core | Priority | Task stack | Responsibility |
|---|---|---|---|---|
| `audio/` (2 tasks) | CPU 1 | high | 8 KB each | MP3 decode, I2S output, volume, streaming from SD |
| `controls/` | CPU 1 | medium-high | 3 KB | Button debounce, rotary decode, long-press state machine, chord detection |
| `rfid/` | CPU 1 | medium | 3 KB | RC522 poll loop, UID normalization, debounced insert/remove events |
| `playback/` | CPU 1 | medium | 4 KB | Playlist transport, state persistence triggers, resume/auto-advance policy |
| `leds/` | CPU 0 | low-medium | 3 KB | WS2812 ring driver, animation scheduler, precedence arbiter |
| `storage/` | CPU 0 | medium | 6 KB | SD mount, JSON file I/O (cJSON), RAM-authoritative state, atomic-rename writes |
| `power/` | CPU 1 | low-medium | 3 KB | Graceful shutdown sequencer, KEY line signaling |
| `webui/` | CPU 0 | low | 6 KB | AP, HTTP server, file upload, JSON API (only alive while in web mode) |
| `usbmsc/` (future) | CPU 0 | low | 4 KB | TinyUSB MSC, post-disconnect re-index trigger |

Total stack budget: ~46 KB. Audio StreamBuffer: ~32–64 KB. In-RAM content state (playlists + cards + tracks + state): well under 100 KB combined. Should fit comfortably in 275 KB heap with Wi-Fi off; Wi-Fi active (web mode only) eats ~50 KB but audio is stopped then, so audio's StreamBuffer is freed.

## State ownership rules

1. A resource (SD mount + JSON state files, I2S channel, LED strip, Wi-Fi driver, etc.) is **owned by exactly one actor**. Nobody else touches it directly.
2. To use a resource you don't own, send the owning actor a message.
3. Actors never block on each other for more than the queue send itself. If you need a "reply", include a reply-queue handle in the request message. Never use synchronous RPC patterns that stall the caller.
4. Shared read-only data (config, const tables) is fine — no ownership rule needed for immutables.

## Persistence model

All durable state lives in one of two places, and each is owned by a single actor. No other actor reads or writes these resources directly.

### Content state → JSON files on SD, owned by `storage/`
Playlists, card bindings, the track index, and playback state live as plain JSON files under `/mito/` on the SD card (layout and shape in `AGENTS.md`). Rationale in the firmware architecture memory note: total state is well under 100 KB, access patterns are simple lookups, no engine features are actually used.

**Rules:**
- The `storage/` actor loads every file into in-RAM structs at boot. From then on, **all hot-path reads are from RAM**, not from the SD. No audio or playback operation waits on SD I/O.
- Writes update the in-RAM state first, then the affected collection is serialized and written back to the SD with the atomic-rename helper below.
- Other actors never open these files. They send `storage/` a message (e.g. `MSG_STATE_SAVE_REQUEST` with payload) and `storage/` handles the write on its own task, so the caller doesn't block on SD latency.

### Atomic-rename helper (the only write path)

```c
esp_err_t storage_write_atomic(const char *path,
                               const uint8_t *data,
                               size_t len);
// Internally:
//   1. open <path>.tmp for write
//   2. write full buffer
//   3. f_sync
//   4. f_close
//   5. f_rename(<path>.tmp, <path>)
```

Crash semantics on FatFs: a power cut before step 5 leaves `<path>.tmp` present and the real file unchanged → next boot ignores the stray tmp and keeps old state. A power cut after step 5 leaves the new file durable. There is no intermediate half-written state visible to readers. Every serializer goes through this helper — one place to get durability right.

### Device-local settings → NVS on internal flash
Anything meaningless without this specific unit (device serial, one-off calibration, factory flags) stays in ESP-IDF's NVS on internal flash. This partition is not on the SD and does not travel with the card. Currently near-empty; expanded only as real use cases appear.

### What this is not
- Not a database. No queries, no indexes beyond the natural hash/vector shape of the in-RAM structs.
- Not an append-only log. Write rate is low enough (roughly one write per minute during active listening, plus the rare human-initiated edit) that whole-file rewrite is cheaper than any incremental scheme.
- Not shared with other actors. If another module needs durable state in the future, it either sends `storage/` a message or — if it's truly private and small — uses its own NVS namespace.

## Startup sequence

`app_main` is the only place with ordered, blocking initialization:

1. NVS / netif / event loop (platform).
2. `bus_init()`.
3. `storage_start()` — mount SD, load `/mito/*.json` into RAM (create defaults on first boot). **Must succeed** before playback is possible; failure drops to an error mode (LED pattern) and waits for power cycle.
4. `leds_start()` — needs to show errors early.
5. `audio_start()`.
6. `controls_start()`, `rfid_start()`, `playback_start()`, `power_start()`.
7. `webui_start_lazy()` — registered but not listening until activated by chord.
8. Main task sleeps forever or handles watchdog pets.

Each `*_start()` creates the actor's task(s), queue, and subscribes to its message kinds on the bus.

## Error handling philosophy

- Actors handle their own errors. An SD error inside `storage/` does not crash the system; it emits an `MSG_STORAGE_ERROR` and enters a degraded state.
- The task watchdog is enabled. Every long-running task pets it regularly.
- `ESP_ERROR_CHECK` is used only during startup, never inside the message loop — a bug in a message handler should not reboot the device during normal use.

## Template actor

The canonical actor implementation is [`src/leds/leds.c`](src/leds/leds.c). When adding a new actor, copy its structure: file-scope static state, one task, one queue, one state enum, a dispatcher in the task body, per-kind handler functions, and a `*_start()` that allocates the queue, initializes owned hardware, subscribes to message kinds, and starts the task. Nothing else should touch an actor's state; the only way to affect it is to publish a message it subscribes to.

## State machines

Every non-trivial actor has an explicit `state_t` enum and a transition function. Example shape:

```c
typedef enum { PB_IDLE, PB_PLAYING, PB_PAUSED, PB_END_OF_PLAYLIST } pb_state_t;

static void on_msg(msg_t *m) {
    pb_state_t next = s_state;
    switch (s_state) {
    case PB_IDLE:      next = on_idle(m);      break;
    case PB_PLAYING:   next = on_playing(m);   break;
    case PB_PAUSED:    next = on_paused(m);    break;
    // ...
    }
    if (next != s_state) {
        ESP_LOGI(TAG, "state %s -> %s", name(s_state), name(next));
        s_state = next;
    }
}
```

Hierarchical state machines are overkill for most of these — flat enums are fine. `controls/` and `power/` (because of the nested long-press / chord timing) might want a small HSM.

## What stays out of this architecture

- **No global mutable state.** Each actor has its own static file-scope state. Cross-module reads happen through messages.
- **No raw mutex usage outside of actor internals.** Queues and actor ownership handle the coordination.
- **No direct ISR-to-actor-state writes.** ISRs publish to the bus with `bus_publish_from_isr` and that's it.
- **No blocking callbacks from libraries into our code on unknown threads.** If a library calls back, the callback just publishes a message.

## Testing implications

- Each actor can be unit-tested by feeding synthetic messages into its queue and asserting on published output messages.
- The bus can be mocked; actors don't know they're talking to a bus vs. a test harness.
- Hardware-in-the-loop tests run the real bus but stub the hardware-touching modules.

## Open decisions deferred to implementation

- **Queue depths**: start at 8 for most actors, 16 for `playback/`, `leds/`. Revisit if we see `xQueueSend` failures.
- **Reply pattern for request/response**: reply-queue-in-message vs. correlation ID. Start with reply-queue; simpler.
- **Logging volume in message hot paths**: `ESP_LOG_DEBUG` only, and leave compiled out in release.

## Summary in one paragraph

Every module is a small self-contained actor with a task, a queue, private state, and an explicit state machine. They communicate only by publishing typed messages to a tiny in-house event bus, which fans out to subscribed queues. Audio alone is a real-time streaming pipeline with its own internal threading, wrapped in an actor-style control surface. Priorities and core pinning are deliberate, not default. No shared mutable state, no synchronous RPC, no mutex spaghetti. The result is a system where each subsystem gets guaranteed CPU time, modules are independently testable, and adding new behavior is a matter of defining a message and wiring a subscriber — not touching the rest of the code.
