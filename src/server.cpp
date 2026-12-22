#include "server.h"

#include <fcntl.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <signal.h>
#include <sys/epoll.h>
#include <sys/prctl.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <random>
#include <stdexcept>

namespace {

constexpr int64_t kCronMs = 100;
constexpr int64_t kReplTimeoutMs = 60000;
// A client that does not read its replies is paused at this point: no more of
// its commands are run until it catches up, so it cannot use up our memory.
constexpr size_t kPauseAbove = 1024 * 1024;

uint64_t randomSeed() {
  std::random_device rd;
  return uint64_t{rd()} << 32 | rd();
}

void logLine(const std::string& s) {
  std::fprintf(stderr, "[%d] %s\n", static_cast<int>(::getpid()), s.c_str());
}

}  // namespace

Server::Server(Config cfg)
    : cfg_(std::move(cfg)), store_(cfg_.max_memory, randomSeed()), backlog_(cfg_.backlog_size) {
  // Keep enough descriptors back for the log, snapshots and the leader link.
  // Otherwise accept() could fail with EMFILE and epoll would report it forever.
  rlimit lim{};
  ::getrlimit(RLIMIT_NOFILE, &lim);
  lim.rlim_cur = lim.rlim_max;
  ::setrlimit(RLIMIT_NOFILE, &lim);
  ::getrlimit(RLIMIT_NOFILE, &lim);
  if (lim.rlim_cur < 128) throw std::runtime_error("open file limit is too low (need 128)");
  cfg_.max_clients = std::min<size_t>(cfg_.max_clients, lim.rlim_cur - 64);

  epoll_fd_ = ::epoll_create1(EPOLL_CLOEXEC);
  if (epoll_fd_ < 0) throw std::runtime_error("epoll_create1 failed");
  // Bind before touching the log: a second server started by mistake with the
  // same port and directory must fail here, not after it has changed the file.
  listen_fd_ = listenTcp(cfg_.bind, cfg_.port);

  // While replaying, only explicit DEL records may remove keys.
  store_.setOwnsExpiry(false);
  if (cfg_.aof) {
    std::string path = inDir("appendonly.log");
    ::unlink(inDir("rewrite.tmp").c_str());  // left over from a crash
    size_t n = Aof::load(path, [this](Args& args) { applyEffect(store_, args); });
    aof_ = std::make_unique<Aof>(path, cfg_.fsync);
    logLine("log: replayed " + std::to_string(n) + " records, " + std::to_string(store_.size()) +
            " keys");
  }
  store_.setRemovalHook([this](const std::string& key) { propagate({"DEL", key}); });

  if (isFollower()) {
    becomeFollowerOf(cfg_.leader_host, cfg_.leader_port);
  } else {
    becomeLeader();
    store_.evictToLimit();  // the limit may be lower than in the last run
  }

  uint32_t events = 0;
  watch(listen_fd_, events, EPOLLIN);
  logLine("ready on " + cfg_.bind + ":" + std::to_string(cfg_.port));
}

Server::~Server() {
  killChild();
  for (auto& [fd, c] : clients_) {
    if (c->snapshot_fd >= 0) ::close(c->snapshot_fd);
    ::close(fd);
  }
  if (link_.fd >= 0) ::close(link_.fd);
  if (listen_fd_ >= 0) ::close(listen_fd_);
  if (epoll_fd_ >= 0) ::close(epoll_fd_);
}

void Server::stop() {
  stopping_ = true;
}

// ---------------------------------------------------------------- event loop

void Server::watch(int fd, uint32_t& current, uint32_t wanted) {
  if (current == wanted) return;
  epoll_event ev{};
  ev.events = wanted;
  ev.data.fd = fd;
  int op = current == 0 ? EPOLL_CTL_ADD : wanted == 0 ? EPOLL_CTL_DEL : EPOLL_CTL_MOD;
  if (::epoll_ctl(epoll_fd_, op, fd, &ev) != 0) throw std::runtime_error("epoll_ctl failed");
  current = wanted;
}

