// Checks the oracle against expectations worked out by hand from
// docs/spec.md, with no engine logic involved. The differential tests are
// only as good as the oracle, so it gets its own scenarios before anything
// is diffed against it. Expected values come from the spec, not from running
// the engine, except where a test comment says the spec is silent.
//
// CHECK instead of assert so a Release build (-DNDEBUG) still verifies.
#include <cstdio>
#include <cstdlib>

#include "oracle.hpp"

#define CHECK(c)                                                                 \
  do {                                                                           \
    if (!(c)) {                                                                  \
      std::fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #c); \
      std::abort();                                                              \
    }                                                                            \
  } while (0)

using namespace oracle;

constexpr std::uint32_t A = 1;
constexpr std::uint32_t B = 2;
constexpr TimeInForce GTC = TimeInForce::GTC;
constexpr TimeInForce IOC = TimeInForce::IOC;
constexpr TimeInForce FOK = TimeInForce::FOK;

static void crossing_fills_at_makers_price_and_leaves_residual() {
  Oracle o(16);
  CHECK(o.add_limit(1, Side::Sell, 100, 10, B, GTC).resting_qty == 10);
  Result r = o.add_limit(2, Side::Buy, 105, 4, A, GTC);
  CHECK(r.accepted && r.resting_qty == 0);
  CHECK(r.trades.size() == 1);
  CHECK(r.trades[0].maker_order_id == 1 && r.trades[0].taker_order_id == 2);
  CHECK(r.trades[0].price == 100 && r.trades[0].qty == 4);
  auto s = o.snapshot();
  CHECK(s.size() == 1 && s[0].order_id == 1 && s[0].qty == 6 && s[0].seq_no == 0);
}

static void sweep_respects_price_then_time() {
  Oracle o(16);
  o.add_limit(1, Side::Sell, 102, 5, B, GTC);
  o.add_limit(2, Side::Sell, 100, 5, B, GTC);
  o.add_limit(3, Side::Sell, 101, 5, B, GTC);
  o.add_limit(4, Side::Sell, 100, 5, B, GTC);
  Result r = o.add_limit(5, Side::Buy, 102, 17, A, GTC);
  CHECK(r.trades.size() == 4);
  const OrderId makers[] = {2, 4, 3, 1};
  const Price prices[] = {100, 100, 101, 102};
  const Qty qtys[] = {5, 5, 5, 2};
  for (int i = 0; i < 4; ++i) {
    CHECK(r.trades[i].maker_order_id == makers[i]);
    CHECK(r.trades[i].price == prices[i]);
    CHECK(r.trades[i].qty == qtys[i]);
    CHECK(r.trades[i].trade_id == static_cast<std::uint64_t>(i));
  }
  auto s = o.snapshot();
  CHECK(s.size() == 1 && s[0].order_id == 1 && s[0].qty == 3);
}

static void self_trade_rejects_the_incoming_remainder() {
  Oracle o(16);
  o.add_limit(1, Side::Sell, 100, 3, A, GTC);
  o.add_limit(2, Side::Sell, 100, 3, B, GTC);
  Result r = o.add_limit(3, Side::Buy, 100, 5, A, GTC);
  CHECK(r.accepted && r.stp_rejected && r.trades.empty() && r.resting_qty == 0);
  CHECK(o.snapshot().size() == 2);

  o.add_limit(4, Side::Sell, 99, 2, B, GTC);
  r = o.add_limit(5, Side::Buy, 100, 5, A, GTC);
  CHECK(r.trades.size() == 1 && r.trades[0].maker_order_id == 4 && r.trades[0].qty == 2);
  CHECK(r.stp_rejected && r.resting_qty == 0);
  CHECK(o.snapshot().size() == 2);
}

static void fok_counts_only_liquidity_before_a_self_match() {
  Oracle o(16);
  o.add_limit(1, Side::Sell, 100, 3, B, GTC);
  o.add_limit(2, Side::Sell, 100, 3, A, GTC);
  Result r = o.add_limit(3, Side::Buy, 101, 5, A, FOK);
  CHECK(r.accepted && r.trades.empty() && r.resting_qty == 0);
  CHECK(o.snapshot().size() == 2 && o.snapshot()[0].qty == 3);

  r = o.add_limit(4, Side::Buy, 101, 3, A, FOK);
  CHECK(r.trades.size() == 1 && r.trades[0].maker_order_id == 1);
  CHECK(o.snapshot().size() == 1 && o.snapshot()[0].order_id == 2);
}

