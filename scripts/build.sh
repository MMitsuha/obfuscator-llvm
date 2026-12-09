#!/usr/bin/env bash
#
# build.sh — configure and build the LLVM obfuscation plugin.
#
# Produces build/libLLVMObfuscator.dylib (macOS) or build/libLLVMObfuscator.so
# (elsewhere), the loadable pass plugin used with clang (-fpass-plugin=),
# opt (-load-pass-plugin=) and llc.
#
# Run ./scripts/build.sh --help for the full option list.

set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "$SCRIPT_DIR/.." && pwd)"
BUILD_DIR="$REPO_ROOT/build"
CMAKE="${CMAKE:-cmake}"

# ---------------------------------------------------------------------------
# Defaults / option parsing
# ---------------------------------------------------------------------------
BUILD_TYPE="Release"
LLVM_DIR_INPUT="${LLVM_DIR:-}"
JOBS="${CMAKE_BUILD_PARALLEL_LEVEL:-}"
DO_CLEAN=0
DUMMY="OFF"
RDTSC=""

usage() {
  cat <<'EOF'
build.sh — configure and build the LLVM obfuscation plugin
           (libLLVMObfuscator.dylib on macOS, .so elsewhere).

Usage: ./scripts/build.sh [options]

Options:
  -t, --build-type TYPE   Release (default) | Debug | RelWithDebInfo | MinSizeRel
      --llvm-dir DIR      Directory containing LLVMConfig.cmake
                          (auto-detected from LLVM_DIR / brew / llvm-config /
                           common install prefixes when unset)
  -j, --jobs N            Parallel build jobs (default: one per core)
      --clean             Wipe build/ before configuring
      --dummy             Also build the dummy test plugin (BUILD_DUMMY=ON)
      --rdtsc-stretch X   ON|OFF — override rdtscStretch technique detection
                          (default: ON when llvm/IR/IntrinsicsX86.h is present)
  -h, --help              Show this help and exit

Environment:
  LLVM_DIR                Same as --llvm-dir (the command line wins)
  CMAKE                   cmake executable (default: cmake)

Examples:
  ./scripts/build.sh                      # Release, auto-detected LLVM
  ./scripts/build.sh -t Debug --clean     # fresh Debug build
  ./scripts/build.sh --llvm-dir /opt/llvm/lib/cmake/llvm
EOF
}

while [ $# -gt 0 ]; do
  case "$1" in
    -t|--build-type)    BUILD_TYPE="$2"; shift 2 ;;
    --build-type=*)     BUILD_TYPE="${1#*=}"; shift ;;
    --llvm-dir)         LLVM_DIR_INPUT="$2"; shift 2 ;;
    --llvm-dir=*)       LLVM_DIR_INPUT="${1#*=}"; shift ;;
    -j|--jobs)          JOBS="$2"; shift 2 ;;
    --jobs=*)           JOBS="${1#*=}"; shift ;;
    --clean)            DO_CLEAN=1; shift ;;
    --dummy)            DUMMY="ON"; shift ;;
    --rdtsc-stretch)    RDTSC="$2"; shift 2 ;;
    --rdtsc-stretch=*)  RDTSC="${1#*=}"; shift ;;
    -h|--help)          usage; exit 0 ;;
    *) echo "build.sh: unknown option '$1' (try --help)" >&2; exit 2 ;;
  esac
done

log()  { printf '==> %s\n' "$*"; }
die()  { printf 'build.sh: error: %s\n' "$*" >&2; exit 1; }
have() { command -v "$1" >/dev/null 2>&1; }

# ---------------------------------------------------------------------------
# Sanity checks
# ---------------------------------------------------------------------------
have "$CMAKE" || die "cmake not found (set \$CMAKE or install cmake)"
[ -f "$REPO_ROOT/CMakeLists.txt" ] || die "no CMakeLists.txt at $REPO_ROOT"

# Default job count: one per logical core.
if [ -z "$JOBS" ]; then
  if have nproc;            then JOBS="$(nproc)"
  elif have sysctl;         then JOBS="$(sysctl -n hw.ncpu 2>/dev/null || echo 4)"
  elif have getconf;        then JOBS="$(getconf _NPROCESSORS_ONLN 2>/dev/null || echo 4)"
  else                          JOBS=4
  fi
fi

