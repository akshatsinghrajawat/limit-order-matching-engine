# ADR-010: Command journal format

## Decision

The journal is a file of the commands the core was given, in order: a
20-byte header, then one record per command, with nothing between them.
`include/engine/journal.hpp` writes and reads it.

**Header (20 bytes, all integers little-endian):**

| bytes | field |
| ----: | ----- |
| 0-7   | magic `LOMEJRNL` |
| 8-11  | format version, 1 |
| 12-15 | pool capacity the book was built with |
| 16-19 | CRC-32 of bytes 0-15 |

**Record:** a kind byte, a payload whose length is fixed by the kind, and a
CRC-32 of the kind byte and the payload.

| kind | command | payload | record |
| ---: | ------- | ------- | -----: |
| 1 | limit  | id u64, side u8, tif u8, price i64, qty u32, account u32 | 31 bytes |
| 2 | market | id u64, side u8, qty u32, account u32 | 22 |
| 3 | cancel | id u64 | 13 |
| 4 | modify | id u64, price i64, qty u32 | 25 |

There is no length field and no sequence number in a record. A command's
`seq_no` is its position in the file (ADR-009), so storing it would store the
same fact twice and give the two a way to disagree.

**Reading** stops at the first record that is not good and reports why:
`Truncated` (the file ends inside a record), `BadChecksum`, `BadKind` (the
first byte is not a command kind), or `BadField` (the checksum matches but a
side or time-in-force byte is out of range). `valid_bytes()` is where the good
part ends, so a caller can replay everything before it and treat the rest as a
damaged tail.

**Writing** appends a record and flushes it to the operating system before
returning. The caller is expected to append a command before running it and
to run it only if the append succeeded.

## Rationale

**Replay needs the pool capacity.** A full pool changes what a command does
(ADR-009, point 3), so a replay into a book of a different size can diverge
without any record being wrong. The header carries the size so a reader builds
the same book.

**Explicit little-endian, one byte at a time.** Copying the struct, or
`memcpy` of an integer, writes whatever the compiler and the machine lay out.
The golden file in the tests would then be a statement about one build.
Shifting bytes out makes the file the same everywhere, and
`tools/journal_golden.py` encodes the same commands without any engine code to
check that the layout is what this ADR says and not just what the encoder and
the reader agree on.

**A checksum per record, not per file.** The case that matters is a process
killed in the middle of a write. A file-level checksum would reject the whole
journal for one torn record at the end. A checksum on each record lets the
reader replay every complete record and stop exactly at the torn one.

**CRC-32, not a stronger hash.** The job is to notice accidental damage, a
torn write or a flipped bit, not to resist an attacker who can rewrite the
file and recompute the checksum. CRC-32 is guaranteed to catch any
single-bit error and any burst up to 32 bits, is a dozen lines, and is the one
every tool (`zlib`, `cksum`) can recompute.

**Fixed record sizes by kind.** A length field would be one more thing a
flipped bit can make wrong. With the kind deciding the length, a damaged kind
byte gives a wrong length, and the checksum over that span fails with
overwhelming probability. The test flips every bit of a journal and requires
that no damaged record ever reads back as a command.

**Flush every record, no fsync.** A flush hands the bytes to the kernel, which
is what survives `SIGKILL`: the process is gone and the page cache is not.
An `fsync` per command costs a disk round trip, orders of magnitude more than
the command, and buys survival of a power cut or a kernel crash, which this
project does not claim to handle.

## What this does not establish

- **Power loss.** Without `fsync` the tail can be lost, and on some
  filesystems a later block can reach the disk before an earlier one.
- **Deleted or reordered records.** Each record is checked alone. A whole
  record removed, or two swapped, still reads cleanly and replays a different
  history. A chain (each checksum covering the one before) would catch it and
  is not built.
- **Memory.** The reader takes the whole file in memory. A journal of 100
  million commands is about 3 GB.
- **Appending after recovery.** The writer always creates a new file.
  Reopening a journal, cutting it at `valid_bytes()` and carrying on is not
  built.
- **Other platforms.** The test that a full disk is reported uses
  `/dev/full` and is skipped where there is none.

## Status

Accepted. The replay driver and the golden files (tests 22 and 23) and the
kill-and-recover test come next and build on this format; ADR-006 will gain a
section when replay lands.

## Addendum, 2026-11-11: what `append` reports

`Writer::append` returns an `AppendStatus` instead of a `bool`, and the
"append succeeded" in **Writing** above means `Ok`:

| status     | meaning                                                       | writer afterwards |
| ---------- | ------------------------------------------------------------- | ----------------- |
| `Ok`       | written and flushed to the operating system                   | usable            |
| `Invalid`  | not a valid command; nothing written                          | unchanged         |
| `IoError`  | write or flush failed; what reached the file is unknown       | unusable          |
| `Unusable` | writer not open, or an earlier append failed; nothing written | unusable          |

The checks run in that order, so a command that is not valid is `Invalid`
whatever state the writer is in. `encode` writes nothing and returns 0 for
such a command. ADR-011 has the reasons and the full rule; at this point only
the kind is checked, and the side and time in force follow.

