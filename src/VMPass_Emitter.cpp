// ============================================================================
// VMPass_Emitter.cpp — Code Virtualisation pass: Bytecode Emitter impl
// ============================================================================

#include "llvm/Transforms/Obfuscator/VMPass_Emitter.h"

#include "llvm/ADT/DenseMap.h"
#include "llvm/ADT/SmallVector.h"
#include "llvm/ADT/Statistic.h"

#include "llvm/ADT/STLExtras.h"
#include "llvm/IR/BasicBlock.h"
#include "llvm/IR/CFG.h"
#include "llvm/IR/Constants.h"
#include "llvm/IR/DerivedTypes.h"
#include "llvm/IR/Function.h"
#include "llvm/IR/Instructions.h"
#include "llvm/IR/Module.h"
#include "llvm/Support/raw_ostream.h"

#include "llvm/Config/llvm-config.h" // LLVM_VERSION_MAJOR

#include "llvm/Transforms/Obfuscator/VMPass_ISA.h"

#include <cstdlib>

using namespace llvm;

#define DEBUG_TYPE "vm"

// LLVM 23 split the unified `Br` opcode into `UncondBr`/`CondBr`
// (llvm/llvm-project#184027). Match both spellings across supported LLVM
// versions so the emitter builds against LLVM 22 and 23 alike.
static inline bool isBranchOpcode(unsigned Op) {
#if LLVM_VERSION_MAJOR >= 23
	return Op == Instruction::UncondBr || Op == Instruction::CondBr;
#else
	return Op == Instruction::Br;
#endif
}

STATISTIC(VMBytecodeBytes, "Total bytecode bytes emitted (v7)");
STATISTIC(VMVirtRegs, "Virtual register slots allocated (v7)");

// isize / bsize / emit(Instruction) / emit(BasicBlock) / run() 

uint32_t BytecodeEmitter::isize(Instruction* I) {
	if (isa<AllocaInst>(I) || isa<UnreachableInst>(I)) return 0;
	unsigned Op = I->getOpcode(); Type* Ty = I->getType();
	// i32/i64 binops (separate opcodes for i32 vs i64)
	if (Op == Instruction::Add || Op == Instruction::Sub || Op == Instruction::Mul ||
		Op == Instruction::And || Op == Instruction::Or || Op == Instruction::Xor ||
		Op == Instruction::Shl || Op == Instruction::LShr || Op == Instruction::AShr ||
		Op == Instruction::SDiv || Op == Instruction::UDiv ||
		Op == Instruction::SRem || Op == Instruction::URem) {
		if (Ty->isIntegerTy(32) || Ty->isIntegerTy(64)) return 5;
		// Narrow logic ops ride the i32 vreg file: bool/byte slots hold
		// canonical 0/1 resp. 0-255 (every producer -- loads zext, casts mask,
		// call returns zext+mask, args zext -- canonicalises), so and/or/xor
		// at i32 width are exact i1/i8/i16 semantics (rustc emits
		// `xor i1 %b, true` for `!b`, `and i8 %x, 31` in str/search glue).
		// Narrow (i8/i16) add/sub/mul ride the same bank: canonical operands
		// plus a mask-at-production inside the handler give exact
		// two's-complement low bits (BS_ADD8..BS_MUL16); nsw/nuw are dropped
		// (an overflowed native add is poison anyway, the VM wraps).
		// Shifts/div on narrow widths are left unsupported (shift amounts and
		// carry/poison semantics would not survive i32-width execution).
		if (Ty->isIntegerTy() &&
			(Ty->getIntegerBitWidth() == 1 ||
			 Ty->getIntegerBitWidth() == 8 ||
			 Ty->getIntegerBitWidth() == 16) &&
			(Op == Instruction::And || Op == Instruction::Or ||
			 Op == Instruction::Xor)) return 5;
		if (Ty->isIntegerTy() &&
			(Ty->getIntegerBitWidth() == 8 ||
			 Ty->getIntegerBitWidth() == 16) &&
			(Op == Instruction::Add || Op == Instruction::Sub ||
			 Op == Instruction::Mul)) return 5;
		markUnsupported(I); return 0;
	}
	// float binary ops
	if (Op == Instruction::FAdd || Op == Instruction::FSub ||
		Op == Instruction::FMul || Op == Instruction::FDiv || Op == Instruction::FRem) {
		if (Ty->isFloatTy() || Ty->isDoubleTy()) return 5;
		markUnsupported(I); return 0;
	}

	// fneg operator
	if (Op == Instruction::FNeg)
	{
		if (Ty->isFloatTy() || Ty->isDoubleTy()) return 3;
		markUnsupported(I); return 0;
	}

	// FCmp
	if (Op == Instruction::FCmp) {
		Type* T0 = I->getOperand(0)->getType();
		if (T0->isFloatTy() || T0->isDoubleTy()) return 5;
		markUnsupported(I); return 0;
	}
	// float casts
	if (Op == Instruction::FPExt || Op == Instruction::FPTrunc) {
		Type* ST = I->getOperand(0)->getType();
		if ((ST->isFloatTy() || ST->isDoubleTy()) && (Ty->isFloatTy() || Ty->isDoubleTy())) return 4;
		markUnsupported(I); return 0;
	}
	if (Op == Instruction::FPToSI || Op == Instruction::FPToUI) {
		Type* ST = I->getOperand(0)->getType();
		if (!(ST->isFloatTy() || ST->isDoubleTy())) { markUnsupported(I); return 0; }
		if (Ty->isIntegerTy(32) || Ty->isIntegerTy(64)) return 4;
		markUnsupported(I); return 0;
	}
	if (Op == Instruction::SIToFP || Op == Instruction::UIToFP) {
		Type* ST = I->getOperand(0)->getType();
		if (!(Ty->isFloatTy() || Ty->isDoubleTy())) { markUnsupported(I); return 0; }
		if (ST->isIntegerTy(32) || ST->isIntegerTy(64)) return 4;
		markUnsupported(I); return 0;
	}

	if (Op == Instruction::ICmp) {
		auto* CI = cast<ICmpInst>(I);
		Type* T0 = CI->getOperand(0)->getType();
		Type* T1 = CI->getOperand(1)->getType();
		if (T0->isIntegerTy(32) && T1->isIntegerTy(32)) return 5;
		if (T0->isIntegerTy(64) && T1->isIntegerTy(64)) return 5;
		// Narrow integer compares (i1/i8/i16) ride the i32 vreg file: every
		// producer of a narrow value canonicalises it there (loads zext, casts
		// mask, call returns zext), so an i32-width OP_ICMP is exact for all
		// predicates -- unsigned by construction, signed on non-negative
		// values. rustc emits `icmp eq i16`/`icmp ne i8` in slice/str search
		// glue. Pointer compares never reach here (Tier H desugars them to
		// ptrtoint+i64 in the normaliser).
		if (T0->isIntegerTy() && T1 == T0 && T0->getIntegerBitWidth() <= 16)
			return 5;
		markUnsupported(I); return 0;
	}

	if (Op == Instruction::ZExt) {
		unsigned W = I->getOperand(0)->getType()->getIntegerBitWidth();
		if (Ty->isIntegerTy(32) && (W == 1 || W == 8 || W == 16)) return 4;
		if (Ty->isIntegerTy(64) && (W == 1 || W == 8 || W == 16 || W == 32)) return 4;
		// Narrow destinations ride the i32 vreg file: `zext i1 %b to i8` is how
		// rustc materialises a bool into a u8 (storage, comparisons, bit
		// patterns). CK_ZEXT1 (src & 1) yields a canonical 0/1 -- a valid i8
		// or i16 value; CK_ZEXT8 covers zext i8 -> i16. Only low bits of the
		// source matter for these kinds, so any source canonicalisation holds.
		if (Ty->isIntegerTy()) {
			unsigned DW = Ty->getIntegerBitWidth();
			if (DW > 32) { markUnsupported(I); return 0; }
			if (W == 1 && DW >= 8) return 4;   // dst i8/i16 (i32 handled above)
			if (W == 8 && DW == 16) return 4;  // dst i16
			markUnsupported(I); return 0;
		}
		markUnsupported(I); return 0;
	}
	if (Op == Instruction::SExt) {
		unsigned W = I->getOperand(0)->getType()->getIntegerBitWidth();
		if (Ty->isIntegerTy(32) && (W == 8 || W == 16)) return 4;
		if (Ty->isIntegerTy(64) && (W == 8 || W == 16 || W == 32)) return 4;
		markUnsupported(I); return 0;
	}
	if (Op == Instruction::Trunc) {
		unsigned W = Ty->getIntegerBitWidth();
		Type* STy = I->getOperand(0)->getType();
		if (STy->isIntegerTy(32) && (W == 1 || W == 8 || W == 16)) return 4;
		if (STy->isIntegerTy(64) && (W == 1 || W == 8 || W == 16 || W == 32)) return 4;
		// Narrow sources ride the i32 vreg file: `trunc nuw i8 %x to i1` is
		// rustc's i8->bool conversion. CK_TRUNC1 (src & 1) reads bit 0 -- the
		// trunc result is exact for ANY upper-bit content of the source vreg;
		// CK_TRUNC8 (src & 0xFF) likewise for trunc i16 -> i8.
		if (STy->isIntegerTy()) {
			unsigned SW = STy->getIntegerBitWidth();
			if (SW > 32) { markUnsupported(I); return 0; }
			if (W == 1 && SW >= 8) return 4;    // src i8/i16 (i32 handled above)
			if (W == 8 && SW == 16) return 4;   // src i16
			markUnsupported(I); return 0;
		}
		markUnsupported(I); return 0;
	}
	if (Op == Instruction::Select) {
		auto* SI = cast<SelectInst>(I);
		Type* RT = SI->getType();
		Type* CT = SI->getCondition()->getType();
		if (!CT->isIntegerTy() || CT->getIntegerBitWidth() > 32) { markUnsupported(I); return 0; }

		// Integer select (<=32) -> vreg file
		if (RT->isIntegerTy() && RT->getIntegerBitWidth() <= 32) {
			if (!SI->getTrueValue()->getType()->isIntegerTy() ||
				!SI->getFalseValue()->getType()->isIntegerTy()) {
				markUnsupported(I); return 0;
			}
			if (SI->getTrueValue()->getType()->getIntegerBitWidth() != RT->getIntegerBitWidth() ||
				SI->getFalseValue()->getType()->getIntegerBitWidth() != RT->getIntegerBitWidth()) {
				markUnsupported(I); return 0;
			}
			return 6; // opcode + kind + dst + cond + t + f
		}

		// i64 select -> vreg64 file
		if (RT->isIntegerTy(64)) {
			if (!SI->getTrueValue()->getType()->isIntegerTy(64) ||
				!SI->getFalseValue()->getType()->isIntegerTy(64)) {
				markUnsupported(I); return 0;
			}
			return 6;
		}

		// float select
		if (RT->isFloatTy() || RT->isDoubleTy()) return 5;


		// Pointer select -> preg file
		if (RT->isPointerTy()) {
			if (!SI->getTrueValue()->getType()->isPointerTy() ||
				!SI->getFalseValue()->getType()->isPointerTy()) {
				markUnsupported(I); return 0;
			}
			return 6;
		}

		markUnsupported(I);
		return 0;
	}

	if (Op == Instruction::PtrToInt) {
		if (Ty->isIntegerTy(32) || Ty->isIntegerTy(64)) return 3;
		markUnsupported(I); return 0;
	}
	if (Op == Instruction::IntToPtr) {
		Type* STy = I->getOperand(0)->getType();
		if (Ty->isPointerTy() &&
			(STy->isIntegerTy(32) || STy->isIntegerTy(64))) return 3;
		markUnsupported(I); return 0;
	}
	if (Op == Instruction::Load) {
		if (Ty->isIntegerTy(8) || Ty->isIntegerTy(16) ||
			Ty->isIntegerTy(32) || Ty->isIntegerTy(64) ||
			Ty->isPointerTy() ||
			Ty->isDoubleTy())
			return 3;
		// i1 loads stay unsupported ON PURPOSE: `load i1` only arises from
		// demoting `phi i1` (clang/rustc short-circuit && patterns). Accepting
		// them virtualises such functions, and a short-circuit flag inside a
		// long-running loop then pays full interpreter cost per iteration
		// (the differential test suite's adversarial 4e9-iteration inputs turn
		// minutes-scale runs into timeouts). Rust-side bool logic that the VM
		// must handle needs only i1 binops (and/or/xor) and narrow call
		// returns -- both supported. A proper i1 PHI scalarisation (i32-backed
		// demotion) is the follow-up if this ever becomes worth the risk.
		if (Ty->isFloatTy()) return 3;  // OP_LOAD_F32 — same encoding, different width semantics
		markUnsupported(I);
		return 0;
	}
	if (Op == Instruction::Store) {
		auto* SI = cast<StoreInst>(I);
		Type* VT = SI->getValueOperand()->getType();
		if (VT->isIntegerTy(8) || VT->isIntegerTy(16) ||
			VT->isIntegerTy(32) || VT->isIntegerTy(64) ||
			VT->isPointerTy())
			return 3;
		// i1 stores: see the load note above -- `store i1` arises from demoted
		// `phi i1` short-circuit patterns; staying unsupported keeps those
		// functions native instead of interpreter-slow on adversarial loops.
		if (VT->isDoubleTy()) return 3;        // OP_STORE_F  — 8-byte
		if (VT->isFloatTy())  return 3;        // OP_STORE_F32 — 4-byte
		markUnsupported(I);
		return 0;
	}
	if (Op == Instruction::GetElementPtr) {
		auto* GEP = cast<GetElementPtrInst>(I);
		if (!Ty->isPointerTy()) { markUnsupported(I); return 0; }

		// Accept:
		//  (1) gep ..., base, idx
		//  (2) gep ..., base, 0, idx   (array decay pattern)
		Value* IdxV = nullptr;
		if (GEP->getNumIndices() == 1) {
			IdxV = *GEP->idx_begin();

		}
		else if (GEP->getNumIndices() == 2) {
			auto It = GEP->idx_begin();
			Value* I0 = *It++;
			Value* I1 = *It++;
			auto* C0 = dyn_cast<ConstantInt>(I0);
			if (!C0 || !C0->isZero()) { markUnsupported(I); return 0; }
			IdxV = I1;

		}
		else {
			markUnsupported(I); return 0;

		}

		Type* IT = IdxV->getType();
		if (!(IT->isIntegerTy(32) || IT->isIntegerTy(64))) { markUnsupported(I); return 0; }
		return 6;
	}
	if (Op == Instruction::Call) {
		auto* CI = cast<CallInst>(I); unsigned NA = CI->arg_size();

		if (auto* F = CI->getCalledFunction())
			// Intrinsics can never ride OP_CALL: registering one in the callee
			// table takes its address, and LLVM forbids using an intrinsic as
			// a value ("Invalid user of intrinsic instruction"). The VM
			// normaliser's Tier F rewrites whitelisted intrinsic calls to
			// wrapper functions before emission; anything still intrinsic here
			// is unsupported and safe-skips.
			if (F->isIntrinsic()) { markUnsupported(I); return 0; }


		if (auto* CF = CI->getCalledFunction()) {
			StringRef FName = CF->getName();
			Type* RT = CI->getType();
			if (NA == 2 && (FName == "fmodf" || FName == "fmod") &&
				(RT->isFloatTy() || RT->isDoubleTy())) return 5;
		}


		// accept i32, ptr, i64, and f64 args (freg path reserved for future)
		for (unsigned A = 0; A < NA; ++A) {
			Type* AT = CI->getArgOperand(A)->getType();
			if (AT->isPointerTy()) continue;
			if (AT->isIntegerTy() && AT->getIntegerBitWidth() <= 32) continue;
			if (AT->isIntegerTy(64)) continue;             // vreg64
			if (AT->isFloatTy() || AT->isDoubleTy()) continue;  // freg
			markUnsupported(I); return 0;
		}
		if (NA > 16) { markUnsupported(I, "CALL arg count exceeds MaxArgs (16)"); return 0; }
		// encoding: [dst?] fn:u8 nargs:u8 flags:u8 types:u16le [arg:u8 * nargs]
		// flags(1) + types(2) = 3 header bytes (was 2: nargs + types_u8)
		const unsigned Hdr = 3 + NA;  // fn + nargs + flags + types_lo + types_hi + args... wait
		// Actually: fn(1) + nargs(1) + flags(1) + types_lo(1) + types_hi(1) + args(NA) = 5+NA
		(void)Hdr;
		if (Ty->isVoidTy())         return 6 + NA;  // opc + fn + nargs + flags + tylo + tyhi + args
		// Narrow integer returns (zeroext i1/i8/i16 -- Rust bools) ride
		// OP_CALL_INT: the engine's per-FTy case calls with an exact-width
		// type and zexts into the i32 register-file slot.
		if ((Ty->isIntegerTy() && Ty->getIntegerBitWidth() <= 32) ||
			Ty->isPointerTy()) return 7 + NA;  // dst + above
		if (Ty->isIntegerTy(64))    return 7 + NA;  // OP_CALL_INT64
		if (Ty->isFloatTy() || Ty->isDoubleTy()) return 7 + NA;  // OP_CALL_F
		markUnsupported(I); return 0;
	}
	if (isBranchOpcode(Op))
		return cast<BranchInst>(I)->isUnconditional() ? 5 : 10;

	if (Op == Instruction::Switch) {
		auto* SI = cast<SwitchInst>(I);
		// i32 switches only (condition lives in i32 vreg file)
		if (!SI->getCondition()->getType()->isIntegerTy(32)) { markUnsupported(I); return 0; }
		unsigned NC = SI->getNumCases();
		if (NC > 0xFFFFu) { markUnsupported(I); return 0; }
		// Encoding size = 1(opc) + 1(cond) + 2(ncases) + 4(def) + NC*(4+4)
		return 8u + (uint32_t)NC * 8u;
	}


	if (Op == Instruction::Ret) {
		auto* RI = cast<ReturnInst>(I);
		Value* RV = RI->getReturnValue();
		if (!RV) return 1;
		Type* RT = RV->getType();
		if (RT->isPointerTy()) return 2;
		if (RT->isIntegerTy() && RT->getIntegerBitWidth() <= 32) return 2;
		if (RT->isIntegerTy(64)) return 2;                    // OP_RET_INT vreg64
		if (RT->isFloatTy() || RT->isDoubleTy()) return 2;    // OP_RET_F freg
		// Aggregate return: OP_RET_VOID (1 byte). The value already lives in
		// its representation alloca (the bytecode wrote the leaves); the
		// wrapper loads it back through the preg slot recorded in AggRetPreg.
		if (isVecAggType(RT) && AggReprsPtr && AggReprsPtr->count(RV))
			return 1;

		markUnsupported(I); return 0;
	}
	markUnsupported(I);
	return 0;

}

