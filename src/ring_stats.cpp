// Measures what happens to key placement when a 4th node joins 3 others.
#include <algorithm>
#include <cstdio>
#include <string>
#include <vector>

#include "hash.h"
#include "hash_ring.h"

int main() {
  constexpr int kKeys = 1000000;
  const std::vector<std::string> names = {"node1:6380", "node2:6380", "node3:6380", "node4:6380"};
  std::printf("%d keys, 3 -> 4 nodes, ideal share moved = 25.00%%\n\n", kKeys);
  std::printf("%-14s %8s %14s %22s\n", "scheme", "moved", "moved old->old",
              "largest node / average");

  for (int vnodes : {1, 10, 40, 160, 640}) {
    HashRing before(vnodes), after(vnodes);
    for (int i = 0; i < 3; ++i) before.addNode(names[i]);
    for (int i = 0; i < 4; ++i) after.addNode(names[i]);
    int moved = 0, between_old = 0;
    std::vector<int> load(4);
    for (int i = 0; i < kKeys; ++i) {
      std::string key = "key:" + std::to_string(i);
      size_t a = before.nodeFor(key), b = after.nodeFor(key);
      ++load[b];
      moved += a != b;
      between_old += a != b && b != 3;
    }
    std::printf("%4d vnodes    %7.2f%% %14d %21.2fx\n", vnodes, 100.0 * moved / kKeys, between_old,
                *std::max_element(load.begin(), load.end()) * 4.0 / kKeys);
  }

  int moved = 0;
  for (int i = 0; i < kKeys; ++i) {
    uint64_t h = hash64("key:" + std::to_string(i));
    moved += h % 3 != h % 4;
  }
  std::printf("hash %% N       %7.2f%%\n", 100.0 * moved / kKeys);
}
