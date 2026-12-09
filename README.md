# About

LLVM obfuscation is a LLVM pass plugin, used to apply transformation on [LLVM assembly language](https://llvm.org/docs/LangRef.html) to provide obfuscation.

Since the [xollvm](https://github.com/und3ath/xollvm) merge, the plugin body
is the **annotation-driven xollvm engine** (LLVM 22/23, new pass manager, no
LLVM source edits), and the classic obfuscator-llvm invocation styles keep
working through a compatibility layer (`src/registration/LegacyCompat.cpp`).
See [docs/XOLLVM-MERGE.md](docs/XOLLVM-MERGE.md) for what changed relative to
upstream xollvm.

Two ways to drive the passes:

- **Annotation-driven** (xollvm native): mark functions with
  `__attribute__((annotate("obf: ...")))` and run `-passes=obfuscation` (or
  `-mllvm -enable-obfuscation` inside clang). Every knob is documented in
  [docs/USER.md](docs/USER.md) and the cheat-sheet
  [docs/obf_annotations.h](docs/obf_annotations.h).
- **Legacy** (this repository's classic surface): `-passes=bogus`,
  `-passes=mba`, the `LLVM_OBF_*_PASSES` environment variables,
  `LLVM_OBF_SEED`, and the `-bcf_prob`/`-bcf_loop`/`-split_num`/`-sub_loop`
  options all still work module-wide, without annotations.

The passes:

| pass ID         | classic name        | what it does                                                        |
| --------------- | ------------------- | ------------------------------------------------------------------- |
| `bcf`           | `bogus`             | inserts unreachable "altered" basic blocks plus opaque predicates     |
| `substitution`  | `substitution`      | rewrites `+ - & \| ^` into equivalent but bulkier instruction trees  |
| `split`         | `split-basic-blocks`| splits basic blocks at random points to fragment the CFG             |
| `flattening`    | `flattening`        | collapses a function's CFG into a single dispatch loop                |
| `mba`           | —                   | mixed boolean-arithmetic rewrites of integer expressions             |
| `constenc`      | —                   | encrypts scalar constants into runtime-opaque materialisations       |
| `sdiff`         | —                   | volatile-slot masking that resists local simplification              |
| `vcall`         | —                   | virtualises direct calls via synthetic vtables                       |
| `shield`        | —                   | post-hardening volatile barriers and opaque identities               |
| `adec`          | —                   | anti-decompiler: indirectbr trampolines, asm junk, pointer aliasing  |
| `vm`            | —                   | code virtualisation: compiles the body into a private bytecode stream|
| `strenc`        | —                   | module-only: encrypts string literals (ChaCha20/AES in-place stub)   |
| `fmerge`        | —                   | module-only: merges functions sharing a `group=` label               |

## Repository layout

```
.
├── CMakeLists.txt          builds the plugin (+ optional dummy)
├── include/                public headers (llvm/Transforms/Obfuscator/**)
├── src/                    the plugin
│   ├── registration/       PluginEntry.cpp (pass registration) +
│   │                       LegacyCompat.cpp (classic workflow compat layer)
│   ├── passes/             the obfuscation transformations, one file per pass
│   │                       (BogusControlFlow, Substitution, SplitBasicBlock,
│   │                        Flattening, MBAObfuscation, ConstantEncryption,
│   │                        SemanticDiffusion, VirtualCall, AntiDecompiler,
│   │                        AntiOptimizationShield, StringEncryption,
│   │                        FunctionMerging)
│   ├── vm/                 code virtualisation engine (VMPass*)
│   ├── adecomp/            anti-decompiler technique/gadget backends
│   ├── support/            shared infrastructure (RNG, opaque predicates,
│   │                       metrics, reporting, EH / target compat)
│   ├── pipeline/           config / options / annotation analysis / orchestration
│   ├── aes_stub/           AES-CTR/ChaCha20 runtime stub (compiled to
│   │                       bitcode at build time, embedded, linked by
│   │                       strenc/vm at pass runtime)
│   └── Dummy.cpp           a minimal plugin, for testing (BUILD_DUMMY=ON)
├── scripts/
│   ├── build.sh            configure + build the plugin (auto-detects LLVM)
│   ├── cargo-obf-wrapper   cargo rustc-wrapper: obfuscate during `cargo build`
│   ├── rust-obf.sh         one-command obfuscation of a standalone .rs file
│   ├── verify.sh           plugin regression matrix (C + Rust, every pass)
│   ├── verify-cargo.sh     end-to-end check for the cargo wrapper
│   ├── vm-probe.sh         VM virtualisation differential probe
│   └── run-xollvm-tests.sh the xollvm runtime test suite against the plugin
├── tests/                  xollvm test suite + report tools (python)
├── examples/
│   ├── cargo-demo/         a ready-to-build cargo project (Rust)
│   └── cpp-demo/           a ready-to-build clang++ project (C++, annotated)
├── LICENSES/               third-party licences (xollvm, obfuscator-llvm)
└── docs/
    ├── USER.md             annotation-driven usage guide (xollvm)
    ├── BUILD.md            build instructions
    ├── VM.md, FMERGE.md, whole-program.md, ...   pass deep-dives
    ├── obf_annotations.h   drop-in OBF() macro cheat-sheet
    ├── XOLLVM-MERGE.md     what this repository changed vs upstream xollvm
    └── ANDROID_NDK.md      cross compilation
```

Build output lands in `build/` (gitignored): `libLLVMObfuscator.dylib` on macOS,
`libLLVMObfuscator.so` elsewhere.

## Compilation

The plugin targets the **new pass manager** and is built against a recent LLVM.
The xollvm engine targets **LLVM 22 and 23** (upstream's CI builds both; the
C++ standard and the pass-plugin header location are selected automatically).
This repository is verified against **LLVM 23.1.7**.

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

Then, to compile the plugin — the bundled script auto-detects your LLVM
install (Homebrew, `llvm-config` on `PATH`, or the usual prefixes) and builds
into `build/`:

```
./scripts/build.sh                  # Release;  --help lists every option
./scripts/build.sh -t Debug --clean # fresh Debug build
```

Or drive CMake directly:

```
git clone https://github.com/MMitsuha/obfuscator-llvm.git
cd obfuscator-llvm

mkdir -p build && cd build
cmake -G "Ninja" -DLLVM_DIR=/opt/llvm/lib/cmake/llvm ..
ninja -j$(nproc)
```

If the compilation is successful the plugin is `libLLVMObfuscator.so` (or
`.dylib` on macOS) and can be used with **clang** (`-fpass-plugin=`), **opt**
(`-load-pass-plugin`) or **llc**.

Build prerequisites beyond LLVM itself:

- **clang** — used once at build time to compile `src/aes_stub/aes_stub.c`
  (the string-encryption / VM-bytecode decryption runtime) to LLVM bitcode,
  which is embedded into the plugin. CMake prefers the clang that ships with
  the LLVM you point it at; override with `-DOBF_AES_CLANG_EXE=/path/to/clang`.
- **python3** — runs the bitcode-to-C-array embedding step.
- **`llvm/IR/IntrinsicsX86.h`** — enables the `rdtscStretch` anti-decompiler
  technique (`-DOBF_ENABLE_RDTSC_STRETCH=OFF` to skip it; it auto-disables
  when the header is missing).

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

### Annotation-driven (xollvm engine)

Annotate the functions you want transformed — everything else is left
untouched. The spec is a comma-separated pass list with `key=value`
parameters (full grammar + every knob: [docs/USER.md](docs/USER.md);
drop-in macros: [docs/obf_annotations.h](docs/obf_annotations.h)):

```c
#include "obf_annotations.h"

OBF("mba(prob=60), bcf(prob=40,loop=1), split")     /* everyday hardening */
int checksum(int x) { ... }

OBF_MAX                                              /* VM + everything, heavy */
int license_ok(const char *key) { ... }
```

```
# pre-generate IR
clang -O1 -S -emit-llvm hello_world.c -o hello_world.ll

# run the module obfuscation entry pass
opt -S -load-pass-plugin=build/libLLVMObfuscator.dylib \
    -passes=obfuscation -obf-seed=1 hello_world.ll -o hello_world_obf.ll

# diagnostics / reports (see docs/USER.md)
opt -disable-output -load-pass-plugin=build/libLLVMObfuscator.dylib \
    -passes=obf-dump-config -obf-verbose hello.ll          # resolved configs
opt -load-pass-plugin=build/libLLVMObfuscator.dylib \
    -passes=obf-metrics hello.ll -o /dev/null > metrics.jsonl
```

Without annotations you can still apply a spec to **every defined function**
of a module with `-obf-all` (same grammar as the annotation specs):

```
opt -S -load-pass-plugin=build/libLLVMObfuscator.dylib -passes=obfuscation \
    -obf-all="mba,bcf,split,flattening" hello.ll -o hello_obf.ll
```

and inside clang (no `opt` round-trip):

```
clang -O2 -fpass-plugin=build/libLLVMObfuscator.dylib \
      -mllvm -enable-obfuscation -mllvm -obf-all="bcf,split" hello.c -o hello
```

Individual passes also run directly as named passes (`-passes=mba`,
`-passes=vm`, `-passes=strenc`, ...) through the compatibility layer below.

### With clang

This plugin can be used with clang's switch `-fpass-plugin`:

`clang -fpass-plugin=<path/to/llvm/obfuscation>/libLLVMObfuscator.so hello_world.c -o hello_world`

**There is a working, verified example in
[`examples/cpp-demo`](examples/cpp-demo/README.md)** -- an annotated C++
license validator whose per-function `obf:` specs (`mba`, `bcf`, `split`,
`flattening`, `vcall`, `strenc`, `vm`) are applied by a single
`clang++ -fpass-plugin=... -mllvm -enable-obfuscation` command. Its
`build.sh` also demonstrates the `opt` round-trip and the annotation-free
`-obf-all` mode.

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

These hooks accept **both** the classic names and the xollvm pass IDs
(`mba`, `bcf`, `constenc`, `sdiff`, `vcall`, `split`, `flattening`, `shield`,
`adec`, `vm`, `strenc`, `fmerge`, ...). One semantic change vs the classic
plugin: the three module-level insertion points (PIPELINESTART,
PIPELINEEARLYSIMPLIFICATION, OPTIMIZERLASTEP) used to be silently ignored;
they now inject the listed passes (wrapped in a module-to-function adaptor).

> **`vm` caveat**: virtualisation appends engine functions to the module
> while it runs, which is not safe at the three *function-level* insertion
> points (PEEPHOLE, SCALAROPTIMIZERLATE, VECTORIZERSTART) -- they run inside
> clang's CGSCC pipeline, where the appended functions invalidate the
> LazyCallGraph and clang crashes. Requesting `vm` there skips it with a
> one-time `obf-compat:` warning. Use `LLVM_OBF_PIPELINESTART_PASSES=vm`
> (module level) or `-mllvm -enable-obfuscation -mllvm -obf-all=vm` instead.
> `tests/test_vm_integration.py` covers this and the other multi-TU vm
> integration contracts (stub linkage, callee-table keep-alive, decrypt-ctor
> priority vs user constructors).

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

Options the plugin registers with `cl::opt` — the legacy knobs (`-bcf_prob`,
`-bcf_loop`, `-split_num`, `-sub_loop`) and the engine's `-obf-*` options —
must appear *after* `-load-pass-plugin` on the `opt` command line (the plugin
loads while that option is parsed). `LLVM_OBF_SEED` works regardless of
ordering, for reproducibility.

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
- **`flattening` and unwinding paths.** The engine is EH-aware (`invoke`
  normal edges are rerouted through trampolines; EH pads are excluded from
  flattening), and on top of that this repository caps the SSA
  demote-to-stack cascade: a function whose cascade does not converge (the
  upstream hang shape is a rustc `-O0` main with a personality + `invoke`s)
  is left unflattened -- native and correct -- rather than looping. See
  [docs/XOLLVM-MERGE.md](docs/XOLLVM-MERGE.md) §2. Functions that allocate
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
| `LLVM_OBF_CARGO_PASSES` | passes to run (default: the four classic ones; xollvm IDs and the `obfuscation` module driver also work) |
| `LLVM_OBF_CARGO_OPTS` | extra raw `opt` arguments appended after `-load-pass-plugin` -- this is how you **tune parameters** (see below) |
| `LLVM_OBF_CARGO_ONLY` | comma separated crate names to obfuscate; default is every binary crate |
| `LLVM_OBF_PLUGIN` | pass plugin path |
| `LLVM_OBF_LLVM_BIN` | directory holding `opt`/`llc` |
| `LLVM_OBF_SEED` | forwarded to `opt` for reproducible output |
| `LLVM_OBF_VERBOSE=1` | trace decisions on stderr |
| `LLVM_OBF_KEEP_WORK=1` | keep the intermediates (IR, object, archive) for inspection |

#### Tuning parameters under cargo

`LLVM_OBF_CARGO_OPTS` is shlex-split and injected into the wrapper's `opt`
invocation, so any plugin option works. Two styles:

**A. Classic named passes + knobs** (what the wrapper does by default):

```sh
LLVM_OBF_CARGO_PASSES="bogus,split-basic-blocks" \
LLVM_OBF_CARGO_OPTS="-bcf_prob=80 -split_num=4" \
cargo build --release
```

Only the four legacy passes have knob equivalents (`-bcf_prob`, `-bcf_loop`,
`-split_num`, `-sub_loop`); xollvm IDs (`mba`, `vm`, ...) run at their default
parameters in this style. Add `LLVM_OBF_VERBOSE=1` to see the resolved config
(`cfg->num=4`, `iterations=N`, ...) on stderr.

**B. Full driver + `-obf-all`** (every knob, per [docs/USER.md](docs/USER.md)):

```sh
LLVM_OBF_CARGO_PASSES=obfuscation \
LLVM_OBF_CARGO_OPTS='-obf-all="mba(preset=high),bcf(prob=40),split(num=6),vm(hardened=1)" -obf-seed=1' \
cargo build --release
```

`obfuscation` is the module driver: it enforces the canonical pass order,
applies the IR-growth budget and runs `strenc`/`fmerge` when enabled. Note
that with `-obf-all` set, the spec is the single source of truth -- list every
pass you want (Rust sources cannot carry `obf:` annotations).

`cargo clean` between experiments: cargo's fingerprint does not track the
wrapper's environment variables, so a changed `LLVM_OBF_CARGO_*` alone does
not trigger a rebuild.

Both styles need the plugin's LLVM (`opt`, `llc`) reachable: either on `PATH`
(`export PATH="/opt/homebrew/opt/llvm/bin:$PATH"` on Homebrew macOS) or via
`LLVM_OBF_LLVM_BIN=<dir>`. If a tool is missing the wrapper prints
`cargo-obf: <tool> not found -- building WITHOUT obfuscation...` and the
build silently succeeds unobfuscated -- after fixing the environment, run
`cargo clean` (or `touch src/main.rs`) so the wrapper is invoked again.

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

To allow debugging passes in a deterministic way, the environment variable `LLVM_OBF_SEED` can be set to fix the seed used for all random number generation
and encryption (the engine's module seed; per-function and per-pass seeds derive from it).

The variable should contain a hex string (optionally prefixed with "0x") or a
decimal number, for example:
`export LLVM_OBF_SEED="0xA04252B187478C00A40BC6D81D1A8A52"`

The equivalent engine options are `-obf-seed=<N>` plus `-obf-deterministic`
(derive the seed from the module identifier) — see [docs/USER.md](docs/USER.md).

The environement variable `LLVM_OBF_DEBUG_SEED` can be set to "y" to print the resolved module seed
(`SEED = 0x...`, when the obfuscation analysis runs).

## Limitations

Known issues in the merged engine, all reproducible with
`./scripts/run-xollvm-tests.sh` (upstream xollvm's CI only smoke-tests; its
runtime suite is not part of CI):

- **`vm` + variadic calls (fixed here, defensively).** Upstream's VM call
  handler mis-marshals variadic call sites (corrupted arguments, silently
  dropped `printf`s — upstream's own `rt_vm_v7_call_vararg` fails its runtime
  comparison on AArch64 against a pristine build). This repository guards it:
  a function containing a variadic call is left **native** instead of being
  virtualized (`src/vm/VMPass_Emitter.cpp`, "Vararg-call guard"). Remove the
  guard once the handler is fixed upstream.
- **`vm` anti-debug binding gates on non-Windows.** The `vm_bindadeb_ctor_present`
  suite gates look for `IsDebuggerPresent` (a Windows API) inside the VM's
  anti-debug constructor; on macOS/Linux those tests report gate failures
  although the passes run. Upstream issue, not a merge regression.
- **`strenc` retention holes.** Strings whose pointers are *passed as call
  arguments* are still encrypted (the dominant `printf`-style pattern), and
  storing a string pointer into a same-function stack slot is allowed. A
  callee that retains an argument pointer past the call, or code that lets
  the address of such a slot escape, would see a dangling pointer. Pointers
  that are returned, stored to non-local memory, or retained in global
  initializers are detected and those strings are left in plaintext
  (`stringPointerEscapes` in `src/passes/StringEncryption.cpp`).
- **`flattening` skips non-converging functions.** Where the SSA
  demote-to-stack cascade does not terminate (upstream bug on
  invoke/landingpad shapes — rustc `-O0` mains with a personality), the
  function is left unflattened (native, correct) instead of hanging; see
  the convergence guard in `docs/XOLLVM-MERGE.md`.
- **`vm` conflicts with `flattening`** (both restructure the CFG) — the
  pipeline driver enforces this; pick one per function.

## Cross compilation

 - [With Android NDK](docs/ANDROID_NDK.md)

# Acknowledgement

This project started from [`Obfuscator-LLVM`](https://github.com/obfuscator-llvm/obfuscator) by the information security group of the University of Applied Sciences and Arts Western Switzerland of Yverdon-les-Bains
([HEIG-VD](https://heig-vd.ch/international)).

Since the xollvm merge, the plugin engine is [`und3ath/xollvm`](https://github.com/und3ath/xollvm)
(Apache-2.0 WITH LLVM-exception, see [LICENSE-XOLLVM.TXT](LICENSES/LICENSE-XOLLVM.TXT));
the legacy obfuscator-llvm code that remains (scripts, tooling, the original
pass lineage) is under the UIUC/NCSA-style
[Obfuscator-LLVM license](LICENSES/LICENSE-OBFUSCATOR.TXT). Changes this repository
made on top of upstream xollvm are listed in
[docs/XOLLVM-MERGE.md](docs/XOLLVM-MERGE.md).