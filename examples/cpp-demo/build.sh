#!/usr/bin/env bash
#
# build.sh -- build the cpp-demo example and check obfuscation output parity.
#
# Two integration styles are demonstrated (see README.md):
#
#   default    clang++ -fpass-plugin=<plugin> -mllvm -enable-obfuscation
#              The OBF() annotations in src/main.cpp drive the per-function
#              pipeline. One compile command, no opt round-trip.
#
#   --ir       clang++ -S -emit-llvm  ->  opt -passes=obfuscation  ->  llc
#              ->  clang++ link. The "With opt" flow from the root README,
#              for build systems that want to inspect the IR in between.
#
# Usage: ./build.sh [options]
#   -O N           optimisation level for clang++         (default: 2)
#   -p SPEC        apply SPEC to every function instead of the annotations
#                  (-mllvm -obf-all="SPEC"; grammar: "mba,bcf(prob=40),vm")
#   --seed N       reproducible obfuscation               (default: 0xC0FFEE)
#   --ir           build via the opt round-trip
#   --no-verify    skip the baseline build and output comparison
#   --keep-ir      keep the .ll/.o intermediates under build/ (--ir mode)
#   -h, --help
#
# Environment:
#   LLVM_OBF_PLUGIN     pass plugin path
#                       (default: ../../build/libLLVMObfuscator.{dylib,so})
#   LLVM_OBF_LLVM_BIN   directory holding clang++/opt/llc
#                       (default: $PATH, then the usual Homebrew prefixes)
#   CXX                 C++ compiler                      (default: clang++)
set -euo pipefail

HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO="$(cd "$HERE/../.." && pwd)"
SRC="$HERE/src/main.cpp"
OUT_DIR="$HERE/build"
DOCS="$REPO/docs" # obf_annotations.h lives here

OPT_LEVEL=2
SPEC=""
SEED="0xC0FFEE"
MODE="plugin" # plugin | ir
VERIFY=1
KEEP_IR=0

usage() { sed -n '2,30p' "${BASH_SOURCE[0]}" | sed 's/^# \{0,1\}//'; }

while [ $# -gt 0 ]; do
  case "$1" in
    -O|--opt-level) OPT_LEVEL="$2"; shift 2 ;;
    -O*)            OPT_LEVEL="${1#-O}"; shift ;;
    -p|--passes)    SPEC="$2"; shift 2 ;;
    --seed)         SEED="$2"; shift 2 ;;
    --ir)           MODE="ir"; shift ;;
    --no-verify)    VERIFY=0; shift ;;
    --keep-ir)      KEEP_IR=1; shift ;;
    -h|--help)      usage; exit 0 ;;
    *) echo "build.sh: unknown option '$1' (try --help)" >&2; exit 2 ;;
  esac
done

log()  { printf '==> %s\n' "$*"; }
die()  { printf 'build.sh: error: %s\n' "$*" >&2; exit 1; }

# ----------------------------------------------------------------- plugin
PLUGIN="${LLVM_OBF_PLUGIN:-}"
if [ -z "$PLUGIN" ]; then
  case "$(uname -s)" in
    Darwin) PLUGIN="$REPO/build/libLLVMObfuscator.dylib" ;;
    *)      PLUGIN="$REPO/build/libLLVMObfuscator.so" ;;
  esac
fi
[ -f "$PLUGIN" ] || die "pass plugin not found: $PLUGIN
       build it first:  cd $REPO && ./scripts/build.sh
       (or point LLVM_OBF_PLUGIN at an existing libLLVMObfuscator.*)"

# --------------------------------------------------------------- toolchain
CXX="${CXX:-clang++}"
if ! command -v "$CXX" >/dev/null 2>&1; then
  # Fall back to the usual Homebrew/source-build prefixes.
  for d in /opt/homebrew/opt/llvm/bin /usr/local/opt/llvm/bin /opt/llvm/bin; do
    if [ -x "$d/$CXX" ]; then export PATH="$d:$PATH"; break; fi
  done
fi
command -v "$CXX" >/dev/null 2>&1 || die "$CXX not found (set \$CXX or \$PATH)"
if [ -n "${LLVM_OBF_LLVM_BIN:-}" ]; then export PATH="$LLVM_OBF_LLVM_BIN:$PATH"; fi
if [ "$MODE" = "ir" ]; then
  for tool in opt llc; do
    command -v "$tool" >/dev/null 2>&1 || die "$tool not found -- needed for --ir mode (put the plugin's LLVM on PATH)"
  done
fi

# llc's own default is static relocations. The host C++ linker defaults
# to PIE on Linux/macOS/BSD and rejects those ("relocation R_X86_64_32S
# cannot be used against local symbol"), so pass the relocation model
# the compiler would use.
LLC_RELOC=()
case "$(uname -s)" in
  Linux|Darwin|*FreeBSD*|*OpenBSD*|*NetBSD*) LLC_RELOC=("-relocation-model=pic") ;;
