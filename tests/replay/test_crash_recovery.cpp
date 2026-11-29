// Test 28: a process killed with SIGKILL at an arbitrary point leaves a
// journal that replays to the state an uninterrupted run reaches (ADR-010,
// ADR-012).
//
// A forked child runs the ingest loop, journal first and apply second, and
// counts each command in shared memory once it is applied. The parent waits
// until the count reaches a chosen number, kills the child, then replays what
// the child left on disk. The kill lands wherever the child happens to be, so
// across trials it falls between a journal write and its apply as well as
// between commands.
//
// What has to hold for every kill:
//   - the file is a byte prefix of the journal an uninterrupted run writes;
//   - every command the child counted is in it, and at most one more;
//   - replaying it gives the log and the book of an uninterrupted run
//     stopped after the same number of commands.
//
// CHECK instead of assert so a Release build (-DNDEBUG) still verifies.
#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <new>
#include <set>
#include <string>
#include <vector>

#include "command_stream.hpp"
#include "engine/replay.hpp"
#include "journal_loop.hpp"

#if defined(__unix__) || defined(__APPLE__)
#define HAVE_FORK 1
#include <sched.h>
#include <signal.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>
#endif

#define CHECK(c)                                                                 \
  do {                                                                           \
    if (!(c)) {                                                                  \
      std::fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #c); \
      std::abort();                                                              \
    }                                                                            \
  } while (0)

using namespace engine;

namespace {

// Small enough that the pool fills and the full-pool path is in the log.
constexpr Index kCapacity = 16;

// Far more commands than any kill target, so the child is still running when
// the parent gets to it.
constexpr std::size_t kCommands = 60000;
constexpr std::uint64_t kMaxTarget = 8000;
constexpr int kTrials = 40;
constexpr std::size_t kMinDistinct = 20;

// What an uninterrupted run holds after the first k commands.
void run_reference(const std::vector<Command>& cmds, std::size_t k, std::string& log, std::string& book_text) {
  Book book(kCapacity);
  Book::AddResult scratch;
  log.clear();
  for (std::size_t i = 0; i < k; ++i) {
    const replay::Outcome o = replay::apply(book, cmds[i], scratch);
    replay::append_events(log, i, cmds[i], o, scratch.trades);
  }
  book_text = replay::serialize_book(book);
}

// Offsets at which each record ends, header included.
std::vector<std::size_t> record_ends(const std::vector<Command>& cmds) {
  std::vector<std::size_t> ends{journal::kHeaderSize};
  for (const Command& c : cmds) {
    std::uint8_t rec[journal::kMaxRecordSize];
    ends.push_back(ends.back() + journal::encode(c, rec));
  }
  return ends;
}

#ifdef HAVE_FORK

using Progress = std::atomic<std::uint64_t>;
static_assert(Progress::is_always_lock_free, "the counter is read across processes");

Progress* shared_counter() {
  void* p = mmap(nullptr, sizeof(Progress), PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
  CHECK(p != MAP_FAILED);
  return new (p) Progress(0);
}

[[noreturn]] void run_child(const char* path, const std::vector<Command>& cmds, Progress& applied) {
  loop::Loop l(path, kCapacity);
  if (!l.opened()) _exit(2);
  for (std::size_t i = 0; i < cmds.size(); ++i) {
    if (l.step(cmds[i]) != journal::AppendStatus::Ok) _exit(3);
    applied.store(i + 1, std::memory_order_release);
  }
  _exit(0);
}

// Kills the child once it has applied `target` commands. Returns false if it
// finished first, which the trial then treats as a run that was not cut short.
bool kill_at(pid_t pid, const Progress& applied, std::uint64_t target) {
  int status = 0;
  bool exited = false;
  while (applied.load(std::memory_order_acquire) < target) {
    if (waitpid(pid, &status, WNOHANG) == pid) {
      exited = true;
      break;
    }
    sched_yield();
  }
  if (!exited) {
    CHECK(kill(pid, SIGKILL) == 0);
    CHECK(waitpid(pid, &status, 0) == pid);
  }
  if (WIFSIGNALED(status)) {
    CHECK(WTERMSIG(status) == SIGKILL);
    return true;
  }
  CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 0);
  return false;
}

void a_killed_loop_leaves_a_journal_that_replays_to_the_uninterrupted_state() {
  const char* path = "crash_recovery.bin";
  const auto cmds = stream::make(28, kCommands);
  const auto whole = stream::journal_bytes(kCapacity, cmds);
  const auto ends = record_ends(cmds);
  Progress* applied = shared_counter();
  diff::Rng rng(28);

  std::set<std::size_t> lengths;
  int kills = 0;
  int journal_ahead = 0;
  bool trades_seen = false;

  for (int trial = 0; trial < kTrials; ++trial) {
    const std::uint64_t target = 1 + rng.below(kMaxTarget);
    std::remove(path);
    applied->store(0, std::memory_order_release);

    std::fflush(nullptr);
    const pid_t pid = fork();
    CHECK(pid >= 0);
    if (pid == 0) run_child(path, cmds, *applied);
    const bool killed = kill_at(pid, *applied, target);
    kills += killed;
    const std::uint64_t acked = applied->load(std::memory_order_acquire);

    std::vector<std::uint8_t> bytes;
    CHECK(journal::load(path, bytes));
    CHECK(bytes.size() <= whole.size());
    CHECK(std::equal(bytes.begin(), bytes.end(), whole.begin()));

    replay::Replayed r;
    CHECK(replay::replay(bytes.data(), bytes.size(), r));
    const std::size_t k = r.commands;
    CHECK(r.valid_bytes == ends[k]);
    CHECK(r.stop == (bytes.size() == ends[k] ? journal::Status::End : journal::Status::Truncated));
    CHECK(k >= acked && k <= acked + 1);
    if (!killed) CHECK(k == cmds.size());
    journal_ahead += k == acked + 1;
    lengths.insert(k);

    std::string log;
    std::string book;
    run_reference(cmds, k, log, book);
    CHECK(r.logged == k);
    CHECK(r.log == log);
    CHECK(r.book == book);
    trades_seen = trades_seen || log.find("  trade seq=") != std::string::npos;
  }
  std::remove(path);

  CHECK(kills >= kTrials - 2);
  CHECK(lengths.size() >= kMinDistinct);
  CHECK(trades_seen);
  std::printf("crash recovery: %d kills, %zu distinct journal lengths, journal ahead of the count in %d\n", kills,
              lengths.size(), journal_ahead);
}

#endif

}  // namespace

int main() {
#ifdef HAVE_FORK
  a_killed_loop_leaves_a_journal_that_replays_to_the_uninterrupted_state();
#else
  std::puts("crash recovery test skipped: no fork");
#endif
  std::puts("crash recovery ok");
}
