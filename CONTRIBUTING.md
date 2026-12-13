# Contributing to Tinoc

Thanks for testing the `beta-v1.0-p1` public beta. Bug reports, edge cases, and small fixes are all very welcome because real code on real machines is the fastest way to make `v1.0-p1` rock solid.

## Reporting a Bug

If you hit a compiler crash, a wrong error message, or bad C output, please open an issue with:

- Your OS and architecture (for example, Linux x86_64, macOS arm64, Termux aarch64, or Windows x86_64).
- The output of `tinoc --version` and your C compiler version (`clang --version` or `gcc --version`).
- A small `.tnc` file that reproduces the problem.
- The exact command you ran and the full error output.

## Building and Testing Locally

Tinoc compiles with a C23 compiler (`clang` 19+ or `gcc` 14+) and has no external dependencies.

```sh
./build.sh
./test.sh
sh tests/test_module_system.sh
sh tests/test_project_pkg.sh
python3 tests/test_lsp.py --bin ./out/tinoc
python3 tests/test_lsp_comprehensive.py --bin ./out/tinoc
```

## Before Sending a Pull Request

- Format C code with `./build.sh fmt`.
- Format any `.tnc` files you changed with `./out/tinoc fmt`.
- Make sure `./build.sh` and `./build.sh release` compile with zero warnings.
- Add a test case for every bug fix or new feature so it stays fixed.
- Keep pull requests small and focused on one change, because smaller diffs are much easier to review and merge.
