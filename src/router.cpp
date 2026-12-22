#include "router.h"

#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/epoll.h>
#include <sys/socket.h>
#include <unistd.h>

#include <cerrno>
#include <cstdio>
#include <map>
#include <stdexcept>

#include "commands.h"

namespace {
constexpr size_t kPauseAbove = 1024 * 1024;  // unsent reply bytes per client
constexpr size_t kMaxSlots = 1024;           // unanswered commands per client
constexpr int64_t kNodeTimeoutMs = 5000;
}  // namespace

Router::Router(RouterConfig cfg) : ring_(cfg.vnodes) {
  for (const std::string& name : cfg.nodes) {
    Node n;
    n.name = name;
    if (!splitHostPort(name, n.host, n.port)) throw std::runtime_error("bad node: " + name);
    ring_.addNode(name);
    nodes_.push_back(std::move(n));
  }
  if (nodes_.empty()) throw std::runtime_error("--nodes is required");
  epoll_fd_ = ::epoll_create1(EPOLL_CLOEXEC);
  if (epoll_fd_ < 0) throw std::runtime_error("epoll_create1 failed");
  listen_fd_ = listenTcp(cfg.bind, cfg.port);
  uint32_t events = 0;
  watch(listen_fd_, events, EPOLLIN);
  for (Node& n : nodes_) connectNode(n);
  std::fprintf(stderr, "router ready on %s:%d, %zu nodes\n", cfg.bind.c_str(), cfg.port,
               nodes_.size());
}

Router::~Router() {
  for (auto& [fd, c] : clients_) ::close(fd);
  for (Node& n : nodes_) {
    if (n.fd >= 0) ::close(n.fd);
  }
  ::close(listen_fd_);
  ::close(epoll_fd_);
}

void Router::watch(int fd, uint32_t& current, uint32_t wanted) {
  if (current == wanted) return;
  epoll_event ev{};
  ev.events = wanted;
  ev.data.fd = fd;
  int op = current == 0 ? EPOLL_CTL_ADD : wanted == 0 ? EPOLL_CTL_DEL : EPOLL_CTL_MOD;
  if (::epoll_ctl(epoll_fd_, op, fd, &ev) != 0) throw std::runtime_error("epoll_ctl failed");
  current = wanted;
}

void Router::run() {
  std::vector<epoll_event> events(1024);
  while (!stopping_) {
    int n = ::epoll_wait(epoll_fd_, events.data(), static_cast<int>(events.size()),
                         resume_.empty() ? 100 : 0);
    if (n < 0 && errno != EINTR) throw std::runtime_error("epoll_wait failed");

    std::vector<ClientPtr> resume;
    resume.swap(resume_);
    for (auto& c : resume) {
      if (!c->closing) processInput(c);
    }

    for (int i = 0; i < n; ++i) {
      int fd = events[i].data.fd;
      uint32_t ev = events[i].events;
      if (fd == listen_fd_) {
        acceptClients();
        continue;
      }
      if (auto it = clients_.find(fd); it != clients_.end()) {
        if (it->second->closing) continue;
        if (ev & EPOLLOUT) markDirty(it->second);
        if (ev & (EPOLLIN | EPOLLHUP | EPOLLERR)) onReadable(it->second);
        continue;
      }
      for (Node& node : nodes_) {
        if (node.fd == fd) {
          onNodeEvent(node, ev);
          break;
        }
      }
    }

    int64_t now = monotonicMs();
    for (Node& node : nodes_) {
      if (node.fd >= 0 && !node.inflight.empty() && now - node.last_progress_ms > kNodeTimeoutMs) {
        dropNode(node, "no answer");
      }
      if (node.fd < 0 && now >= node.retry_at_ms) connectNode(node);
      if (node.fd >= 0 && !node.connecting && node.out.pending() > 0) flushNode(node);
    }

    std::vector<ClientPtr> dirty;
    dirty.swap(dirty_);
    for (auto& c : dirty) flushClient(c);
  }
}

// ------------------------------------------------------------------- clients

