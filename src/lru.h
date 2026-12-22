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

  void pushFront(LruLink* n) {
    n->prev = &head_;
    n->next_lru = head_.next_lru;
    head_.next_lru->prev = n;
    head_.next_lru = n;
  }

  void remove(LruLink* n) {
    n->prev->next_lru = n->next_lru;
    n->next_lru->prev = n->prev;
    n->prev = n->next_lru = nullptr;
  }

  void touch(LruLink* n) {
    remove(n);
    pushFront(n);
  }

  // Least recently used entry, or nullptr if the list is empty.
  LruLink* back() { return head_.prev == &head_ ? nullptr : head_.prev; }

  void clear() { head_.prev = head_.next_lru = &head_; }

 private:
  LruLink head_;  // sentinel: the list is circular, so no operation has a null case
};
