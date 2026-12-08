# cargo-demo

A minimal cargo project that shows the LLVMObfuscator passes being applied by
plain `cargo build`, with no changes to the build commands themselves.

The program is a serial-key validator: it has conditional branches, loops, a
lookup table, arithmetic and string comparison, so all four passes have
something to work on. It has **no dependencies**, so it builds offline and
quickly.

## What is already wired up

`.cargo/config.toml` in this directory points cargo at the wrapper:

```toml
[build]
rustc-wrapper = "../../scripts/cargo-obf-wrapper"
```

The path is relative to the directory you run `cargo` from, which is why the
instructions below all start with a `cd` into this directory. If you invoke
cargo from somewhere else, or move the checkout, replace it with the absolute
path to `scripts/cargo-obf-wrapper`.

## Prerequisites

1. **Build the plugin.** From the repository root:

   ```sh
   cmake -G Ninja -B build -S . -DLLVM_DIR=<llvm>/lib/cmake/llvm -DCMAKE_BUILD_TYPE=Release
   ninja -C build
   ```

   On macOS with Homebrew LLVM 23 that is:

   ```sh
   brew install llvm cmake ninja
   export PATH="/opt/homebrew/opt/llvm/bin:$PATH"
   cmake -G Ninja -B build -S . -DLLVM_DIR=/opt/homebrew/opt/llvm/lib/cmake/llvm \
         -DCMAKE_BUILD_TYPE=Release
   ninja -C build
   ```

   This produces `build/libLLVMObfuscator.dylib`.

2. **Put `opt` and `llc` on `PATH`.** The wrapper shells out to them, so they
   have to be the same LLVM version the plugin was built against:

   ```sh
   export PATH="/opt/homebrew/opt/llvm/bin:$PATH"   # Homebrew
   # or: export PATH="<llvm-install>/bin:$PATH"     # source build
   ```

3. `cargo` and `python3` (the wrapper is a Python script).

## Build

```sh
cd examples/cargo-demo

cargo build                    # debug
cargo build --release          # optimized
cargo run --release -- ABCD-1234-EFGH-5678   # pass keys on the command line
```

That is all. Cargo calls the wrapper for every rustc invocation; the wrapper
obfuscates the binary crate and passes everything else through.

### Turning it off

```sh
LLVM_OBF_CARGO_DISABLE=1 cargo build --release   # one-off
```

or comment the `[build]` section out of `.cargo/config.toml` permanently.

### Seeing what happened

```sh
LLVM_OBF_VERBOSE=1 cargo build --release
```

prints each step and the IR growth, for example:

```
cargo-obf: obfuscating crate 'cargo_demo' with passes: bogus,substitution,split-basic-blocks,flattening
cargo-obf: IR lines: 1487 -> 5715
cargo-obf: obfuscated binary written to .../target/release/build/cargo-demo/<hash>/out/cargo_demo
```

`LLVM_OBF_KEEP_WORK=1` leaves the intermediate `.ll`, `.o` and `.a` behind in a
temporary directory for inspection.

## Expected result

The obfuscated binary prints exactly what the unobfuscated one does:

```
   [ABCD-1234-EFGH-5678] -> invalid
                     [x] -> VALID
                      [] -> invalid
      [0123456789abcdef] -> invalid
total=1 of 4 accepted
```

but the machine code is considerably larger. Measured on this example with
`cargo build --release`:

| build | binary | disassembled instructions |
| --- | --- | --- |
| without the wrapper | 455 520 B | 56 720 |
| with the wrapper | 509 336 B | 59 489 |

The IR itself grows about 4x at `-O3` and roughly 7x at `-O0`/debug, where
there is less pre-optimisation for the passes to undo.

## What the wrapper does and does not touch

Only rustc invocations building a **binary** crate are routed through the
passes. Passed straight through to rustc unchanged:

- library crates — a dependency's `.rlib` has to stay a real rlib
- proc-macro crates
- build scripts
- crates whose `main` returns a value, e.g. `fn main() -> Result<..>`; the
  generated driver could not forward that without silently dropping the exit
  code, so the wrapper declines rather than ship a wrong binary
- anything where the plugin, `opt`, `llc` or `ar` is missing, or where a step
  fails

A failure degrades to a normal build; it never breaks `cargo build`.

## If the obfuscation looks like it did not apply