void Server::run() {
  std::vector<epoll_event> events(1024);
  while (!stopping_) {
    int timeout = resume_.empty() ? static_cast<int>(kCronMs) : 0;
    int n = ::epoll_wait(epoll_fd_, events.data(), static_cast<int>(events.size()), timeout);
    if (n < 0 && errno != EINTR) throw std::runtime_error("epoll_wait failed");

    std::vector<int> resume;
    resume.swap(resume_);
    for (int fd : resume) {
      auto it = clients_.find(fd);
      if (it != clients_.end() && !it->second->closing) processInput(*it->second);
    }

    for (int i = 0; i < n; ++i) {
      int fd = events[i].data.fd;
      uint32_t ev = events[i].events;
      if (fd == listen_fd_) {
        acceptClients();
      } else if (fd == link_.fd) {
        onLeaderEvent(ev);
      } else {
        auto it = clients_.find(fd);
        if (it == clients_.end() || it->second->closing) continue;
        Client& c = *it->second;
        // Never send from here: these replies may belong to writes that are not
        // in the log yet. Queue the client, and sendReplies() runs after the flush.
        if (ev & EPOLLOUT) queueSend(c);
        if (ev & (EPOLLIN | EPOLLHUP | EPOLLERR)) onReadable(c);
      }
    }

    if (monotonicMs() - last_cron_ms_ >= kCronMs) cron();
    if (aof_) aof_->flush();
    sendReplies();
    freeClosedClients();
  }
  logLine("stopping");
}

void Server::acceptClients() {
  while (true) {
    int fd = ::accept4(listen_fd_, nullptr, nullptr, SOCK_NONBLOCK | SOCK_CLOEXEC);
    if (fd < 0) {
      if (errno == EINTR || errno == ECONNABORTED) continue;
      return;
    }
    if (clients_.size() >= cfg_.max_clients) {
      const char msg[] = "-ERR max number of clients reached\r\n";
      (void)!::send(fd, msg, sizeof msg - 1, MSG_NOSIGNAL);
      ::close(fd);
      continue;
    }
    int on = 1;
    ::setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &on, sizeof on);
    auto c = std::make_unique<Client>();
    c->fd = fd;
    watch(fd, c->events, EPOLLIN);
    clients_[fd] = std::move(c);
  }
}

void Server::onReadable(Client& c) {
  char buf[64 * 1024];
  size_t n;
  switch (readSome(c.fd, buf, sizeof buf, n)) {
    case IoResult::WouldBlock:
      return;
    case IoResult::Closed:
      return closeLater(c);
    case IoResult::Ok:
      c.parser.feed(buf, n);
      processInput(c);
  }
}

void Server::processInput(Client& c) {
  Args args;
  c.paused = false;
  while (!c.closing && !c.close_after_send) {
    // Followers are exempt: their output is the stream, not replies, and their
    // ACKs must still be read. replica_output_limit covers them instead.
    if (c.out.pending() >= kPauseAbove && c.replica == ReplicaState::None) {
      c.paused = true;
      break;
    }
    auto result = c.parser.next(args);
    if (result == RespParser::Result::NeedMore) break;
    if (result == RespParser::Result::Error) {
      replyError(c.out.data, c.parser.error());
      c.close_after_send = true;
      break;
    }
    execute(c, args);
  }
  queueSend(c);
}

void Server::queueSend(Client& c) {
  if (c.in_send_queue || c.closing) return;
  c.in_send_queue = true;
  send_queue_.push_back(c.fd);
}

void Server::sendReplies() {
  std::vector<int> queue;
  queue.swap(send_queue_);
  for (int fd : queue) {
    Client& c = *clients_.at(fd);
    c.in_send_queue = false;
    if (!c.closing) sendTo(c);
  }
}

void Server::sendTo(Client& c) {
  IoResult result = c.out.send(c.fd);
  if (result == IoResult::Ok && loadNextSnapshotChunk(c)) result = c.out.send(c.fd);
  if (result == IoResult::Closed) return closeLater(c);

  size_t pending = c.out.pending();
  if (c.replica != ReplicaState::None &&
      pending + c.held_stream.size() > cfg_.replica_output_limit) {
    // A follower cannot be paused, the stream does not stop. Drop it: it will
    // reconnect and resync.
    logLine("follower is too slow, disconnecting it");
    return closeLater(c);
  }
  if (pending == 0 && c.close_after_send) return closeLater(c);

  bool more = pending > 0 || c.replica == ReplicaState::SendingSnapshot;
  bool full = pending >= kPauseAbove && c.replica == ReplicaState::None;
  watch(c.fd, c.events, (full ? 0u : EPOLLIN) | (more ? EPOLLOUT : 0u));
  // Commands left over from a pause are already in our buffer, so epoll will
  // not report them again.
  if (!full && c.paused) resume_.push_back(c.fd);
}

