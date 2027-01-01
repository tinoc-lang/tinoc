# Concurrency & Synchronization (`std.sync`, POSIX)

Add `links: ["pthread"]` in `tinoc.tncc` (or link `-lpthread` on systems that
require it; Linux glibc 2.34+ and macOS include pthreads in libc).

## Primitives
- `Mutex`: `Mutex.init() -> SyncErr!Mutex`, `lock()`, `try_lock(): bool`, `unlock()`, `deinit()`.
- `CondVar`: `CondVar.init()`, `wait(&mut mu)`, `wait_timeout_ms(&mut mu, ms)`, `signal()`, `broadcast()`, `deinit()`.
- `Once`: `Once.init()`, `call(proc(): void)`, `is_done()`, `deinit()`.
- `WaitGroup`: `WaitGroup.init()`, `add(n)`, `done()`, `wait()`, `deinit()`.
- `Thread`: `Thread.spawn(entry, arg)`, `join()`, `detach()`, `sleep_ms(ms)`.
- `AtomicI64`: `init(v)`, `load()`, `store(v)`, `fetch_add`, `fetch_sub`, `compare_exchange`, `deinit()`.
- `AtomicBool`: `init(v)`, `load()`, `store(v)`, `swap`, `compare_exchange`, `deinit()`.

## Example
```tinoc
import std.sync;

proc worker(arg: *mut void): *mut void {
    let counter: *mut sync.AtomicI64 = @cast(*mut sync.AtomicI64, arg);
    counter.*.fetch_add(1);
    return nullptr;
}

#test "sync: thread + atomic"
proc test_sync(): void {
    mut counter = sync.AtomicI64.init(0) catch { @assert(false); return; };
    defer counter.deinit();
    mut t = sync.Thread.spawn(worker, @cast(*mut void, &raw mut counter)) catch {
        @assert(false);
        return;
    };
    t.join() catch { @assert(false); return; };
    @assert_eq(counter.load(), 1);
}
```

## Important Rules & Caveats
- **Dead-mutex trapping**: `Mutex.lock()`, `Mutex.unlock()`, and `CondVar.wait()` trap via `@assert` if called on a deinitialized handle or on pthread error. `try_lock()` safely returns `false`.
- **Mutex-backed atomics**: `AtomicI64` and `AtomicBool` embed a `Mutex`—they are thread-safe but **not lock-free**, and **must call `deinit()`**.
- **Monotonic waits**: `CondVar.wait_timeout_ms` uses `CLOCK_MONOTONIC` on Linux/Android/BSD (falls back to `CLOCK_REALTIME` on macOS).
- **Thread-safe logging**: `std.log` global functions (`log.infof`, `log.set_level`, etc.) are mutex-protected via `pthread_once`.
