#pragma once

// Intrusive doubly linked list, most recently used at the front. The links live
// inside each entry, so moving or removing an entry needs no search and no
// allocation: every operation is O(1).
struct LruLink {
  LruLink* prev = nullptr;
  LruLink* next_lru = nullptr;
};

class LruList {
 public:
  LruList() { clear(); }
  LruList(const LruList&) = delete;
  LruList& operator=(const LruList&) = delete;

  void pushFront(LruLink*) {
    // TODO: insert between head_ and the current first node
  }

  void remove(LruLink*) {
    // TODO: join the two neighbours, then clear the links of n
  }

  void touch(LruLink*) {
    // TODO: make n the most recently used node
  }

  // Least recently used entry, or nullptr if the list is empty.
  LruLink* back() {
    return nullptr;  // TODO
  }

  void clear() { head_.prev = head_.next_lru = &head_; }

 private:
  LruLink head_;  // sentinel: the list is circular, so no operation has a null case
};