uint32_t BytecodeEmitter::bsize(BasicBlock* BB) {
	uint32_t S = 0; for (Instruction& I : *BB) S += isize(&I); return S;
}


// superOps: find `%m = mul i32 %a,%b; %d = add i32 %m,%c` chains where %m
// has exactly one use (the add) and that use is a direct i32 add (not
// through a cast/phi/select). The fused OP_MULADD is emitted where the ADD
// naturally sits in program order (see emit(Instruction*)), not at the
// mul's position -- so no operand-availability check is needed here: SSA
// dominance already guarantees every operand the add has in the original
// program, including the mul's own inputs (which dominate the mul and
// therefore the add too), is resolvable by the time the add's position is
// reached, regardless of which block either instruction is in.
void BytecodeEmitter::scanSuperOps(Function& F) {
	for (BasicBlock& BB : F) {
		for (Instruction& I : BB) {
			if (I.getOpcode() != Instruction::Mul) continue;
			if (!I.getType()->isIntegerTy(32)) continue;
			if (!I.hasOneUse()) continue;

			auto* Add = dyn_cast<Instruction>(I.user_back());
			if (!Add || Add->getOpcode() != Instruction::Add) continue;
			if (!Add->getType()->isIntegerTy(32)) continue;
			if (FusedAddToMul.count(Add)) continue;  // add already claimed by another mul

			FusedAddToMul[Add] = &I;
			SkippedMuls.insert(&I);
		}
	}

	// superOps: `%s = shl i32 %a,%b; %d = add i32 %s,%c` with %s single-use
	// (the add). OP_SHLADD is emitted at the add's own position, so %c -- and
	// %a/%b, which dominate the shl and therefore the add -- is always
	// resolvable there (same argument as the mul+add fusion above).
	for (BasicBlock& BB : F) {
		for (Instruction& I : BB) {
			if (I.getOpcode() != Instruction::Shl) continue;
			if (!I.getType()->isIntegerTy(32)) continue;
			if (!I.hasOneUse()) continue;
			auto* Add = dyn_cast<Instruction>(I.user_back());
			if (!Add || Add->getOpcode() != Instruction::Add) continue;
			if (!Add->getType()->isIntegerTy(32)) continue;
			if (FusedAddToMul.count(Add)) continue;   // add already fused by a mul
			if (FusedAddToShl.count(Add)) continue;   // add already claimed by another shl
			FusedAddToShl[Add] = &I;
			SkippedShls.insert(&I);
		}
	}

	// superOps: `%c = icmp <pred> i32 %a,%b; %r = select i1 %c, i32 %t, i32 %f`
	// where %c is the select's condition and the select is %c's only "live"
	// use. OP_CMPSEL is emitted at the select's own position (see dominance
	// note). The icmp -- and any dead, side-effect-free extra users of it --
	// are folded away (no slot, no bytes).
	//
	// The dead-user tolerance is load-bearing at -O0: for `cond ? a : b` clang
	// emits a *dead* `zext i1 %c to i64` right next to the select, so the icmp
	// is not literally single-use. That zext is unused and side-effect-free,
	// so folding it alongside the icmp is safe and lets the fusion fire on the
	// -O0 IR the pass actually sees (at -O1+ the zext is already gone).
	for (BasicBlock& BB : F) {
		for (Instruction& I : BB) {
			auto* Cmp = dyn_cast<ICmpInst>(&I);
			if (!Cmp) continue;
			if (!Cmp->getOperand(0)->getType()->isIntegerTy(32)) continue;
			if (!Cmp->getOperand(1)->getType()->isIntegerTy(32)) continue;

			// Walk the icmp's users: exactly one must be a fusible select whose
			// condition is this icmp; every other user must be a dead
			// (use-less) side-effect-free instruction we can fold away too.
			SelectInst* Sel = nullptr;
			SmallVector<Instruction*, 2> DeadExtra;
			bool Ok = true;
			for (User* U : Cmp->users()) {
				auto* UI = dyn_cast<Instruction>(U);
				if (!UI) { Ok = false; break; }
				if (auto* S = dyn_cast<SelectInst>(UI)) {
					if (!Sel && S->getCondition() == Cmp &&
						S->getType()->isIntegerTy(32) &&
						S->getTrueValue()->getType()->isIntegerTy(32) &&
						S->getFalseValue()->getType()->isIntegerTy(32)) {
						Sel = S; continue;
					}
					Ok = false; break;
				}
				if (UI->use_empty() && !UI->mayHaveSideEffects()) {
					DeadExtra.push_back(UI); continue;
				}
				Ok = false; break;
			}
			if (!Ok || !Sel) continue;
			if (FusedSelToCmp.count(Sel)) continue;
			FusedSelToCmp[Sel] = Cmp;
			SkippedCmps.insert(Cmp);
			for (Instruction* D : DeadExtra) SkippedCmps.insert(D);
		}
	}

	// superOps: `%m = and i32 %a,%b; %r = icmp eq|ne i32 %m, 0` with %m
	// single-use (the compare) and the compare's other operand a constant 0.
	// OP_ANDCMPZ is emitted at the compare's own position (yielding the
	// compare's i32 0/1 result); the `and` is folded away. Runs AFTER the
	// cmpsel scan so an icmp already claimed by a select (SkippedCmps) yields
	// to CMPSEL -- an `icmp ne (and a,b), 0` feeding a select matches both.
	for (BasicBlock& BB : F) {
		for (Instruction& I : BB) {
			auto* Cmp = dyn_cast<ICmpInst>(&I);
			if (!Cmp) continue;
			if (SkippedCmps.count(Cmp)) continue;   // already folded into a select
			CmpInst::Predicate P = Cmp->getPredicate();
			if (P != CmpInst::ICMP_EQ && P != CmpInst::ICMP_NE) continue;

			// One operand must be a single-use i32 `and`, the other constant 0.
			Value* Op0 = Cmp->getOperand(0), * Op1 = Cmp->getOperand(1);
			Instruction* And = nullptr;
			if (auto* C = dyn_cast<ConstantInt>(Op1)) {
				if (!C->isZero()) continue; And = dyn_cast<Instruction>(Op0);
			} else if (auto* C = dyn_cast<ConstantInt>(Op0)) {
				if (!C->isZero()) continue; And = dyn_cast<Instruction>(Op1);
			} else continue;
			if (!And || And->getOpcode() != Instruction::And) continue;
			if (!And->getType()->isIntegerTy(32)) continue;
			if (!And->hasOneUse()) continue;         // consumed only by this compare
			if (SkippedAnds.count(And)) continue;    // and already claimed
			FusedCmpToAnd[Cmp] = And;
			SkippedAnds.insert(And);
		}
	}
}

