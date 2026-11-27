#include <host-display/diode_server.hpp>

#include <array>
#include <boost/asio.hpp>
#include <cstring>
#include <filesystem>
#include <helpers/logger.hpp>
#include <map>
#include <mutex>
#include <sys/socket.h>
#include <sys/stat.h>
#include <thread>
#include <unistd.h>
#include <vector>

namespace wolf::host_display {

using boost::asio::local::stream_protocol;

namespace {

/** One AF_UNIX listening endpoint + its (single) accepted connection. */
struct Listener {
  std::string path;
  const char *label;
  stream_protocol::acceptor acceptor;
  std::shared_ptr<stream_protocol::socket> conn; // newest client wins

  Listener(boost::asio::io_context &io, std::string p, const char *l)
      : path(std::move(p)), label(l), acceptor(io, stream_protocol::endpoint(path)) {}
};

} // namespace

struct DiodeServer::Impl {
  std::string video_path;
  std::string input_path;
  boost::asio::io_context io;
  std::shared_ptr<Listener> video;
  std::shared_ptr<Listener> input;
  std::thread thread;
  std::unique_ptr<boost::asio::executor_work_guard<boost::asio::io_context::executor_type>> work;

  // In-flight frames pinned until the client acks their seq. Touched from the
  // GStreamer thread (insert, in send_frame) and the io thread (erase, on ack).
  std::mutex inflight_mtx;
  std::map<uint32_t, std::shared_ptr<void>> inflight;
  static constexpr size_t MAX_INFLIGHT = 3;

  protocol::AckMsg ack_buf{};

  Impl(std::string v, std::string i) : video_path(std::move(v)), input_path(std::move(i)) {}