void Router::acceptClients() {
  while (true) {
    int fd = ::accept4(listen_fd_, nullptr, nullptr, SOCK_NONBLOCK | SOCK_CLOEXEC);
    if (fd < 0) {
      if (errno == EINTR || errno == ECONNABORTED) continue;
      return;
    }
    int on = 1;
    ::setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &on, sizeof on);
    auto c = std::make_shared<Client>();
    c->fd = fd;
    watch(fd, c->events, EPOLLIN);
    clients_[fd] = c;
  }
}

void Router::markDirty(const ClientPtr& c) {
  if (c->dirty) return;
  c->dirty = true;
  dirty_.push_back(c);
}

void Router::onReadable(const ClientPtr& c) {
  char buf[64 * 1024];
  size_t n;
  IoResult result = readSome(c->fd, buf, sizeof buf, n);
  if (result == IoResult::WouldBlock) return;
  if (result == IoResult::Closed) {
    c->closing = true;
    return markDirty(c);
  }
  c->parser.feed(buf, n);
  processInput(c);
}

void Router::processInput(const ClientPtr& c) {
  Args args;
  c->paused = false;
  while (!c->close_after_send) {
    if (c->out.pending() >= kPauseAbove || c->slots.size() >= kMaxSlots) {
      c->paused = true;
      break;
    }
    auto result = c->parser.next(args);
    if (result == RespParser::Result::NeedMore) break;
    if (result == RespParser::Result::Error) {
      std::string e;
      replyError(e, c->parser.error());
      replyLocal(c, std::move(e));
      c->close_after_send = true;
      break;
    }
    route(c, args);
  }
  markDirty(c);
}

void Router::route(const ClientPtr& c, Args& args) {
  std::string name = lower(args[0]);
  std::string out;
  const Command* cmd = findCommand(name);

  if (name == "command" || name == "config") {
    return replyLocal(c, "*0\r\n");
  }
  if (name == "whichnode" && args.size() == 2) {  // for demos and debugging
    replyBulk(out, ring_.nodes()[ring_.nodeFor(args[1])]);
    return replyLocal(c, std::move(out));
  }
  if (!cmd || name == "dbsize") {
    replyError(out, "ERR command not supported by the router");
    return replyLocal(c, std::move(out));
  }
  if (!arityOk(*cmd, args.size())) {
    replyError(out, "ERR wrong number of arguments for '" + name + "' command");
    return replyLocal(c, std::move(out));
  }
  if (name == "ping") {
    if (args.size() > 1)
      replyBulk(out, args[1]);
    else
      replySimple(out, "PONG");
    return replyLocal(c, std::move(out));
  }
  if (name == "echo") {
    replyBulk(out, args[1]);
    return replyLocal(c, std::move(out));
  }

  auto slot = std::make_shared<Slot>();
  slot->client = c;
  c->slots.push_back(slot);

  if (name == "del" || name == "exists") {
    // The keys may live on different nodes: one sub-command per node.
    std::map<size_t, Args> parts;
    for (size_t i = 1; i < args.size(); ++i) {
      Args& part = parts[ring_.nodeFor(args[i])];
      if (part.empty()) part.push_back(args[0]);
      part.push_back(args[i]);
    }
    slot->sum = true;
    slot->waiting = static_cast<int>(parts.size());
    for (auto& [node, part] : parts) forward(node, part, slot);
    return;
  }
  forward(ring_.nodeFor(args[1]), args, slot);
}

void Router::replyLocal(const ClientPtr& c, std::string reply) {
  auto slot = std::make_shared<Slot>();
  slot->client = c;
  slot->waiting = 0;
  slot->reply = std::move(reply);
  c->slots.push_back(slot);  // even local replies wait for their turn
}

void Router::complete(const SlotPtr& slot, std::string_view reply) {
  int64_t n;
  if (slot->sum && reply[0] == ':' && parseInt(reply.substr(1, reply.size() - 3), n)) {
    slot->total += n;
  } else {
    slot->reply = reply;  // for a sum this is an error, and it wins over the total
  }
  if (--slot->waiting > 0) return;
  if (slot->reply.empty()) replyInt(slot->reply, slot->total);
  if (auto c = slot->client.lock()) markDirty(c);
}

