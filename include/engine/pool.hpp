#pragma once

#include <cassert>
#include <cstdint>
#include <limits>
#include <type_traits>
#include <vector>

#include "types.hpp"

namespace engine {

// ADR-001. A handle survives across a free/reuse cycle only if its
// generation still matches the slot's current generation — a stale handle
// from before a free() fails validate() instead of silently aliasing
// whatever order now occupies that index.
class Handle {
 public:
  Handle() = default;

  bool valid() const { return value_ != kNil(); }
  Index index() const { return static_cast<Index>(value_ & 0xFFFFFFFFu); }
  std::uint32_t generation() const {
    return static_cast<std::uint32_t>(value_ >> 32);
  }

  friend bool operator==(Handle a, Handle b) { return a.value_ == b.value_; }
  friend bool operator!=(Handle a, Handle b) { return !(a == b); }

 private:
  template <typename, std::uint32_t>
  friend class FixedPool;  // only a pool may mint a handle into itself
  explicit Handle(std::uint64_t v) : value_(v) {}
  static constexpr std::uint64_t kNil() {
    return std::numeric_limits<std::uint64_t>::max();
  }

  std::uint64_t value_ = kNil();
};

// FixedPool<T>: pre-allocated, never resized after construction. No new/
// delete, ever — ADR-001. T occupies a union with the free-list link so a
// free slot costs nothing beyond what the slot already reserved; this only
// works because T's lifetime is never actually run (no ctor/dtor calls),
// which is why the pool is restricted to trivial T. Assigning to an inactive
// union member starts its lifetime only when its default constructor is
// trivial, so allocate() needs that of T as well.
//
// A slot's generation runs 0 .. MaxGen - 1 while the slot is in service. A
// slot freed at generation MaxGen - 1 is retired instead: its generation
// becomes MaxGen, it never returns to the free list, and no handle with that
// generation validates. The 32-bit counter therefore cannot wrap back to a
// value an old handle still carries. Retired slots are lost capacity, so
// the number a pool can hold is capacity() - retired_slots(). The default
// MaxGen is the largest the handle can carry; tests pick small ones.
//
// A slot is live from allocate() to free(). validate() accepts a handle only
// while its slot is live, so a handle rebuilt with handle_of() for a free
// slot does not validate and cannot put the slot on the free list again.
template <typename T, std::uint32_t MaxGen = std::numeric_limits<std::uint32_t>::max()>
class FixedPool {
  static_assert(MaxGen >= 1, "a slot needs at least one live generation");
  static_assert(std::is_trivially_copyable_v<T> &&
                    std::is_trivially_default_constructible_v<T> &&
                    std::is_trivially_destructible_v<T>,
                "FixedPool never constructs or destroys T — it treats slot "
                "memory as raw storage, so T must be safe to overwrite and "
                "discard without running a destructor, and its default "
                "constructor must be trivial for the assignment in "
                "allocate() to start its lifetime.");

 public:
  explicit FixedPool(Index capacity)
      : slots_(capacity), generation_(capacity, 0), live_(capacity, 0) {
    for (Index i = 0; i + 1 < capacity; ++i) slots_[i].next_free = i + 1;
    if (capacity > 0) slots_[capacity - 1].next_free = kNilIndex;
    free_head_ = capacity > 0 ? 0 : kNilIndex;
  }

  // Returns an invalid handle if the pool is exhausted. Callers must treat
  // that as a clean rejection — see conformance test for max-orders-reached
  // — not as a condition to retry or grow into.
  Handle allocate(const T& value) {
    if (free_head_ == kNilIndex) return Handle{};
    Index idx = free_head_;
    free_head_ = slots_[idx].next_free;
    slots_[idx].value = value;
    live_[idx] = 1;
    return make_handle(idx, generation_[idx]);
  }

  // Freeing an already-invalid handle is a no-op, not undefined behavior —
  // this is what lets cancel-of-already-cancelled (test 8) resolve as a
  // clean rejection at the caller instead of needing pool-level bookkeeping
  // to distinguish "never existed" from "already gone."
  void free(Handle h) {
    if (!validate(h)) return;
    Index idx = h.index();
    live_[idx] = 0;
    const std::uint32_t g = generation_[idx];
    if (g + 1 < MaxGen) {
      generation_[idx] = g + 1;
      slots_[idx].next_free = free_head_;
      free_head_ = idx;
    } else {
      generation_[idx] = MaxGen;
      ++retired_;
    }
  }

  T* get(Handle h) {
    return validate(h) ? &slots_[h.index()].value : nullptr;
  }
  const T* get(Handle h) const {
    return validate(h) ? &slots_[h.index()].value : nullptr;
  }

  // True for a handle to an order the pool holds now: its slot is live and
  // the generation is the slot's current one. A retired slot is never live.
  bool validate(Handle h) const {
    return h.valid() && h.index() < slots_.size() &&
           h.generation() == generation_[h.index()] && live_[h.index()] != 0;
  }

  // Direct access by raw index, skipping the generation check. Only for
  // code that already holds a validated handle for this call and is
  // walking an intrusive list through next_idx/prev_idx — those indices
  // only ever point at currently-occupied slots by construction (S8: a
  // slot can't be freed mid-traversal), so re-validating on every hop
  // would be pure overhead on the hot path.
  T& unchecked(Index idx) { return slots_[idx].value; }
  const T& unchecked(Index idx) const { return slots_[idx].value; }

  // Reconstructs the Handle for a raw index the caller already knows is
  // currently occupied (e.g. from walking an intrusive list, which only
  // tracks Index per ADR-004). free()/get() need a generation-checked
  // Handle, not a bare index -- this is the bridge between the two.
  // The slot's current generation is used as is, so the handle of a retired
  // slot carries MaxGen. Neither that handle nor the handle of a free slot
  // passes validate().
  Handle handle_of(Index idx) const {
    assert(idx < slots_.size());
    return make_handle(idx, generation_[idx]);
  }

  Index capacity() const { return static_cast<Index>(slots_.size()); }

  // Slots that reached MaxGen and left service for good.
  Index retired_slots() const { return retired_; }

  // O(capacity), for invariant checks only. Returns capacity + 1 if the
  // free list cycles or a link points outside the slots, so a corrupted list
  // reads as a violation instead of hanging the check or reading past the
  // slots.
  Index free_slots() const {
    Index n = 0;
    for (Index i = free_head_; i != kNilIndex; i = slots_[i].next_free) {
      if (i >= slots_.size() || ++n > slots_.size()) return static_cast<Index>(slots_.size()) + 1;
    }
    return n;
  }

 private:
  friend struct FixedPoolAccess;  // tests/support/pool_access.hpp


  static Handle make_handle(Index idx, std::uint32_t gen) {
    return Handle{(static_cast<std::uint64_t>(gen) << 32) | idx};
  }

  union Slot {
    Slot() : next_free(kNilIndex) {}
    T value;
    Index next_free;
  };

  std::vector<Slot> slots_;
  std::vector<std::uint32_t> generation_;
  std::vector<std::uint8_t> live_;
  Index free_head_ = kNilIndex;
  Index retired_ = 0;
};

}  // namespace engine
