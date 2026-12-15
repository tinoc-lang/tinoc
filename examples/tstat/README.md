# tstat

`tstat` is a small CLI tool written in Tinoc (`beta-v1.0-p1`). It reads any text or source file and prints line, word, and byte counts, filters matching lines, and shows the most common words.

## Quick Start

```sh
cd examples/tstat
tinoc run -- sample.txt
tinoc run -- sample.txt --match tinoc
tinoc run -- sample.txt --top 5
tinoc test --all
tinoc build --release
```

## Layout

- `src/main.tnc` — entry point, CLI dispatch, and `Arena` lifecycle
- `src/cli.tnc` — command-line flag parser (`pub` API + `pkg` helpers)
- `src/stats.tnc` — line/word/byte stats and top-word frequency counter (`HashMap` + `Vec`)
- `src/filter.tnc` — line filter using explicit `Allocator` and `FixedBufferAllocator`
