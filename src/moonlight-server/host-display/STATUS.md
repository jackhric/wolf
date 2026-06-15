# host-display — status & roadmap

LookingGlass-style local window: a native window on the host's own display, linked
to a single Wolf lobby, so you can play Wolf containers "natively" on the same
machine — no Moonlight client, no network round-trip. See the module source in
this directory ([host_display.hpp](host_display.hpp), [host_display.cpp](host_display.cpp))
and the local consumer in [streaming.cpp](../streaming/streaming.cpp) (`start_local_consumer`).

## Phase status

| Phase | Goal | State |
|---|---|---|
| **1** | Module skeleton + create & own one lobby in-process | ✅ Done, verified live |
| **2** | Local video tap → host window ("pixels on screen") | ✅ Done, verified live (experimental) |
| **3** | Local input injection (keyboard/mouse → compositor) | ⬜ Next |
| **4** | Separate host client binary + DMABuf-fd diode transport | ⬜ Planned (the shippable design) |
| **5** | Parity & polish: audio, gamepads, resize, teardown, latency | ⬜ Planned |

Phases 1–2 are wired behind env flags (see **Running it** below). Phase 2 is a
deliberate de-risk step — the shippable rendering path is Phase 4.

---

## Done

### Phase 1 — single-lobby bootstrap
On `WOLF_HOST_DISPLAY_ENABLED=true`, the module fires a `CreateLobbyEvent`
in-process (same recipe as `endpoint_LobbyCreate`), waits on setup, resolves the
live lobby, and records singular ownership. A `StopLobbyEvent` handler releases
ownership on teardown. `lobbies.cpp` is untouched. The local viewer is a
**passive observer** (`stop_when_everyone_leaves=false`) — not a counted session.

### Phase 2 — local video tap (EXPERIMENTAL)
`start_local_consumer` taps the `{lobby_id}_video` interpipe and renders to the
host display via `waylandsink`, on its own thread, with a `StopLobbyEvent`→EOS
teardown. Verified: live app frames in a window on the host KDE/Wayland desktop,
plus clean teardown.

