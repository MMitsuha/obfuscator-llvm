cmake_minimum_required(VERSION 3.20)

project(llvm-obfuscator)

find_package(LLVM PATHS "${LLVM_DIR}" REQUIRED CONFIG NO_DEFAULT_PATH)

message(STATUS "Found LLVM ${LLVM_PACKAGE_VERSION}")
message(STATUS "Using LLVMConfig.cmake in: ${LLVM_DIR}")

include_directories(${LLVM_INCLUDE_DIRS})
separate_arguments(LLVM_DEFINITIONS_LIST NATIVE_COMMAND ${LLVM_DEFINITIONS})
add_definitions(${LLVM_DEFINITIONS_LIST})
link_directories(${LLVM_LIBRARY_DIRS})

message(STATUS "LLVM includes: ${LLVM_INCLUDE_DIRS}")
message(STATUS "LLVM definitions: ${LLVM_DEFINITIONS_LIST}")
message(STATUS "LLVM libraries: ${LLVM_LIBRARY_DIRS}")

message(STATUS "LLVM Config: ASSERTIONS:${LLVM_ENABLE_ASSERTIONS}, "
               "EH:${LLVM_ENABLE_EH}, RTTI:${LLVM_ENABLE_RTTI}")

# A pass plugin must be built with the same language/ABI settings as the LLVM
# it is loaded into, otherwise the host and the plugin disagree on things like
# name mangling, exception handling and type info layout. LLVM 18 and newer
# require C++17, and newer LLVMs still require C++14 for out-of-tree builds.
if(LLVM_PACKAGE_VERSION VERSION_GREATER_EQUAL 18.0)
  set(CMAKE_CXX_STANDARD 17)
else()
  # Depends on how clang was compiled, by default it's set to C++14
  # https://llvm.org/docs/CMake.html#rarely-used-cmake-variables
  set(CMAKE_CXX_STANDARD 14)
endif()
set(CMAKE_CXX_STANDARD_REQUIRED ON)

if (LLVM_ENABLE_LIBCXX)
  set(CMAKE_CXX_FLAGS "${CMAKE_CXX_FLAGS} -stdlib=libc++")
endif()

if(NOT LLVM_ENABLE_RTTI)
  set(CMAKE_CXX_FLAGS "${CMAKE_CXX_FLAGS} -fno-rtti")
endif()

set(CMAKE_CXX_FLAGS "${CMAKE_CXX_FLAGS} -Wall -Wextra -Wno-unused-parameter")

# ---------------------------------------------------------------------------
# AES stub (string-encryption / VM-bytecode runtime)
# ---------------------------------------------------------------------------
# strenc and vm(encBytecode=1) link a small AES-CTR/ChaCha20 decryption stub
# into the target module. The stub is compiled to LLVM bitcode by clang and
# embedded as a C array (aes_stub_bc.inc) that the passes parse and link at
# runtime. Same prerequisites as upstream xollvm: a clang and python3.
#
# A standalone (loadable-plugin) build has no in-tree clang target, so an
# external clang is always used here. Prefer the clang that ships with the
# LLVM we build against when one is around.
if(NOT DEFINED AES_STUB_TARGET)
  set(AES_STUB_TARGET "${LLVM_HOST_TRIPLE}")
endif()

find_program(OBF_AES_CLANG_EXE
  NAMES clang clang-23 clang-22 clang-21 clang-20 clang-19
  HINTS "${LLVM_TOOLS_BINARY_DIR}" "${LLVM_LIBRARY_DIRS}/../bin"
  DOC "clang used to compile the AES stub to LLVM bitcode")
if(NOT OBF_AES_CLANG_EXE)
  message(FATAL_ERROR
    "aes stub: no clang found. Install LLVM's clang (or set -DOBF_AES_CLANG_EXE=/path/to/clang).")
endif()
message(STATUS "AES stub compiler: ${OBF_AES_CLANG_EXE}")
# Variable names expected by src/aes_stub/CMakeLists.txt (upstream xollvm).
set(_AES_CLANG_EXE "${OBF_AES_CLANG_EXE}")
set(_AES_CLANG_DEP "")

find_package(Python3 COMPONENTS Interpreter REQUIRED)
add_subdirectory(src/aes_stub)

