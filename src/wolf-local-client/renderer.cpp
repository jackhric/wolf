#include "renderer.hpp"

#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GLES2/gl2.h>
#include <GLES2/gl2ext.h>
#include <GLES3/gl3.h> // glFenceSync / glClientWaitSync (GLES3, backward-compatible)
#include <array>
#include <cstdio>
#include <cstring>
#include <unistd.h>
#include <vector>

namespace wolf::local_client {

namespace {

// EGL 1.5 core entry points (EGLAttrib-based; the KHR variants take EGLint and
// would mis-pack our 64-bit modifier attribs).
PFNEGLCREATEIMAGEPROC eglCreateImage_ = nullptr;
PFNEGLDESTROYIMAGEPROC eglDestroyImage_ = nullptr;
PFNGLEGLIMAGETARGETTEXTURE2DOESPROC glEGLImageTargetTexture2DOES_ = nullptr;

bool has_ext(const char *exts, const char *needle) {
  return exts && std::strstr(exts, needle) != nullptr;
}

// Fullscreen-quad shaders. The NV12 DMABuf imports as an external texture; the
// driver samples it as RGB (YUV->RGB conversion happens in the sampler).
const char *VERT = R"(
attribute vec2 pos;
varying vec2 uv;
void main() {
  uv = vec2((pos.x + 1.0) * 0.5, (1.0 - pos.y) * 0.5);
  gl_Position = vec4(pos, 0.0, 1.0);
}
)";

const char *FRAG = R"(
#extension GL_OES_EGL_image_external : require
precision mediump float;
varying vec2 uv;
uniform samplerExternalOES tex;
void main() { gl_FragColor = texture2D(tex, uv); }
)";

GLuint compile(GLenum type, const char *src) {
  GLuint s = glCreateShader(type);
  glShaderSource(s, 1, &src, nullptr);
  glCompileShader(s);
  GLint ok = 0;
  glGetShaderiv(s, GL_COMPILE_STATUS, &ok);
  if (!ok) {
    char log[512];
    glGetShaderInfoLog(s, sizeof(log), nullptr, log);
    std::fprintf(stderr, "[render] shader compile failed: %s\n", log);
    glDeleteShader(s);
    return 0;
  }
  return s;
}

} // namespace

struct Renderer::Impl {
  SDL_Window *window = nullptr;
  EGLDisplay dpy = EGL_NO_DISPLAY;
  EGLContext ctx = EGL_NO_CONTEXT;
  EGLSurface surf = EGL_NO_SURFACE;
  bool has_modifiers = false;

  GLuint program = 0;
  GLuint vbo = 0;
  GLint a_pos = -1;
  GLint u_tex = -1;

  // fd-keyed EGLImage cache (LookingGlass pattern). 2 slots covers GStreamer's
  // typical 2-buffer ping-pong; a new fd evicts the LRU slot.
  struct Slot {
    int fd = -1;          // owned: closed on eviction
    EGLImage image = EGL_NO_IMAGE;
    GLuint tex = 0;
  };
  std::array<Slot, 2> slots;
  int lru = 0;

  ~Impl() {
    for (auto &s : slots) {
      if (s.image != EGL_NO_IMAGE && eglDestroyImage_)
        eglDestroyImage_(dpy, s.image);
      if (s.tex)
        glDeleteTextures(1, &s.tex);
      if (s.fd >= 0)
        ::close(s.fd);
    }
    if (program)
      glDeleteProgram(program);
    if (ctx != EGL_NO_CONTEXT)
      eglDestroyContext(dpy, ctx);
    if (surf != EGL_NO_SURFACE)
      eglDestroySurface(dpy, surf);
    if (window)
      SDL_DestroyWindow(window);
  }
};

Renderer::Renderer() : impl_(new Impl()) {}
Renderer::~Renderer() {
  delete impl_;
}

