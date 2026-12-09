#!/usr/bin/env bash
# End-to-end check for the cargo rustc-wrapper.
#
# Builds a small workspace (one library crate + one binary crate that depends
# on it) twice -- once with the wrapper active and once with obfuscation
# disabled -- and verifies that the two binaries produce identical output, that
# the library crate and the build script are passed through untouched, that the
# obfuscated build does not silently degrade to a plain one, and that a
# `fn main() -> Result<..>` crate falls back instead of being miscompiled.
#
# Usage: ./verify-cargo.sh [path/to/repo]
set -u

REPO="${1:-$(cd "$(dirname "$0")/.." && pwd)}"
WRAPPER="$REPO/scripts/cargo-obf-wrapper"
WORK="$(mktemp -d)"
trap 'rm -rf "$WORK"' EXIT

PASS=0
FAIL=0

report() { # report <name> <expected> <actual>
  if [ "$2" = "$3" ]; then
    printf '  \033[32mPASS\033[0m  %-42s %s\n' "$1" "$3"
    PASS=$((PASS + 1))
  else
    printf '  \033[31mFAIL\033[0m  %-42s expected=%s actual=%s\n' "$1" "$2" "$3"
    FAIL=$((FAIL + 1))
  fi
}

command -v cargo >/dev/null || { echo "cargo not on PATH" >&2; exit 1; }
[ -f "$WRAPPER" ] || { echo "wrapper not found: $WRAPPER" >&2; exit 1; }
for tool in opt llc ar; do
  command -v "$tool" >/dev/null || { echo "$tool not on PATH (install LLVM)" >&2; exit 1; }
done

# ---------------------------------------------------------------- project setup
mkdir -p "$WORK/proj/.cargo" "$WORK/proj/mylib/src" "$WORK/proj/mybin/src"

cat >"$WORK/proj/Cargo.toml" <<'EOF'
[workspace]
members = ["mylib", "mybin"]
resolver = "2"
EOF

cat >"$WORK/proj/.cargo/config.toml" <<EOF
[build]
rustc-wrapper = "$WRAPPER"
EOF

cat >"$WORK/proj/mylib/Cargo.toml" <<'EOF'
[package]
name = "mylib"
version = "0.1.0"
edition = "2021"
EOF

cat >"$WORK/proj/mylib/src/lib.rs" <<'EOF'
pub fn classify(x: i64) -> i64 {
    let mut s = 0i64;
    if x > 100 { s += x * 2 } else if x < -100 { s -= x } else { s += x }
    match x.rem_euclid(7) {
        0 => s += 1, 1 => s += 2, 2 => s += 3, 3 => s += 4, _ => s += 5,
    }
    let mut i = 0;
    while i < x.abs().min(50) {
        if i % 3 == 0 { s = s.wrapping_add(i) }
        else if i % 3 == 1 { s = s.wrapping_sub(i) }
        else { s = s.wrapping_mul(3).wrapping_add(i) }
        i += 1;
    }
    while s > 1_000_000 { s /= 2 }
    s
}
EOF

cat >"$WORK/proj/mybin/Cargo.toml" <<'EOF'
[package]
name = "mybin"
version = "0.1.0"
edition = "2021"
build = "build.rs"
[dependencies]
mylib = { path = "../mylib" }
EOF

cat >"$WORK/proj/mybin/build.rs" <<'EOF'
fn main() { println!("cargo:rustc-cfg=have_build_script"); }
EOF

cat >"$WORK/proj/mybin/src/main.rs" <<'EOF'
fn main() {
    let args: Vec<String> = std::env::args().collect();
    let mut acc = 0i64;
    for v in [-7i64, 0, 5, 42, 150, -250, 1000] {
        acc = acc.wrapping_add(mylib::classify(v));
    }
    // Set by build.rs through `cargo:rustc-cfg`. If the wrapper dropped
    // cargo's --cfg flags this would compile differently than the plain build.
    if cfg!(have_build_script) { acc = acc.wrapping_add(1); }
    println!("acc={acc} nargs={}", args.len());
}
EOF

cd "$WORK/proj"

echo "== cargo rustc-wrapper verification =="
echo "  workspace: mylib (lib) + mybin (bin, depends on mylib, has build.rs)"
echo

# ------------------------------------------------------------- obfuscated build
OBF_LOG="$WORK/obf.log"
LLVM_OBF_VERBOSE=1 cargo build --message-format=json >"$OBF_LOG" 2>&1
OBF_STATUS=$?
if [ $OBF_STATUS -ne 0 ]; then
  report "obfuscated build" "success" "FAILED (see $OBF_LOG)"
  tail -20 "$OBF_LOG"
  exit 1
fi
OBF_OUT=$(./target/debug/mybin alpha beta 2>&1)

