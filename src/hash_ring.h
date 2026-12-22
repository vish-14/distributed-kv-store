#pragma once
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

// Consistent hashing. Each node owns `vnodes` points on a 64-bit ring, and a key
// belongs to the first point at or after its own hash. A new node only takes
// over the arcs in front of its points, so only about 1/N of the keys move.
class HashRing {
 public:
  explicit HashRing(int vnodes) : vnodes_(vnodes) {}

  void addNode(const std::string& name);
  size_t nodeFor(std::string_view key) const;  // index into nodes(); needs at least one node
  const std::vector<std::string>& nodes() const { return nodes_; }

 private:
  struct Point {
    uint64_t hash;
    size_t node;
  };
  int vnodes_;
  std::vector<std::string> nodes_;
  std::vector<Point> points_;  // sorted by hash
};
