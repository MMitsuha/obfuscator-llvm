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

add_library(LLVMObfuscator SHARED src/Plugin.cpp)

target_include_directories(LLVMObfuscator PRIVATE ${CMAKE_SOURCE_DIR}/src)
target_include_directories(LLVMObfuscator PRIVATE ${CMAKE_CURRENT_BINARY_DIR})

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
  # LLVMTransformUtils provides LowerSwitchPass, which the flattening pass
  # relies on before it can rewrite a function's control flow.
  list(APPEND LLVM_OBFUSCATOR_LIBS
    LLVMCore
    LLVMSupport
    LLVMAnalysis
    LLVMTransformUtils)
endif()

target_link_libraries(LLVMObfuscator ${LLVM_OBFUSCATOR_LIBS})

option(BUILD_DUMMY "Build dummy plugin" OFF)
if(BUILD_DUMMY)
  add_library(LLVMDummy SHARED src/Dummy.cpp)
  target_include_directories(LLVMDummy PRIVATE ${CMAKE_SOURCE_DIR}/src)
  target_link_libraries(LLVMDummy ${LLVM_OBFUSCATOR_LIBS})
endif(BUILD_DUMMY)

add_subdirectory(src/utils)

add_subdirectory(src/bogus)
add_subdirectory(src/flattening)
add_subdirectory(src/split)
add_subdirectory(src/substitution)