  void accept_video();
  void accept_input();
  void read_ack();
};

void DiodeServer::Impl::accept_video() {
  auto sock = std::make_shared<stream_protocol::socket>(io);
  video->acceptor.async_accept(*sock, [this, sock](const boost::system::error_code &ec) {
    if (ec) {
      if (ec != boost::asio::error::operation_aborted)
        logs::log(logs::warning, "[HOST_DISPLAY] diode video accept error: {}", ec.message());
      return;
    }
    logs::log(logs::info, "[HOST_DISPLAY] diode video client connected");
    video->conn = sock;
    {
      std::lock_guard lk(inflight_mtx); // a fresh client has acked nothing
      inflight.clear();
    }
    read_ack();
    accept_video(); // a later client replaces this one
  });
}

void DiodeServer::Impl::read_ack() {
  auto sock = video->conn;
  if (!sock)
    return;
  boost::asio::async_read(
      *sock, boost::asio::buffer(&ack_buf, sizeof(ack_buf)),
      [this, sock](const boost::system::error_code &ec, std::size_t) {
        if (ec) {
          if (sock == video->conn)
            video->conn.reset();
          return;
        }
        if (ack_buf.magic == protocol::MAGIC) {
          std::lock_guard lk(inflight_mtx);
          // Erase everything up to and including the acked seq.
          inflight.erase(inflight.begin(), inflight.upper_bound(ack_buf.seq));
        }
        read_ack();
      });
}

void DiodeServer::Impl::accept_input() {
  auto sock = std::make_shared<stream_protocol::socket>(io);
  input->acceptor.async_accept(*sock, [this, sock](const boost::system::error_code &ec) {
    if (ec) {
      if (ec != boost::asio::error::operation_aborted)
        logs::log(logs::warning, "[HOST_DISPLAY] diode input accept error: {}", ec.message());
      return;
    }
    logs::log(logs::info, "[HOST_DISPLAY] diode input client connected");
    input->conn = sock;
    // Stage 3 starts reading InputMsg here.
    accept_input();
  });
}

DiodeServer::DiodeServer(std::string video_socket_path, std::string input_socket_path)
    : impl_(std::make_unique<Impl>(std::move(video_socket_path), std::move(input_socket_path))) {}

DiodeServer::~DiodeServer() {
  stop();
}

void DiodeServer::start() {
  ::unlink(impl_->video_path.c_str());
  ::unlink(impl_->input_path.c_str());

  impl_->video = std::make_shared<Listener>(impl_->io, impl_->video_path, "video");
  impl_->input = std::make_shared<Listener>(impl_->io, impl_->input_path, "input");

  // Wolf runs as root in-container; the bare-metal client runs as the host user.
  // Make the sockets world-connectable — access is already gated by the
  // bind-mounted dir, and the diode (validated typed-input-in) is the real
  // security boundary, not socket file perms.
  ::chmod(impl_->video_path.c_str(), 0666);
  ::chmod(impl_->input_path.c_str(), 0666);
  logs::log(logs::info, "[HOST_DISPLAY] diode listening: video={} input={}", impl_->video_path, impl_->input_path);

  impl_->accept_video();
  impl_->accept_input();

  impl_->work = std::make_unique<boost::asio::executor_work_guard<boost::asio::io_context::executor_type>>(
      impl_->io.get_executor());
  impl_->thread = std::thread([this]() { impl_->io.run(); });
}

void DiodeServer::stop() {
  if (!impl_ || !impl_->thread.joinable())
    return;

  boost::asio::post(impl_->io, [this]() {
    if (impl_->video) {
      impl_->video->acceptor.close();
      impl_->video->conn.reset();
    }
    if (impl_->input) {
      impl_->input->acceptor.close();
      impl_->input->conn.reset();
    }
    impl_->video.reset();
    impl_->input.reset();
  });
  impl_->work.reset();
  impl_->thread.join();

  {
    std::lock_guard lk(impl_->inflight_mtx);
    impl_->inflight.clear();
  }

  ::unlink(impl_->video_path.c_str());
  ::unlink(impl_->input_path.c_str());
  logs::log(logs::info, "[HOST_DISPLAY] diode stopped");
}

void DiodeServer::send_frame(const protocol::FrameDescriptor &desc,
                             const int *fds,
                             int n_fds,
                             std::shared_ptr<void> keepalive) {
  if (!impl_->video)
    return;

  // Copy the small descriptor + fds and pin the keepalive, then do the actual
  // sendmsg on the io thread so all socket access is single-threaded (no race
  // with accept/ack reassigning the connection).
  std::array<int, protocol::MAX_PLANES> fd_copy{};
  for (int i = 0; i < n_fds && i < protocol::MAX_PLANES; i++)
    fd_copy[i] = fds[i];

  boost::asio::post(impl_->io, [this, desc, fd_copy, n_fds, keepalive = std::move(keepalive)]() mutable {
    auto sock = impl_->video ? impl_->video->conn : nullptr;
    if (!sock)
      return; // no client; let the frame drop (keepalive released here)

    {
      std::lock_guard lk(impl_->inflight_mtx);
      if (impl_->inflight.size() >= Impl::MAX_INFLIGHT) {
        // Never back-pressure the shared producer: drop the oldest pin (the
        // client is behind; that buffer may glitch, producer keeps cadence).
        impl_->inflight.erase(impl_->inflight.begin());
      }
      impl_->inflight.emplace(desc.seq, std::move(keepalive));
    }

    // Descriptor (ordinary data) + fds (ancillary SCM_RIGHTS) in one sendmsg so
    // they stay paired. The kernel dup's the fds into the client's table; our
    // copies stay valid via the pinned GstSample until ack.
    protocol::FrameDescriptor desc_copy = desc;
    iovec iov{};
    iov.iov_base = &desc_copy;
    iov.iov_len = sizeof(desc_copy);

    char cmsgbuf[CMSG_SPACE(sizeof(int) * protocol::MAX_PLANES)];
    std::memset(cmsgbuf, 0, sizeof(cmsgbuf));

    msghdr msg{};
    msg.msg_iov = &iov;
    msg.msg_iovlen = 1;
    msg.msg_control = cmsgbuf;
    msg.msg_controllen = CMSG_SPACE(sizeof(int) * n_fds);

    cmsghdr *cmsg = CMSG_FIRSTHDR(&msg);
    cmsg->cmsg_level = SOL_SOCKET;
    cmsg->cmsg_type = SCM_RIGHTS;
    cmsg->cmsg_len = CMSG_LEN(sizeof(int) * n_fds);
    std::memcpy(CMSG_DATA(cmsg), fd_copy.data(), sizeof(int) * n_fds);

    ssize_t sent = ::sendmsg(sock->native_handle(), &msg, MSG_NOSIGNAL);
    if (sent != static_cast<ssize_t>(sizeof(desc_copy))) {
      std::lock_guard lk(impl_->inflight_mtx);
      impl_->inflight.erase(desc.seq);
    }
  });
}

} // namespace wolf::host_display