The wrapper now prints a short notice on every build it touches, so confirming
is one command:

```sh
cargo build --release
```
```
   Compiling cargo-demo v0.1.0 (.../examples/cargo-demo)
cargo-obf: obfuscating crate 'cargo_demo' with passes: bogus,substitution,split-basic-blocks,flattening
cargo-obf: IR lines: 1487 -> 5728
cargo-obf: obfuscated binary written to .../target/release/build/cargo-demo/<hash>/out/cargo_demo
    Finished `release` profile [optimized] target(s) in 1.43s
```

No `cargo-obf:` line means the wrapper never ran. Two things cause that:

**1. A stale `target/` directory.** Cargo's build fingerprint does **not** track
`.cargo/config.toml`. If the crate was already built before the wrapper was
configured, `cargo build` reports `Finished` without invoking rustc at all, and
the binary on disk is still the plain one. Force a rebuild:

```sh
cargo clean && cargo build --release
# or, cheaper:
touch src/main.rs && cargo build --release
```

**2. Running cargo from somewhere other than this directory.** The
`rustc-wrapper` path above is relative, and cargo resolves it against the
directory it was invoked from -- not against the config file. From the repository
root, `../../scripts/cargo-obf-wrapper` points outside the checkout and cargo silently
builds without the wrapper. Either stay in this directory, or use an absolute
path:

```sh
cd examples/cargo-demo && cargo build --release          # relative path works
cargo build --manifest-path examples/cargo-demo/Cargo.toml   # from the repo root: needs an absolute path
```

To check the binary really changed, compare it against a plain build:

```sh
cargo clean && LLVM_OBF_CARGO_DISABLE=1 cargo build --release
cp target/release/cargo-demo /tmp/plain
cargo clean && cargo build --release
cmp /tmp/plain target/release/cargo-demo && echo "identical - not obfuscated" \
  || echo "differs - obfuscation applied"
```

## Fixing `rust-objcopy` / `libLLVM.dylib` warnings

`cargo build --release` through the wrapper can print:

```
warning: stripping debug info with `rust-objcopy` failed: signal: 6 (SIGABRT)
  = note: dyld: Library not loaded: @rpath/libLLVM.dylib
          Referenced from: .../lib/rustlib/<host>/bin/rust-objcopy
          Reason: tried: '.../lib/rustlib/<host>/bin/../lib/libLLVM.dylib' (no such file)
```

This is not caused by the obfuscation. The release profile passes
`-C strip=debuginfo`, and the wrapper's driver link is what reaches
`rust-objcopy`. On some rustup installs `rust-objcopy` cannot start at all,
because its rpath is `@loader_path/../lib` -- which resolves to
`<sysroot>/lib/rustlib/<host>/lib/` -- while rustup actually ships
`libLLVM.dylib` one level up, in `<sysroot>/lib/`.

Repair it by putting the library where the rpath looks for it:

```sh
SYSROOT=$(rustc --print sysroot)
HOST=$(rustc -vV | awk '/^host: /{print $2}')
ln -sfn "$SYSROOT/lib/libLLVM.dylib" \
        "$SYSROOT/lib/rustlib/$HOST/lib/libLLVM.dylib"
```

Confirm with:

```sh
"$SYSROOT/lib/rustlib/$HOST/bin/rust-objcopy" --version
# llvm-objcopy, compatible with GNU objcopy
```

The symlink points at the `libLLVM.dylib` from the *same* toolchain, so the
version matches what `rust-objcopy` was built against. Two notes:

- **`rustup update` replaces the toolchain and removes the symlink.** Re-run
  the command above after upgrading.
- Without the fix the build still succeeds and the binary still runs; it just
  keeps the debug information it would have stripped, so the release binary is
  noticeably larger (about 509 KB instead of 472 KB on the example).

An alternative that needs no filesystem change is to export
`DYLD_LIBRARY_PATH="$SYSROOT/lib"` in the shell that runs cargo. macOS strips
`DYLD_*` variables for SIP-protected binaries, but `rust-objcopy` under
`~/.rustup` is not one.

## Verifying the whole thing

From the repository root:

```sh
./scripts/verify-cargo.sh
```

builds a workspace whose binary crate depends on a library crate and has a
build script, then checks that the binary is obfuscated while the library, the
proc-macro and the build script are not, and that the obfuscated and plain
binaries produce identical output.