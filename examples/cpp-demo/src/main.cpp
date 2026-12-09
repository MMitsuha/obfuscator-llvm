//! cpp-demo -- an obfuscation-friendly C++ target.
//!
//! A license-key validator: conditional branches, loops, a switch-heavy
//! dispatcher, virtual calls, string literals and integer arithmetic, so
//! every pass family in the plugin has material to work on.
//!
//! The OBF()/OBF_FN() macros (docs/obf_annotations.h) attach per-function
//! obfuscation specs. Only annotated functions are transformed -- main()
//! itself carries none, so the entry point stays readable:
//!
//!   mix()                mba, constenc    arithmetic + magic constants
//!   checksum()           bcf, split, sub  loops and branches
//!   classifyBand()       flattening       switch dispatch
//!   ParityValidator      vcall            direct calls via synthetic vtable
//!   LengthValidator      bcf, split       (more CFG material)
//!   printBanner()        strenc           string literals (module-wide)
//!   rootOfTrust()        vm               bytecode virtualisation
//!
//! Note on strenc: string literals are consumed at their use site (printf
//! arguments, the kBands table) and never returned across a function
//! boundary -- see the escape-analysis note in src/passes/
//! StringEncryption.cpp for why escaped literals are a known limitation.
//!
//! The macros are clang attributes: under gcc/msvc they expand to nothing,
//! so this same source builds unobfuscated everywhere.
//!
//! Build with ./build.sh (see README.md), or by hand:
//!
//!   clang++ -O2 -std=c++17 -I <repo>/docs \
//!       -fpass-plugin <repo>/build/libLLVMObfuscator.dylib \
//!       -mllvm -enable-obfuscation src/main.cpp -o cpp-demo

#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <string_view>
#include <vector>

#include "obf_annotations.h"

namespace {

// -------------------------------------------------------------------- mix
// Pure integer arithmetic. mba rewrites the operations into equivalent
// mixed boolean-arithmetic identities; constenc hides the magic constants
// behind runtime decrypt sequences.
OBF_FN("mba(prob=80), constenc(prob=70)")
std::uint32_t mix(std::uint32_t x, std::uint32_t round) {
  std::uint32_t h = x * 0x9E3779B9u ^ round * 0x85EBCA6Bu;
  h = ((h << 13) | (h >> 19)) + ((h << 7) | (h >> 25)); // rotl(13) + rotr(7)
  return h ^ (h >> 16);
}

// -------------------------------------------------------------- checksum
// A byte loop with a branchy inner loop. bcf wraps blocks in opaque
// predicates, split fragments the basic blocks, substitution lengthens the
// instruction sequences.
OBF_FN("bcf(prob=60), split(num=3), substitution(loop=2)")
std::uint32_t checksum(std::string_view key) {
  std::uint32_t acc = 0xCAFEBABEu;
  for (std::size_t i = 0; i < key.size(); ++i) {
    acc = mix(acc ^ static_cast<std::uint8_t>(key[i]),
              static_cast<std::uint32_t>(i));
    std::uint32_t j = 0;
    while (j < 4) {
      if (j & 1) {
        acc += j ^ (acc >> 3);
      } else {
        acc -= j & (acc >> 5);
      }
      ++j;
    }
  }
  return acc;
}

// --------------------------------------------------------- classifyBand
// Switch-heavy decision function. flattening rebuilds the CFG as a
// dispatcher-driven state machine with an opaque state variable and fake
// transitions injected. It returns a band *index*, not a string: literals
// returned across a function boundary are a strenc limitation (see the
// header comment), so the names live in kBands below and are consumed at
// the use site in main().
OBF_FN("flattening(opaque=1, fake=1)")
int classifyBand(std::uint32_t sum) {
  switch (sum % 6) {
    case 0:  return 0;
    case 1:  return 1;
    case 2:  return 2;
    case 3:  return 3;
    case 4:  return 4;
    default: return 5;
  }
}

// Band names for classifyBand(). Referenced only from this table, so
// strenc encrypts them in place and a module ctor decrypts before main --
// the persistent-global path, whose pointers stay valid everywhere.
static const char *const kBands[] = {"fold-even", "fold-odd", "prime-ish",
                                     "hash-band", "parity-mix", "wide-net"};

// ------------------------------------------------------------ validators
// A small hierarchy. ParityValidator::accepts() makes direct calls that
// vcall routes through a synthetic vtable (defeating devirtualisation);
// the virtual dispatch itself keeps the IR C++-flavoured.
struct Validator {
  virtual ~Validator() = default;
  virtual bool accepts(std::string_view key) const = 0;
};

class ParityValidator final : public Validator {
public:
  OBF("vcall(prob=100)")
  bool accepts(std::string_view key) const override {
    const std::uint32_t sum = checksum(key);
    switch (sum & 3) {
      case 0:  return (sum >> 8) == 0xBE;
      case 1:  return static_cast<std::uint64_t>(sum) * 3 > 1000;
      case 2:  return (sum >> 5) % 7 != 3;
      default: return (__builtin_popcount(sum) & 1) == 0;
    }
  }
};

class LengthValidator final : public Validator {
public:
  OBF("bcf(prob=40), split(num=2)")
  bool accepts(std::string_view key) const override {
    if (key.empty() || key.size() > 64)
      return false;
    const bool dashed = key.find('-') != std::string_view::npos;
    return dashed ? (key.size() % 2 == 1) : (key.size() % 4 == 0);
  }
};

// ----------------------------------------------------------- printBanner
// strenc is module-level: annotating this one function encrypts every
// string literal in the module. The runtime stub decrypts them lazily, so
// the output is unchanged -- but `strings` on the binary finds nothing.
OBF("strenc(minlen=6)")
void printBanner() {
  std::printf("cpp-demo license validator  [product: %s]\n",
              "OLLVM-DEMO-SECRET");
}

// ---------------------------------------------------------- rootOfTrust
// The flagship: pure integer arithmetic, no allocation, no calls -- the
// shape the bytecode VM virtualises best. (The VM safe-skips functions it
// cannot lift and leaves them native; correctness holds either way.)
OBF_FN("vm")
std::uint64_t rootOfTrust(std::uint32_t sum) {
  std::uint64_t acc = sum;
  for (std::uint32_t i = 0; i < 16; ++i) {
    acc = acc * 0x100000001B3ull + (acc >> 5);
    if (acc & 1) {
      acc ^= sum;
    } else {
      acc += i;
    }
  }
  return acc;
}

} // namespace

int main(int argc, char **argv) {
  std::vector<std::string> keys;
  for (int i = 1; i < argc; ++i)
    keys.emplace_back(argv[i]);
  if (keys.empty()) {
    keys = {"ABCD-1234-EFGH-5678", "x", "", "0123456789abcdef",
            "OLLVM-DEMO-SECRET"};
  }

  printBanner();

  ParityValidator parity;
  LengthValidator length;

  std::size_t accepted = 0;
  for (const std::string &key : keys) {
    const std::uint32_t sum = checksum(key);
    const std::uint64_t trust = rootOfTrust(sum);
    const bool ok = parity.accepts(key) && length.accepts(key);
    accepted += ok ? 1 : 0;
    std::printf("%24s  %-10s trust=%-20llu -> %s\n",
                ("[" + key + "]").c_str(), kBands[classifyBand(sum)],
                static_cast<unsigned long long>(trust),
                ok ? "VALID" : "invalid");
  }
  std::printf("total=%zu of %zu accepted\n", accepted, keys.size());
  return 0;
}