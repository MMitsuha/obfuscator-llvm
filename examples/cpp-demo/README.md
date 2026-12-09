# cpp-demo

A minimal C++ project that shows the LLVMObfuscator passes being applied by
clang's `-fpass-plugin` switch — one extra flag on the compile line, no
wrapper, no build-system changes.

The program is a license-key validator: conditional branches, loops, a
switch-heavy dispatcher, virtual calls, string literals and integer
arithmetic, so every pass family has something to work on. It depends only
on the C++ standard library, so it builds offline and quickly.

## What is already wired up

`src/main.cpp` annotates functions with `OBF()` / `OBF_FN()` specs from
[`docs/obf_annotations.h`](../../docs/obf_annotations.h) — `build.sh` adds
`-I ../../docs` so the include resolves in-tree. Only annotated functions are
transformed; `main()` itself carries no annotation and stays readable:

| function | spec | technique |
| --- | --- | --- |
| `mix()` | `mba(prob=80), constenc(prob=70)` | arithmetic identities, hidden constants |
| `checksum()` | `bcf(prob=60), split(num=3), substitution(loop=2)` | opaque predicates, block splitting |
| `classifyBand()` | `flattening(opaque=1, fake=1)` | dispatcher state machine |
| `ParityValidator::accepts()` | `vcall(prob=100)` | direct calls via synthetic vtable |
| `LengthValidator::accepts()` | `bcf(prob=40), split(num=2)` | more CFG material |
| `printBanner()` | `strenc(minlen=6)` | string encryption (module-wide) |
| `rootOfTrust()` | `vm` | bytecode virtualisation |

The macros are clang attributes: under gcc/msvc they expand to nothing, so
the same source builds unobfuscated everywhere.

## Prerequisites

1. **Build the plugin.** From the repository root:

   ```sh
   ./scripts/build.sh          # auto-detects LLVM; --help lists options
   ```

   This produces `build/libLLVMObfuscator.dylib` (or `.so`).

2. **Put `clang++` (and `opt`/`llc` for `--ir` mode) on `PATH`**, from the
   same LLVM version the plugin was built against:

   ```sh
   export PATH="/opt/homebrew/opt/llvm/bin:$PATH"   # Homebrew
   ```

   `build.sh` falls back to the usual Homebrew prefixes if `clang++` is not
   on `PATH`; `LLVM_OBF_LLVM_BIN` overrides the directory.

## Build

```sh
cd examples/cpp-demo

./build.sh                   # baseline + obfuscated + output-parity check
./build/cpp-demo-obf         # run with the built-in keys
./build/cpp-demo-obf ABCD-1234-EFGH-5678 hello   # or pass your own keys
```

`build.sh` builds the unobfuscated baseline, builds the obfuscated binary
through the plugin, runs both and fails if the outputs differ, then reports
sizes and whether the secret string literal survived in the binary.

Variants:

```sh
./build.sh --ir                            # build via the opt round-trip (see below)
./build.sh -p "mba,bcf,split,flattening"   # ignore annotations; apply this spec to
                                           # every function (-mllvm -obf-all=...)
./build.sh -O1 --keep-ir                   # more pre-IR for the passes to chew on
./build.sh --seed 42                       # reproducible obfuscation
./build.sh --no-verify                     # skip the baseline comparison
```

## Expected result

The obfuscated binary prints exactly what the baseline does:

```
cpp-demo license validator  [product: OLLVM-DEMO-SECRET]
   [ABCD-1234-EFGH-5678]  hash-band  trust=14529660027120612510 -> VALID
                     [x]  wide-net   trust=5018986533995414798  -> invalid
                      []  parity-mix trust=6975615663376837585  -> invalid
      [0123456789abcdef]  fold-even  trust=9153620804632150535  -> invalid
     [OLLVM-DEMO-SECRET]  fold-even  trust=9303340676389769575  -> invalid
total=1 of 5 accepted
```

but the machine code is considerably larger. Measured on this example
(clang 23, arm64 macOS, `-O2`):

| build | binary | notes |
| --- | --- | --- |
| baseline | 37 392 B | |
| `./build.sh` (annotations) | 368 208 B | ~10x; the VM engine dominates |
| `./build.sh -p "mba,bcf,split,flattening"` | 224 704 B | ~6x, no vm/strenc |
| `./build.sh --ir` | 368 112 B | IR: 1 682 -> 143 665 lines (~85x) |

