#include "llvm/Transforms/Obfuscator/ObfuscationAnnotationAnalysis.h"
#include "llvm/ADT/Hashing.h"
#include "llvm/IR/Module.h"
#include "llvm/Transforms/Obfuscator/ObfuscationConfig.h"
#include "llvm/Transforms/Obfuscator/ObfuscationOptions.h"
#include "llvm/Transforms/Obfuscator/Rng.h"
#include "llvm/Support/CommandLine.h"
#include "llvm/Support/Format.h"
#include <cstdlib>
#include <random>


using namespace llvm;
static cl::opt<std::string> ObfAll(
    "obf-all", cl::desc("Override annotations with this pass specification for every defined function"),
    cl::init(""));
AnalysisKey ObfuscationAnnotationAnalysis::Key;

//===----------------------------------------------------------------------===//
// Global spec override (obfuscator-llvm legacy compatibility)
//
// Published by the registration layer (registration/LegacyCompat.cpp) when the
// user drives the plugin through the classic surface (-passes=<legacy name>,
// LLVM_OBF_*_PASSES environment variables). Consulted by run() below and by
// getObfFallbackCache() when no module-level analysis run precedes the passes.
//===----------------------------------------------------------------------===//
static std::string ObfGlobalSpecOverrideStorage;

void llvm::setObfGlobalSpecOverride(StringRef Spec) {
	ObfGlobalSpecOverrideStorage = Spec.str();
}

StringRef llvm::getObfGlobalSpecOverride() {
	return ObfGlobalSpecOverrideStorage;
}

uint64_t ObfuscationAnnotationCache::getFunctionSeed(const Function& F) const {
	// Stable across runs if ModuleSeed is stable.
	return llvm::obf::mix64(ModuleSeed ^ llvm::obf::fnv1a64(F.getName()) ^ 0x9E3779B97F4A7C15ull);
}

// The effective global specification, highest priority first:
//   1. -obf-all (user-facing cl::opt)
//   2. the legacy compatibility override (env vars / -passes=<legacy name>)
static StringRef effectiveGlobalSpec() {
	if (!ObfAll.empty())
		return ObfAll.getValue();
	return getObfGlobalSpecOverride();
}

static uint64_t computeModuleSeed(const Module& M) {
	if (ObfSeed.getNumOccurrences() > 0)
		return ObfSeed;
	// Legacy: LLVM_OBF_SEED environment variable (hex "0x..." or decimal), as
	// accepted by the classic obfuscator-llvm plugin.
	if (const char* Env = std::getenv("LLVM_OBF_SEED"); Env && Env[0]) {
		char* End = nullptr;
		uint64_t V = std::strtoull(Env, &End, 0);
		if (End != Env)
			return llvm::obf::mix64(V);
	}
	if (ObfDeterministic) {
		return llvm::obf::mix64(llvm::obf::fnv1a64(M.getModuleIdentifier()) ^ 0xD1B54A32D192ED03ull);
	}
	// Non-deterministic: OS entropy, mixed full-width so no draw's high bits
	// are discarded (the old shift-and-xor kept only ~16 bits of three draws).
	std::random_device rd;
	auto draw64 = [&] { return ((uint64_t)rd() << 32) | (uint64_t)rd(); };
	uint64_t s = llvm::obf::mix64(draw64());
	s = llvm::obf::mix64(s ^ draw64());
	return s;
}

//===----------------------------------------------------------------------===//
// Fallback cache synthesis (legacy compatibility)
//
// When passes are injected straight into a function pipeline (classic
// -passes=<name> / LLVM_OBF_*_PASSES workflow), no module pass ever runs
// ObfuscationAnnotationAnalysis, so the proxy has no cached result. Rather
// than making every pass no-op, synthesize a cache from the global spec
// override: every defined function gets the overridden config, with the same
// per-function seed derivation as the normal path.
//
// Thread local + keyed on (module identity, spec): rebuilt whenever either
// changes, so a process that sees several modules (e.g. LTO) stays correct.
//===----------------------------------------------------------------------===//
namespace {
	struct FallbackState {
		const Module* M = nullptr;
		std::string ModuleId;
		std::string Spec;
		ObfuscationAnnotationCache Cache;
		bool Valid = false;
	};
	thread_local FallbackState FB;
} // namespace

const ObfuscationAnnotationCache&
llvm::getObfFallbackCache(Function& F, FunctionAnalysisManager&) {
	StringRef Spec = effectiveGlobalSpec();
	if (Spec.empty()) {
		static const ObfuscationAnnotationCache Empty;
		return Empty;
	}

	Module& M = *F.getParent();
	StringRef ModuleId = M.getModuleIdentifier();
	if (!FB.Valid || FB.M != &M || FB.ModuleId != ModuleId || FB.Spec != Spec) {
		FB.Valid = true;
		FB.M = &M;
		FB.ModuleId = ModuleId.str();
		FB.Spec = Spec.str();
		FB.Cache = ObfuscationAnnotationCache();
		FB.Cache.ModuleSeed = computeModuleSeed(M);
		FB.Cache.AnnotationsInit = nullptr;

		ObfuscationConfig Cfg = AnnotationParser::parseAnnotationString(
			std::string("obf: ") + Spec.str());
		for (Function& Fn : M) {
			if (Fn.isDeclaration())
				continue;
			FB.Cache.PerFunction[&Fn] = Cfg;
		}
	}
	return FB.Cache;
}


ObfuscationAnnotationAnalysis::Result
ObfuscationAnnotationAnalysis::run(Module& M, ModuleAnalysisManager& MAM) {
	ObfuscationAnnotationCache Out;

	Out.ModuleSeed = computeModuleSeed(M);

	// Legacy: LLVM_OBF_DEBUG_SEED=y prints the resolved module seed (the old
	// plugin printed its cryptoutils seed the same way).
	if (const char* Dbg = std::getenv("LLVM_OBF_DEBUG_SEED");
	    Dbg && Dbg[0] == 'y') {
		outs() << "SEED = 0x" << format_hex(Out.ModuleSeed, 16) << "\n";
	}

	// Snapshot llvm.global.annotations initializer for content-based invalidation
	if (auto* GA = M.getGlobalVariable("llvm.global.annotations")) {
		Out.AnnotationsInit = GA->hasInitializer() ? GA->getInitializer() : nullptr;
	}
	else {
		Out.AnnotationsInit = nullptr;
	}

	ObfuscationConfig GlobalConfig;
	StringRef GlobalSpec = effectiveGlobalSpec();
	if (!GlobalSpec.empty())
		GlobalConfig = AnnotationParser::parseAnnotationString(
			std::string("obf: ") + GlobalSpec.str());
	for (Function& F : M) {
		if (F.isDeclaration())
			continue;

		ObfuscationConfig Cfg = GlobalSpec.empty()
			? AnnotationParser::parseAnnotations(&F)
			: GlobalConfig;
		if (!Cfg.passes.empty())
			Out.PerFunction[&F] = std::move(Cfg);
	}

	return Out;
}