void Server::closeLater(Client& c) {
  if (c.closing) return;
  c.closing = true;
  closing_.push_back(c.fd);
}

// Clients are freed only at the end of a round. Until then their fd stays open,
// so the kernel cannot give the same number to a new connection while events for
// the old one are still in the list.
void Server::freeClosedClients() {
  for (int fd : closing_) {
    Client& c = *clients_.at(fd);
    if (c.snapshot_fd >= 0) ::close(c.snapshot_fd);
    if (c.replica != ReplicaState::None) {
      logLine("follower disconnected");
      replicas_.erase(std::find(replicas_.begin(), replicas_.end(), &c));
    }
    ::close(fd);  // also removes it from epoll
    clients_.erase(fd);
  }
  closing_.clear();
}

void Server::cron() {
  int64_t now = monotonicMs();
  last_cron_ms_ = now;
  store_.expireCycle(wallMs());
  store_.rehashSome();
  reapChild();
  startWaitingFullSyncs();

  if (aof_ && child_ < 0 && !loading() && aof_->size() >= cfg_.aof_rewrite_min_size &&
      aof_->size() >= 2 * aof_->sizeAfterRewrite()) {
    startChild(ChildJob::LogRewrite);
  }

  if (isFollower()) {
    if (link_.state == LeaderLink::State::Down) {
      if (now >= link_.retry_at_ms) connectToLeader();
    } else if (now - link_.last_io_ms > kReplTimeoutMs) {
      dropLeaderLink("timeout");
    }
  }

  if (now - last_second_ms_ < 1000) return;
  last_second_ms_ = now;
  if (link_.state == LeaderLink::State::Streaming) ackLeader();

  bool have_replicas = false;
  for (Client* c : replicas_) {
    if (c->replica != ReplicaState::Online) continue;
    have_replicas = true;
    if (now - c->last_ack_ms > kReplTimeoutMs) closeLater(*c);
  }
  // Traffic on an idle stream, so a follower can tell "quiet" from "dead".
  if (have_replicas && now - last_stream_ping_ms_ >= 10000) {
    last_stream_ping_ms_ = now;
    std::string ping;
    appendCommand(ping, {"PING"});
    feedReplicas(ping);
  }
}

// ------------------------------------------------------------------ commands

void Server::execute(Client& c, Args& args) {
  std::string name = lower(args[0]);
  const Command* cmd = findCommand(name);
  if (!cmd) {
    if (executeAdmin(c, name, args)) return;
    std::string msg =
        "ERR unknown command '" + args[0].substr(0, 128) + "', with args beginning with: ";
    for (size_t i = 1, len = 0; i < args.size() && len < 128; ++i) {
      std::string shown = "'" + args[i].substr(0, 128 - len) + "' ";
      len += shown.size();
      msg += shown;
    }
    for (char& ch : msg) {
      if (ch == '\r' || ch == '\n') ch = ' ';  // a reply line must stay one line
    }
    return replyError(c.out.data, msg);
  }
  if (!arityOk(*cmd, args.size())) {
    return replyError(c.out.data, "ERR wrong number of arguments for '" + name + "' command");
  }
  if (loading() && name != "ping" && name != "echo") {
    return replyError(c.out.data, "LOADING copying the dataset from the leader");
  }
  if (cmd->write && isFollower()) {
    return replyError(c.out.data, "READONLY You can't write against a read only replica.");
  }

  CommandContext ctx{store_, args, wallMs(), c.out.data, {}};
  cmd->run(ctx);
  if (!ctx.effect.empty()) {
    propagate(ctx.effect);
    store_.evictToLimit();  // after propagate(), so SET comes before the DELs it causes
  }
}

