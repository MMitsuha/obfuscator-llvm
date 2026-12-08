//===-- LegacyCompat.h - obfuscator-llvm legacy workflow compat -*- C++ -*-===//
//
// Compatibility surface that keeps the classic obfuscator-llvm invocation
// styles working on top of the annotation-driven xollvm engine:
//
//   * the four classic pass names (-passes=bogus, substitution,
//     split-basic-blocks, flattening),
//   * every xollvm pass ID / alias as a directly-runnable named pass
//     (-passes=mba, -passes=vm, ...),
//   * the six LLVM_OBF_*_PASSES environment variables re-attached at the same
//     PassBuilder extension points the classic plugin used,
//   * the legacy -bcf_prob / -bcf_loop / -split_num / -sub_loop options.
//
// Mechanism: requesting a legacy/named pass publishes a global pass-spec
// override (see setObfGlobalSpecOverride in
// ObfuscationAnnotationAnalysis.h). When passes are injected straight into a
// pipeline, ObfuscationAnnotationAnalysis never runs; the override lets the
// per-function config lookup synthesize the same module-wide configuration
// the classic passes had unconditionally. Annotation-driven usage
// (-passes=obfuscation, OBF() macros, -obf-all) is unaffected: the override
// stays empty unless a legacy name or environment variable is used.
//
//===----------------------------------------------------------------------===//

#ifndef LLVM_TRANSFORMS_OBFUSCATOR_LEGACYCOMPAT_H
#define LLVM_TRANSFORMS_OBFUSCATOR_LEGACYCOMPAT_H

namespace llvm {

class PassBuilder;

/// Register the legacy compatibility surface (named passes + environment
/// variable hooks + legacy options) on \p PB. Called from
/// registerObfuscatorPasses() in PluginEntry.cpp, after the canonical
/// ObfPasses.inc registrations.
void registerLegacyCompatPasses(PassBuilder &PB);

} // namespace llvm

#endif // LLVM_TRANSFORMS_OBFUSCATOR_LEGACYCOMPAT_H