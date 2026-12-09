//===----------------------------------------------------------------------===//
// VMPass_AggNorm.cpp — aggregate scalarisation + return consolidation
//
// Two normaliser stages inside VMImpl::run(), both running before bytecode
// emission and both honouring the safe-skip contract: a function whose
// aggregates cannot be represented is left native with a recorded reason.
//
// consolidateReturnBlocks(): functions with several value-returning ret sites
// (early returns — ubiquitous in Rust) used to be rejected wholesale
// ("multi-value-return"): the thin wrapper reads the return value from ONE
// recorded register-file slot. Merge every value-ret into a single synthetic
// return block fed by a PHI; the PHI then rides the normal demotion pipeline.
// Runs BEFORE PHI demotion.
//
// normalizeAggregates(): the bytecode ISA has scalar register files only
// (i32/i64/ptr/f64), but rustc IR is full of aggregates — struct/array params
// by value ([2 x i64], {ptr,i64} fat pointers), insertvalue/extractvalue
// construction chains, struct-returning calls (iterator next(), memchr,
// alloc), aggregate returns. Every aggregate-typed SSA value is rewritten into
// a "representation": a ptr Value reached through its preg slot, with
// leaf-wise GEP(i8, byte-offset) + scalar load/store for field access:
//
//   - aggregate Arguments   -> representation = a body-side entry alloca with
//     an AggArgDesc; the wrapper preloads the incoming argument into it
//     (buildVMEntry carries the same loop for the dead local-engine path)
//   - aggregate Loads       -> bits materialised into a fresh entry alloca
//     (leaf-copied at the load's position -- an SSA value must not observe
//     later writes to the source; §8.6); the load is erased when user-less;
//     volatile/atomic loads safe-skip the function
//   - aggregate Calls       -> module-cached sret trampoline
//     `__obf_vm_tramp_<callee>(ptr out, args...)` that calls the callee and
//     bulk-stores the result (native IR, so aggregate stores are legal there);
//     the call site becomes a void call the emitter encodes as OP_CALL_VOID
//   - InsertValueInst       -> fresh entry alloca; base leaves copied over
//     (or zero-filled for poison/undef bases, constant-filled otherwise),
//     then the inserted leaf stored
//   - ExtractValueInst      -> GEP into the base representation at the field's
//     byte offset + scalar leaf load (i1 leaves ride i8 + zext/trunc)
//   - aggregate StoreInst   -> leaf-copy from the value's representation
//   - aggregate RetInst     -> representation recorded; the emitter encodes
//     OP_RET_VOID and the wrapper loads the aggregate back through the preg
//     slot (AggRetPregSlot). The swap is journalled (AggRetSwaps): every
//     post-normalisation failure path rolls it back with a faithful load off
//     the representation, so a safe-skipped function never returns undef
//     (§8.6 defect (4) mechanism). checkAggReprs() pre-validates the whole
//     request closure before any rewrite, so a bail can never leave a
//     half-normalised body (orphaned trampolines) behind either.
//   - GEPs into structs     -> constant-folded to single-index i8 byte-offset
//     GEPs. This also closes the emitter's [0,k] offset miscomputation for
//     padded structs; non-constant struct GEP indices fail the function.
//
// Design reference: amice's vm_virtualize (Apache-2.0) — leaf-field aggregate
// binding (docs/VMPDesign_zh_CN.md register model), native thunks for
// aggregate returns (crates/amice/src/aotu/vm_virtualize/mod.rs), and the
// safe-skip contract. See docs/VM_RUST_PLAN.md §3.
//===----------------------------------------------------------------------===//

#include "llvm/IR/Attributes.h"
#include "llvm/IR/Constants.h"
#include "llvm/IR/DataLayout.h"
#include "llvm/IR/DerivedTypes.h"
#include "llvm/IR/IRBuilder.h"
#include "llvm/IR/Instructions.h"
#include "llvm/Transforms/Obfuscator/VMPass_Impl.h"
#include "llvm/Transforms/Obfuscator/Utils.h"

#include <utility>

using namespace llvm;

#define DEBUG_TYPE "vm"

namespace {

// Lane-wise scalar-op dispatchers for the vector desugars (item 2). The
// opcode sets mirror checkVectorDesugars()'s validation, so the
// llvm_unreachable defaults are unreachable by construction.
Value* createLaneBinOp(IRBuilder<>& B, Instruction::BinaryOps Op, Value* A,
	Value* V, const Twine& N) {
	switch (Op) {
	case Instruction::Add:  return B.CreateAdd(A, V, N);
	case Instruction::Sub:  return B.CreateSub(A, V, N);
	case Instruction::Mul:  return B.CreateMul(A, V, N);
	case Instruction::And:  return B.CreateAnd(A, V, N);
	case Instruction::Or:   return B.CreateOr(A, V, N);
	case Instruction::Xor:  return B.CreateXor(A, V, N);
	case Instruction::Shl:  return B.CreateShl(A, V, N);
	case Instruction::LShr: return B.CreateLShr(A, V, N);
	case Instruction::AShr: return B.CreateAShr(A, V, N);
	case Instruction::FAdd: return B.CreateFAdd(A, V, N);
	case Instruction::FSub: return B.CreateFSub(A, V, N);
	case Instruction::FMul: return B.CreateFMul(A, V, N);
	case Instruction::FDiv: return B.CreateFDiv(A, V, N);
	case Instruction::FRem: return B.CreateFRem(A, V, N);
	default: llvm_unreachable("createLaneBinOp: opcode outside the validated set");
	}
}

Value* createLaneCast(IRBuilder<>& B, Instruction::CastOps Op, Value* V,
	Type* DTy, const Twine& N) {
	switch (Op) {
	case Instruction::Trunc:   return B.CreateTrunc(V, DTy, N);
	case Instruction::ZExt:    return B.CreateZExt(V, DTy, N);
	case Instruction::SExt:    return B.CreateSExt(V, DTy, N);
	case Instruction::FPTrunc: return B.CreateFPTrunc(V, DTy, N);
	case Instruction::FPExt:   return B.CreateFPExt(V, DTy, N);
	case Instruction::FPToUI:  return B.CreateFPToUI(V, DTy, N);
	case Instruction::FPToSI:  return B.CreateFPToSI(V, DTy, N);
	case Instruction::UIToFP:  return B.CreateUIToFP(V, DTy, N);
	case Instruction::SIToFP:  return B.CreateSIToFP(V, DTy, N);
	default: llvm_unreachable("createLaneCast: opcode outside the validated set");
	}
}

// Vector-of-i1 rejection: LLVM bit-packs i1 lanes in VECTOR types
// (getTypeStoreSize(<4 x i1>) = 1 byte, not 4 -- measured: a native clang
// -O0 `store <4 x i1>` of the mask [0,0,0,1] writes the single packed byte
// 0x08), so the per-lane byte-offset leaf layout the representation
// machinery uses -- 1 byte per i1 leaf, as for STRUCT fields (where the
// data layout really does give each i1 its own byte) -- is inconsistent
// with the native memory image of an i1 vector: lane stores would write
// past the 1-byte object into adjacent stack slots and lane loads would
// read packed bits as separate bytes. Struct/array/vector values
// containing i1 lanes (at any nesting depth) therefore safe-skip with a
// recorded reason; scalar i1 leaves and struct-i1 field layouts stay
// supported (rt_vm_v7_bools).
bool vectorHasI1Lanes(Type* T) {
	if (auto* VT = dyn_cast<FixedVectorType>(T))
		return VT->getElementType()->isIntegerTy(1) ||
			   vectorHasI1Lanes(VT->getElementType());
	if (auto* AT = dyn_cast<ArrayType>(T))
		return vectorHasI1Lanes(AT->getElementType());
	if (auto* ST = dyn_cast<StructType>(T))
		for (unsigned i = 0; i < ST->getNumElements(); ++i)
			if (vectorHasI1Lanes(ST->getElementType(i))) return true;
	return false;
}

} // anonymous namespace

