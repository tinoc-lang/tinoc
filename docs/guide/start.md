# Tinoc Quickstart

Tinoc is a procedural systems language compiled to C11 (optional C23) with a
built-in `libtcc` JIT for instant debug runs. One binary ships the compiler,
formatter, test runner, language server, package manager, and offline guide.

## Hello World (`src/main.tnc`)

```tinoc
import std.io;

proc add(a: i32, b: i32): i32 {
    return a + b;
}

#test "add works"
proc test_add(): void {
    @assert_eq(add(2, 3), 5);
}

proc main(): c_int {
    io.printlnf("2 + 3 = {}", add(2, 3));
    return 0;
}
```

## Inner Loop

```sh
tinoc new hello && cd hello
tinoc check            # fast lex + parse + typecheck
tinoc test             # run #test blocks (libtcc JIT in debug)
tinoc run              # build/JIT and run
tinoc fmt --check      # verify formatting
tinoc build --release  # native optimized binary
```

## Using `tinoc guide`

- `tinoc guide <topic>` — read a focused offline card (e.g. `tinoc guide memory`)
- `tinoc guide agent` — compact single-shot card for AI coding agents
- `tinoc guide search <query>` — search all offline cards & stdlib signatures
- `tinoc guide list` — list all topics and aliases (`--json` / `--plain` supported)
