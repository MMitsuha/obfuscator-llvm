#!/usr/bin/env bash
# End-to-end verification for the LLVM obfuscator plugin.
#
# Builds nothing; expects an already configured build tree. Exercises every
# pass individually and combined, on both C and Rust frontends, and checks that
# the obfuscated binaries produce exactly the same output as the unobfuscated
# ones.
#
# Usage: ./verify.sh [path/to/build] [path/to/llvm/bin]
set -u

BUILD="${1:-$(cd "$(dirname "$0")/.." && pwd)/build}"
LLVM_BIN="${2:-/opt/homebrew/opt/llvm/bin}"
PLUGIN="$BUILD/libLLVMObfuscator.dylib"
if [ ! -f "$PLUGIN" ]; then PLUGIN="$BUILD/libLLVMObfuscator.so"; fi
WORK="$(mktemp -d)"
trap 'rm -rf "$WORK"' EXIT

export PATH="$LLVM_BIN:$PATH"

# llc's own default is static relocations. The host linkers used here
# (clang / rustc) default to PIE on Linux, macOS and the BSDs and reject
# those ("relocation R_X86_64_32S cannot be used against local symbol"),
# so pass the relocation model the compiler front end would use.
LLC_RELOC=()
case "$(uname -s)" in
  Linux|Darwin|*FreeBSD*|*OpenBSD*|*NetBSD*) LLC_RELOC=("-relocation-model=pic") ;;
esac

# The C fixtures build for the host: arm64-apple-macosx on Apple-silicon
# Macs (the historical hardcode), clang's host default everywhere else.
C_TARGET=()
if [ "$(uname -s)" = Darwin ] && [ "$(uname -m)" = arm64 ]; then
  C_TARGET=(-target arm64-apple-macosx11.0)
fi

PASS=0
FAIL=0

report() { # report <name> <expected> <actual>
  if [ "$2" = "$3" ]; then
    printf '  \033[32mPASS\033[0m  %-46s %s\n' "$1" "$3"
    PASS=$((PASS + 1))
  else
    printf '  \033[31mFAIL\033[0m  %-46s expected=%s actual=%s\n' "$1" "$2" "$3"
    FAIL=$((FAIL + 1))
  fi
}

if [ ! -f "$PLUGIN" ]; then
  echo "plugin not found: $PLUGIN" >&2
  exit 1
fi

echo "== toolchain =="
opt --version 2>/dev/null | grep -i "LLVM version" | head -1
rustc --version

# ---------------------------------------------------------------- C frontend
cat >"$WORK/c_prog.c" <<'EOF'
#include <stdio.h>
int n_loop(int x) { return x > 0 ? x : 1; }
int g(int x, int y) {
  int s = 0;
  for (int i = 0; i < n_loop(x); ++i)
    s += i * y - (i ^ x);
  return s;
}
int f(int x) {
  int s = 0;
  if (x > 100) s += x * 2; else s -= x;
  switch (x % 7) {
    case 0: s += 1; break;
    case 1: s += 2; break;
    case 2: s += 3; break;
    case 3: s += 4; break;
    default: s += 5; break;
  }
  for (int i = 0; i < x; ++i) {
    if (i % 3 == 0) s += i; else if (i % 3 == 1) s -= i; else s ^= i;
  }
  while (s > 1000) s /= 2;
  return s;
}
int main(void) {
  printf("%d %d %d\n", g(7, 3), f(5), f(150));
  return 0;
}
EOF

clang -O1 "${C_TARGET[@]+${C_TARGET[@]}}" "$WORK/c_prog.c" -o "$WORK/c_base"
C_BASE=$("$WORK/c_base")

clang -S -emit-llvm -O1 "${C_TARGET[@]+${C_TARGET[@]}}" "$WORK/c_prog.c" -o "$WORK/c.ll"