# ---------------------------------------------------------------------------
# rdtscStretch (anti-decompiler technique)
# ---------------------------------------------------------------------------
# Requires LLVM's generated X86 intrinsic headers. Installed LLVM ships them;
# target-limited SDK builds may not, in which case the technique is off.
# (Plain EXISTS check: check_include_file_cxx's try_compile does not inherit
# include_directories().)
set(OBF_HAVE_INTRINSICS_X86 OFF)
foreach(_inc_dir IN LISTS LLVM_INCLUDE_DIRS)
  if(EXISTS "${_inc_dir}/llvm/IR/IntrinsicsX86.h")
    set(OBF_HAVE_INTRINSICS_X86 ON)
  endif()
endforeach()
option(OBF_ENABLE_RDTSC_STRETCH "Build the x86 rdtscStretch technique"
       ${OBF_HAVE_INTRINSICS_X86})
add_compile_definitions(OBF_ENABLE_RDTSC_STRETCH=$<BOOL:${OBF_ENABLE_RDTSC_STRETCH}>)
if(NOT OBF_ENABLE_RDTSC_STRETCH)
  message(STATUS "rdtscStretch disabled (llvm/IR/IntrinsicsX86.h not found)")
endif()

# ---------------------------------------------------------------------------
# Sources
# ---------------------------------------------------------------------------
# The plugin body is the xollvm engine (merged into this repository), plus the
# obfuscator-llvm legacy compatibility layer (registration/LegacyCompat.cpp).
# Sources are grouped by subsystem:
#   support/    shared infrastructure (RNG, opaque predicates, reporting, ...)
#   pipeline/   config / options / annotation analysis / pass orchestration
#   passes/     the obfuscation transformations themselves
#   adecomp/    anti-decompiler techniques (adec)
#   vm/         code virtualisation engine (VMPass*)
#   registration/ plugin entry point + legacy workflow compat layer
set(OBF_SOURCES
  # --- support: shared infrastructure ---
  src/support/Utils.cpp
  src/support/OpaqueUtils.cpp
  src/support/MBAUtils.cpp
  src/support/ObfDebug.cpp
  src/support/ObfMetrics.cpp
  src/support/ObfReport.cpp
  src/support/EHUtils.cpp
  src/support/TargetCompat.cpp

  # --- pipeline: config / options / analysis / orchestration ---
  src/pipeline/ObfuscationPipeline.cpp
  src/pipeline/ObfuscationConfig.cpp
  src/pipeline/ObfuscationOptions.cpp
  src/pipeline/ObfuscationAnnotationAnalysis.cpp
  src/pipeline/FunctionObfContextAnalysis.cpp

  # --- passes: the obfuscation transformations ---
  src/passes/Substitution.cpp
  src/passes/BogusControlFlow.cpp
  src/passes/SplitBasicBlock.cpp
  src/passes/Flattening.cpp
  src/passes/MBAObfuscation.cpp
  src/passes/ConstantEncryption.cpp
  src/passes/SemanticDiffusion.cpp
  src/passes/FunctionMerging.cpp
  src/passes/StringEncryption.cpp
  src/passes/VirtualCall.cpp
  src/passes/AntiDecompiler.cpp
  src/passes/AntiOptimizationShield.cpp

  # --- adecomp: anti-decompiler techniques ---
  src/adecomp/ArchBackend.cpp
  src/adecomp/Arch_X86_64.cpp
  src/adecomp/Arch_AArch64.cpp
  src/adecomp/GadgetPool.cpp
  src/adecomp/Technique.cpp
  src/adecomp/Tech_AsmGadgets.cpp
  src/adecomp/Tech_IndirectBr.cpp
  src/adecomp/Tech_DeadDecoy.cpp
  src/adecomp/Tech_StackPollution.cpp
  src/adecomp/Tech_CallTrampoline.cpp
  src/adecomp/Tech_AliasConfusion.cpp
  src/adecomp/Tech_FakeLoop.cpp
  src/adecomp/Tech_ConstLaunder.cpp

  # --- vm: code virtualisation engine ---
  src/vm/VMPass.cpp
  src/vm/VMPass_Emitter.cpp
  src/vm/VMPass_Verifier.cpp
  src/vm/VMPass_Impl.cpp
  src/vm/VMPass_AntiDebug.cpp
  src/vm/VMPass_Crypto.cpp
  src/vm/VMPass_Dispatch.cpp
  src/vm/VMPass_Handlers.cpp
  src/vm/VMPass_Harden.cpp
  src/vm/VMPass_Nested.cpp
  src/vm/VMPass_Wrapper.cpp
  src/vm/VMPass_AggNorm.cpp
  src/vm/VMPass_Decoys.cpp

  # Registration entry point (getObfuscatorPluginInfo / llvmGetPassPluginInfo)
  # and the legacy-workflow compatibility layer.
  src/registration/PluginEntry.cpp
  src/registration/LegacyCompat.cpp
)

