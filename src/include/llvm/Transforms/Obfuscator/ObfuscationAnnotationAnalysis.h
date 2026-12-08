#pragma once
#include "llvm/ADT/DenseMap.h"
#include "llvm/ADT/StringRef.h"
#include "llvm/IR/PassManager.h"
#include "llvm/IR/Function.h"
#include "llvm/IR/Module.h"
#include "llvm/IR/Constants.h"
#include "llvm/IR/GlobalVariable.h"

#include "llvm/Transforms/Obfuscator/ObfuscationConfig.h"

namespace llvm {

	struct ObfuscationAnnotationCache
	{
		DenseMap<const Function*, ObfuscationConfig> PerFunction;
		// Deterministic seed base for this module (filled by analysis)
		uint64_t ModuleSeed = 0;

		const Constant* AnnotationsInit = nullptr;

		const ObfuscationConfig& getConfig(const Function& F) const
		{
			static const ObfuscationConfig Empty{};
			auto It = PerFunction.find(&F);
			return It == PerFunction.end() ? Empty : It->second;
		}

		bool hasAnyConfig() const { return !PerFunction.empty(); }
		// Stable per-function seed derived from ModuleSeed + function name
		uint64_t getFunctionSeed(const Function& F) const;

		bool invalidate(Module& M, const PreservedAnalyses&,
			ModuleAnalysisManager::Invalidator&) {
			const GlobalVariable* GA =
				M.getGlobalVariable("llvm.global.annotations");
			const Constant* CurInit =
				(GA && GA->hasInitializer()) ? GA->getInitializer() : nullptr;

			// If analysis recorded no snapshot, be conservative and keep it
			// valid. (But ideally set AnnotationsInit in run()).
			if (!AnnotationsInit)
				return false;

			// Invalidate only if annotations initializer changed (array
			// replaced).
			return CurInit != AnnotationsInit;
		}



	};
	class ObfuscationAnnotationAnalysis
		: public AnalysisInfoMixin<ObfuscationAnnotationAnalysis> {
	public:
		using Result = ObfuscationAnnotationCache;
		Result run(Module& M, ModuleAnalysisManager& MAM);
	private:
		friend AnalysisInfoMixin<ObfuscationAnnotationAnalysis>;
		static AnalysisKey Key;
	};


	//===----------------------------------------------------------------------===//
	// Global spec override (obfuscator-llvm legacy compatibility)
	//
	// The classic obfuscator-llvm workflow applied passes module-wide via
	// -passes=<name> and the LLVM_OBF_*_PASSES environment variables, with no
	// source annotations. Those entry points add passes straight to the pass
	// pipeline, so ObfuscationAnnotationAnalysis never runs and every pass would
	// resolve an empty config and no-op.
	//
	// The registration layer (registration/LegacyCompat.cpp) publishes the
	// requested pass specification here; the helpers below synthesize a config
	// from it whenever no cached module analysis exists. An empty override (the
	// default) leaves the annotation-driven behaviour byte-identical.
	//===----------------------------------------------------------------------===//
	void setObfGlobalSpecOverride(StringRef Spec);
	StringRef getObfGlobalSpecOverride();

	// Synthesized fallback cache used by getObfCache/getObfConfig when the
	// module analysis has not been computed. Defined in
	// ObfuscationAnnotationAnalysis.cpp; returns a stable reference (thread
	// local, rebuilt per module/spec). Empty cache if no override is set.
	const ObfuscationAnnotationCache& getObfFallbackCache(Function& F,
		FunctionAnalysisManager& FAM);


	inline const ObfuscationConfig& getObfConfig(Function& F,
		FunctionAnalysisManager& FAM) {
		static const ObfuscationConfig Empty{};
		auto& MAMProxy = FAM.getResult<ModuleAnalysisManagerFunctionProxy>(F);
		auto* Cache =
			MAMProxy.getCachedResult<ObfuscationAnnotationAnalysis>(*F.getParent());
		if (Cache)
			return Cache->getConfig(F);
		// No module analysis in this pipeline: fall back to the global spec
		// override (legacy compatibility), if one is set.
		if (getObfGlobalSpecOverride().empty())
			return Empty;
		return getObfFallbackCache(F, FAM).getConfig(F);
	}


	inline const ObfuscationAnnotationCache& getObfCache(Function& F, FunctionAnalysisManager& FAM) {
		static const ObfuscationAnnotationCache Empty;
		auto& MAMProxy = FAM.getResult<ModuleAnalysisManagerFunctionProxy>(F);
		auto* Cache =
			MAMProxy.getCachedResult<ObfuscationAnnotationAnalysis>(*F.getParent());
		if (Cache)
			return *Cache;
		// No module analysis in this pipeline: fall back to the global spec
		// override (legacy compatibility), if one is set. In a Release/NDEBUG
		// build the assert below compiles out; without an override we fall back
		// to an empty cache instead of dereferencing null on pass-manager
		// misordering.
		if (getObfGlobalSpecOverride().empty()) {
			assert(Cache &&
				"ObfuscationAnnotationAnalysis must be computed at module level");
			return Empty;
		}
		return getObfFallbackCache(F, FAM);
	}
} // namespace llvm