#pragma once

// Differential harness: runs every operation on the engine and on the
// oracle and reports the first place they disagree. Kept separate from the
// fuzzer so any driver can reuse it.
//
// Failures are returned as strings rather than asserted so the tests still
// verify under -DNDEBUG and can print a reproducing seed and the last few
// operations.
#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <limits>
#include <string>
#include <vector>

#include "engine/book.hpp"
#include "engine/command.hpp"
#include "engine/replay.hpp"
#include "oracle.hpp"

namespace diff {

using engine::OrderId;
using engine::Price;
using engine::Qty;
using engine::Side;
using engine::TimeInForce;

// splitmix64. Hand-rolled because <random>'s distributions are not
// specified to produce the same sequence across standard libraries, and a
// seed that only reproduces on one machine is not a reproducible seed.
class Rng {
 public:
  explicit Rng(std::uint64_t seed) : state_(seed) {}
  std::uint64_t next() {
    std::uint64_t z = (state_ += 0x9E3779B97F4A7C15ull);
    z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ull;
    z = (z ^ (z >> 27)) * 0x94D049BB133111EBull;
    return z ^ (z >> 31);
  }
  std::uint64_t below(std::uint64_t n) { return next() % n; }

 private:
  std::uint64_t state_;
};

// Unknown is a command whose kind byte is not one of the four (ADR-011).
// The engine's entry points take no kind, so it goes in through
// replay::apply, and raw_kind is the byte it carries.
enum class Kind : std::uint8_t { Limit, Market, Cancel, Modify, Unknown };

struct Op {
  Kind kind = Kind::Limit;
  std::uint8_t raw_kind = 0;  // Unknown only
  OrderId id = 0;
  Side side = Side::Buy;
  Price price = 0;
  Qty qty = 0;
  std::uint32_t account = 0;
  TimeInForce tif = TimeInForce::GTC;
};

inline std::string describe(const Op& op) {
  static const char* kinds[] = {"limit", "market", "cancel", "modify", "unknown"};
  static const char* sides[] = {"buy", "sell"};
  static const char* tifs[] = {"GTC", "IOC", "FOK"};
  const unsigned side = static_cast<unsigned>(op.side);
  const unsigned tif = static_cast<unsigned>(op.tif);
  char side_text[16];
  char tif_text[16];
  if (side < 2) std::snprintf(side_text, sizeof side_text, "%s", sides[side]);
  else std::snprintf(side_text, sizeof side_text, "invalid(%u)", side);
  if (tif < 3) std::snprintf(tif_text, sizeof tif_text, "%s", tifs[tif]);
  else std::snprintf(tif_text, sizeof tif_text, "invalid(%u)", tif);
  char buf[160];
  if (op.kind == Kind::Unknown) {
    std::snprintf(buf, sizeof buf, "unknown kind=%u id=%llu", static_cast<unsigned>(op.raw_kind),
                  static_cast<unsigned long long>(op.id));
    return buf;
  }
  std::snprintf(buf, sizeof buf, "%s id=%llu side=%s price=%lld qty=%u acct=%u tif=%s",
                kinds[static_cast<int>(op.kind)], static_cast<unsigned long long>(op.id), side_text,
                static_cast<long long>(op.price), op.qty, op.account, tif_text);
  return buf;
}

// Counts of the interesting paths taken, so a run can show it was not
// vacuous (a fuzzer that never self-trades proves nothing about STP).
// `rejected` is an order the book refused for a zero quantity or a duplicate
// id. The bad_* counts are commands that are not valid at all (ADR-011): a
// side, a time in force or a kind that does not exist.
struct Stats {
  std::uint64_t ops = 0, trades = 0, stp = 0, fok_rejected = 0, pool_exhausted = 0;
  std::uint64_t modify_ok = 0, cancel_ok = 0, rejected = 0, modify_crossing_rejected = 0;
  std::uint64_t bad_side = 0, bad_tif = 0, bad_kind = 0;
  // FOK orders for which the oracle could reach 2^32 lots or more.
  std::uint64_t fok_wide = 0;

