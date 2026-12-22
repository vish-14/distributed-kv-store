#pragma once
#include <algorithm>
#include <cstdint>
#include <string>
#include <string_view>

// The last N bytes of the replication stream, in a ring. A follower that comes
// back after a short break gets the bytes it missed instead of a full copy.
class Backlog {
 public:
  explicit Backlog(size_t capacity) : ring_(capacity, '\0') {}

  void append(std::string_view data) {
    end_ += data.size();
    if (data.size() > ring_.size()) data.remove_prefix(data.size() - ring_.size());
    uint64_t at = end_ - data.size();
    size_t start = at % ring_.size();
    size_t first = std::min(data.size(), ring_.size() - start);
    data.copy(&ring_[start], first);
    data.substr(first).copy(&ring_[0], data.size() - first);
  }

  // Appends all bytes from offset to the end. False if they are gone, or if the
  // offset lies in the future.
  bool readFrom(uint64_t offset, std::string& out) const {
    if (offset < begin() || offset > end_) return false;
    size_t n = end_ - offset;
    size_t start = offset % ring_.size();
    size_t first = std::min(n, ring_.size() - start);
    out.append(ring_, start, first);
    out.append(ring_, 0, n - first);
    return true;
  }

  uint64_t begin() const { return end_ > ring_.size() ? end_ - ring_.size() : 0; }
  uint64_t end() const { return end_; }  // total bytes ever written = leader offset

 private:
  std::string ring_;
  uint64_t end_ = 0;
};
