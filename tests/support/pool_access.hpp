#pragma once

// Writes to the free list of a FixedPool. No member function can leave the
// list with a link outside the slots or in a loop, so a test of the code that
// has to tolerate one needs this. FixedPool names the struct as a friend.
#include "engine/pool.hpp"
#include "engine/types.hpp"

namespace engine {

struct FixedPoolAccess {
  template <typename Pool>
  static void set_free_head(Pool& pool, Index slot) {
    pool.free_head_ = slot;
  }

  // The slot has to be free: only then is its link the active union member.
  template <typename Pool>
  static void set_next_free(Pool& pool, Index slot, Index next) {
    pool.slots_[slot].next_free = next;
  }
};

}  // namespace engine
