#pragma once

#include <diode_protocol.hpp>
#include <string>

namespace wolf::local_client {

namespace proto = wolf::host_display::protocol;

/** A received frame: the wire descriptor + the DMABuf fd(s) the kernel dup'd to
 * us. The client owns these fds and must close them (the renderer's fd-keyed
 * cache closes them on slot eviction). */
struct ReceivedFrame {
  proto::FrameDescriptor desc;
  int fds[proto::MAX_PLANES] = {-1, -1, -1, -1};
  int n_fds = 0;
};

/**
 * Owns the two client-side AF_UNIX connections to the Wolf daemon.
 *  - video: blocking recvmsg of FrameDescriptor + DMABuf fds (SCM_RIGHTS); acks out
 *  - input: typed input out (Stage 3)
 */
class DiodeClient {
public:
  DiodeClient(std::string video_socket_path, std::string input_socket_path);
  ~DiodeClient();

  DiodeClient(const DiodeClient &) = delete;
  DiodeClient &operator=(const DiodeClient &) = delete;

  bool connect();

  /** Block until the next frame arrives. Returns false on disconnect/error. */
  bool recv_frame(ReceivedFrame &out);

  /** Tell Wolf that `seq` is done (buffer safe to recycle). */
  bool send_ack(uint32_t seq);

  int video_fd() const { return video_fd_; }
  int input_fd() const { return input_fd_; }

private:
  std::string video_socket_path_;
  std::string input_socket_path_;
  int video_fd_ = -1;
  int input_fd_ = -1;
};

} // namespace wolf::local_client
