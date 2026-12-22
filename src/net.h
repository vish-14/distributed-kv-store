#pragma once
#include <cstdint>
#include <string>

int64_t wallMs();       // Unix time: expiry survives restarts
int64_t monotonicMs();  // for timeouts: not affected by clock changes

// All of these throw std::runtime_error on failure.
int listenTcp(const std::string& host, int port);
int connectTcp(const std::string& host, int port);  // non-blocking, may still be in progress
bool connectSucceeded(int fd);
bool splitHostPort(const std::string& s, std::string& host, int& port);

enum class IoResult { Ok, WouldBlock, Closed };
IoResult readSome(int fd, char* buf, size_t cap, size_t& n);

// Bytes waiting to be sent on one socket.
class OutBuffer {
 public:
  std::string data;  // append here

  size_t pending() const { return data.size() - sent_; }
  // Sends until done, the socket is full, or about 1 MB went out, so that one
  // fast reader cannot keep the loop busy.
  IoResult send(int fd);
  void clear() {
    data.clear();
    sent_ = 0;
  }

 private:
  size_t sent_ = 0;
};