  void add(const Stats& o) {
    ops += o.ops; trades += o.trades; stp += o.stp; fok_rejected += o.fok_rejected;
    pool_exhausted += o.pool_exhausted; modify_ok += o.modify_ok; cancel_ok += o.cancel_ok;
    rejected += o.rejected;
    modify_crossing_rejected += o.modify_crossing_rejected;
    bad_side += o.bad_side; bad_tif += o.bad_tif; bad_kind += o.bad_kind;
    fok_wide += o.fok_wide;
  }
};

class Pair {
 public:
  explicit Pair(engine::Index capacity) : book(capacity), ref(capacity) {}

  engine::Book book;
  oracle::Oracle ref;
  Stats stats;
  // One result reused for every command, so a stale field or an unreleased
  // trade left from the previous command shows up as a divergence.
  engine::Book::AddResult result;

  // Empty string means the engine and the oracle agreed on this operation.
  std::string apply(const Op& op) {
    ++stats.ops;
    switch (op.kind) {
      case Kind::Limit:
        if (op.tif == TimeInForce::FOK && op.qty != 0 && !ref.has(op.id) &&
            ref.fillable(op.side, op.price, op.account) > std::numeric_limits<Qty>::max()) {
          ++stats.fok_wide;
        }
        book.add_limit_order(result, op.id, op.side, op.price, op.qty, op.account, op.tif);
        return compare_add(op, result, ref.add_limit(op.id, op.side, op.price, op.qty, op.account, op.tif));
      case Kind::Market:
        book.add_market_order(result, op.id, op.side, op.qty, op.account);
        return compare_add(op, result, ref.add_market(op.id, op.side, op.qty, op.account));
      case Kind::Cancel: {
        bool a = book.cancel_order(op.id);
        bool b = ref.cancel(op.id);
        if (a != b) return flag("cancel", a, b);
        stats.cancel_ok += a;
        return {};
      }
      case Kind::Modify: {
        bool a = book.modify_order(op.id, op.price, op.qty);
        bool b = ref.modify(op.id, op.price, op.qty);
        if (a != b) return flag("modify", a, b);
        stats.modify_ok += a;
        // A valid modify of a resting order that fails can only have been
        // refused for crossing.
        stats.modify_crossing_rejected += !a && op.qty > 0 && ref.has(op.id);
        return {};
      }
      case Kind::Unknown: {
        // The oracle has no entry point for a kind that does not exist, so
        // it is not called: its state is the reference. The book has to
        // refuse the command and leave itself as it was, including its next
        // seq_no, which the next trade or resting order would expose.
        ++stats.bad_kind;
        engine::Command c;
        c.kind = static_cast<engine::CommandKind>(op.raw_kind);
        c.id = op.id;
        const engine::replay::Outcome o = engine::replay::apply(book, c, result);
        if (o.ok || o.resting_qty != 0 || o.stp_rejected || o.pool_exhausted || result.accepted ||
            !result.trades.empty()) {
          return "a command with an unknown kind had an effect";
        }
        return {};
      }
    }
    return {};
  }

  // Structural invariants, then a full book comparison.
  std::string check_state() {
    if (const char* v = book.invariant_violation()) return std::string("invariant: ") + v;

    auto a = book.snapshot();
    auto b = ref.snapshot();
    if (a.size() != b.size()) {
      return "resting order count engine=" + std::to_string(a.size()) +
             " oracle=" + std::to_string(b.size());
    }
    for (std::size_t i = 0; i < a.size(); ++i) {
      bool same = a[i].side == b[i].side && a[i].price == b[i].price &&
                  a[i].order_id == b[i].order_id && a[i].qty == b[i].qty &&
                  a[i].account == b[i].account && a[i].seq_no == b[i].seq_no;
      if (!same) {
        char buf[256];
        std::snprintf(buf, sizeof buf,
                      "book[%zu] engine{id=%llu px=%lld qty=%u acct=%u seq=%llu} "
                      "oracle{id=%llu px=%lld qty=%u acct=%u seq=%llu}",
                      i, (unsigned long long)a[i].order_id, (long long)a[i].price, a[i].qty,
                      a[i].account, (unsigned long long)a[i].seq_no,
                      (unsigned long long)b[i].order_id, (long long)b[i].price, b[i].qty,
                      b[i].account, (unsigned long long)b[i].seq_no);
        return buf;
      }
    }
    return {};
  }

 private:
  static std::string flag(const char* what, bool engine_v, bool oracle_v) {
    return std::string(what) + " result engine=" + (engine_v ? "true" : "false") +
           " oracle=" + (oracle_v ? "true" : "false");
  }

