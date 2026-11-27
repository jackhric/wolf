#pragma once

#include "diode_client.hpp"

#include <SDL.h>

namespace wolf::local_client {

/**
 * SDL2 + EGL/GLES2 window that imports a received NV12 DMABuf as a
 * GL_TEXTURE_EXTERNAL_OES (zero-copy) and draws it fullscreen.
 *
 * Modeled on LookingGlass's texture_dmabuf.c: a small fd-keyed cache of
 * EGLImages (re-import only when a new fd appears), and a GL fence per frame so
 * we ack only once the GPU has consumed the buffer.
 */
class Renderer {
public:
  Renderer();
  ~Renderer();

  Renderer(const Renderer &) = delete;
  Renderer &operator=(const Renderer &) = delete;

  /** Create the window + EGL/GLES context and the draw program. */
  bool init(int width, int height);

  /**
   * Import (or reuse) the frame's DMABuf and draw it. Owns the frame's fds: on a
   * cache hit it closes the just-received duplicate; on a miss it keeps them for
   * the cached EGLImage. After the draw, waits the GL fence so the caller may ack.
   * Returns false on a GL/EGL error.
   */
  bool draw(ReceivedFrame &frame);

  /** Pump SDL events; returns false if the user asked to quit. */
  bool pump_events();

private:
  struct Impl;
  Impl *impl_ = nullptr;
};

} // namespace wolf::local_client
