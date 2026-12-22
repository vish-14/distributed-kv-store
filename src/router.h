#pragma once
#include <cstdint>
#include <deque>
#include <memory>
#include <string>
#include <unordered_map>
#include <vector>

#include "hash_ring.h"
#include "net.h"
#include "resp.h"

struct RouterConfig {
  std::string bind = "127.0.0.1";
  int port = 6390;
  std::vector<std::string> nodes;  // "host:port"; the string itself is what gets hashed
  int vnodes = 160;
};

// Speaks RESP to clients and forwards each command to the node that owns the
// key, over one shared connection per node. RESP has no request ids, so order is
// everything: a node answers in the order we sent, and every client must get its
// replies in the order it asked, even when they come from different nodes.
class Router {
 public:
  explicit Router(RouterConfig cfg);
  ~Router();
  void run();
  void stop() { stopping_ = true; }

 private:
  struct Client;

  // One reply that a client is waiting for.
  struct Slot {
    std::weak_ptr<Client> client;  // empty once the client has gone
    int waiting = 1;               // node replies still missing
    bool sum = false;              // DEL and EXISTS over several nodes add up
    int64_t total = 0;
    std::string reply;
  };
  using SlotPtr = std::shared_ptr<Slot>;

  struct Client {
    int fd = -1;
    uint32_t events = 0;
    RespParser parser;
    OutBuffer out;
    std::deque<SlotPtr> slots;  // in the order the client asked
    bool closing = false;
    bool close_after_send = false;
    bool paused = false;
    bool dirty = false;
  };
  using ClientPtr = std::shared_ptr<Client>;

  struct Node {
    std::string name, host;
    int port = 0;
    int fd = -1;
    bool connecting = false;
    uint32_t events = 0;
    OutBuffer out;
    std::string in;
    std::deque<SlotPtr> inflight;  // in the order we sent
    int64_t retry_at_ms = 0;
    int64_t last_progress_ms = 0;
  };

  void watch(int fd, uint32_t& current, uint32_t wanted);
  void acceptClients();
  void onReadable(const ClientPtr& c);
  void processInput(const ClientPtr& c);
  void route(const ClientPtr& c, Args& args);
  void replyLocal(const ClientPtr& c, std::string reply);
  void forward(size_t node, const Args& args, const SlotPtr& slot);
  void complete(const SlotPtr& slot, std::string_view reply);
  void markDirty(const ClientPtr& c);
  void flushClient(const ClientPtr& c);

  void connectNode(Node& n);
  void dropNode(Node& n, const std::string& why);
  void onNodeEvent(Node& n, uint32_t events);
  void readNode(Node& n);
  void flushNode(Node& n);

  HashRing ring_;
  std::vector<Node> nodes_;
  int epoll_fd_ = -1;
  int listen_fd_ = -1;
  volatile bool stopping_ = false;
  std::unordered_map<int, ClientPtr> clients_;
  std::vector<ClientPtr> dirty_;
  std::vector<ClientPtr> resume_;
};
