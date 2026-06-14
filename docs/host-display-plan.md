# Host-Display Module — Implementation Plan

## Summary / End Goal

The goal of the **`host-display`** module is to give Wolf a
[LookingGlass](https://github.com/gnif/LookingGlass)-style **local window**:
a native window on the **host's own display** that is linked directly to a
single Wolf **lobby**, so you can **play Games On Whales / Wolf containers
"natively"** on the same machine that runs Wolf — no Moonlight client, no
network round-trip, no remote device required.

In other words: you start a Wolf lobby (a containerized app + its virtual
desktop), and a window pops up on your local screen showing that desktop,
with your local keyboard / mouse / gamepad driving it. It feels like running
the app locally, but the app is still fully containerized and isolated behind
Wolf's virtual compositor.

This mirrors LookingGlass's model — a **host side** that owns the framebuffer
and a thin **client window** that renders it with low latency and forwards
input — but adapted to Wolf's architecture. Because both ends live on the same
physical host (there is **no VM boundary** like LookingGlass has to cross), we
use **DMABuf file-descriptor passing** instead of an IVSHMEM shared-memory
ring: same-GPU, zero-copy, lower latency.

### Why this is achievable without re-architecting Wolf

Wolf already provides the entire "host" half of LookingGlass:

- A **Lobby** is a single running app + its own `gst-wayland-display` virtual
  compositor + audio sink + a GStreamer **producer** pipeline that publishes
  raw, pre-encode frames onto an `interpipe` bus named `{lobby_id}_video`.
- The producer
  (`src/moonlight-server/streaming/streaming.cpp:91`,
  `start_video_producer`) runs:
  `waylanddisplaysrc ! <caps> ! interpipesink name={lobby_id}_video`.
- `interpipesink` supports **multiple independent consumers**, so a local
  window is just *another consumer* tapping the same composed frames — no
  re-encode, and it can coexist with a live Moonlight stream.
- Input is already abstracted: Moonlight control packets are decoded and call
  into `WaylandMouse` / `WaylandKeyboard` / `WaylandTouchScreen`
  (`src/core/src/core/virtual-display.hpp`) which inject straight into the
  compositor. A local window feeds the **same** API from a local event source.
- Lobbies can already be created **without any Moonlight client** via
  `CreateLobbyEvent` (`src/moonlight-server/events/events.hpp:154`), which the
  unix-socket API already exposes (`endpoint_LobbyCreate`,
  `src/moonlight-server/api/endpoints.cpp:407`).

So the only genuinely new code is: **(a)** a module that creates and owns one
lobby, **(b)** a local consumer that taps its frames into a host window, and
**(c)** a local input feeder that injects into its compositor.

---

## Key Concepts (read this first)

| Term | What it actually is |
|---|---|
| **Wolf process** | One orchestrator that runs **many** lobbies concurrently. Not a single stream. |
| **Lobby** | **One** running app + **one** virtual desktop (compositor) + **one** audio sink + **one** producer pipeline. The *source* — "the thing being streamed". |
| **Stream / `StreamSession`** | **One** client's view into a lobby. The *consumer*. A `multi_user` lobby can have several. |
| **`host-display` (this module)** | A **local consumer** of exactly **one** lobby — the local analog of a single `StreamSession`, rendered to the host screen instead of encoded to the network. |
| **interpipe** | GStreamer plugin that decouples a producer pipeline from N consumer pipelines via a named bus (`{lobby_id}_video` / `{lobby_id}_audio`). |
| **Virtual compositor** | Wolf's per-lobby `gst-wayland-display` (Rust/Smithay). The untrusted app renders **here**, never to the host display. |

**Mental model:** `host-display` *generates* one lobby and *attaches* to it
locally. It does **not** route through the Moonlight-specific `JoinLobbyEvent`
(which requires a `StreamSession`); it attaches directly via the lobby's public
state (`lobby->wayland_display`, the `{lobby_id}_video` interpipe). This keeps
`lobbies.cpp` **completely untouched**.

---

## Architecture & Trust Zones

```
┌─ UNTRUSTED ────────────┐   ┌─ TRUSTED (Wolf, your code) ────────┐   ┌─ HOST ───────────┐
│ runner container       │   │ Wolf server                        │   │ host-side client │
│  (the game/app)        │   │  - virtual compositor (per lobby)  │   │  (renderer only) │
│                        │   │  - host-display bridge             │   │                  │
│  renders ──Wayland──▶  │   │    ├─ frame exporter (appsink)     │   │  EGL window      │
│  (Wolf's VIRTUAL       │   │    └─ input injector              │   │  + input capture │
│   socket only)         │   │                                    │   │                  │
└────────────────────────┘   └────────────────────────────────────┘   └──────────────────┘
        │                              ▲   │                                    ▲   │
        └─ no host access ─────────────┘   └──── DMABuf fd (pixels OUT) ────────┘   │
                                            ◀──── input structs (IN) ───────────────┘
```

Enforced by construction:

1. The untrusted app only ever sees **Wolf's virtual compositor socket**, never
   the host display. (Already true today — must not regress.)
2. The host-facing renderer (Phase 4) runs **on the host, outside any
   container**, so "host display access from inside a container" never exists.
3. Wolf ↔ client talk over **two narrow, purpose-built channels** (pixels out /
   structured input in), **not** a Wayland socket — a real data diode.

**Hard rule:** never bind-mount the host `$WAYLAND_DISPLAY` into the runner
container. Doing so would give a malicious game a direct line to your desktop.

---

## Phase Overview

| Phase | Goal | Ships? |
|---|---|---|
| **1** | `host-display` module skeleton + create & own **one** lobby in-process | internal |
| **2** | Local video tap → host window (in-process `waylandsink`) — **"pixels on screen"** | experimental |
| **3** | Local input injection (keyboard/mouse → compositor) — closed control loop | experimental |
| **4** | Separate host client binary + DMABuf diode transport (the real architecture) | yes |
| **5** | Parity & polish: audio, gamepads, resize, teardown, latency tuning | yes |

Phases 1–3 are the immediate build targets and are detailed below. Phase 2 is a
deliberate **throwaway de-risk step** (proves host-display access + un-encoded
latency); the shippable rendering path is Phase 4.

---

## Phase 1 — Module skeleton + single-lobby bootstrap

**Objective:** A new `host-display` module that, on a config flag, creates
exactly one lobby running a configured app and *owns* its lifecycle, with no
edits to `lobbies.cpp`. No window yet.

### New files

```
src/moonlight-server/host-display/
  host_display.hpp
  host_display.cpp
  CMakeLists.txt        (if the module is built as its own target; otherwise add to moonlight-server)
```

### Public surface (`host_display.hpp`)

```cpp
namespace wolf::host_display {

struct HostDisplayConfig {
  bool enabled = false;
  std::string app_id;           // which app/profile to run in the lobby
  std::string profile_id;       // profile the lobby is started under
  int width = 1920;
  int height = 1080;
  int refresh_rate = 60;
  std::string render_node;      // e.g. /dev/dri/renderD128
  bool exclusive_input = true;  // single local viewer => take input exclusively
};

// Wired in wolf.cpp next to setup_lobbies_handlers(...)
immer::vector<immer::box<events::EventBusHandlers>>
setup_host_display_handlers(const immer::box<state::AppState> &app_state,
                            const std::string &runtime_dir,
                            const std::optional<AudioServer> &audio_server,
                            const HostDisplayConfig &cfg);
}
```

### Wiring

- In `src/moonlight-server/wolf.cpp` (around line 245, beside
  `sessions::setup_lobbies_handlers(...)`), read the `[host_display]` config and,
  if `enabled`, call `setup_host_display_handlers(...)` and keep its handler
  registrations alongside the others.
- Add a `[host_display]` section to the config schema (and the default
  `config.include.toml`) carrying the `HostDisplayConfig` fields.

### Bootstrap logic (the "generate one lobby" step)

Reuse the exact recipe `endpoint_LobbyCreate` uses
(`src/moonlight-server/api/endpoints.cpp:413`), but fire it **in-process** (we
already hold `app_state->event_bus`):

1. Build a `CreateLobbyEvent`:
   - `id = state::gen_uuid()`
   - `profile_id = cfg.profile_id`
   - `multi_user = false`
   - `stop_when_everyone_leaves = false`  ← **passive-observer**: the local
     viewer is *not* a counted `connected_session`, so "empty lobby" logic must
     not tear it down. `host-display` owns its lifetime explicitly.
   - `video_settings` from `cfg` (width/height/refresh_rate, render nodes,
     `video_producer_buffer_caps`)
   - `audio_settings` (channel count)
   - `runner = state::get_runner(app_cfg, app_state->event_bus)`
2. `event_bus->fire_event(immer::box<CreateLobbyEvent>(ev))`.
3. Gate on readiness exactly like the API:
   `ev.on_setup_over.get()->get_future().wait_for(20s)`.
4. Resolve the live lobby:
   `state::get_lobby_by_id(app_state->lobbies->load(), id)`.
   Now we hold:
   - the compositor: `lobby->wayland_display` (an `immer::atom<wl_state_ptr>`)
   - the video bus name: `"{id}_video"`
   - the audio bus name: `"{id}_audio"`

### Ownership & teardown

- Store the owned `lobby_id` in a small module-local struct (singular — **no**
  lobbies-vector bookkeeping needed).
- Register a `StopLobbyEvent` handler: if the id matches our owned lobby, tear
  down our local resources (none yet in Phase 1) and clear ownership.
- On shutdown / window close (later phases), fire `StopLobbyEvent` for our owned
  lobby to stop the container + compositor cleanly.

### Acceptance criteria

- Starting Wolf with `[host_display] enabled = true` causes exactly one lobby to
  spin up (container running, virtual compositor created) with **no Moonlight
  client involved**, visible in logs.
- `lobbies.cpp` is unchanged.
- Stopping Wolf (or firing `StopLobbyEvent`) cleanly stops the lobby.

---

## Phase 2 — Local video tap ("pixels on screen")

**Objective:** Show the owned lobby's desktop in a window on the host display,
using an in-process GStreamer consumer. This is the **de-risk milestone**: it
proves the container can reach a host display surface and lets us measure
un-encoded latency. It is **experimental**, not the final transport.

### New function — `start_local_consumer(...)` in `streaming.cpp`

Mirror `start_video_producer` (`streaming.cpp:91`). Pipeline:

```
interpipesrc listen-to={lobby_id}_video is-live=true stream-sync=restart-ts
  max-buffers=1 leaky-type=downstream
  ! queue leaky=downstream max-size-buffers=1
  ! waylandsink sync=false
```

Notes on the GStreamer settings (these matter for latency and for **not**
hurting a co-attached Moonlight stream):

- `sync=false` on the sink — render the freshest frame, don't pace to the clock;
  this is a local preview, the producer already paces at the lobby's fps.
- `leaky-type=downstream` + shallow `queue` — a stalled window must never apply
  backpressure to the shared producer (which would stutter any Moonlight stream
  consuming the same `{lobby_id}_video` bus).
- Run via the existing `run_pipeline(...)` helper.
- Register a `StopLobbyEvent` handler that sends EOS to this pipeline (copy the
  teardown block at `streaming.cpp:124-138`).

### Trigger

In `host-display`, after Phase 1 resolves the live lobby, spawn
`start_local_consumer(lobby_id, ...)` on its own thread (same pattern as the
producer/audio threads in `lobbies.cpp:97,172`).

### Deployment requirement (the real "host display access" piece)

`waylandsink` needs to reach the host's compositor and GPU. This is a
**docker-run / launch configuration**, not code:

- Mount the host Wayland socket (e.g. `$XDG_RUNTIME_DIR/wayland-0`) and set
  `WAYLAND_DISPLAY` for the Wolf process.
- Share the **render node only** (`/dev/dri/renderD128`), never `/dev/dri/card0`.
- (Phase 2 only — in Phase 4 the renderer moves to the host and this requirement
  disappears.)

### Acceptance criteria

- A window appears on the host screen showing the running app's desktop.
- Closing the lobby tears the window down without leaking the pipeline.
- Measured glass-to-glass latency is visibly lower than the Moonlight path
  (sanity check — we skipped encode + network + decode).

### Known caveat

Phase 2 puts a host-display-touching pipeline **inside** the Wolf container.
That is acceptable for de-risking but is exactly the topology Phase 4 removes.
Gate it behind an `experimental` switch and do not ship it as the default.

---

## Phase 3 — Local input injection

**Objective:** Close the control loop — local keyboard/mouse drive the lobby's
desktop. Still in-process.

### Build input devices from the compositor

Identical to what `JoinLobbyEvent` does (`lobbies.cpp:214-217`), but constructed
**directly** by `host-display` (no `StreamSession`):

```cpp
auto wl = lobby->wayland_display->load();
auto mouse    = virtual_display::WaylandMouse(wl);
auto keyboard = virtual_display::WaylandKeyboard(wl);
auto touch    = virtual_display::WaylandTouchScreen(wl);
```

These are the **same** sinks `control/input_handler.cpp` drives for Moonlight
(`mouse.move_abs/press`, `keyboard.press/release`, etc.) — we just source the
events locally.

### Capture source

In the in-process `waylandsink` world, the simplest capture is to host the video
inside a small SDL/GLFW window (or read the sink surface's input) and translate
its input events to the `Wayland*` calls. Map:

- pointer motion → `mouse.move_abs(x, y, screen_w, screen_h)` (absolute), with
  bounds-checking against the lobby's `display_mode`.
- buttons → `mouse.press/release`.
- scroll → `mouse.vertical_scroll/horizontal_scroll`.
- keys → `keyboard.press/release` (evdev/Linux keycodes — confirm the keymap
  matches what `input_handler.cpp` expects).
- touch → `touch.down/motion/up/frame`.

### Input policy

- `exclusive_input = true` (single local viewer) — take input for this lobby
  exclusively. If a Moonlight client later attaches to the same lobby in a
  `multi_user` scenario, define arbitration (default: refuse, or co-op).

### Acceptance criteria

- Typing/clicking in the window drives the app; coordinates land correctly at
  the lobby's resolution.
- Validation: out-of-range coordinates / malformed events are dropped, not
  forwarded.

---

## Phase 4 — Separate host client + DMABuf diode transport (the real architecture)

**Objective:** Promote the window to a **separate binary that runs on the host,
outside any container**, and replace the in-process `waylandsink` with a
zero-copy DMABuf transport plus a hardened input channel. This is the shippable
design and the true LookingGlass split.

### New binary

```
src/wolf-local-client/        (added to root CMakeLists.txt next to src/moonlight-server)
```

A thin SDL/GLFW + EGL renderer: imports a DMABuf as a texture
(`EGL_EXT_image_dma_buf_import`), blits it, captures local input, sends it back.
Deliberately small and auditable — "draw a texture, read a keyboard".

### The diode transport (two narrow unix sockets)

**Channel A — frames OUT (Wolf → client):**

- The `host-display` consumer ends in an `appsink` (instead of `waylandsink`).
  Per frame it extracts the **DMABuf fd + metadata** (width, height, DRM fourcc,
  modifier, stride, sequence number) and sends them via `SCM_RIGHTS`.
- The fd is exported **read-only**; the client imports and renders. Zero-copy,
  same GPU.
- The only client→Wolf traffic on this channel is a tiny monotonic
  "frame N released" ack for buffer recycling — a single validated integer, no
  commands.

**Channel B — input IN (client → Wolf):**

- A fixed, versioned **struct schema only**:
  `{type, x, y, button, keycode, scancode, value, timestamp}`.
- Wolf validates every field (bounds, enum ranges, rate limit) and injects via
  the Phase-3 `Wayland*` devices.

**Why it's a real diode:** no display protocol is exposed — only pixels-out and
a typed input-struct-in. A compromised client can at most inject input into one
lobby's virtual desktop (the authority of a local user); it cannot issue Wayland
requests, enumerate other surfaces, screen-scrape, or reach the host compositor.

### What moves

- `host-display` server side gains: the DMABuf-export `appsink`, the
  input-ingest validator, and socket lifecycle (open on lobby-up, close on
  `StopLobbyEvent`).
- The window leaves the container entirely → "host display access from inside a
  container" ceases to exist.

---

## Phase 5 — Parity & polish

- **Audio:** `interpipesrc listen-to={lobby_id}_audio ! ... ! pulsesink` on the
  host client (or its own export channel).
- **Gamepads:** hotplug via the existing `PlugDeviceEvent` flow.
- **Window lifecycle:** window-close → fire `StopLobbyEvent` for the owned lobby.
- **Dynamic resize / display modes.**
- **Latency tuning:** fullscreen / direct scanout (`kmssink` or
  tearing-control) to bypass the host compositor's buffering.
- **On-demand launch:** an `api/v1/host-display/start` endpoint beside
  `endpoint_LobbyCreate`.

---

## Security Model & Hardening

### Diode summary

| Barrier | Stops |
|---|---|
| App → Wolf virtual compositor only | game reaching host display directly |
| Client on host, not in container (Phase 4) | "container breakout to host display" as a category |
| DMABuf-out / struct-in (no Wayland socket) | client/game issuing compositor requests, screen-scraping, keylogging other windows |
| Read-only fd export | client corrupting frames Wolf still owns |
| Input validation + bounds/rate limits | malformed-input exploits, mis-injection |
| Render node only (`renderD*`, not `card*`) | modesetting/display-control abuse via the GPU |

### Runner container hardening (independent of host-display, do it anyway)

- `--network none` (or strict egress filter) — malware can't phone home.
- `--cap-drop=ALL`, `--security-opt=no-new-privileges`.
- Non-root uid/gid (Wolf plumbs `run_uid`/`run_gid` via `ClientSettings`),
  ideally with user-namespace remapping.
- Read-only rootfs where tolerated; writable only on explicit state mounts.
- Seccomp profile; **never `--privileged`**.
- Render node only; **never** mount host `$WAYLAND_DISPLAY` into the runner.
- Drop the `wolf.sock` mount from the runner unless the app needs the API.

### Residual risk

The one path that exists for Wolf regardless of this feature: a
`gst-wayland-display` exploit chained to a shared-kernel container escape. This
design adds **no new app→host path** and keeps the new host-facing surface as
small and auditable as possible.

---

## File Map

| File | Change |
|---|---|
| `src/moonlight-server/host-display/` *(new)* | the module: bootstrap, handlers, consumer, input injector |
| `src/moonlight-server/streaming/streaming.cpp` | add `start_local_consumer()` |
| `src/moonlight-server/wolf.cpp` | read `[host_display]` config + one line: `setup_host_display_handlers(...)` |
| `src/moonlight-server/state/default/config.include.toml` | new `[host_display]` section |
| `src/wolf-local-client/` *(new, Phase 4)* | host-side SDL/EGL renderer binary |
| root `CMakeLists.txt` | register the new client target |
| `src/moonlight-server/sessions/lobbies.cpp` | **untouched** ✅ |

---

## Open Decisions / Risks

1. **Lobby lifetime ownership** — chosen: passive-observer; `host-display` owns
   and explicitly stops its lobby; the local viewer is not a counted
   `connected_session`. (Revisit only if we later want a generic `Consumer`
   concept.)
2. **Input arbitration** when a Moonlight client also attaches to a `multi_user`
   lobby — default: `host-display` takes input exclusively / refuses co-attach.
3. **Resolution coupling** — the app renders at the lobby's `video_settings`;
   pick those to match the host monitor to avoid scaling/judder.
4. **Display-socket access (Phase 2 only)** — flushed out early by design; the
   real fix is Phase 4 moving the renderer to the host.
5. **Keymap parity** — confirm local keycodes match what `input_handler.cpp`
   feeds the compositor.

---

## Build Order (immediate)

1. **Phase 1** — module skeleton, `[host_display]` config flag, single-lobby
   create-and-own, `StopLobbyEvent` teardown. `wolf.cpp` wiring.
2. **Phase 2** — `start_local_consumer()` + experimental in-process
   `waylandsink`. Reach "pixels on screen".
3. **Phase 3** — local input injection via `Wayland*` devices.

Then evaluate latency / display-access findings before investing in Phase 4's
separate client binary and DMABuf diode transport.
