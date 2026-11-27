#pragma once

#include <boost/asio.hpp>
#include <host-display/protocol/diode_protocol.hpp>
#include <memory>
#include <string>

namespace wolf::host_display {

/**
 * Wolf-side listener for the host-display diode. Owns two AF_UNIX sockets:
 *   - video: frames out (FrameDescriptor + DMABuf fds via SCM_RIGHTS), acks in
 *   - input: typed input in (validated before injection)
 *
 * Wolf is the listener (the lobby outlives clients; reconnects are cheap). The
 * server runs its own io_context on a dedicated thread.
 *
 * Stage 0: accept connections on both sockets and log. The frame send path,
 * ack handling, and input routing arrive in later stages.
 */
class DiodeServer {
public:
  DiodeServer(std::string video_socket_path, std::string input_socket_path);
  ~DiodeServer();

  DiodeServer(const DiodeServer &) = delete;
  DiodeServer &operator=(const DiodeServer &) = delete;

  /** Bind both sockets and start the io_context thread. */
  void start();
  /** Stop accepting, close connections, unlink the socket files. */
  void stop();

  /**
   * Offer a frame to the connected video client: sends the descriptor + DMABuf
   * fds (SCM_RIGHTS) and pins `keepalive` (the GstSample) in the in-flight set
   * until the client acks this seq. Thread-safe; called from the GStreamer
   * thread. No-op if no client is connected or the in-flight budget is full
   * (oldest pin dropped — the shared producer is never back-pressured).
   */
  void send_frame(const protocol::FrameDescriptor &desc, const int *fds, int n_fds, std::shared_ptr<void> keepalive);

private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
};

} // namespace wolf::host_display