if(OBF_ENABLE_RDTSC_STRETCH)
  list(APPEND OBF_SOURCES src/adecomp/Tech_RdtscStretch.cpp)
endif()

# ---------------------------------------------------------------------------
# Target
# ---------------------------------------------------------------------------
add_library(LLVMObfuscator SHARED ${OBF_SOURCES})

# The module's own headers (include/llvm/Transforms/Obfuscator/**) and the
# generated AES bitcode header (build/src/aes_stub/aes_stub_bc.inc).
target_include_directories(LLVMObfuscator PRIVATE
  ${CMAKE_SOURCE_DIR}/include
  ${CMAKE_SOURCE_DIR}/src
  ${CMAKE_CURRENT_BINARY_DIR}/src/aes_stub)

# The AES stub .inc must be generated before any source that includes it is
# compiled.
add_dependencies(LLVMObfuscator aes_stub_inc)

# Pick the LLVM libraries to link against.
#
# Some distributions (Homebrew among them) ship *both* static archives and a
# single umbrella shared library, and their CMake exports mark LLVMCore & co.
# as STATIC IMPORTED. Linking the plugin against those archives while the host
# tool (opt / clang) runs out of libLLVM.dylib puts two independent copies of
# LLVM's global state in one process. Analysis pass keys and the pass registry
# are address-based globals, so a lookup performed through the plugin's copy
# silently misses the host's and crashes -- LowerSwitchPass::run is one of the
# first things to hit it. Prefer the shared library whenever it is there, and
# only fall back to the individual components for source builds.
set(LLVM_OBFUSCATOR_LIBS)
find_library(LLVM_OBFUSCATOR_LLVM_SHARED
  NAMES LLVM
  HINTS ${LLVM_LIBRARY_DIRS}
  NO_DEFAULT_PATH)

if(LLVM_OBFUSCATOR_LLVM_SHARED)
  message(STATUS "Linking against shared ${LLVM_OBFUSCATOR_LLVM_SHARED}")
  list(APPEND LLVM_OBFUSCATOR_LIBS "${LLVM_OBFUSCATOR_LLVM_SHARED}")
else()
  message(STATUS "No shared libLLVM found, linking against LLVM components")
  # The component list covers what the engine references:
  #   LLVMTransformUtils -- LowerSwitchPass (flattening), CloneFunction*,
  #                         PromoteMemToReg, BasicBlockUtils, ...
  #   LLVMLinker         -- llvm::Linker (strenc / VM AES-stub linking)
  #   LLVMBitReader      -- BitcodeReader (same)
  #   LLVMIPO / LLVMScalarOpts -- Transforms/IPO.h, Transforms/Scalar.h
  list(APPEND LLVM_OBFUSCATOR_LIBS
    LLVMCore
    LLVMSupport
    LLVMAnalysis
    LLVMTransformUtils
    LLVMLinker
    LLVMBitReader
    LLVMIPO
    LLVMScalarOpts)
endif()

target_link_libraries(LLVMObfuscator ${LLVM_OBFUSCATOR_LIBS})

option(BUILD_DUMMY "Build dummy plugin" OFF)
if(BUILD_DUMMY)
  add_library(LLVMDummy SHARED src/Dummy.cpp)
  target_include_directories(LLVMDummy PRIVATE ${CMAKE_SOURCE_DIR}/src)
  target_link_libraries(LLVMDummy ${LLVM_OBFUSCATOR_LIBS})
endif(BUILD_DUMMY)