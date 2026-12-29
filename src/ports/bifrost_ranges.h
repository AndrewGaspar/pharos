#pragma once
// Address ranges that are looked up on every recorded call and change only when a heap is made or destroyed.
// Readers take no lock: they search a sorted list that is never changed, only replaced. Replaced lists are kept,
// because a reader may still be in one; that is a few kilobytes for the dozen or so heaps these games make.
// Ranges can lie among each other: vkd3d-proton's handles for the CPU are no plain addresses, and the 512 of one heap (16 KB) held the only one of
// another (measured, 29 December 2026). An address belongs to the range from whose start it is a whole number of steps away.
#include <windows.h>

#include <algorithm>
#include <atomic>
#include <memory>
#include <mutex>
#include <vector>

namespace bifrost {
template <class T>
class Ranges {
 public:
  struct Item {
    UINT64 start, bytes;
    T value;
    UINT64 within{};    // the bits below a step
    UINT64 furthest{};  // where this range and all before it end
  };
  // The range that holds `address`, or null. It stays readable; what `value` points at lives as long as its heap.
  const Item* find(UINT64 address) const {
    const auto* list = current.load(std::memory_order_acquire);
    if (!list) return nullptr;
    auto i = std::upper_bound(list->begin(), list->end(), address,
                              [](UINT64 a, const Item& item) { return a < item.start; });
    while (i != list->begin() && address < (--i)->furthest)
      if (address - i->start < i->bytes && !((address - i->start) & i->within)) return &*i;
    return nullptr;
  }
  void add(UINT64 start, UINT64 bytes, T value, UINT64 step = 1) {
    const Item item{start, bytes, value, step & (step - 1) ? 0 : step - 1};
    std::lock_guard guard(writers);
    auto next = copy();
    auto at = place(*next, start);
    if (at != next->end() && at->start == start)
      *at = item;
    else
      next->insert(at, item);
    publish(std::move(next));
  }
  // Only the entry that `value` belongs to: a new heap may already be at the same address.
  void remove(UINT64 start, const T& value) {
    std::lock_guard guard(writers);
    auto next = copy();
    auto at = place(*next, start);
    if (at == next->end() || at->start != start || !(at->value == value)) return;
    next->erase(at);
    publish(std::move(next));
  }

 private:
  using List = std::vector<Item>;
  std::unique_ptr<List> copy() const {
    const auto* old = current.load(std::memory_order_relaxed);
    return old ? std::make_unique<List>(*old) : std::make_unique<List>();
  }
  static typename List::iterator place(List& list, UINT64 start) {
    return std::lower_bound(list.begin(), list.end(), start, [](const Item& item, UINT64 a) { return item.start < a; });
  }
  void publish(std::unique_ptr<List> next) {
    UINT64 furthest = 0;
    for (auto& i : *next) i.furthest = furthest = std::max(furthest, i.start + i.bytes);
    current.store(next.get(), std::memory_order_release);
    lists.push_back(std::move(next));
  }
  std::atomic<const List*> current{};
  std::mutex writers;
  std::vector<std::unique_ptr<List>> lists;
};
}  // namespace bifrost