bool Renderer::init(int width, int height) {
  // Prefer the Wayland backend: its EGL display is the GPU's GBM/Wayland one,
  // which can import tiled DMABuf modifiers. The X11/XWayland EGL display rejects
  // them (eglCreateImage -> EGL_BAD_PARAMETER). Honour an explicit override.
  if (!std::getenv("SDL_VIDEODRIVER") && std::getenv("WAYLAND_DISPLAY")) {
    SDL_SetHint(SDL_HINT_VIDEODRIVER, "wayland");
  }

  if (SDL_Init(SDL_INIT_VIDEO) != 0) {
    std::fprintf(stderr, "[render] SDL_Init failed: %s\n", SDL_GetError());
    return false;
  }
  std::fprintf(stderr, "[render] SDL video driver: %s\n", SDL_GetCurrentVideoDriver());

  // Request an EGL/GLES2 context (EGL is required for DMABuf import).
  SDL_GL_SetAttribute(SDL_GL_CONTEXT_PROFILE_MASK, SDL_GL_CONTEXT_PROFILE_ES);
  SDL_GL_SetAttribute(SDL_GL_CONTEXT_MAJOR_VERSION, 2);

  impl_->window = SDL_CreateWindow("Wolf (host display)", SDL_WINDOWPOS_CENTERED, SDL_WINDOWPOS_CENTERED, width, height,
                                   SDL_WINDOW_OPENGL | SDL_WINDOW_RESIZABLE);
  if (!impl_->window) {
    std::fprintf(stderr, "[render] SDL_CreateWindow failed: %s\n", SDL_GetError());
    return false;
  }

  // SDL owns the GL context creation; grab the EGL handles back for image import.
  SDL_GLContext glctx = SDL_GL_CreateContext(impl_->window);
  if (!glctx) {
    std::fprintf(stderr, "[render] SDL_GL_CreateContext failed: %s\n", SDL_GetError());
    return false;
  }
  impl_->dpy = eglGetCurrentDisplay();
  impl_->ctx = eglGetCurrentContext();
  impl_->surf = eglGetCurrentSurface(EGL_DRAW);
  if (impl_->dpy == EGL_NO_DISPLAY) {
    std::fprintf(stderr, "[render] no EGL display (is SDL on the EGL backend?)\n");
    return false;
  }

  const char *exts = eglQueryString(impl_->dpy, EGL_EXTENSIONS);
  if (!has_ext(exts, "EGL_EXT_image_dma_buf_import")) {
    std::fprintf(stderr, "[render] EGL_EXT_image_dma_buf_import not supported\n");
    return false;
  }
  impl_->has_modifiers = has_ext(exts, "EGL_EXT_image_dma_buf_import_modifiers");

  // Diagnostic: list the NV12 import modifiers this EGL display accepts.
  if (impl_->has_modifiers) {
    auto queryMods = (PFNEGLQUERYDMABUFMODIFIERSEXTPROC)eglGetProcAddress("eglQueryDmaBufModifiersEXT");
    if (queryMods) {
      const EGLint NV12 = 0x3231564e;
      EGLint count = 0;
      queryMods(impl_->dpy, NV12, 0, nullptr, nullptr, &count);
      std::vector<EGLuint64KHR> mods(count);
      std::vector<EGLBoolean> ext_only(count);
      if (count > 0)
        queryMods(impl_->dpy, NV12, count, mods.data(), ext_only.data(), &count);
      std::fprintf(stderr, "[render] EGL NV12 import modifiers (%d):", count);
      for (int i = 0; i < count; i++)
        std::fprintf(stderr, " 0x%016lx%s", (unsigned long)mods[i], ext_only[i] ? "(ext)" : "");
      std::fprintf(stderr, "\n");
    }
  }

  eglCreateImage_ = (PFNEGLCREATEIMAGEPROC)eglGetProcAddress("eglCreateImage");
  eglDestroyImage_ = (PFNEGLDESTROYIMAGEPROC)eglGetProcAddress("eglDestroyImage");
  glEGLImageTargetTexture2DOES_ =
      (PFNGLEGLIMAGETARGETTEXTURE2DOESPROC)eglGetProcAddress("glEGLImageTargetTexture2DOES");
  if (!eglCreateImage_ || !eglDestroyImage_ || !glEGLImageTargetTexture2DOES_) {
    std::fprintf(stderr, "[render] missing EGL/GLES image entry points\n");
    return false;
  }

  GLuint vs = compile(GL_VERTEX_SHADER, VERT);
  GLuint fs = compile(GL_FRAGMENT_SHADER, FRAG);
  if (!vs || !fs)
    return false;
  impl_->program = glCreateProgram();
  glAttachShader(impl_->program, vs);
  glAttachShader(impl_->program, fs);
  glLinkProgram(impl_->program);
  glDeleteShader(vs);
  glDeleteShader(fs);
  GLint ok = 0;
  glGetProgramiv(impl_->program, GL_LINK_STATUS, &ok);
  if (!ok) {
    std::fprintf(stderr, "[render] program link failed\n");
    return false;
  }
  impl_->a_pos = glGetAttribLocation(impl_->program, "pos");
  impl_->u_tex = glGetUniformLocation(impl_->program, "tex");

  static const float quad[] = {-1, -1, 1, -1, -1, 1, 1, 1};
  glGenBuffers(1, &impl_->vbo);
  glBindBuffer(GL_ARRAY_BUFFER, impl_->vbo);
  glBufferData(GL_ARRAY_BUFFER, sizeof(quad), quad, GL_STATIC_DRAW);

  SDL_GL_SetSwapInterval(1);
  return true;
}

