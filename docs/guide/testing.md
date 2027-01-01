# Testing & Memory Leak Verification

Tests live right next to your code using `#test` attributes—no external framework.

## Writing Tests
```tinoc
import std.testing;
import std.mem;
import std.collections : Vec;

#test "basic arithmetic"
proc test_math(): void {
    @assert(2 + 2 == 4);
    @assert_eq(10 * 5, 50);
    testing.expect_str_eq("tinoc", "tinoc");
}

#test "zero memory leaks"
proc test_no_leaks(): void {
    mut tracker = mem.TrackingAllocator.init(mem.heap_allocator());
    mut v = Vec(i32).init_in(tracker.allocator());
    v.push(1);
    v.push(2);
    v.deinit();
    @assert(!tracker.has_leaks());
}
```
- `defer` blocks unwind cleanly even when an `@assert` fails inside a `#test`.
- `std.testing` helpers: `expect`, `expect_true`/`false`, `expect_eq`/`ne`, `expect_lt`/`le`/`gt`/`ge`, `expect_approx`, `expect_str_eq`, `expect_str_ne`, `expect_str_contains`, `expect_str_starts_with`, `expect_str_ends_with`, `expect_slice_eq`, `expect_some`, `expect_none`.

## Running Tests
```sh
tinoc test                           # run #test procs in current project/file
tinoc test path/to/file.tnc          # single file
tinoc test --filter "parse"          # substring filter on test name
tinoc test --only-fail               # hide passing cases
tinoc test --all                     # include imported non-std modules (also compiles non-#test files)
tinoc test --include-std             # also run imported stdlib #test suites
tinoc test --json                    # machine-readable JSON output for CI & AI agents
tinoc test --cc clang --release      # run tests with external C compiler
```
- Debug tests with no `c_sources` run on the built-in `libtcc` JIT for sub-second feedback.
