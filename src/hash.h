#pragma once
#include <cstdint>
#include <string_view>

// FNV-1a followed by the MurmurHash3 finalizer. FNV alone mixes the high bits
// poorly for short, similar strings such as "node1#17", which would cluster
// points on the hash ring. The finalizer fixes that.
inline uint64_t hash64(std::string_view s, uint64_t seed = 0) {
  uint64_t h = 14695981039346656037ull ^ seed;
  for (unsigned char c : s) {
    h ^= c;
    h *= 1099511628211ull;
  }
  h ^= h >> 33;
  h *= 0xff51afd7ed558ccdull;
  h ^= h >> 33;
  h *= 0xc4ceb9fe1a85ec53ull;
  h ^= h >> 33;
  return h;
}
