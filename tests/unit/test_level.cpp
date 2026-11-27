// level_append and level_unlink on their own: the ends of the level, the
// links in both directions, and the links of an order that has just left.
// The differential tests read the book through next_idx alone, so the back
// links, the level's ends and the reset of an unlinked order are held here.
//
// CHECK instead of assert so a Release build (-DNDEBUG) still verifies.
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <vector>

#include "engine/level.hpp"
#include "engine/pool.hpp"
#include "engine/types.hpp"

#define CHECK(c)                                                                 \
  do {                                                                           \
    if (!(c)) {                                                                  \
      std::fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #c); \
      std::abort();                                                              \
    }                                                                            \
  } while (0)

using namespace engine;

namespace {

struct Rig {
  FixedPool<Order> pool{8};
  Level level;

  Index append() {
    Order o{};
    o.next_idx = kNilIndex;
    o.prev_idx = kNilIndex;
    const Index idx = pool.allocate(o).index();
    level_append(level, pool, idx);
    return idx;
  }

  // The order indices front to back, followed through next_idx.
  std::vector<Index> forward() const {
    std::vector<Index> out;
    for (Index i = level.head; i != kNilIndex; i = pool.unchecked(i).next_idx) out.push_back(i);
    return out;
  }

  // The same, back to front, followed through prev_idx.
  std::vector<Index> backward() const {
    std::vector<Index> out;
    for (Index i = level.tail; i != kNilIndex; i = pool.unchecked(i).prev_idx) out.push_back(i);
    return out;
  }

  // The walk from the back is the walk from the front, reversed.
  bool consistent() const {
    std::vector<Index> back = backward();
    const std::vector<Index> front = forward();
    return std::vector<Index>(back.rbegin(), back.rend()) == front;
  }
};

void appending_to_an_empty_level_sets_both_ends() {
  Rig r;
  CHECK(r.level.head == kNilIndex && r.level.tail == kNilIndex);
  const Index a = r.append();
  CHECK(r.level.head == a && r.level.tail == a);
  CHECK(r.pool.unchecked(a).prev_idx == kNilIndex && r.pool.unchecked(a).next_idx == kNilIndex);
}

void appends_queue_in_arrival_order_and_link_both_ways() {
  Rig r;
  const Index a = r.append();
  const Index b = r.append();
  const Index c = r.append();
  CHECK(r.level.head == a && r.level.tail == c);
  CHECK((r.forward() == std::vector<Index>{a, b, c}));
  CHECK((r.backward() == std::vector<Index>{c, b, a}));
  CHECK(r.pool.unchecked(a).prev_idx == kNilIndex);
  CHECK(r.pool.unchecked(c).next_idx == kNilIndex);
}

// Front, middle and back of three, and the only order of a level.
void unlinking_any_position_closes_the_gap() {
  for (int which = 0; which < 3; ++which) {
    Rig r;
    const Index order[3] = {r.append(), r.append(), r.append()};
    level_unlink(r.level, r.pool, order[which]);

    std::vector<Index> expected;
    for (int i = 0; i < 3; ++i) {
      if (i != which) expected.push_back(order[i]);
    }
    CHECK(r.forward() == expected);
    CHECK(r.consistent());
    CHECK(r.level.head == expected.front() && r.level.tail == expected.back());
    CHECK(r.pool.unchecked(expected.front()).prev_idx == kNilIndex);
    CHECK(r.pool.unchecked(expected.back()).next_idx == kNilIndex);
  }

  Rig only;
  const Index a = only.append();
  level_unlink(only.level, only.pool, a);
  CHECK(only.level.head == kNilIndex && only.level.tail == kNilIndex);
}

// The caller may append the order again at once, so both of its links are
// nil when it leaves, whichever position it left from.
void an_unlinked_order_has_no_links() {
  for (int which = 0; which < 3; ++which) {
    Rig r;
    const Index order[3] = {r.append(), r.append(), r.append()};
    level_unlink(r.level, r.pool, order[which]);
    CHECK(r.pool.unchecked(order[which]).prev_idx == kNilIndex);
    CHECK(r.pool.unchecked(order[which]).next_idx == kNilIndex);
  }
}

// A modify that keeps the price is an unlink and an append on the same level.
void an_unlinked_order_appended_again_goes_to_the_back() {
  Rig r;
  const Index a = r.append();
  const Index b = r.append();
  const Index c = r.append();
  level_unlink(r.level, r.pool, a);
  level_append(r.level, r.pool, a);
  CHECK((r.forward() == std::vector<Index>{b, c, a}));
  CHECK(r.consistent());
  level_unlink(r.level, r.pool, c);
  level_append(r.level, r.pool, c);
  CHECK((r.forward() == std::vector<Index>{b, a, c}));
  CHECK(r.consistent());
  CHECK(r.level.head == b && r.level.tail == c);
}

}  // namespace

int main() {
  appending_to_an_empty_level_sets_both_ends();
  appends_queue_in_arrival_order_and_link_both_ways();
  unlinking_any_position_closes_the_gap();
  an_unlinked_order_has_no_links();
  an_unlinked_order_appended_again_goes_to_the_back();
  std::puts("level ok");
}