echo
echo "== C frontend (opt + llc + clang link) =="
run_c_passes() { # run_c_passes <label> <passes>
  local label="$1" passes="$2"
  if ! opt -S -load-pass-plugin="$PLUGIN" -passes="$passes" \
       "$WORK/c.ll" -o "$WORK/c_$label.ll" 2>"$WORK/c_$label.err"; then
    report "c:$label (opt)" "ok" "FAILED: $(head -2 "$WORK/c_$label.err")"
    return
  fi
  if ! llc -filetype=obj "${LLC_RELOC[@]+${LLC_RELOC[@]}}" "$WORK/c_$label.ll" -o "$WORK/c_$label.o" 2>>"$WORK/c_$label.err"; then
    report "c:$label (llc)" "ok" "FAILED: $(head -2 "$WORK/c_$label.err")"
    return
  fi
  if ! clang "$WORK/c_$label.o" -o "$WORK/c_$label" 2>>"$WORK/c_$label.err"; then
    report "c:$label (link)" "ok" "FAILED: $(head -2 "$WORK/c_$label.err")"
    return
  fi
  local blocks
  blocks=$(grep -cE '^[0-9A-Za-z_.]+:' "$WORK/c_$label.ll")
  report "c:$label" "$C_BASE" "$("$WORK/c_$label")"
  printf '         IR blocks: %s (baseline %s)\n' \
    "$blocks" "$(grep -cE '^[0-9A-Za-z_.]+:' "$WORK/c.ll")"
}

run_c_passes bogus "bogus"
run_c_passes substitution "substitution"
run_c_passes split "split-basic-blocks"
run_c_passes flattening "flattening"
run_c_passes all "bogus,substitution,split-basic-blocks,flattening"

echo
echo "== C frontend (clang -fpass-plugin, env-var pipeline insertion) =="
export LLVM_OBF_SCALAROPTIMIZERLATE_PASSES="flattening, bogus, substitution, split-basic-blocks"
if clang -O1 -fpass-plugin="$PLUGIN" "${C_TARGET[@]+${C_TARGET[@]}}" \
     "$WORK/c_prog.c" -o "$WORK/c_plugin" 2>"$WORK/c_plugin.err"; then
  report "c:-fpass-plugin" "$C_BASE" "$("$WORK/c_plugin")"
else
  report "c:-fpass-plugin" "ok" "FAILED: $(head -3 "$WORK/c_plugin.err")"
fi
unset LLVM_OBF_SCALAROPTIMIZERLATE_PASSES

# ------------------------------------------------------------- Rust frontend
cat >"$WORK/rust_lib.rs" <<'EOF'
#[no_mangle]
pub extern "C" fn classify(x: i64) -> i64 {
    let mut s = 0i64;
    if x > 100 { s += x * 2; } else if x < -100 { s -= x; } else { s += x; }
    match x.rem_euclid(7) {
        0 => s += 1, 1 => s += 2, 2 => s += 3, 3 => s += 4, _ => s += 5,
    }
    let mut i = 0;
    while i < x.abs().min(50) {
        if i % 3 == 0 { s = s.wrapping_add(i); }
        else if i % 3 == 1 { s = s.wrapping_sub(i); }
        else { s = s.wrapping_mul(3).wrapping_add(i); }
        i += 1;
    }
    while s > 1_000_000 { s /= 2; }
    s
}
EOF

cat >"$WORK/rust_main.rs" <<'EOF'
extern "C" { fn classify(x: i64) -> i64; }
fn main() {
    let mut acc = 0i64;
    for v in [-7i64, 0, 5, 42, 150, -250, 1000] {
        acc = acc.wrapping_add(unsafe { classify(v) });
    }
    println!("rust_acc={acc}");
}
EOF

# Reference binary built the ordinary way, for comparison.
cat >"$WORK/rust_base.rs" <<'EOF'
fn classify(x: i64) -> i64 {
    let mut s = 0i64;
    if x > 100 { s += x * 2; } else if x < -100 { s -= x; } else { s += x; }
    match x.rem_euclid(7) {
        0 => s += 1, 1 => s += 2, 2 => s += 3, 3 => s += 4, _ => s += 5,
    }
    let mut i = 0;
    while i < x.abs().min(50) {
        if i % 3 == 0 { s = s.wrapping_add(i); }
        else if i % 3 == 1 { s = s.wrapping_sub(i); }
        else { s = s.wrapping_mul(3).wrapping_add(i); }
        i += 1;
    }
    while s > 1_000_000 { s /= 2; }
    s
}
fn main() {
    let mut acc = 0i64;
    for v in [-7i64, 0, 5, 42, 150, -250, 1000] {
        acc = acc.wrapping_add(classify(v));
    }
    println!("rust_acc={acc}");
}
EOF

rustc -O --edition 2021 "$WORK/rust_base.rs" -o "$WORK/rust_base"
RUST_BASE=$("$WORK/rust_base")

rustc -O -Ccodegen-units=1 --crate-type=lib --emit=llvm-ir \
  -C panic=abort \
  "$WORK/rust_lib.rs" -o "$WORK/rust.ll"
