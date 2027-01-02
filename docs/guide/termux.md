# Android Termux Setup Guide

Quick guide to installing and running `tinoc` on Android using Termux.

## Prerequisites

```sh
pkg update && pkg upgrade -y
pkg install -y curl tar git
```

## Install with `install.sh`

```sh
./install.sh --rolling
```

Specific release tag:

```sh
./install.sh --version <tag>
```

Detects `android-aarch64` on `arm64`/`aarch64`, installs under `~/.tinoc/bin`, and updates shell config unless `--no-path` is passed. Restart Termux or reload your rc file if `tinoc` is not on `PATH` yet.

## Verify

```sh
tinoc --version
```

## First Hello Program

```sh
cat <<'EOF' > hello.tnc
fn main() {
    println("hello from termux")
}
EOF

tinoc run hello.tnc
```

Custom prefix without touching shell config:

```sh
./install.sh --rolling --no-path --prefix "$PREFIX/opt/tinoc"
export PATH="$PREFIX/opt/tinoc/bin:$PATH"
```