Hard-won detail: the consumer needs **`interpipesrc ! queue ! vapostproc !
waylandsink`** — `vapostproc` bridges the producer's `video/x-raw(memory:DMABuf),
drm-format=…` to what `waylandsink` accepts (a bare `interpipesrc ! waylandsink`
fails interpipe caps intersection). Full findings in the notes linked below.

---

## Remaining

### Phase 3 — local input injection (next)
Close the control loop: local keyboard/mouse drive the lobby's desktop, in-process.

- Build input devices directly from the compositor (no `StreamSession`), as
  `JoinLobbyEvent` does:
  ```cpp
  auto wl = lobby->wayland_display->load();
  auto mouse    = virtual_display::WaylandMouse(wl);
  auto keyboard = virtual_display::WaylandKeyboard(wl);
  auto touch    = virtual_display::WaylandTouchScreen(wl);
  ```
  These are the same sinks `control/input_handler.cpp` drives for Moonlight.
- Device API (from [core/virtual-display.hpp](../../core/src/core/virtual-display.hpp)),
  the exact sinks `control/input_handler.cpp` drives for Moonlight:
  - `WaylandMouse`: `move_abs(int x, int y, int screen_width, int screen_height)`,
    `press(unsigned button)`, `release(unsigned button)`,
    `vertical_scroll(int high_res_distance)`, `horizontal_scroll(int)`
  - `WaylandKeyboard`: `press(unsigned key_code)`, `release(unsigned key_code)`
    (evdev/Linux keycodes — confirm keymap parity with `input_handler.cpp`)
  - `WaylandTouchScreen`: `down(id, x, y)`, `up(id)`, `motion(id, x, y)`, `frame()`
- Build them directly from the compositor (no `StreamSession`), exactly as
  `JoinLobbyEvent` does at [lobbies.cpp:214-217](../sessions/lobbies.cpp).
- Policy: `exclusive_input=true` (single local viewer). Define arbitration if a
  Moonlight client also attaches to a `multi_user` lobby (default: refuse/co-op).
- Acceptance: typing/clicking drives the app; coordinates land at the lobby
  resolution; out-of-range/malformed events are dropped, not forwarded.

> **Open design question for Phase 3** — *where does the local input come from?*
> In Phase 2 the window is owned by `waylandsink` **inside the Wolf process**, which
> doesn't surface input events back to us. Options to resolve first:
> (a) host the video in a small SDL/GLFW window we control (capture its events) —
> diverges from the `waylandsink` path; or
> (b) read a host evdev/input source directly; or
> (c) jump to the Phase 4 split (separate host client owns input) and skip
> in-process Phase 3. Decide this before implementing.

### Phase 4 — separate host client + DMABuf-fd diode (the real architecture)
Promote the window to a **separate binary on the host, outside any container**,
and replace in-process `waylandsink` with zero-copy DMABuf transport + hardened
input. This removes "host display access from inside a container" entirely.

- New binary `src/wolf-local-client/` — thin SDL/GLFW + EGL renderer that imports
  a DMABuf as a texture (`EGL_EXT_image_dma_buf_import`), blits it, forwards input.
- **Channel A (frames OUT):** consumer ends in `appsink`; per frame extract the
  DMABuf fd + metadata (w, h, DRM fourcc, modifier, stride, seq) and send via
  `SCM_RIGHTS`, fd exported read-only. Only client→Wolf traffic is a tiny
  "frame N released" ack.
- **Channel B (input IN):** fixed versioned struct schema
  `{type,x,y,button,keycode,scancode,value,timestamp}`; Wolf validates every
  field (bounds, enum ranges, rate limit) and injects via the Phase-3 devices.
- Diode: no display protocol exposed — pixels-out, typed-input-in. A compromised
  client can at most inject input into one lobby's virtual desktop.

### Phase 5 — parity & polish
- Audio: `interpipesrc listen-to={lobby_id}_audio ! … ! pulsesink` on the client.
- Gamepads via the existing `PlugDeviceEvent` hotplug flow.
- Window-close → fire `StopLobbyEvent` for the owned lobby.
- Dynamic resize / display modes.
- Latency tuning: fullscreen / direct scanout (`kmssink` / tearing-control).
- On-demand launch: `api/v1/host-display/start` endpoint beside `endpoint_LobbyCreate`.

---

## Running it (current, Phases 1–2)

Build + run via [docker/docker-compose.dev.yml](../../../docker/docker-compose.dev.yml):

```bash
DOCKER_BUILDKIT=1 docker build -f docker/wolf.Dockerfile --target runner -t wolf:dev .
docker compose -f docker/docker-compose.dev.yml up -d --force-recreate
```

Env flags (set in the compose):
- `WOLF_HOST_DISPLAY_ENABLED=true`
- `WOLF_HOST_DISPLAY_APP_ID=<id>` — must be an app in the Moonlight profile. For a
  visual test use **Wolf UI** (renders); **Test ball** draws nothing.
- `WOLF_HOST_DISPLAY_{PROFILE_ID,WIDTH,HEIGHT,REFRESH_RATE}` — optional.
- `WOLF_HOST_DISPLAY_PIPELINE` — override the consumer pipeline string for live
  tuning without a rebuild (`{lobby_id}` is substituted).

Deployment notes for Phase 2 (host display access) and the **Intel-vs-NVIDIA**
render-node gotcha are in the compose comments and the notes below.

---

## Notes & follow-ups

These are private working notes (outside the repo, under the Claude project memory
dir `~/.claude/projects/-home-jackh-Documents-Git-Projects-wolf/memory/`):

- **host-display-phase2.md** — Phase 2 findings: why `vapostproc` is needed, that
  interpipe is process-local (don't debug with `gst-launch`), the NVIDIA DMABuf
  panic, and the Phase-2 deployment (socket mount + GL env).
- **wolf-nvidia-render-routing.md** — TODO the user wants to revisit: run
  host-display on the NVIDIA GPU instead of the Intel iGPU (goal: single GPU).
- **wolf-build-env.md** — building Wolf via Docker/BuildKit; bare-metal cmake
  configure fails on missing deps; verify the binary, not just the exit code.