//===----------------------------------------------------------------------===//
// F11: liveness-based slot recycling
//
// initLiveBlocks()    -- runs at the top of run(), before ANY slot allocation:
//                        indexes the function's blocks, builds the all-blocks
//                        mask for exclusive (dedicated) values and zeroes the
//                        per-bank slot records. Over kMaxMaskBlocks disables
//                        recycling entirely, so such functions keep the
//                        historical hard-cap behavior byte-identically.
// computeLiveMasks()  -- runs after the superOps scan (fused-away values are
//                        not pool) and before pre-assignment (pool slot
//                        allocations see their records): classifies the
//                        recyclable pool, pins aggregate-return
//                        representations, computes block-granularity liveness
//                        by KILL-corrected fixpoint and fills each pool value's
//                        live-block mask + in-block interval envelope.
// findRecyclableSlot()-- the overflow-only allocator hook (header).
//
// The four new* allocators consult these records ONLY when their bank hits the
// 250-slot cap; every non-overflowing function keeps byte-identical slot
// assignment. See VMPass_Emitter.h for the soundness argument.
//===----------------------------------------------------------------------===//

void BytecodeEmitter::initLiveBlocks(Function& F) {
	LiveRecycling = false;
	NumLiveBlocks = 0;
	LiveBlockIdx.clear();
	PoolValueIdx.clear();
	PoolInfos.clear();
	PoolBank.clear();
	ConstPool.clear();
	ConstPreVR = ConstPreVR64 = ConstPrePR = ConstPreFR = false;

	unsigned Total = F.size();   // basic-block count
	if (Total == 0 || Total > kMaxMaskBlocks) return;  // recycling off

	NumLiveBlocks = Total;
	unsigned I = 0;
	for (BasicBlock& BB : F) LiveBlockIdx[&BB] = I++;

	AllLiveMask = LiveMask();
	for (unsigned B = 0; B < NumLiveBlocks; ++B) AllLiveMask.setBit(B);

	// Zero the per-bank slot records (fresh per run; members are
	// default-initialized, but state must never leak between runs).
	for (unsigned S = 0; S < kSlotCap; ++S) {
		VRRecs.Union[S]    = LiveMask();  VRRecs.Env[S].clear();
		VR64Recs.Union[S]  = LiveMask();  VR64Recs.Env[S].clear();
		PRRecs.Union[S]    = LiveMask();  PRRecs.Env[S].clear();
		FRRecs.Union[S]    = LiveMask();  FRRecs.Env[S].clear();
	}
	LiveRecycling = true;
}

int BytecodeEmitter::findRecyclableSlot(const PoolInfo& PI, SlotRecs& R, unsigned N) {
	if (!LiveRecycling) return -1;
	for (unsigned S = 0; S < N; ++S) {
		// Cross-block hosts: the candidate's live blocks must be disjoint
		// from every previously hosted cross-block value's live blocks.
		if (R.Union[S].intersects(PI.Mask)) continue;
		bool Ok = true;
		for (const auto& KV : R.Env[S]) {
			if (PI.BlockLocal) {
				// Same-block ordering: the candidate's write point must be
				// at or after the previous occupant's last read (operands
				// are read before results are written within one
				// instruction, so equality is safe). Hosts in OTHER blocks
				// never interleave with a block-local value's single-block
				// live window -- any order is safe.
				if (KV.first == PI.Block && PI.DefIdx < KV.second) { Ok = false; break; }
			} else {
				// Cross-block candidate: a block-local host inside one of
				// the candidate's live blocks could write within its live
				// window (the live-in backward closure puts such blocks in
				// the mask -- see computeLiveMasks step 4).
				if (PI.Mask.hasBit(KV.first)) { Ok = false; break; }
			}
		}
		if (!Ok) continue;
		// Accept: record the host.
		if (PI.BlockLocal) {
			unsigned& It = R.Env[S][PI.Block];
			if (It < PI.LastRead) It = PI.LastRead;
		} else {
			R.Union[S].unionWith(PI.Mask);
		}
		return (int)S;
	}
	return -1;
}

