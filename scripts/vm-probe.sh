#!/usr/bin/env bash
# Reproducible acceptance probe for the vm pass on Rust-fronted IR.
#
# docs/VM_RUST_PLAN.md §1 defines two probe corpora that were the measured
# baseline for the Phase 0/1 emitter work, and §5 item 3.4 makes re-running
# them the acceptance gate. This script reproduces both from scratch so the
# numbers in §8.3 are checkable rather than a one-off transcript:
#
#   Probe A  a purpose-built Rust source exercising every failure class the
#            plan lists (F2-F11): aggregate params/returns, insertvalue
#            chains, struct-returning calls, rotate (fshl/fshr), ctpop,
#            *.with.overflow, ptr icmp, i1 returns/stores, plus iterator glue.
#            Compiled twice -- -O0 with the default unwind strategy (so EH
#            functions appear and must safe-skip) and -O3 -C panic=abort (no
#            invokes anywhere).
#
#   Probe B  examples/cargo-demo driven through scripts/cargo-obf-wrapper with
#            LLVM_OBF_CARGO_PASSES=vm, in release and debug.
#
# For each build it reports the three outcomes VMPass::run distinguishes:
# virtualised / skip (eligibility, e.g. EH) / fail (unsupported shape).
#
# Usage:
#   ./scripts/vm-probe.sh            # all probes
#   ./scripts/vm-probe.sh --probe-a  # just the IR-level probe
#   ./scripts/vm-probe.sh --probe-b  # just the cargo probe
#   ./scripts/vm-probe.sh --probe-v  # just the vector-IR differential probe
#   ./scripts/vm-probe.sh --keep     # leave intermediates in the work dir
#
# Environment:
#   LLVM_BIN   LLVM toolchain dir          (default: /opt/homebrew/opt/llvm/bin)
#   OBF_PLUGIN pass plugin                 (default: build/libLLVMObfuscator.*)
set -euo pipefail

REPO_ROOT="$(cd "$(dirname "$0")/.." && pwd)"
LLVM_BIN="${LLVM_BIN:-/opt/homebrew/opt/llvm/bin}"
export PATH="$LLVM_BIN:$PATH"

# llc's own default is static relocations; the host rustc link below is
# PIE on Linux/macOS/BSD and rejects those ("relocation R_X86_64_32S
# cannot be used against local symbol"), so pass the model rustc uses.
LLC_RELOC=()
case "$(uname -s)" in
  Linux|Darwin|*FreeBSD*|*OpenBSD*|*NetBSD*) LLC_RELOC=("-relocation-model=pic") ;;
esac

PLUGIN="${OBF_PLUGIN:-$REPO_ROOT/build/libLLVMObfuscator.dylib}"
if [ ! -f "$PLUGIN" ]; then PLUGIN="${PLUGIN%.dylib}.so"; fi
if [ ! -f "$PLUGIN" ]; then
  echo "vm-probe: pass plugin not found: $PLUGIN (build it first, or set OBF_PLUGIN)" >&2
  exit 1
fi
for tool in opt llc rustc; do
  command -v "$tool" >/dev/null || { echo "vm-probe: $tool not on PATH" >&2; exit 1; }
done

DO_A=1; DO_B=1; DO_V=1; KEEP=0
while [ $# -gt 0 ]; do
  case "$1" in
    --probe-a) DO_A=1; DO_B=0; DO_V=0; shift ;;
    --probe-b) DO_A=0; DO_B=1; DO_V=0; shift ;;
    --probe-v) DO_A=0; DO_B=0; DO_V=1; shift ;;
    --keep)    KEEP=1; shift ;;
    -h|--help) sed -n '2,32p' "$0"; exit 0 ;;
    *) echo "vm-probe: unknown argument '$1'" >&2; exit 1 ;;
  esac
done

WORK="$(mktemp -d)"
[ "$KEEP" = 1 ] || trap 'rm -rf "$WORK"' EXIT