bool Renderer::draw(ReceivedFrame &frame) {
  auto &d = frame.desc;

  // Reuse the cache slot for this fd, or import into the LRU slot.
  Impl::Slot *slot = nullptr;
  for (auto &s : impl_->slots) {
    if (s.fd >= 0 && s.fd == frame.fds[0]) {
      slot = &s;
      break;
    }
  }

  if (slot) {
    // Cache hit: the kernel gave us a fresh dup of the same buffer; close it.
    for (int i = 0; i < frame.n_fds; i++)
      if (frame.fds[i] >= 0)
        ::close(frame.fds[i]);
  } else {
    slot = &impl_->slots[impl_->lru];
    impl_->lru = (impl_->lru + 1) % impl_->slots.size();
    if (slot->image != EGL_NO_IMAGE)
      eglDestroyImage_(impl_->dpy, slot->image);
    if (slot->tex)
      glDeleteTextures(1, &slot->tex);
    if (slot->fd >= 0)
      ::close(slot->fd);

    slot->fd = frame.fds[0];

    // Build the import attribs. NV12 = 2 planes; both reference the same fd at
    // their respective offsets (the single-fd case measured in Stage 1).
    std::array<EGLAttrib, 64> a{};
    int n = 0;
    auto push = [&](EGLAttrib k, EGLAttrib v) {
      a[n++] = k;
      a[n++] = v;
    };
    push(EGL_WIDTH, d.width);
    push(EGL_HEIGHT, d.height);
    push(EGL_LINUX_DRM_FOURCC_EXT, d.drm_fourcc);

    const EGLAttrib plane_fd[] = {EGL_DMA_BUF_PLANE0_FD_EXT, EGL_DMA_BUF_PLANE1_FD_EXT, EGL_DMA_BUF_PLANE2_FD_EXT};
    const EGLAttrib plane_off[] = {EGL_DMA_BUF_PLANE0_OFFSET_EXT, EGL_DMA_BUF_PLANE1_OFFSET_EXT,
                                   EGL_DMA_BUF_PLANE2_OFFSET_EXT};
    const EGLAttrib plane_pitch[] = {EGL_DMA_BUF_PLANE0_PITCH_EXT, EGL_DMA_BUF_PLANE1_PITCH_EXT,
                                     EGL_DMA_BUF_PLANE2_PITCH_EXT};
    const EGLAttrib plane_mod_lo[] = {EGL_DMA_BUF_PLANE0_MODIFIER_LO_EXT, EGL_DMA_BUF_PLANE1_MODIFIER_LO_EXT,
                                      EGL_DMA_BUF_PLANE2_MODIFIER_LO_EXT};
    const EGLAttrib plane_mod_hi[] = {EGL_DMA_BUF_PLANE0_MODIFIER_HI_EXT, EGL_DMA_BUF_PLANE1_MODIFIER_HI_EXT,
                                      EGL_DMA_BUF_PLANE2_MODIFIER_HI_EXT};

    for (uint32_t p = 0; p < d.n_planes && p < 3; p++) {
      int fd = frame.fds[d.fd_index[p] < frame.n_fds ? d.fd_index[p] : 0];
      push(plane_fd[p], fd);
      push(plane_off[p], d.offset[p]);
      push(plane_pitch[p], d.stride[p]);
      if (impl_->has_modifiers && d.modifier != 0) {
        push(plane_mod_lo[p], d.modifier & 0xffffffff);
        push(plane_mod_hi[p], (d.modifier >> 32) & 0xffffffff);
      }
    }
    a[n++] = EGL_NONE;

    slot->image =
        eglCreateImage_(impl_->dpy, EGL_NO_CONTEXT, EGL_LINUX_DMA_BUF_EXT, (EGLClientBuffer) nullptr, a.data());
    if (slot->image == EGL_NO_IMAGE) {
      std::fprintf(stderr,
                   "[render] eglCreateImage failed: 0x%x (fourcc=0x%08x mod=0x%016lx planes=%u has_mod=%d "
                   "p0[off=%u pitch=%u] p1[off=%u pitch=%u])\n",
                   eglGetError(), d.drm_fourcc, (unsigned long)d.modifier, d.n_planes, impl_->has_modifiers,
                   d.offset[0], d.stride[0], d.n_planes > 1 ? d.offset[1] : 0, d.n_planes > 1 ? d.stride[1] : 0);
      slot->fd = -1; // we still own frame.fds[0]; close below
      for (int i = 0; i < frame.n_fds; i++)
        if (frame.fds[i] >= 0)
          ::close(frame.fds[i]);
      return false;
    }
    // Extra-plane fds (if any beyond fd[0]) are duplicates of the same buffer in
    // the single-fd case; close them, keep only fd[0] in the slot.
    for (int i = 1; i < frame.n_fds; i++)
      if (frame.fds[i] >= 0)
        ::close(frame.fds[i]);

    glGenTextures(1, &slot->tex);
    glBindTexture(GL_TEXTURE_EXTERNAL_OES, slot->tex);
    glTexParameteri(GL_TEXTURE_EXTERNAL_OES, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_EXTERNAL_OES, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_EXTERNAL_OES, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_EXTERNAL_OES, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    glEGLImageTargetTexture2DOES_(GL_TEXTURE_EXTERNAL_OES, slot->image);
  }

  int win_w = 0, win_h = 0;
  SDL_GL_GetDrawableSize(impl_->window, &win_w, &win_h);
  glViewport(0, 0, win_w, win_h);
  glClear(GL_COLOR_BUFFER_BIT);

  glUseProgram(impl_->program);
  glBindBuffer(GL_ARRAY_BUFFER, impl_->vbo);
  glEnableVertexAttribArray(impl_->a_pos);
  glVertexAttribPointer(impl_->a_pos, 2, GL_FLOAT, GL_FALSE, 0, nullptr);
  glActiveTexture(GL_TEXTURE0);
  glBindTexture(GL_TEXTURE_EXTERNAL_OES, slot->tex);
  glUniform1i(impl_->u_tex, 0);
  glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);

  SDL_GL_SwapWindow(impl_->window);

  // Fence: ensure the GPU consumed the buffer before we let Wolf recycle it.
  GLsync sync = glFenceSync(GL_SYNC_GPU_COMMANDS_COMPLETE, 0);
  if (sync) {
    glClientWaitSync(sync, GL_SYNC_FLUSH_COMMANDS_BIT, 50 * 1000 * 1000); // 50ms
    glDeleteSync(sync);
  } else {
    glFinish(); // fallback if fences are unavailable
  }
  return true;
}

bool Renderer::pump_events() {
  SDL_Event e;
  while (SDL_PollEvent(&e)) {
    if (e.type == SDL_QUIT)
      return false;
    if (e.type == SDL_KEYDOWN && e.key.keysym.sym == SDLK_ESCAPE)
      return false;
  }
  return true;
}

} // namespace wolf::local_client