namespace llvm {

// ---------------------------------------------------------------------------
// Return-block consolidation (multi-value returns)
// ---------------------------------------------------------------------------
void VMImpl::consolidateReturnBlocks() {
	SmallVector<ReturnInst*, 8> VRet;
	for (BasicBlock& BB : F) {
		if (!obf::hasTerminatorCompat(&BB)) continue;
		auto* RI = dyn_cast<ReturnInst>(BB.getTerminator());
		if (RI && RI->getReturnValue()) VRet.push_back(RI);
	}
	if (VRet.size() <= 1) return;

	Type* RT = VRet[0]->getReturnValue()->getType();
	BasicBlock* RBB = BasicBlock::Create(Ctx, "vm.retblk", &F);
	PHINode* PHI = PHINode::Create(RT, (unsigned)VRet.size(), "vm.retblk.phi", RBB);
	for (ReturnInst* RI : VRet) {
		PHI->addIncoming(RI->getReturnValue(), RI->getParent());
		IRBuilder<> B(RI);
		B.CreateBr(RBB);
		RI->eraseFromParent();
	}
	IRBuilder<> B(RBB);
	B.CreateRet(PHI);
}

// ---------------------------------------------------------------------------
// Aggregate leaf utilities
// ---------------------------------------------------------------------------
// Scalar leaves the emitter can move: i1/i8/i16/i32/i64, ptr, f32, f64.
bool VMImpl::isSupportedAggType(Type* T) {
	if (auto* ST = dyn_cast<StructType>(T)) {
		for (unsigned i = 0; i < ST->getNumElements(); ++i)
			if (!isSupportedAggType(ST->getElementType(i))) return false;
		return true;
	}
	if (auto* AT = dyn_cast<ArrayType>(T))
		return isSupportedAggType(AT->getElementType());
	if (auto* VT = dyn_cast<FixedVectorType>(T))
		return isSupportedAggType(VT->getElementType());
	if (T->isIntegerTy()) {
		unsigned BW = T->getIntegerBitWidth();
		return BW == 1 || BW == 8 || BW == 16 || BW == 32 || BW == 64;
	}
	return T->isPointerTy() || T->isFloatTy() || T->isDoubleTy();
}

// Recursively flatten an aggregate into (byte-offset, scalar-leaf-type) pairs.
// Padding bytes are intentionally NOT leaves: nothing reads them (the VM only
// ever materialises declared fields), and skipping them keeps the bytecode
// small.
void VMImpl::flattenAggLeaves(Type* T, uint64_t Off,
		SmallVectorImpl<std::pair<uint64_t, Type*>>& Out) {
	const DataLayout& DL = M.getDataLayout();
	if (auto* ST = dyn_cast<StructType>(T)) {
		const StructLayout* SL = DL.getStructLayout(ST);
		for (unsigned i = 0; i < ST->getNumElements(); ++i)
			flattenAggLeaves(ST->getElementType(i),
				Off + SL->getElementOffset(i).getFixedValue(), Out);
		return;
	}
	if (auto* AT = dyn_cast<ArrayType>(T)) {
		uint64_t ES = DL.getTypeStoreSize(AT->getElementType()).getFixedValue();
		for (unsigned i = 0; i < AT->getNumElements(); ++i)
			flattenAggLeaves(AT->getElementType(), Off + i * ES, Out);
		return;
	}
	if (auto* VT = dyn_cast<FixedVectorType>(T)) {
		uint64_t ES = DL.getTypeStoreSize(VT->getElementType()).getFixedValue();
		for (unsigned i = 0; i < VT->getNumElements(); ++i)
			flattenAggLeaves(VT->getElementType(), Off + i * ES, Out);
		return;
	}
	Out.push_back({ Off, T });
}

// Byte offset + final type of an insertvalue/extractvalue index path inside
// aggregate type T.
bool VMImpl::aggFieldOffset(Type* T, ArrayRef<unsigned> Idxs,
		uint64_t& Off, Type*& Final) {
	const DataLayout& DL = M.getDataLayout();
	Off = 0;
	Final = T;
	for (unsigned I : Idxs) {
		if (auto* ST = dyn_cast<StructType>(Final)) {
			if (I >= ST->getNumElements()) return false;
			Off += DL.getStructLayout(ST)->getElementOffset(I).getFixedValue();
			Final = ST->getElementType(I);
		} else if (auto* AT = dyn_cast<ArrayType>(Final)) {
			if (I >= AT->getNumElements()) return false;
			Off += I * DL.getTypeStoreSize(AT->getElementType()).getFixedValue();
			Final = AT->getElementType();
		} else if (auto* VT = dyn_cast<FixedVectorType>(Final)) {
			if (I >= VT->getNumElements()) return false;
			Off += I * DL.getTypeStoreSize(VT->getElementType()).getFixedValue();
			Final = VT->getElementType();
		} else {
			return false;  // indexing into a scalar
		}
	}
	return true;
}

// Constant-fold a GEP's full index list into a single byte offset. The first
// index is pointer arithmetic on the source element type (conventionally 0);
// the rest walk struct fields / array elements. Returns false when any index
// is non-constant or a step lands on a scalar with indices remaining.
bool VMImpl::foldGepOffset(GetElementPtrInst* G, uint64_t& Off) {
	const DataLayout& DL = M.getDataLayout();
	Type* Cur = G->getSourceElementType();
	Off = 0;
	bool First = true;
	for (auto It = G->idx_begin(), E = G->idx_end(); It != E; ++It) {
		auto* CI = dyn_cast<ConstantInt>(*It);
		if (!CI) return false;
		uint64_t I = CI->getZExtValue();
		if (First) {
			First = false;
			Off += I * DL.getTypeStoreSize(Cur).getFixedValue();
			continue;
		}
		if (auto* ST = dyn_cast<StructType>(Cur)) {
			if (I >= ST->getNumElements()) return false;
			Off += DL.getStructLayout(ST)->getElementOffset(I).getFixedValue();
			Cur = ST->getElementType(I);
		} else if (auto* AT = dyn_cast<ArrayType>(Cur)) {
			Off += I * DL.getTypeStoreSize(AT->getElementType()).getFixedValue();
			Cur = AT->getElementType();
		} else if (auto* VT = dyn_cast<FixedVectorType>(Cur)) {
			Off += I * DL.getTypeStoreSize(VT->getElementType()).getFixedValue();
			Cur = VT->getElementType();
		} else {
			return false;
		}
	}
	return true;
}

// ---------------------------------------------------------------------------
// Leaf accessors — every emitted instruction rides existing opcodes.
// ---------------------------------------------------------------------------
AllocaInst* VMImpl::createEntryAlloca(Type* T, const Twine& N) {
	BasicBlock& Entry = F.getEntryBlock();
	auto It = Entry.getFirstNonPHIOrDbgOrAlloca();
	Instruction* InsertAt = (It == Entry.end()) ? Entry.getTerminator() : &*It;
	IRBuilder<> B(InsertAt);
	return B.CreateAlloca(T, nullptr, N);
}

// Scalar leaf load from a byte-GEP pointer. i1 leaves ride i8 loads (the
// emitter has no i1 load): zero-extend to i32, truncate back to i1 -- bit 0
// semantics match `load i1` for canonical and garbage bytes alike.
Value* VMImpl::loadAggLeaf(Value* GepPtr, Type* LeafTy, Instruction* At) {
	IRBuilder<> B(At);
	if (LeafTy->isIntegerTy(1)) {
		Value* B8 = B.CreateLoad(I8Ty, GepPtr, "agg.l8");
		Value* W = B.CreateZExt(B8, I32Ty, "agg.lz");
		return B.CreateTrunc(W, Type::getInt1Ty(Ctx), "agg.lt");
	}
	return B.CreateLoad(LeafTy, GepPtr, "agg.ld");
}

// Scalar leaf store. i1 values go i1 -> i32 (CK_ZEXT1) -> i8 (CK_TRUNC8) ->
// OP_STORE8, one byte -- Rust's bool memory layout.
void VMImpl::storeAggLeaf(Value* Val, Value* GepPtr, Type* LeafTy, Instruction* At) {
	IRBuilder<> B(At);
	if (LeafTy->isIntegerTy(1)) {
		Value* W = B.CreateZExt(Val, I32Ty, "agg.sz");
		Value* B8 = B.CreateTrunc(W, I8Ty, "agg.st");
		B.CreateStore(B8, GepPtr);
		return;
	}
	B.CreateStore(Val, GepPtr);
}

// Leaf-copy one aggregate from its representation pointer into DstPtr.
void VMImpl::leafCopyAgg(Value* SrcRepr, Value* DstPtr, Type* AggTy, Instruction* At) {
	SmallVector<std::pair<uint64_t, Type*>, 16> Leaves;
	flattenAggLeaves(AggTy, 0, Leaves);
	IRBuilder<> B(At);
	for (const auto& L : Leaves) {
		Value* SG = B.CreateGEP(I8Ty, SrcRepr, B.getInt64(L.first), "agg.cs");
		Value* DG = B.CreateGEP(I8Ty, DstPtr, B.getInt64(L.first), "agg.cd");
		if (L.second->isIntegerTy(1)) {
			// Raw byte movement for i1 leaves: faithful, and avoids the
			// rejected i1 load/store entirely.
			Value* B8 = B.CreateLoad(I8Ty, SG, "agg.cl8");
			B.CreateStore(B8, DG);
		} else {
			Value* V = B.CreateLoad(L.second, SG, "agg.cl");
			B.CreateStore(V, DG);
		}
	}
}

// Zero-fill an aggregate representation (poison/undef bases: any
// concretisation is legal, zero keeps the bytecode deterministic).
void VMImpl::zeroFillAgg(Value* DstPtr, Type* AggTy, Instruction* At) {
	SmallVector<std::pair<uint64_t, Type*>, 16> Leaves;
	flattenAggLeaves(AggTy, 0, Leaves);
	IRBuilder<> B(At);
	for (const auto& L : Leaves) {
		Value* DG = B.CreateGEP(I8Ty, DstPtr, B.getInt64(L.first), "agg.zg");
		Value* Zero = L.second->isIntegerTy(1)
			? (Value*)B.getInt8(0)
			: (Value*)Constant::getNullValue(L.second);
		B.CreateStore(Zero, DG);
	}
}

// ---------------------------------------------------------------------------
// sret trampoline for aggregate-returning calls
// ---------------------------------------------------------------------------
Function* VMImpl::getOrBuildAggTrampoline(Function* Callee) {
	std::string N = "__obf_vm_tramp_" + Callee->getName().str();
	auto WantFTy = [&]() {
		SmallVector<Type*, 17> PTy;
		PTy.push_back(PtrTy);
		for (Type* P : Callee->getFunctionType()->params())
			// Aggregate parameters arrive as representation pointers (the
			// engine cannot marshal aggregate values); the body loads them
			// back into the declared type -- native IR, so legal.
			PTy.push_back(isVecAggType(P) ? (Type*)PtrTy : P);
		return (FunctionType*)FunctionType::get(Type::getVoidTy(Ctx), PTy,
			Callee->getFunctionType()->isVarArg());
	};
	if (auto* Ex = M.getNamedValue(N))
		if (auto* EF = dyn_cast<Function>(Ex))
			if (!EF->isDeclaration() && EF->getFunctionType() == WantFTy())
				return EF;

	Function* W = Function::Create(WantFTy(), GlobalValue::InternalLinkage, N, &M);
	obf::markObfGenerated(*W);
	BasicBlock* BB = BasicBlock::Create(Ctx, "entry", W);
	IRBuilder<> B(BB);
	SmallVector<Value*, 17> Args;
	unsigned P = 0;
	for (Argument& A : W->args()) {
		if (&A == W->getArg(0)) continue;   // out ptr
		Type* PT = Callee->getFunctionType()->getParamType(P++);
		if (isVecAggType(PT))
			Args.push_back(B.CreateLoad(PT, &A, "tramp.ld"));
		else
			Args.push_back(&A);
	}
	Value* R = B.CreateCall(Callee, Args);
	// Bulk aggregate store -- legal here: the trampoline is native IR and is
	// never virtualised itself.
	B.CreateStore(R, W->getArg(0));
	B.CreateRetVoid();
	return W;
}

// ---------------------------------------------------------------------------
// ABI-attribute call trampolines
// ---------------------------------------------------------------------------
// The engine's call handler builds every call through a runtime-loaded callee
// pointer (the callee table, XOR-decoded under obf-idx) using a uniform
// parameter list -- pointers and integers are both marshalled as PtrTy -- and
// an attribute list that is always empty (VMPass_Handlers.cpp, the
// `CallFTy = FunctionType::get(CaseRTy, ATys, isVA)` / CreateCall pair).
//
// That is sound for ordinary scalar/pointer ABIs, but it drops the parameters'
// calling-convention attributes, and on AArch64 those attributes -- not the
// types -- decide register assignment:
//
//   sret  the result-buffer pointer must arrive in x8, not x0. Without the
//         attribute every argument shifts one register: the callee writes the
//         aggregate to whatever x8 happens to hold and reads its first
//         parameter from the caller's result pointer. Silently wrong output.
//   byval / inreg / preallocated / elementtype / swiftself -- same class.
//
// rustc emits the sret form constantly: a function returning an aggregate
// past the register-return threshold is declared `void @f(ptr sret([N x i8]),
// args...)` and called that way, with no aggregate SSA value anywhere. The
// aggregate-call case below never sees those call sites, so they reach the
// emitter as ordinary calls and miscompile. (Measured: a 24-byte struct return
// produced 20327069600 instead of 20, while the identical payload routed
// through a plain out-pointer parameter -- no sret attribute -- was correct.)
//
// Fix: forward each such call site through a module-cached trampoline whose
// own body calls the callee as a direct Function*, where the backend reads the
// declaration's attributes. The trampoline's parameter list is attribute-free
// by construction, which is exactly what the engine can marshal.
//
// Distinct name prefix from getOrBuildAggTrampoline(): the two are selected by
// mutually exclusive callee shapes (direct aggregate return vs sret parameter),
// but sharing a prefix would let a name collision resolve to the wrong
// FunctionType.
Function* VMImpl::getOrBuildFwdTrampoline(Function* Callee) {
	std::string N = "__obf_vm_cc_" + Callee->getName().str();
	auto* CFTy = Callee->getFunctionType();
	SmallVector<Type*, 17> PTy(CFTy->param_begin(), CFTy->param_end());
	auto* WFTy = (FunctionType*)FunctionType::get(
		CFTy->getReturnType(), PTy, /*isVarArg=*/false);
	if (auto* Ex = M.getNamedValue(N))
		if (auto* EF = dyn_cast<Function>(Ex))
			if (!EF->isDeclaration() && EF->getFunctionType() == WFTy)
				return EF;
	Function* W = Function::Create(WFTy, GlobalValue::InternalLinkage, N, &M);
	obf::markObfGenerated(*W);
	BasicBlock* BB = BasicBlock::Create(Ctx, "entry", W);
	IRBuilder<> B(BB);
	SmallVector<Value*, 17> Args;
	for (Argument& A : W->args()) Args.push_back(&A);
	Value* R = B.CreateCall(Callee, Args);
	if (WFTy->getReturnType()->isVoidTy()) B.CreateRetVoid();
	else B.CreateRet(R);
	return W;
}

bool VMImpl::trampolineCCAttrCalls() {
	// Resolve a call's target to a Function*, looking through the constant
	// expressions a casted callee arrives as. CallInst::getCalledFunction()
	// returns null for those, and the emitter's indirect-call guard only
	// requires isa<Constant> -- so a bitcast-wrapped sret call would otherwise
	// sail past both checks and reach the engine attribute-free.
	auto ResolveCallee = [](CallInst* CI) -> Function* {
		Value* Op = CI->getCalledOperand();
		if (auto* CF = dyn_cast<Function>(Op)) return CF;
		while (auto* CE = dyn_cast<ConstantExpr>(Op)) {
			Op = CE->getOperand(0);
			if (auto* CF = dyn_cast<Function>(Op)) return CF;
		}
		return nullptr;
	};

	SmallVector<CallInst*, 16> Sites;
	for (BasicBlock& BB : F)
		for (Instruction& I : BB) {
			auto* CI = dyn_cast<CallInst>(&I);
			if (!CI) continue;
			auto* CF = ResolveCallee(CI);
			if (!CF || CF->isIntrinsic()) continue;
			auto* CFTy = CF->getFunctionType();
			// Variadic sites are forwarded by trampolineVarargCalls() below.
			if (CFTy->isVarArg()) continue;
			const AttributeList& AL = CF->getAttributes();
			bool Need = false;
			for (unsigned P = 0; P < CFTy->getNumParams() && !Need; ++P) {
				AttributeSet AS = AL.getParamAttrs(P);
				Need = AS.hasAttribute(Attribute::StructRet)
					|| AS.hasAttribute(Attribute::ByVal)
					|| AS.hasAttribute(Attribute::InReg)
					|| AS.hasAttribute(Attribute::Preallocated)
					|| AS.hasAttribute(Attribute::ElementType)
					|| AS.hasAttribute(Attribute::SwiftSelf);
			}
			if (Need) Sites.push_back(CI);
		}

	for (CallInst* CI : Sites) {
		Function* W = getOrBuildFwdTrampoline(ResolveCallee(CI));
		if (!W) { failAgg("cannot build forwarding trampoline"); return false; }
		IRBuilder<> B(CI);
		SmallVector<Value*, 17> Args;
		for (unsigned A = 0; A < CI->arg_size(); ++A)
			Args.push_back(CI->getArgOperand(A));
		CallInst* NC = B.CreateCall(W, Args);
		if (!CI->use_empty()) CI->replaceAllUsesWith(NC);
		// The rewritten call is user-less by construction; erase it now rather
		// than queueing it, so the emitter never sees the un-remappable site.
		CI->eraseFromParent();
	}
	return true;
}

// ---------------------------------------------------------------------------
// Variadic-call trampolines
// ---------------------------------------------------------------------------
// The engine marshals every call through a runtime-loaded callee pointer with
// a uniform parameter list: the emitter registers a "concrete" FunctionType
// holding EVERY call-site argument as a fixed parameter (VMPass_Emitter.cpp,
// the ConcreteFTy construction -- CI->getFunctionType() only carries the
// declared fixed params, so the concrete type is what lets the dispatch case
// builder marshal the vararg-typed arguments too), and buildCall2's case
// builder emits `CallFTy = FunctionType::get(CaseRTy, ATys, isVA)`.
//
// With isVA=false the indirect call is uniformly register-marshalled -- but
// that is exactly wrong for variadic callees on targets whose va_arg
// convention makes the CALLER responsible for the vararg arguments. Measured
// on AArch64-Darwin: clang spills vararg-typed arguments to the stack at
// DIRECT variadic call sites (the callee's va_start then points at the
// caller's sp area -- see the _vadd prologue in a minimal repro), while the
// engine's all-fixed indirect call passed everything in x0-xN and spilled
// nothing, so the callee's va_arg read unsaved stack memory:
// rt_vm_v7_call_vararg returned a constant garbage R= for every input
// (0x6fdfe5ea-style values; the plain C repro without any obfuscation
// reproduces it -- this is an ABI fact of the target, not an engine bug per
// se). The old safe-skip guard ("variadic call (VM call-marshalling bug)")
// kept the pass correct by leaving every variadic-calling function native.
//
// Fix: forward each direct variadic call site through a module-cached
// trampoline @__obf_vm_vtramp_<callee>[.N] whose declared type is the call
// site's concrete shape with isVarArg=false (what the engine CAN marshal),
// and whose body calls the callee as a direct Function* with the callee's
// declared VARIADIC type. Fixed positions bind by type (the original site
// was verifier-checked), vararg positions carry the natural promoted types
// -- bit-for-bit what a native caller of the same site emits, so the backend
// applies the target's vararg convention itself (stack spills on
// Darwin/AArch64, register save areas elsewhere, AL bookkeeping on x86-64).
// The trampoline is ordinary internal IR: never virtualised itself
// (markObfGenerated), and its own call marshals through the proven
// non-variadic engine path.
//
// Distinct name prefix from the other two trampolines (the collision warning
// above getOrBuildFwdTrampoline applies a fortiori: three shapes, one family).
Function* VMImpl::getOrBuildVarargTrampoline(Function* Callee, CallInst* Site) {
	// The dispatch type: return + every call-site argument as a fixed param,
	// attribute-free and variadic-free -- exactly the classification the case
	// builder needs (param type per argument selects the register file).
	SmallVector<Type*, 17> ArgTys;
	ArgTys.reserve(Site->arg_size());
	for (unsigned A = 0; A < Site->arg_size(); ++A)
		ArgTys.push_back(Site->getArgOperand(A)->getType());
	auto* WFTy = (FunctionType*)FunctionType::get(Site->getType(), ArgTys,
		/*isVarArg=*/false);

	std::string Base = "__obf_vm_vtramp_" + Callee->getName().str();
	// The same callee can be called with several concrete shapes (different
	// arg counts/types at different sites); suffix-disambiguate and reuse on
	// an exact FunctionType match (context-uniqued, so == is exact).
	for (unsigned S = 0; S < 256; ++S) {
		std::string N = S ? Base + "." + Twine(S).str() : Base;
		if (auto* Ex = M.getNamedValue(N))
			if (auto* EF = dyn_cast<Function>(Ex))
				if (!EF->isDeclaration()) {
					if (EF->getFunctionType() == WFTy) return EF;
					continue;  // taken by a different shape -> next suffix
				}
		Function* W = Function::Create(WFTy, GlobalValue::InternalLinkage,
			N, &M);
		obf::markObfGenerated(*W);
		BasicBlock* BB = BasicBlock::Create(Ctx, "entry", W);
		IRBuilder<> B(BB);
		SmallVector<Value*, 17> Args;
		for (Argument& A : W->args()) Args.push_back(&A);
		// Direct call with the callee's declared (variadic) type: the backend
		// reads the declaration's attributes and applies the target's vararg
		// convention to the argument list.
		Value* R = B.CreateCall(Callee, Args);
		if (WFTy->getReturnType()->isVoidTy()) B.CreateRetVoid();
		else B.CreateRet(R);
		return W;
	}
	return nullptr;  // pathological: 256 distinct shapes for one callee
}

bool VMImpl::trampolineVarargCalls() {
	// Scan for direct variadic call sites. A site whose arguments or result
	// are not emitter-marshalable scalars fails the function here (clean
	// safe-skip, zero rewrites -- the same pre-validation discipline as
	// checkAggReprs) rather than building a trampoline the emitter would
	// reject mid-flight.
	SmallVector<CallInst*, 8> Sites;
	for (BasicBlock& BB : F)
		for (Instruction& I : BB) {
			auto* CI = dyn_cast<CallInst>(&I);
			if (!CI) continue;
			// Direct calls only: a variadic-type call through a loaded pointer
			// has no resolvable callee to forward to. It reaches the emitter,
			// where the narrowed variadic backstop guard safe-skips it.
			Function* CF = CI->getCalledFunction();
			if (!CF || CF->isIntrinsic()) continue;
			if (!CF->getFunctionType()->isVarArg()) continue;

			// Mirror the emitter's marshalable-type sets exactly, so a shape
			// it would reject never reaches a trampoline build.
			auto ScalarOK = [](Type* T) {
				return T->isPointerTy() ||
					   (T->isIntegerTy() &&
						(T->getIntegerBitWidth() <= 32 ||
						 T->getIntegerBitWidth() == 64)) ||
					   T->isFloatTy() || T->isDoubleTy();
			};
			Type* RT = CI->getType();
			bool Ok = RT->isVoidTy() || ScalarOK(RT);
			for (unsigned A = 0; A < CI->arg_size() && Ok; ++A)
				Ok = ScalarOK(CI->getArgOperand(A)->getType());
			if (!Ok) {
				failAgg("variadic call with non-scalar argument/result type");
				return false;
			}
			Sites.push_back(CI);
		}

	for (CallInst* CI : Sites) {
		Function* W = getOrBuildVarargTrampoline(CI->getCalledFunction(), CI);
		if (!W) { failAgg("cannot build variadic trampoline"); return false; }
		IRBuilder<> B(CI);
		SmallVector<Value*, 17> Args;
		for (unsigned A = 0; A < CI->arg_size(); ++A)
			Args.push_back(CI->getArgOperand(A));
		CallInst* NC = B.CreateCall(W, Args);
		if (!CI->use_empty()) CI->replaceAllUsesWith(NC);
		// Same erase-now discipline as trampolineCCAttrCalls: the rewritten
		// site is user-less by construction.
		CI->eraseFromParent();
	}
	return true;
}

// ---------------------------------------------------------------------------
// Representation construction (recursive)
// ---------------------------------------------------------------------------
Value* VMImpl::getOrCreateAggRepr(Value* AggV) {
	Type* T = AggV->getType();
	if (!isVecAggType(T)) return AggV;
	if (!isSupportedAggType(T)) {
		failAgg("unsupported aggregate leaf type");
		return nullptr;
	}
	if (isVecAggType(T) && vectorHasI1Lanes(T)) {
		failAgg("vector of i1 lanes unsupported (bit-packed layout)");
		return nullptr;
	}
	auto It = AggReprs.find(AggV);
	if (It != AggReprs.end()) return It->second;

	// 1. Argument: the representation is a body-side entry alloca. Pass 1's
	//    entry scan gives it a preg slot and the wrapper's Reallocas loop
	//    re-creates it; buildVMEntry then overwrites that slot with an alloca
	//    holding the incoming argument (AggArgDesc). The aggregate-typed
	//    Argument value itself is never a GEP base -- it must not leak into
	//    the body as one.
	if (auto* A = dyn_cast<Argument>(AggV)) {
		AllocaInst* Repr = createEntryAlloca(T, "agg.arg");
		E.AggArgAllocas.push_back({ Repr, A, T,
			(F.getName() + ".aggarg").str() });
		AggReprs[AggV] = Repr;
		return Repr;
	}

	// 2. Aggregate load: materialise the loaded BITS into a fresh entry
	//    alloca, leaf-copied at the load's position. The load dies when
	//    user-less (Phase C), as before.
	//
	//    This used to be an identity with the pointer operand ("demoted-PHI
	//    alloca / local"), which was UNSOUND: an aggregate SSA value must
	//    keep the bits it had when the load executed, but rustc -O0 gives
	//    every local an alloca, so `let v = slot; slot = new; v.x`
	//    overwrites the slot between the load and a later leaf access --
	//    the identity repr then read the NEW bits. Minimal repro: load %P /
	//    overwrite the slot / extractvalue returned the overwrite (30
	//    instead of 3). Sibling of §8.5 defect (4) (the hashbrown panic --
	//    root-caused in §8.6 as the un-rolled-back aggregate-return swap);
	//    found in the same investigation. Every other representation kind
	//    below is write-once or stable, so leaf accesses through them cannot
	//    go stale; materialising loads closes the family.
	if (auto* LI = dyn_cast<LoadInst>(AggV)) {
		// A volatile/atomic load is a side effect: Phase C would erase it
		// user-less and drop the access entirely. Safe-skip instead.
		if (LI->isVolatile() || LI->isAtomic()) {
			failAgg("volatile/atomic aggregate load");
			return nullptr;
		}
		AllocaInst* Repr = createEntryAlloca(T, "agg.ld");
		leafCopyAgg(LI->getPointerOperand(), Repr, T, LI);
		AggReprs[LI] = Repr;
		DeadAggInsns.push_back(LI);
		return Repr;
	}

	// 3. Aggregate-returning call: sret trampoline + entry out-alloca.
	if (auto* CI = dyn_cast<CallInst>(AggV)) {
		Function* Callee = CI->getCalledFunction();
		if (!Callee) { failAgg("indirect aggregate-return call"); return nullptr; }
		if (CI->getFunctionType()->isVarArg()) { failAgg("vararg aggregate-return call"); return nullptr; }
		Function* W = getOrBuildAggTrampoline(Callee);
		if (!W) return nullptr;
		AllocaInst* Out = createEntryAlloca(T, "agg.ret");
		SmallVector<Value*, 17> Args;
		Args.push_back(Out);
		for (unsigned i = 0; i < CI->arg_size(); ++i) {
			Value* A = CI->getArgOperand(i);
			// Aggregate arguments (struct/fixed-vector): the emitter rejects
			// aggregate call operands, so bind them through their
			// representations and let the trampoline -- native IR -- load
			// them back into the callee's declared parameter type.
			if (isVecAggType(A->getType())) {
				Value* R = getOrCreateAggRepr(A);
				if (!R) return nullptr;
				Args.push_back(R);
			} else {
				Args.push_back(A);
			}
		}
		CallInst::Create(W, Args, "", CI);
		AggReprs[CI] = Out;
		DeadAggInsns.push_back(CI);
		return Out;
	}

	// 4. insertvalue: fresh entry alloca; base representation leaf-copied
	//    (constants handled by the recursive call below), inserted leaf stored.
	if (auto* IV = dyn_cast<InsertValueInst>(AggV)) {
		AllocaInst* Repr = createEntryAlloca(T, "agg.iv");
		Value* BRepr = getOrCreateAggRepr(IV->getAggregateOperand());
		if (!BRepr) return nullptr;
		leafCopyAgg(BRepr, Repr, T, IV);
		unsigned NIdx = IV->getNumIndices();
		SmallVector<unsigned, 4> Path(IV->idx_begin(), IV->idx_begin() + NIdx);
		uint64_t Off; Type* FTy;
		if (!aggFieldOffset(T, Path, Off, FTy)) {
			failAgg("insertvalue path out of range");
			return nullptr;
		}
		IRBuilder<> B(IV);
		Value* DG = B.CreateGEP(I8Ty, Repr, B.getInt64(Off), "agg.ig");
		if (isVecAggType(FTy)) {
			Value* IRepr = getOrCreateAggRepr(IV->getInsertedValueOperand());
			if (!IRepr) return nullptr;
			leafCopyAgg(IRepr, DG, FTy, IV);
		} else {
			storeAggLeaf(IV->getInsertedValueOperand(), DG, FTy, IV);
		}
		AggReprs[IV] = Repr;
		DeadAggInsns.push_back(IV);
		return Repr;
	}

	// 5. extractvalue with aggregate result: GEP into the base representation;
	//    the GEP pointer IS the representation.
	if (auto* EV = dyn_cast<ExtractValueInst>(AggV)) {
		Value* BRepr = getOrCreateAggRepr(EV->getAggregateOperand());
		if (!BRepr) return nullptr;
		unsigned NIdx = EV->getNumIndices();
		SmallVector<unsigned, 4> Path(EV->idx_begin(), EV->idx_begin() + NIdx);
		uint64_t Off; Type* FTy;
		if (!aggFieldOffset(EV->getAggregateOperand()->getType(), Path, Off, FTy)) {
			failAgg("extractvalue path out of range");
			return nullptr;
		}
		IRBuilder<> B(EV);
		Value* G = B.CreateGEP(I8Ty, BRepr, B.getInt64(Off), "agg.eg");
		AggReprs[EV] = G;
		DeadAggInsns.push_back(EV);
		return G;
	}

	// 5b. Vector lane-wise desugars (item 2). checkVectorDesugars()
	//     validated every shape function-wide before any rewrite; these
	//     cases mirror that validation and recurse into operand
	//     representations through this same function. extractelement never
	//     reaches here: desugarExtractElements() rewrote it eagerly into GEP
	//     + scalar leaf load before Phase B. insertelement binds on demand
	//     (its result is a vector value that roots or other desugars
	//     request). LLVM 23 rejects IV/EV on vector types, so neither index
	//     op routes through cases 4 / 5.
	if (auto* IE = dyn_cast<InsertElementInst>(AggV)) {
		Type* T = IE->getType();
		AllocaInst* DRepr = createEntryAlloca(T, "vec.ins");
		Value* BRepr = getOrCreateAggRepr(IE->getOperand(0));
		if (!BRepr) return nullptr;
		leafCopyAgg(BRepr, DRepr, T, IE);
		unsigned Idx =
			(unsigned)cast<ConstantInt>(IE->getOperand(2))->getZExtValue();
		uint64_t Off; Type* LeafTy;
		if (!aggFieldOffset(T, ArrayRef<unsigned>(&Idx, 1), Off, LeafTy)) {
			failAgg("insertelement lane offset out of range");
			return nullptr;
		}
		IRBuilder<> B(IE);
		Value* DG = B.CreateGEP(I8Ty, DRepr, B.getInt64(Off), "vi.g");
		storeAggLeaf(IE->getOperand(1), DG, LeafTy, IE);
		AggReprs[IE] = DRepr;
		DeadAggInsns.push_back(IE);
		return DRepr;
	}
	if (auto* SV = dyn_cast<ShuffleVectorInst>(AggV)) {
		Type* T = SV->getType();
		auto* ElemTy = cast<FixedVectorType>(T)->getElementType();
		AllocaInst* DRepr = createEntryAlloca(T, "vec.shl");
		SmallVector<std::pair<uint64_t, Type*>, 16> Leaves;
		flattenAggLeaves(T, 0, Leaves);
		// LLVM 23: the mask is a decoded internal array (undef lanes read
		// PoisonMaskElem == -1), NOT operand 2 -- ShuffleVectorInst carries
		// only the two input vectors as operands.
		ArrayRef<int> Mask = SV->getShuffleMask();
		unsigned N0 = cast<FixedVectorType>(SV->getOperand(0)->getType())
			->getNumElements();
		IRBuilder<> B(SV);
		Value* InRepr[2] = { nullptr, nullptr };
		for (unsigned k = 0; k < Leaves.size(); ++k) {
			Value* DG = B.CreateGEP(I8Ty, DRepr, B.getInt64(Leaves[k].first), "vs.d");
			int M = Mask[k];
			if (M == PoisonMaskElem) {
				// undef/poison lane: zero bytes -- the same determinism
				// concretisation constant aggregates get in case 6.
				storeAggLeaf(ElemTy->isIntegerTy(1)
						? (Value*)B.getInt8(0)
						: (Value*)Constant::getNullValue(ElemTy),
					DG, ElemTy, SV);
				continue;
			}
			unsigned Lane = (unsigned)M;
			Value* Src = (Lane < N0) ? SV->getOperand(0) : SV->getOperand(1);
			unsigned Slot = (Lane < N0) ? 0u : 1u;
			if (Slot == 1) Lane -= N0;
			if (!InRepr[Slot]) {
				InRepr[Slot] = getOrCreateAggRepr(Src);
				if (!InRepr[Slot]) return nullptr;
			}
			uint64_t SOff; Type* SFinal;
			if (!aggFieldOffset(Src->getType(), ArrayRef<unsigned>(&Lane, 1),
					SOff, SFinal)) {
				failAgg("shuffle lane offset out of range");
				return nullptr;
			}
			Value* v = loadAggLeaf(
				B.CreateGEP(I8Ty, InRepr[Slot], B.getInt64(SOff), "vs.s"),
				ElemTy, SV);
			storeAggLeaf(v, DG, ElemTy, SV);
		}
		AggReprs[SV] = DRepr;
		DeadAggInsns.push_back(SV);
		return DRepr;
	}
	if (auto* BC = dyn_cast<BitCastInst>(AggV)) {
		// Validated by checkVectorDesugars(): vector <-> vector (equal size)
		// or vector <-> scalar (equal DL size, scalar in the emitter's
		// domain). Both directions are byte-level rewrites: leafCopyAgg over
		// the destination's leaf layout. The vec->scalar direction never
		// reaches here (desugarScalarResultBitcasts rewrites it eagerly into
		// a leaf load); this case handles vector results, including the
		// scalar->vec direction whose source must first be materialised into
		// a temporary entry alloca (getOrCreateAggRepr returns scalar values
		// as-is, and leafCopyAgg needs a GEP-able pointer).
		Value* S = BC->getOperand(0);
		AllocaInst* DRepr = createEntryAlloca(BC->getType(), "vec.bc");
		if (isVecAggType(S->getType())) {
			Value* SRepr = getOrCreateAggRepr(S);
			if (!SRepr) return nullptr;
			leafCopyAgg(SRepr, DRepr, BC->getType(), BC);
		} else {
			AllocaInst* STmp = createEntryAlloca(S->getType(), "vec.bc.s");
			IRBuilder<> BB(BC);
			BB.CreateStore(S, STmp);
			leafCopyAgg(STmp, DRepr, BC->getType(), BC);
		}
		AggReprs[BC] = DRepr;
		DeadAggInsns.push_back(BC);
		return DRepr;
	}
	if (auto* SEL = dyn_cast<SelectInst>(AggV)) {
		// vecAgg result; condition scalar i1 or <N x i1> (validated). The
		// condition vector has its OWN leaf layout (<N x i1>: 1-byte lanes)
		// distinct from the value/result layout -- flatten it separately.
		Type* T = SEL->getType();
		AllocaInst* DRepr = createEntryAlloca(T, "vec.sel");
		Value* ARepr = getOrCreateAggRepr(SEL->getOperand(1));
		if (!ARepr) return nullptr;
		Value* BRepr = getOrCreateAggRepr(SEL->getOperand(2));
		if (!BRepr) return nullptr;
		Value* CRepr = nullptr;
		SmallVector<std::pair<uint64_t, Type*>, 16> CLeaves;
		if (isVecAggType(SEL->getOperand(0)->getType())) {
			CRepr = getOrCreateAggRepr(SEL->getOperand(0));
			if (!CRepr) return nullptr;
			flattenAggLeaves(SEL->getOperand(0)->getType(), 0, CLeaves);
		}
		SmallVector<std::pair<uint64_t, Type*>, 16> Leaves;
		flattenAggLeaves(T, 0, Leaves);
		IRBuilder<> B(SEL);
		for (size_t k = 0; k < Leaves.size(); ++k) {
			const auto& L = Leaves[k];
			Value* a = loadAggLeaf(B.CreateGEP(I8Ty, ARepr,
				B.getInt64(L.first), "vs.la"), L.second, SEL);
			Value* b = loadAggLeaf(B.CreateGEP(I8Ty, BRepr,
				B.getInt64(L.first), "vs.lb"), L.second, SEL);
			Value* c = CRepr
				? (Value*)loadAggLeaf(B.CreateGEP(I8Ty, CRepr,
						B.getInt64(CLeaves[k].first), "vs.lc"),
						Type::getInt1Ty(Ctx), SEL)
				: (Value*)SEL->getOperand(0);
			Value* r = B.CreateSelect(c, a, b, "vs.r");
			storeAggLeaf(r, B.CreateGEP(I8Ty, DRepr,
				B.getInt64(L.first), "vs.ld"), L.second, SEL);
		}
		AggReprs[SEL] = DRepr;
		DeadAggInsns.push_back(SEL);
		return DRepr;
	}
	if (auto* BIN = dyn_cast<BinaryOperator>(AggV)) {
		// Vector arithmetic / logic / shifts: lane-wise scalar op.
		Type* T = BIN->getType();
		AllocaInst* DRepr = createEntryAlloca(T, "vec.bin");
		Value* ARepr = getOrCreateAggRepr(BIN->getOperand(0));
		if (!ARepr) return nullptr;
		Value* BRepr = getOrCreateAggRepr(BIN->getOperand(1));
		if (!BRepr) return nullptr;
		SmallVector<std::pair<uint64_t, Type*>, 16> Leaves;
		flattenAggLeaves(T, 0, Leaves);
		IRBuilder<> B(BIN);
		for (const auto& L : Leaves) {
			Value* a = loadAggLeaf(B.CreateGEP(I8Ty, ARepr,
				B.getInt64(L.first), "vb.la"), L.second, BIN);
			Value* b = loadAggLeaf(B.CreateGEP(I8Ty, BRepr,
				B.getInt64(L.first), "vb.lb"), L.second, BIN);
			Value* r = createLaneBinOp(B, BIN->getOpcode(), a, b, "vb.r");
			storeAggLeaf(r, B.CreateGEP(I8Ty, DRepr,
				B.getInt64(L.first), "vb.ld"), L.second, BIN);
		}
		AggReprs[BIN] = DRepr;
		DeadAggInsns.push_back(BIN);
		return DRepr;
	}
	if (auto* CMP = dyn_cast<CmpInst>(AggV)) {
		// Vector compare (<N x i1> result): lane-wise scalar compare; i1
		// leaves ride i8 through loadAggLeaf/storeAggLeaf. The OPERAND vector
		// (e.g. <4 x i32>: 4-byte lanes) and the RESULT vector (<4 x i1>:
		// 1-byte lanes) have different leaf layouts -- flatten each separately
		// (same lane count; the result offsets index DRepr, the operand
		// offsets index the operand representations).
		Type* OTy = CMP->getOperand(0)->getType();
		Type* T = CMP->getType();
		AllocaInst* DRepr = createEntryAlloca(T, "vec.cmp");
		Value* ARepr = getOrCreateAggRepr(CMP->getOperand(0));
		if (!ARepr) return nullptr;
		Value* BRepr = getOrCreateAggRepr(CMP->getOperand(1));
		if (!BRepr) return nullptr;
		SmallVector<std::pair<uint64_t, Type*>, 16> OLeaves, DLeaves;
		flattenAggLeaves(OTy, 0, OLeaves);
		flattenAggLeaves(T, 0, DLeaves);
		IRBuilder<> B(CMP);
		bool FC = isa<FCmpInst>(CMP);
		for (size_t k = 0; k < DLeaves.size(); ++k) {
			Value* a = loadAggLeaf(B.CreateGEP(I8Ty, ARepr,
				B.getInt64(OLeaves[k].first), "vc.la"), OLeaves[k].second, CMP);
			Value* b = loadAggLeaf(B.CreateGEP(I8Ty, BRepr,
				B.getInt64(OLeaves[k].first), "vc.lb"), OLeaves[k].second, CMP);
			Value* r = FC
				? (Value*)B.CreateFCmp(CMP->getPredicate(), a, b, "vc.r")
				: (Value*)B.CreateICmp(CMP->getPredicate(), a, b, "vc.r");
			storeAggLeaf(r, B.CreateGEP(I8Ty, DRepr,
				B.getInt64(DLeaves[k].first), "vc.ld"), DLeaves[k].second, CMP);
		}
		AggReprs[CMP] = DRepr;
		DeadAggInsns.push_back(CMP);
		return DRepr;
	}
	if (auto* CAST = dyn_cast<CastInst>(AggV)) {
		// Vector casts (fpext/fptrunc/fptosi/fptoui/sitofp/uitofp/trunc/
		// zext/sext): lane-wise, zipping source and destination leaf offsets
		// (element counts match -- validated; widths may differ, e.g.
		// <4 x i32> -> <4 x i8>).
		Type* STy = CAST->getOperand(0)->getType();
		Type* DTy = CAST->getType();
		Value* SRepr = getOrCreateAggRepr(CAST->getOperand(0));
		if (!SRepr) return nullptr;
		AllocaInst* DRepr = createEntryAlloca(DTy, "vec.cast");
		SmallVector<std::pair<uint64_t, Type*>, 16> SLeaves, DLeaves;
		flattenAggLeaves(STy, 0, SLeaves);
		flattenAggLeaves(DTy, 0, DLeaves);
		IRBuilder<> B(CAST);
		for (size_t k = 0; k < DLeaves.size(); ++k) {
			Value* a = loadAggLeaf(B.CreateGEP(I8Ty, SRepr,
				B.getInt64(SLeaves[k].first), "vx.la"), SLeaves[k].second, CAST);
			Value* r = createLaneCast(B, CAST->getOpcode(), a,
				DLeaves[k].second, "vx.r");
			storeAggLeaf(r, B.CreateGEP(I8Ty, DRepr,
				B.getInt64(DLeaves[k].first), "vx.ld"), DLeaves[k].second, CAST);
		}
		AggReprs[CAST] = DRepr;
		DeadAggInsns.push_back(CAST);
		return DRepr;
	}

	// 6. Constant aggregates -- a private constant global with the exact
	//    bits. pr() materialises it into a preg slot exactly like any other
	//    constant pointer, and leaf loads read it without any body-side fill
	//    instructions.
	//    undef/poison are concretised to ZERO bytes: any value is legal for
	//    them, but an undef-initialised global holds UNSPECIFIED contents --
	//    leafCopyAgg off one would feed whatever the loader happened to
	//    place there into the virtualised body, breaking output parity and
	//    determinism. ConstantAggregateZero keeps the materialisation
	//    deterministic (the map stays keyed on the original value).
	if (auto* CC0 = dyn_cast<Constant>(AggV)) {
		Constant* CC = (isa<UndefValue>(CC0) || isa<PoisonValue>(CC0))
			? (Constant*)ConstantAggregateZero::get(T) : CC0;
		std::string GN = "__obf_aggc_" + Twine(AggConstCounter++).str();
		auto* GV = (GlobalVariable*)new GlobalVariable(M, T, true,
			GlobalValue::PrivateLinkage, CC, GN);
		GV->setUnnamedAddr(GlobalValue::UnnamedAddr::Global);
		AggReprs[CC0] = GV;
		return GV;
	}

	// 7. PHIs (should not exist post-demotion), aggregate selects, etc.
	failAgg("unsupported aggregate value kind");
	return nullptr;
}

// ---------------------------------------------------------------------------
// Pre-validation — the safe-skip contract, enforced before any rewrite
// ---------------------------------------------------------------------------
// getOrCreateAggRepr has several failure paths (unsupported leaf types, value
// kinds, index paths, indirect/vararg aggregate calls, volatile loads). When
// one fires MID-normalisation, the rewrites already applied stay in the body:
//   - a Case-3 trampoline whose original call survived (erasure only happens
//     in Phase C) makes the safe-skipped function execute the callee TWICE —
//     side-effect corruption on the native path;
//   - a swapped aggregate return (`ret undef`, Phase B's last loop) makes the
//     safe-skipped function return garbage — this is defect §8.5(4): rustc
//     -O0 hashbrown's capacity_to_buckets/find_insert_index_in_group/
//     reserve_rehash fail emission on vector loads AFTER their returns were
//     swapped, and the growth computation then read undef bucket counts.
// checkAggReprs() walks the full request closure first and fails the function
// with a recorded reason while the IR is still byte-identical; rollbackAggRets
// (VMPass_Impl.cpp failure paths) is the second net for anything that swaps a
// return and then fails emission/verification anyway.
bool VMImpl::checkReprRecursive(Value* V) {
	Type* T = V->getType();
	if (!isVecAggType(T)) return true;  // scalar leaf: always representable
	if (!isSupportedAggType(T)) {
		failAgg("unsupported aggregate leaf type");
		return false;
	}
	// i1-lane vectors: same bit-packed-layout rejection as
	// getOrCreateAggRepr -- caught HERE so the safe-skip happens before any
	// rewrite (byte-identical contract).
	if (isVecAggType(T) && vectorHasI1Lanes(T)) {
		failAgg("vector of i1 lanes unsupported (bit-packed layout)");
		return false;
	}
	if (!AggReprRequested.insert(V).second) return true;  // DAG: checked

	// 1. Argument: representation is the entry alloca; no failure path.
	if (isa<Argument>(V)) return true;

	// 2. Load: materialised; only volatile/atomic loads fail.
	if (auto* LI = dyn_cast<LoadInst>(V)) {
		if (LI->isVolatile() || LI->isAtomic()) {
			failAgg("volatile/atomic aggregate load");
			return false;
		}
		return true;
	}

	// 3. Call: direct, non-vararg callee only. The user-graph escape check runs
	//    in phase 2 (the closure must be complete first).
	if (auto* CI = dyn_cast<CallInst>(V)) {
		Function* Callee = CI->getCalledFunction();
		if (!Callee) { failAgg("indirect aggregate-return call"); return false; }
		if (CI->getFunctionType()->isVarArg()) {
			failAgg("vararg aggregate-return call");
			return false;
		}
		// Aggregate arguments are representation-bound too (case 3 converts
		// them to their representations): recurse so their failure paths
		// (volatile loads, unrepresentable kinds, nested indirect calls)
		// fail the closure while the body is still byte-identical.
		for (unsigned i = 0; i < CI->arg_size(); ++i) {
			Value* A = CI->getArgOperand(i);
			if (isVecAggType(A->getType()) && !checkReprRecursive(A))
				return false;
		}
		return true;
	}

	// 4. insertvalue: path in range; base and aggregate inserted value recurse.
	if (auto* IV = dyn_cast<InsertValueInst>(V)) {
		unsigned NIdx = IV->getNumIndices();
		SmallVector<unsigned, 4> Path(IV->idx_begin(), IV->idx_begin() + NIdx);
		uint64_t Off; Type* FTy;
		if (!aggFieldOffset(T, Path, Off, FTy)) {
			failAgg("insertvalue path out of range");
			return false;
		}
		if (!checkReprRecursive(IV->getAggregateOperand())) return false;
		if (isVecAggType(FTy) &&
			!checkReprRecursive(IV->getInsertedValueOperand())) return false;
		return true;
	}

	// 5. extractvalue (aggregate result): path in range; base recurses.
	if (auto* EV = dyn_cast<ExtractValueInst>(V)) {
		unsigned NIdx = EV->getNumIndices();
		SmallVector<unsigned, 4> Path(EV->idx_begin(), EV->idx_begin() + NIdx);
		uint64_t Off; Type* FTy;
		if (!aggFieldOffset(EV->getAggregateOperand()->getType(), Path, Off, FTy)) {
			failAgg("extractvalue path out of range");
			return false;
		}
		return checkReprRecursive(EV->getAggregateOperand());
	}

	// 5b. Vector lane-wise desugars (item 2): checkVectorDesugars() validated
	//     every shape function-wide before any rewrite, so the closure walk
	//     only needs to recurse into the operand representations (their own
	//     failure paths are cases 1-7 above). extractelement is not a repr
	//     root (scalar result): desugarExtractElements() rewrites it eagerly,
	//     and checkAggReprs() phase 1's EE branch pre-validates its operand.
	if (isa<BinaryOperator>(V) || isa<CmpInst>(V) || isa<SelectInst>(V) ||
		isa<ShuffleVectorInst>(V) || isa<CastInst>(V) ||
		isa<InsertElementInst>(V)) {
		if (!isVecAggType(V->getType())) return true;  // scalar: not a root
		for (unsigned O = 0; O < cast<Instruction>(V)->getNumOperands(); ++O) {
			Value* Op = cast<Instruction>(V)->getOperand(O);
			if (isa<Constant>(Op)) continue;  // case 6 materialises, never fails
			if (!checkReprRecursive(Op)) return false;
		}
		return true;
	}

	// 6. Constant aggregates: materialised as private globals; no failure path.
	if (isa<Constant>(V)) return true;

	// 7. Anything else (selects, freeze, ...) -- getOrCreateAggRepr would fail.
	failAgg("unsupported aggregate value kind");
	return false;
}

// Every user of a trampolined aggregate call must be a context Phase B
// rewrites and erases (scalar extractvalue / aggregate store value / aggregate
// return value) or itself a requested representation whose own users are
// likewise safe. An escaping user (a call argument, an unrequested aggregate
// extractvalue, ...) keeps the original call alive past Phase C, so the
// safe-skipped body would run the callee both via the trampoline and via the
// surviving original. Conservative by design: such functions fail emission
// anyway (the escaping context rejects the aggregate operand), so rejecting
// them here costs no virtualisation coverage -- it only makes the skip clean.
bool VMImpl::usersRewriteSafe(Value* V) {
	SmallPtrSet<Value*, 16> Seen;
	SmallVector<Value*, 8> Work;
	Work.push_back(V);
	while (!Work.empty()) {
		Value* W = Work.pop_back_val();
		for (User* U : W->users()) {
			if (!Seen.insert(U).second) continue;
			if (auto* EV = dyn_cast<ExtractValueInst>(U)) {
				// Scalar-result EVs are always rewritten (Phase B's EVs list).
				// Aggregate-result EVs are rewritten only when requested.
				if (!isVecAggType(EV->getType())) continue;
				if (!AggReprRequested.count(EV)) return false;
				Work.push_back(EV);
				continue;
			}
			if (isa<StoreInst>(U)) continue;   // aggregate-value store: rewritten
			if (isa<ReturnInst>(U))  continue; // aggregate return: swapped+journalled
			if (auto* IV = dyn_cast<InsertValueInst>(U)) {
				// IVs consume W only as base or inserted value (aggregate type).
				if (!AggReprRequested.count(IV)) return false;
				Work.push_back(IV);
				continue;
			}
			// extractelement: eagerly rewritten (desugarExtractElements) --
			// consumes W's representation only through the
			// getOrCreateAggRepr recursion, then is erased; always a safe
			// user.
			if (isa<ExtractElementInst>(U)) continue;
			// Vector -> scalar bitcast: eagerly rewritten
			// (desugarScalarResultBitcasts) -- same contract as
			// extractelement. (A BitCastInst user of a vecAgg W with a
			// non-vector result is necessarily this shape; scalar -> scalar
			// bitcasts never have W as an operand, since W is a repr root.)
			if (isa<BitCastInst>(U) && !isVecAggType(U->getType())) continue;
			// Vector lane-wise desugar users (item 2): consume W only through
			// the getOrCreateAggRepr recursion, and are erased with their
			// consumers -- safe iff themselves requested (their own users are
			// then checked recursively). An UNrequested vector user keeps W
			// alive past Phase C beside its trampoline: the §8.6(2)
			// double-execution shape.
			if ((isa<BinaryOperator>(U) || isa<CmpInst>(U) || isa<SelectInst>(U) ||
				 isa<ShuffleVectorInst>(U) || isa<CastInst>(U) ||
				 isa<InsertElementInst>(U)) &&
				isVecAggType(U->getType())) {
				if (!AggReprRequested.count(U)) return false;
				Work.push_back(U);
				continue;
			}
			// Call arguments, scalar selects, unrequested EVs, ...: escape.
			return false;
		}
	}
	return true;
}

bool VMImpl::checkAggReprs() {
	// Phase 1: mark the full request closure exactly as Phase B's roots walk
	// it, validating every representability condition on the way.
	for (BasicBlock& BB : F)
		for (Instruction& I : BB) {
			// extractelement: its result is a scalar leaf (never a repr
			// root), but desugarExtractElements() binds its operand's
			// representation -- pre-validate that operand so the closure
			// (and the phase-2 escape check for trampolined calls) sees it.
			if (auto* EE = dyn_cast<ExtractElementInst>(&I)) {
				if (!checkReprRecursive(EE->getOperand(0))) return false;
				continue;
			}
			if (auto* BC = dyn_cast<BitCastInst>(&I)) {
				// Vector -> scalar bitcast: its result is a scalar leaf (never
				// a repr root), but desugarScalarResultBitcasts() binds its
				// operand's representation -- pre-validate that operand so the
				// closure (and the phase-2 escape check for trampolined
				// calls) sees it. Scalar -> vector bitcasts are repr roots
				// reached through the normal root walk (5b's CastInst case).
				if (isVecAggType(BC->getOperand(0)->getType()))
					if (!checkReprRecursive(BC->getOperand(0))) return false;
				continue;
			}
			if (auto* EV = dyn_cast<ExtractValueInst>(&I)) {
				if (isVecAggType(EV->getType())) continue;  // not a root
				unsigned NIdx = EV->getNumIndices();
				SmallVector<unsigned, 4> Path(EV->idx_begin(),
					EV->idx_begin() + NIdx);
				uint64_t Off; Type* FTy;
				if (!aggFieldOffset(EV->getAggregateOperand()->getType(),
						Path, Off, FTy)) {
					failAgg("extractvalue path out of range");
					return false;
				}
				if (!checkReprRecursive(EV->getAggregateOperand()))
					return false;
				continue;
			}
			if (auto* SI = dyn_cast<StoreInst>(&I)) {
				if (!isVecAggType(SI->getValueOperand()->getType()))
					continue;
				if (!checkReprRecursive(SI->getValueOperand())) return false;
				continue;
			}
			if (auto* RI = dyn_cast<ReturnInst>(&I)) {
				Value* RV = RI->getReturnValue();
				if (!RV || !isVecAggType(RV->getType())) continue;
				if (!checkReprRecursive(RV)) return false;
			}
		}

	// Phase 2: user-graph escape check for every trampolined call -- after the
	// closure is complete, so users requested via other roots are already
	// marked in AggReprRequested.
	SmallVector<Value*, 8> Calls;
	for (Value* RV : AggReprRequested)
		if (isa<CallInst>(RV)) Calls.push_back(RV);
	for (Value* CI : Calls)
		if (!usersRewriteSafe(CI)) {
			failAgg("aggregate call result escapes to a non-rewritten user");
			return false;
		}
	return true;
}

// Undo every journalled aggregate-return swap (see AggRetSwaps in
// VMPass_Impl.h). Called from VMImpl::run on every failure path that runs
// after normalizeAggregates(), so a safe-skipped function never returns undef.
void VMImpl::rollbackAggRets() {
	for (const AggRetSwap& S : AggRetSwaps) {
		Value* Cur = S.RI->getReturnValue();
		if (!Cur || !isa<UndefValue>(Cur)) continue;  // not swapped, or done
		// A load off the representation IS the original value: the leaf copies
		// that fill it are part of the body and execute natively too. Padding
		// bytes stay as the copies left them -- aggregate padding is never
		// observed (flattenAggLeaves documents the same contract).
		IRBuilder<> B(S.RI);
		S.RI->setOperand(0, B.CreateLoad(S.Ty, S.Repr, "vm.ret.rollback"));
	}
	AggRetSwaps.clear();
}

// See the declaration in VMPass_Impl.h: every post-normalisation failure path
// that keeps the function native calls this after rollbackAggRets(), so an
// aggregate argument's representation alloca (empty until the wrapper fills
// it) holds the incoming argument's bits for the body's native leaf reads.
void VMImpl::fillAggArgReprsNatively() {
	for (const auto& D : E.AggArgAllocas) {
		if (!D.BodyAlloca || !D.Arg) continue;
		// Insert right after the representation alloca. createEntryAlloca
		// keeps allocas in the entry alloca prefix, so this position dominates
		// every use of the alloca in the (native) body.
		Instruction* Next = D.BodyAlloca->getNextNode();
		IRBuilder<> B(D.BodyAlloca->getParent());
		if (Next) B.SetInsertPoint(Next);
		B.CreateStore(D.Arg, D.BodyAlloca, D.BodyAlloca);
	}
}

// ---------------------------------------------------------------------------
// Main normalisation pass
// ---------------------------------------------------------------------------
bool VMImpl::normalizeAggregates() {
	// Vector-instruction desugars (item 2): validate every vector-related
	// instruction FIRST (zero rewrites, safe-skip contract), then run the
	// closure pre-validation -- which now also walks extractelement operands
	// (checkAggReprs phase 1's EE branch) -- and only then eagerly rewrite
	// extractelement into GEP + scalar leaf load. Everything that could
	// corrupt the safe-skip path (Case-3 trampolines the rewrite may request,
	// return swaps) stays behind the byte-identical pre-validation.
	if (!checkVectorDesugars()) return false;

	// Pre-validation: fail clean (zero rewrites) on anything
	// getOrCreateAggRepr could not represent. See checkAggReprs()'s comment.
	if (!checkAggReprs()) return false;

	if (!desugarExtractElements()) return false;

	// Vector -> scalar bitcasts: same eager-rewrite contract as
	// extractelement (validated above, pre-validated by checkAggReprs).
	if (!desugarScalarResultBitcasts()) return false;

	// Phase A: constant-fold struct-pointee GEPs into single-index i8
	// byte-offset GEPs. The emitter's generic GEP encoding computes
	// offset = idx x sizeof(result-element), which is wrong for padded struct
	// layouts; folding here both fixes field access and retires that hazard
	// for virtualised code. Non-constant struct GEP indices fail the function
	// (the emitter would miscompute); array/vector/scalar-pointee GEPs are
	// left alone (uniform strides -- the emitter's path is exact for them).
	SmallVector<GetElementPtrInst*, 16> StructGeps;
	for (BasicBlock& BB : F)
		for (Instruction& I : BB)
			if (auto* G = dyn_cast<GetElementPtrInst>(&I))
				if (G->getSourceElementType()->isStructTy())
					StructGeps.push_back(G);

	for (GetElementPtrInst* G : StructGeps) {
		uint64_t Off = 0;
		if (!foldGepOffset(G, Off)) {
			failAgg("non-constant struct GEP index (emitter offset would miscompute)");
			return false;
		}
		IRBuilder<> B(G);
		Value* NG = B.CreateGEP(I8Ty, G->getPointerOperand(),
			B.getInt64(Off), "agg.gep");
		G->replaceAllUsesWith(NG);
		DeadAggInsns.push_back(G);
	}

	// Phase B: snapshot the aggregate-touching instructions, then rewrite.
	SmallVector<ExtractValueInst*, 16> EVs;
	SmallVector<StoreInst*, 16> AggStores;
	SmallVector<ReturnInst*, 8> AggRets;
	for (BasicBlock& BB : F)
		for (Instruction& I : BB) {
			if (auto* EV = dyn_cast<ExtractValueInst>(&I))
				if (!isVecAggType(EV->getType())) EVs.push_back(EV);
			if (auto* SI = dyn_cast<StoreInst>(&I))
				if (isVecAggType(SI->getValueOperand()->getType()))
					AggStores.push_back(SI);
			if (auto* RI = dyn_cast<ReturnInst>(&I))
				if (RI->getReturnValue() &&
					isVecAggType(RI->getReturnValue()->getType()))
					AggRets.push_back(RI);
		}

	for (ExtractValueInst* EV : EVs) {
		Value* BRepr = getOrCreateAggRepr(EV->getAggregateOperand());
		if (!BRepr) return false;
		unsigned NIdx = EV->getNumIndices();
		SmallVector<unsigned, 4> Path(EV->idx_begin(), EV->idx_begin() + NIdx);
		uint64_t Off; Type* FTy;
		if (!aggFieldOffset(EV->getAggregateOperand()->getType(), Path, Off, FTy)) {
			failAgg("extractvalue path out of range");
			return false;
		}
		IRBuilder<> B(EV);
		Value* G = B.CreateGEP(I8Ty, BRepr, B.getInt64(Off), "agg.eg");
		Value* L = loadAggLeaf(G, FTy, EV);
		EV->replaceAllUsesWith(L);
		DeadAggInsns.push_back(EV);
	}

	for (StoreInst* SI : AggStores) {
		Value* VRepr = getOrCreateAggRepr(SI->getValueOperand());
		if (!VRepr) return false;
		leafCopyAgg(VRepr, SI->getPointerOperand(),
			SI->getValueOperand()->getType(), SI);
		DeadAggInsns.push_back(SI);
	}

	for (ReturnInst* RI : AggRets) {
		Value* RV = RI->getReturnValue();
		Value* Repr = getOrCreateAggRepr(RV);
		if (!Repr) return false;
		// Swap the ret operand to an undef of the same type: the original
		// aggregate value loses its last user and is erased in Phase C (a
		// surviving aggregate-typed instruction would fail Pass 1), while the
		// emitter still resolves the return through the map entry below
		// (OP_RET_VOID + the representation's preg slot).
		// The swap is journalled: if emission/verification fails downstream,
		// the function safe-skips and runs natively -- rollbackAggRets()
		// restores a faithful return value on every such path (§8.5(4):
		// un-rolled-back `ret undef` is what panicked hashbrown).
		Value* U = UndefValue::get(RV->getType());
		AggReprs[U] = Repr;
		AggRetSwaps.push_back({ RI, Repr, RV->getType() });
		RI->setOperand(0, U);
	}

	// Phase C: erase rewritten instructions. Erasure must reach a fixpoint:
	// a rewritten consumer (extractvalue / store / ret operand) keeps its
	// operand (the aggregate call / insertvalue / load) alive until the
	// consumer itself is erased, so sweep repeatedly. Instructions that still
	// have live users after the fixpoint (consumers we do not rewrite -- e.g.
	// aggregate call arguments) stay in place: the emitter rejects them and
	// the function safe-skips. Never half-virtualise.
	bool Changed = true;
	while (Changed) {
		Changed = false;
		for (size_t Idx = 0; Idx < DeadAggInsns.size(); ++Idx) {
			Instruction* D = DeadAggInsns[Idx];
			if (!D || !D->use_empty()) continue;
			D->eraseFromParent();
			DeadAggInsns[Idx] = nullptr;
			Changed = true;
		}
	}

	// Phase C2: sweep aggregate-typed instructions that no representation was
	// ever requested for -- dead code rustc -O0 leaves behind (an unused
	// `call {i64,i64} @f()`, a dropped insertvalue chain). Left in place they
	// fail Pass 1's pre-assignment ("aggregate result not representable") and
	// safe-skip the WHOLE function, so:
	//   - aggregate-returning direct calls are rewritten to the sret
	//     trampoline as void calls (side effects preserved -- the call still
	//     happens; only a non-memory-free callee takes this route, otherwise
	//     the call is simply erased),
	//   - pure aggregates (extractvalue / insertvalue / non-volatile loads /
	//     selects / freeze) are erased when user-less.
	// Fixpoint: erasing one instruction can make its producers user-less.
	// Instructions with live users stay (documented safe-skip above).
	bool C2 = true;
	while (C2) {
		C2 = false;
		SmallVector<Instruction*, 32> AggInsns;
		for (BasicBlock& BB : F)
			for (Instruction& I : BB)
				if (isVecAggType(I.getType()) && !isa<Argument>(&I) &&
					!isa<AllocaInst>(&I))
					AggInsns.push_back(&I);
		for (Instruction* D : AggInsns) {
			if (!D->use_empty()) continue;
			if (auto* CI = dyn_cast<CallInst>(D)) {
				Function* Callee = CI->getCalledFunction();
				if (!Callee || CI->getFunctionType()->isVarArg())
					continue;  // indirect/vararg: leave for the safe-skip
				if (!Callee->doesNotAccessMemory() ||
					Callee->hasFnAttribute(Attribute::NoReturn)) {
					// May have side effects (or aborts): keep the call via a
					// trampoline -- erasure would change semantics.
					Function* W = getOrBuildAggTrampoline(Callee);
					if (!W) return false;
					AllocaInst* Out = createEntryAlloca(CI->getType(), "agg.ret.dead");
					SmallVector<Value*, 17> Args;
					Args.push_back(Out);
					for (unsigned i = 0; i < CI->arg_size(); ++i) {
						Value* A = CI->getArgOperand(i);
						// Aggregate arguments: same representation binding as
						// case 3 -- the trampoline (native IR) loads them back
						// into the callee's declared parameter type.
						if (isVecAggType(A->getType())) {
							Value* R = getOrCreateAggRepr(A);
							if (!R) return false;
							Args.push_back(R);
						} else {
							Args.push_back(A);
						}
					}
					CallInst::Create(W, Args, "", CI);
					D->eraseFromParent();
					C2 = true;
					continue;
				}
				// ReadNone callee + unused result: erasure is semantics-preserving.
				D->eraseFromParent();
				C2 = true;
				continue;
			}
			if (auto* LI = dyn_cast<LoadInst>(D)) {
				if (LI->isVolatile())
					continue;  // side effect: leave for the safe-skip
			}
			D->eraseFromParent();
			C2 = true;
		}
	}

	return true;
}

// ---------------------------------------------------------------------------
// Vector-instruction desugars (item 2 / F12)
// ---------------------------------------------------------------------------
// LLVM 23's isAggregateType() excludes fixed vectors, so the Phase-1 gates
// never bound vector SSA values and the emitter rejected every vector
// instruction: rustc/clang -O3 vectorised functions safe-skipped wholesale
// (F12, docs/VM.md "What is NOT supported"). These desugars close that gap
// on the existing representation machinery -- a vector value binds to an
// entry alloca exactly like a struct, and each lane-wise operation moves or
// combines scalar leaves through GEP(i8, byte-offset) + loadAggLeaf /
// storeAggLeaf:
//
//   extractelement -> eagerly rewritten (desugarExtractElements): GEP(i8,
//       lane-offset) off the operand's representation + a scalar leaf load,
//       RAUW, erase. checkAggReprs() phase 1's EE branch pre-validates the
//       operand before any rewrite runs.
//   insertelement / shufflevector / bitcast / select / binary ops / compares
//   / vector casts -> getOrCreateAggRepr cases (5b) that rebuild the value
//       lane-wise into a fresh representation, on demand.
//   (LLVM 23 rejects insertvalue/extractvalue on vector types -- the IV/EV
//   indexed-type walk does not cover vectors -- so the index ops cannot
//   route through an IV/EV intermediate; constant, in-range lane indices
//   are validated by checkVectorDesugars().)
//
// checkVectorDesugars() validates EVERY vector-related instruction in the
// function BEFORE any rewrite touches the body (safe-skip contract: an
// unrepresentable vector fails with the IR byte-identical). The rewrite
// cases mirror this validation -- a shape reaching them unvalidated is a
// bug, not a skip reason.
bool VMImpl::checkVectorDesugars() {
	// A "scalar leaf" is a type the representation machinery can move:
	// isSupportedAggType accepts exactly {i1,i8,i16,i32,i64,ptr,f32,f64}
	// for non-aggregates (and recurses for aggregates -- excluded here).
	auto ScalarLeaf = [](Type* T) {
		return isSupportedAggType(T) && !isVecAggType(T);
	};
	// Lane-wise gate: result is a FIXED vector with supported scalar lanes
	// (nested vector lanes cannot be copied lane-wise under the current
	// representation contract).
	auto LaneOK = [&](Type* T, StringRef What) {
		auto* VT = (T && isVecAggType(T)) ? dyn_cast<FixedVectorType>(T) : nullptr;
		if (!VT) {
			failAgg((Twine(What) + ": non-fixed-vector or scalar result").str());
			return false;
		}
		if (!ScalarLeaf(VT->getElementType())) {
			failAgg((Twine(What) + ": unsupported or nested lane type").str());
			return false;
		}
		return true;
	};
	for (BasicBlock& BB : F)
		for (Instruction& I : BB) {
			if (auto* IE = dyn_cast<InsertElementInst>(&I)) {
				if (!LaneOK(IE->getType(), "insertelement")) return false;
				auto* MC = dyn_cast<ConstantInt>(IE->getOperand(2));
				if (!MC) { failAgg("non-constant insertelement index"); return false; }
				if (MC->getZExtValue() >=
					cast<FixedVectorType>(IE->getType())->getNumElements()) {
					failAgg("insertelement index out of range"); return false;
				}
				continue;
			}
			if (auto* EE = dyn_cast<ExtractElementInst>(&I)) {
				// The RESULT is the scalar leaf; the lane-wise gate applies to
				// the vector OPERAND.
				Type* VTy = EE->getOperand(0)->getType();
				if (!LaneOK(VTy, "extractelement")) return false;
				auto* MC = dyn_cast<ConstantInt>(EE->getOperand(1));
				if (!MC) { failAgg("non-constant extractelement index"); return false; }
				if (MC->getZExtValue() >=
					cast<FixedVectorType>(VTy)->getNumElements()) {
					failAgg("extractelement index out of range"); return false;
				}
				continue;
			}
			if (auto* SV = dyn_cast<ShuffleVectorInst>(&I)) {
				if (!LaneOK(SV->getType(), "shufflevector")) return false;
				auto* VT0 = dyn_cast<FixedVectorType>(SV->getOperand(0)->getType());
				auto* VT1 = dyn_cast<FixedVectorType>(SV->getOperand(1)->getType());
				if (!VT0 || !VT1 || !ScalarLeaf(VT0->getElementType()) ||
					!ScalarLeaf(VT1->getElementType())) {
					failAgg("shufflevector input with unsupported or nested lane type");
					return false;
				}
				unsigned Total = VT0->getNumElements() + VT1->getNumElements();
				// LLVM 23 keeps the mask off the operand list (a decoded
				// ShuffleMask member; undef lanes read PoisonMaskElem == -1),
				// so every lane is already an int: only the range check
				// remains.
				for (int M : SV->getShuffleMask())
					if (M != PoisonMaskElem && (unsigned)M >= Total) {
						failAgg("shuffle mask lane out of range");
						return false;
					}
				continue;
			}
			if (auto* BC = dyn_cast<BitCastInst>(&I)) {
				Type* STy = BC->getOperand(0)->getType();
				Type* DTy = BC->getType();
				bool SVec = isVecAggType(STy), DVec = isVecAggType(DTy);
				if (!SVec && !DVec) continue;   // scalar bitcast: emitter's domain
				const DataLayout& DL = M.getDataLayout();
				if (SVec && DVec) {
					// vecAgg -> vecAgg: byte-level reinterpretation (5b's
					// leafCopyAgg), equal data-layout size required.
					if (!isSupportedAggType(STy) || !isSupportedAggType(DTy)) {
						failAgg("unsupported bitcast vector type"); return false;
					}
					if (DL.getTypeSizeInBits(STy) != DL.getTypeSizeInBits(DTy)) {
						failAgg("bitcast size mismatch"); return false;
					}
					continue;
				}
				// Vector <-> scalar (gap follow-up to item 2). A bitcast
				// reinterprets the same bits, so both directions are exact
				// byte-level moves provided the two sides agree on
				// data-layout size and the scalar side sits in the emitter's
				// scalar domain (ptr / f32 / f64 / 8-64-bit ints). The
				// vec->scalar direction is eagerly desugared into a leaf load
				// (desugarScalarResultBitcasts); the scalar->vec direction is
				// a repr root rebuilt by 5b's temp-alloca path. i1-lane
				// vectors are rejected downstream -- checkReprRecursive's
				// bit-packed-layout check fires before any rewrite.
				Type* VecSide  = SVec ? STy : DTy;
				Type* ScalSide = SVec ? DTy : STy;
				if (!isSupportedAggType(VecSide)) {
					failAgg("unsupported bitcast vector type"); return false;
				}
				if (!(ScalSide->isPointerTy() || ScalSide->isFloatTy() ||
				      ScalSide->isDoubleTy() ||
				      (ScalSide->isIntegerTy() &&
				       (ScalSide->getIntegerBitWidth() == 8 ||
				        ScalSide->getIntegerBitWidth() == 16 ||
				        ScalSide->getIntegerBitWidth() == 32 ||
				        ScalSide->getIntegerBitWidth() == 64)))) {
					failAgg("unsupported bitcast scalar side"); return false;
				}
				if (DL.getTypeSizeInBits(STy) != DL.getTypeSizeInBits(DTy)) {
					failAgg("bitcast size mismatch"); return false;
				}
				continue;
			}
			if (auto* CAST = dyn_cast<CastInst>(&I)) {
				// Vector casts (trunc/zext/sext/fpext/fptrunc/fptoui/fptosi/
				// uitofp/sitofp). BitCastInst handled above; the pointer casts
				// are out of scope for vector operands.
				Type* STy = CAST->getOperand(0)->getType();
				Type* DTy = CAST->getType();
				if (!isVecAggType(STy) && !isVecAggType(DTy)) continue;
				if (!isVecAggType(STy) || !isVecAggType(DTy)) {
					failAgg("vector-scalar cast (out of scope)"); return false;
				}
				auto* SVT = dyn_cast<FixedVectorType>(STy);
				auto* DVT = dyn_cast<FixedVectorType>(DTy);
				if (!SVT || !DVT ||
					SVT->getNumElements() != DVT->getNumElements() ||
					!ScalarLeaf(SVT->getElementType()) ||
					!ScalarLeaf(DVT->getElementType())) {
					failAgg("vector cast shape/lane mismatch"); return false;
				}
				switch (CAST->getOpcode()) {
				case Instruction::Trunc: case Instruction::ZExt:
				case Instruction::SExt: case Instruction::FPTrunc:
				case Instruction::FPExt: case Instruction::FPToUI:
				case Instruction::FPToSI: case Instruction::UIToFP:
				case Instruction::SIToFP:
					break;
				default:
					failAgg("unsupported vector cast opcode"); return false;
				}
				continue;
			}
			if (auto* SEL = dyn_cast<SelectInst>(&I)) {
				if (!isVecAggType(SEL->getType())) continue;  // scalar: emitter's
				if (!LaneOK(SEL->getType(), "vector select")) return false;
				Type* CTy = SEL->getOperand(0)->getType();
				if (CTy->isIntegerTy(1)) continue;
				auto* CVT = dyn_cast<FixedVectorType>(CTy);
				auto* RVT = cast<FixedVectorType>(SEL->getType());
				if (!CVT || CVT->getNumElements() != RVT->getNumElements() ||
					!CVT->getElementType()->isIntegerTy(1)) {
					failAgg("vector select condition must be i1 or <N x i1>");
					return false;
				}
				continue;
			}
			if (auto* BIN = dyn_cast<BinaryOperator>(&I)) {
				if (!isVecAggType(BIN->getType())) continue;  // scalar: emitter's
				if (!LaneOK(BIN->getType(), "vector binop")) return false;
				continue;
			}
			if (auto* CMP = dyn_cast<CmpInst>(&I)) {
				if (!isVecAggType(CMP->getType())) continue;  // scalar: emitter's
				if (!LaneOK(CMP->getType(), "vector compare")) return false;
				continue;
			}
		}
	return true;
}

// Eagerly rewrite every extractelement into its representation equivalent:
// GEP(i8, lane-offset) off the operand's representation + a scalar leaf load,
// then RAUW + erase. (The first iteration of this pass replaced
// insertelement/extractelement by insertvalue/extractvalue -- LLVM 23 REJECTS
// IV/EV on vector types ("extractvalue operand must be aggregate type";
// getIndexedType() returns null for vectors and trips checkGEPType in the EV
// constructor), so the lane-wise machinery has to bind them directly.)
//
// Runs AFTER checkVectorDesugars() (every index is constant and in range by
// then) and AFTER checkAggReprs() -- the closure walk pre-validates every
// extractelement operand (checkAggReprs phase 1's EE branch), so a
// getOrCreateAggRepr failure here can only hit shapes the closure already
// accepted; a function that safe-skips later runs natively on the rewritten
// body with identical semantics (GEP+leaf-load is faithful, and any Case-3
// trampoline this requests erases its original in Phase C -- the §8.6(2)
// double-execution window stays closed because the escape check ran first).
bool VMImpl::desugarExtractElements() {
	SmallVector<ExtractElementInst*, 8> EEs;
	for (BasicBlock& BB : F)
		for (Instruction& I : BB)
			if (auto* EE = dyn_cast<ExtractElementInst>(&I)) EEs.push_back(EE);

	for (ExtractElementInst* EE : EEs) {
		Value* V = EE->getOperand(0);
		Value* VRepr = getOrCreateAggRepr(V);
		if (!VRepr) return false;   // failAgg already recorded the reason
		unsigned Idx =
			(unsigned)cast<ConstantInt>(EE->getOperand(1))->getZExtValue();
		uint64_t Off; Type* LeafTy;
		if (!aggFieldOffset(V->getType(), ArrayRef<unsigned>(&Idx, 1),
				Off, LeafTy)) {
			failAgg("extractelement lane offset out of range");
			return false;
		}
		IRBuilder<> B(EE);
		Value* G = B.CreateGEP(I8Ty, VRepr, B.getInt64(Off), "ve.g");
		Value* L = loadAggLeaf(G, LeafTy, EE);
		EE->replaceAllUsesWith(L);
		EE->eraseFromParent();
	}
	return true;
}

// Vector -> scalar bitcasts (gap follow-up to item 2): eagerly rewrite each
// into a byte-GEP + scalar leaf load off the operand's representation. The
// bitcast's result is a scalar leaf (never a repr root); checkVectorDesugars()
// validated the shape function-wide (equal DL size, scalar in the emitter's
// domain) and checkAggReprs() phase 1's BC branch pre-validated the operand's
// representation, so everything that could corrupt the safe-skip path stays
// behind the pre-validation -- same contract as desugarExtractElements().
bool VMImpl::desugarScalarResultBitcasts() {
	SmallVector<BitCastInst*, 8> BCs;
	for (BasicBlock& BB : F)
		for (Instruction& I : BB)
			if (auto* BC = dyn_cast<BitCastInst>(&I))
				if (isVecAggType(BC->getOperand(0)->getType()) &&
					!isVecAggType(BC->getType()))
					BCs.push_back(BC);

	for (BitCastInst* BC : BCs) {
		Value* V = BC->getOperand(0);
		Value* VRepr = getOrCreateAggRepr(V);
		if (!VRepr) return false;   // failAgg already recorded the reason
		Type* STy = BC->getType();
		IRBuilder<> B(BC);
		Value* G = B.CreateGEP(I8Ty, VRepr, B.getInt64(0), "vs.bc");
		Value* L = loadAggLeaf(G, STy, BC);
		BC->replaceAllUsesWith(L);
		BC->eraseFromParent();
	}
	return true;
}

} // namespace llvm