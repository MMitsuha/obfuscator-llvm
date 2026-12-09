#!/usr/bin/env bash
#
# Obfuscate a Rust program with the LLVMObfuscator pass plugin.
#
# rustc does not load LLVM pass plugins, so the passes are applied to the IR
# that rustc emits. The round trip is:
#
#   rustc --emit=llvm-ir  ->  opt -load-pass-plugin  ->  llc -filetype=obj
#                       ->  ar  ->  rustc <driver> -l static=<lib>
#
# The last step matters: linking with rustc (rather than clang) is what pulls
# in the Rust runtime, so the obfuscated code can keep using std, alloc,
# formatting, ...
#
# Usage:
#   ./rust-obf.sh [options] -- prog.rs
#   ./rust-obf.sh [options] --lib lib.rs --driver driver.rs
#
# Options:
#   -o, --output FILE     output binary          (default: <input>.obf)
#   -p, --passes LIST     passes to run          (default: all four, see below)
#   -O, --opt-level N     rustc opt level 0-3    (default: 3)
#   -e, --edition NAME    rustc edition          (default: 2021)
#   -w, --workdir DIR     keep intermediates here (default: a temp dir)
#   -v, --verify          also build an unobfuscated reference and compare
#       --no-split        prog.rs already exports its entry points; do not
#                         rewrite `fn main()`
#       --entry NAME      entry point name for --no-split (default: __obf_main)
#       --plugin FILE     pass plugin            (default: build/libLLVMObfuscator.dylib)
#       --llvm-bin DIR    directory holding opt/llc
#   -R, --rustc-opt ARGS  extra rustc args for the IR-emission and driver-link
#                         invocations, e.g. -R "-C panic=abort" (the vm pass
#                         rejects functions with invoke/landingpad edges;
#                         rustc's default unwind strategy puts those in every
#                         function that can panic)
#   -h, --help
#
# Available passes (classic names and xollvm IDs both work):
#   bogus/bcf, substitution/sub, split-basic-blocks/split, flattening/fla,
#   mba, constenc/cenc, sdiff, vcall, shield, adec, vm/virtualize, strenc,
#   fmerge
#   e.g. -p "mba,bcf,split" or -p "vm" -- see docs/USER.md for parameters
#   (named-pass invocation applies the passes module-wide; for per-function
#   annotation-driven obfuscation use opt -passes=obfuscation directly)
#
# With a plain `prog.rs` (no --lib/--driver) the script rewrites
#
#   fn main() { ... }
#
# into
#
#   #[no_mangle] pub extern "C" fn __obf_main() { ... }
#
# so that the whole body is compiled as one library crate -- internal calls
# stay inlinable and only the entry point crosses the FFI boundary -- and links
# a generated driver against it. That needs python3 for the rewrite.
set -euo pipefail

SCRIPTS_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "$SCRIPTS_DIR/.." && pwd)"

PASSES="bogus,substitution,split-basic-blocks,flattening"
OPT_LEVEL=3
EDITION=2021
ENTRY="__obf_main"
PLUGIN="${LLVM_OBF_PLUGIN:-$REPO_ROOT/build/libLLVMObfuscator.dylib}"
LLVM_BIN=""
RUSTC_OPTS=()
WORKDIR=""
VERIFY=0
NO_SPLIT=0
INPUT=""
LIB_SRC=""
DRIVER_SRC=""
OUTPUT=""

usage() { sed -n '2,45p' "${BASH_SOURCE[0]}" | sed 's/^# \{0,1\}//'; }

while [ $# -gt 0 ]; do
  case "$1" in
    -o|--output)   OUTPUT="$2"; shift 2 ;;
    -p|--passes)   PASSES="$2"; shift 2 ;;
    -O|--opt-level) OPT_LEVEL="$2"; shift 2 ;;
    -e|--edition)  EDITION="$2"; shift 2 ;;
    -w|--workdir)  WORKDIR="$2"; shift 2 ;;
    -v|--verify)   VERIFY=1; shift ;;
    --no-split)    NO_SPLIT=1; shift ;;
    --entry)       ENTRY="$2"; shift 2 ;;
    --plugin)      PLUGIN="$2"; shift 2 ;;
    --llvm-bin)    LLVM_BIN="$2"; shift 2 ;;
    -R|--rustc-opt) read -r -a _ro <<< "$2"; RUSTC_OPTS+=("${_ro[@]}"); shift 2 ;;
    --lib)         LIB_SRC="$2"; shift 2 ;;
    --driver)      DRIVER_SRC="$2"; shift 2 ;;
    -h|--help)     usage; exit 0 ;;
    --)            shift; INPUT="${1:-}"; [ $# -gt 0 ] && shift || true ;;
    -*)            die "unknown option: $1" ;;
    *)             INPUT="$1"; shift ;;
  esac
done

if [ -n "$LLVM_BIN" ]; then export PATH="$LLVM_BIN:$PATH"; fi

die() { echo "rust-obf: $*" >&2; exit 1; }

[ -f "$PLUGIN" ] || die "pass plugin not found: $PLUGIN (build it first, or pass --plugin)"
for tool in rustc opt llc ar; do
  command -v "$tool" >/dev/null || die "required tool not on PATH: $tool"
done