bool Server::executeAdmin(Client& c, const std::string& name, Args& args) {
  std::string& out = c.out.data;
  if (name == "info") {
    info(out);
  } else if (name == "command" || name == "config") {
    out += "*0\r\n";  // redis-cli and redis-benchmark ask at start-up; "nothing" is fine
  } else if (name == "bgrewriteaof") {
    if (!aof_) {
      replyError(out, "ERR the append-only log is disabled");
    } else if (child_ >= 0 || loading()) {
      replyError(out, "ERR another background job is running, try again later");
    } else if (startChild(ChildJob::LogRewrite)) {
      replySimple(out, "Background append only file rewriting started");
    } else {
      replyError(out, "ERR fork failed");
    }
  } else if (name == "replicaof" && args.size() == 3) {
    int64_t port;
    if (lower(args[1]) == "no" && lower(args[2]) == "one") {
      if (loading()) {
        // Half a dataset must not be promoted to be the truth.
        replyError(out, "ERR the first copy from the leader is not complete");
        return true;
      }
      if (isFollower()) becomeLeader();
    } else if (parseInt(args[2], port) && port > 0 && port < 65536) {
      becomeFollowerOf(args[1], static_cast<int>(port));
    } else {
      replyError(out, "ERR invalid leader port");
      return true;
    }
    replySimple(out, "OK");
  } else if (name == "psync" && args.size() == 3) {
    psync(c, args);
  } else if (name == "replconf" && args.size() == 3 && lower(args[1]) == "ack") {
    int64_t offset;
    if (parseInt(args[2], offset)) c.acked_offset = static_cast<uint64_t>(offset);
    c.last_ack_ms = monotonicMs();  // no reply: it would end up inside the stream
  } else {
    return false;
  }
  return true;
}

void Server::info(std::string& out) {
  std::string s;
  auto line = [&s](const char* key, const std::string& value) {
    s += key;
    s += ':';
    s += value;
    s += "\r\n";
  };
  auto num = [&line](const char* key, uint64_t v) { line(key, std::to_string(v)); };

  int replicas = 0;
  uint64_t min_ack = backlog_.end();
  for (Client* c : replicas_) {
    if (c->replica != ReplicaState::Online) continue;
    ++replicas;
    min_ack = std::min(min_ack, c->acked_offset);
  }
  s += "# Memory\r\n";
  num("used_memory", store_.usedMemory());
  num("maxmemory", store_.maxMemory());
  s += "# Stats\r\n";
  num("keys", store_.size());
  num("expired_keys", store_.expiredCount());
  num("evicted_keys", store_.evictedCount());
  num("connected_clients", clients_.size());
  num("sync_full", full_syncs_);
  num("sync_partial_ok", partial_syncs_);
  s += "# Persistence\r\n";
  num("aof_enabled", aof_ != nullptr);
  num("aof_size", aof_ ? aof_->size() : 0);
  num("aof_rewrite_in_progress", aof_ && aof_->rewriting());
  s += "# Replication\r\n";
  line("role", isFollower() ? "slave" : "master");  // names that Redis tools expect
  if (isFollower()) {
    line("master_host", cfg_.leader_host);
    num("master_port", cfg_.leader_port);
    line("master_link_status", link_.state == LeaderLink::State::Streaming ? "up" : "down");
    num("slave_repl_offset", link_.offset.value_or(0));
    num("loading", loading());
  } else {
    line("master_replid", replid_);
    num("master_repl_offset", backlog_.end());
    num("connected_slaves", replicas);
    num("max_replica_lag_bytes", backlog_.end() - min_ack);
  }
  replyBulk(out, s);
}

void Server::propagate(const Args& effect) {
  std::string command;
  appendCommand(command, effect);
  if (aof_) aof_->append(command);
  if (!isFollower()) feedReplicas(command);
}

void Server::feedReplicas(std::string_view command) {
  backlog_.append(command);
  for (Client* c : replicas_) {
    if (c->closing) continue;
    if (c->replica == ReplicaState::Online) {
      c->out.data += command;
      queueSend(*c);
    } else if (c->replica == ReplicaState::WaitingForChild ||
               c->replica == ReplicaState::SendingSnapshot) {
      c->held_stream += command;
      queueSend(*c);  // so that sendTo() checks the output limit
    }
  }
}

// ---------------------------------------------------------- background child