# ------------------------------------------------------------------ reporting
# Counts the [vm] lines VMPass::run prints under -obf-verbose, and lists the
# fail reasons -- the latter is what tells you which failure class is still
# open, so it is reported rather than swallowed.
# Counts the three outcomes VMPass::run distinguishes and, when anything
# failed, lists the most common remaining fail reasons -- that list is what
# tells you which failure class from §1 is still open.
report_counts() { # report_counts <label> <log> [ir-file]
  local label="$1" log="$2" ir="${3:-}"
  local virt skip fail extra=""
  virt=$(grep -c '\[vm\] virtualised' "$log" || true)
  skip=$(grep -c '\[vm\] skip' "$log" || true)
  fail=$(grep -c '\[vm\] fail' "$log" || true)
  [ -n "$ir" ] && [ -f "$ir" ] && extra="  (IR $(wc -l < "$ir" | tr -d ' ') lines)"
  printf '  %-22s virtualised=%-4s skip=%-4s fail=%-4s%s\n' \
    "$label" "$virt" "$skip" "$fail" "$extra"
  if [ "$fail" -gt 0 ]; then
    grep '\[vm\] fail' "$log" \
      | sed -E "s/.*\[vm\] fail '[^']+': //" \
      | sort | uniq -c | sort -rn | head -6 \
      | sed 's/^/      fail: /' || true
  fi
}

# =================================================================== Probe A
# The probe source. Deliberately dependency-free and deterministic so the
# counts are comparable across runs.
cat >"$WORK/probe_a.rs" <<'EOF'
// Probe A: every failure class in docs/VM_RUST_PLAN.md §1.
use std::collections::HashMap;

pub struct Point { x: i64, y: i64 }
pub struct Fat<'a> { p: &'a [u8], n: usize }

/// F5 rotate -> llvm.fshl/fshr
pub fn rotate_mix(v: u32) -> u32 {
    v.rotate_left(13).wrapping_add(v.rotate_right(7))
}

/// F6 popcount -> llvm.ctpop.i32
pub fn popcount_mix(v: u32) -> u32 {
    v.count_ones() ^ (v.count_ones() as u32 * 3)
}

/// F3 struct-returning call + F2 insertvalue/extractvalue
pub fn make_point(x: i64, y: i64) -> Point { Point { x, y } }
pub fn point_sum(p: Point) -> i64 { p.x.wrapping_add(p.y) }

/// F3 aggregate param ([2 x i64] by value)
pub fn pair_first(v: [i64; 2]) -> i64 { v[0] }

/// F7 *.with.overflow -> {T, i1}
pub fn checked_fold(a: u32, b: u32) -> u32 {
    let (s, o) = a.overflowing_add(b);
    let (d, p) = a.overflowing_sub(b);
    if o { s ^ 0xAA } else { d.wrapping_mul(p as u32) }
}

/// F8 ptr icmp + F9 i1 returns / i1 stores
pub fn ptr_eq(a: *const u8, b: *const u8) -> bool { a == b }
pub fn flag_case(t: bool) -> i32 {
    let mut f = false;
    if t { f = !f; }
    if f { 1 } else { 2 }
}

/// Iterator glue: struct-returning next(), fat pointers
pub fn byte_fold(s: &str) -> u64 {
    let mut acc: u64 = 0;
    for (i, b) in s.bytes().enumerate() {
        acc = acc.wrapping_add((b as u64) << (i as u32 % 8));
    }
    acc
}

pub fn fat_len(f: &Fat) -> usize { f.n }

/// A switch over a non-i32 discriminant (Tier I2 path)
pub fn wide_switch(v: u64) -> u64 {
    match v % 5 {
        0 => v + 1, 1 => v + 2, 2 => v + 3, 3 => v + 4, _ => v + 5,
    }
}

pub fn entry(input: &str) -> i64 {
    let p = make_point(rotate_mix(input.len() as u32) as i64, point_sum(make_point(2, 3)));
    let mut m: HashMap<char, i64> = HashMap::new();
    for c in input.chars().take(8) {
        *m.entry(c).or_insert(0) += c as i64;
    }
    let base = p.x ^ p.y;
    let acc: i64 = m.values().sum();
    base.wrapping_add(acc) + pair_first([base, 7]) + checked_fold(3, 4) as i64
        + flag_case(true) as i64 + (ptr_eq(input.as_ptr(), input.as_ptr()) as i64)
        + wide_switch(base as u64) as i64
}

// Exported C entry point: the driver below declares it `extern "C"`, so the
// obfuscated static archive and the reference build resolve the same symbol
// without needing --extern/rlib plumbing (same pattern as scripts/verify.sh).
#[no_mangle]
pub extern "C" fn probe_main() -> i64 { entry("0123456789abcdef") }
EOF

cat >"$WORK/probe_a_drv.rs" <<'EOF'
extern "C" { fn probe_main() -> i64; }
fn main() { println!("probe_a={}", unsafe { probe_main() }); }
EOF