void BytecodeEmitter::computeLiveMasks(Function& F) {
	if (!LiveRecycling) return;

	SmallVector<BasicBlock*, 64> BlockList;
	for (BasicBlock& BB : F) BlockList.push_back(&BB);

	// 1. Instruction indexing + pool classification -- mirrors the
	//    pre-assignment dispatch exactly (same skips, same representable
	//    result types). Non-pool values (aggregates, fused-away superOp
	//    operands, allocas, arguments) stay exclusive: the allocators
	//    record AllLiveMask unions for them and never recycle.
	DenseMap<Instruction*, unsigned> InstrIdx;
	std::vector<SmallVector<unsigned, 8>> Defs(NumLiveBlocks);
	std::vector<unsigned> DefBlockOf, DefIdxOf, LastReadOf;
	PoolBank.clear();
	ConstPool.clear();
	auto classifyOperandConst = [&](Value* OV) -> bool {
		// Mirror the slot accessors' type dispatch (vr/vr64/pr/fr) so every
		// constant that emission would materialise gets a pool entry and a
		// window mask. UndefValue concretises exactly like the accessors do
		// (zero per type -- legal for undef, deterministic). ConstantExpr
		// integers/floats fail gracefully at emission; skip them. Aggregate
		// constants are rewritten away by normalizeAggregates before run().
		Value* C = OV;
		if (isa<UndefValue>(C)) {
			Type* T = C->getType();
			if (T->isIntegerTy()) {
				unsigned BW = T->getIntegerBitWidth();
				if (BW > 32 && BW != 64) return false;
				C = ConstantInt::get(T, 0);
			} else if (T->isPointerTy()) {
				C = Constant::getNullValue(T);
			} else if (T->isFloatTy() || T->isDoubleTy()) {
				C = ConstantFP::get(T, 0.0);
			} else return false;
		}
		if (PoolValueIdx.count(C)) return false;
		unsigned Bank;
		if (auto* CI = dyn_cast<ConstantInt>(C)) {
			unsigned BW = CI->getType()->getIntegerBitWidth();
			if (BW <= 32) Bank = kBankVR;
			else if (BW == 64) Bank = kBankVR64;
			else return false;
		} else if (isa<ConstantFP>(C)) {
			Bank = kBankFR;
		} else if (isa<Constant>(C) && C->getType()->isPointerTy()) {
			Bank = kBankPR;
		} else return false;
		PoolValueIdx[C] = (unsigned)PoolInfos.size();
		PoolInfos.push_back(PoolInfo());
		PoolInfos.back().ForceCross = true;   // entry-preload window: never
											  // block-local (no instruction order)
		PoolBank.push_back(Bank);
		DefBlockOf.push_back(/*entry block idx*/ 0);
		DefIdxOf.push_back(0);
		LastReadOf.push_back(0);
		ConstPool.push_back(C);
		return true;
	};
	for (unsigned B = 0; B < NumLiveBlocks; ++B)
		for (Instruction& I : *BlockList[B]) {
			unsigned Idx = (unsigned)(InstrIdx.size());
			InstrIdx[&I] = Idx;
			if (isa<AllocaInst>(&I) || isa<UnreachableInst>(&I)) continue;
			// Operand constants join the pool for EVERY walkable
			// instruction -- emission materialises operands of void stores,
			// branches and superOp-fused instructions too, so the scan must
			// not sit behind those instructions' own pool dispatch.
			for (Use& U : I.operands())
				classifyOperandConst(U.get());
			if (SuperOps && (SkippedMuls.count(&I) || SkippedShls.count(&I) ||
							 SkippedCmps.count(&I) || SkippedAnds.count(&I))) continue;
			Type* Ty = I.getType();
			if (Ty->isVoidTy()) continue;
			unsigned Bank = kBankNone;
			if (Ty->isPointerTy()) Bank = kBankPR;
			else if (Ty->isIntegerTy(64)) Bank = kBankVR64;
			else if (Ty->isIntegerTy() && Ty->getIntegerBitWidth() <= 32) Bank = kBankVR;
			else if (Ty->isFloatTy() || Ty->isDoubleTy()) Bank = kBankFR;
			if (Bank == kBankNone) continue;   // pre-assignment fails these
			PoolValueIdx[&I] = (unsigned)PoolInfos.size();
			PoolInfos.push_back(PoolInfo());
			PoolBank.push_back(Bank);
			Defs[B].push_back((unsigned)PoolInfos.size() - 1);
			DefBlockOf.push_back(B);
			DefIdxOf.push_back(Idx);
			LastReadOf.push_back(0);
		}

	// 2. Pin aggregate-return representations: the wrapper reads their preg
	//    slot back AFTER the engine returns -- a read no in-body use reports.
	//    Out of the pool => dedicated (never shared, never recycled into).
	//    (normalizeAggregates mapped each aggregate ret operand -- the undef
	//    placeholder -- to its representation in AggReprs; the representation
	//    itself may be an instruction result, a constant global or an entry
	//    alloca.)
	if (AggReprsPtr)
		for (BasicBlock* BB : BlockList)
			for (Instruction& I : *BB) {
				auto* RI = dyn_cast<ReturnInst>(&I);
				if (!RI) continue;
				Value* RV = RI->getReturnValue();
				if (!RV) continue;
				auto It = AggReprsPtr->find(RV);
				if (It != AggReprsPtr->end()) PoolValueIdx.erase(It->second);
			}

	// 3. Per-block uses + last-read points of pool values (instructions and
	//    constants alike). Indices are the function-wide InstrIdx from step
	//    1 -- same-block ordering is what the envelope compares, and a
	//    global index preserves it.
	std::vector<SmallVector<unsigned, 8>> Uses(NumLiveBlocks);
	for (unsigned B = 0; B < NumLiveBlocks; ++B) {
		for (Instruction& I : *BlockList[B]) {
			unsigned Idx = InstrIdx.lookup(&I);
			for (Use& U : I.operands()) {
				auto OIt = PoolValueIdx.find(U.get());
				if (OIt == PoolValueIdx.end()) continue;
				unsigned V = OIt->second;
				Uses[B].push_back(V);
				if (LastReadOf[V] < Idx) LastReadOf[V] = Idx;
			}
		}
	}

	// 4. KILL-corrected fixpoint: GEN(B) = uses(B) − defs(B);
	//    liveIn(B) = GEN(B) ∪ (liveOut(B) − defs(B));
	//    liveOut(B) = ∪ liveIn(succ(B)).
	//    The defs subtraction is what keeps block-local values from
	//    propagating backwards into their own def block's predecessors --
	//    a value defined in B is never "live-in" to B, so its block mask
	//    stays {B} and it becomes recyclable via the in-block envelope.
	//    Constants are never defined in the body (entry-preloaded), so they
	//    propagate through every block that can reach a use -- exactly the
	//    window their slot must stay exclusive over.
	//    Sets grow monotonically; the round cap is insurance -- on
	//    non-convergence recycling is disabled for this function
	//    (historical behavior, never a wrong slot).
	std::vector<DenseSet<unsigned>> DefSets(NumLiveBlocks);
	for (unsigned B = 0; B < NumLiveBlocks; ++B)
		for (unsigned V : Defs[B]) DefSets[B].insert(V);
	std::vector<DenseSet<unsigned>> LiveIn(NumLiveBlocks), LiveOut(NumLiveBlocks);
	for (unsigned B = 0; B < NumLiveBlocks; ++B)
		for (unsigned V : Uses[B])
			if (!DefSets[B].count(V)) LiveIn[B].insert(V);
	bool Changed = true;
	unsigned Rounds = 0;
	constexpr unsigned kMaxRounds = 4u * kMaxMaskBlocks + 16u;
	while (Changed) {
		Changed = false;
		if (++Rounds > kMaxRounds) { LiveRecycling = false; return; }
		for (int Bi = (int)NumLiveBlocks - 1; Bi >= 0; --Bi) {
			unsigned B = (unsigned)Bi;
			DenseSet<unsigned> NewOut;
			for (auto SI = succ_begin(BlockList[B]), SE = succ_end(BlockList[B]);
				 SI != SE; ++SI) {
				auto SIt = LiveBlockIdx.find(*SI);
				if (SIt == LiveBlockIdx.end()) continue;
				for (unsigned V : LiveIn[SIt->second]) NewOut.insert(V);
			}
			DenseSet<unsigned> NewIn;
			for (unsigned V : Uses[B])
				if (!DefSets[B].count(V)) NewIn.insert(V);
			for (unsigned V : NewOut)
				if (!DefSets[B].count(V)) NewIn.insert(V);
			if (NewIn != LiveIn[B] || NewOut != LiveOut[B]) {
				LiveIn[B].swap(NewIn);
				LiveOut[B].swap(NewOut);
				Changed = true;
			}
		}
	}

	// 5. Invert to per-value masks: def block (the write point -- entry for
	//    constants) + use blocks (the reads) + live-in blocks (intervals the
	//    slot content must survive). Pinned entries keep a stale mask and are
	//    unreachable through PoolValueIdx (exclusive).
	for (unsigned B = 0; B < NumLiveBlocks; ++B) {
		for (unsigned V : Uses[B]) PoolInfos[V].Mask.setBit(B);
		for (unsigned V : LiveIn[B]) PoolInfos[V].Mask.setBit(B);
	}
	for (auto& KV : PoolValueIdx) {
		unsigned P = KV.second;
		PoolInfos[P].Mask.setBit(DefBlockOf[P]);
		PoolInfos[P].DefIdx = DefIdxOf[P];
		PoolInfos[P].LastRead = LastReadOf[P];
		if (PoolInfos[P].ForceCross) continue;   // constants: Union path
		unsigned B = PoolInfos[P].Mask.singleBit();
		PoolInfos[P].BlockLocal = (B != LiveMask::kNoBlock);
		if (PoolInfos[P].BlockLocal) PoolInfos[P].Block = B;
	}

	// 6. Per-bank overflow forecast: values already placed (args + entry
	//    allocas -- NVR/NVR64/NPR/NFR at this point) plus the pool+const
	//    demand. A bank that cannot fit dedicated-only gets its constants
	//    PRE-ASSIGNED before the instruction pre-assignment (they would
	//    otherwise materialise lazily into an exhausted bank, and their
	//    entry-preload windows overlap every recycled slot).
	unsigned DemandVR = 0, DemandVR64 = 0, DemandPR = 0, DemandFR = 0;
	for (unsigned B : PoolBank) {
		switch (B) {
		case kBankVR: ++DemandVR; break;
		case kBankVR64: ++DemandVR64; break;
		case kBankPR: ++DemandPR; break;
		case kBankFR: ++DemandFR; break;
		default: break;
		}
	}
	ConstPreVR   = (NVR   + DemandVR   > kSlotCap);
	ConstPreVR64 = (NVR64 + DemandVR64 > kSlotCap);
	ConstPrePR   = (NPR   + DemandPR   > kSlotCap);
	ConstPreFR   = (NFR   + DemandFR   > kSlotCap);
}

// F11: pre-assign slots + preload-list entries for the constants of every
// bank forecast to overflow (see computeLiveMasks step 6). Allocation order
// is the operand-scan order -- deterministic. The lazy emission accessors
// (vr/vr64/pr/fr) hit the populated maps and skip their own materialisation,
// so no duplicate preload entries appear.
void BytecodeEmitter::preAssignConstants() {
	if (!LiveRecycling) return;
	if (!ConstPreVR && !ConstPreVR64 && !ConstPrePR && !ConstPreFR) return;
	for (Value* C : ConstPool) {
		auto It = PoolValueIdx.find(C);
		if (It == PoolValueIdx.end()) continue;   // pinned: exclusive path
		unsigned P = It->second;
		switch (PoolBank[P]) {
		case kBankVR:
			if (!ConstPreVR) break;
			if (auto* CI = dyn_cast<ConstantInt>(C)) {
				uint8_t S = newVR(C);
				if (S != kInvalidSlot) ImmLoads.push_back({ S, CI });
			}
			break;
		case kBankVR64:
			if (!ConstPreVR64) break;
			if (auto* CI = dyn_cast<ConstantInt>(C)) {
				uint8_t S = newVR64(C);
				if (S != kInvalidSlot) ImmLoads64.push_back({ S, CI });
			}
			break;
		case kBankPR:
			if (!ConstPrePR) break;
			{
				uint8_t S = newPR(C);
				if (S != kInvalidSlot) PtrLoads.push_back({ S, C });
			}
			break;
		case kBankFR:
			if (!ConstPreFR) break;
			if (auto* CF = dyn_cast<ConstantFP>(C)) {
				uint8_t S = newFR(C);
				if (S != kInvalidSlot) ImmLoadsF.push_back({ S, CF });
			}
			break;
		default: break;
		}
	}
}