  template <typename E, typename O>
  std::string compare_add(const Op& op, const E& a, const O& b) {
    if (!a.accepted) {
      if (static_cast<unsigned>(op.side) > 1) ++stats.bad_side;
      else if (op.kind == Kind::Limit && static_cast<unsigned>(op.tif) > 2) ++stats.bad_tif;
      else ++stats.rejected;
    }
    if (a.stp_rejected) ++stats.stp;
    if (a.pool_exhausted) ++stats.pool_exhausted;
    if (op.tif == TimeInForce::FOK && op.kind == Kind::Limit && a.accepted && a.trades.empty()) {
      ++stats.fok_rejected;
    }
    stats.trades += a.trades.size();

    if (a.accepted != b.accepted) return flag("accepted", a.accepted, b.accepted);
    if (a.stp_rejected != b.stp_rejected) return flag("stp_rejected", a.stp_rejected, b.stp_rejected);
    if (a.pool_exhausted != b.pool_exhausted) {
      return flag("pool_exhausted", a.pool_exhausted, b.pool_exhausted);
    }
    if (a.resting_qty != b.resting_qty) {
      return "resting_qty engine=" + std::to_string(a.resting_qty) +
             " oracle=" + std::to_string(b.resting_qty);
    }
    if (a.trades.size() != b.trades.size()) {
      return "trade count engine=" + std::to_string(a.trades.size()) +
             " oracle=" + std::to_string(b.trades.size());
    }
    for (std::size_t i = 0; i < a.trades.size(); ++i) {
      const auto& x = a.trades[i];
      const auto& y = b.trades[i];
      bool same = x.maker_order_id == y.maker_order_id && x.taker_order_id == y.taker_order_id &&
                  x.price == y.price && x.qty == y.qty && x.trade_id == y.trade_id &&
                  x.seq_no == y.seq_no;
      if (!same) {
        char buf[256];
        std::snprintf(buf, sizeof buf,
                      "trade[%zu] engine{maker=%llu taker=%llu px=%lld qty=%u tid=%llu seq=%llu} "
                      "oracle{maker=%llu taker=%llu px=%lld qty=%u tid=%llu seq=%llu}",
                      i, (unsigned long long)x.maker_order_id, (unsigned long long)x.taker_order_id,
                      (long long)x.price, x.qty, (unsigned long long)x.trade_id,
                      (unsigned long long)x.seq_no, (unsigned long long)y.maker_order_id,
                      (unsigned long long)y.taker_order_id, (long long)y.price, y.qty,
                      (unsigned long long)y.trade_id, (unsigned long long)y.seq_no);
        return buf;
      }
    }
    return {};
  }
};

// What the generator draws. Default is what the seeds in ctest, CI and the
// golden journal were produced with, and its draws must not change. Boundary
// mixes in the values where a 32-bit sum or compare behaves differently from
// a 64-bit one: 1, powers of two and their neighbours, and the top of the
// range. Invalid turns about one command in ten into one that is not valid:
// a side, a time in force or a kind that does not exist (ADR-011).
enum class Profile : std::uint8_t { Default, Boundary, Invalid };

inline std::vector<Qty> boundary_quantities() {
  constexpr Qty kMax = std::numeric_limits<Qty>::max();
  std::vector<Qty> v = {1, kMax - 1, kMax};
  for (int k = 1; k < 32; ++k) {
    const Qty p = Qty{1} << k;
    v.push_back(p - 1);
    v.push_back(p);
    v.push_back(p + 1);
  }
  std::sort(v.begin(), v.end());
  v.erase(std::unique(v.begin(), v.end()), v.end());
  return v;
}

// Random operation stream. Prices sit in a narrow band so levels collide
// and orders cross constantly; four accounts make self-trades common; ids
// are mostly fresh, sometimes reused (duplicates, reuse after a fill), and
// cancels and modifies mostly target recently issued ids, which are often
// already gone.
class Generator {
 public:
  explicit Generator(std::uint64_t seed, Profile profile = Profile::Default)
      : rng_(seed), profile_(profile) {
    if (profile_ == Profile::Boundary) boundary_ = boundary_quantities();
  }