# Full round trip for one Probe A configuration: emit lib IR -> run the vm
# pass -> lower -> archive -> link the driver -> compare output against a
# reference build of the same source. The parity check is the point: a
# virtualisation count means nothing if the obfuscated binary misbehaves.
run_probe_a() { # run_probe_a <label> <rustc opt-level/panic args...>
  local label="$1"; shift
  local ir="$WORK/probe_a_$label.ll" log="$WORK/probe_a_$label.log"
  if ! rustc -Ccodegen-units=1 --crate-type=lib --emit=llvm-ir "$@" \
       --edition 2021 "$WORK/probe_a.rs" -o "$ir" 2>"$WORK/probe_a_$label.emit.err"; then
    echo "  $label: IR emission FAILED"; head -3 "$WORK/probe_a_$label.emit.err"; return
  fi
  if ! opt -S -load-pass-plugin="$PLUGIN" -passes="vm" -obf-verbose \
       "$ir" -o "$WORK/probe_a_${label}_vm.ll" >"$log" 2>&1; then
    echo "  $label: opt FAILED"; head -5 "$log"; return
  fi
  report_counts "$label" "$log" "$WORK/probe_a_${label}_vm.ll"

  # The parity section runs four toolchains and two binaries over a module whose
  # obfuscated IR is ~157k lines. Any of them can fail or abort, and an abort is
  # precisely the result worth reporting -- so relax `set -e` here and restore
  # it afterwards rather than letting the probe die mid-measurement.
  set +e

  # Reference build of the same source, same flags.
  if ! rustc "$@" --edition 2021 "$WORK/probe_a.rs" \
       --crate-type=staticlib -o "$WORK/libprobe_$label.a" \
       2>"$WORK/probe_a_$label.base.err"; then
    echo "      parity: reference build FAILED"; head -3 "$WORK/probe_a_$label.base.err"
    set -e; return
  fi
  if ! rustc "$@" --edition 2021 "$WORK/probe_a_drv.rs" \
       -L "$WORK" -l "static=probe_$label" -o "$WORK/probe_a_$label.bin" \
       2>>"$WORK/probe_a_$label.base.err"; then
    echo "      parity: reference link FAILED"; head -3 "$WORK/probe_a_$label.base.err"
    set -e; return
  fi

  # Obfuscated build.
  if ! llc -filetype=obj "${LLC_RELOC[@]+${LLC_RELOC[@]}}" "$WORK/probe_a_${label}_vm.ll" \
       -o "$WORK/probe_a_${label}.o" 2>>"$log"; then
    echo "      parity: llc FAILED"; tail -3 "$log"; set -e; return
  fi
  ar rcs "$WORK/libpaobf_$label.a" "$WORK/probe_a_${label}.o"
  if ! rustc --edition 2021 "$WORK/probe_a_drv.rs" -L "$WORK" \
       -l "static=paobf_$label" -o "$WORK/probe_a_${label}_obf" \
       2>>"$log"; then
    echo "      parity: obfuscated link FAILED"; tail -5 "$log"; set -e; return
  fi
  # Run both binaries: a miscompiled virtualisation shows up as a crash or an
  # abort, and that IS the result worth reporting.
  local want wrc got grc
  if want=$("$WORK/probe_a_$label.bin" 2>&1); then wrc=0; else wrc=$?; fi
  if got=$("$WORK/probe_a_${label}_obf" 2>&1); then grc=0; else grc=$?; fi
  if [ "$wrc" = "$grc" ] && [ "$want" = "$got" ]; then
    echo "      parity: OK ($want)"
  else
    echo "      parity: MISMATCH  base(rc=$wrc)=[$(echo "$want" | head -2 | tr '\n' ' ')]"
    echo "                      obf(rc=$grc)=[$(echo "$got" | head -2 | tr '\n' ' ')]"
  fi
  set -e
}

