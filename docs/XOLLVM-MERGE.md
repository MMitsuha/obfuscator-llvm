# What this repository changed relative to upstream xollvm

The plugin engine is [und3ath/xollvm](https://github.com/und3ath/xollvm)
(merged 2026-12-08, upstream commit `be963aa`), vendored under `src/` with
this repository's layout and tooling kept intact. Everything below is either
**additive** (repo-specific glue) or a **marked fix** to vendored code —
search the tree for `repo merge fix` to find every fix site. When re-syncing
with upstream, re-apply the fixes and keep the additive layer.

## 1. Additive: the legacy compatibility layer

This repository started as a port of the classic obfuscator-llvm passes
(`bogus` / `substitution` / `split-basic-blocks` / `flattening`), driven by
`-passes=<name>` and `LLVM_OBF_*_PASSES` environment variables. The xollvm
engine is annotation-driven: without an `obf:` annotation (or `-obf-all`)
every pass resolves an empty config and no-ops, and individual passes are
not registered as named passes at all.

`src/registration/LegacyCompat.{h,cpp}` restores the classic surface on top
of the new engine:

- **Named passes.** Every classic name (`bogus`, `substitution`,
  `split-basic-blocks`, `flattening`) and every xollvm pass ID/alias
  (`mba`, `bcf`, `constenc`, `sdiff`, `vcall`, `split`, `flattening`/`fla`,
  `shield`, `adec`, `vm`/`virtualize`/`virt`, `strenc`, ...) is registered
  as a directly-runnable pass (`opt -passes=mba`, ...). Requesting one
  publishes an accumulated global spec via `setObfGlobalSpecOverride()`.
- **Global-spec override + fallback config.** The annotation analysis
  (`src/pipeline/ObfuscationAnnotationAnalysis.cpp`, marked additions) consults
  the override when `-obf-all` is unset, and `getObfCache`/`getObfConfig`
  synthesize a per-module fallback cache from it when no module-level
  analysis run precedes the passes (the bare `-passes=<name>` / env-var
  workflow). Annotation-driven behaviour is byte-identical when the override
  is empty.
- **Environment hooks.** The six `LLVM_OBF_*_PASSES` variables are attached
  at the same PassBuilder extension points as the classic plugin. One
  semantic improvement: the three module-level insertion points
  (PIPELINESTART / PIPELINEEARLYSIMPLIFICATION / OPTIMIZERLASTEP) used to be
  silently ignored by the classic plugin (its MPM callback always returned
  false); they now inject the listed passes via a
  ModuleToFunctionPassAdaptor.
- **Legacy knobs.** `-bcf_prob` / `-bcf_loop` / `-split_num` / `-sub_loop`
  are re-registered and folded into the published spec, including the
  classic defaults (`split(num=2)` etc.), so `-passes=split-basic-blocks`
  behaves like the old pass unless told otherwise.
- **Seeding.** `LLVM_OBF_SEED` (hex or decimal) feeds `computeModuleSeed()`;
  `LLVM_OBF_DEBUG_SEED=y` prints the resolved module seed. The classic
  128-bit cryptoutils seed is gone with the old passes — the engine derives
  module → function → pass seeds from the 64-bit module seed (see
  `-obf-seed` / `-obf-deterministic` in docs/USER.md).
- **VM named-pass guard.** `LegacyVMWithRepairPass` (compat layer) mirrors
  the module driver's `isObfGenerated()` early-return and appends the SSA
  repair the driver runs after `vm` (`NeedsSSARepair`). Without the guard,
  LLVM 23's function-pass adaptor visits the VM engine functions appended
  mid-run and feeds them back through the VM (segfault / corrupted output).

`src/registration/PluginEntry.cpp` gained one call (`registerLegacyCompatPasses`)
plus its include; everything else there is upstream.

## 2. Marked fixes to vendored upstream code

| File | Fix | Why |
| --- | --- | --- |
| `src/passes/Flattening.cpp` | `F.dump()` → `errs() << F` in the `#ifndef NDEBUG` verification path | `llvm::Value::dump()` is not exported by every libLLVM build (Homebrew's shared library omits it) → plugin link failure |
| `src/passes/StringEncryption.cpp` | dead-AES-chain cleanup moved into `StringEncryptionPass::run()` (all exit paths) + unreferenced `__aes_key_a/b` declarations dropped | `linkStub()` pulls in the whole AES stub; the chacha path's early returns (e.g. "no encryptable strings") left a dead `__aes_decrypt` with unresolved provider references → `undefined symbol ___aes_key_a` at final link |
| `src/passes/StringEncryption.cpp` | `stringPointerEscapes()` intra-procedural escape analysis; escaping strings are left in plaintext (persistent-global strings exempt) | the stack-buffer replacement dangles when the string pointer escapes the function — e.g. clang `-O0` turns `return w ? "a" : "b";` into select-of-pointers + `ret` → caller reads scrubbed/dead stack memory |
| `src/support/OpaqueUtils.cpp` | `pickI32FromContext()` uses `getTerminatorOrNull()` | `adec`'s deadDecoy erases a split block's unconditional branch before building its opaque cond-br; a block whose first real instruction was the split point ends up empty and terminator-less → assertion (`cannot get terminator of non-well-formed block`), seed-dependent, reproducible with `opt -passes=obfuscation` on `-O0` IR |
| `src/vm/VMPass_Emitter.cpp` + `src/vm/VMPass_AggNorm.cpp` | variadic-call handling: direct variadic call sites are forwarded through module-cached `@__obf_vm_vtramp_` trampolines (`VMImpl::trampolineVarargCalls`, runs regardless of the `aggregates` knob); the emitter's guard is narrowed to a backstop for variadic **indirect** calls (no resolvable callee), which safe-skip | upstream's uniform all-fixed call marshalling emits an indirect call with no vararg tail, so on AArch64-Darwin the callee's `va_start` reads an unsaved area (upstream's own `rt_vm_v7_call_vararg` fails its runtime comparison on AArch64 against a **pristine** upstream build; reproduced in pure C without the obfuscator). The trampoline's body calls the callee as a direct `Function*` with the declared variadic type, letting the backend apply the target's convention. See docs/VM_RUST_PLAN.md §8.7(B) |
| `src/support/Utils.cpp` + `src/passes/Flattening.cpp` | `demoteForCFGChange` convergence guard (capped rounds, `ConvergedOut` flag); flattening leaves the function unflattened on non-convergence | the demote-to-stack cascade never terminates on invoke/landingpad shapes: rustc `-O0` mains (personality + `invoke`) loop `opt -passes=flattening` forever (pristine upstream hangs identically — `scripts/rust-obf.sh -O 0` with `flattening` hung for minutes). Partial demotions are semantically neutral; `promoteDemotedAllocas` restores SSA on the failure path |
| `src/pipeline/ObfuscationPipeline.cpp` | symmetric `conflicts` declaration: `flattening` now also lists `vm` | `enforceConflicts` fires once per pair via a `p < c` guard, which requires BOTH sides declared; upstream only declared `vm.conflicts={flattening}`, so `-obf-all="vm,flattening"` silently ran two whole-CFG rewriters over the same function instead of the documented fatal ("vm conflicts with flattening", docs/USER.md). Now: `LLVM ERROR: conflicting passes both enabled: 'flattening' and 'vm'` |

## 3. Build system

`CMakeLists.txt` (repo top level) builds the engine as the loadable plugin
`libLLVMObfuscator.{dylib,so}` — the name every script in `scripts/` and
`examples/cargo-demo` expects. It keeps this repository's proven linking
strategy (prefer the umbrella shared libLLVM to avoid double LLVM global
state on Homebrew-style installs; component fallback extended with
`LLVMLinker`, `LLVMBitReader`, `LLVMIPO`, `LLVMScalarOpts` for the engine's
`llvm::Linker` / bitcode / IPO / scalar uses), and wires upstream's AES-stub
generation (`src/aes_stub/`, unmodified) with:

- clang discovery: `find_program(OBF_AES_CLANG_EXE NAMES clang clang-23 ...
  clang-19 HINTS ${LLVM_TOOLS_BINARY_DIR} ...)` — override with
  `-DOBF_AES_CLANG_EXE=...`; exported to the stub build as `_AES_CLANG_EXE`
  (the variable name `src/aes_stub/CMakeLists.txt` expects).
- `OBF_ENABLE_RDTSC_STRETCH`: auto-on when `llvm/IR/IntrinsicsX86.h` exists
  (plain `EXISTS` check — `check_include_file_cxx`'s try_compile does not
  inherit `include_directories()`).
- `BUILD_DUMMY` (`src/Dummy.cpp`, kept from the classic repo) is unchanged.

Upstream's dual-mode CMake (static in-tree extension via
`LLVM_EXTERNAL_PROJECTS` + `add_llvm_pass_plugin`) was **not** adopted: this
repository ships the loadable-plugin workflow only. The upstream
`CMakeLists.txt` is not vendored; if a static toolchain build is ever wanted,
port `src/` into an LLVM tree and re-create that wiring.

