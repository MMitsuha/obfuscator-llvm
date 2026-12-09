//===-- LegacyCompat.cpp - obfuscator-llvm legacy workflow compat -*- C++ -*-===//
//
// See LegacyCompat.h for the surface this file restores on top of the
// annotation-driven engine. The classic plugin (which this repository started
// as a port of) drove its four passes through:
//
//   opt -load-pass-plugin=... -passes="bogus,substitution,split-basic-blocks,flattening"
//
//   export LLVM_OBF_SCALAROPTIMIZERLATE_PASSES="flattening, bogus, substitution"
//   clang -fpass-plugin=... ...
//
//   export LLVM_OBF_SEED=0x...          (deterministic obfuscation)
//   -bcf_prob / -bcf_loop / -split_num / -sub_loop   (per-pass knobs)
//
// All of it maps onto the new engine here:
//
//   * every classic name and every xollvm pass ID/alias is registered as a
//     named pass; requesting one publishes the accumulated spec as the global
//     override, so the pass applies module-wide without annotations;
//   * the six environment variables are re-attached at the same extension
//     points (function-level EPs inject the passes directly; module-level EPs
//     wrap them in a ModuleToFunctionPassAdaptor -- the classic plugin
//     silently ignored those three, this makes them work);
//   * LLVM_OBF_SEED / LLVM_OBF_DEBUG_SEED are consumed by
//     computeModuleSeed()/run() in ObfuscationAnnotationAnalysis.cpp;
//   * the legacy knobs are re-registered as cl::opts and folded into the
//     published spec (with the classic defaults, so -passes=split-basic-blocks
//     keeps splitting twice per block unless -split_num says otherwise).
//
//===----------------------------------------------------------------------===//

#include "LegacyCompat.h"

#include "llvm/ADT/SmallVector.h"
#include "llvm/ADT/StringRef.h"
#include "llvm/Config/llvm-config.h" // LLVM_VERSION_MAJOR
#include "llvm/IR/PassManager.h"
#include "llvm/Passes/OptimizationLevel.h"
#include "llvm/Passes/PassBuilder.h"
#include "llvm/Support/CommandLine.h"
#include "llvm/Support/raw_ostream.h"

#include "llvm/Transforms/Obfuscator/AntiDecompiler.h"
#include "llvm/Transforms/Obfuscator/AntiOptimizationShield.h"
#include "llvm/Transforms/Obfuscator/BogusControlFlow.h"
#include "llvm/Transforms/Obfuscator/ConstantEncryption.h"
#include "llvm/Transforms/Obfuscator/Flattening.h"
#include "llvm/Transforms/Obfuscator/FunctionMerging.h"
#include "llvm/Transforms/Obfuscator/MBAObfuscation.h"
#include "llvm/Transforms/Obfuscator/ObfRepairSSA.h"
#include "llvm/Transforms/Obfuscator/ObfuscationAnnotationAnalysis.h"
#include "llvm/Transforms/Obfuscator/PassIds.h"
#include "llvm/Transforms/Obfuscator/SemanticDiffusion.h"
#include "llvm/Transforms/Obfuscator/SplitBasicBlock.h"
#include "llvm/Transforms/Obfuscator/StringEncryption.h"
#include "llvm/Transforms/Obfuscator/Substitution.h"
#include "llvm/Transforms/Obfuscator/Utils.h"
#include "llvm/Transforms/Obfuscator/VMPass.h"
#include "llvm/Transforms/Obfuscator/VirtualCall.h"

#include <cstdlib>
#include <string>
#include <vector>

using namespace llvm;

