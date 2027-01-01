# Memory, Ownership & Allocators

Tinoc has no garbage collector and no hidden allocations. Plain structs and `[N]T`
arrays have value semantics; slices (`[]T`, `str`) are non-owning `{ ptr, len }` views.

## References vs Raw/Multi Pointers
| Type | Borrow / Take | Deref | Notes |
|---|---|---|---|
| `&T` / `&mut T` | `&x` / `&mut x` | `r.&` | Non-null borrow; cannot escape local stack frame |
| `*T` / `*mut T` | `&raw x` / `&raw mut x` | `p.*` | Nullable raw pointer; check before deref |
| `[*]T` / `[*]mut T` | pointer / slice `.ptr` | `p[i]` / `p.*` | Multi-item C-style pointer |

- **No auto-deref on `&T`**: call receiver procs as `r.&.foo()` and access fields as `r.&.field`.
- **Const-pointer provenance**: casting an immutable `*T` to `usize` and back to `*mut T` is rejected by sema (including across `mut` reassignment and arithmetic).

## `defer` and `errdefer`
- `defer` is **block-scoped LIFO** (runs at the end of the enclosing `{ ... }` block, not function end).
- `errdefer` / `errdefer -> e` runs only when a fallible `proc` returns an error.
- Disallowed inside `defer`/`errdefer`: `try`, `return`, and `break`/`continue` escaping the block.

## Standard Allocators (`std.mem`)
```tinoc
import std.mem;
import std.collections : Vec;

// 1. Arena — fast bump allocation + scoped checkpoints (uses destroy())
mut arena = mem.Arena.create(mem.kb(64));
defer arena.destroy();
let mark = arena.temp();
defer mark.end();
let copy: str = str_util.clone(&mut arena, "scratch"); // std.string.clone

// 2. FixedBufferAllocator — zero-heap stack buffer
mut backing: [4096]u8 = [];
mut fba = mem.FixedBufferAllocator.init(backing[0..4096]);
mut v = Vec(i32).init_in(fba.allocator());
defer v.deinit();

// 3. PoolAllocator — fixed-size O(1) slots (ignores double-free & foreign ptrs)
mut pool = mem.PoolAllocator.init(backing[0..4096], 64);

// 4. TrackingAllocator — wrap any allocator to assert zero leaks in #test
mut tracker = mem.TrackingAllocator.init(mem.heap_allocator());
mut list = Vec(i32).init_in(tracker.allocator());
list.push(42);
list.deinit();
@assert(!tracker.has_leaks());
```