void BytecodeEmitter::emit(Instruction* I) {
	if (isa<AllocaInst>(I) || isa<UnreachableInst>(I))
		return;

	// superOps: this mul's result is computed inline by its fused add's
	// OP_MULADD (below) instead of its own OP_BINOP.
	if (SuperOps && SkippedMuls.count(I))
		return;

	// superOps: this shl's result is computed inline by its fused add's
	// OP_SHLADD (below) instead of its own OP_BINOP.
	if (SuperOps && SkippedShls.count(I))
		return;

	// superOps: this icmp (or a dead extra user of it) is folded into its
	// fused select's OP_CMPSEL below -- emit no bytes for it.
	if (SuperOps && SkippedCmps.count(I))
		return;

	// superOps: this `and` is folded into its fused compare's OP_ANDCMPZ.
	if (SuperOps && SkippedAnds.count(I))
		return;

	unsigned Op = I->getOpcode();
	Type* Ty = I->getType();

	// superOps: this add is fused with a preceding mul -- emit one
	// OP_MULADD here (at the add's own position) instead of the mul's
	// OP_BINOP + this add's OP_BINOP.
	if (SuperOps && Op == Instruction::Add) {
		auto FIt = FusedAddToMul.find(I);
		if (FIt != FusedAddToMul.end()) {
			Instruction* Mul = FIt->second;
			Value* C = (I->getOperand(0) == Mul) ? I->getOperand(1) : I->getOperand(0);
			bop(OP_MULADD);
			b8(xorSalt(newVR(I)));                // dst slot = this add's own result
			b8(xorSalt(vr(Mul->getOperand(0))));  // a
			b8(xorSalt(vr(Mul->getOperand(1))));  // b
			b8(xorSalt(vr(C)));                   // c
			return;
		}
	}

	// superOps: this add is fused with a preceding shl -- emit one
	// OP_SHLADD here (at the add's own position) instead of the shl's
	// OP_BINOP + this add's OP_BINOP.
	if (SuperOps && Op == Instruction::Add) {
		auto SIt = FusedAddToShl.find(I);
		if (SIt != FusedAddToShl.end()) {
			Instruction* Shl = SIt->second;
			Value* C = (I->getOperand(0) == Shl) ? I->getOperand(1) : I->getOperand(0);
			bop(OP_SHLADD);
			b8(xorSalt(newVR(I)));                 // dst = this add's own result
			b8(xorSalt(vr(Shl->getOperand(0))));   // a
			b8(xorSalt(vr(Shl->getOperand(1))));   // b (shift amount)
			b8(xorSalt(vr(C)));                    // c
			return;
		}
	}

	if (Op == Instruction::Add || Op == Instruction::Sub || Op == Instruction::Mul ||
		Op == Instruction::And || Op == Instruction::Or || Op == Instruction::Xor ||
		Op == Instruction::Shl || Op == Instruction::LShr || Op == Instruction::AShr ||
		Op == Instruction::SDiv || Op == Instruction::UDiv ||
		Op == Instruction::SRem || Op == Instruction::URem) {
		// Narrow logic ops (i1/i8/i16 and/or/xor) ride the i32 bank -- see
		// isize(); canonicalisation makes them exact, results stay canonical.
		// Narrow (i8/i16) add/sub/mul ride it too, via width-specific subop
		// kinds whose handler masks the result back to the source width.
		const bool IsNarrowLogic =
			(Op == Instruction::And || Op == Instruction::Or ||
			 Op == Instruction::Xor) &&
			Ty->isIntegerTy() &&
			(Ty->getIntegerBitWidth() == 1 ||
			 Ty->getIntegerBitWidth() == 8 ||
			 Ty->getIntegerBitWidth() == 16);
		const bool IsNarrowArith =
			(Op == Instruction::Add || Op == Instruction::Sub ||
			 Op == Instruction::Mul) &&
			Ty->isIntegerTy() &&
			(Ty->getIntegerBitWidth() == 8 ||
			 Ty->getIntegerBitWidth() == 16);
		if (!(Ty->isIntegerTy(32) || Ty->isIntegerTy(64) || IsNarrowLogic || IsNarrowArith)) {
			markUnsupported(I); return;
		}
		const bool Is64 = Ty->isIntegerTy(64);
		static const unsigned OL[] = { Instruction::Add,Instruction::Sub,Instruction::Mul,
			Instruction::And,Instruction::Or,Instruction::Xor,
			Instruction::Shl,Instruction::LShr,Instruction::AShr,
			Instruction::SDiv,Instruction::UDiv,Instruction::SRem,Instruction::URem };
		static const BinSubop SL[] = { BS_ADD,BS_SUB,BS_MUL,BS_AND,
										BS_OR,BS_XOR,BS_SHL,BS_LSHR,BS_ASHR,
										BS_SDIV,BS_UDIV,BS_SREM,BS_UREM };
		BinSubop Sub = BS_ADD;
		for (int i = 0; i < 13; i++) {
			if (OL[i] == Op)
			{
				Sub = SL[i]; break;
			}
		}
		if (IsNarrowArith) {
			// Re-map to the width-specific kind; the OL/SL tables above still
			// give the op's base slot (Add/Sub/Mul -> 0/1/2), so index into
			// the narrow block directly.
			unsigned NarrowBase = (Op == Instruction::Add) ? BS_ADD8
							 : (Op == Instruction::Sub) ? BS_SUB8
							 : BS_MUL8;
			Sub = (Ty->getIntegerBitWidth() == 16)
				? (BinSubop)(NarrowBase + 3)   // BS_ADD8..BS_MUL16 layout
				: (BinSubop)NarrowBase;
		}

		bop(Is64 ? OP_BINOP64 : OP_BINOP);
		b8(xorSalt(Is64 ? newVR64(I) : newVR(I)));
		b8(xorSalt(Is64 ? vr64(I->getOperand(0)) : vr(I->getOperand(0))));
		b8(xorSalt(Is64 ? vr64(I->getOperand(1)) : vr(I->getOperand(1))));
		b8(encBinSubop((uint8_t)Sub)); return;
	}



	// SUPPORT FOR FNEG
	if (Op == Instruction::FNeg) {
		if (!(Ty->isFloatTy() || Ty->isDoubleTy())) {
			markUnsupported(I);
			return;
		}
		bop(OP_FNEG);
		b8(xorSalt(newFR(I)));             // Encrypted destination freg index
		b8(xorSalt(fr(I->getOperand(0)))); // Encrypted source freg index
		return;
	}


	// float binary ops
	if (Op == Instruction::FAdd || Op == Instruction::FSub ||
		Op == Instruction::FMul || Op == Instruction::FDiv || Op == Instruction::FRem) {
		if (!(Ty->isFloatTy() || Ty->isDoubleTy())) { markUnsupported(I); return; }
		const unsigned FOL[] = { Instruction::FAdd, Instruction::FSub,
			Instruction::FMul, Instruction::FDiv, Instruction::FRem };
		const FBinSubop FSL[] = { FBS_FADD, FBS_FSUB, FBS_FMUL, FBS_FDIV, FBS_FREM };
		FBinSubop FSub = FBS_FADD;
		for (int i = 0; i < 5; i++) if (FOL[i] == Op) { FSub = FSL[i]; break; }
		// Bit 7 (FBS_F32_FLAG): round f64 result to f32 precision.
		// Set when the source instruction has float (not double) type.
		// randISA permutes the op part only; the flag bit is OR'd back after.
		uint8_t FSubByte = encFBinSubop((uint8_t)FSub);
		if (Ty->isFloatTy()) FSubByte |= (uint8_t)FBS_F32_FLAG;
		bop(OP_BINOP_F);
		b8(xorSalt(newFR(I))); b8(xorSalt(fr(I->getOperand(0)))); b8(xorSalt(fr(I->getOperand(1)))); b8(FSubByte); return;
	}



	// FCmp
	if (Op == Instruction::FCmp) {
		auto* FCI = cast<FCmpInst>(I);
		Type* T0 = FCI->getOperand(0)->getType();
		if (!(T0->isFloatTy() || T0->isDoubleTy())) { markUnsupported(I); return; }
		bop(OP_FCMP);
		b8(xorSalt(newVR(I))); b8(xorSalt(fr(FCI->getOperand(0)))); b8(xorSalt(fr(FCI->getOperand(1)))); b8(encFcmpPred((uint8_t)FCI->getPredicate())); return;
	}


	// float casts
	if (Op == Instruction::FPExt) {
		Type* ST = I->getOperand(0)->getType();
		if (!((ST->isFloatTy() || ST->isDoubleTy()) && (Ty->isFloatTy() || Ty->isDoubleTy()))) { markUnsupported(I); return; }
		bop(OP_FCAST_FF); b8(xorSalt(newFR(I))); b8(xorSalt(fr(I->getOperand(0)))); b8(FK_FPEXT); return;
	}
	if (Op == Instruction::FPTrunc) {
		Type* ST = I->getOperand(0)->getType();
		if (!((ST->isFloatTy() || ST->isDoubleTy()) && (Ty->isFloatTy() || Ty->isDoubleTy()))) { markUnsupported(I); return; }
		bop(OP_FCAST_FF); b8(xorSalt(newFR(I))); b8(xorSalt(fr(I->getOperand(0)))); b8(FK_FPTRUNC); return;
	}
	if (Op == Instruction::FPToSI) {
		Type* ST = I->getOperand(0)->getType();
		if (!(ST->isFloatTy() || ST->isDoubleTy())) { markUnsupported(I); return; }
		if (Ty->isIntegerTy(32)) { bop(OP_FCAST_FV);   b8(xorSalt(newVR(I)));   b8(xorSalt(fr(I->getOperand(0)))); b8(FK_FPTOSI);   return; }
		if (Ty->isIntegerTy(64)) { bop(OP_FCAST_FV64); b8(xorSalt(newVR64(I))); b8(xorSalt(fr(I->getOperand(0)))); b8(FK_FPTOSI64); return; }
		markUnsupported(I); return;
	}
	if (Op == Instruction::FPToUI) {
		Type* ST = I->getOperand(0)->getType();
		if (!(ST->isFloatTy() || ST->isDoubleTy())) { markUnsupported(I); return; }
		if (Ty->isIntegerTy(32)) { bop(OP_FCAST_FV);   b8(xorSalt(newVR(I)));   b8(xorSalt(fr(I->getOperand(0)))); b8(FK_FPTOUI);   return; }
		if (Ty->isIntegerTy(64)) { bop(OP_FCAST_FV64); b8(xorSalt(newVR64(I))); b8(xorSalt(fr(I->getOperand(0)))); b8(FK_FPTOUI64); return; }
		markUnsupported(I); return;
	}
	if (Op == Instruction::SIToFP) {
		if (!(Ty->isFloatTy() || Ty->isDoubleTy())) { markUnsupported(I); return; }
		Type* ST = I->getOperand(0)->getType();
		if (ST->isIntegerTy(32)) { uint8_t K = FK_SITOFP;   if (Ty->isFloatTy()) K |= FCAST_F32_FLAG; bop(OP_FCAST_VF);   b8(xorSalt(newFR(I))); b8(xorSalt(vr(I->getOperand(0))));   b8(K); return; }
		if (ST->isIntegerTy(64)) { uint8_t K = FK_SI64TOFP; if (Ty->isFloatTy()) K |= FCAST_F32_FLAG; bop(OP_FCAST_V64F); b8(xorSalt(newFR(I))); b8(xorSalt(vr64(I->getOperand(0)))); b8(K); return; }
		markUnsupported(I); return;
	}
	if (Op == Instruction::UIToFP) {
		if (!(Ty->isFloatTy() || Ty->isDoubleTy())) { markUnsupported(I); return; }
		Type* ST = I->getOperand(0)->getType();
		if (ST->isIntegerTy(32)) { uint8_t K = FK_UITOFP;   if (Ty->isFloatTy()) K |= FCAST_F32_FLAG; bop(OP_FCAST_VF);   b8(xorSalt(newFR(I))); b8(xorSalt(vr(I->getOperand(0))));   b8(K); return; }
		if (ST->isIntegerTy(64)) { uint8_t K = FK_UI64TOFP; if (Ty->isFloatTy()) K |= FCAST_F32_FLAG; bop(OP_FCAST_V64F); b8(xorSalt(newFR(I))); b8(xorSalt(vr64(I->getOperand(0)))); b8(K); return; }
		markUnsupported(I); return;
	}


	// superOps: this compare is fused with a preceding `and` against 0 --
	// emit one OP_ANDCMPZ here (at the compare's own position) instead of the
	// and's OP_BINOP + this compare's OP_ICMP.
	if (SuperOps && Op == Instruction::ICmp) {
		auto AIt = FusedCmpToAnd.find(I);
		if (AIt != FusedCmpToAnd.end()) {
			auto* Cmp = cast<ICmpInst>(I);
			Instruction* And = AIt->second;
			CmpInst::Predicate P = Cmp->getPredicate();  // ICMP_EQ or ICMP_NE (scan-guaranteed)
			bop(OP_ANDCMPZ);
			b8(xorSalt(newVR(I)));                 // dst = this compare's own i32 result
			b8(xorSalt(vr(And->getOperand(0))));   // a
			b8(xorSalt(vr(And->getOperand(1))));   // b
			b8(encIcmpPred((uint8_t)P));           // pred (EQ/NE, randISA-permuted)
			return;
		}
	}

	if (Op == Instruction::ICmp) {
		auto* CI = cast<ICmpInst>(I);
		Type* T0 = CI->getOperand(0)->getType();
		Type* T1 = CI->getOperand(1)->getType();

		if (T0->isIntegerTy(32) && T1->isIntegerTy(32)) {
			bop(OP_ICMP);
			b8(xorSalt(newVR(I)));
			b8(xorSalt(vr(CI->getOperand(0))));
			b8(xorSalt(vr(CI->getOperand(1))));
			b8(encIcmpPred((uint8_t)CI->getPredicate()));
			return;
		}
		if (T0->isIntegerTy(64) && T1->isIntegerTy(64)) {
			bop(OP_ICMP64);
			b8(xorSalt(newVR(I)));
			b8(xorSalt(vr64(CI->getOperand(0))));
			b8(xorSalt(vr64(CI->getOperand(1))));
			b8(encIcmpPred((uint8_t)CI->getPredicate()));
			return;

		}
		// Narrow compares (i1/i8/i16) ride the i32 bank -- see isize().
		if (T0->isIntegerTy() && T1 == T0 && T0->getIntegerBitWidth() <= 16) {
			bop(OP_ICMP);
			b8(xorSalt(newVR(I)));
			b8(xorSalt(vr(CI->getOperand(0))));
			b8(xorSalt(vr(CI->getOperand(1))));
			b8(encIcmpPred((uint8_t)CI->getPredicate()));
			return;
		}

		markUnsupported(I);
		return;
	}


	if (Op == Instruction::ZExt) {
		unsigned W = I->getOperand(0)->getType()->getIntegerBitWidth();
		if (Ty->isIntegerTy(64)) {
			Cast64Kind K =
				(W == 1) ? C64_ZEXT1 :
				(W == 8) ? C64_ZEXT8 :
				(W == 16) ? C64_ZEXT16 :
				(W == 32) ? C64_ZEXT32 : (Cast64Kind)0xFF;
			if ((uint8_t)K == 0xFF) { markUnsupported(I); return; }
			bop(OP_CAST64); b8(xorSalt(newVR64(I))); b8(xorSalt(vr(I->getOperand(0)))); b8(K); return;
		}
		if (Ty->isIntegerTy()) {
			// i32 bank: dst width 8/16/32 (narrow dsts ride CK_ZEXT1/8 --
			// see isize(); the AND masks make the result canonical).
			unsigned DW = Ty->getIntegerBitWidth();
			if (DW > 32 || DW <= W) { markUnsupported(I); return; }
			CastKind K = (W == 1) ? CK_ZEXT1 : (W == 8) ? CK_ZEXT8 :
				(W == 16) ? CK_ZEXT16 : (CastKind)0xFF;
			if (K == (CastKind)0xFF) { markUnsupported(I); return; }
			bop(OP_CAST); b8(xorSalt(newVR(I))); b8(xorSalt(vr(I->getOperand(0)))); b8(encCastKind((uint8_t)K)); return;
		}
		markUnsupported(I); return;
	}
	if (Op == Instruction::SExt) {
		unsigned W = I->getOperand(0)->getType()->getIntegerBitWidth();
		if (Ty->isIntegerTy(32)) {
			if (W != 8 && W != 16) { markUnsupported(I); return; }
			CastKind K = (W == 8) ? CK_SEXT8 : CK_SEXT16;
			bop(OP_CAST); b8(xorSalt(newVR(I))); b8(xorSalt(vr(I->getOperand(0)))); b8(encCastKind((uint8_t)K)); return;
		}
		if (Ty->isIntegerTy(64)) {
			Cast64Kind K =
				(W == 8) ? C64_SEXT8 :
				(W == 16) ? C64_SEXT16 :
				(W == 32) ? C64_SEXT32 : (Cast64Kind)0xFF;
			if ((uint8_t)K == 0xFF) { markUnsupported(I); return; }
			bop(OP_CAST64); b8(xorSalt(newVR64(I))); b8(xorSalt(vr(I->getOperand(0)))); b8(K); return;
		}
		markUnsupported(I); return;
	}
	if (Op == Instruction::Trunc) {
		unsigned W = Ty->getIntegerBitWidth();
		Type* STy = I->getOperand(0)->getType();
		if (STy->isIntegerTy(64)) {
			Cast64Kind K =
				(W == 1) ? C64_TRUNC1 :
				(W == 8) ? C64_TRUNC8 :
				(W == 16) ? C64_TRUNC16 :
				(W == 32) ? C64_TRUNC32 : (Cast64Kind)0xFF;
			if ((uint8_t)K == 0xFF) { markUnsupported(I); return; }
			bop(OP_CAST64); b8(xorSalt(newVR(I))); b8(xorSalt(vr64(I->getOperand(0)))); b8(K); return;
		}
		if (STy->isIntegerTy()) {
			// i32 bank: src width 8/16/32 (narrow srcs ride CK_TRUNC1/8 --
			// the AND masks read only true low bits of the source vreg, so
			// any upper-bit content is irrelevant -- see isize()).
			unsigned SW = STy->getIntegerBitWidth();
			if (SW > 32 || W >= SW) { markUnsupported(I); return; }
			CastKind K = (W == 1) ? CK_TRUNC1 : (W == 8) ? CK_TRUNC8 :
				(W == 16) ? CK_TRUNC16 : (CastKind)0xFF;
			if (K == (CastKind)0xFF) { markUnsupported(I); return; }
			bop(OP_CAST); b8(xorSalt(newVR(I))); b8(xorSalt(vr(I->getOperand(0)))); b8(encCastKind((uint8_t)K)); return;
		}
		markUnsupported(I); return;
	}


	// superOps: this select is fused with its icmp condition -- emit one
	// OP_CMPSEL at the select's position instead of a separate OP_ICMP +
	// OP_SELECT.
	if (SuperOps && Op == Instruction::Select) {
		auto CIt = FusedSelToCmp.find(I);
		if (CIt != FusedSelToCmp.end()) {
			auto* SI = cast<SelectInst>(I);
			auto* Cmp = cast<ICmpInst>(CIt->second);
			bop(OP_CMPSEL);
			b8(xorSalt(newVR(I)));                          // dst = select result
			b8(xorSalt(vr(Cmp->getOperand(0))));           // a
			b8(xorSalt(vr(Cmp->getOperand(1))));           // b
			b8(encIcmpPred((uint8_t)Cmp->getPredicate())); // pred (randISA-permuted, matches ICMP handler)
			b8(xorSalt(vr(SI->getTrueValue())));           // t
			b8(xorSalt(vr(SI->getFalseValue())));          // f
			return;
		}
	}

	if (Op == Instruction::Select) {
		auto* SI = cast<SelectInst>(I);
		Type* RT = SI->getType();
		Type* CT = SI->getCondition()->getType();
		if (!CT->isIntegerTy() || CT->getIntegerBitWidth() > 32) { markUnsupported(I); return; }

		if (RT->isIntegerTy() && RT->getIntegerBitWidth() <= 32) {
			if (!SI->getTrueValue()->getType()->isIntegerTy() ||
				!SI->getFalseValue()->getType()->isIntegerTy()) {
				markUnsupported(I); return;
			}
			if (SI->getTrueValue()->getType()->getIntegerBitWidth() != RT->getIntegerBitWidth() ||
				SI->getFalseValue()->getType()->getIntegerBitWidth() != RT->getIntegerBitWidth()) {
				markUnsupported(I); return;
			}

			bop(OP_SELECT);
			b8(0); // kind 0 = int (vreg file)
			b8(xorSalt(newVR(I)));
			b8(xorSalt(vr(SI->getCondition())));
			b8(xorSalt(vr(SI->getTrueValue())));
			b8(xorSalt(vr(SI->getFalseValue())));
			return;
		}

		if (RT->isPointerTy()) {
			if (!SI->getTrueValue()->getType()->isPointerTy() ||
				!SI->getFalseValue()->getType()->isPointerTy()) {
				markUnsupported(I); return;
			}

			bop(OP_SELECT);
			b8(1); // kind 1 = ptr (preg file)
			b8(xorSalt(newPR(I)));
			b8(xorSalt(vr(SI->getCondition())));
			b8(xorSalt(pr(SI->getTrueValue())));
			b8(xorSalt(pr(SI->getFalseValue())));
			return;
		}

		if (RT->isIntegerTy(64)) {
			if (!SI->getTrueValue()->getType()->isIntegerTy(64) ||
				!SI->getFalseValue()->getType()->isIntegerTy(64)) {
				markUnsupported(I); return;
			}
			bop(OP_SELECT);
			b8(2); // kind 2 = i64 (vreg64 file)
			b8(xorSalt(newVR64(I)));
			b8(xorSalt(vr(SI->getCondition())));
			b8(xorSalt(vr64(SI->getTrueValue())));
			b8(xorSalt(vr64(SI->getFalseValue())));
			return;
		}

		// float select → OP_SELECT_F
		if (RT->isFloatTy() || RT->isDoubleTy()) {
			if (!(SI->getTrueValue()->getType()->isFloatTy() || SI->getTrueValue()->getType()->isDoubleTy()) ||
				!(SI->getFalseValue()->getType()->isFloatTy() || SI->getFalseValue()->getType()->isDoubleTy())) {
				markUnsupported(I); return;
			}
			bop(OP_SELECT_F);
			b8(xorSalt(newFR(I))); b8(xorSalt(vr(SI->getCondition())));
			b8(xorSalt(fr(SI->getTrueValue()))); b8(xorSalt(fr(SI->getFalseValue())));
			return;

		}


		markUnsupported(I);
		return;
	}





	if (Op == Instruction::PtrToInt && Ty->isIntegerTy(32)) {
		bop(OP_PTRTOINT); b8(xorSalt(newVR(I))); b8(xorSalt(pr(I->getOperand(0)))); return;
	}
	if (Op == Instruction::PtrToInt && Ty->isIntegerTy(64)) {
		bop(OP_PTRTOINT64); b8(xorSalt(newVR64(I))); b8(xorSalt(pr(I->getOperand(0)))); return;
	}
	if (Op == Instruction::IntToPtr && Ty->isPointerTy()) {
		Type* STy = I->getOperand(0)->getType();
		if (STy->isIntegerTy(64)) {
			// 64-bit source (rustc fat-pointer rebuild): OP_INTTOPTR64.
			bop(OP_INTTOPTR64); b8(xorSalt(newPR(I))); b8(xorSalt(vr64(I->getOperand(0)))); return;
		}
		if (!STy->isIntegerTy(32)) { markUnsupported(I); return; }
		bop(OP_INTTOPTR); b8(xorSalt(newPR(I))); b8(xorSalt(vr(I->getOperand(0)))); return;
	}
	if (Op == Instruction::Load && Ty->isIntegerTy(8)) {
		bop(OP_LOAD8); b8(xorSalt(newVR(I))); b8(xorSalt(pr(cast<LoadInst>(I)->getPointerOperand()))); return;
	}
	if (Op == Instruction::Load && Ty->isIntegerTy(16)) {
		bop(OP_LOAD16); b8(xorSalt(newVR(I))); b8(xorSalt(pr(cast<LoadInst>(I)->getPointerOperand()))); return;
	}
	if (Op == Instruction::Load && Ty->isIntegerTy(32)) {
		bop(OP_LOAD32); b8(xorSalt(newVR(I))); b8(xorSalt(pr(cast<LoadInst>(I)->getPointerOperand()))); return;
	}
	if (Op == Instruction::Load && Ty->isIntegerTy(64)) {
		bop(OP_LOAD64); b8(xorSalt(newVR64(I))); b8(xorSalt(pr(cast<LoadInst>(I)->getPointerOperand()))); return;
	}
	if (Op == Instruction::Load && Ty->isPointerTy()) {
		bop(OP_LOADPTR); b8(xorSalt(newPR(I))); b8(xorSalt(pr(cast<LoadInst>(I)->getPointerOperand()))); return;
	}
	// load f64 → OP_LOAD_F (8-byte); load f32 → OP_LOAD_F32 (4-byte)
	// in run() widens local float allocas to double, so most float loads
	// will have been converted to double loads before reaching here.  Any surviving
	// float load (e.g. from a float* parameter) is correctly handled by OP_LOAD_F32.
	if (Op == Instruction::Load && (Ty->isFloatTy() || Ty->isDoubleTy())) {
		VMOp LoadOp = Ty->isFloatTy() ? OP_LOAD_F32 : OP_LOAD_F;
		bop(LoadOp); b8(xorSalt(newFR(I))); b8(xorSalt(pr(cast<LoadInst>(I)->getPointerOperand()))); return;
	}

	if (Op == Instruction::Store) {
		auto* SI = cast<StoreInst>(I);
		Type* VT = SI->getValueOperand()->getType();
		if (VT->isIntegerTy(8)) {
			bop(OP_STORE8); b8(xorSalt(vr(SI->getValueOperand()))); b8(xorSalt(pr(SI->getPointerOperand()))); return;
		}
		if (VT->isIntegerTy(16)) {
			bop(OP_STORE16); b8(xorSalt(vr(SI->getValueOperand()))); b8(xorSalt(pr(SI->getPointerOperand()))); return;
		}
		if (VT->isIntegerTy(32)) {
			bop(OP_STORE32); b8(xorSalt(vr(SI->getValueOperand()))); b8(xorSalt(pr(SI->getPointerOperand()))); return;
		}
		if (VT->isIntegerTy(64)) {
			bop(OP_STORE64); b8(xorSalt(vr64(SI->getValueOperand()))); b8(xorSalt(pr(SI->getPointerOperand()))); return;
		}
		if (VT->isPointerTy()) {
			bop(OP_STOREPTR); b8(xorSalt(pr(SI->getValueOperand()))); b8(xorSalt(pr(SI->getPointerOperand()))); return;
		}
		// store f64 → OP_STORE_F (8-byte); store f32 → OP_STORE_F32 (4-byte)
		if (VT->isFloatTy() || VT->isDoubleTy()) {
			VMOp StoreOp = VT->isFloatTy() ? OP_STORE_F32 : OP_STORE_F;
			bop(StoreOp); b8(xorSalt(fr(SI->getValueOperand()))); b8(xorSalt(pr(SI->getPointerOperand()))); return;
		}

		markUnsupported(I); return;
	}
	if (Op == Instruction::GetElementPtr && Ty->isPointerTy()) {
		auto* GEP = cast<GetElementPtrInst>(I);

		// Accept:
		//  (1) gep ..., base, idx
		//  (2) gep ..., base, 0, idx
		Value* IdxV = nullptr;
		if (GEP->getNumIndices() == 1) {
			IdxV = *GEP->idx_begin();
		}
		else if (GEP->getNumIndices() == 2) {
			auto It = GEP->idx_begin();
			Value* I0 = *It++;
			Value* I1 = *It++;
			auto* C0 = dyn_cast<ConstantInt>(I0);
			if (!C0 || !C0->isZero()) { markUnsupported(I); return; }
			IdxV = I1;
		}
		else {
			markUnsupported(I); return;
		}

		Type* IT = IdxV->getType();
		const bool IdxIs64 = IT->isIntegerTy(64);
		if (!(IT->isIntegerTy(32) || IdxIs64)) { markUnsupported(I); return; }

		// Encode element size as u16le so the interpreter can compute the byte offset.
		// Use result element type (works for both ptr-to-T and ptr-to-[N x T] with leading 0 index).
		Type* ElemTy = GEP->getResultElementType();
		uint64_t ESz = DL->getTypeStoreSize(ElemTy);
		uint16_t ElemSz = (ESz > 0xFFFFu) ? 0xFFFFu : (uint16_t)ESz;
		bop(IdxIs64 ? OP_GEP64 : OP_GEP);
		b8(xorSalt(newPR(I)));
		b8(xorSalt(pr(GEP->getPointerOperand())));
		b8(xorSalt(IdxIs64 ? vr64(IdxV) : vr(IdxV)));
		b8((uint8_t)(ElemSz & 0xFF));          // elemsz lo
		b8((uint8_t)(ElemSz >> 8));            // elemsz hi
		return;
	}






	if (Op == Instruction::Call) {
		auto* CI = cast<CallInst>(I);
		// validate args (i32 / ptr / i64 / f64)


		// Lower fmodf/fmod directly to OP_BINOP_F/FBS_FREM — ptr ABI is wrong for XMM args.
		if (auto* CF = CI->getCalledFunction()) {
			StringRef FName = CF->getName();
			Type* RT = CI->getType();
			if (CI->arg_size() == 2 &&
				(FName == "fmodf" || FName == "fmod") &&
				(RT->isFloatTy() || RT->isDoubleTy())) {
				uint8_t FSubByte = (uint8_t)FBS_FREM;
				if (RT->isFloatTy()) FSubByte |= (uint8_t)FBS_F32_FLAG;
				bop(OP_BINOP_F);
				b8(xorSalt(newFR(CI)));
				b8(xorSalt(fr(CI->getArgOperand(0))));
				b8(xorSalt(fr(CI->getArgOperand(1))));
				b8(FSubByte); return;
			}
		}


		if (auto* F = CI->getCalledFunction())
			// Mirror isize(): intrinsic addresses are illegal in the callee
			// table; Tier F wrappers handle the whitelisted set upstream.
			if (F->isIntrinsic()) { markUnsupported(I); return; }

		// ── Variadic-call backstop (repo merge fix, narrowed by item-4) ─────
		// Direct variadic call sites never reach here any more: VMImpl's
		// trampolineVarargCalls() (VMPass_AggNorm.cpp) rewrites them to
		// module-cached @__obf_vm_vtramp_ trampolines before emission, so the
		// engine marshals a plain non-variadic call and the trampoline's
		// direct call lets the backend apply the target's vararg convention
		// (the old guard existed because the engine's uniform all-fixed
		// marshalling miscompiled variadic sites on AArch64-Darwin: the callee
		// read an unsaved vararg area -- see the mechanism comment there).
		// What can still arrive here is a variadic-TYPE call with no
		// resolvable callee (a genuine indirect call through a loaded
		// pointer): those safe-skip -- correct, just not virtualised. The
		// guard stays as the backstop for that shape and against regressions
		// in the forwarding pass.
		if (CI->getFunctionType() && CI->getFunctionType()->isVarArg()) {
			markUnsupported(I, "variadic indirect call (no callee to trampoline)");
			return;
		}

		for (unsigned A = 0; A < CI->arg_size(); ++A) {
			Type* AT = CI->getArgOperand(A)->getType();
			if (AT->isPointerTy() || (AT->isIntegerTy() && AT->getIntegerBitWidth() <= 32)
				|| AT->isIntegerTy(64) || AT->isFloatTy() || AT->isDoubleTy()) continue;
			markUnsupported(I); return;
		}
		Value* Fn = CI->getCalledFunction()
			? static_cast<Value*>(CI->getCalledFunction())
			: CI->getCalledOperand();
		// The callee table is a ConstantArray of function pointers, and
		// buildCalleeGlobal() casts every entry to Constant* (VMPass_Crypto.cpp).
		// A genuine indirect call -- target loaded from memory, as in Rust's
		// thread_local accessor or a closure dispatch -- has no such constant, so
		// that cast is undefined behaviour: it crashes the pass instead of
		// safe-skipping the function, violating the safe-skip contract
		// (docs/VM_RUST_PLAN.md). Reject it here with a recorded reason; the
		// function stays native. amice rejects the same shape ("non-call address
		// uses"), so this matches the reference design rather than extending it.
		if (!isa<Constant>(Fn)) {
			markUnsupported(I, "indirect call (callee table holds Constants only)");
			return;
		}
		// build a concrete FunctionType from the actual call args so that
		// SrcFTy->getNumParams() covers all args (fixed + vararg) at dispatch.
		// CI->getFunctionType() only has the fixed params (e.g. i32(i8*, ...)).
		SmallVector<Type*, 16> ConcreteArgTys;
		for (unsigned A = 0; A < CI->arg_size(); ++A)
			ConcreteArgTys.push_back(CI->getArgOperand(A)->getType());
		FunctionType* ConcreteFTy = FunctionType::get(
			CI->getType(), ConcreteArgTys, CI->getFunctionType()->isVarArg());
		uint8_t FI = callee(Fn, ConcreteFTy);
		unsigned NAw = CI->arg_size();
		if (NAw > 16) {
			markUnsupported(I, "CALL arg count exceeds MaxArgs (16)");
			return;
			
		}
		uint8_t NA = (uint8_t)NAw;



		// Emit opcode + optional dst slot
		if (Ty->isVoidTy()) {
			bop(OP_CALL_VOID);
		}
		else if (Ty->isIntegerTy() && Ty->getIntegerBitWidth() <= 32) {
			// i1/i8/i16/i32 returns all ride OP_CALL_INT into an i32 vreg
			// slot; the engine case builder zexts narrow returns (see
			// buildCall2 / ensureCallFTyCases).
			bop(OP_CALL_INT);   b8(xorSalt(newVR(I)));
		}
		else if (Ty->isPointerTy()) {
			bop(OP_CALL_PTR);   b8(xorSalt(newPR(I)));
		}
		else if (Ty->isIntegerTy(64)) {
			bop(OP_CALL_INT64); b8(xorSalt(newVR64(I)));
		}
		else if (Ty->isFloatTy() || Ty->isDoubleTy()) {
			bop(OP_CALL_F);     b8(xorSalt(newFR(I)));
		}
		else { markUnsupported(I); return; }
		// Common header: fn, nargs  (flags/argtypes removed -- now in GVFTyIndices)
		b8(FI); b8(NA);

		// Per-arg register indices
		for (unsigned A = 0; A < NA; ++A) {
			Value* Arg = CI->getArgOperand(A);
			Type* AT = Arg->getType();
			if (AT->isPointerTy())                        b8(xorSalt(pr(Arg)));
			else if (AT->isIntegerTy(64))                 b8(xorSalt(vr64(Arg)));
			else if (AT->isFloatTy() || AT->isDoubleTy()) b8(xorSalt(fr(Arg)));
			else										  b8(xorSalt(vr(Arg)));
		}
		return;
	}


	if (isBranchOpcode(Op)) {
		auto* BI = cast<BranchInst>(I);
		if (BI->isUnconditional()) {
			bop(OP_JMP); fixup_u32(BI->getSuccessor(0));
		}
		else {
			bop(OP_JMPC); b8(xorSalt(vr(BI->getCondition())));
			fixup_u32(BI->getSuccessor(0));
			fixup_u32(BI->getSuccessor(1));
		}
		return;
	}


	if (Op == Instruction::Switch) {
		auto* SI = cast<SwitchInst>(I);
		if (!SI->getCondition()->getType()->isIntegerTy(32)) { markUnsupported(I); return; }
		unsigned NC = SI->getNumCases();
		if (NC > 0xFFFFu) { markUnsupported(I); return; }

		bop(OP_SWITCH);
		b8(xorSalt(vr(SI->getCondition())));
		u16((uint16_t)NC);
		fixup_u32(SI->getDefaultDest());
		for (auto& C : SI->cases()) {
			auto* CV = C.getCaseValue();
			// i32 only here, so case value is always <=32b
			u32((uint32_t)CV->getZExtValue());
			fixup_u32(C.getCaseSuccessor());
		}
		return;
	}



	if (Op == Instruction::Ret) {
		auto* RI = cast<ReturnInst>(I);
		Value* RV = RI->getReturnValue();
		if (!RV) { bop(OP_RET_VOID); return; }
		if (RV->getType()->isPointerTy()) { bop(OP_RET_PTR); b8(xorSalt(pr(RV)));   return; }
		if (RV->getType()->isIntegerTy(64)) { bop(OP_RET_INT); b8(xorSalt(vr64(RV))); return; }
		if (RV->getType()->isFloatTy() || RV->getType()->isDoubleTy()) { bop(OP_RET_F);   b8(xorSalt(fr(RV)));   return; }
		if (isVecAggType(RV->getType())) {
			Value* Repr = AggReprsPtr ? (*AggReprsPtr)[RV] : nullptr;
			if (!Repr) { markUnsupported(I); return; }
			AggRetPreg = pr(Repr);
			bop(OP_RET_VOID);
			return;
		}
		bop(OP_RET_INT); b8(xorSalt(vr(RV)));

		return;
	}


	markUnsupported(I);
}