# ---------------------------------------------------------------- input setup
if [ -z "$LIB_SRC" ]; then
  [ -n "$INPUT" ] || die "give a program file, or --lib/--driver"
  [ -f "$INPUT" ] || die "no such file: $INPUT"
  BASE="$(basename "$INPUT")"; BASE="${BASE%.*}"

  if [ "$NO_SPLIT" = 1 ]; then
    LIB_SRC="$INPUT"
    DRIVER_SRC="$WORKDIR/driver.rs"
  else
    command -v python3 >/dev/null || die "auto-splitting needs python3; or pass --no-split with an already-exported entry point"
    WORKDIR_TMP="$(mktemp -d)"
    LIB_SRC="$WORKDIR_TMP/lib.rs"
    DRIVER_SRC="$WORKDIR_TMP/driver.rs"
    python3 - "$INPUT" "$LIB_SRC" "$DRIVER_SRC" "$ENTRY" <<'PY'
import re, sys
src, lib_out, drv_out, entry = sys.argv[1:5]
text = open(src).read()
pat = re.compile(
    r'^([ \t]*)(?:pub[ \t]+)?fn[ \t]+main[ \t]*\([ \t]*\)'
    r'((?:[ \t]*->[ \t]*[^\{]+)?)[ \t]*\{',
    re.M)
m = pat.search(text)
if not m:
    sys.exit("rust-obf: could not find `fn main()` in %s; "
             "either mark your entry point with "
             "`#[no_mangle] pub extern \"C\"` and use --no-split, "
             "or pass --lib/--driver" % src)
lib = pat.sub(
    lambda g: '%s#[no_mangle] pub extern "C" fn %s()%s{' % (g.group(1), entry, g.group(2)),
    text, count=1)
open(lib_out, 'w').write(lib)
open(drv_out, 'w').write(
    'extern "C" { fn %s(); }\n'
    'fn main() { unsafe { %s() } }\n' % (entry, entry))
PY
    [ -n "$WORKDIR" ] || WORKDIR="$WORKDIR_TMP"
  fi
else
  [ -n "$DRIVER_SRC" ] || die "--lib requires --driver"
  BASE="$(basename "$LIB_SRC")"; BASE="${BASE%.*}"
fi

[ -n "$OUTPUT" ] || OUTPUT="$BASE.obf"
# A bare relative name is not executable as-is ("demo" != "./demo"), and
# --verify runs the binary it just built.
case "$OUTPUT" in */*) ;; *) OUTPUT="./$OUTPUT" ;; esac
if [ -z "$WORKDIR" ]; then WORKDIR="$(mktemp -d)"; CLEAN_WORKDIR=1; fi
mkdir -p "$WORKDIR"

LL="$WORKDIR/$BASE"

echo "== rust-obf =="
echo "  input    : $LIB_SRC"
echo "  passes   : $PASSES"
echo "  opt level: -O$OPT_LEVEL"
echo "  output   : $OUTPUT"
echo "  workdir  : $WORKDIR"

# ------------------------------------------------------------------- pipeline
echo "  [1/5] rustc --emit=llvm-ir"
rustc -C "opt-level=$OPT_LEVEL" -Ccodegen-units=1 --crate-type=lib --emit=llvm-ir \
      --edition "$EDITION" "${RUSTC_OPTS[@]+${RUSTC_OPTS[@]}}" "$LIB_SRC" -o "$LL.ll"

echo "  [2/5] opt -load-pass-plugin"
opt -S -load-pass-plugin="$PLUGIN" -passes="$PASSES" \
    "$LL.ll" -o "$LL.obf.ll" 2>"$LL.opt.err" || {
      sed 's/^/        /' "$LL.opt.err"; die "opt failed"; }

echo "  [3/5] llc -filetype=obj"
llc -filetype=obj "$LL.obf.ll" -o "$LL.obf.o"

echo "  [4/5] ar"
LIBNAME="lib${BASE}_obf.a"
ar rcs "$WORKDIR/$LIBNAME" "$LL.obf.o"

echo "  [5/5] rustc link"
rustc --edition "$EDITION" -C "opt-level=$OPT_LEVEL" "${RUSTC_OPTS[@]+${RUSTC_OPTS[@]}}" \
      "$DRIVER_SRC" -L "$WORKDIR" -l "static=${BASE}_obf" -o "$OUTPUT"

# growth report
ORIG_LINES=$(wc -l < "$LL.ll" | tr -d ' ')
OBF_LINES=$(wc -l < "$LL.obf.ll" | tr -d ' ')
ORIG_SIZE=$(wc -c < "$LL.obf.o" | tr -d ' ')
echo "  IR lines : $ORIG_LINES -> $OBF_LINES"
echo "  object   : $ORIG_SIZE bytes"

# ------------------------------------------------------------------- verify
if [ "$VERIFY" = 1 ]; then
  if [ -z "$INPUT" ]; then
    echo "  -- verify skipped: --verify needs a single input program"
  else
    echo "  -- building unobfuscated reference for comparison"
    REF="$WORKDIR/$BASE.ref"
    rustc -C "opt-level=$OPT_LEVEL" --edition "$EDITION" "$INPUT" -o "$REF"
    EXPECTED=$("$REF" 2>&1) || true
    ACTUAL=$("$OUTPUT" 2>&1) || true
    if [ "$EXPECTED" = "$ACTUAL" ]; then
      echo "  -- outputs match: $ACTUAL"
    else
      echo "  -- MISMATCH"
      echo "     reference : $EXPECTED"
      echo "     obfuscated: $ACTUAL"
      [ "${CLEAN_WORKDIR:-0}" = 1 ] && rm -rf "$WORKDIR"
      exit 1
    fi
  fi
fi

[ "${CLEAN_WORKDIR:-0}" = 1 ] && rm -rf "$WORKDIR"
echo "  done: $OUTPUT"