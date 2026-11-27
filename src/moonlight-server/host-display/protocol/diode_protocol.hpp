#pragma once

#include <cstdint>

/**
 * Wire protocol for the host-display "diode": pixels flow OUT of Wolf to the
 * local client (video socket); only typed, validated input flows back IN (input
 * socket). Shared verbatim between the Wolf daemon and wolf-local-client — keep
 * it dependency-free (POD only, fixed-width types, no padding surprises) so both
 * sides agree on the byte layout.
 *
 * Versioned: a client whose PROTOCOL_VERSION differs is rejected at connect.
 */
namespace wolf::host_display::protocol {

inline constexpr uint32_t PROTOCOL_VERSION = 1;

inline constexpr uint32_t MAGIC = 0x57'4C'46'44; // "WLFD"

inline constexpr int MAX_PLANES = 4;

/**
 * Sent on the video socket once per frame, immediately preceding (same sendmsg)
 * the SCM_RIGHTS ancillary payload carrying `n_fds` DMABuf file descriptors.
 * Plane i is backed by fd `fd_index[i]` at byte `offset[i]`, row pitch `stride[i]`.
 */
struct FrameDescriptor {
  uint32_t magic = MAGIC;
  uint32_t seq = 0;       // monotonically increasing; echoed back in AckMsg
  uint32_t width = 0;
  uint32_t height = 0;
  uint32_t drm_fourcc = 0; // e.g. DRM_FORMAT_NV12
  uint64_t modifier = 0;   // DRM format modifier (0 / LINEAR if none)
  uint32_t n_planes = 0;
  uint32_t n_fds = 0;      // number of fds in the ancillary payload (<= n_planes)
  uint32_t offset[MAX_PLANES] = {};
  uint32_t stride[MAX_PLANES] = {};
  uint32_t fd_index[MAX_PLANES] = {}; // which ancillary fd backs plane i
};

/** Sent on the video socket (client -> Wolf) once the client's GL fence for
 * `seq` is satisfied, i.e. the buffer is safe for Wolf to recycle. */
struct AckMsg {
  uint32_t magic = MAGIC;
  uint32_t seq = 0;
};

enum class InputType : uint32_t {
  mouse_move_abs = 1, // x,y in client window; win_w/win_h give the window size
  mouse_button = 2,   // button=evdev code, value=1 press / 0 release
  mouse_scroll = 3,   // value=high-res distance (vertical); x!=0 => horizontal
  key = 4,            // scancode=SDL scancode, value=1 press / 0 release
  touch_down = 5,
  touch_motion = 6,
  touch_up = 7,
};

/** Sent on the input socket (client -> Wolf). Every field is validated server
 * side (bounds, enum range, rate limit) before it touches a Wayland device. */
struct InputMsg {
  uint32_t magic = MAGIC;
  uint32_t version = PROTOCOL_VERSION;
  uint32_t type = 0; // InputType
  int32_t x = 0;
  int32_t y = 0;
  int32_t win_w = 0;
  int32_t win_h = 0;
  uint32_t button = 0;
  uint32_t keycode = 0;
  uint32_t scancode = 0;
  int32_t value = 0;
  uint32_t touch_id = 0;
  uint64_t timestamp = 0;
};

} // namespace wolf::host_display::protocol