namespace {

// ---------------------------------------------------------------------------
// Legacy command line options (same names, defaults and meanings as the
// classic plugin's -bcf_prob / -bcf_loop / -split_num / -sub_loop).
// ---------------------------------------------------------------------------
cl::opt<int> LegacyBcfProb("bcf_prob",
    cl::desc("Choose the probability [%] each basic block will be obfuscated "
             "by the bogus/bcf pass"),
    cl::value_desc("probability rate"), cl::init(30));

cl::opt<int> LegacyBcfLoop("bcf_loop",
    cl::desc("Choose how many times the bogus/bcf pass loops on a function"),
    cl::value_desc("number of times"), cl::init(1));

cl::opt<int> LegacySplitNum("split_num",
    cl::desc("Split each basic block <split_num> times "
             "(split-basic-blocks/split pass)"),
    cl::value_desc("number"), cl::init(2));

cl::opt<int> LegacySubLoop("sub_loop",
    cl::desc("Choose how many times the substitution pass loops on a "
             "function"),
    cl::value_desc("number of times"), cl::init(1));

// ---------------------------------------------------------------------------
// Name resolution: requested -passes / env-var name -> canonical pass ID.
// ---------------------------------------------------------------------------

// Module-only IDs are handled by the module-pass callback (or, for fmerge and
// the diagnostics, by the ObfPasses.inc registrations in PluginEntry.cpp).
bool isModuleOnlyPassId(StringRef Canon) {
  return Canon == "strenc" || Canon == "fmerge";
}

// Maps the classic obfuscator-llvm names onto xollvm IDs, then normalizes
// through the annotation parser's alias table. Returns "" for unknown names.
std::string legacyCanonId(StringRef Name) {
  std::string S = llvm::obf::normalizePassId(Name);
  if (S == "bogus")
    return "bcf";
  if (S == "split-basic-blocks")
    return "split";
  if (!llvm::obf::isKnownCanonicalPassId(S))
    return "";
  // aes_stub is linked automatically by strenc/vm(encBytecode=1); it is not
  // user-callable (see docs/USER.md).
  if (S == "aes_stub")
    return "";
  return S;
}

// ---------------------------------------------------------------------------
// Accumulated global spec.
// ---------------------------------------------------------------------------
struct LegacySpec {
  std::vector<std::string> Ids; // canonical IDs, request order, deduplicated

  void Add(StringRef Canon) {
    for (const auto &Id : Ids)
      if (Id == Canon)
        return;
    Ids.push_back(Canon.str());
  }

  // Renders the spec, folding in the legacy knobs. The fold uses the option
  // *values* (not occurrence counts), so a bare -passes=split-basic-blocks
  // reproduces the classic default of 2 splits per block; -split_num=N (or
  // the equivalent -mllvm form under clang) overrides it.
  std::string Text() const {
    std::string Out;
    for (const auto &Id : Ids) {
      if (!Out.empty())
        Out += ",";
      if (Id == "bcf") {
        Out += "bcf(prob=" + std::to_string(LegacyBcfProb.getValue()) +
               ",loop=" + std::to_string(LegacyBcfLoop.getValue()) + ")";
      } else if (Id == "split") {
        Out += "split(num=" + std::to_string(LegacySplitNum.getValue()) + ")";
      } else if (Id == "substitution") {
        Out += "substitution(loop=" + std::to_string(LegacySubLoop.getValue()) +
               ")";
      } else {
        Out += Id;
      }
    }
    return Out;
  }