# panic=abort: the vm pass safe-skips functions with invoke/landingpad edges
# (the bytecode ISA has no unwind edges -- docs/VM_RUST_PLAN.md F1), and
# rustc's default unwind strategy puts invokes in every function that can
# panic. With abort-based panics the lib IR is fully virtualisable, so the
# vm matrix row below exercises real virtualisation end to end. The classic
# passes are unaffected by the panic strategy, and classify() never panics,
# so RUST_BASE output parity is unchanged.

echo
echo "== Rust frontend (rustc --emit=llvm-ir -> opt -> llc -> rustc link) =="
run_rust_passes() { # run_rust_passes <label> <passes>
  local label="$1" passes="$2"
  if ! opt -S -load-pass-plugin="$PLUGIN" -passes="$passes" \
       "$WORK/rust.ll" -o "$WORK/rust_$label.ll" 2>"$WORK/rust_$label.err"; then
    report "rust:$label (opt)" "ok" "FAILED: $(head -2 "$WORK/rust_$label.err")"
    return
  fi
  if ! llc -filetype=obj "${LLC_RELOC[@]+${LLC_RELOC[@]}}" "$WORK/rust_$label.ll" -o "$WORK/rust_$label.o" 2>>"$WORK/rust_$label.err"; then
    report "rust:$label (llc)" "ok" "FAILED: $(head -2 "$WORK/rust_$label.err")"
    return
  fi
  ar rcs "$WORK/lib$label.a" "$WORK/rust_$label.o"
  if ! rustc "$WORK/rust_main.rs" -L "$WORK" -l "static=$label" --edition 2021 \
       -o "$WORK/rust_$label" 2>>"$WORK/rust_$label.err"; then
    report "rust:$label (link)" "ok" "FAILED: $(head -3 "$WORK/rust_$label.err")"
    return
  fi
  report "rust:$label" "$RUST_BASE" "$("$WORK/rust_$label")"
  printf '         IR lines: %s (baseline %s), obj: %s B\n' \
    "$(wc -l < "$WORK/rust_$label.ll")" "$(wc -l < "$WORK/rust.ll")" \
    "$(wc -c < "$WORK/rust_$label.o" | tr -d ' ')"
}

run_rust_passes bogus "bogus"
run_rust_passes substitution "substitution"
run_rust_passes split "split-basic-blocks"
run_rust_passes flattening "flattening"
run_rust_passes all "bogus,substitution,split-basic-blocks,flattening"
# VM_RUST_PLAN §5 item 3.2: the vm (and mba) rows were the gap that let the
# Rust-fronted virtualisation failures go unnoticed -- verify.sh only covered
# the four classic passes. These rows drive the full rustc round trip
# (--emit=llvm-ir -> opt -passes=<pass> -> llc -> ar -> rustc link) and check
# output parity against RUST_BASE. The lib IR is emitted with panic=abort
# above, so classify() carries no invoke edges and the vm pass virtualises it
# for real (skip reasons, when any, would still link+run natively -- parity
# holds either way; the IR-line growth report shows virtualisation happened).
run_rust_passes vm "vm"
run_rust_passes mba "mba"

# ------------------------------------------------------- deterministic seeding
echo
echo "== deterministic seeding (LLVM_OBF_SEED) =="
export LLVM_OBF_SEED="0xA04252B187478C00A40BC6D81D1A8A52"
opt -S -load-pass-plugin="$PLUGIN" -passes="bogus,substitution,split-basic-blocks,flattening" \
  "$WORK/rust.ll" -o "$WORK/seed_a.ll" 2>/dev/null
opt -S -load-pass-plugin="$PLUGIN" -passes="bogus,substitution,split-basic-blocks,flattening" \
  "$WORK/rust.ll" -o "$WORK/seed_b.ll" 2>/dev/null
unset LLVM_OBF_SEED
opt -S -load-pass-plugin="$PLUGIN" -passes="bogus,substitution,split-basic-blocks,flattening" \
  "$WORK/rust.ll" -o "$WORK/noseed.ll" 2>/dev/null

if diff -q "$WORK/seed_a.ll" "$WORK/seed_b.ll" >/dev/null 2>&1; then
  report "same seed -> identical IR" "identical" "identical"
else
  report "same seed -> identical IR" "identical" "DIFFERENT"
fi
if diff -q "$WORK/seed_a.ll" "$WORK/noseed.ll" >/dev/null 2>&1; then
  report "no seed -> IR varies" "different" "identical"
else
  report "no seed -> IR varies" "different" "different"
fi

echo
echo "=========================================="
printf 'passed: %d   failed: %d\n' "$PASS" "$FAIL"
echo "=========================================="
[ "$FAIL" -eq 0 ]