Before this, a command with a kind outside 1 to 4 was written as a 13-byte
record under a good checksum. The reader stopped there with `BadKind`, so
every command acknowledged after it was lost on replay, and `append` had
returned true for all of them. The reader is unchanged: `BadKind` now means
damaged bytes, never something the writer produced.

`/dev/full` fails the header flush, so `open` returns false and `append` is
`Unusable`; it cannot show `IoError`. The test for that lowers the file size
limit to leave room for the header and part of one record, so `open` works
and the first record fails. It is skipped where `setrlimit` is missing.

## Addendum: bounds on a replay

The header's pool capacity decides how large a book replay builds, and the
rest of the file decides how long the log grows, so a damaged or hostile
journal could previously exhaust memory before replay reported anything.
`ReplayLimits` now bounds four things, each with a default far above any
journal the engine writes:

| field                 | default       | refused or stopped when                       | `Limit`         |
| --------------------- | ------------- | --------------------------------------------- | --------------- |
| `max_pool_capacity`   | 2^20          | the header asks for more slots                | `PoolCapacity`  |
| `max_journal_bytes`   | 4 GiB         | the journal is longer                         | `JournalBytes`  |
| `max_commands`        | 200,000,000   | another command follows the last one allowed  | `Commands`      |
| `max_event_log_bytes` | 4 GiB         | the next command's lines do not fit in the log | `EventLogBytes` |

The journal size and the pool capacity are checked after the header is read
and before anything is allocated, so a header that cannot be read is still
reported through `stop` and never as a limit. The other two end the replay
part way through: `stop` stays `Ok`, `limit` names the bound, and the result
is a prefix of the unlimited run, byte for byte.

- `Commands` stops before the command that would exceed the bound.
  `valid_bytes` is the end of the last command replayed.
- `EventLogBytes` stops after applying the command whose lines do not fit,
  because the size of those lines is only known once the command has run.
  `commands`, `valid_bytes` and `book` include it; `log` and `logged` do not.
  Each command's lines are built in a separate buffer and appended whole, so
  the log never ends inside a command.
- A damaged tail that is reached before a bound is still reported through
  `stop`, and `limit` stays `None`.

`journal::load(path, out, max_bytes)` applies the size bound while reading,
in 4096-byte chunks, so a file over the bound is refused (`TooLarge`) without
being held in memory. The vector's capacity stays under twice the bound. The
two-argument `load` is the same read with no bound.

## Addendum, 2026-11-27: running out of memory during replay

`replay()` built the book and the trade buffer inside a handler for
`std::bad_alloc` and reported a failure as `Limit::OutOfMemory`. The rest of
the replay was outside it: the log, the staging buffer and the serialized
book could still throw, and a caller that relied on the return value and the
`Limit` got an exception instead.

The handler now covers the whole replay. A failed allocation anywhere returns
false with `limit` set to `OutOfMemory` and `stop` `Ok`, and nothing else in
the result is set. A log or a book left from before the failure would look like
the prefix a limit stop leaves, so it is not kept. The one exception `replay()`
can still throw is `std::runtime_error`, for a log line that cannot be
formatted.

## Addendum, 2026-11-27: reading a signed price

A price is written as the 64 bits of its two's complement value and read back
by assembling those bits into an unsigned integer. Turning that integer into
the signed `Price` with `static_cast` is implementation-defined for values
above `INT64_MAX` before C++20, which is every negative price. The reader now
copies the bits into a `Price` with `memcpy`. The byte order is still settled
one byte at a time, as above; the copy is between two integers of the same
width and does not touch it.

## Addendum, 2026-11-29: killing the writer

`crash_recovery` (test 28, `tests/replay/test_crash_recovery.cpp`) forks a
child that runs the loop of ADR-012 over a seeded stream of 60,000 commands.
The child publishes how many commands it has applied in shared memory. The
parent waits until the count reaches a random target between 1 and 8,000,
sends SIGKILL, and replays what is on disk. Forty trials, each of which must
hold:

- the file is a byte prefix of the journal an uninterrupted run writes;
- replay reads `k` commands where `k` is the child's count or one more, the
  one more being a command that was journalled and not yet counted;
- `valid_bytes` is the end of record `k`, and the log and book equal those of
  an uninterrupted run stopped after `k` commands;
- the 40 trials reach at least 20 distinct values of `k`, and the replayed
  commands include trades.

Without the `fflush` in `Writer::write`, the check on `k` fails: the
child's buffered records die with it. What the test cannot see is the loop
applying a command before journalling it, because a killed process leaves no
book to compare. That order is observable only when an append fails, which
`unit_journal` and `unit_fail_stop` cover.

A SIGKILL is not expected to tear a record. Each append is one `fwrite` and
one `fflush` of at most 31 bytes, and the operating system keeps whatever
reached it; the test found the file ending on a record boundary every time. A torn tail comes from a power cut or a full
disk, and the truncation tests of test 22 cover its replay.