# ---------------------------------------------------------------------------
# Locate an LLVM installation
# ---------------------------------------------------------------------------
# Echoes the directory that contains LLVMConfig.cmake (or whose llvm/
# subdirectory does — find_package(LLVM CONFIG) accepts either).
find_llvm_dir() {
  local candidates=() c
  [ -n "$LLVM_DIR_INPUT" ] && candidates+=("$LLVM_DIR_INPUT")

  # Homebrew (macOS): `brew --prefix llvm`
  if have brew; then
    local prefix
    if prefix="$(brew --prefix llvm 2>/dev/null)" && [ -n "$prefix" ]; then
      candidates+=("$prefix/lib/cmake/llvm" "$prefix/lib/cmake")
    fi
  fi

  # llvm-config on PATH
  local lc
  if lc="$(command -v llvm-config 2>/dev/null)" && [ -n "$lc" ]; then
    local p
    if p="$("$lc" --prefix 2>/dev/null)" && [ -n "$p" ]; then
      candidates+=("$p/lib/cmake/llvm" "$p/lib/cmake")
    fi
  fi

  # Common fixed install prefixes
  candidates+=(
    /opt/homebrew/opt/llvm/lib/cmake/llvm
    /opt/homebrew/opt/llvm/lib/cmake
    /usr/local/opt/llvm/lib/cmake/llvm
    /usr/local/opt/llvm/lib/cmake
    /opt/llvm/lib/cmake/llvm
    /opt/llvm/lib/cmake
    /usr/lib/cmake/llvm
  )
  # Debian/Ubuntu style: /usr/lib/llvm-<NN>
  local d
  for d in /usr/lib/llvm-*; do
    [ -d "$d" ] && candidates+=("$d/lib/cmake/llvm" "$d/lib/cmake")
  done

  for c in "${candidates[@]}"; do
    [ -f "$c/LLVMConfig.cmake" ] && { printf '%s\n' "$c"; return 0; }
    [ -f "$c/llvm/LLVMConfig.cmake" ] && { printf '%s\n' "$c"; return 0; }
  done
  return 1
}

LLVM_DIR_RESOLVED="$(find_llvm_dir || true)"
if [ -z "$LLVM_DIR_RESOLVED" ]; then
  cat >&2 <<EOF
build.sh: error: could not locate an LLVM installation.

Tried: \$LLVM_DIR, --llvm-dir, 'brew --prefix llvm', llvm-config on PATH,
       /opt/homebrew/opt/llvm, /usr/local/opt/llvm, /opt/llvm, /usr/lib/llvm-*.

Install LLVM (e.g. \`brew install llvm\` on macOS) or pass its cmake directory:
  ./scripts/build.sh --llvm-dir /path/to/llvm/lib/cmake/llvm
EOF
  exit 1
fi

# Report the LLVM version for the log line.
LLVM_VERSION="?"
if have llvm-config; then
  LLVM_VERSION="$(llvm-config --version 2>/dev/null || echo '?')"
fi
log "LLVM cmake dir : $LLVM_DIR_RESOLVED"
log "LLVM version   : $LLVM_VERSION (host tools on PATH: $([ -n "$(command -v opt 2>/dev/null)" ] && echo yes || echo no))"

# ---------------------------------------------------------------------------
# Pick a generator
# ---------------------------------------------------------------------------
GENERATOR_ARGS=()
if have ninja; then
  GENERATOR_ARGS+=(-G Ninja)
  log "Generator     : Ninja"
else
  log "Generator     : Unix Makefiles (ninja not found)"
fi

# ---------------------------------------------------------------------------
# Stale build directory?  (e.g. the repository was moved/renamed)
# ---------------------------------------------------------------------------
if [ -f "$BUILD_DIR/CMakeCache.txt" ]; then
  cached_home="$(sed -n 's/^CMAKE_HOME_DIRECTORY:INTERNAL=//p' "$BUILD_DIR/CMakeCache.txt" | head -1)"
  if [ -n "$cached_home" ] && [ "$cached_home" != "$REPO_ROOT" ]; then
    log "build/ was configured from a different path ($cached_home);"
    log "reconfiguring from scratch (the repository moved or was renamed)."
    DO_CLEAN=1
  fi
fi

if [ "$DO_CLEAN" = "1" ] && [ -d "$BUILD_DIR" ]; then
  log "Cleaning $BUILD_DIR"
  rm -rf "$BUILD_DIR"
fi

# ---------------------------------------------------------------------------
# Configure
# ---------------------------------------------------------------------------
CMAKE_ARGS=(
  -S "$REPO_ROOT"
  -B "$BUILD_DIR"
  "${GENERATOR_ARGS[@]}"
  -DLLVM_DIR="$LLVM_DIR_RESOLVED"
  -DCMAKE_BUILD_TYPE="$BUILD_TYPE"
  -DBUILD_DUMMY="$DUMMY"
)
[ -n "$RDTSC" ] && CMAKE_ARGS+=("-DOBF_ENABLE_RDTSC_STRETCH=$RDTSC")

log "Configuring ($BUILD_TYPE) ..."
"$CMAKE" "${CMAKE_ARGS[@]}"

# ---------------------------------------------------------------------------
# Build
# ---------------------------------------------------------------------------
log "Building with $JOBS job(s) ..."
"$CMAKE" --build "$BUILD_DIR" -j "$JOBS"

# ---------------------------------------------------------------------------
# Report
# ---------------------------------------------------------------------------
case "$(uname -s)" in
  Darwin) PLUGIN="$BUILD_DIR/libLLVMObfuscator.dylib" ;;
  *)      PLUGIN="$BUILD_DIR/libLLVMObfuscator.so" ;;
esac

if [ -f "$PLUGIN" ]; then
  log "Done: $PLUGIN"
  cat <<EOF

  Use it with clang:
    clang -fpass-plugin=$PLUGIN ...
  or with opt:
    opt -load-pass-plugin=$PLUGIN -passes=obfuscation in.ll -o out.ll

  See README.md and docs/USER.md for the annotation grammar and options.
EOF
else
  die "build reported success but $PLUGIN is missing"
fi