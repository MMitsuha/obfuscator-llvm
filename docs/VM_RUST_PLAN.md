# VM Rust Enablement Plan — emitter/normalizer extension

Status: IMPLEMENTED (2026-12-08), AUDITED (2026-12-09), DEFECT (4) ROOT-CAUSED
AND FIXED (2026-12-09) — Phase 0 tiers, Phase 1 aggregate scalarisation, 2.1
rustc-arg passthrough and 3.1/3.2 verification landed; §8 is the implementation
record and its measured acceptance, §8.5 is an independent re-measurement that
found and fixed three defects (an indirect-call crash that broke the safe-skip
contract, four leftover bisect gates one of which unconditionally disabled
Tier I2, and an `sret`/`byval` ABI miscompilation on every virtualised call)
and gated a fourth (the aggregate machinery miscompiles hashbrown). **§8.6
root-causes defect (4) — two safe-skip-contract violations around the
aggregate-return swap and mid-normalisation bails — and fixes both; the
`aggregates` knob is no longer a correctness requirement.** §8.5 is
authoritative where it disagrees with §8. Original proposal text follows.
Goal: make the
`vm` pass produce real
virtualisation on Rust-fronted IR, closing the gaps measured against
`examples/cargo-demo` and a purpose-built probe. Design reference:
[amice](https://github.com/fuqiuluo/amice) `vm_virtualize` (Apache-2.0),
whose lowering rules and register model solve exactly the failure classes
our VM rejects — while sharing our EH limitation (see §2).

Non-goals (deliberately not ported from amice):

- The profile/DSL framework (amice generates its runtime from `.vm`
  profiles; our ISA is fixed and carries hardening layers amice lacks —
  AES-128-CTR bytecode, anti-debug, handler polymorphism/decoys, nested VM).
- Wide/vector register banks (`q0..q64`). amice ships `q.lowering =
  disabled` too; vector loads only appear in std internals (memchr/TwoWay)
  and stay safe-skipped.
- Replacing `VMPass` wholesale. Everything below extends the existing
  safe-skip contract: a function is either fully normalised+virtualised or
  left native with a recorded reason (`VMImpl::run` returns false →
  `VMPass.cpp:193-203`).

## 1. Measured baseline (2026-12-08, LLVM 23.1 Homebrew, rustc 1.100)

Probe A — `mix`/`checksum`/`validate_flag`/`entry` + iterator glue
(12 functions, -O0 and -O3 `-C panic=abort`):

| input | our `vm` | amice `VmVirtualize` |
|---|---|---|
| -O0 (unwind) | 2 virtualised (mix 62B + one trivial); 3 skip `EH/invoke`; 7 fail | 4 virtualised (rotate_left/right, `Iter::new`, `Iter::next` — aggregate-heavy); 8 skip (3 EH + 5 "non-call address uses") |
| -O3 + panic=abort | 1 virtualised (entry, 7B); 2 fail (`[2 x i64]` array value, `llvm.ctpop.i32`) | **3/3 virtualised**; wrapper→dispatcher; output byte-identical through our llc→ar→rustc link chain |

Probe B — cargo-demo through `cargo-obf-wrapper`:

| build | outcome |
|---|---|
| release + `LLVM_OBF_CARGO_PASSES=vm` | 0 virtualised; `__cargo_obf_main` skipped `EH/invoke` (30 invokes); 7 fail (4× `llvm.experimental.noalias.scope.*`, 2× `zeroext i1` tail calls, 1× `icmp eq ptr`) |
| debug + vm | 40 virtualised but nearly all 5-byte drop-glue shells; 11 skip `EH/invoke`; 48 fail — 27× unsupported *value* (`insertvalue {ptr,ptr}/{ptr,i64}/{i64,ptr}`, struct-return calls `@alloc_impl`/`@bytes`/`@memchr`, vector loads), 16× unsupported *instruction* (5× `llvm.memcpy`, 2× `llvm.ctpop`, `llvm.fshl/fshr`, `zeroext i1` calls, `icmp eq ptr`) |
| release + panic=abort + vm (manual) | main fails on `call { i64, i64 } @memchr_aligned`; amice virtualises it |

Failure taxonomy → plan items:

| # | failure class | site | fix |
|---|---|---|---|
| F1 | `invoke`/`landingpad` → eligibility skip | `VMPass_Impl.h:79` | §4 (Phase 2) |
| F2 | `insertvalue`/`extractvalue`, aggregate values | emitter fallthrough | §3 (Phase 1) |
| F3 | struct-return calls (`{i64,i64}`, `{ptr,ptr}`, `{ptr,i64}`, `{i64,ptr}`, `[2 x i64]` params) | `VMPass_Emitter.cpp:255-261` | §3 (Phase 1) |
| F4 | `llvm.memcpy` size > 8 const | Tier B limit `VMPass_Impl.cpp:86-110` | §2 (Phase 0) |
| F5 | `llvm.fshl`/`fshr` (rotate) | intrinsic reject `VMPass_Emitter.cpp:231` | §2 |
| F6 | `llvm.ctpop`/`ctlz`/`cttz` | idem | §2 |
| F7 | `llvm.*.with.overflow` (`{T,i1}` return) | idem + F3 | §2 (add/sub), §3 (mul) |
| F8 | `icmp <pred> ptr` | `VMPass_Emitter.cpp:96-103` (i32/i64 only) | §2 |
| F9 | `zeroext i1` returns / i1 sinks | call-return types `:255-261` | §2 |
| F10 | `llvm.experimental.noalias.scope.*` | Tier A list `VMPass_Impl.cpp:74-79` | §2 |
| F11 | register-file pressure (250-slot caps, `VMPass_Emitter.h:241-289`) | aggregate binding adds preg slots | §3 note, amice frame-spill as follow-up |
| F12 | vector loads | — | accepted limitation (safe-skip) |

## 2. Phase 0 — scalarisation & intrinsic normalizer tiers (~1-2k LOC C++, 1-2 weeks)

All items land in the existing normaliser block inside `VMImpl::run()`
(`VMPass_Impl.cpp:47+`, runs before PHI demotion consumers and before
`BytecodeEmitter` slot assignment) plus small emitter desugarings. Each
rewrites IR into shapes the *existing* ISA already encodes — no new
opcodes, no verifier/handler changes.

- **0.1 Tier A extension (F10).** Strip `noalias.scope.decl`,
  `noalias.scope.check*`, `invariant.start`… careful: `invariant.*` and
  `launder.invariant.group` carry semantics — strip only the pure-metadata
  `noalias.scope.*` pair; leave invariant family unsupported (skip).
- **0.2 Tier B extension (F4).** Constant-size memcpy/memmove: raise from
  {1,2,4,8} to any power-of-two ≤ 64 via multiple typed load+store pairs;
  non-constant size or > 64: rewrite to a call of an emitted helper
  `@__obf_vm_memcpy(ptr,ptr,i64)` that wraps the intrinsic (helper joins
  the module once, like `aes_stub` linking). memset: same helper route.
- **0.3 Rotate tier (F5).** `llvm.fshl/fshr.i32/i64(a,b,c)` →
  `or(shl(a,b), lshr(a, and(sub(0,b), width-1)))` — the `(-b)&(width-1)`
  form is b=0-safe and uses only existing binops. (amice lowers these to
  dedicated VM instructions; scalar expansion keeps our ISA frozen.)
- **0.4 Popcount tier (F6).** Whitelist `ctpop/ctlz/cttz` (+`_nonzero`
  variants) in the Call branch of `isize()` (`VMPass_Emitter.cpp:226-261`):
  allow these intrinsic IDs through to `OP_CALL_*` (the callee table already
  holds arbitrary `Function*`; the handler emits the call as-is). Fallback
  if attribute mismatches bite: emitted helper functions per width.
- **0.5 Overflow add/sub tier (F7 partial).**
  `%r = call {T,i1} @llvm.{s,u}{add,sub}.with.overflow(a,b)` →
  `%sum = {add,sub} a,b` (wrapping) + scalar flag:
  uadd: `icmp ult sum,a`; usub: `icmp ult a,b`;
  sadd/ssub: sign-agreement chain (`(a>=0)==(b>=0) && (sum>=0)!=(a>=0)`
  etc.); then `replaceAllUsesWith` on the two `extractvalue` projections.
  `*.mul.with.overflow` stays for the Phase 1 trampoline path (its `{T,i1}`
  return is an aggregate — F3 machinery).
- **0.6 Pointer-icmp desugaring (F8).** In the emitter's ICmp case: when
  operands are `ptr`, rewrite to `ptrtoint …i64` + `OP_ICMP64` (both exist;
  result lands in the i32 vreg file as today). Semantics-preserving for all
  predicates.
- **0.7 i1 scalarisation (F9).** Normalise every i1-valued SSA result to an
  i32 vreg slot (0/1), inserting `trunc i32→i1` at i1-typed sinks:
  `br` conditions, call args expecting i1, `store i1`, and `ret i1`
  (wrapper return path — `VMPass_Wrapper.cpp` return marshalling).
  Audit existing i1 paths first: select/icmp conditions already flow
  through `vr()` as ≤32-bit ints (`VMPass_Emitter.cpp:125-136, 741`), and
  `CK_ZEXT1/CK_TRUNC1` exist for casts — the gap is call returns, stores,
  and `ret i1`. amice materialises i1 into x-registers the same way
  (`lowering.vm:606` "%vo = vreg i1").

Acceptance (Phase 0): probe A -O3+abort ≥ 2/3 (entry+validate_flag;
checksum still blocked by F3 aggregate param → Phase 1); probe B release
fails drop from 7 to ≤ 3 (noalias+icmp-ptr+i1 cleared); all cleared cases
pass `-obf-verify` and `--o2-gate`.

## 3. Phase 1 — aggregate scalarisation (~3-5k LOC, 3-4 weeks)

Value representation reuses the PHI-demotion machinery: an aggregate SSA
value becomes an entry-block `alloca` of its type plus one **preg slot**
pointing at it (`PhiAllocaDesc`, `VMPass_Emitter.h:72-79`;
`DemotePHIToStack`, `Utils.cpp:329`). Leaf types restricted to
{i1..i64, ptr, float, double}; nested aggregates recursed to leaves.

- **1.1 New opcode `OP_GEPB`** (byte-offset GEP: `dstp = basep + off:i64`,
  9 bytes: opc+dst+base+8 imm… or reuse `OP_GEP` with `elemsz` semantics
  extended — decision: dedicated opcode keeps the verifier table honest).
  Handler: `getelementptr i8, ptr %base, i64 %off`. Register in
  `VMPass_ISA.h` before `OP_COUNT`, size entry in `VMPass_Verifier.cpp`
  (switch at :141+), emission in `VMPass_Emitter.cpp` isize/emit.
- **1.2 insertvalue/extractvalue normalisation (F2).** For each aggregate
  value: leaf offsets precomputed at compile time (DataLayout known).
  `extractvalue %agg, path` → `OP_GEPB` + `OP_LOAD{8,16,32,64,PTR,F,F32}`
  into the matching bank slot. `insertvalue` → if the source aggregate has
  no other live users, update leaves in place; else copy leaves to a fresh
  alloca first (SSA safety). Constant aggregates → `PtrLoads`-style
  materialisation lists (`VMPass_Emitter.h:82-85`).
- **1.3 Aggregate-return calls → sret trampolines (F3, F7-mul).** For a
  call site `%agg = call {T} @f(args)` where `f` is native (not
  virtualised): emit once per module `@f.__vm_tramp(ptr sret, args...)`
  that calls `f` and leaf-stores the result (plain IR, not bytecode —
  insertvalue/extractvalue allowed there). Rewrite the call site to
  `OP_CALL_VOID` with the out-alloca preg as first arg (argtypes already
  encode `CAT_PREG`, `VM.md` call encoding). Immediate-extract pattern
  (`%agg` used only via extractvalue) skips the intermediate: trampoline
  writes leaves straight into their target slots. This is amice's
  "native thunk" model (`vm_virtualize/mod.rs:623, 932`).
- **1.4 Aggregate parameters (F3, `[2 x i64]` case).** Wrapper argument
  pre-load (`VMPass_Wrapper.cpp:202+`): aggregate-typed params get an
  entry alloca + `store` of the incoming value; a preg slot is handed to
  the engine like PHI allocas today. Bytecode reads leaves via 1.2.
- **1.5 Aggregate returns of the virtualised function itself.** Keep
  safe-skipping in Phase 1 (exported signatures cannot change); record an
  explicit skip reason `aggregate-return` instead of the current generic
  unsupported-ret failure (`VMPass_Emitter.cpp:281-289`). Phase 2 option:
  internal-only sret rewrite + ret0..retN mapping (amice's ABI model).
- **1.6 Slot budget note (F11).** Aggregate binding costs one preg slot
  per aggregate value (not per leaf) — pressure stays low; the 250-slot
  caps (`VMPass_Emitter.h:241-289`) remain the backstop with safe-skip.
  amice's block-local frame spill (VMPDesign: "按 8 字节槽溢出到入口处分配
  的 VM 帧") is a follow-up if large functions start overflowing.

Acceptance (Phase 1): probe A -O0: all 9 non-EH functions virtualised
(amice baseline: 4); probe A -O3+abort: 3/3; probe B debug: `checksum`,
`validate`, main-body functions virtualised (currently 0 of 3 interesting);
cargo-demo output parity via `verify.sh`.

## 4. Phase 2 — the EH wall (F1)

amice hits the same wall — `translator.rs:19484-19493` rejects
invoke/landingpad/catchswitch/cleanuppad ("safe-skip"). Porting its VM
would not have fixed Rust; the wall is architectural (the bytecode ISA has
no unwind edges). Two tracks:

- **2.1 Tooling (days, do first — unblocks acceptance of Phases 0/1 on
  realistic release builds).** `-C panic=abort` removes every invoke
  (measured: 30 → 0 on cargo-demo main). Add rustc-arg passthrough:
  `LLVM_OBF_CARGO_RUSTC_OPTS` in `scripts/cargo-obf-wrapper` (appended to
  the lib-emit rustc invocation) and `-R/--rustc-opt` in
  `scripts/rust-obf.sh`. Document the semantic change (panics abort;
  no unwinding through Rust frames) in README + USER.md.
- **2.2 EH-region virtualisation (optional, research-grade).** Split
  functions at EH boundaries; virtualise contiguous non-EH regions as
  separate bytecode entries; keep invoke/landingpad regions native,
  rerouting normal edges through trampolines — the technique our own
  flattening pass already uses (`EHUtils`, README "flattening and
  unwinding paths"). Decide after 2.1 ships; likely deferred.

## 5. Phase 3 — verification (interleaved with Phases 0-2)

- **3.1** `tests/cases/vm.py` + `tests/gates/vm.py`: Rust-shape cases —
  aggregate param/return, insertvalue chains, sret trampoline calls,
  fshl/fshr, ctpop, with.overflow add/sub/mul, ptr icmp, i1 ret/store/arg,
  noalias.scope strip; each run through the rustc round trip at -O0 and
  -O3+abort, output-parity checked.
- **3.2** `scripts/verify.sh`: add `vm` (and `mba`) rows to the Rust
  matrix (`verify.sh:210-214` currently covers only the four classic
  passes — the gap that let this go unnoticed).
- **3.3** Keep `-obf-verify` on for all new cases; `--o2-gate` for the
  wrapper-survival property; `scripts/run-xollvm-tests.sh` green.
- **3.4** Re-run the two probe corpora from §1 as the acceptance gate;
  record before/after virtualisation counts in the PR description.

## 6. Attribution & license

amice is Apache-2.0; this tree is Apache-2.0 with LLVM Exceptions
(`LICENSES/LICENSE-XOLLVM.TXT`) — compatible. The plan borrows *design ideas*
(aggregate→leaf-slot binding, dual-result overflow lowering, native
thunks, safe-skip contract, frame spill), not code; note the reference in
`docs/XOLLVM-MERGE.md`-style deviation records when the work lands.

## 7. Order of work

| step | item | unlocks |
|---|---|---|
| 1 | 2.1 rustc-arg passthrough | realistic release-build acceptance for everything below |
| 2 | 0.1-0.7 Phase 0 tiers | F4-F10 (13 of 16 measured failure instances on probe B debug) |
| 3 | 1.1-1.4 Phase 1 aggregates | F2/F3/F7-mul — the -O0 wall |
| 4 | 3.1-3.4 verification | regression net |
| 5 | 1.5/1.6, 2.2, spill | optional follow-ups |
## 8. Implementation record & deviations (2026-12-08)

Everything below landed in one working session on top of the proposal. The
safe-skip contract is preserved throughout: a function is either fully
normalised + virtualised or left native with a recorded reason.

### 8.1 What landed, per plan item

| plan item | status | where |
|---|---|---|
| 0.1 Tier A noalias.scope.decl | done | `VMPass_Impl.cpp` intrinsic switch (invariant family left unsupported, as planned) |
| 0.2 Tier B memcpy/memmove/memset | done + extended | constant sizes 1/2/4/8 single typed op; ≤64 greedy 8/4/2/1 chunks (memcpy only — memmove keeps overlap safety); memset any constant size; the rest rides Tier F |
| 0.3 Tier E fshl/fshr | done | b=0-safe `(-c)&(W-1)` mask identity; sub-32 widths widen to i32 keeping the original-width mask |
| 0.4 ctpop/ctlz/cttz | done via the plan's fallback | Tier F module-cached wrappers (`__obf_vm_wrap_llvm.*`) — intrinsic addresses are illegal in the callee table, so the whitelist route was impossible; immarg constants (ctlz/cttz isZero) are encoded in the wrapper name and pinned in its body |
| 0.5 with.overflow add/sub | done | Tier G: wrapping op + scalar flag combines (no i1 binops), extractvalue projections rewired; mul stays on the Phase-1 trampoline path as planned |
| 0.6 ptr-icmp | done | Tier H: `ptrtoint …i64` + `OP_ICMP64` desugaring (CastInst::Create to avoid ConstantExpr operands) |
| 0.7 i1 | done (scoped) | i1 and/or/xor ride the i32 vreg file; narrow call returns (zeroext i1/i8/i16) via exact-width case type + zext (+ `&1` canonicalisation for i1); `ret i1` via RK2_I32 trunc; narrow casts zext i1→i8/i16, trunc i8/i16→i1/i8, narrow icmp. **i1 load/store deliberately stay unsupported** — they only arise from demoted `phi i1` short-circuit patterns, and virtualising those puts interpreter cost inside adversarial loops (documented in `VMPass_Emitter.cpp`) |
| 1.1 OP_GEPB | **deviation** | no new opcode: `VMPass_AggNorm.cpp` Phase A constant-folds struct-pointee GEPs into single-index `GEP(i8, base, byteoff)`, which rides existing `OP_GEP` (elemsz=1). This also retires the emitter's `[0,k]` padded-struct offset hazard. The one ISA addition is `OP_INTTOPTR64` (0x38) for rustc fat-pointer rebuilds |
| 1.2 insertvalue/extractvalue | done | leaf-offset GEP + scalar load/store per `isSupportedAggType` ({i1,i8,i16,i32,i64,ptr,f32,f64} leaves, recursed); i1 leaves ride i8 + zext/trunc; constant aggregates → private globals (undef/poison concretised to **zero** bytes for determinism — an undef-init global holds unspecified contents); Phase C2 sweeps dead pure aggregates (readnone calls erased, side-effecting ones trampoline-rewritten) instead of failing the function |
| 1.3 sret trampolines | done | `getOrBuildAggTrampoline` — module-cached `__obf_vm_tramp_<callee>(ptr out, args…)`, call site → `OP_CALL_VOID` + out-alloca preg |
| 1.4 aggregate params | done | `AggArgDesc` + wrapper preload — **fixed this session**: the preload loop had been added to `buildVMEntry()`, which has no callers (dead local-engine path); it now also runs in the live `buildWrapper()` path, and `E.run()` no longer clears the descriptor vector before the wrapper reads it |
| 1.5 aggregate returns | done beyond plan | shared-engine mode: `OP_RET_VOID` + `AggRetPregSlot` wrapper load-back (exported signature preserved). perFnEngine mode still safe-skips (OP_RET_VOID bakes against the founding function's return type) |
| multi-value-return rejection | done | `consolidateReturnBlocks()` merges every value-ret into one synthetic block + PHI **before** demotion, so `computeReturnInfo`'s single-slot model is correct; the wholesale `multi-value-return` skip is gone |
| F10 noalias / F8 ptr-icmp / F9 i1 | done | see 0.1/0.6/0.7 |
| F11 register pressure | done (**deviation**, see 8.2) | liveness-based slot recycling in the emitter |
| 2.1 rustc-arg passthrough | done | `LLVM_OBF_CARGO_RUSTC_OPTS` in `scripts/cargo-obf-wrapper`, `-R/--rustc-opt` in `scripts/rust-obf.sh` |
| 3.1 suite cases | done | `rt_vm_v7_aggr` / `rt_vm_v7_bools` / `rt_vm_v7_pressure` (+ gates `vm_agg_tramp_present`, `vm_wrap_intrinsic_present`) |
| 3.2 verify.sh rows | done | `vm` + `mba` rows in the Rust matrix; lib IR now emitted with `-C panic=abort` so `classify()` carries no invoke edges and the vm row virtualises for real |
| 3.3 suite green | done | the 7 pre-existing darwin failures fixed: `vm_bindadeb_ctor_present` is now target-triple aware (the detection API chain is Windows-only), and `rt_vm_v7_call_vararg` asserts the safe-skip contract via the new inverse gate `vm_not_virtualised` instead of demanding a dispatch block the vararg guard intentionally prevents |
| 2.2 EH-region virtualisation | not started | research-grade, deferred by the plan itself |

Beyond-plan additions the measured corpus demanded: Tier E2 umax/umin
(Vec capacity caps), Tier I `llvm.{s,u}cmp` three-way compares (new in LLVM
23; rustc Ord lowering), Tier I2 non-i32 switch → equality-chain desugaring
(TwoWaySearcher/StrSearcher glue), i8/i16 and/or/xor + narrow icmp on the
i32 bank (canonicalisation argument in `VMPass_Emitter.cpp`).

### 8.2 F11 deviation: liveness recycling instead of frame spill

The plan's §1.6 deferred "amice's block-local frame spill" as a follow-up.
Implemented instead: **liveness-based slot recycling**, overflow-only.

- Rationale: the 250-slot cap bound the TOTAL value count per bank, while
  what matters is simultaneous liveness. A spill tier cannot be expressed
  in the frozen u8-slot ISA without reload codegen that re-enters the very
  pressure it relieves (spilled uses need scratch slots); recycling needs
  no ISA/handler/verifier/wrapper change at all.
- Mechanism (`VMPass_Emitter.{h,cpp}`, `initLiveBlocks`/`computeLiveMasks`/
  `findRecyclableSlot`): block-granularity KILL-corrected liveness fixpoint
  gives every pool value a live-block mask; single-block-local values get an
  in-block instruction-interval envelope. When a bank hits 250, the allocator
  reuses a slot whose holder records are disjoint from the candidate.
  Constants (entry-preload windows) and aggregate-return representations
  (wrapper reads the slot after the engine returns) are pinned exclusive.
- Invariant: recycling triggers ONLY at the cap, so every function that fits
  today gets byte-identical slot assignment — the hardening layers (reg-enc
  keys, rolling keys, index masks, verifier) observe no change. The 140-test
  differential suite confirmed it (133/140 → 143/143 after the §8.3 gate
  fixes, same pre-existing-failure set before the fixes).
- Backstop: true saturation (>250 simultaneously live values in one bank)
  still safe-skips with the recorded reason. amice-style frame spill remains
  an option if that ever shows up in practice.

### 8.3 Measured acceptance (post-implementation build)

The table below is the implementation session's own record. Its probe corpora
were built ad hoc and the harness it cites (`harness.sh`) was never committed,
so none of it was reproducible from the tree. `scripts/vm-probe.sh` (added
2026-12-09, §8.5) now reproduces both probes from scratch, and Probe A carries
a full rustc round trip with output parity rather than counts alone. Re-measured
numbers are in §8.5; where they differ from this table, §8.5 is authoritative.

| probe | §1 baseline | final (implementation session) |
|---|---|---|
| A -O0 (unwind) | 2 virt / 3 skip / 7 fail | 9 virt / 3 skip (EH) / **0 fail** — all non-EH functions, parity OK |
| A -O3+abort | 1 virt / 2 fail | **3/3 virt**, parity OK (amice baseline matched) |
| B release+vm | 0 virt / 7 fail | **7 virt / 1 skip (EH main) / 0 fail**, output correct |
| B debug+vm | 40 virt / 48 fail | **128+ virt / 13 skip (EH) / ~12 fail**, all remaining fails std-internal SIMD (`core_simd` mask loads/insertelements — F12 accepted) or >32-case switches; `mix`/`checksum`/`validate` all virtualised (plan §3 acceptance) |
| F11 stress | chain (300 vals/1 block): skip | **virtualised via recycling, parity OK**; wide (260 simultaneous): safe-skip backstop holds |

### 8.4 Attribution

Per §6: amice (Apache-2.0) informed the DESIGN only — aggregate→leaf-slot
binding, native thunks for aggregate returns, the safe-skip contract, and the
register-pressure model behind §8.2. No amice code was ported; this tree
remains Apache-2.0 with LLVM Exceptions (`LICENSES/LICENSE-XOLLVM.TXT`).

### 8.5 Independent audit, 2026-12-09 — three defects fixed, one open

The §8 record was re-measured from a clean tree with a purpose-built probe
(`scripts/vm-probe.sh`, plus per-feature bisect probes). Three defects were
found and fixed; one remains open and is now gated.

**(1) The pass crashed instead of safe-skipping on indirect calls.**
`VMPass_Emitter.cpp`'s call case computed
`Fn = CI->getCalledFunction() ? … : CI->getCalledOperand()`, so a genuine
indirect call put a non-`Constant` `Value*` (a `LoadInst`, typically) into
`CalleeTab`. `buildCalleeGlobal()` then did `cast<Constant>(V)` on it — undefined
behaviour, and `opt` died with SIGSEGV inside `ConstantArray::get` instead of
leaving the function native. That violates the safe-skip contract the whole plan
is built on. Phase 1 exposed it: at HEAD the aggregate-return rejects
safe-skipped those functions before the call was ever emitted.
*Fix*: an `isa<Constant>(Fn)` guard recording
`indirect call (callee table holds Constants only)`. amice rejects the same
shape ("non-call address uses"), so this matches the reference design.

**(2) Four pieces of bisect scaffolding were left in the tree, one of them
disabling a shipped feature.** `VMPass_Impl.cpp` carried
`SWs.clear(); // BISECT-TMP: disable Tier I2` — an *unconditional* disable of
the non-i32 switch desugaring, so every `switch i64` still failed the function.
Three more env-var gates (`OBF_BISECT_NOI8LOGIC`, `OBF_BISECT_NORECYCLE`,
`OBF_BISECT_NOTIERI`) were inert by default but had no business shipping in a
pass whose output is meant to be reproducible from source alone. All four
removed. Effect on probe A -O0: 120 → 125 virtualised, 35 → 30 fail, and the
`switch i64` class cleared entirely. Note the differential suite stayed green
throughout — disabling a feature never fails a test that only checks the
disabled shape is absent, which is why §8.1's "Tier I2 done" was never
corroborated by the suite.

**(3) `sret`/`byval`/`inreg` parameters were silently dropped from every
virtualised call — a real ABI miscompilation.** The engine marshals calls
through a runtime-loaded callee pointer (the callee table, XOR-decoded under
`obf-idx`) using a uniform parameter list: `VMPass_Handlers.cpp`'s `buildCall2`
pushes `PtrTy` for every non-float parameter and builds
`CallFTy = FunctionType::get(CaseRTy, ATys, isVA)`, which carries **no
AttributeList** — attributes are not part of `FunctionType`. On AArch64 `sret`
is not cosmetic: it decides that the result-buffer pointer arrives in **x8**
rather than x0. Dropping it shifts every argument by one register, so the callee
writes its aggregate to whatever x8 happens to hold and reads its first parameter
from the caller's result pointer.

Measured, in isolation:

| shape | baseline | before fix |
|---|---|---|
| 16-byte struct return (x0/x1, no `sret`) | 15 | 15 — correct |
| 24-byte struct return (`ptr sret([24 x i8])`) | 20 | **20327069600** |
| `Option<(usize,u8)>` return, virtualised callee | 56 | **SIGBUS** in `__vm_engine` |
| `.enumerate()` loop (native `Enumerate::next`) | 28 | **SIGBUS** |
| `map().fold()` loop | 420 | **Rust UB assertion**: `ptr::offset_from_unsigned requires self >= origin` |
| same 24-byte payload via a plain out-pointer param | 20 | 20 — **correct** (control) |

The last row is what isolates the variable: identical payload, identical size,
only the `sret` attribute differs.

rustc emits the sret form constantly — any function returning an aggregate past
the register-return threshold — and so does clang at -O0 for structs larger than
16 bytes. The aggregate-call case in `VMPass_AggNorm.cpp` never sees those call
sites, because an sret call has no aggregate SSA value at all (result is `void`,
fields are read back through scalar `load`s), so they reached the emitter as
ordinary calls and miscompiled.

*Fix*: `VMImpl::trampolineCCAttrCalls()` + `getOrBuildFwdTrampoline()`. Each
call site whose callee carries `sret`/`byval`/`inreg`/`preallocated`/
`elementtype`/`swiftself` on any parameter is forwarded through a module-cached
`__obf_vm_cc_<callee>` trampoline whose own body calls the callee as a direct
`Function*`, where the backend reads the declaration's attributes. The
trampoline's parameter list is attribute-free by construction, which is exactly
what the engine can marshal. It runs **regardless of `Cfg.aggregates`**: it is
an ABI correctness fix, not part of aggregate scalarisation, and a function with
no aggregate SSA value miscompiles without it too.

The scan resolves the target through `ConstantExpr` chains as well as direct
`Function*` operands. That matters because `CallInst::getCalledFunction()`
returns null for a bitcast-wrapped callee, and the fix in (1) only requires
`isa<Constant>` — so a casted sret call would otherwise pass both checks and
reach the engine attribute-free. (A callee reached through a mutable global
function pointer remains unresolvable statically; such a function should be
checked against the report's skip reasons if it misbehaves.)

*Why the suite never caught it*: `tests/programs/vm/aggr.c.tmpl` uses a 16-byte
`Pair` — returned in x0/x1 with no `sret` attribute. Every aggregate test in the
tree was therefore on the wrong side of the ABI threshold.
*New regression net*: `rt_vm_v7_aggcc` + gate `vm_cc_tramp_present`
(`tests/programs/vm/aggcc.c.tmpl`) — 24- and 32-byte structs, mixed
int/float leaves, and an out-parameter control that must agree with the sret
path. Verified to fail without the fix and pass with it.

**(4) RESOLVED in §8.6 — the aggregate machinery miscompiles hashbrown.** A probe doing
`HashMap::insert` on a freshly-built map panics with hashbrown's
`Hash table capacity overflow` (`raw.rs:36`, reached through a trampoline into
`Fallibility::capacity_overflow`) on the *first* insert; `HashMap::new()` and
the following `len()` are fine, so the growth computation in the virtualised
`RawTable::reserve` reads corrupted table state.

Attribution by gate matrix (each gate toggled independently):

| configuration | probe result |
|---|---|
| `normalizeAggregates()` disabled entirely | **correct** (RESULT=18) |
| §1.5 aggregate return disabled | still panics |
| liveness slot recycling disabled | still panics |
| Tier I2 disabled | still panics |
| §1.3 aggregate-call trampolines disabled | still fails (hangs at first insert) |

So the defect is in §1.2 (insertvalue/extractvalue leaf binding) or §1.4
(aggregate-argument pre-load) — **not root-caused**. It is *not* a regression
from (3): with the sret fix disabled the same probe crashed instead (SIGBUS), so
(3) improved it without causing it. The §8 acceptance never covered it because
neither probe corpus uses `HashMap` — cargo-demo is string/arith only, and the
12-function Probe A has no map.

*Safety valve added*: a new `aggregates` knob on the vm pass config (default
`true`, i.e. behaviour unchanged). `aggregates=0` restores the pre-Phase-1
contract — aggregate SSA values are left for the emitter to reject, so the
function safe-skips and stays native with a recorded reason. Verified: aggregate
trampolines 3 → 0 on the same module. This trades virtualisation coverage for
correctness on aggregate-heavy Rust until (4) is root-caused; **recommend
evaluating it as the default for release builds**, since a silent miscompilation
is worse than no virtualisation.

The knob is reachable globally through `-obf-all` (rustc emits no `annotate()`
metadata, so per-function annotations are not an option on the Rust path):

```sh
opt -passes=obfuscation -obf-all="vm(aggregates=0)" prog.ll -o prog_obf.ll
LLVM_OBF_CARGO_OPTS="-obf-all=vm(aggregates=0)" cargo build --release
```

It does **not** disable the (3) ABI trampolines — those are a correctness fix
and run independently, so a function with no aggregate SSA value still gets its
sret calls marshalled correctly.

**Validated end to end on probe A** (-O0 panic=abort, full rustc round trip):

| `-obf-all` spec | binary |
|---|---|
| `vm(aggregates=1)` (default) | rc=134 — hashbrown panic |
| `vm(aggregates=0)` | **rc=0, `probe_a=5905973681`** — matches the reference exactly |

So the valve is a complete correctness restore for this defect, at the cost of
virtualising aggregate-touching functions.

**(5) Corrected premise about vectors (F12).** §1 dismissed vector loads as
appearing "only in std internals". Measured otherwise: on probe A -O3+abort all
three surviving functions fail on a vector load, and two of them (`entry`,
`byte_fold`) are the probe's own. `byte_fold` is loop-vectorised (`<16 x i64>`
phi/induction, `llvm.vector.reduce.add`); `entry` is SLP-vectorised (eight
independent i8 ops packed into `<8 x i8>`, then `bitcast` back to i64). Both need
vector register banks, which remains the plan's declared non-goal — but the
"std internals only" rationale does not hold, and at -O3 this is the dominant
blocker, not a tail case. The goal's fixed-vector item *is* satisfied for
aggregate **types**: `isSupportedAggType`, `flattenAggLeaves`, `aggFieldOffset`
and `foldGepOffset` all recurse into `FixedVectorType`. What stays unsupported
is vector **instructions** (`load`/`insertelement`/`shufflevector`/`bitcast` on
vector types).

**(6) Re-measured acceptance** (probe A, `scripts/vm-probe.sh`, final build —
reproduce with `./scripts/vm-probe.sh --probe-a`):

| config | virtualised | skip | fail | parity |
|---|---|---|---|---|
| -O0 unwind | 125 | 13 (EH) | 30 | **MISMATCH** — reference `probe_a=5905973681` (rc 0); obfuscated aborts with the hashbrown panic (rc 134) |
| -O0 panic=abort | 133 | 0 | 35 | **MISMATCH** — same defect (4) |
| -O3 panic=abort | 1 | 0 | 3 | **OK** — `probe_a=5905973681`, byte-identical |

Every one of the 30 -O0 failures is std-internal (hashbrown `RawTable`/
`RawIterRange`, `swap_nonoverlapping_chunks`, `core_simd`) plus 6 non-constant
struct-GEP indices: **zero user-function failures** — the virtualisation itself
covers the probe's own functions. Both -O0 parity mismatches are defect (4),
not a coverage gap; they are the reason the `aggregates` knob exists. At -O3
rustc inlines almost everything away (3 surviving functions, all blocked by
vector loads per (5)), so the one function that does virtualise produces correct
output.

The differential suite is green with all of the above: **231/231** overall and
**144/144** in the `vm` category
(`./scripts/run-xollvm-tests.sh --obf-report`; the 5 `rt_budget_*` cases need
that flag — they assert through the JSON report, which is only written when
reporting is on, and their "report dir missing" failure is a harness-invocation
artefact, not a pass defect). Note the suite's own aggregate case uses a
16-byte struct, so it neither exercises nor would have caught (3) or (4);
`rt_vm_v7_aggcc` closes the (3) half.

### 8.6 Defect (4) root-caused and fixed (2026-12-09)

§8.5(4) left the hashbrown miscompilation open, attributed to §1.2 or §1.4 by
its gate matrix. Re-investigation with a minimal Rust repro (`HashMap<u32,u32>`,
20 inserts, -O0 panic=abort, full rustc→opt→llc→rustc round trip; the same
`raw.rs:36` capacity-overflow panic) and per-stage env gates inside
`normalizeAggregates` showed the attribution was too coarse: the knob does not
locate the defect, it *hides* it — with `aggregates=0` every aggregate-touching
function safe-skips before emission, so the miscompile is never exercised. The
only gate that flipped the repro to correct output was skipping the AggRets
loop, which pointed past leaf-binding arithmetic entirely, at the boundary
between normalisation and the safe-skip contract.

**Root cause — two safe-skip-contract violations:**

1. **`ret undef` in skipped functions (the panic).** The AggRets loop swaps
   every aggregate `ret` operand to an undef placeholder (the representation
   preg slot carries the value to the wrapper — §1.5) *before* emission runs.
   When the function then fails emission — hashbrown's `capacity_to_buckets`,
   `find_insert_index_in_group`, `find_or_find_insert_index_inner` and
   `reserve_rehash` all fail on F12 vector loads — it safe-skips and its body
   runs natively **returning undef**. Measured in the repro IR: 5 functions
   left with `ret {T} undef`. The virtualised callers read the garbage bucket
   counts through their Case-3 trampolines, the growth computation overflowed,
   and the first insert panicked. A skipped function must be left *semantically
   intact*; the swap made it semantically broken.

2. **Orphaned trampolines on mid-normalisation bail (double execution).**
   Case 3 inserts the sret-trampoline call and queues the original call for
   erasure — but erasure only happens in Phase C, at the end. Any `failAgg`
   bail mid-Phase-B (unsupported leaf type — e.g. a struct with a `u128` leaf;
   indirect/vararg aggregate-return call; unsupported value kind; out-of-range
   path) left BOTH the trampoline and the original call in the body, so the
   safe-skipped function executed the callee twice. Side-effect-corrupting:
   observed as the gate-matrix hangs (NO_EV/NO_C3 rows: corrupted growth
   accounting → infinite loop) and reachable in shipped code for any function
   that bails after a trampoline insertion.

**Fix (VMPass_AggNorm.cpp, VMPass_Impl.{h,cpp}):**

- **`AggRetSwaps` journal + `rollbackAggRets()`.** Every aggregate-return swap
   is recorded as `(ReturnInst*, Repr, Type*)`. `VMImpl::run` calls
   `rollbackAggRets()` on every failure return after normalisation —
   normalisation bail, `E.run` failure, the perFnEngine aggregate-return
   refusal, and bytecode-verify failure. The rollback restores each swapped
   return with `load <RT>, ptr <Repr>`: the leaf copies that fill the
   representation are part of the body and execute natively too, so the load
   IS the original value (padding stays as the copies left it — aggregate
   padding is never observed, the same contract `flattenAggLeaves` documents).
- **`checkAggReprs()` pre-validation.** Before any rewrite touches the IR, the
   full request closure (Phase B's roots: scalar extractvalues, aggregate store
   values, aggregate returns) is validated by mirroring every
   `getOrCreateAggRepr` failure path, so a function that cannot be normalised
   fails while its body is still byte-identical. Plus a user-graph escape check
   (`usersRewriteSafe`) for every trampolined aggregate call: all users must be
   contexts Phase B rewrites and erases (scalar EV / aggregate store /
   aggregate return) or themselves requested representations. An escaping user
   (a call argument, an unrequested aggregate EV/IV) would keep the original
   call alive past Phase C → double execution → rejected here instead. Such
   functions fail emission anyway (the escaping context rejects the aggregate
   operand), so the check costs zero virtualisation coverage — it only makes
   the skip clean.
- **Case 2 (aggregate load) representations materialise.** The loaded bits are
   copied into a fresh entry alloca at the load's position instead of the
   representation being the identity with the pointer operand. Identity was
   unsound on its own: an SSA value must keep the bits it had when the load
   executed, but rustc -O0 gives every local an alloca, so
   `let v = slot; slot = new; v.x` read the NEW bits through the identity repr
   (minimal repro: `load %P` / overwrite / `extractvalue` returned 30 instead
   of 3 — a second, independent miscompile in the same machinery). Volatile /
   atomic aggregate loads now safe-skip the function (Phase C would erase the
   load's side effect).
- All BISECT-TMP scaffolding (per-stage env gates, per-function skip gate) was
   removed after root-causing.

**Re-measurement (same minimal repro + `scripts/vm-probe.sh` + `scripts/verify.sh`):**

| check | §8.5(6) | after fix |
|---|---|---|
| minimal HashMap repro (-O0 panic=abort) | rc=134 panic | **rc=0, `hb=1489` = reference** |
| Probe A -O0 unwind parity | MISMATCH (rc 134) | **OK** (`probe_a=5905973681`) |
| Probe A -O0 panic=abort parity | MISMATCH (rc 134) | **OK** |
| Probe A -O3+abort parity | OK | OK |
| virtualisation coverage (repro) | 108 virt / 36 fail | 108 virt / 36 fail — unchanged |
| `ret {T} undef` in output IR | 5 functions | **0** |
| Probe B release (cargo-demo) | 7 virt / 1 skip / 0 fail (§8.3) | **8 virt / 1 skip / 0 fail** |
| Probe B debug | 128+ virt / 13 skip / ~12 fail (§8.3) | **141 virt / 13 skip / 10 fail** — remaining fails are F12 vector instructions and non-constant struct GEPs (accepted categories) |
| Probe B release+abort | — | 6 virt / 0 skip / 1 fail (vector store, F12) |
| `verify.sh` Rust matrix, `vm` row | — | **PASS** — `rust_acc=2931359` = reference; 15/15 overall |
| differential suite | 231/231 (§8.5) | **233/233** (the two new cases included; `rt_vm_v7_aggret` 33→140 IR lines, `rt_vm_v7_aggesc` 27→27 — the clean skip adds none) |
| `aggregates=0` knob (re-verified post-fix) | correct escape hatch | still correct: 85 virt / 59 clean skips, 0 trampolines, `hb=1489` — no longer a *requirement* |

The `aggregates` knob is no longer a correctness requirement — §8.5's
"recommend evaluating it as the default for release builds" is superseded:
default ON is now correct on every measured corpus. The knob remains as an
A/B switch and conservative escape hatch.

**New regression nets** (`rt_vm_v7_aggret`, `rt_vm_v7_aggesc`; both carry the
differential-output correctness gate):

- `aggret` — aggregate-return rollback: a safe-skipped helper (vector load +
  `[2 x i64]` aggregate return) must hand real values to the virtualised
  caller's Case-3 trampoline. Gate `vm_agg_tramp_present` proves the trampoline
  path fired; pre-fix the helper returned undef and the output diverged.
- `aggesc` — clean-skip contract: an indirect aggregate-return call bails the
  pre-validation, and the direct call's side-effect counter must not double.
  New gate `vm_agg_tramp_absent` proves no trampoline survived a half-run
  rewrite; pre-fix the body executed `bump` twice and both the counter and the
  gate diverged.

**Latent finding (fixed in §8.7(A)).** While
root-causing (4), the module-wide shared FTy registry was found to store its
indices as `uint8_t` (`VMImpl::buildCalleeGlobal`: `(uint8_t)SS->SharedFTys.size()`
into `SmallVector<uint8_t> IdxBytes`, loaded as `I8Ty` by the engine's call
handler). A module whose virtualised functions register more than 255 distinct
call signatures wraps the index silently and mis-marshalls calls — the same
failure class as §8.5(3)'s dropped attributes, reachable only at scale (the
hashbrown repro registers 52; Probe A/B are far below). Fixing it means widening
`GVFTyIndices` to `[C x i16]` + the handler load (a few lines, no bytecode-ISA
change) plus a cap guard; deferred as a follow-up so this session's diff stays
focused on the measured defects.

### 8.7 Follow-up fixes, 2026-12-09 — the §8.6 latent finding and the variadic guard

Both items deferred at the end of §8.6 / carried as merge fixes landed in one
pass, validated by the 146-case `vm` category suite (all green) plus targeted
round trips.

**(A) FTy registry widened to u16 + cap guard.** `SS->FTyToIdx` is now
`DenseMap<FunctionType*, uint16_t>`, `GVFTyIndices` is `[C x i16]`, and the
engine's call handler loads `i16` (zext to i32 for the dispatch switch). A
module can register up to 65536 distinct call signatures per engine before the
index space is exhausted; `VMImpl::run()` projects the post-insertion registry
size right after emission — before `stripBody`, so an overflowing function
safe-skips with its body byte-identical — recording
`call-signature registry overflow (>65536 distinct FTys per engine)` instead
of wrapping silently. No bytecode-ISA change: the per-callee FTy index was
already carried out-of-band.

**(B) Variadic calls virtualised via forwarding trampolines — the old guard's
mis-marshalling root-caused.** The §8.5-era attribution ("the VM call handler
mis-marshals variadic call sites") was right about the symptom but the
mechanism is narrower and target-specific. The emitter registers every call
site with a *concrete* FunctionType holding all arguments as fixed params (so
the dispatch case builder can marshal vararg-typed arguments), and the
indirect call it emits therefore carries no vararg tail. On AArch64-Darwin the
va_arg convention makes the CALLER responsible for spilling vararg-typed
arguments at the call site — the callee's `va_start` points at the caller's sp
area. Verified in a minimal pure-C repro with no obfuscation involved: a
direct `bl _vadd` spills x1-x3 to the stack and returns 510; an all-fixed
indirect `blr` to the same callee returns stack garbage. Any
target-independent "fix the handler" would have had to reproduce the target's
vararg convention inside the engine; instead the fix follows the §8.5(3)
pattern one level deeper:

- `VMImpl::trampolineVarargCalls()` (VMPass_AggNorm.cpp; runs regardless of
  `Cfg.aggregates`, before normalisation) rewrites every DIRECT variadic call
  site to a module-cached `@__obf_vm_vtramp_<callee>[.N]` trampoline whose
  declared type is the call site's concrete shape with `isVarArg=false` (what
  the engine marshals) and whose body calls the callee as a direct
  `Function*` with the callee's declared VARIADIC type — bit-for-bit what a
  native caller of the same site emits, so the backend applies the target
  convention itself (stack spills on Darwin/AArch64, register save areas
  elsewhere, AL bookkeeping on x86-64). Fixed positions bind by type
  (verifier-checked at the original site); vararg positions carry the natural
  promoted types. The `.N` suffix disambiguates the several concrete shapes one
  callee can be called with; exact-`FunctionType` name lookup reuses across
  functions (the emitter's vararg-never-dedup rule no longer applies — the
  registered dispatch FTy is non-variadic, and per-shape trampolines keep the
  by-pointer dedup sound).
- Call sites with non-scalar arguments/result fail the function in
  pre-validation (clean safe-skip, zero rewrites — the `checkAggReprs`
  discipline); a variadic-type call with no resolvable callee (genuine
  indirect) is left for the emitter.
- The emitter's vararg guard is NARROWED to a backstop for exactly that
  residual shape (`variadic indirect call (no callee to trampoline)`); the
  "remove the guard once upstream fixes the handler" guidance in
  docs/XOLLVM-MERGE.md is superseded.
- `rt_vm_v7_call_vararg` flips back from the `vm_not_virtualised` inverse gate
  to the positive VM gate set + the new `vm_vararg_tramp_present` gate, and
  its template grows FP-vararg coverage (`vsumd`: double varargs marshalled
  through the freg file; the `(int)` conversion stays in the native callee, so
  no in-VM float range assumptions enter the differential comparison).
  Measured: the case virtualises (42 → 186 IR lines, 4.4×) with differential
  output matching on every harness input; the pre-fix build returned a
  constant garbage R= for all input pairs. The variadic callee itself
  (`vadd`/`vsumd`/`printf` shapes) still safe-skips on `llvm.va_start` —
  variadic *functions* remain out of scope; only variadic *call sites* are
  virtualised now.

### 8.8 Vector-instruction desugars (item 2 / F12), 2026-12-09

The F12 category ("vector instructions unsupported — rustc's loop and SLP
vectorisation at -O3 therefore blocks those functions") is closed for every
shape the data layout allows. The work started from the measurement that ALL
18 probe shapes safe-skipped with the emitter's `unsupported value:` reason —
not the desugars' own — which root-caused to a single API fact:

**LLVM 23's `Type::isAggregateType()` covers structs and arrays ONLY.** The
Phase-1 machinery was written against the older contract ("struct, array or
fixed-vector" — `isSupportedAggType`/`flattenAggLeaves`/`aggFieldOffset` all
carry explicit `FixedVectorType` branches), but every ROOT/binding gate keyed
on the raw API: `getOrCreateAggRepr`'s entry guard, Phase B's store/ret/EV
snapshots, Phase C2's sweep, `checkReprRecursive`, `usersRewriteSafe`, and the
emitter's argument/return dispatch. Vector SSA values therefore never bound
to representations, survived to Pass 1, and the emitter rejected the whole
function. Three more LLVM 23 API divergences surfaced while implementing:

1. **IV/EV reject vector operands** — `extractvalue <4 x i32> %v, 2` is
   invalid IR ("operand must be aggregate type"; `getIndexedType` returns
   null for vectors and trips `checkGEPType` in the EV constructor). The
   first iteration's insertelement→insertvalue replacement strategy asserts
   at runtime; the desugars bind lanes directly instead.
2. **`ShuffleVectorInst` carries TWO value operands** — the mask is a
   decoded internal `SmallVector<int>` (`getShuffleMask()`, undef lanes read
   `PoisonMaskElem == -1`), not operand 2. `getOperand(2)` is an assertion.
3. The binary-instruction base class is `BinaryOperator`, not `BinaryOp`.

**What landed** (VMPass_AggNorm.cpp + VMPass_Emitter.{h,cpp}):

- `isVecAggType(T)` = `T->isAggregateType() || isa<FixedVectorType>(T)`
  (VMPass_Emitter.h); all 16 raw-API gates widened (12 AggNorm + 4 emitter).
- `checkVectorDesugars()`: validates EVERY vector-related instruction
  function-wide BEFORE any rewrite (safe-skip contract): constant in-range
  lane indices, constant-decoded shuffle masks with in-range lanes, scalar
  non-nested leaf types, equal-size supported vector↔vector bitcasts, the
  nine vector-cast opcodes, select conditions i1 or matching-width `<N x i1>`.
- `desugarExtractElements()`: eager EE → `GEP(i8, lane-offset)` off the
  operand representation + scalar leaf load + RAUW + erase. Runs after
  `checkAggReprs()` (whose phase-1 EE branch pre-validates the operand), so
  the only rewrites it can trigger were validated byte-identically first.
- `getOrCreateAggRepr` case 5b (on-demand, memoised): insertelement (repr +
  leafCopy + lane store), shufflevector (per-lane copy; poison lanes
  zero-filled — the constant determinisation contract), bitcast (leafCopyAgg
  = byte-level reinterpretation), select (per-lane; vector conditions get
  their own leaf flattening — `<N x i1>` lanes are 1-byte), BinaryOperator
  (per-lane scalar op dispatch), CmpInst (operand and result leaf layouts
  flattened SEPARATELY — `<4 x i32>` operands vs `<4 x i1>` result have
  different strides; sharing one layout read wrong offsets and was caught
  by the differential driver), CastInst (zip source/destination leaf
  offsets; widths may differ).
- `checkReprRecursive` 5b + `usersRewriteSafe` extensions mirror the same
  kinds; an UNrequested vector user of a trampolined call is still rejected
  (the §8.6(2) double-execution shape).
- Case-3 / C2 aggregate-argument conversion: `getOrBuildAggTrampoline`
  declares aggregate parameters as `PtrTy` and loads them back in its body;
  call sites bind aggregate arguments through their representations. A
  vector- (or struct-) ARGUMENT to an aggregate-returning call virtualises
  instead of emitter-rejecting; `checkReprRecursive` case 3 recurses into
  aggregate arguments so the closure stays byte-identical on failure.
- **i1-lane vectors rejected wholesale** (`vectorHasI1Lanes`, in the
  `getOrCreateAggRepr` + `checkReprRecursive` entries): LLVM bit-packs i1
  lanes in vector types — `getTypeStoreSize(<4 x i1>)` is 1 byte (measured:
  native clang -O0 stores the mask `[0,0,0,1]` as the single byte `0x08`) —
  inconsistent with the per-lane byte leaf layout, so lane stores would write
  past the 1-byte object into adjacent stack slots. Struct/array i1 leaves
  stay supported (the data layout really gives each i1 field its own byte;
  `rt_vm_v7_bools`). Recorded reason:
  `vector of i1 lanes unsupported (bit-packed layout)`.

**Validation.**

- `tests/programs/vm/vec_ir_probe.ll` (committed): 18 hand-written shape
  functions + a step-printing differential driver `main`. Measured: 14
  virtualised with EVERY printed accumulator step matching the native build
  (loadstore, insert/extract, shuffle incl. cross-input lanes, poison-lane
  shuffle path, bitcast, int/fp arith, select, loop-carried vector phi,
  constant-vector ops, call-aggret + virtualised agg-return helper, varagg
  GEP, fcast mix-width cast chain); 5 clean skips with recorded reasons
  (non-constant insertelement index; i1-lane vectors ×3 + the driver main
  that folds one). Two driver-side bugs were caught this way and are worth
  recording as harness lore: a `getelementptr [16 x i32], ptr @g, i64 4`
  (single index on the ARRAY type = 4×64 bytes — out-of-bounds reads made
  the BASE build print garbage; the fix is `i64 0, i64 4`), and a C template
  whose `buf[8]` was shorter than `vloop(p, 3)`'s 12-int32 reads (same class
  of trap; both are commented in the artifacts).
- `rt_vm_v7_vecs` suite case (C `vector_size` extensions — clang -O0 emits
  add/shl/xor/and `<4 x i32>`, `__builtin_shufflevector`, convertvector
  round trips, vector loads/stores, a loop-carried vector phi and
  `<4 x i32>`-returning helpers): PASS, 70 → 1339 IR lines (19×), 8/8
  differential inputs; gates = VM_CORE + `vm_enc_ctor` + `vm_callees_global`
  + `vm_agg_tramp_present` + new `vm_vec_desugar_present`.
- The `vm` category suite (147 cases) re-run green after the change.

**Remaining vector gaps** (all clean safe-skips with recorded reasons):
i1-lane vectors at any depth; non-constant lane indices;
nested vector lanes; vector↔scalar bitcast/cast; scalable vectors; vector
`freeze`. (A "non-constant shuffle mask" is not a gap any more: LLVM 23
decodes every mask into the instruction's internal `ShuffleMask` array at
parse time, so out-of-range lanes are the only mask failure left.) Variadic
functions themselves still skip on `llvm.va_start` (§8.7(B) covers variadic
CALL SITES).

**Measured acceptance (2026-12-09, `scripts/vm-probe.sh`, all parities OK).**

| probe | §8.6 baseline | after item 2 |
|---|---|---|
| A -O0 unwind | 125 virt / 30 fail | **140 virt / 15 fail** — parity OK (`probe_a=5905973681`); the +15 are functions whose only blockers were vector instructions |
| A -O0 panic=abort | — | 149 virt / 19 fail — parity OK |
| A -O3 panic=abort | 1 virt / 3 fail | 1 virt / 3 fail — parity OK; the 3 fails are now *named*: 2× `vector-scalar bitcast (out of scope)` + 1 demoted-phi `<16 x i64>` load feeding an unbound context |
| B release | 8 virt / 1 skip / 0 fail | unchanged, 0 fail |
| B release+abort | 6 virt / 1 fail (vector store, F12) | 6 virt / **1 fail — now `add nsw i8`**: the vector-store blocker is gone; what surfaced is a *different* pre-existing emitter gap (narrow integer ARITHMETIC was never in the §8.1 0.7 narrow-logic scope) |
| B debug | 141 virt / 13 skip / 10 fail | 141 virt / 13 skip / 10 fail — the fail *composition* changed: no vector-instruction rejections remain; the 10 are 2× non-constant struct GEP, 1× vector-scalar bitcast, 1× i1-lane vector, 3× emitter-rejected `<N x i8>` loads whose consumers are unbound contexts, + the rest pre-existing std-internal categories |
| V vector-IR (new) | n/a | **14 virt / 5 clean skips / parity OK (16 accumulator steps)** |

Observation for a follow-up (not item 2 scope): Probe B release+abort's
remaining fail is `add nsw i8` — narrow integer arithmetic (add/sub/mul on
i8/i16) rides no bank today; §8.1 0.7 covered narrow LOGIC ops and compares
only. One emitter tier away from closing, if a corpus ever demands it.

### 8.9 Narrow arithmetic, vector↔scalar bitcasts, and two safe-skip holes, 2026-12-09

The §8.8 follow-up observation (`add nsw i8` in Probe B release+abort) and the
Probe A -O3 `vector-scalar bitcast (out of scope)` fails were the two exposed
gaps; closing them surfaced two more safe-skip-contract holes that had to be
fixed first or alongside. All four land together.

**(A) Narrow (i8/i16) add/sub/mul — `BS_ADD8`..`BS_MUL16`.** §8.1 0.7 covered
narrow LOGIC ops and compares on the i32 bank; arithmetic was never in scope
(shift amounts and carry/poison semantics would not survive i32-width
execution — shifts/div stay unsupported). add/sub/mul are different: every
producer of a narrow value canonicalises it into the i32 file (loads zext,
casts mask, call returns zext+mask, args zext), so an i32-width op is exact on
the low bits. Six new BinSubop kinds (13..18, `kNumBinSubop` 13→19, the L2P
permutation table adapts via its array size) mask the result back to
`0xFF`/`0xFFFF` inside the OP_BINOP handler and its nested-VM mirror
`__vm_h_binop` — `nsw`/`nuw` are dropped (an overflowed native add is poison
anyway; the VM wraps deterministically, matching Rust's semantics). The
emitter's `isize()`/`emit()` accept narrow add/sub/mul at widths 8/16 and map
them to the width-specific kind. Verified: a hand-written differential
(`add/sub/mul nsw` at both widths, wrap/compare/store/zext chains, nestedVM=1)
— all parities OK, zero unsupported instructions.

**(B) The narrow-signed-compare hole (pre-existing, exposed by A).** With A
landed, a function that previously safe-skipped on an unsupported narrow
arith could now virtualise — and a narrow *signed* compare (`icmp
slt/sle/sgt/sge` on i8/i16) on a wrapped-negative value miscompiles: the
operand sits in a canonical zero-extended slot (e.g. -5880 as i16 lives as
59656), so a raw i32-width `slt` against 0 is false. The OP_ICMP comment
already admitted "unsigned by construction, signed on non-negative values";
A widened the exposure from theoretical to reachable. Fixed in `VMImpl::run`
(pre-emission rewrite, independent of `aggregates`): every narrow signed icmp
gets both operands sign-extended to i32 first (`OP_CAST` `CK_SEXT8/16` =
`(X<<24)>>24` / `(X<<16)>>16`, exact on canonical slots), so the i32 compare
sees true two's-complement order. Unsigned/equality narrow compares are exact
as-is; vector compares ride the aggregate machinery. The inserted sexts are
correct natively too, so a later safe-skip is unaffected.

**(C) Vector↔scalar bitcasts.** `checkVectorDesugars`' BC branch rejected
every vector↔scalar bitcast ("out of scope"); Probe A -O3's hashbrown
`reserve_rehash` glue (`bitcast <8 x i8> %x to i64`, rustc str/search) safe-
skipped on it. Relaxed to: equal data-layout size (LLVM requires this for any
valid bitcast anyway) + scalar side in the emitter's domain
(`ptr`/`f32`/`f64`/8-64-bit ints). Two directions, two mechanisms:
- **vec→scalar** (scalar result, never a repr root): new eager pass
  `desugarScalarResultBitcasts()` — `getOrCreateAggRepr(operand)` +
  `GEP(i8, 0)` + `loadAggLeaf(scalarTy)` + RAUW + erase, mirroring
  `desugarExtractElements()`. `checkAggReprs` phase 1 grew a BC branch that
  pre-validates the operand (safe-skip contract), and `usersRewriteSafe` grew
  the matching eager-user class (a trampolined aggregate-call result bitcast
  to a scalar is a safe user).
- **scalar→vec** (vector result, a repr root): 5b's bitcast case materialises
  the scalar source into a temporary entry alloca (`getOrCreateAggRepr`
  returns scalar values as-is, and `leafCopyAgg` needs a GEP-able pointer) and
  leaf-copies its bytes into the destination layout.
i1-lane vectors are rejected downstream by `checkReprRecursive`'s
bit-packed-layout check, before any rewrite. Verified: an eight-shape
differential (vec→i64, `<2 x i32>`→i64, i64→vec, roundtrip, →f64, loaded,
shuffle-then-scalar, arith-then-scalar) — all parities OK; the i1-lane shape
clean-skips with the recorded reason.

**(D) The aggregate-argument safe-skip hole (pre-existing, found while
designing C).** `getOrCreateAggRepr` case 1 gives each aggregate parameter an
EMPTY entry alloca whose only fill is the wrapper's `AggArgDesc` preload — but
a function that fails emission AFTER normalisation runs its (already-rewritten)
body natively, so those leaf reads observed uninitialised stack memory.
Minimal repro: a vector-argument function whose only other instruction is an
emitter-rejected `call void asm` returned 224 instead of 22 (the argument's
bits). Fixed with `fillAggArgReprsNatively()`: every post-normalisation
failure path (normalisation bail, `E.run` failure, perFnEngine aggregate
return, verify failure, FTy-registry overflow) now inserts
`store %Arg, %Repr` right after the representation alloca (which
`createEntryAlloca` keeps in the entry alloca prefix, so it dominates every
use) before/alongside `rollbackAggRets()`. The virtualised success path is
untouched (the wrapper still fills the preg slot). Same repro now returns 22.

**Validation.** `rt_vm_v7_narith` suite case (C23 `_BitInt(8)`/`_BitInt(16)` —
clang -O0 emits native-width nsw ops where C promotion would widen char
arith to i32; narrow signed/unsigned compares, zext/trunc chains, narrow
store/load locals, helper calls): PASS. `vec_ir_probe.ll` grew three
bitcast shapes (19 accumulator steps, parity OK). The `vm` category suite
(148 cases) re-run green. Probes re-run: see the table below.

| probe | §8.8 state | after §8.9 |
|---|---|---|
| A -O0 unwind | 140 virt / 13 skip / 15 fail | unchanged — parity OK (`probe_a=5905973681`); the bitcast was never an -O0 blocker |
| A -O0 panic=abort | 149 virt / 19 fail | unchanged — parity OK |
| A -O3 panic=abort | 1 virt / 3 fail (2× vector-scalar bitcast + 1 demoted-phi load) | parity OK; the 2 bitcast fails are **gone** — those functions now fail on i1-lane vectors instead (they carry both; the bitcast is no longer the blocker) |
| B release | 8 virt / 1 skip / 0 fail | unchanged |
| B release+abort | 6 virt / 1 fail (`add nsw i8`) | **7 virt / 0 fail** — the `add nsw i8` fail cleared; the function virtualises |
| B debug | 141 virt / 13 skip / 10 fail | 141 virt / 13 skip / 10 fail — the vector-scalar bitcast fail **cleared** (composition shifts to i1-lane + `<N x i8>` loads whose consumers are unbound contexts); parity via `verify-cargo.sh` (6/6, obfuscated == plain output) |
| V vector-IR | 14 virt / 5 skip / 16 steps | **17 virt / 5 skip / 19 steps** — parity OK (rc=82); the +3 are the new bitcast shapes |
