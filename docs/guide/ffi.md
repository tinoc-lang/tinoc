# C Interop (FFI), Build Scripts & Cross-Compilation

Tinoc emits clean C11 (or C23 with `--c23`) and calls C libraries with zero glue.

## Direct `extern` Blocks & `#link`
Always put `#link` on the `extern` block so dead-code pruning keeps the library:
```tinoc
#link "m"
extern <math.h> {
    proc sqrt(x: f64): f64;
    #cname "fabs"
    proc c_abs(x: f64): f64;
}

extern <stdio.h> {
    proc printf(fmt: c_str, ...): c_int;
}
```
- **Variadic string trap**: pass `c_str` (not `str`) to C variadics like `printf("%s\n", s)`. For a Tinoc `str`, print with `printf("%.*s\n", @cast(c_int, s.len), s.ptr)`.
- **`@va_arg` C promotion**: read `i32` (not `bool`/`char`/`i8`/`u8`/`i16`/`u16`) and `f64` (not `f32`), then `@cast`.
- **C ABI structs & exports**: use `#c_struct` on C-layout structs and `#export` / `#export "sym"` + `--static` / `--shared` + `--emit-header` to expose Tinoc procs to C.

## Linking Native C Code in `tinoc.tncc`
```jsonc
{
    build: {
        links: ["sqlite3"],
        c_sources: ["csrc/glue.c"],
        c_includes: ["csrc/include"],
        c_flags: ["-L/usr/local/lib"],
        pkg_config: ["libcurl"],
    },
    target: {
        unix: { links: ["pthread"] },
        macos: { c_flags: ["-framework", "Security"] },
    },
}
```

## JIT Build Scripts (`build.tnc`)
Runs automatically before `build`/`run`/`test` (skip with `--no-build-script`).
Print directives to stdout:
`tinoc:link-lib=`, `tinoc:link-search=`, `tinoc:c-flag=`, `tinoc:c-include=`,
`tinoc:c-source=`, `tinoc:pkg-config=`, `tinoc:feature=`, `tinoc:warning=`, `tinoc:error=`.

## Cross-Compilation (`tinoc target`)
```sh
tinoc target list
tinoc target add aarch64-linux-musl   # or x86_64-linux-musl, wasm32-wasi, etc.
tinoc build --target aarch64-linux-musl --release
```
