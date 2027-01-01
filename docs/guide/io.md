# I/O, Files, OS, Time & Logging (POSIX)

## `std.io` — Console & FD I/O
- Formatted output: `io.print`, `io.println`, `io.printf`, `io.printlnf`, `io.eprintlnf` (use `{}` placeholders).
- Fallible variants: `try_fprint`, `try_fprintln`, `try_fprintf`, `try_fprintlnf`.
- Raw/buffered reads: `io.read_all(fd)`, `io.read_line()`, `io.BufReader.init(fd)` + `.read_line()`.
- Constants: `STDIN_FD = 0`, `STDOUT_FD = 1`, `STDERR_FD = 2`.

## `std.fs` & `std.path`
```tinoc
import std.fs;
import std.mem;
import std.path;

mut arena = mem.Arena.create(mem.kb(16));
defer arena.destroy();

let p: str = path.join(&mut arena, "dir", "data.txt");
try fs.write_file(p, "hello\n");
let content: str = try fs.read_file(&mut arena, p); // arena-backed
mut owned = try fs.read_to_string(p);               // heap String
defer owned.deinit();
```
- `File.open_read` / `create` / `open_append` -> `read`, `write`, `write_str`, `flush`, `size`, `try_close()`/`close()`.
- Helpers: `exists`, `is_file`, `is_dir`, `file_size`, `append_file`, `copy_file`, `rename`, `remove`, `mkdir`, `rmdir`.
- `std.path`: `is_abs`, `dirname`, `basename`, `extension`, `stem`, `split_ext`, `join`, `normalize`.

## `std.os` — Args, Env & Safe Subprocesses
```tinoc
// Command-line args (takes main's argc: c_int, argv: [*]c_str directly):
mut args = os.args(argc, argv);
defer args.deinit();

// Safe shell-free subprocess capture (fork + execvp + poll on stdout/stderr):
let cmd: [3]str = ["git", "status", "--short"];
mut res = try os.exec_argv_capture(cmd[0..3]);
defer res.deinit();
// res.exit_code, res.stdout.as_str(), res.stderr.as_str()
```
- Prefer `os.exec_argv(argv)` / `os.exec_argv_capture(argv)` over shell `os.run` / `os.run_capture`.
- Env & proc: `env`, `env_or`, `has_env`, `set_env`, `unset_env`, `cwd`, `chdir`, `temp_dir`, `pid`, `exit`.

## `std.time`, `std.term` & `std.log`
- `std.time`: `Duration` (`from_ms`/`secs`, `as_ms`/`ns`), `Instant.now()` + `.elapsed()`, `Stopwatch`, `unix_secs`/`unix_ms`, `sleep_ms`.
- `std.term`: `is_tty(fd)`, `supports_color()`, `term_size()`, `Color`, `write_colored`.
- `std.log`: `Level` (`Trace`..`Off`), `Logger.stderr_logger().with_level(Level.Debug).with_prefix("app")`, plus **thread-safe** global `log.set_level`, `log.info`, `log.infof`, `log.warnf`, `log.errf`.