// fork() gives the child a frozen copy of the whole dataset. Memory pages are
// shared, and the kernel copies a page only when the parent changes it.
bool Server::startChild(ChildJob job) {
  bool rewrite = job == ChildJob::LogRewrite;
  child_file_ = inDir(rewrite ? "rewrite.tmp" : "snapshot." + std::to_string(cfg_.port) + ".tmp");
  pid_t parent = ::getpid();
  pid_t pid = ::fork();
  if (pid < 0) {
    logLine(std::string("fork: ") + std::strerror(errno));
    return false;
  }
  if (pid == 0) {
    // The child inherits the listening socket. If the parent dies, the child
    // must die too, or the port stays taken and a restart fails.
    ::prctl(PR_SET_PDEATHSIG, SIGKILL);
    if (::getppid() != parent) ::_exit(1);
    // _exit: no destructors, they would flush the parent's log buffer twice.
    ::_exit(writeSnapshot(store_, child_file_, rewrite) ? 0 : 1);
  }
  child_ = pid;
  child_job_ = job;
  if (rewrite) aof_->beginRewrite();
  return true;
}

void Server::reapChild() {
  if (child_ < 0) return;
  int status = 0;
  if (::waitpid(child_, &status, WNOHANG) != child_) return;
  bool ok = WIFEXITED(status) && WEXITSTATUS(status) == 0;
  ChildJob job = child_job_;
  child_ = -1;
  child_job_ = ChildJob::None;
  if (job == ChildJob::ReplicaSnapshot) return onSnapshotDone(ok);

  if (ok) {
    uint64_t before = aof_->size();
    aof_->finishRewrite(child_file_);
    logLine("log: compacted " + std::to_string(before) + " -> " + std::to_string(aof_->size()) +
            " bytes");
  } else {
    logLine("log: compaction failed, keeping the old log");
    aof_->cancelRewrite();
    ::unlink(child_file_.c_str());
  }
}

void Server::killChild() {
  if (child_ < 0) return;
  ::kill(child_, SIGKILL);
  ::waitpid(child_, nullptr, 0);
  child_ = -1;
  child_job_ = ChildJob::None;
  if (aof_) aof_->cancelRewrite();
  ::unlink(child_file_.c_str());
}

// ---------------------------------------------------- replication: the leader

// PSYNC <replid> <offset>: "I have your stream up to this offset."
void Server::psync(Client& c, const Args& args) {
  if (isFollower()) return replyError(c.out.data, "ERR this node is a follower, use the leader");
  if (c.replica != ReplicaState::None) return replyError(c.out.data, "ERR already syncing");
  c.last_ack_ms = monotonicMs();
  replicas_.push_back(&c);

  int64_t offset;
  std::string missed;
  if (args[1] == replid_ && parseInt(args[2], offset) && offset >= 0 &&
      backlog_.readFrom(static_cast<uint64_t>(offset), missed)) {
    ++partial_syncs_;
    replySimple(c.out.data, "CONTINUE");
    c.out.data += missed;
    c.replica = ReplicaState::Online;
    logLine("partial resync, sending " + std::to_string(missed.size()) + " bytes");
    return;
  }
  ++full_syncs_;
  c.replica = ReplicaState::WaitingForFork;
  startWaitingFullSyncs();
}

void Server::startWaitingFullSyncs() {
  if (child_ >= 0) return;
  std::vector<Client*> waiting;
  for (Client* c : replicas_) {
    if (c->replica == ReplicaState::WaitingForFork && !c->closing) waiting.push_back(c);
  }
  if (waiting.empty()) return;
  bool ok = startChild(ChildJob::ReplicaSnapshot);
  for (Client* c : waiting) {
    if (!ok) {
      closeLater(*c);  // it will retry
      continue;
    }
    // The snapshot holds exactly the state at this offset. Everything after it
    // goes to held_stream, so there is no gap and no overlap.
    replySimple(c->out.data, "FULLRESYNC " + replid_ + " " + std::to_string(backlog_.end()));
    c->replica = ReplicaState::WaitingForChild;
    queueSend(*c);
  }
}