  void Publish() { setObfGlobalSpecOverride(Text()); }
};

LegacySpec gLegacySpec;

// ---------------------------------------------------------------------------
// Pass instantiation.
// ---------------------------------------------------------------------------

// The driver marks vm with NeedsSSARepair (it restructures the CFG
// aggressively); replicate that when vm runs as a bare named pass.
class LegacyVMWithRepairPass : public PassInfoMixin<LegacyVMWithRepairPass> {
public:
  PreservedAnalyses run(Function &F, FunctionAnalysisManager &AM) {
    // The VM synthesizes engine/handler functions tagged "obf-generated"
    // mid-run, and on LLVM 23 the function-pass adaptor visits functions
    // appended during the same iteration -- without this guard the engine
    // itself would be fed back through the VM (the module driver early-returns
    // on these; mirror it here).
    if (llvm::obf::isObfGenerated(F))
      return PreservedAnalyses::all();
    PreservedAnalyses PA = VMPass().run(F, AM);
    if (!PA.areAllPreserved())
      PA = llvm::obf::ObfRepairSSAFunctionPass("vm").run(F, AM);
    return PA;
  }
  static bool isRequired() { return true; }
};

// Adds a directly-runnable instance of a canonical function-level pass ID to
// \p FPM. Module-only IDs are rejected here (they have their own callback).
void addLegacyFunctionPass(FunctionPassManager &FPM, StringRef Canon) {
  if (isModuleOnlyPassId(Canon))
    return;
  if (Canon == "constenc")
    FPM.addPass(ConstEncPass());
  else if (Canon == "mba")
    FPM.addPass(MBAPass());
  else if (Canon == "substitution")
    FPM.addPass(SubstitutionPass());
  else if (Canon == "vcall")
    FPM.addPass(VirtualCallPass());
  else if (Canon == "split")
    FPM.addPass(SplitBasicBlockPass());
  else if (Canon == "sdiff")
    FPM.addPass(SemanticDiffusionPass());
  else if (Canon == "bcf")
    FPM.addPass(BogusControlFlowPass());
  else if (Canon == "flattening")
    FPM.addPass(FlatteningPass());
  else if (Canon == "shield")
    FPM.addPass(AntiOptimizationShieldPass());
  else if (Canon == "adec")
    FPM.addPass(AntiDecompilerPass());
  else if (Canon == "vm")
    FPM.addPass(LegacyVMWithRepairPass());
}

// Splits a comma-separated list (the classic LLVM_OBF_*_PASSES format) and
// registers each recognized name.
void addPassesFromList(FunctionPassManager &FPM, StringRef List) {
  SmallVector<StringRef> Names;
  List.split(Names, ',', -1, false);
  for (StringRef Name : Names) {
    Name = Name.trim();
    if (Name.empty())
      continue;
    std::string Canon = legacyCanonId(Name);
    if (Canon.empty() || isModuleOnlyPassId(Canon))
      continue; // unknown / module-only: skipped, as the classic plugin did
    gLegacySpec.Add(Canon);
    gLegacySpec.Publish();
    if (Canon == "vm") {
      // vm appends engine/handler functions to the module while it runs.
      // At a function-level insertion point it lands inside clang's
      // devirt<4> CGSCC pipeline, where those appended functions invalidate
      // the LazyCallGraph and clang crashes in
      // updateCGAndAnalysisManagerForPass -- reproduced on any TU where vm
      // virtualises at least one function (fio's crc/*.c table-driven
      // loops; a bare arithmetic function survives, so the crash is
      // shape-dependent and not worth chasing further). The module-level
      // points -- LLVM_OBF_PIPELINESTART_PASSES and the obfuscation driver
      // (-enable-obfuscation / -obf-all) -- are vm's supported home; the
      // named `opt -passes=vm` path is unaffected (no CGSCC there).
      static bool Warned = false;
      if (!Warned) {
        Warned = true;
        errs() << "obf-compat: warning: 'vm' requested through a "
                  "function-level LLVM_OBF_*_PASSES hook was skipped -- "
                  "virtualisation appends functions while it runs, which is "
                  "unsafe inside clang's CGSCC optimization pipeline. Use "
                  "LLVM_OBF_PIPELINESTART_PASSES=vm (module level) or "
                  "-mllvm -enable-obfuscation -mllvm -obf-all=vm instead.\n";
      }
      continue;
    }
    addLegacyFunctionPass(FPM, Canon);
  }
}

StringRef getEnvVar(const std::string &Key) {
  const char *Value = std::getenv(Key.c_str());
  return Value == nullptr ? StringRef() : StringRef(Value);
}

// One LLVM_OBF_<Suffix>_PASSES environment variable, injected at a function
// extension point.
void addPassesFromEnvVarFPM(FunctionPassManager &FPM, StringRef Suffix) {
  addPassesFromList(FPM, getEnvVar("LLVM_OBF_" + Suffix.str() + "_PASSES"));
}

// One LLVM_OBF_<Suffix>_PASSES environment variable, injected at a module
// extension point: function passes are wrapped in a module-to-function
// adaptor so they still run over every function at that point.
void addPassesFromEnvVarMPM(ModulePassManager &MPM, StringRef Suffix) {
  StringRef List = getEnvVar("LLVM_OBF_" + Suffix.str() + "_PASSES");
  SmallVector<StringRef> Names;
  List.split(Names, ',', -1, false);
  for (StringRef Name : Names) {
    Name = Name.trim();
    if (Name.empty())
      continue;
    std::string Canon = legacyCanonId(Name);
    if (Canon.empty())
      continue;
    gLegacySpec.Add(Canon);
    gLegacySpec.Publish();
    if (Canon == "strenc") {
      MPM.addPass(StringEncryptionPass());
    } else if (Canon == "fmerge") {
      // Already registered as a named module pass via ObfPasses.inc; running
      // it here as well is what the environment asked for.
      MPM.addPass(FunctionMergingPass());
    } else {
      FunctionPassManager FPM;
      addLegacyFunctionPass(FPM, Canon);
      MPM.addPass(createModuleToFunctionPassAdaptor(std::move(FPM)));
    }
  }
}

} // namespace

