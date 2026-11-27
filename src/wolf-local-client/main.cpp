/**
 * wolf-local-client — the host-side half of the host-display "diode".
 *
 * Runs bare-metal on the host (outside any container). Connects to two AF_UNIX
 * sockets the Wolf daemon exposes: the video socket (frames in via SCM_RIGHTS,
 * acks out) and the input socket (typed input out, Stage 3). See
 * src/moonlight-server/host-display/ for the Wolf side and the shared protocol.
 *
 * Stage 2: receive NV12 DMABuf frames, import them zero-copy via EGL, and draw
 * them in an SDL window; ack each frame after the GPU has consumed it.
 */

#include "diode_client.hpp"
#include "renderer.hpp"

#include <cstdlib>
#include <filesystem>
#include <iostream>
#include <string>

namespace {

const char *env_or(const char *key, const char *def) {
  const char *v = std::getenv(key);
  return (v && *v) ? v : def;
}

std::string default_socket(const char *name) {
  const char *dir = std::getenv("XDG_RUNTIME_DIR");
  std::filesystem::path base = (dir && *dir) ? dir : "/tmp/sockets";
  return (base / name).string();
}

} // namespace

int main(int argc, char *argv[]) {
  std::string video_sock = env_or("WOLF_DIODE_VIDEO_SOCKET", default_socket("wolf-diode-video.sock").c_str());
  std::string input_sock = env_or("WOLF_DIODE_INPUT_SOCKET", default_socket("wolf-diode-input.sock").c_str());

  for (int i = 1; i < argc; i++) {
    std::string arg = argv[i];
    if ((arg == "--video-socket" || arg == "--video") && i + 1 < argc) {
      video_sock = argv[++i];
    } else if ((arg == "--input-socket" || arg == "--input") && i + 1 < argc) {
      input_sock = argv[++i];
    } else if (arg == "-h" || arg == "--help") {
      std::cout << "Usage: wolf-local-client [--video-socket PATH] [--input-socket PATH]\n"
                << "  env: WOLF_DIODE_VIDEO_SOCKET, WOLF_DIODE_INPUT_SOCKET\n";
      return 0;
    }
  }

  std::cout << "[wolf-local-client] video socket: " << video_sock << "\n"
            << "[wolf-local-client] input socket: " << input_sock << "\n";

  wolf::local_client::DiodeClient client(video_sock, input_sock);
  if (!client.connect()) {
    std::cerr << "[wolf-local-client] failed to connect to Wolf diode sockets\n";
    return 1;
  }
  std::cout << "[wolf-local-client] connected to both sockets\n";

  wolf::local_client::Renderer renderer;
  bool renderer_ready = false;
  uint64_t frames = 0;

  wolf::local_client::ReceivedFrame frame;
  while (client.recv_frame(frame)) {
    if (!renderer_ready) {
      if (!renderer.init(frame.desc.width, frame.desc.height)) {
        std::cerr << "[wolf-local-client] renderer init failed\n";
        return 1;
      }
      renderer_ready = true;
      std::cout << "[wolf-local-client] rendering " << frame.desc.width << "x" << frame.desc.height << "\n";
    }

    if (!renderer.draw(frame)) {
      std::cerr << "[wolf-local-client] draw failed\n";
      break;
    }
    client.send_ack(frame.desc.seq);

    if (!renderer.pump_events()) {
      std::cout << "[wolf-local-client] window closed\n";
      break;
    }
    if (++frames % 120 == 0)
      std::cout << "[wolf-local-client] " << frames << " frames\n";
  }

  std::cout << "[wolf-local-client] disconnected after " << frames << " frames\n";
  return 0;
}