void Server::onSnapshotDone(bool ok) {
  for (Client* c : replicas_) {
    if (c->replica != ReplicaState::WaitingForChild || c->closing) continue;
    c->snapshot_fd = ok ? ::open(child_file_.c_str(), O_RDONLY | O_CLOEXEC) : -1;
    if (c->snapshot_fd < 0) {
      closeLater(*c);
      continue;
    }
    off_t size = ::lseek(c->snapshot_fd, 0, SEEK_END);
    ::lseek(c->snapshot_fd, 0, SEEK_SET);
    c->out.data += "$" + std::to_string(size) + "\r\n";
    c->replica = ReplicaState::SendingSnapshot;
    queueSend(*c);
  }
  ::unlink(child_file_.c_str());  // the open descriptors keep the data alive
}

// Called when everything queued so far has been sent. Returns true if there is
// more to send now.
bool Server::loadNextSnapshotChunk(Client& c) {
  if (c.replica != ReplicaState::SendingSnapshot) return false;
  c.out.data.resize(256 * 1024);
  ssize_t n = ::read(c.snapshot_fd, c.out.data.data(), c.out.data.size());
  c.out.data.resize(n > 0 ? static_cast<size_t>(n) : 0);
  if (n > 0) return true;
  if (n < 0) {
    closeLater(c);
    return false;
  }
  ::close(c.snapshot_fd);
  c.snapshot_fd = -1;
  c.out.data = std::move(c.held_stream);
  c.held_stream.clear();
  c.replica = ReplicaState::Online;
  c.last_ack_ms = monotonicMs();
  logLine("follower is online");
  return c.out.pending() > 0;
}

// -------------------------------------------------- replication: the follower

void Server::becomeLeader() {
  if (isFollower()) logLine("promoted to leader");
  dropLeaderLink("");
  cfg_.leader_host.clear();
  loading_ = false;
  // A new history starts here. Reusing the old id could let a follower of the
  // old leader continue at an offset that means something else on this node.
  static const char hex[] = "0123456789abcdef";
  std::random_device rd;
  replid_.clear();
  for (int i = 0; i < 40; ++i) replid_ += hex[rd() % 16];
  backlog_ = Backlog(cfg_.backlog_size);
  store_.setOwnsExpiry(true);
}

void Server::becomeFollowerOf(const std::string& host, int port) {
  for (Client* c : replicas_) closeLater(*c);
  dropLeaderLink("");
  cfg_.leader_host = host;
  cfg_.leader_port = port;
  link_.replid.clear();
  link_.offset.reset();
  link_.retry_at_ms = 0;
  store_.setOwnsExpiry(false);
}

void Server::connectToLeader() {
  link_.retry_at_ms = monotonicMs() + 1000;
  try {
    link_.fd = connectTcp(cfg_.leader_host, cfg_.leader_port);
  } catch (const std::exception& e) {
    logLine(e.what());
    return;
  }
  link_.state = LeaderLink::State::Connecting;
  link_.last_io_ms = monotonicMs();
  watch(link_.fd, link_.events, EPOLLOUT);
}

// Keeps replid and offset, so the next connection can ask for a partial resync.
void Server::dropLeaderLink(const std::string& why) {
  if (link_.fd < 0) return;
  if (!why.empty()) logLine("lost the leader: " + why);
  watch(link_.fd, link_.events, 0);
  ::close(link_.fd);
  link_.fd = -1;
  link_.state = LeaderLink::State::Down;
  link_.raw.clear();
  link_.parser = RespParser();
  link_.out.clear();
  link_.retry_at_ms = monotonicMs() + 1000;
}

void Server::onLeaderEvent(uint32_t events) {
  if (link_.state == LeaderLink::State::Connecting) {
    if (!connectSucceeded(link_.fd)) return dropLeaderLink("cannot connect");
    std::string offset = link_.offset ? std::to_string(*link_.offset) : "-1";
    std::string id = link_.offset ? link_.replid : "?";
    appendCommand(link_.out.data, {"PSYNC", id, offset});
    link_.state = LeaderLink::State::Handshake;
    events = EPOLLOUT;
  }
  if (events & EPOLLOUT) {
    if (link_.out.send(link_.fd) == IoResult::Closed) return dropLeaderLink("connection closed");
    watch(link_.fd, link_.events, EPOLLIN | (link_.out.pending() > 0 ? EPOLLOUT : 0u));
  }
  if (events & (EPOLLIN | EPOLLHUP | EPOLLERR)) readFromLeader();
}