void llvm::registerLegacyCompatPasses(PassBuilder &PB) {
  // Named function passes: -passes=<classic name | xollvm ID | alias>.
  PB.registerPipelineParsingCallback(
      [](StringRef Name, FunctionPassManager &FPM,
         ArrayRef<PassBuilder::PipelineElement>) {
        std::string Canon = legacyCanonId(Name);
        if (Canon.empty() || isModuleOnlyPassId(Canon))
          return false;
        gLegacySpec.Add(Canon);
        gLegacySpec.Publish();
        addLegacyFunctionPass(FPM, Canon);
        return true;
      });

  // Named module passes: strenc (fmerge and the diagnostic passes are already
  // registered through ObfPasses.inc in PluginEntry.cpp).
  PB.registerPipelineParsingCallback(
      [](StringRef Name, ModulePassManager &MPM,
         ArrayRef<PassBuilder::PipelineElement>) {
        if (legacyCanonId(Name) != "strenc")
          return false;
        gLegacySpec.Add("strenc");
        gLegacySpec.Publish();
        MPM.addPass(StringEncryptionPass());
        return true;
      });

  // Legacy environment-variable hooks, at the same extension points as the
  // classic plugin.
  PB.registerPeepholeEPCallback(
      [](FunctionPassManager &FPM, OptimizationLevel) {
        addPassesFromEnvVarFPM(FPM, "PEEPHOLE");
      });

  PB.registerScalarOptimizerLateEPCallback(
      [](FunctionPassManager &FPM, OptimizationLevel) {
        addPassesFromEnvVarFPM(FPM, "SCALAROPTIMIZERLATE");
      });

  PB.registerVectorizerStartEPCallback(
      [](FunctionPassManager &FPM, OptimizationLevel) {
        addPassesFromEnvVarFPM(FPM, "VECTORIZERSTART");
      });

  PB.registerPipelineStartEPCallback(
      [](ModulePassManager &MPM, OptimizationLevel) {
        addPassesFromEnvVarMPM(MPM, "PIPELINESTART");
      });

  // NOTE: since LLVM 23 these two callbacks also receive the
  // ThinOrFullLTOPhase; the engine supports LLVM 22 and 23, so select the
  // signature per version (the classic plugin's Plugin.cpp used the 23+ form
  // unconditionally).
#if LLVM_VERSION_MAJOR >= 23
  PB.registerPipelineEarlySimplificationEPCallback(
      [](ModulePassManager &MPM, OptimizationLevel, ThinOrFullLTOPhase) {
        addPassesFromEnvVarMPM(MPM, "PIPELINEEARLYSIMPLIFICATION");
      });

  PB.registerOptimizerLastEPCallback(
      [](ModulePassManager &MPM, OptimizationLevel, ThinOrFullLTOPhase) {
        addPassesFromEnvVarMPM(MPM, "OPTIMIZERLASTEP");
      });
#else
  PB.registerPipelineEarlySimplificationEPCallback(
      [](ModulePassManager &MPM, OptimizationLevel) {
        addPassesFromEnvVarMPM(MPM, "PIPELINEEARLYSIMPLIFICATION");
      });

  PB.registerOptimizerLastEPCallback(
      [](ModulePassManager &MPM, OptimizationLevel) {
        addPassesFromEnvVarMPM(MPM, "OPTIMIZERLASTEP");
      });
#endif
}