static void fok_fills_across_levels_when_enough() {
  Oracle o(16);
  o.add_limit(1, Side::Sell, 100, 2, B, GTC);
  o.add_limit(2, Side::Sell, 101, 2, B, GTC);
  Result r = o.add_limit(3, Side::Buy, 101, 4, A, FOK);
  CHECK(r.trades.size() == 2 && r.trades[1].price == 101);
  CHECK(o.snapshot().empty());
}

static void ioc_and_market_never_rest() {
  Oracle o(16);
  o.add_limit(1, Side::Sell, 100, 3, B, GTC);
  Result r = o.add_limit(2, Side::Buy, 100, 5, A, IOC);
  CHECK(r.trades.size() == 1 && r.trades[0].qty == 3 && r.resting_qty == 0);
  CHECK(o.snapshot().empty());

  r = o.add_market(3, Side::Buy, 4, A);
  CHECK(r.accepted && r.trades.empty() && r.resting_qty == 0);

  o.add_limit(4, Side::Buy, 90, 1, A, GTC);
  r = o.add_market(5, Side::Sell, 2, B);
  CHECK(r.trades.size() == 1 && r.trades[0].price == 90 && r.trades[0].qty == 1);
  CHECK(o.snapshot().empty());
}

static void modify_priority_rules() {
  Oracle o(16);
  o.add_limit(1, Side::Buy, 100, 5, A, GTC);
  o.add_limit(2, Side::Buy, 100, 5, A, GTC);
  o.add_limit(3, Side::Buy, 100, 5, A, GTC);

  CHECK(o.modify(1, 100, 3));
  auto s = o.snapshot();
  CHECK(s[0].order_id == 1 && s[0].qty == 3 && s[0].seq_no == 0);

  CHECK(o.modify(1, 100, 4));
  s = o.snapshot();
  CHECK(s[0].order_id == 2 && s[1].order_id == 3 && s[2].order_id == 1);
  CHECK(s[2].seq_no == 4);

  CHECK(o.modify(2, 101, 5));
  s = o.snapshot();
  CHECK(s[0].order_id == 2 && s[0].price == 101 && s[0].seq_no == 5);
  CHECK(s[1].order_id == 3 && s[2].order_id == 1);

  CHECK(o.modify(3, 100, 5));
  s = o.snapshot();
  CHECK(s[1].order_id == 3 && s[2].order_id == 1);

  CHECK(o.modify(3, 100, 6));
  s = o.snapshot();
  CHECK(s[1].order_id == 1 && s[2].order_id == 3 && s[2].seq_no == 7);
}

static void rejections_leave_state_alone() {
  Oracle o(16);
  o.add_limit(1, Side::Buy, 100, 5, A, GTC);
  CHECK(!o.add_limit(2, Side::Buy, 100, 0, A, GTC).accepted);
  CHECK(!o.add_limit(1, Side::Sell, 90, 5, B, GTC).accepted);
  CHECK(o.snapshot().size() == 1 && o.snapshot()[0].qty == 5);
  CHECK(!o.cancel(99));
  CHECK(!o.modify(99, 100, 1));
  CHECK(!o.modify(1, 100, 0));
  CHECK(o.snapshot()[0].qty == 5);
  CHECK(o.cancel(1));
  CHECK(!o.cancel(1));
  CHECK(!o.modify(1, 100, 1));

  o.add_limit(10, Side::Sell, 100, 1, B, GTC);
  o.add_limit(11, Side::Buy, 100, 1, A, GTC);
  CHECK(o.add_limit(10, Side::Sell, 100, 1, B, GTC).accepted);
}

static void capacity_exhaustion_is_a_clean_rejection() {
  Oracle o(2);
  CHECK(o.add_limit(1, Side::Buy, 100, 5, A, GTC).resting_qty == 5);
  CHECK(o.add_limit(2, Side::Buy, 99, 5, A, GTC).resting_qty == 5);
  Result r = o.add_limit(3, Side::Buy, 98, 5, A, GTC);
  CHECK(r.accepted && r.pool_exhausted && r.resting_qty == 0);
  CHECK(o.snapshot().size() == 2);
  CHECK(o.cancel(1));
  r = o.add_limit(4, Side::Buy, 97, 5, A, GTC);
  CHECK(r.resting_qty == 5 && !r.pool_exhausted);
}