void BytecodeEmitter::emit(BasicBlock* BB) {
	if (Unsupported) return;
	BlockIP[BB] = ip();   // record this block's start IP during emission
	for (Instruction& I : *BB) {
		if (Unsupported) return;
		emit(&I);
	}
}

bool BytecodeEmitter::run(Function& F, uint8_t S, const DataLayout& D) {

	// Reset per-run state
	BC.clear();
	BlockIP.clear();
	VR.clear();
	VR64.clear();
	PR.clear();
	CalleeTab.clear();
	CalleeFTyTab.clear();
	PHIAllocas.clear();
	// NOTE: AggArgAllocas is NOT cleared here -- VMImpl::normalizeAggregates()
	// fills it BEFORE run() (one descriptor per aggregate parameter: the
	// representation alloca created at the entry + the Argument it stands in
	// for), and E is a fresh per-function member, so the vector is empty at
	// VMImpl::run() start by construction. Clearing here would wipe those
	// descriptors and the wrapper's aggregate-argument preload would silently
	// do nothing (virtualised bodies then read uninitialised stack memory for
	// every aggregate parameter).
	AggRetPreg = -1;
	ImmLoads.clear();
	ImmLoads64.clear();
	PtrLoads.clear();
	FR.clear();
	ImmLoadsF.clear();
	Fixups.clear();
	NVR = NVR64 = NPR = NFR = 0;
	FusedAddToMul.clear();
	SkippedMuls.clear();
	FusedAddToShl.clear();
	SkippedShls.clear();
	FusedSelToCmp.clear();
	SkippedCmps.clear();
	FusedCmpToAnd.clear();
	SkippedAnds.clear();

	Unsupported = false;
	FirstUnsupportedInst = nullptr;
	FirstUnsupportedVal = nullptr;
	FirstUnsupportedWhy.clear();
	FailReason.clear();


	Salt = S;
	DL = &D;

	// F11: liveness-recycling groundwork -- block indexing + the all-blocks
	// mask for exclusive values. Runs before ANY slot allocation so arguments
	// and entry allocas record their exclusive unions; the pool masks follow
	// after the superOps scan, just before pre-assignment.
	initLiveBlocks(F);

	// (+i64 regfile plumbing): allow pointers, <=32-bit ints (i32 vregs), and i64 ints (i64 vregs).
	for (Argument& A : F.args()) {
		Type* AT = A.getType();
		if (AT->isPointerTy()) continue;
		if (AT->isIntegerTy()) {
			unsigned BW = AT->getIntegerBitWidth();
			if (BW <= 32 || BW == 64) continue;
		}
		if (AT->isFloatTy() || AT->isDoubleTy()) continue;
		// Aggregate parameters (rustc passes structs/arrays/fat pointers by
		// value): leaf support was validated by VMImpl::normalizeAggregates()
		// before run(); here they get a preg slot like pointers -- the wrapper
		// materialises the alloca + store (AggArgAllocas descs).
		if (isVecAggType(AT)) continue;
		markUnsupportedValue(&A);
	}

	if (Unsupported) { setFail(describeUnsupported()); return false; }


	// Assign slots for args
	for (Argument& A : F.args()) {
		Type* AT = A.getType();
		if (AT->isPointerTy()) newPR(&A);
		else if (AT->isIntegerTy(64)) newVR64(&A);
		else if (AT->isIntegerTy()) newVR(&A);
		else if (AT->isFloatTy() || AT->isDoubleTy()) newFR(&A);
		else if (isVecAggType(AT)) {
			// Representation handled by VMImpl::normalizeAggregates(): a
			// body-side entry alloca (which Pass 1's entry scan gives a preg
			// slot and the wrapper re-creates) plus an AggArgDesc recorded
			// there. The argument value itself needs no register-file slot.
			continue;
		}
		else { markUnsupportedValue(&A); }
	}

	// Assign preg slots for every alloca in the entry block.
	//
	// Originally this loop terminated at the first non-alloca instruction on
	// the assumption that all entry-block allocas form a contiguous prefix
	// (true for PHI-demoted IR coming straight out of clang -O0). Earlier
	// passes can break that invariant — vcall inserts
	//     %vcall.slot = alloca i32
	//     %vcall.slot.p2i = ptrtoint ptr %vcall.slot to i64
	//     %vcall.slot.p2i32 = trunc i64 ... to i32
	//     %vcall.slot.init = xor i32 ...
	//     store i32 ..., ptr %vcall.slot
	// at the top of entry, sandwiching the user allocas behind non-alloca
	// init code. With `break`, the user allocas (%x.addr, %y.addr, ...) were
	// silently dropped from slot assignment, and the bytecode emitter then
	// asserted "pr(): untracked non-const ptr" on the first store that
	// referenced one. Scan the whole entry block instead and register every
	// alloca we find.
	for (Instruction& I : F.getEntryBlock()) {
		auto* AI = dyn_cast<AllocaInst>(&I);
		if (!AI) continue;
		PhiAllocaDesc D;
		D.Slot = newPR(AI);
		D.AllocTy = AI->getAllocatedType();
		D.A = AI->getAlign();
		D.Name = AI->getName().str();
		PHIAllocas.push_back(std::move(D));
	}

	// superOps: identify fusion candidates before slot pre-assignment, so the
	// pre-assignment loop below can skip handing a fused-away mul its own
	// (unused) slot.
	if (SuperOps) scanSuperOps(F);

	// F11: pool classification + liveness masks -- after the superOps scan
	// (fused-away values are not pool) and before pre-assignment (pool slot
	// allocations see their masks).
	computeLiveMasks(F);

	// F11: banks forecast to overflow get their constants pre-assigned first
	// (lazy materialisation would arrive at an exhausted bank; a constant's
	// entry-preload window overlaps every recycled slot otherwise). No-op for
	// banks that fit -- historical lazy order preserved byte-identically.
	preAssignConstants();

	// Pre-assign slots for *all* instruction results (except allocas/unreachable).
	// This removes any reliance on basic-block iteration order for vr()/pr() lookups,
	// and makes constants/pointer-const pools naturally allocate "above" all SSA results.
	for (BasicBlock& BB : F) {
		for (Instruction& I : BB) {
			if (isa<AllocaInst>(&I) || isa<UnreachableInst>(&I)) continue;

			// superOps: a fused-away mul's own SSA value never gets a slot --
			// its result is computed inline by its fused add's OP_MULADD. The
			// add itself needs no special-casing here: it falls through to
			// the normal integer-slot assignment just below, exactly as any
			// other i32-producing instruction would.
			if (SuperOps && SkippedMuls.count(&I)) continue;
			if (SuperOps && SkippedShls.count(&I)) continue;
			if (SuperOps && SkippedCmps.count(&I)) continue;
			if (SuperOps && SkippedAnds.count(&I)) continue;

			Type* Ty = I.getType();
			if (Ty->isVoidTy()) continue;

			if (Ty->isPointerTy()) {
				newPR(&I);
				continue;
			}

			if (Ty->isIntegerTy(64)) {
				newVR64(&I);
				continue;
			}

			if (Ty->isIntegerTy()) {
				unsigned BW = Ty->getIntegerBitWidth();
				if (BW <= 32) { newVR(&I); continue; }
			}

			// float/double → freg file
			if (Ty->isFloatTy() || Ty->isDoubleTy()) { newFR(&I); continue; }


			// Any other result type is not representable in the current VM ISA.
			markUnsupportedValue(&I);
		}
	}

	if (Unsupported) { setFail(describeUnsupported()); return false; }



	// Single pass: emit all blocks; emit(BasicBlock*) populates BlockIP as it goes.
	// Forward branch targets are recorded as Fixups with a 0x00000000 placeholder.
	for (BasicBlock& BB : F) emit(&BB);

	// constInStream: move int/i64/fp constant slot seeding out of the plaintext
	// wrapper preload stores and into the encrypted bytecode stream as a
	// prologue. ImmLoads/ImmLoads64/ImmLoadsF are only fully populated once the
	// block-emission loop above has walked every instruction operand (vr()/
	// vr64()/fr() append to them lazily on first use), so the prologue can only
	// be built afterwards. It is then spliced in front of the already-emitted
	// block bytes; every recorded offset (BlockIP entries, Fixup placeholders)
	// is shifted by the prologue length so branch targets and the fixup patch
	// loop below still resolve correctly.
	if (ConstInStream && !Unsupported) {
		SmallVector<uint8_t, 1024> Body;
		Body.swap(BC);

		// keyedDispatch: every position recorded in KeyedOpIPs so far belongs to
		// the body (the prologue hasn't been written yet) and was baked with a
		// key computed against its pre-splice IP -- see the re-key loop below.
		size_t BodyOpCount = KeyedOpIPs.size();

		for (auto& KV : ImmLoads) {
			bop(OP_LOADI);
			b8(xorSalt(KV.first));
			u32((uint32_t)KV.second->getZExtValue());
		}
		for (auto& KV : ImmLoads64) {
			bop(OP_LOADI64);
			b8(xorSalt(KV.first));
			u64(KV.second->getZExtValue());
		}
		for (auto& KV : ImmLoadsF) {
			bop(OP_LOADI_F);
			b8(xorSalt(KV.first));
			double DV = KV.second->getType()->isDoubleTy()
				? KV.second->getValueAPF().convertToDouble()
				: (double)KV.second->getValueAPF().convertToFloat();
			f64(DV);
		}

		uint32_t PrologueLen = ip();
		BC.append(Body.begin(), Body.end());

		// keyedDispatch: re-key every body opcode byte now that its final
		// (post-splice) IP is known -- strip the stale pre-splice mask and apply
		// the correct one. Prologue opcode bytes (recorded after BodyOpCount)
		// were already written at their final IP and are left untouched.
		if (KeyedDispatch) {
			for (size_t i = 0; i < BodyOpCount; ++i) {
				uint32_t OldIP = KeyedOpIPs[i];
				uint32_t NewIP = OldIP + PrologueLen;
				BC[NewIP] ^= opKeyByteCT(KeyedSalt, OldIP) ^ opKeyByteCT(KeyedSalt, NewIP);
				KeyedOpIPs[i] = NewIP;
			}
		}

		for (auto& KV : BlockIP) KV.second += PrologueLen;
		for (Fixup& FX : Fixups) FX.Offset += PrologueLen;

		// Nothing branches to IP=0 directly (the prologue falls through into
		// the now-shifted entry block), but the verifier requires IP=0 itself
		// to be a recognised block start since that is where the interpreter
		// begins fetching. Record it under a null key -- BlockIP is only ever
		// read for its values (verifier) or looked up by real BasicBlock*
		// fixup targets (patch loop below), never iterated by key, so a
		// null-keyed marker entry is safe.
		BlockIP[nullptr] = 0;

		// These three constant kinds are now seeded by the prologue above, not
		// by the wrapper's plaintext preload stores. Pointer constants
		// (PtrLoads) are left untouched — they are relocations, not secrets,
		// and stay in the wrapper.
		ImmLoads.clear();
		ImmLoads64.clear();
		ImmLoadsF.clear();
	}

	// Patch all forward-branch placeholders now that every BlockIP is known.
	for (const Fixup& FX : Fixups) {
		uint32_t V = BlockIP.lookup(FX.Target);
		if (BlindTargets) V ^= tgtKeyCT(SaltFull);
		BC[FX.Offset + 0] = (uint8_t)(V);
		BC[FX.Offset + 1] = (uint8_t)(V >> 8);
		BC[FX.Offset + 2] = (uint8_t)(V >> 16);
		BC[FX.Offset + 3] = (uint8_t)(V >> 24);
	}

	if (Unsupported) { setFail(describeUnsupported()); return false; }

	if (NVR > 250 || NVR64 > 250 || NPR > 250 || NFR > 250) {
		setFail("register file size overflow");
		return false;
	}
	if (BC.empty()) {
		setFail("empty bytecode");
		return false;
	}
	VMBytecodeBytes += BC.size(); VMVirtRegs += NVR; VMVirtRegs += NVR64; VMVirtRegs += NPR; VMVirtRegs += NFR;

	return true;
}