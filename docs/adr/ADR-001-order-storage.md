# ADR-001: Order storage — FixedPool + generation-counter handles

## Decision

Orders live in a pre-allocated `std::vector<Order>`, sized to a fixed
maximum (e.g. 1,000,000) and never resized after warmup. Freed slots are
tracked with an intrusive singly-linked free list threaded through the free
slots themselves — no separate free-list container.

A `Handle` is a 64-bit value: a 32-bit pool index packed with a 32-bit
generation counter (`handle = index | (gen << 32)`). On free, the slot's
generation increments. Every lookup through a handle validates that the
caller's generation matches the slot's current generation before returning
data.

No `shared_ptr`, no `new`/`delete` anywhere in the engine core, ever.

## Rationale

O(1) cancel and modify need direct indexed access (`pool[handle]`), which
rules out node-based containers. The generation counter exists specifically
to catch **use-after-free of a stale handle**: without it, a cancelled
order's slot can be silently reused by a new order, and a late modify/cancel
against the old handle would corrupt the new order's state instead of
failing loudly. This is not a theoretical concern — it's exactly the
failure mode conformance tests 8b and 8c exist to force.

## Alternatives considered

- **Raw index handles, no generation**: rejected — no way to detect
  use-after-free; a stale handle silently aliases whatever order now
  occupies that slot.
- **`shared_ptr<Order>`**: rejected — allocates on the heap per order,
  incompatible with S7 (no allocation in the hot path) and with the
  no-alloc test (test 25).

## Status

Accepted at M0 (design stage) — implementation and unit tests target M1.

## Addendum, 2026-11-14: retiring a slot at the maximum generation

The generation is 32 bits, so a slot freed 2^32 times would wrap to a value
an old handle for it still carries, and that handle would validate against
whatever order the slot holds then. `FixedPool<T, MaxGen>` rules that out: a
slot freed at generation `MaxGen - 1` is retired. Its stored generation
becomes `MaxGen`, it is not put back on the free list, and `validate()`
refuses any handle whose generation is `MaxGen` or more. `handle_of()` still
returns a handle for a retired slot, carrying `MaxGen`, which then fails
`validate()`. The default `MaxGen` is `UINT32_MAX`; tests use 1, 2 and 3.

A retired slot is capacity lost for good, so the capacity the journal header
records and the `Book` is built with is the number of physical slots, and
what the pool can hold is `capacity() - retired_slots()`. `Book`'s
invariant check counts retired slots as neither free nor in use. A slot
reaches the default maximum only after 4,294,967,295 frees of one slot.
Replaying the same journal frees the same slots the same number of times, so
it retires the same slots.

## Addendum, 2026-11-17: what the slot type must satisfy

A slot is a union of `T` and the free-list link, and `allocate()` fills it by
assigning to the `T` member while the link is the active one. An assignment
to an inactive union member starts that member's lifetime only when its type
has a trivial default constructor. Otherwise the lifetime has not begun and
the later reads through `get()` and `unchecked()` are not defined. The
sanitizers do not check object lifetime, so they cannot see it.

`FixedPool<T>` therefore requires `T` to be trivially default constructible
as well as trivially copyable and trivially destructible, and `Order` has no
default member initializers. `Order{}` zeroes every field. `Book` sets both
links to `kNilIndex` where it builds an order, because `level_append` expects
them nil on entry.

## Addendum, 2026-11-26: a handle for a free slot

`handle_of()` builds a handle from the slot's current generation. For a slot
that was free, that handle validated, and freeing it pushed the slot onto the
free list a second time. Two later allocations then returned the same slot.
`Book` calls `handle_of()` only for orders it has just reached through a level
list, so the engine never did this, but nothing in the pool prevented it.

The pool now keeps one flag per slot, set by `allocate()` and cleared by
`free()`, and `validate()` requires it. A handle for a free slot fails
`validate()`, so `get()` returns null and `free()` does nothing. A retired slot
is not live either, so `validate()` no longer compares the generation with
`MaxGen` on its own; the handle carrying `MaxGen` is still refused.