The `strenc` annotation also makes the secret literal disappear from the
binary — `build.sh` reports it, and you can check directly:

```sh
strings build/cpp-demo-base | grep OLLVM-DEMO-SECRET   # 1 hit
strings build/cpp-demo-obf  | grep OLLVM-DEMO-SECRET   # 0 hits — ciphertext at rest
```

yet the program still prints it: the runtime stub decrypts lazily.

## How the integration works

The default mode is a single compile command — the plugin hooks clang's
pipeline at pipeline start and runs the module driver, which executes the
per-function specs found in the annotations:

```sh
clang++ -O2 -std=c++17 -I ../../docs \
    -fpass-plugin ../../build/libLLVMObfuscator.dylib \
    -mllvm -enable-obfuscation \
    -mllvm -obf-deterministic -mllvm -obf-seed=0xC0FFEE \
    src/main.cpp -o cpp-demo-obf
```

`-mllvm -enable-obfuscation` is the switch that matters: plain
`-fpass-plugin` alone only *registers* the passes and inserts nothing.

`--ir` mode is the `opt` round-trip from the root README, for build systems
that want to inspect the IR in between (for C++ the final link is just
`clang++` again — unlike Rust there is no runtime to pull in):

```sh
clang++ -O2 -std=c++17 -I ../../docs -S -emit-llvm src/main.cpp -o cpp-demo.ll
opt -S -load-pass-plugin ../../build/libLLVMObfuscator.dylib \
    -passes=obfuscation -obf-seed=0xC0FFEE cpp-demo.ll -o cpp-demo.obf.ll
llc -filetype=obj cpp-demo.obf.ll -o cpp-demo.obf.o
clang++ cpp-demo.obf.o -o cpp-demo-obf
```

With `-p SPEC` (or `-mllvm -obf-all=SPEC`), the spec is applied to **every
defined function** and overrides the annotations — the quick way to
experiment with a different strategy without touching the source.

## Seeing what happened

```sh
./build.sh --ir                       # prints IR-line growth
clang++ ... -mllvm -obf-verbose       # log annotation parsing + pass decisions
clang++ ... -mllvm -obf-report-json=report.json   # per-function pass report
clang++ ... -mllvm -obf-verify        # verify the IR after every pass (fatal on break)
```

The report JSON lists, per function, which passes ran and the difficulty /
size metrics; `docs/USER.md` documents it.

## A strenc caveat this example works around

`strenc` encrypts string literals, but a literal whose **pointer escapes its
function** (returned to the caller, retained in memory that outlives the
frame) cannot use the per-call stack-buffer replacement — the returned
pointer would dangle. The pass has escape analysis
(`stringPointerEscapes()` in `src/passes/StringEncryption.cpp`) to leave
such strings in plaintext, but clang's `-O1`/`-O2` switch lowering can slip
through it: a `switch` returning literals becomes a `@switch.table` global
of literal pointers, the table counts as a "persistent user", and the
escaped literal gets encrypted anyway — producing garbage at the call site.

So this example never returns string literals from a function:
`classifyBand()` returns a band *index*, and the names live in a file-scope
table (`kBands`) whose persistent-path decryption happens in a module ctor
before `main`. Literals consumed at their use site (printf arguments, as in
`printBanner()`) are also safe.

## If the obfuscation looks like it did not apply

- **No `-mllvm -enable-obfuscation`.** `-fpass-plugin` alone registers the
  passes but changes nothing.
- **Version mismatch.** `clang++`/`opt`/`llc` must come from the same LLVM
  version the plugin was built against (check `build.sh`'s toolchain header
  against the plugin's).
- **A non-clang compiler.** The `OBF()` macros expand to nothing under
  gcc/msvc — by design, so the source stays portable; use clang++ to see
  the passes.
- **`build.sh` prints `pass plugin not found`.** Build the plugin first
  (`../../scripts/build.sh`) or point `LLVM_OBF_PLUGIN` at an existing
  `libLLVMObfuscator.{dylib,so}`.

## See also

- [`docs/USER.md`](../../docs/USER.md) — the annotation grammar and every
  pass parameter
- [`docs/obf_annotations.h`](../../docs/obf_annotations.h) — the drop-in
  macro cheat-sheet (presets `OBF_MINIMAL` ... `OBF_MAX`)
- [`examples/cargo-demo`](../cargo-demo/README.md) — the same idea for Rust,
  via the cargo `rustc-wrapper`
- Root [`README.md`](../../README.md) — pass reference and build instructions