  Op next() {
    Op op;
    op.account = 1 + static_cast<std::uint32_t>(rng_.below(4));
    op.side = rng_.below(2) ? Side::Buy : Side::Sell;
    std::uint64_t r = rng_.below(100);

    if (r < 62) {
      op.kind = r < 56 ? Kind::Limit : Kind::Market;
      op.tif = r < 40 ? TimeInForce::GTC : r < 48 ? TimeInForce::IOC : TimeInForce::FOK;
      if (op.kind == Kind::Market) op.tif = TimeInForce::IOC;
      op.id = fresh_or_reused();
      op.price = pick_price();
      op.qty = quantity(8);
      remember(op.id, op.price);
    } else if (r < 79) {
      op.kind = Kind::Cancel;
      op.id = issued_.empty() ? 0 : issued_[pick_known()];
    } else if (r < 97) {
      op.kind = Kind::Modify;
      std::size_t k = pick_known();
      op.id = issued_.empty() ? 0 : issued_[k];
      op.price = (!issued_.empty() && rng_.below(10) < 4) ? price_[k] : pick_price();
      op.qty = quantity(10);
      if (!issued_.empty()) price_[k] = op.price;
    } else {
      std::uint64_t which = rng_.below(3);
      if (which == 0) {
        op.kind = Kind::Limit;
        op.id = fresh_or_reused();
        op.price = pick_price();
        op.qty = 0;
      } else if (which == 1) {
        op.kind = Kind::Modify;
        op.id = issued_.empty() ? 0 : issued_[pick_known()];
        op.price = pick_price();
        op.qty = 0;
      } else {
        op.kind = Kind::Limit;
        op.id = issued_.empty() ? 1 : issued_[pick_known()];
        op.price = pick_price();
        op.qty = quantity(8);
      }
    }
    if (profile_ == Profile::Invalid) spoil(op);
    return op;
  }

 private:
  // Makes an operation that is not valid out of one that is, about one time
  // in ten. A side or a time in force is only spoiled on a command that
  // carries one; a cancel or a modify has neither, so those take the kind.
  // The id was already issued, so a later operation can name it: the book
  // must not have remembered it.
  void spoil(Op& op) {
    if (rng_.below(100) >= 10) return;
    const std::uint64_t which = rng_.below(3);
    if (which == 0 && (op.kind == Kind::Limit || op.kind == Kind::Market)) {
      op.side = static_cast<Side>(2 + rng_.below(254));
    } else if (which == 1 && op.kind == Kind::Limit) {
      op.tif = static_cast<TimeInForce>(3 + rng_.below(253));
    } else if (which == 2) {
      const std::uint64_t v = rng_.below(252);  // 0, then 5 to 255: not 1 to 4
      op.kind = Kind::Unknown;
      op.raw_kind = static_cast<std::uint8_t>(v == 0 ? 0 : v + 4);
    }
  }

  // A quantity of 1..span from one draw, which is all the Default profile
  // does. Boundary replaces half of them with a value from boundary_.
  Qty quantity(std::uint64_t span) {
    if (profile_ == Profile::Boundary && rng_.below(100) < 50) {
      return boundary_[static_cast<std::size_t>(rng_.below(boundary_.size()))];
    }
    return 1 + static_cast<Qty>(rng_.below(span));
  }

  Price pick_price() {
    if (rng_.below(100) < 5) return 80 + static_cast<Price>(rng_.below(41));
    return 95 + static_cast<Price>(rng_.below(11));
  }

  OrderId fresh_or_reused() {
    if (!issued_.empty() && rng_.below(100) < 4) return issued_[pick_known()];
    return ++next_id_;
  }

  std::size_t pick_known() {
    if (issued_.empty()) return 0;
    std::size_t n = issued_.size();
    if (rng_.below(100) < 85) {
      std::size_t window = n < 64 ? n : 64;
      return n - 1 - static_cast<std::size_t>(rng_.below(window));
    }
    return static_cast<std::size_t>(rng_.below(n));
  }

  void remember(OrderId id, Price price) {
    issued_.push_back(id);
    price_.push_back(price);
  }

  Rng rng_;
  Profile profile_;
  std::vector<Qty> boundary_;
  OrderId next_id_ = 0;
  std::vector<OrderId> issued_;
  std::vector<Price> price_;
};

}  // namespace diff
