# About

LLVM obfuscation is a LLVM pass plugin, used to apply transformation on [LLVM assembly language](https://llvm.org/docs/LangRef.html) to provide obfuscation.

The four passes are:

| pass name             | what it does                                                        |
| --------------------- | ------------------------------------------------------------------- |
| `bogus`               | inserts unreachable "altered" basic blocks plus opaque predicates     |
| `substitution`        | rewrites `+ - & \| ^` into equivalent but bulkier instruction trees  |
| `split-basic-blocks`  | splits basic blocks at random points to fragment the CFG             |
| `flattening`          | collapses a function's CFG into a single dispatch loop                |

## Repository layout

```
.
├── CMakeLists.txt          builds both plugins
├── src/                    the plugin
│   ├── Plugin.cpp          pass registration + the LLVM_OBF_*_PASSES hooks
│   ├── Dummy.cpp           a minimal plugin, for testing (BUILD_DUMMY=ON)
│   ├── bogus/              BogusControlFlow
│   ├── substitution/       operator substitution
│   ├── split/              basic-block splitting
│   ├── flattening/         control-flow flattening
│   └── utils/              CryptoUtils (AES-CTR PRNG) and helpers
├── scripts/
│   ├── cargo-obf-wrapper   cargo rustc-wrapper: obfuscate during `cargo build`
│   ├── rust-obf.sh         one-command obfuscation of a standalone .rs file
│   ├── verify.sh           plugin regression matrix (C + Rust, every pass)
│   └── verify-cargo.sh     end-to-end check for the cargo wrapper
├── examples/
│   └── cargo-demo/         a ready-to-build cargo project
└── docs/
    └── ANDROID_NDK.md      cross compilation
```

Build output lands in `build/` (gitignored): `libLLVMObfuscator.dylib` on macOS,
`libLLVMObfuscator.so` elsewhere.

## Compilation

The plugin targets the **new pass manager** and is built against a recent LLVM.
It is known to build against **LLVM 23**; LLVM 18 or newer should also work
(the C++ standard and the pass-plugin header location are selected
automatically).

Here's how you can download, build and install LLVM:
```
git clone --depth 1 --branch llvmorg-23.1.7 https://github.com/llvm/llvm-project.git
cd llvm-project

mkdir -p build && cd build
cmake -G "Ninja" -DCMAKE_INSTALL_PREFIX=/opt/llvm ..
ninja -j$(nproc)
ninja install
```

Or, on macOS with Homebrew, which ships a ready made LLVM 23:
```
brew install llvm
export PATH="/opt/homebrew/opt/llvm/bin:$PATH"
```

Then, to compile the plugin:

```
git clone https://github.com/MMitsuha/obfuscator-llvm.git
cd obfuscator-llvm

mkdir -p build && cd build
cmake -G "Ninja" -DLLVM_DIR=/opt/llvm/lib/cmake ..
ninja -j$(nproc)
```

If the compilation is successful the plugin is `libLLVMObfuscator.so` (or
`.dylib` on macOS) and can be used with **clang** (`-fpass-plugin=`), **opt**
(`-load-pass-plugin`) or **llc**.

### A note on how the plugin links against LLVM

Distributions that ship *both* static archives and an umbrella shared library
(Homebrew does) export `LLVMCore` & co. as `STATIC IMPORTED`. Linking the
plugin against those archives while the host tool runs out of `libLLVM.dylib`
puts **two independent copies of LLVM's global state** in one process. Analysis
pass keys and the pass registry are address-based globals, so a lookup made
through the plugin's copy silently misses the host's and crashes.

`CMakeLists.txt` therefore prefers the shared library whenever one is present
and only falls back to the individual components for source builds. If you see
a crash inside a library pass such as `LowerSwitchPass::run`, that is almost
always the cause.

## Usage

### With clang

This plugin can be used with clang's switch `-fpass-plugin`:

`clang -fpass-plugin=<path/to/llvm/obfuscation>/libLLVMObfuscator.so hello_world.c -o hello_world`

You can chose to insert passes in the optimization pipeline by setting the following environment variables before running clang:
- LLVM_OBF_PEEPHOLE_PASSES
- LLVM_OBF_SCALAROPTIMIZERLATE_PASSES
- LLVM_OBF_VECTORIZERSTART_PASSES
- LLVM_OBF_PIPELINESTART_PASSES
- LLVM_OBF_PIPELINEEARLYSIMPLIFICATION_PASSES
- LLVM_OBF_OPTIMIZERLASTEP_PASSES

For instance if you want to run the flattening, bogus and substitution passes in that order, you can do:
`export LLVM_OBF_SCALAROPTIMIZERLATE_PASSES="flattening, bogus, substitution, split-basic-blocks"`

Refer to the llvm::PassBuilder documentation for more information on each insertion point.

### With opt

[`opt`](https://llvm.org/docs/CommandGuide/opt.html) can be used to apply specific passes from LLVM-IR you
would pre-generate using `clang`.

```
# pre-generate llvm IR
clang -O1 -S -emit-llvm hello_world.c -o hello_world.ll

# apply the pass
opt -S --relocation-model=pic \
    -load-pass-plugin <path/to/llvm/obfuscation>/libLLVMObfuscator.so \
    -passes="bogus,substitution,split-basic-blocks,flattening" \
    hello_world.ll -o hello_world_obfuscated.ll

# generate an object file with llc
llc --relocation-model=pic -filetype=obj hello_world_obfuscated.ll -o hello_world_obfuscated.o

# generate the binary file with clang
clang hello_world_obfuscated.o -o hello_world_obfuscated
```

Note that `opt` parses its command line *before* it loads pass plugins, so the
options the plugin registers with `cl::opt` (`-bcf_prob`, `-bcf_loop`,
`-split_num`, `-sub_loop`) cannot be set on the same `opt` invocation. Use the
`LLVM_OBF_SEED` environment variable for reproducibility instead.

### With Rust

`rustc` does not load LLVM pass plugins, so the passes are applied to the IR
that `rustc` emits.

**Quick path** — `rust-obf.sh` wraps the whole round trip:

```sh
./scripts/rust-obf.sh --verify -O 0 -o myprog_obf myprog.rs
```

Given an ordinary program with a `fn main()`, it rewrites that entry point into
`#[no_mangle] pub extern "C" fn` and compiles everything else as a single
library crate, so internal calls stay inlinable and only the entry point
crosses the FFI boundary. It then obfuscates the emitted IR and links a
generated driver against the result. `--verify` additionally builds the
unobfuscated program and fails if the two produce different output.

`./scripts/rust-obf.sh --help` lists the options: `-p/--passes` picks a subset,
`-O/--opt-level` sets the rustc level (`-O 0` leaves the most IR for the passes
to chew on), `--lib`/`--driver` take sources you split yourself, and
`--no-split` is for programs that already export their entry points.

**Manual path** — the same thing step by step:

```sh
# 1. export the code you want to obfuscate as an extern "C" library
rustc -C opt-level=0 -Ccodegen-units=1 --crate-type=lib --emit=llvm-ir \
      --edition 2021 mylib.rs -o mylib.ll

# 2. obfuscate it
opt -S -load-pass-plugin=build/libLLVMObfuscator.dylib \
    -passes="bogus,substitution,split-basic-blocks,flattening" \
    mylib.ll -o mylib_obf.ll

# 3. lower back to an object file and archive it
llc -filetype=obj mylib_obf.ll -o mylib_obf.o
ar rcs libmyobf.a mylib_obf.o

# 4. link the driver against it; rustc supplies the Rust runtime
rustc --edition 2021 -C opt-level=0 mymain.rs -L . -l static=myobf -o myprog
```

`mymain.rs` declares the entry points with an `extern "C"` block:

```rust
extern "C" {
    fn my_function(x: i64) -> i64;
}
fn main() {
    println!("{}", unsafe { my_function(42) });
}
```

Step 4 has to go through `rustc`, not `clang`: the object still has undefined
references into `std`/`core`/`alloc`, and rustc is what knows how to lay the
runtime next to it. Linking the archive with `clang` plus the sysroot rlibs by
hand gets stuck on `___rust_alloc` and friends.

Two caveats worth knowing:

- **Only the entry point crosses the FFI boundary.** Anything the driver calls
  must be `#[no_mangle] pub extern "C"`; everything else is compiled as one
  crate and optimises normally.
- **`flattening` bails on functions with unwinding paths.** Any basic block
  containing `invoke` or a landing pad makes the whole function be left alone,
  rather than emit IR the verifier would reject. Functions that allocate
  (`Vec`, `String`, ...) are obfuscated fine.

`./scripts/verify.sh` runs the whole matrix -- every pass on its own and combined,
against both a C and a Rust frontend -- and checks that each obfuscated binary
produces byte-identical output to the unobfuscated one.

### With cargo

`scripts/cargo-obf-wrapper` is a [`rustc-wrapper`](https://doc.rust-lang.org/cargo/reference/config.html#buildrustc-wrapper),
so plain `cargo build` applies the passes with no other changes to the project.

**There is a working example in [`examples/cargo-demo`](examples/cargo-demo/README.md)**
-- a dependency-free serial-key validator whose `.cargo/config.toml` already
points at the wrapper. From the repository root:

```sh
cmake -G Ninja -B build -S . -DLLVM_DIR=/opt/homebrew/opt/llvm/lib/cmake/llvm \
      -DCMAKE_BUILD_TYPE=Release
ninja -C build                       # builds build/libLLVMObfuscator.dylib

export PATH="/opt/homebrew/opt/llvm/bin:$PATH"   # needs opt and llc
cd examples/cargo-demo
cargo build --release
./target/release/cargo-demo
```

To wire it into your own project instead, point cargo at the wrapper:

```toml
# .cargo/config.toml  (in the project, or ~/.cargo/config.toml for everything)
[build]
rustc-wrapper = "/absolute/path/to/obfuscator-llvm/scripts/cargo-obf-wrapper"
```

```sh
cargo build          # binary crates are obfuscated
cargo build --release
```

The wrapper prints a notice for every crate it obfuscates, so `cargo build`
alone tells you whether the passes ran:

```
cargo-obf: obfuscating crate 'cargo_demo' with passes: bogus,substitution,split-basic-blocks,flattening
cargo-obf: IR lines: 1487 -> 5728
cargo-obf: obfuscated binary written to .../out/cargo_demo
```

**If no `cargo-obf:` line appears, cargo never invoked the wrapper.** The two
usual causes:

- **A stale `target/`.** Cargo's fingerprint does not track
  `.cargo/config.toml`, so a crate built before the wrapper was configured is
  reported `Finished` without rustc running again. Use `cargo clean`, or
  `touch` a source file.
- **The wrapper path is relative and cargo resolved it somewhere else.** Cargo
  resolves `rustc-wrapper` against the directory it was invoked from, not
  against the config file. Run cargo from the project directory, or give an
  absolute path.

`examples/cargo-demo/README.md` has the full troubleshooting write-up.

For each rustc invocation that builds a **binary** crate, the wrapper rewrites
`fn main()` into `#[no_mangle] pub extern "C" fn __cargo_obf_main()`, compiles
the crate as a library to IR, runs the passes, lowers and archives the result,
then links a generated shim driver. The shim is what makes this work: rustc's
own `main` still performs `lang_start`, argument setup, panic handling and exit
codes, so `std::env::args()` and friends keep behaving normally inside the
obfuscated code.

Everything else is passed straight through to rustc:

- library crates (a dependency's `.rlib` must stay a real rlib)
- proc-macro crates
- build scripts
- any crate whose `main` has a return type, e.g. `fn main() -> Result<..>` --
  the shim could not forward that without silently dropping the exit code, so
  the wrapper declines and builds normally rather than ship a wrong binary
- anything where the plugin, `opt`, `llc` or `ar` is missing, or where a step
  fails

That last point is deliberate: **a failure here degrades to a normal build, it
never breaks `cargo build`.**

Environment variables:

| variable | effect |
| --- | --- |
| `LLVM_OBF_CARGO_DISABLE=1` | pass everything through; equivalent to not installing the wrapper |
| `LLVM_OBF_CARGO_PASSES` | passes to run (default: all four) |
| `LLVM_OBF_CARGO_ONLY` | comma separated crate names to obfuscate; default is every binary crate |
| `LLVM_OBF_PLUGIN` | pass plugin path |
| `LLVM_OBF_LLVM_BIN` | directory holding `opt`/`llc` |
| `LLVM_OBF_SEED` | forwarded to `opt` for reproducible output |
| `LLVM_OBF_VERBOSE=1` | trace decisions on stderr |
| `LLVM_OBF_KEEP_WORK=1` | keep the intermediates (IR, object, archive) for inspection |

`./scripts/verify-cargo.sh` checks the wrapper end to end: it builds a workspace whose
binary crate depends on a library crate and has a build script, confirms the
binary is obfuscated while the library, the proc-macro and the build script are
not, and that the obfuscated and plain binaries produce identical output.

If `cargo build --release` through the wrapper prints
`stripping debug info with rust-objcopy failed`, that is a rustup packaging
quirk rather than anything to do with the passes -- see
[examples/cargo-demo/README.md](examples/cargo-demo/README.md#fixing-rust-objcopy--libLLVMdylib-warnings)
for the one-line repair.

### Debugging

To allow debugging passes in a deterministic way, the environment variable `LLVM_OBF_SEED` can be set to fix the CryptoUtils seed (used to for all random number generation and
encryption).

The variable should contain a hex string of 32 characters or 34 characters if prefixed with "0x", for example:
`export LLVM_OBF_SEED="0xA04252B187478C00A40BC6D81D1A8A52"`

The environement variable `LLVM_OBF_DEBUG_SEED` can be set to "y" to enable printing the seed everytime the plugin is loaded.

## Cross compilation

 - [With Android NDK](docs/ANDROID_NDK.md)

# Acknowledgement

This project started from [`Obfuscator-LLVM`](https://github.com/obfuscator-llvm/obfuscator) by the information security group of the University of Applied Sciences and Arts Western Switzerland of Yverdon-les-Bains
([HEIG-VD](https://heig-vd.ch/international)).