# =================================================================== Probe B
run_probe_b() { # run_probe_b <label> <rustc opts for the obf crate> <cargo args...>
  local label="$1" ropts="$2"; shift 2
  local demo="$REPO_ROOT/examples/cargo-demo"
  local out="$WORK/probe_b_$label.log"
  # The wrapper does not capture opt's stderr, so -obf-verbose makes the [vm]
  # outcome lines land in the cargo build log we count below.
  #
  # Counts only: output parity for the cargo path is scripts/verify-cargo.sh's
  # job (it builds the same workspace with and without the wrapper and diffs the
  # two binaries' output). Duplicating that here would double every cargo build
  # for a check that already has a home.
  ( cd "$demo" && cargo clean -q >/dev/null 2>&1 || true
    cd "$demo" && LLVM_OBF_CARGO_PASSES=vm LLVM_OBF_CARGO_OPTS="-obf-verbose" \
      LLVM_OBF_CARGO_RUSTC_OPTS="$ropts" cargo build "$@" ) >"$out" 2>&1 || {
      echo "  $label: cargo build FAILED"; tail -8 "$out"; return; }
  report_counts "$label" "$out"
}

# =================================================================== Probe V
# The item-2 vector-instruction differential probe: the committed hand-written
# IR (tests/programs/vm/vec_ir_probe.ll -- 18 shape functions + a step-printing
# driver main). Base vs obfuscated must print identical accumulator steps;
# the [vm] outcome counts show which shapes virtualise and which safe-skip
# with recorded reasons (i1-lane vectors -- bit-packed by the data layout --
# and non-constant lane indices).
run_probe_v() {
  local src="$REPO_ROOT/tests/programs/vm/vec_ir_probe.ll"
  local out="$WORK/probe_v.log"
  if [ ! -f "$src" ]; then echo "  Probe V: $src missing"; return; fi
  clang -O0 -x ir "$src" -o "$WORK/probe_v.base" 2>"$out" || {
    echo "  Probe V: base compile FAILED"; tail -5 "$out"; return; }
  opt -S -load-pass-plugin="$PLUGIN" -passes=obfuscation \
      -obf-all="vm(minBlocks=1)" -obf-verbose "$src" -o "$WORK/probe_v.obf.ll" \
      2>>"$out" || { echo "  Probe V: opt FAILED"; tail -5 "$out"; return; }
  clang -O0 -x ir "$WORK/probe_v.obf.ll" -o "$WORK/probe_v.obf" 2>>"$out" || {
    echo "  Probe V: obf compile FAILED"; tail -5 "$out"; return; }
  # The driver main returns the accumulator's low byte -- a nonzero rc is
  # normal, so capture it without tripping `set -e`.
  rb=0; "$WORK/probe_v.base" > "$WORK/probe_v.base.txt" 2>&1 || rb=$?
  ro=0; "$WORK/probe_v.obf"  > "$WORK/probe_v.obf.txt"  2>&1 || ro=$?
  report_counts "V vector-IR" "$out" "$src"
  if diff -q "$WORK/probe_v.base.txt" "$WORK/probe_v.obf.txt" >/dev/null \
     && [ "$rb" = "$ro" ]; then
    echo "  V output parity: OK" \
      "($(wc -l < "$WORK/probe_v.base.txt" | tr -d ' ') accumulator steps, rc=$rb)"
  else
    echo "  V output parity: ** MISMATCH ** (rc base=$rb obf=$ro)"
    diff "$WORK/probe_v.base.txt" "$WORK/probe_v.obf.txt" | head -6 | sed 's/^/      /'
  fi
}

# ----------------------------------------------------------------------- run
if [ "$DO_A" = 1 ]; then
  echo
  echo "== Probe A — purpose-built Rust IR, vm pass =="
  # O0-unwind keeps rustc's default panic strategy, so EH functions must
  # safe-skip (F1); O0-panic=abort removes every invoke and is the
  # configuration where parity is checkable against real virtualisation.
  run_probe_a "O0-unwind"       -C opt-level=0
  run_probe_a "O0-panic=abort"  -C opt-level=0 -C panic=abort
  run_probe_a "O3-panic=abort"  -C opt-level=3 -C panic=abort
fi

if [ "$DO_B" = 1 ]; then
  echo
  echo "== Probe B — examples/cargo-demo through cargo-obf-wrapper =="
  if command -v cargo >/dev/null; then
    run_probe_b "release"        ""                  --release
    run_probe_b "release+abort"  "-C panic=abort"    --release
    run_probe_b "debug"          ""
  else
    echo "  cargo not on PATH — skipping Probe B"
  fi
fi

if [ "$DO_V" = 1 ]; then
  echo
  echo "== Probe V — hand-written vector IR differential (item 2 / F12) =="
  run_probe_v
fi

if [ "$KEEP" = 1 ]; then echo; echo "work dir: $WORK"; fi