// ADR-009: every command takes the next seq_no, whether or not it changes
// anything, and a trade carries the seq_no of the command that caused it.
static void every_command_takes_a_sequence_number() {
  Oracle o(16);
  o.add_limit(1, Side::Sell, 100, 1, B, GTC);                   // seq 0
  Result r = o.add_limit(2, Side::Buy, 100, 1, A, IOC);         // seq 1
  CHECK(r.trades[0].trade_id == 0 && r.trades[0].seq_no == 1);
  o.add_limit(3, Side::Sell, 100, 1, B, GTC);                   // seq 2
  CHECK(o.snapshot()[0].seq_no == 2);
  r = o.add_limit(4, Side::Buy, 100, 1, A, IOC);                // seq 3
  CHECK(r.trades[0].trade_id == 1 && r.trades[0].seq_no == 3);

  // None of these changes the book, and each still takes a number.
  CHECK(!o.cancel(99));                                         // seq 4
  CHECK(!o.modify(99, 100, 1));                                 // seq 5
  CHECK(!o.add_limit(5, Side::Buy, 100, 0, A, GTC).accepted);   // seq 6
  o.add_limit(6, Side::Buy, 90, 1, A, GTC);                     // seq 7
  CHECK(o.snapshot()[0].seq_no == 7);

  // One command's trades share its number.
  o.add_limit(7, Side::Sell, 100, 1, B, GTC);                   // seq 8
  o.add_limit(8, Side::Sell, 101, 1, B, GTC);                   // seq 9
  r = o.add_limit(9, Side::Buy, 101, 2, A, GTC);                // seq 10
  CHECK(r.trades.size() == 2);
  CHECK(r.trades[0].seq_no == 10 && r.trades[1].seq_no == 10);
  CHECK(r.trades[0].trade_id + 1 == r.trades[1].trade_id);
}

// ADR-011: a side or time in force that does not exist is not a command, so
// it changes nothing and does not take a seq_no.
static void an_invalid_side_or_time_in_force_takes_no_sequence_number() {
  Oracle o(16);
  const Side bad_side = static_cast<Side>(2);
  const TimeInForce bad_tif = static_cast<TimeInForce>(3);
  CHECK(!o.add_limit(1, bad_side, 100, 1, A, GTC).accepted);        // no number
  CHECK(!o.add_limit(2, Side::Buy, 100, 1, A, bad_tif).accepted);   // no number
  CHECK(!o.add_market(3, bad_side, 1, A).accepted);                 // no number
  CHECK(o.snapshot().empty());
  o.add_limit(4, Side::Buy, 100, 1, A, GTC);                        // seq 0
  CHECK(o.snapshot()[0].seq_no == 0);
  CHECK(!o.has(1) && !o.has(2) && !o.has(3));
}

// ADR-009: a modify that would trade is refused and leaves the order where
// it was. Touching the opposite best counts as crossing.
static void modify_that_would_cross_is_rejected() {
  Oracle o(16);
  o.add_limit(1, Side::Buy, 100, 5, A, GTC);
  o.add_limit(2, Side::Sell, 105, 5, B, GTC);

  CHECK(!o.modify(1, 106, 5));
  CHECK(!o.modify(1, 105, 5));
  CHECK(!o.modify(2, 100, 5));
  auto s = o.snapshot();
  CHECK(s.size() == 2 && s[0].order_id == 1 && s[0].price == 100 && s[0].seq_no == 0);
  CHECK(s[1].order_id == 2 && s[1].price == 105 && s[1].seq_no == 1);

  CHECK(o.modify(1, 104, 5));
  CHECK(o.modify(2, 105, 5));  // already at 105, so only qty-equal: keeps its place
  CHECK(o.modify(2, 106, 5));
  s = o.snapshot();
  CHECK(s[0].price == 104 && s[1].price == 106 && s[1].seq_no == 7);

  // A resting order is never a reason to refuse a change on its own side.
  o.add_limit(3, Side::Buy, 103, 1, A, GTC);
  CHECK(o.modify(3, 102, 1));
}

int main() {
  crossing_fills_at_makers_price_and_leaves_residual();
  sweep_respects_price_then_time();
  self_trade_rejects_the_incoming_remainder();
  fok_counts_only_liquidity_before_a_self_match();
  fok_fills_across_levels_when_enough();
  ioc_and_market_never_rest();
  modify_priority_rules();
  rejections_leave_state_alone();
  capacity_exhaustion_is_a_clean_rejection();
  every_command_takes_a_sequence_number();
  an_invalid_side_or_time_in_force_takes_no_sequence_number();
  modify_that_would_cross_is_rejected();
  std::printf("oracle self-check: all passed\n");
  return 0;
}
