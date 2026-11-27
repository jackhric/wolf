#include "diode_client.hpp"

#include <cerrno>
#include <cstring>
#include <iostream>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

namespace wolf::local_client {

namespace {

int connect_unix(const std::string &path) {
  int fd = ::socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
  if (fd < 0) {
    std::cerr << "[diode] socket() failed: " << std::strerror(errno) << "\n";
    return -1;
  }

  sockaddr_un addr{};
  addr.sun_family = AF_UNIX;
  if (path.size() >= sizeof(addr.sun_path)) {
    std::cerr << "[diode] socket path too long: " << path << "\n";
    ::close(fd);
    return -1;
  }
  std::strncpy(addr.sun_path, path.c_str(), sizeof(addr.sun_path) - 1);

  if (::connect(fd, reinterpret_cast<sockaddr *>(&addr), sizeof(addr)) < 0) {
    std::cerr << "[diode] connect(" << path << ") failed: " << std::strerror(errno) << "\n";
    ::close(fd);
    return -1;
  }
  return fd;
}

} // namespace

DiodeClient::DiodeClient(std::string video_socket_path, std::string input_socket_path)
    : video_socket_path_(std::move(video_socket_path)), input_socket_path_(std::move(input_socket_path)) {}

DiodeClient::~DiodeClient() {
  if (video_fd_ >= 0)
    ::close(video_fd_);
  if (input_fd_ >= 0)
    ::close(input_fd_);
}

bool DiodeClient::connect() {
  video_fd_ = connect_unix(video_socket_path_);
  if (video_fd_ < 0)
    return false;

  input_fd_ = connect_unix(input_socket_path_);
  if (input_fd_ < 0) {
    ::close(video_fd_);
    video_fd_ = -1;
    return false;
  }
  return true;
}

bool DiodeClient::recv_frame(ReceivedFrame &out) {
  out = ReceivedFrame{};

  iovec iov{};
  iov.iov_base = &out.desc;
  iov.iov_len = sizeof(out.desc);

  char cmsgbuf[CMSG_SPACE(sizeof(int) * proto::MAX_PLANES)];
  msghdr msg{};
  msg.msg_iov = &iov;
  msg.msg_iovlen = 1;
  msg.msg_control = cmsgbuf;
  msg.msg_controllen = sizeof(cmsgbuf);

  ssize_t n = ::recvmsg(video_fd_, &msg, MSG_CMSG_CLOEXEC);
  if (n <= 0) {
    if (n < 0)
      std::cerr << "[diode] recvmsg failed: " << std::strerror(errno) << "\n";
    return false; // peer closed or error
  }
  if (n != sizeof(out.desc) || out.desc.magic != proto::MAGIC) {
    std::cerr << "[diode] short/garbled frame header (" << n << " bytes)\n";
    return false;
  }
  if (msg.msg_flags & MSG_CTRUNC) {
    std::cerr << "[diode] ancillary data truncated (fds lost)\n";
    return false;
  }

  for (cmsghdr *cmsg = CMSG_FIRSTHDR(&msg); cmsg; cmsg = CMSG_NXTHDR(&msg, cmsg)) {
    if (cmsg->cmsg_level == SOL_SOCKET && cmsg->cmsg_type == SCM_RIGHTS) {
      int count = (cmsg->cmsg_len - CMSG_LEN(0)) / sizeof(int);
      if (count > proto::MAX_PLANES)
        count = proto::MAX_PLANES;
      std::memcpy(out.fds, CMSG_DATA(cmsg), sizeof(int) * count);
      out.n_fds = count;
    }
  }
  if (out.n_fds == 0) {
    std::cerr << "[diode] frame carried no fds\n";
    return false;
  }
  return true;
}

bool DiodeClient::send_ack(uint32_t seq) {
  proto::AckMsg ack{};
  ack.seq = seq;
  ssize_t n = ::send(video_fd_, &ack, sizeof(ack), MSG_NOSIGNAL);
  return n == sizeof(ack);
}

} // namespace wolf::local_client