void Router::flushClient(const ClientPtr& c) {
  c->dirty = false;
  while (!c->slots.empty() && c->slots.front()->waiting == 0) {
    c->out.data += c->slots.front()->reply;
    c->slots.pop_front();
  }
  if (!c->closing && c->out.send(c->fd) == IoResult::Closed) c->closing = true;
  if (c->close_after_send && c->slots.empty() && c->out.pending() == 0) c->closing = true;
  if (c->closing) {
    ::close(c->fd);
    clients_.erase(c->fd);
    return;
  }
  bool full = c->out.pending() >= kPauseAbove || c->slots.size() >= kMaxSlots;
  watch(c->fd, c->events, (full ? 0u : EPOLLIN) | (c->out.pending() > 0 ? EPOLLOUT : 0u));
  if (!full && c->paused) resume_.push_back(c);
}

// --------------------------------------------------------------------- nodes

void Router::forward(size_t index, const Args& args, const SlotPtr& slot) {
  Node& n = nodes_[index];
  if (n.fd < 0) {
    // The key is not sent to another node. That node does not have the data, and
    // a write there would be lost once the owner is back.
    return complete(slot, "-ERR node " + n.name + " is unreachable\r\n");
  }
  if (n.inflight.empty()) n.last_progress_ms = monotonicMs();
  n.inflight.push_back(slot);
  appendCommand(n.out.data, args);
}

void Router::connectNode(Node& n) {
  n.retry_at_ms = monotonicMs() + 1000;
  try {
    n.fd = connectTcp(n.host, n.port);
  } catch (const std::exception& e) {
    std::fprintf(stderr, "router: %s\n", e.what());
    return;
  }
  n.connecting = true;
  n.events = 0;
  watch(n.fd, n.events, EPOLLOUT);
}

void Router::dropNode(Node& n, const std::string& why) {
  std::fprintf(stderr, "router: node %s: %s\n", n.name.c_str(), why.c_str());
  ::close(n.fd);
  n.fd = -1;
  n.events = 0;
  n.out.clear();
  n.in.clear();
  n.retry_at_ms = monotonicMs() + 1000;
  auto lost = std::move(n.inflight);
  n.inflight.clear();
  for (auto& slot : lost) {
    complete(slot, "-ERR lost node " + n.name + ", the command may or may not have run\r\n");
  }
}

void Router::onNodeEvent(Node& n, uint32_t events) {
  if (n.connecting) {
    if (!connectSucceeded(n.fd)) return dropNode(n, "cannot connect");
    n.connecting = false;
    return flushNode(n);
  }
  if (events & EPOLLOUT) flushNode(n);
  if (n.fd >= 0 && (events & (EPOLLIN | EPOLLHUP | EPOLLERR))) readNode(n);
}

void Router::flushNode(Node& n) {
  if (n.out.send(n.fd) == IoResult::Closed) return dropNode(n, "connection closed");
  watch(n.fd, n.events, EPOLLIN | (n.out.pending() > 0 ? EPOLLOUT : 0u));
}

void Router::readNode(Node& n) {
  char buf[64 * 1024];
  size_t got;
  IoResult result = readSome(n.fd, buf, sizeof buf, got);
  if (result == IoResult::WouldBlock) return;
  if (result == IoResult::Closed) return dropNode(n, "connection closed");
  n.last_progress_ms = monotonicMs();
  n.in.append(buf, got);
  std::string_view rest = n.in;
  while (true) {
    size_t len = replyLength(rest);
    if (len == 0) break;
    if (len == std::string_view::npos || n.inflight.empty()) return dropNode(n, "protocol error");
    complete(n.inflight.front(), rest.substr(0, len));
    n.inflight.pop_front();
    rest.remove_prefix(len);
  }
  n.in.erase(0, n.in.size() - rest.size());
}
