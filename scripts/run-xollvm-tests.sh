#!/usr/bin/env bash
# Run the xollvm runtime test suite (tests/obf_runtime_tests.py and friends)
# against this repository's loadable plugin.
#
# The suite expects a toolchain with the obfuscator built in (its upstream CI
# builds a static extension). For a standalone plugin build we shim `opt` so
# every invocation loads build/libLLVMObfuscator.{dylib,so} through
# -load-pass-plugin; clang/clang++/llc are pass-through symlinks. The vendored
# test code stays untouched.
#
# Usage:
#   ./scripts/run-xollvm-tests.sh [suite args...]
#     ./scripts/run-xollvm-tests.sh --quick --seeds 1,2,3
#     ./scripts/run-xollvm-tests.sh --list
#
# Environment:
#   LLVM_BIN   LLVM toolchain dir          (default: /opt/homebrew/opt/llvm/bin)
#   OBF_PLUGIN pass plugin to load         (default: build/libLLVMObfuscator.*)
set -euo pipefail

REPO_ROOT="$(cd "$(dirname "$0")/.." && pwd)"
LLVM_BIN="${LLVM_BIN:-/opt/homebrew/opt/llvm/bin}"

PLUGIN="${OBF_PLUGIN:-$REPO_ROOT/build/libLLVMObfuscator.dylib}"
if [ ! -f "$PLUGIN" ]; then
  PLUGIN="${PLUGIN%.dylib}.so"
fi
if [ ! -f "$PLUGIN" ]; then
  echo "run-xollvm-tests: pass plugin not found (build it first, or set OBF_PLUGIN)" >&2
  exit 1
fi

for tool in clang llc; do
  [ -x "$LLVM_BIN/$tool" ] || { echo "run-xollvm-tests: $LLVM_BIN/$tool not found" >&2; exit 1; }
done

SHIM="$(mktemp -d)"
trap 'rm -rf "$SHIM"' EXIT
mkdir -p "$SHIM/bin"
ln -s "$LLVM_BIN/clang" "$SHIM/bin/clang"
if [ -x "$LLVM_BIN/clang++" ]; then
  ln -s "$LLVM_BIN/clang++" "$SHIM/bin/clang++"
else
  ln -s "$LLVM_BIN/clang" "$SHIM/bin/clang++"
fi
ln -s "$LLVM_BIN/llc" "$SHIM/bin/llc"

# opt shim: inject the plugin before every user-supplied argument. Plugin
# options (-obf-seed, -obf-verify, ...) parse fine after -load-pass-plugin.
cat >"$SHIM/bin/opt" <<EOF
#!/bin/sh
exec "$LLVM_BIN/opt" -load-pass-plugin="$PLUGIN" "\$@"
EOF
chmod +x "$SHIM/bin/opt"

exec python3 "$REPO_ROOT/tests/obf_runtime_tests.py" --build-dir "$SHIM" "$@"