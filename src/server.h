#pragma once
#include <sys/types.h>

#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>

#include "aof.h"
#include "backlog.h"
#include "commands.h"
#include "net.h"
#include "resp.h"
#include "store.h"

struct Config {
  std::string bind = "127.0.0.1";
  int port = 6380;
  std::string dir = ".";
  bool aof = false;
  FsyncPolicy fsync = FsyncPolicy::EverySec;
  uint64_t aof_rewrite_min_size = 64ull << 20;
  size_t max_memory = 0;  // 0 = no limit
  size_t max_clients = 10000;
  std::string leader_host;  // empty = this node is a leader
  int leader_port = 0;
  size_t backlog_size = 1u << 20;
  size_t replica_output_limit = 64u << 20;
};

// One thread, one epoll loop. Every round has the same order:
//   read and run commands -> write (and fsync) the log -> send replies.
// So no client and no follower ever sees a write that the log does not have yet.
class Server {
 public:
  explicit Server(Config cfg);
  ~Server();
  void run();   // returns after stop()
  void stop();  // safe to call from a signal handler

 private:
  // How far a follower connected to us has got.
  enum class ReplicaState {
    None,             // an ordinary client
    WaitingForFork,   // needs a full copy, no child process free yet
    WaitingForChild,  // the child is writing the snapshot
    SendingSnapshot,  // the snapshot file is going out
    Online,           // receives the live stream
  };

  struct Client {
    int fd = -1;
    RespParser parser;
    OutBuffer out;
    uint32_t events = 0;  // what epoll currently watches for this socket
    bool closing = false;
    bool close_after_send = false;
    bool in_send_queue = false;
    bool paused = false;  // full commands may be waiting in the parser

    ReplicaState replica = ReplicaState::None;
    int snapshot_fd = -1;
    std::string held_stream;  // writes made since the fork; sent after the snapshot
    uint64_t acked_offset = 0;
    int64_t last_ack_ms = 0;
  };

  // Our own connection to a leader, when this node is a follower.
  struct LeaderLink {
    enum class State { Down, Connecting, Handshake, SnapshotHeader, Snapshot, Streaming };
    State state = State::Down;
    int fd = -1;
    uint32_t events = 0;
    std::string raw;  // handshake lines, before the RESP stream starts
    RespParser parser;
    OutBuffer out;
    size_t snapshot_left = 0;
    uint64_t snapshot_offset = 0;  // where the stream continues after the snapshot
    std::string replid;
    std::optional<uint64_t> offset;  // set once we hold a complete dataset
    int64_t last_io_ms = 0;
    int64_t retry_at_ms = 0;
  };

  enum class ChildJob { None, LogRewrite, ReplicaSnapshot };

  // Event loop
  void watch(int fd, uint32_t& current, uint32_t wanted);
  void acceptClients();
  void onReadable(Client& c);
  void processInput(Client& c);
  void sendReplies();
  void sendTo(Client& c);
  void queueSend(Client& c);
  void closeLater(Client& c);
  void freeClosedClients();
  void cron();

  // Commands
  void execute(Client& c, Args& args);
  bool executeAdmin(Client& c, const std::string& name, Args& args);
  void info(std::string& out);
  // Records a change in the log, the backlog and every follower's stream.
  void propagate(const Args& effect);
  void feedReplicas(std::string_view command);

  // Background child: at most one at a time
  bool startChild(ChildJob job);
  void reapChild();
  void killChild();
  void onSnapshotDone(bool ok);

  // Leader side of replication
  void psync(Client& c, const Args& args);
  void startWaitingFullSyncs();
  bool loadNextSnapshotChunk(Client& c);

  // Follower side of replication
  void becomeFollowerOf(const std::string& host, int port);
  void becomeLeader();
  void connectToLeader();
  void dropLeaderLink(const std::string& why);
  void onLeaderEvent(uint32_t events);
  void readFromLeader();
  bool consumeHandshake();
  void applyFromLeader();
  void ackLeader();
  bool isFollower() const { return !cfg_.leader_host.empty(); }
  bool loading() const { return isFollower() && loading_; }

  std::string inDir(const std::string& name) const { return cfg_.dir + "/" + name; }

  Config cfg_;
  Store store_;
  std::unique_ptr<Aof> aof_;
  int epoll_fd_ = -1;
  int listen_fd_ = -1;
  volatile bool stopping_ = false;

  std::unordered_map<int, std::unique_ptr<Client>> clients_;
  std::vector<Client*> replicas_;  // the clients that are followers
  std::vector<int> send_queue_;
  std::vector<int> closing_;
  std::vector<int> resume_;  // clients with unread commands that were paused

  std::string replid_;
  Backlog backlog_;
  LeaderLink link_;
  bool loading_ = false;  // follower with a half-copied dataset

  pid_t child_ = -1;
  ChildJob child_job_ = ChildJob::None;
  std::string child_file_;

  int64_t last_cron_ms_ = 0;
  int64_t last_second_ms_ = 0;
  int64_t last_stream_ping_ms_ = 0;
  uint64_t full_syncs_ = 0;
  uint64_t partial_syncs_ = 0;
};