`scripts/run-xollvm-tests.sh` runs upstream's runtime suite
(`tests/obf_runtime_tests.py`, vendored unmodified under `tests/`) against
the loadable plugin via a shim `bin/` dir that injects
`-load-pass-plugin` into every `opt` invocation (the suite otherwise assumes
a built-in toolchain). Budget/strict-skips tests need
`--obf-report --obf-report-out <dir>` (see utils docs, `docs/TESTS.md`).

`scripts/cargo-obf-wrapper` gained `LLVM_OBF_CARGO_OPTS`: extra raw `opt`
arguments (shlex-split) injected after `-load-pass-plugin`, which is how
parameters are tuned in the cargo flow (classic named passes + legacy knobs,
or `LLVM_OBF_CARGO_PASSES=obfuscation` + `-obf-all="<full spec>"`). See the
README's "With cargo" section.

## 4. Removed

The classic pass implementations are gone (they live in git history up to
commit `3fa5a1c`): `src/Plugin.cpp`, `src/bogus/`, `src/substitution/`,
`src/split/`, `src/flattening/`, `src/utils/` (CryptoUtils AES-CTR PRNG —
replaced by the engine's deterministic `Rng`/`PassRng` seeding). Their names
and workflows are preserved by the compatibility layer (section 1).

## 5. Verification status (2026-12-08, LLVM 23.1.7 Homebrew, macOS arm64)

- `scripts/verify.sh`: 13/13 (classic workflow: every pass individually and
  combined, C + Rust frontends, env-var EP injection, seed determinism).
- `scripts/verify-cargo.sh`: 6/6 (cargo wrapper end-to-end: obfuscated ==
  plain output, build-script/lib passthrough, `Result<main>` fallback).
- `scripts/rust-obf.sh --verify -O 0 -p bogus,substitution,split-basic-blocks,flattening`:
  outputs match (this is the workflow the flattening convergence guard fixed;
  it hung for minutes on pristine upstream).
- `tests/` suite via `scripts/run-xollvm-tests.sh --quick --seeds 1,2
  --obf-report ...`: 227 tests. Remaining reds are upstream/platform, not
  merge regressions: 6× `bindadeb` gates (expect the Windows-only
  `IsDebuggerPresent` API on macOS/Linux) and `rt_vm_v7_call_vararg` (fails
  its VM gates *by design* now, because the section-2 guard leaves the
  variadic-calling function native instead of corrupting its output)
  [superseded 2026-12-09: the §8.7(B) trampoline fix virtualises variadic
  call sites; the case now carries the positive VM gates +
  `vm_vararg_tramp_present`].
  Budget/strict-skips tests need `--obf-report --obf-report-out <dir>`;
  under heavy parallel load some VM tests can hit the runner's timeout
  sentinel (-999) and pass on a serial rerun.
- Ad-hoc end-to-end checks: annotation-driven `OBF_MAX` (VM+mba+bcf+
  flattening+strenc+adec+shield), `fmerge(group=...)` merging, strenc
  encryption of non-escaping strings, and every compat-named pass produce
  output-identical binaries.