esac

mkdir -p "$OUT_DIR"
CXXFLAGS=(-O"$OPT_LEVEL" -std=c++17 -Wall -Wextra -I"$DOCS")

log "toolchain"
printf '    compiler : %s (%s)\n' "$CXX" "$("$CXX" --version | head -1)"
printf '    plugin   : %s\n' "$PLUGIN"
printf '    mode     : %s\n' \
  "$([ "$MODE" = ir ] && echo 'opt round-trip (--ir)' || echo 'clang -fpass-plugin (annotations)')"
[ -n "$SPEC" ] && printf '    spec     : -obf-all=%s (overrides annotations)\n' "$SPEC"

# ---------------------------------------------------------------- baseline
BASE="$OUT_DIR/cpp-demo-base"
OBF="$OUT_DIR/cpp-demo-obf"
if [ "$VERIFY" = 1 ]; then
  log "building baseline (no plugin)"
  "$CXX" "${CXXFLAGS[@]}" "$SRC" -o "$BASE"
fi

# ------------------------------------------------------------- obfuscated
if [ "$MODE" = "plugin" ]; then
  log "building obfuscated (-fpass-plugin)"
  PLUGIN_ARGS=(-fpass-plugin="$PLUGIN"
               -mllvm -enable-obfuscation
               -mllvm -obf-deterministic
               -mllvm "-obf-seed=$SEED")
  [ -n "$SPEC" ] && PLUGIN_ARGS+=("-mllvm" "-obf-all=$SPEC")
  "$CXX" "${CXXFLAGS[@]}" "${PLUGIN_ARGS[@]}" "$SRC" -o "$OBF"
else
  log "building obfuscated (opt round-trip)"
  LL="$OUT_DIR/cpp-demo.ll"
  OBF_LL="$OUT_DIR/cpp-demo.obf.ll"
  OBF_OBJ="$OUT_DIR/cpp-demo.obf.o"
  "$CXX" "${CXXFLAGS[@]}" -S -emit-llvm "$SRC" -o "$LL"
  OPT_ARGS=(-S -load-pass-plugin="$PLUGIN" -passes=obfuscation
            -obf-deterministic "-obf-seed=$SEED")
  [ -n "$SPEC" ] && OPT_ARGS+=("-obf-all=$SPEC")
  opt "${OPT_ARGS[@]}" "$LL" -o "$OBF_LL"
  llc -filetype=obj "${LLC_RELOC[@]+${LLC_RELOC[@]}}" "$OBF_LL" -o "$OBF_OBJ"
  "$CXX" "$OBF_OBJ" -o "$OBF"
  printf '    IR lines : %s -> %s\n' \
    "$(wc -l < "$LL" | tr -d ' ')" "$(wc -l < "$OBF_LL" | tr -d ' ')"
  if [ "$KEEP_IR" != 1 ]; then rm -f "$LL" "$OBF_LL" "$OBF_OBJ"; fi
fi

# ----------------------------------------------------------------- report
size_of() { wc -c < "$1" | tr -d ' '; }
SECRET="OLLVM-DEMO-SECRET"
secret_hits() {
  # Informational only: with strenc enabled the literal is ciphertext at
  # rest, so `strings` must not find it in the obfuscated binary.
  if command -v strings >/dev/null 2>&1; then
    strings "$1" 2>/dev/null | grep -c "$SECRET" || true
  else
    echo "?"
  fi
}

if [ "$VERIFY" = 1 ]; then
  log "verifying output parity"
  EXPECTED="$("$BASE")"
  ACTUAL="$("$OBF")"
  if [ "$EXPECTED" = "$ACTUAL" ]; then
    printf '    outputs identical (%s lines)\n' \
      "$(printf '%s\n' "$ACTUAL" | wc -l | tr -d ' ')"
  else
    printf '    MISMATCH\n--- baseline ---\n%s\n--- obfuscated ---\n%s\n' \
      "$EXPECTED" "$ACTUAL" >&2
    exit 1
  fi
fi

log "sizes"
if [ "$VERIFY" = 1 ]; then
  printf '    baseline     %9s bytes\n' "$(size_of "$BASE")"
fi
printf '    obfuscated   %9s bytes\n' "$(size_of "$OBF")"
if command -v strings >/dev/null 2>&1; then
  if [ "$VERIFY" = 1 ]; then
    printf '    "%s" in baseline binary:     %s hit(s)\n' \
      "$SECRET" "$(secret_hits "$BASE")"
  fi
  printf '    "%s" in obfuscated binary:   %s hit(s)\n' \
    "$SECRET" "$(secret_hits "$OBF")"
fi

log "done"
printf '    %s\n' "$OBF"
printf '    run it:  %s [KEY ...]\n' "$OBF"