void Server::readFromLeader() {
  char buf[64 * 1024];
  size_t n;
  IoResult result = readSome(link_.fd, buf, sizeof buf, n);
  if (result == IoResult::WouldBlock) return;
  if (result == IoResult::Closed) return dropLeaderLink("connection closed");
  link_.last_io_ms = monotonicMs();

  if (link_.state == LeaderLink::State::Streaming || link_.state == LeaderLink::State::Snapshot) {
    link_.parser.feed(buf, n);
  } else {
    link_.raw.append(buf, n);
    while (link_.state == LeaderLink::State::Handshake ||
           link_.state == LeaderLink::State::SnapshotHeader) {
      if (!consumeHandshake()) return;
    }
    link_.parser.feed(link_.raw.data(), link_.raw.size());
    link_.raw.clear();
  }
  try {
    applyFromLeader();
  } catch (const std::exception& e) {
    // We no longer know what state we are in: ask for a full copy.
    link_.offset.reset();
    dropLeaderLink(e.what());
  }
}

// Handles one line of the handshake. Returns false if it must stop for now.
bool Server::consumeHandshake() {
  size_t eol = link_.raw.find("\r\n");
  if (eol == std::string::npos) return false;
  std::string line = link_.raw.substr(0, eol);
  link_.raw.erase(0, eol + 2);

  if (link_.state == LeaderLink::State::SnapshotHeader) {
    int64_t size;
    if (line[0] != '$' || !parseInt(line.substr(1), size) || size < 0) {
      dropLeaderLink("bad snapshot header");
      return false;
    }
    link_.snapshot_left = static_cast<size_t>(size);
    link_.state = LeaderLink::State::Snapshot;
    return true;
  }
  if (line == "+CONTINUE") {
    logLine("partial resync from offset " + std::to_string(*link_.offset));
    link_.state = LeaderLink::State::Streaming;
    return true;
  }
  if (line.rfind("+FULLRESYNC ", 0) == 0 && line.size() > 53) {
    int64_t offset;
    if (parseInt(line.substr(53), offset)) {
      logLine("full resync from offset " + std::to_string(offset));
      link_.replid = line.substr(12, 40);
      link_.offset.reset();
      link_.snapshot_offset = static_cast<uint64_t>(offset);
      link_.state = LeaderLink::State::SnapshotHeader;
      // The new copy replaces everything we had, in memory and in the log.
      loading_ = true;
      killChild();
      store_.clear();
      if (aof_) aof_->reset();
      return true;
    }
  }
  dropLeaderLink("unexpected handshake reply: " + line);
  return false;
}

void Server::applyFromLeader() {
  Args args;
  while (true) {
    if (link_.state == LeaderLink::State::Snapshot && link_.snapshot_left == 0) {
      loading_ = false;
      link_.offset = link_.snapshot_offset;
      link_.state = LeaderLink::State::Streaming;
      logLine("full copy complete, " + std::to_string(store_.size()) + " keys");
      ackLeader();
      if (link_.fd < 0) return;
    }
    uint64_t before = link_.parser.consumed();
    auto result = link_.parser.next(args);
    if (result == RespParser::Result::NeedMore) return;
    if (result == RespParser::Result::Error) throw std::runtime_error(link_.parser.error());
    uint64_t used = link_.parser.consumed() - before;

    if (args[0] != "PING") {
      applyEffect(store_, args);
      propagate(args);  // a follower only writes its own log here
    }
    if (link_.state == LeaderLink::State::Snapshot) {
      if (used > link_.snapshot_left) throw std::runtime_error("snapshot size mismatch");
      link_.snapshot_left -= used;
    } else {
      *link_.offset += used;
    }
  }
}

void Server::ackLeader() {
  appendCommand(link_.out.data, {"REPLCONF", "ACK", std::to_string(*link_.offset)});
  if (link_.out.send(link_.fd) == IoResult::Closed) return dropLeaderLink("connection closed");
  watch(link_.fd, link_.events, EPOLLIN | (link_.out.pending() > 0 ? EPOLLOUT : 0u));
}
