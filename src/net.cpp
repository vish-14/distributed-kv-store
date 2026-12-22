#include "net.h"

#include <arpa/inet.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/socket.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cstring>
#include <memory>
#include <stdexcept>

#include "resp.h"

int64_t wallMs() {
  using namespace std::chrono;
  return duration_cast<milliseconds>(system_clock::now().time_since_epoch()).count();
}

int64_t monotonicMs() {
  using namespace std::chrono;
  return duration_cast<milliseconds>(steady_clock::now().time_since_epoch()).count();
}

namespace {

std::unique_ptr<addrinfo, void (*)(addrinfo*)> resolve(const std::string& host, int port) {
  addrinfo hints{};
  hints.ai_family = AF_INET;
  hints.ai_socktype = SOCK_STREAM;
  addrinfo* res = nullptr;
  int rc = ::getaddrinfo(host.c_str(), std::to_string(port).c_str(), &hints, &res);
  if (rc != 0) throw std::runtime_error("cannot resolve " + host + ": " + ::gai_strerror(rc));
  return {res, &::freeaddrinfo};
}

[[noreturn]] void failWith(int fd, const std::string& what) {
  std::string why = std::strerror(errno);
  if (fd >= 0) ::close(fd);
  throw std::runtime_error(what + ": " + why);
}

}  // namespace

int listenTcp(const std::string& host, int port) {
  auto addr = resolve(host, port);
  int fd = ::socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
  if (fd < 0) failWith(fd, "socket");
  int on = 1;
  ::setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &on, sizeof on);
  if (::bind(fd, addr->ai_addr, addr->ai_addrlen) != 0 || ::listen(fd, 511) != 0) {
    failWith(fd, "listen on " + host + ":" + std::to_string(port));
  }
  return fd;
}

int connectTcp(const std::string& host, int port) {
  auto addr = resolve(host, port);
  int fd = ::socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
  if (fd < 0) failWith(fd, "socket");
  int on = 1;
  ::setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &on, sizeof on);
  if (::connect(fd, addr->ai_addr, addr->ai_addrlen) != 0 && errno != EINPROGRESS) {
    failWith(fd, "connect to " + host + ":" + std::to_string(port));
  }
  return fd;
}

bool connectSucceeded(int fd) {
  int err = 0;
  socklen_t len = sizeof err;
  return ::getsockopt(fd, SOL_SOCKET, SO_ERROR, &err, &len) == 0 && err == 0;
}

bool splitHostPort(const std::string& s, std::string& host, int& port) {
  size_t colon = s.rfind(':');
  int64_t p;
  if (colon == std::string::npos || colon == 0 || !parseInt(s.substr(colon + 1), p)) return false;
  if (p < 1 || p > 65535) return false;
  host = s.substr(0, colon);
  port = static_cast<int>(p);
  return true;
}

IoResult readSome(int fd, char* buf, size_t cap, size_t& n) {
  while (true) {
    ssize_t r = ::read(fd, buf, cap);
    if (r > 0) {
      n = static_cast<size_t>(r);
      return IoResult::Ok;
    }
    if (r < 0 && errno == EINTR) continue;
    if (r < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) return IoResult::WouldBlock;
    return IoResult::Closed;
  }
}

IoResult OutBuffer::send(int fd) {
  constexpr size_t kMaxPerCall = 1024 * 1024;
  size_t budget = kMaxPerCall;
  while (pending() > 0 && budget > 0) {
    // MSG_NOSIGNAL: a closed peer must give an error, not kill us with SIGPIPE.
    ssize_t n = ::send(fd, data.data() + sent_, std::min(pending(), budget), MSG_NOSIGNAL);
    if (n < 0 && errno == EINTR) continue;
    if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) break;
    if (n <= 0) return IoResult::Closed;
    sent_ += static_cast<size_t>(n);
    budget -= static_cast<size_t>(n);
  }
  if (pending() == 0) {
    clear();
    return IoResult::Ok;
  }
  // Dropping the sent half only once it is the bigger half keeps the total
  // memmove cost proportional to the bytes sent.
  if (sent_ > data.size() / 2) {
    data.erase(0, sent_);
    sent_ = 0;
  }
  return IoResult::WouldBlock;
}
