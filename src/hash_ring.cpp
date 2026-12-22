#include "hash_ring.h"

#include <algorithm>

#include "hash.h"

void HashRing::addNode(const std::string& name) {
  size_t index = nodes_.size();
  nodes_.push_back(name);
  for (int i = 0; i < vnodes_; ++i) {
    points_.push_back({hash64(name + "#" + std::to_string(i)), index});
  }
  // On equal hashes the name decides, so the order in which nodes were added
  // can never change where a key lives.
  std::sort(points_.begin(), points_.end(), [this](const Point& a, const Point& b) {
    return a.hash != b.hash ? a.hash < b.hash : nodes_[a.node] < nodes_[b.node];
  });
}

size_t HashRing::nodeFor(std::string_view key) const {
  uint64_t h = hash64(key);
  auto it = std::lower_bound(points_.begin(), points_.end(), h,
                             [](const Point& p, uint64_t value) { return p.hash < value; });
  return it == points_.end() ? points_.front().node : it->node;  // past the last point: wrap around
}