# The wrapper should have obfuscated mybin and passed the rest through.
grep -q "obfuscating crate 'mybin'" "$OBF_LOG" \
  && report "mybin obfuscated" "yes" "yes" \
  || report "mybin obfuscated" "yes" "no"
grep -q "build script, skipping" "$OBF_LOG" \
  && report "build script skipped" "yes" "yes" \
  || report "build script skipped" "yes" "no"
IR_GROWTH=$(grep -oE "IR lines: [0-9]+ -> [0-9]+" "$OBF_LOG" | head -1)
IR_BEFORE=$(printf '%s' "$IR_GROWTH" | sed -E 's/IR lines: ([0-9]+) -> .*/\1/')
IR_AFTER=$(printf '%s' "$IR_GROWTH" | sed -E 's/.* -> ([0-9]+).*/\1/')
if [ -n "$IR_BEFORE" ] && [ -n "$IR_AFTER" ] && [ "$IR_AFTER" -gt "$IR_BEFORE" ]; then
  printf '  \033[32mPASS\033[0m  %-42s %s\n' "IR grew" "$IR_GROWTH"
  PASS=$((PASS + 1))
else
  printf '  \033[31mFAIL\033[0m  %-42s %s\n' "IR grew" "no growth (${IR_GROWTH:-not measured})"
  FAIL=$((FAIL + 1))
fi

# A degraded obfuscation must not pass unnoticed: every failure path
# (IR emission, opt, llc, ar, shim link) falls back to a plain build,
# and "obfuscated == plain output" below cannot tell the difference
# because both binaries are then plain.
if grep -qE "obfuscation skipped|falling back to a normal build" "$OBF_LOG"; then
  report "no silent fallback to plain build" "clean" "fell back (see $OBF_LOG)"
else
  report "no silent fallback to plain build" "clean" "clean"
fi

# --------------------------------------------------------------- plain build
cargo clean >/dev/null 2>&1
LLVM_OBF_CARGO_DISABLE=1 cargo build >/dev/null 2>&1
PLAIN_OUT=$(./target/debug/mybin alpha beta 2>&1)

report "obfuscated == plain output" "$PLAIN_OUT" "$OBF_OUT"

# ------------------------------------------------- Result-returning main falls back
cargo clean >/dev/null 2>&1
cat >"$WORK/proj/mybin/src/main.rs" <<'EOF'
fn main() -> Result<(), Box<dyn std::error::Error>> {
    let mut acc = 0i64;
    for v in [-7i64, 0, 5, 42] { acc = acc.wrapping_add(mylib::classify(v)) }
    println!("acc={acc}");
    Ok(())
}
EOF
RES_LOG="$WORK/res.log"
LLVM_OBF_VERBOSE=1 cargo build >"$RES_LOG" 2>&1
if [ $? -ne 0 ]; then
  report "Result-main build" "success" "FAILED"
  tail -10 "$RES_LOG"
else
  RES_OUT=$(./target/debug/mybin 2>&1)
  grep -q "has a return type" "$RES_LOG" \
    && report "Result-main falls back" "skipped" "skipped" \
    || report "Result-main falls back" "skipped" "obfuscated anyway"
  report "Result-main output" "acc=808040" "$RES_OUT"
fi

# ------------------------------------------------- panicking main exits like plain
cargo clean >/dev/null 2>&1
cat >"$WORK/proj/mybin/src/main.rs" <<'EOF'
fn main() {
    println!("before {}", mylib::classify(0));
    panic!("boom");
}
EOF
PAN_LOG="$WORK/pan.log"
LLVM_OBF_VERBOSE=1 cargo build >"$PAN_LOG" 2>&1
if [ $? -ne 0 ]; then
  report "panicking-main build" "success" "FAILED"
  tail -10 "$PAN_LOG"
else
  grep -q "obfuscating crate 'mybin'" "$PAN_LOG" \
    && report "panicking-main obfuscated" "yes" "yes" \
    || report "panicking-main obfuscated" "yes" "no"
  PAN_OUT=$(./target/debug/mybin 2>/dev/null); PAN_CODE=$?
  PAN_MSG=$(./target/debug/mybin 2>&1 >/dev/null | grep -c '^boom$')
  report "panicking-main stdout" "before 1" "$PAN_OUT"
  # rustc compiles panic sites inside extern "C" functions as aborts
  # (panic_cannot_unwind), and unwinding through such a frame aborts too;
  # the wrapper's entry catches the panic and must exit the way Rust's
  # default main does (message + 101), not with SIGABRT (134).
  report "panicking-main exit code" "101" "$PAN_CODE"
  report "panicking-main message" "printed" "$([ "$PAN_MSG" -ge 1 ] && echo printed || echo missing)"
fi

echo
echo "==========================================="
printf 'passed: %d   failed: %d\n' "$PASS" "$FAIL"
echo "==========================================="
[ "$FAIL" -eq 0 ]