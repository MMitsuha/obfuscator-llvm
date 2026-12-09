#include "llvm/ADT/DenseMap.h"
#include "llvm/ADT/SmallVector.h"
#include "llvm/ADT/Statistic.h"
#include "llvm/ADT/Twine.h"
#include "llvm/IR/BasicBlock.h"
#include "llvm/IR/CFG.h"
#include "llvm/IR/Constants.h"
#include "llvm/IR/DataLayout.h"
#include "llvm/IR/DerivedTypes.h"
#include "llvm/IR/Function.h"
#include "llvm/IR/GlobalVariable.h"
#include "llvm/IR/IRBuilder.h"
#include "llvm/IR/InlineAsm.h"
#include "llvm/IR/Instructions.h"
#include "llvm/IR/Intrinsics.h"
#include "llvm/IR/Module.h"
#include "llvm/Support/Alignment.h"
#include "llvm/Support/Debug.h"
#include "llvm/Support/raw_ostream.h"
#include "llvm/Transforms/Utils/Local.h"
#include "llvm/Transforms/Utils/ModuleUtils.h"

#include "llvm/Transforms/Obfuscator/VMPass_Impl.h"
#include "llvm/Transforms/Obfuscator/VMPass_ISA.h"
#include "llvm/Transforms/Obfuscator/VMPass_Emitter.h"
#include "llvm/Transforms/Obfuscator/VMPass_Verifier.h"
#include "llvm/Transforms/Obfuscator/ObfuscationOptions.h"

#include <functional>
#include <cstdlib>
using namespace llvm;

#define DEBUG_TYPE "vm"

STATISTIC(VMFunctions, "Functions virtualised by VMPass");



bool VMImpl::run() {
	// Phase 1: consolidate multi-value return sites into a single return
	// block + PHI. Runs BEFORE demotion so the synthetic PHI rides the normal
	// demotion/representation pipeline (scalar PHIs demote to allocas;
	// aggregate PHIs demote to alloca+load/store, which normalizeAggregates
	// below then scalarises).
	consolidateReturnBlocks();

	// Demote PHI nodes to memory
	SmallVector<PHINode*, 32> Phis;
	for (BasicBlock& BB : F)
		for (Instruction& I : BB)
			if (auto* PN = dyn_cast<PHINode>(&I)) Phis.push_back(PN);
	for (PHINode* PN : Phis) DemotePHIToStack(PN);






	//     Lower/strip intrinsics that clang emits at -O0 but the VM cannot
	//      encode.  Three tiers:
	//        A) Strip  — debug, lifetime, assume: zero runtime semantics.
	//        B) Memory — memcpy/memmove/memset with constant size ≤ 8:
	//                    replace with a single typed load+store or store.
	//        C) Float  — fabs, fmuladd, fma, minnum, maxnum, copysign:
	//                    expand to FNeg/FMul/FAdd/FCmp/Select the VM handles.
	//        D) Int    — abs: expand to ICmp/Sub/Select.
	//      Anything else stays and isize() will markUnsupported gracefully.
	{
		SmallVector<CallInst*, 32> Intrinsics;
		for (BasicBlock& BB : F)
			for (Instruction& I : BB)
				if (auto* CI = dyn_cast<CallInst>(&I))
					if (auto* CF = CI->getCalledFunction(); CF && CF->isIntrinsic())
						Intrinsics.push_back(CI);

		for (CallInst* CI : Intrinsics) {
			Intrinsic::ID IID = CI->getCalledFunction()->getIntrinsicID();
			IRBuilder<> B(CI);

			//  Tier A: strip ─
			switch (IID) {
			case Intrinsic::lifetime_start:
			case Intrinsic::lifetime_end:
			case Intrinsic::dbg_declare:
			case Intrinsic::dbg_value:
			case Intrinsic::dbg_assign:
			case Intrinsic::assume:
				CI->eraseFromParent();
				continue;
			// Pure TBAA-metadata carriers with no runtime semantics: rustc
			// -O3 emits llvm.experimental.noalias.scope.decl around every
			// allocation site, and the emitter rejects intrinsics, so without
			// this strip whole functions safe-skip on it. (invariant.start /
			// launder.invariant.group DO carry semantics -- left unsupported.)
			case Intrinsic::experimental_noalias_scope_decl:
				CI->eraseFromParent();
				continue;
			default: break;
			}

			//  Tier B: memcpy / memmove
			//  Constant sizes 1/2/4/8 keep the historical single typed
			//  load+store. Sizes up to 64 expand into greedy 8/4/2/1-byte
			//  chunk copies (rustc -O0 emits 16/24/32/48-byte memcpys for
			//  String/Vec/fmt structs -- the emitter rejects the intrinsic,
			//  so without this whole functions safe-skip). memmove is only
			//  expanded for the trivial sizes: chunked copies are not
			//  overlap-safe, and memmove's contract allows overlap.
			//  Everything else (non-constant size, > 64, memmove) stays and
			//  is picked up by the emitter's intrinsic-call whitelist.
			//  NOTE: chunk loads/stores carry the same natural-alignment
			//  assumption as the historical single-op form.
			if (IID == Intrinsic::memcpy || IID == Intrinsic::memmove) {
				if (auto* SzC = dyn_cast<ConstantInt>(CI->getArgOperand(2))) {
					uint64_t Sz = SzC->getZExtValue();
					Value* Dst = CI->getArgOperand(0);
					Value* Src = CI->getArgOperand(1);
					if (Sz == 1 || Sz == 2 || Sz == 4 || Sz == 8) {
						Type* ElemTy = (Sz == 1) ? (Type*)I8Ty
							: (Sz == 2) ? (Type*)I16Ty
							: (Sz == 4) ? (Type*)I32Ty : (Type*)I64Ty;
						B.CreateStore(B.CreateLoad(ElemTy, Src, "mc.ld"), Dst);
						CI->eraseFromParent();
						continue;
					}
					if (IID == Intrinsic::memcpy && Sz <= 64) {
						static const uint64_t Chunks[] = {8, 4, 2, 1};
						uint64_t Off = 0;
						for (uint64_t C : Chunks) {
							while (Off + C <= Sz) {
								Type* ET = (C == 8) ? (Type*)I64Ty
									: (C == 4) ? (Type*)I32Ty
									: (C == 2) ? (Type*)I16Ty : (Type*)I8Ty;
								Value* SGep = B.CreateGEP(I8Ty, Src,
									B.getInt64(Off), "mc.gep.s");
								Value* LV = B.CreateLoad(ET, SGep, "mc.ld");
								Value* DGep = B.CreateGEP(I8Ty, Dst,
									B.getInt64(Off), "mc.gep.d");
								B.CreateStore(LV, DGep);
								Off += C;
							}
						}
						if (Off == Sz) {
							CI->eraseFromParent();
							continue;
						}
					}
				}
				continue;
			}

			//  Tier B: memset -- constant size ≤ 64 expands into chunked
			//  constant stores (a fill has no read side, so any size is
			//  overlap-safe); size 0 erases without storing. Larger or
			//  non-constant memsets stay for the emitter whitelist.
			if (IID == Intrinsic::memset) {
				auto* SzC = dyn_cast<ConstantInt>(CI->getArgOperand(2));
				auto* ValC = dyn_cast<ConstantInt>(CI->getArgOperand(1));
				if (SzC && ValC) {
					uint64_t Sz = SzC->getZExtValue();
					uint8_t  Val = (uint8_t)ValC->getZExtValue();
					if (Sz == 0) {
						CI->eraseFromParent();
						continue;
					}
					if (Sz <= 8) {
						uint64_t Fill = 0;
						for (uint64_t i = 0; i < Sz; ++i) Fill |= ((uint64_t)Val << (i * 8));
						Type* ElemTy = IntegerType::get(Ctx, (unsigned)(Sz * 8));
						B.CreateStore(ConstantInt::get(ElemTy, Fill), CI->getArgOperand(0));
						CI->eraseFromParent();
						continue;
					}
					if (Sz <= 64) {
						static const uint64_t Chunks[] = {8, 4, 2, 1};
						uint64_t Off = 0;
						for (uint64_t C : Chunks) {
							while (Off + C <= Sz) {
								Type* ET = (C == 8) ? (Type*)I64Ty
									: (C == 4) ? (Type*)I32Ty
									: (C == 2) ? (Type*)I16Ty : (Type*)I8Ty;
								uint64_t Fill = 0;
								for (uint64_t i = 0; i < C; ++i) Fill |= ((uint64_t)Val << (i * 8));
								Value* DGep = B.CreateGEP(I8Ty, CI->getArgOperand(0),
									B.getInt64(Off), "ms.gep");
								B.CreateStore(ConstantInt::get(ET, Fill), DGep);
								Off += C;
							}
						}
						if (Off == Sz) {
							CI->eraseFromParent();
							continue;
						}
					}
				}
				continue;
			}

			//  Tier C: fabs(x) → x >= 0.0 ? x : -x 
			if (IID == Intrinsic::fabs) {
				Value* X = CI->getArgOperand(0);
				Type* FT = X->getType();
				Value* Neg = B.CreateFNeg(X, "fabs.neg");
				Value* Cmp = B.CreateFCmpOGE(X, ConstantFP::get(FT, 0.0), "fabs.cmp");
				Value* R = B.CreateSelect(Cmp, X, Neg, "fabs.r");
				CI->replaceAllUsesWith(R);
				CI->eraseFromParent();
				continue;
			}

			//  Tier C: fmuladd / fma → a*b + c ─
			if (IID == Intrinsic::fmuladd || IID == Intrinsic::fma) {
				Value* A = CI->getArgOperand(0);
				Value* Bv = CI->getArgOperand(1);
				Value* C = CI->getArgOperand(2);
				Value* R = B.CreateFAdd(B.CreateFMul(A, Bv, "fma.mul"), C, "fma.add");
				CI->replaceAllUsesWith(R);
				CI->eraseFromParent();
				continue;
			}

			//  Tier C: minnum / maxnum 
			if (IID == Intrinsic::minnum) {
				Value* A = CI->getArgOperand(0), * Bv = CI->getArgOperand(1);
				Value* R = B.CreateSelect(B.CreateFCmpOLT(A, Bv, "min.cmp"), A, Bv, "min.r");
				CI->replaceAllUsesWith(R);
				CI->eraseFromParent();
				continue;
			}
			if (IID == Intrinsic::maxnum) {
				Value* A = CI->getArgOperand(0), * Bv = CI->getArgOperand(1);
				Value* R = B.CreateSelect(B.CreateFCmpOGT(A, Bv, "max.cmp"), A, Bv, "max.r");
				CI->replaceAllUsesWith(R);
				CI->eraseFromParent();
				continue;
			}

			//  Tier C: copysign(mag, sgn)
			if (IID == Intrinsic::copysign) {
				Value* Mag = CI->getArgOperand(0);
				Value* Sgn = CI->getArgOperand(1);
				Type* FT = Mag->getType();
				Value* Zero = ConstantFP::get(FT, 0.0);
				Value* NegM = B.CreateFNeg(Mag, "cs.nm");
				Value* AbsM = B.CreateSelect(B.CreateFCmpOGE(Mag, Zero, "cs.ac"), Mag, NegM, "cs.am");
				Value* R = B.CreateSelect(B.CreateFCmpOGE(Sgn, Zero, "cs.sc"),
					AbsM, B.CreateFNeg(AbsM, "cs.na"), "cs.r");
				CI->replaceAllUsesWith(R);
				CI->eraseFromParent();
				continue;
			}

			//  Tier D: abs(x, _) → x < 0 ? -x : x ─
			if (IID == Intrinsic::abs) {
				Value* X = CI->getArgOperand(0);
				Type* IT = X->getType();
				Value* Zero = ConstantInt::get(IT, 0);
				Value* Neg = B.CreateSub(Zero, X, "abs.neg");
				Value* R = B.CreateSelect(B.CreateICmpSLT(X, Zero, "abs.cmp"), Neg, X, "abs.r");
				CI->replaceAllUsesWith(R);
				CI->eraseFromParent();
				continue;
			}

			//  Tier E: rotates -- llvm.fshl/fshr(a, b, c) is rotate_left/right
			//  of a by c. rustc emits these for u8/u16/u32/u64 rotate_* even
			//  at -O3 (the intrinsic reject in isize() kills the whole
			//  function). Expand with the b=0-safe identity
			//      rotl(a,c) = (a << c) | (a >> ((-c) & (W-1)))
			//      rotr(a,c) = (a >> c) | (a << ((-c) & (W-1)))
			//  using only emitter-supported ops. Widths < 32 widen to i32 but
			//  keep the ORIGINAL-width mask, so the rotation stays inside the
			//  source width (masking with 31 instead would shift in zeros and
			//  lose the wrapped bits).
			if (IID == Intrinsic::fshl || IID == Intrinsic::fshr) {
				Value* A = CI->getArgOperand(0);
				Value* C = CI->getArgOperand(2);
				Type* AT = A->getType();
				if (!AT->isIntegerTy()) continue;
				unsigned W = AT->getIntegerBitWidth();
				if (W == 0 || W > 64) continue;
				Type* WT = (W >= 32) ? AT : (Type*)I32Ty;
				Value* AW = (WT == AT) ? A : B.CreateZExt(A, WT, "rt.aw");
				Value* CW = (C->getType() == WT) ? C : B.CreateZExt(C, WT, "rt.cw");
				Value* NegC = B.CreateSub(ConstantInt::get(WT, 0), CW, "rt.negc");
				Value* Mask = B.CreateAnd(NegC, ConstantInt::get(WT, W - 1), "rt.mask");
				// rotl(a,c) = (a << c) | (a >> ((-c) & (W-1)))
				// rotr(a,c) = (a >> c) | (a << ((-c) & (W-1)))
				// NOTE: the two directions use CW and Mask on OPPOSITE sides;
				// swapping them silently turns rotr into rotl.
				Value* R;
				if (IID == Intrinsic::fshl) {
					Value* S = B.CreateShl(AW, CW, "rt.shl");
					Value* L = B.CreateLShr(AW, Mask, "rt.lshr");
					R = B.CreateOr(S, L, "rt.rotl");
				} else {
					Value* L = B.CreateLShr(AW, CW, "rt.lshr");
					Value* S = B.CreateShl(AW, Mask, "rt.shl");
					R = B.CreateOr(L, S, "rt.rotr");
				}
				Value* Final = (WT == AT) ? (Value*)R : B.CreateTrunc(R, AT, "rt.tr");
				CI->replaceAllUsesWith(Final);
				CI->eraseFromParent();
				continue;
			}

			//  Tier E2: umax / umin -- rustc's Vec growth computes capacity
			//  caps with these; expand to select(icmp ugt/ult a, b, a, b).
			//  Widths < 32 widen to i32 (zero-extension preserves unsigned
			//  order), compare+select there, and narrow back.
			if (IID == Intrinsic::umax || IID == Intrinsic::umin) {
				Value* A = CI->getArgOperand(0);
				Value* Bv = CI->getArgOperand(1);
				Type* AT = A->getType();
				if (!AT->isIntegerTy() || Bv->getType() != AT) continue;
				unsigned W = AT->getIntegerBitWidth();
				if (W != 1 && W != 8 && W != 16 && W != 32 && W != 64) continue;
				CmpInst::Predicate P = (IID == Intrinsic::umax)
										 ? CmpInst::ICMP_UGT : CmpInst::ICMP_ULT;
				if (W >= 32) {
					Value* C = B.CreateICmp(P, A, Bv, "um.c");
					Value* R = B.CreateSelect(C, A, Bv, "um.s");
					CI->replaceAllUsesWith(R);
					CI->eraseFromParent();
					continue;
				}
				Value* A32 = B.CreateZExt(A, I32Ty, "um.aw");
				Value* B32 = B.CreateZExt(Bv, I32Ty, "um.bw");
				Value* C = B.CreateICmp(P, A32, B32, "um.c32");
				Value* R32 = B.CreateSelect(C, A32, B32, "um.s32");
				Value* R = B.CreateTrunc(R32, AT, "um.t");
				CI->replaceAllUsesWith(R);
				CI->eraseFromParent();
				continue;
			}

			//  Tier G: llvm.{s,u}{add,sub}.with.overflow -- the {T, i1} pair
			//  result is an aggregate isize() cannot encode (rustc -O0 emits
			//  these for every checked +/-. Expand into a wrapping op plus a
			//  scalar overflow flag and rewire the two extractvalue
			//  projections. Only rewrites when EVERY user is an
			//  ExtractValueInst with index 0 (value) or 1 (flag); anything
			//  else is left for the safe-skip path. Signed overflow is
			//  evaluated on the WRAPPED (truncated) sum so W<32 widths see
			//  the wrap; unsigned uses carry/borrow/max forms per width.
			if (IID == Intrinsic::sadd_with_overflow || IID == Intrinsic::ssub_with_overflow ||
				IID == Intrinsic::uadd_with_overflow || IID == Intrinsic::usub_with_overflow) {
				auto* ST = dyn_cast<StructType>(CI->getType());
				if (!ST || ST->getNumElements() != 2) continue;
				Type* ETy = ST->getElementType(0);
				if (!ETy->isIntegerTy() || !ST->getElementType(1)->isIntegerTy(1)) continue;
				unsigned W = ETy->getIntegerBitWidth();
				if (W != 8 && W != 16 && W != 32 && W != 64) continue;

				SmallVector<ExtractValueInst*, 4> Exts;
				bool Ok = true;
				for (User* U : CI->users()) {
					auto* EI = dyn_cast<ExtractValueInst>(U);
					if (!EI || EI->getNumIndices() != 1 ||
						(EI->getIndices()[0] != 0 && EI->getIndices()[0] != 1)) {
						Ok = false; break;
					}
					Exts.push_back(EI);
				}
				if (!Ok) continue;
				if (Exts.empty()) { CI->eraseFromParent(); continue; }

				Value* A = CI->getArgOperand(0);
				Value* Bv = CI->getArgOperand(1);
				const bool Signed = (IID == Intrinsic::sadd_with_overflow ||
									 IID == Intrinsic::ssub_with_overflow);
				const bool IsAdd = (IID == Intrinsic::sadd_with_overflow ||
								 IID == Intrinsic::uadd_with_overflow);

				// Widened working type: i32 for W<32, native otherwise.
				Type* WT = (W == 64) ? (Type*)I64Ty : (Type*)I32Ty;
				Value* AW = (W == 64) ? (Value*)A
					: (Signed ? (Value*)B.CreateSExt(A, WT, "of.aw")
							  : (Value*)B.CreateZExt(A, WT, "of.aw"));
				Value* BW = (W == 64) ? (Value*)Bv
					: (Signed ? (Value*)B.CreateSExt(Bv, WT, "of.bw")
							  : (Value*)B.CreateZExt(Bv, WT, "of.bw"));
				Value* SumW = IsAdd ? B.CreateAdd(AW, BW, "of.sum")
									: B.CreateSub(AW, BW, "of.sum");
				Value* Sum = (W == 64) ? (Value*)SumW
						   : (W == 32) ? (Value*)SumW
						   : (Value*)B.CreateTrunc(SumW, ETy, "of.sumtr");

				Value* Ovf = nullptr;
				if (!Signed) {
					if (W >= 32) {
						// Wrapping add at WT width: carry ⟺ sum < a.
						// Sub: borrow ⟺ a < b (width-independent).
						Ovf = IsAdd ? (Value*)B.CreateICmpULT(SumW, AW, "of.ovf")
									: (Value*)B.CreateICmpULT(AW, BW, "of.ovf");
					} else {
						// W<32: the widened sum cannot wrap; compare vs max.
						uint64_t Max = (W == 8) ? 255ull : 65535ull;
						Ovf = IsAdd
								? (Value*)B.CreateICmpUGT(SumW, ConstantInt::get(WT, Max), "of.ovf")
								: (Value*)B.CreateICmpULT(AW, BW, "of.ovf");
					}
				} else {
					// Signed: sign pattern on the wrapped sum.
					Value* SumC = (W == 64 || W == 32) ? (Value*)SumW
							: (Value*)B.CreateSExt(Sum, WT, "of.sc");
					Value* Za = B.CreateICmpSGE(AW, ConstantInt::get(WT, 0), "of.za");
					Value* Zb = B.CreateICmpSGE(BW, ConstantInt::get(WT, 0), "of.zb");
					Value* Zs = B.CreateICmpSGE(SumC, ConstantInt::get(WT, 0), "of.zs");
					// Combine the flags as i32 0/1 values with xor/and --
					// the emitter has no i1 binops, so `and i1` would be
					// rejected (the flags themselves are compared at i32).
					Value* tza = B.CreateZExt(Za, I32Ty, "of.tza");
					Value* tzb = B.CreateZExt(Zb, I32Ty, "of.tzb");
					Value* tzS = B.CreateZExt(Zs, I32Ty, "of.tzs");
					Value* One = ConstantInt::get(I32Ty, 1);
					Value* Comb = nullptr;
					if (IsAdd) {
						// ovf ⟺ sign(a)==sign(b) && sign(sum)!=sign(a)
						//       ⟺ (1 ^ (tza^tzb)) & (tza^tzS)
						Value* X = B.CreateXor(tza, tzb, "of.x1");
						Value* Xn = B.CreateXor(X, One, "of.x1n");
						Value* Y = B.CreateXor(tza, tzS, "of.x2");
						Comb = B.CreateAnd(Xn, Y, "of.c1");
					} else {
						// ovf ⟺ sign(a)!=sign(b) && sign(sum)==sign(b)
						//       ⟺ (tza^tzb) & (1 ^ (tzS^tzb))
						Value* X = B.CreateXor(tza, tzb, "of.x1");
						Value* Y = B.CreateXor(tzS, tzb, "of.x2");
						Value* Yn = B.CreateXor(Y, One, "of.x2n");
						Comb = B.CreateAnd(X, Yn, "of.c2");
					}
					Ovf = B.CreateTrunc(Comb, Type::getInt1Ty(Ctx), "of.ovf");
				}

				for (ExtractValueInst* EI : Exts) {
					Value* Repl = (EI->getIndices()[0] == 0) ? (Value*)Sum : (Value*)Ovf;
					EI->replaceAllUsesWith(Repl);
					EI->eraseFromParent();
				}
				CI->eraseFromParent();
				continue;
			}

			//  Tier I: llvm.{s,u}cmp -- three-way compares (new in LLVM 23;
			//  rustc lowers Ord-style integer comparisons to these). Expand
			//  to the canonical icmp-pair + subtract form:
			//      r = (a >b ? 1:0) - (a <b ? 1:0)   in {-1, 0, 1}
			//  computed at i32 and narrowed to the intrinsic's result width
			//  (trunc i32->i8/i16 keeps -1 as 0xFF/0xFFFF -- exact for the
			//  two's-complement i8/i16 result; sext for i64). Compare width
			//  rides the emitter's icmp accept set (i8/i16 narrow + i32/i64).
			//  Every piece is an existing opcode -- no ISA change.
			if (IID == Intrinsic::scmp || IID == Intrinsic::ucmp) {
				Value* A = CI->getArgOperand(0);
				Value* Bv = CI->getArgOperand(1);
				Type* AT = A->getType();
				Type* RT = CI->getType();
				if (!AT->isIntegerTy() || Bv->getType() != AT ||
					!RT->isIntegerTy()) continue;
				unsigned PW = AT->getIntegerBitWidth();
				unsigned RW = RT->getIntegerBitWidth();
				if (PW != 8 && PW != 16 && PW != 32 && PW != 64) continue;
				if (RW != 8 && RW != 16 && RW != 32 && RW != 64) continue;
				CmpInst::Predicate GT = (IID == Intrinsic::ucmp)
										 ? CmpInst::ICMP_UGT : CmpInst::ICMP_SGT;
				CmpInst::Predicate LT = (IID == Intrinsic::ucmp)
										 ? CmpInst::ICMP_ULT : CmpInst::ICMP_SLT;
				Value* G = B.CreateICmp(GT, A, Bv, "cmp.g");
				Value* L = B.CreateICmp(LT, A, Bv, "cmp.l");
				Value* G32 = B.CreateZExt(G, I32Ty, "cmp.gz");
				Value* L32 = B.CreateZExt(L, I32Ty, "cmp.lz");
				Value* R32 = B.CreateSub(G32, L32, "cmp.r");
				Value* R;
				if (RW == 32) R = R32;
				else if (RW == 64) R = B.CreateSExt(R32, I64Ty, "cmp.r64");
				else R = B.CreateTrunc(R32, RT, "cmp.rt");
				CI->replaceAllUsesWith(R);
				CI->eraseFromParent();
				continue;
			}

			// Anything else: leave in place, isize() will markUnsupported.
		}
	}

	//  Tier H: pointer compares -- the emitter's ICmp accepts i32/i64 operand
	//  banks only, but rustc compares pointers constantly (slice ends, null
	//  checks, iterator bounds: `icmp eq ptr %p, null`). Rewrite
	//  `icmp pred ptr a, b` into `ptrtoint a/b to i64` + `icmp pred i64` --
	//  both fully supported opcodes, semantics-identical for every predicate
	//  (pointer comparison is integer comparison in LLVM's model). Runs after
	//  the intrinsic tiers so the i1-flag combines of Tier G are untouched
	//  (they compare integers, never pointers).
	{
		SmallVector<ICmpInst*, 16> PCmps;
		for (BasicBlock& BB : F)
			for (Instruction& I : BB)
				if (auto* CI = dyn_cast<ICmpInst>(&I))
					if (CI->getOperand(0)->getType()->isPointerTy() &&
						CI->getOperand(1)->getType()->isPointerTy())
						PCmps.push_back(CI);

		for (ICmpInst* CI : PCmps) {
			// CastInst::Create, not IRBuilder::CreatePtrToInt: the builder's
			// ConstantFolder would fold `ptrtoint <constant ptr>` into a
			// ConstantExpr, and ConstantExpr operands are invisible to the
			// emitter's pass-1 slot assignment (vr64() would reject them).
			Value* A64 = CastInst::Create(Instruction::PtrToInt,
										  CI->getOperand(0), I64Ty, "pc.a", CI);
			Value* B64 = CastInst::Create(Instruction::PtrToInt,
										  CI->getOperand(1), I64Ty, "pc.b", CI);
			CmpInst* NI = ICmpInst::Create(Instruction::ICmp, CI->getPredicate(),
										   A64, B64, CI->getName(), CI);
			CI->replaceAllUsesWith(NI);
			CI->eraseFromParent();
		}
	}

	//  Tier I2: non-i32 switches -- the emitter encodes OP_SWITCH against the
	//  i32 vreg file only (`switch i64` in rustc's TwoWaySearcher/StrSearcher
	//  glue otherwise fails the whole function). Rewrite
	//      switch <iN> %c, label %def [ iN C0, %b0  iN C1, %b1 ... ]
	//  into an equality-compare chain: the switch block ends with
	//  (icmp eq %c, C0; br -> %b0 | %chk1), each fresh %chkN holds the next
	//  compare, and the last falls through to %def. A switch IS a chain of
	//  equality compares in LLVM's model, so this is semantics-identical for
	//  every case value (the compares ride the emitter's icmp accept set:
	//  i8/i16 narrow + i64). PHI-safety: demotion ran earlier in VMImpl::run,
	//  so no PHI has the switch block as an incoming edge any more -- the
	//  chain's retargeted predecessors cannot orphan a PHI incoming. Case
	//  counts above 32 and odd widths are left for the safe-skip.
	{
		SmallVector<SwitchInst*, 8> SWs;
		for (BasicBlock& BB : F)
			if (auto* SI = dyn_cast<SwitchInst>(BB.getTerminator()))
				SWs.push_back(SI);
		for (SwitchInst* SI : SWs) {
			Value* Cond = SI->getCondition();
			Type* CTy = Cond->getType();
			if (!CTy->isIntegerTy()) continue;
			unsigned W = CTy->getIntegerBitWidth();
			if (W != 8 && W != 16 && W != 64) continue;  // i32 rides OP_SWITCH
			SmallVector<std::pair<ConstantInt*, BasicBlock*>, 16> Cases;
			for (auto& C : SI->cases())
				Cases.push_back({ C.getCaseValue(), C.getCaseSuccessor() });
			if (Cases.empty() || Cases.size() > 32) continue;

			// C[i] holds case i's compare+branch; C[0] is the switch block.
			SmallVector<BasicBlock*, 32> C;
			C.push_back(SI->getParent());
			for (size_t i = 1; i < Cases.size(); ++i)
				C.push_back(BasicBlock::Create(Ctx, "vm.sw.chk", &F));

			for (size_t i = 0; i < Cases.size(); ++i) {
				// i==0: insert before the switch (the block's terminator);
				// i>0: fresh empty check block -- append at its end.
				IRBuilder<> B = (i == 0)
					? IRBuilder<>(static_cast<Instruction*>(SI))
					: IRBuilder<>(static_cast<BasicBlock*>(C[i]));
				Value* Eq = B.CreateICmp(CmpInst::ICMP_EQ, Cond,
										 Cases[i].first, "vm.sw.eq");
				BasicBlock* Fall = (i + 1 < Cases.size()) ? C[i + 1]
					   : SI->getDefaultDest();
				B.CreateCondBr(Eq, Cases[i].second, Fall);
			}
			SI->eraseFromParent();
		}
	}

	//  Tier F: intrinsic call wrappers -- LLVM forbids using an intrinsic as
	//  a VALUE, so a whitelisted intrinsic cannot be registered in the VM
	//  callee table directly (the verifier rejects "Invalid user of intrinsic
	//  instruction" on the [N x ptr] globals array). Rewrite each call site
	//  to a small module-cached wrapper function that forwards to the
	//  intrinsic; the wrapper is an ordinary internal Function the callee
	//  table can reference, and OP_CALL marshalling reaches it unchanged.
	//  Runs after Tiers A/B/E/E2/G so calls those tiers expanded or erased
	//  are already gone; what remains here is the set rustc emits constantly
	//  at -O0/-O3: ctpop/ctlz/cttz (count_ones & co.) and memcpy/memmove/
	//  memset with non-constant or >64-byte sizes (Tier B) or memmove's
	//  overlap-safety constraint.
	{
		auto FitsCallSig = [](FunctionType* FTy) {
			if (FTy->isVarArg()) return false;
			auto Ok = [](Type* T) {
				return T->isPointerTy() || T->isFloatTy() || T->isDoubleTy() ||
					   (T->isIntegerTy() && T->getIntegerBitWidth() <= 64);
			};
			// Void returns are the MEM* family (memcpy/memmove/memset) --
			// they marshal through OP_CALL_VOID exactly like any other void
			// callee. Everything else must be an Ok() scalar.
			if (!FTy->getReturnType()->isVoidTy() &&
				!Ok(FTy->getReturnType())) return false;
			for (Type* AT : FTy->params()) if (!Ok(AT)) return false;
			return true;
		};

		// immarg parameters (llvm.ctlz/cttz's isZero) must be compile-time
		// constants at every call of the intrinsic: a wrapper forwarding them
		// as runtime arguments would produce IR the verifier rejects ("immarg
		// operand has non-immediate parameter"). Collect the per-call-site
		// constants and encode them in the cached wrapper's name; call sites
		// with non-constant immarg operands are left for the safe-skip.
		SmallVector<std::pair<CallInst*, SmallVector<std::pair<unsigned, ConstantInt*>, 4>>, 16> Wrapped;
		for (BasicBlock& BB : F)
			for (Instruction& I : BB) {
				auto* CI = dyn_cast<CallInst>(&I);
				if (!CI) continue;
				auto* CF = CI->getCalledFunction();
				if (!CF || !CF->isIntrinsic()) continue;
				switch (CF->getIntrinsicID()) {
				case Intrinsic::ctpop:
				case Intrinsic::ctlz:
				case Intrinsic::cttz:
				case Intrinsic::memcpy:
				case Intrinsic::memmove:
				case Intrinsic::memset:
					break;
				default:
					continue;
				}
				if (CI->hasOperandBundles()) continue;  // bundles are not forwarded
				if (!FitsCallSig(CI->getFunctionType())) continue;
				SmallVector<std::pair<unsigned, ConstantInt*>, 4> ImmArgs;
				bool ImmOk = true;
				for (unsigned P = 0; P < CI->arg_size(); ++P) {
					if (!CF->hasParamAttribute(P, Attribute::ImmArg)) continue;
					auto* CC = dyn_cast<ConstantInt>(CI->getArgOperand(P));
					if (!CC) { ImmOk = false; break; }
					ImmArgs.push_back({ P, CC });
				}
				if (!ImmOk) continue;
				Wrapped.push_back({ CI, ImmArgs });
			}

		for (auto& [CI, ImmArgs] : Wrapped) {
			Module& Mod = *F.getParent();
			std::string WName =
				"__obf_vm_wrap_" + CI->getCalledFunction()->getName().str();
			for (auto& [P, CC] : ImmArgs)
				WName += "_p" + Twine(P).str() + "=" + Twine(CC->getZExtValue()).str();
			Function* W = nullptr;
			if (auto* Ex = Mod.getNamedValue(WName))
				if (auto* EF = dyn_cast<Function>(Ex))
					if (EF->getFunctionType() == CI->getFunctionType() &&
						!EF->isDeclaration())
						W = EF;
			if (!W) {
				W = Function::Create(CI->getFunctionType(),
									GlobalValue::InternalLinkage, WName, &Mod);
				llvm::obf::markObfGenerated(*W);
				BasicBlock* WBB = BasicBlock::Create(Ctx, "entry", W);
				IRBuilder<> B(WBB);
				SmallVector<Value*> Args;
				for (Argument& A : W->args()) Args.push_back(&A);
				// immarg positions carry the recorded constant, not the
				// wrapper's runtime argument.
				for (auto& [P, CC] : ImmArgs)
					if (P < Args.size()) Args[P] = CC;
				Value* R = B.CreateCall(CI->getCalledFunction(), Args);
				if (W->getReturnType()->isVoidTy()) B.CreateRetVoid();
				else B.CreateRet(R);
			}
			CI->setCalledOperand(W);
		}
	}

	// Phase 1: aggregate scalarisation -- runs after the intrinsic tiers
	// (Tier G consumes the extractvalue projections of with.overflow calls
	// before they can become trampoline subjects; Tier F rewrites memory
	// intrinsics to wrapper calls) and before emission. Failure here is a
	// graceful safe-skip: VMPass::run records FailReason and leaves the
	// function native.
	// ABI-attribute calls first: the engine cannot marshal sret/byval/...
	// parameters, so those call sites are forwarded through trampolines before
	// anything inspects them (an sret call has no aggregate SSA value, so
	// normalizeAggregates would never see it).
	//
	// This runs REGARDLESS of Cfg.aggregates: it is an ABI correctness fix, not
	// part of aggregate scalarisation. A function with no aggregate SSA value at
	// all (it calls an sret-form helper and reads the result through scalar
	// loads) still miscompiles without it -- measured: a 24-byte struct return
	// produced 20327069600 instead of 20. Turning aggregates off below must not
	// reintroduce that.
	if (!trampolineCCAttrCalls())
		return false;

	// Variadic-call forwarding: same class of ABI correctness fix, same
	// independence from Cfg.aggregates -- the engine's uniform all-fixed
	// marshalling cannot reproduce targets whose va_arg convention makes the
	// caller spill vararg-typed arguments (measured: AArch64-Darwin). Each
	// direct variadic call site is rewritten to a module-cached
	// @__obf_vm_vtramp_<callee> trampoline whose body calls the callee with
	// its declared variadic type, so the backend applies the target
	// convention itself. See VMPass_AggNorm.cpp for the full mechanism.
	if (!trampolineVarargCalls())
		return false;

	// Phase 1 aggregate scalarisation, behind Cfg.aggregates. Off = the
	// pre-Phase-1 contract: aggregate SSA values are simply left in place for
	// the emitter to reject (insertvalue/extractvalue/aggregate-return all hit
	// its markUnsupported fallthrough), so the function safe-skips and stays
	// native with a recorded reason. See the knob's comment in
	// ObfuscationConfig.h for the measured hashbrown defect that makes it a
	// safety valve rather than a preference.
	if (Cfg.aggregates) {
		E.AggReprsPtr = &AggReprs;
		if (!normalizeAggregates()) {
			// A mid-normalisation bail can leave swapped aggregate returns in
			// the body; the safe-skip must run them natively and faithfully.
			rollbackAggRets();
			fillAggArgReprsNatively();
			return false;
		}
	}

	// Narrow signed compares (icmp slt/sle/sgt/sge on i8/i16): narrow values
	// live in canonical zero-extended i32 slots (0-255 / 0-65535 -- every
	// producer zexts/masks), so a raw i32-width signed compare would treat
	// them as unsigned: exact only on non-negative values (the OP_ICMP
	// comment's caveat), and WRONG as soon as the high bit is set -- e.g.
	// `q < 0` on an i16 product that wrapped negative. Sign-extend both
	// operands to i32 first (OP_CAST CK_SEXT8/16 sign-extend the canonical
	// slot's low bits, so the i32 compare then sees true two's-complement
	// order). Unsigned and equality narrow compares are exact as-is and left
	// alone; vector compares go through the aggregate machinery, not here.
	// The inserted sexts are correct natively too, so a later safe-skip is
	// unaffected.
	for (BasicBlock& BB : F)
		for (Instruction& I : BB) {
			auto* CI = dyn_cast<ICmpInst>(&I);
			if (!CI) continue;
			switch (CI->getPredicate()) {
			case CmpInst::ICMP_SLT: case CmpInst::ICMP_SLE:
			case CmpInst::ICMP_SGT: case CmpInst::ICMP_SGE:
				break;
			default: continue;
			}
			if (CI->getNumOperands() != 2) continue;
			Type* OTy = CI->getOperand(0)->getType();
			if (!OTy->isIntegerTy()) continue;
			unsigned W = OTy->getIntegerBitWidth();
			if (W != 8 && W != 16) continue;
			IRBuilder<> B(CI);
			Value* SA = B.CreateSExt(CI->getOperand(0), I32Ty, "nsc.sext");
			Value* SB = B.CreateSExt(CI->getOperand(1), I32Ty, "nsc.sext");
			CI->setOperand(0, SA);
			CI->setOperand(1, SB);
		}

	// Widen f32 allocas to f64 so OP_LOAD_F / OP_STORE_F (which always
	// operate on 8 bytes) never read/write past the end of a 4-byte slot.
	// At -O0 each float local is an alloca used only by load/store float;
	// widening is semantics-preserving: fpext on stores, fptrunc on loads.
	{
		SmallVector<AllocaInst*, 16> FloatAllocas;
		for (BasicBlock& BB : F)
			for (Instruction& I : BB)
				if (auto* AI = dyn_cast<AllocaInst>(&I))
					if (AI->getAllocatedType()->isFloatTy())
						FloatAllocas.push_back(AI);

		for (AllocaInst* AI : FloatAllocas) {
			IRBuilder<> AB(AI);
			auto* NewAI = AB.CreateAlloca(DoubleTy, nullptr, AI->getName() + ".f2d");
			NewAI->setAlignment(Align(8));

			SmallVector<Instruction*, 16> ToErase;
			SmallVector<std::pair<Use*, Value*>, 16> ToReplace;

			for (Use& U : AI->uses()) {
				auto* User = cast<Instruction>(U.getUser());
				if (auto* SI = dyn_cast<StoreInst>(User)) {
					IRBuilder<> B(SI);
					B.CreateStore(B.CreateFPExt(SI->getValueOperand(), DoubleTy, "f2d.ext"), NewAI);
					ToErase.push_back(SI);
				}
				else if (auto* LI = dyn_cast<LoadInst>(User)) {
					IRBuilder<> B(LI);
					Value* Dbl = B.CreateLoad(DoubleTy, NewAI, "f2d.ld");
					Value* Trn = B.CreateFPTrunc(Dbl, Type::getFloatTy(Ctx), "f2d.trn");
					LI->replaceAllUsesWith(Trn);
					ToErase.push_back(LI);
				}
				else {
					ToReplace.push_back({ &U, NewAI });
				}
			}
			for (Instruction* I : ToErase)  I->eraseFromParent();
			for (auto& [U, V] : ToReplace)  U->set(V);
			AI->eraseFromParent();
		}
	}



	// Compile function body to bytecode
	E.setOpcodeMap(&OpMap);
	E.setTargetBlind(SaltConst, BlindTargets);
	E.setConstInStream(ConstInStream);
	E.setKeyedDispatch(SaltConst, KeyedDispatch);
	E.setSuperOps(SuperOps);
	E.setISAEnc(&IsaEnc);
	if (!E.run(F, CTSalt, M.getDataLayout())) {
		FailReason = E.getFailReason().str();
		if (FailReason.empty()) FailReason = "bytecode emission failed";
		// Emission failed AFTER normalisation: undo the aggregate-return
		// swaps so the safe-skipped native body returns real values, not
		// undef (§8.5(4) defect mechanism -- un-rolled-back `ret undef` is
		// what panicked hashbrown's growth computation).
		rollbackAggRets();
		fillAggArgReprsNatively();
		return false;
	}

	// Aggregate return: the emitter recorded the representation's preg slot
	// (OP_RET_VOID + wrapper load-back). Per-function engine mode bakes
	// OP_RET_VOID against the original function's return type (non-void ->
	// unreachable terminator), so those functions skip gracefully.
	if (E.AggRetPreg >= 0) {
		if (Cfg.perFnEngine) {
			FailReason = "aggregate return unsupported in per-function engine mode";
			rollbackAggRets();
			fillAggArgReprsNatively();
			return false;
		}
		AggRetPregSlot = E.AggRetPreg;
	}

	if (ObfVerify) {
		std::string VErr;
		uint32_t BadIP = 0;
		if (!verifyBytecode(E, CTSalt, OpMap, VErr, BadIP, SaltConst, BlindTargets, KeyedDispatch)) {
			FailReason = ("bytecode verify failed at ip " + std::to_string(BadIP) + ": " + VErr);
			rollbackAggRets();
			fillAggArgReprsNatively();
			return false;
		}
	}

	// FTy-registry cap guard (VM_RUST_PLAN.md §8.5 latent finding): the shared
	// registry is indexed with u16 (GVFTyIndices [C x i16], FTyToIdx
	// uint16_t). A module that would push one engine's registry past 65536
	// distinct call signatures wraps the index silently and mis-marshalls
	// every call whose signature lands past the wrap -- the same failure
	// class as §8.5(3)'s dropped attributes. Project the post-insertion size
	// here, BEFORE stripBody: an overflowing function safe-skips with a
	// recorded reason, leaving the registry (and every function sharing it)
	// untouched. FunctionType* is context-uniqued, so a seen-set dedups the
	// per-function tab exactly the way try_emplace will at registration.
	{
		auto* SS = VMEngine::getSharedState(M, EngineId);
		if (!E.CalleeFTyTab.empty()) {
			DenseSet<FunctionType*> NewFTys;
			for (FunctionType* FTy : E.CalleeFTyTab)
				if (!SS->FTyToIdx.count(FTy)) NewFTys.insert(FTy);
			uint64_t Projected = (uint64_t)SS->SharedFTys.size() + NewFTys.size();
			if (Projected > 65536) {
				FailReason = "call-signature registry overflow (>65536 distinct FTys per engine)";
				rollbackAggRets();
				fillAggArgReprsNatively();
				return false;
			}
		}
	}

	// Compute power-of-2 padded register file sizes
	NVRAlloc = nextPow2(E.NVR);
	NVR64Alloc = nextPow2(E.NVR64);
	NPRAlloc = nextPow2(E.NPR);
	NFRAlloc = nextPow2(E.NFR);


	// generate per-slot XOR keys for register encryption ————
	// Keys are compile-time constants derived from a forked RNG with a
	// distinct label ("vm.regkeys") so they do not perturb any existing
	// RNG sequence.  One key per allocated slot (power-of-2 padded).
	if (RegEncrypt) {
		auto KeyRng = R.fork("vm.regkeys");
		RegKeys.resize(NVRAlloc);
		for (auto& K : RegKeys)   K = (uint32_t)KeyRng.u32();
		Reg64Keys.resize(NVR64Alloc);
		for (auto& K : Reg64Keys) K = KeyRng.u64();
		FRegKeys.resize(NFRAlloc);
		for (auto& K : FRegKeys)  K = KeyRng.u64();

		LLVM_DEBUG(dbgs() << "[vm] generated register keys for '"
			<< F.getName() << "' [vreg=" << NVRAlloc
			<< " vreg64=" << NVR64Alloc
			<< " freg=" << NFRAlloc << "]\n");
	}


	// Generate per-function engine-pointer XOR mask 
	// Uses a forked RNG so it does not perturb any existing sequence.
	{
		auto EngRng = R.fork("vm.engine.mask");
		EngineMask = ((uint64_t)EngRng.u32() << 32) | EngRng.u32();
		// Ensure mask is non-zero to avoid storing the raw pointer.
		if (EngineMask == 0) EngineMask = 0xDEADBEEFCAFEBABEULL;
	}

	// generate anti-debug poison key + init TargetInfo 
	{
		auto ADRng = R.fork("vm.antidebug");
		ADPoisonKey = ADRng.u32();
		if (ADPoisonKey == 0) ADPoisonKey = 0xDEAD07u;
	}
	TI = obf::TargetInfo::fromModule(M);

	// generate per-function callee XOR mask 
	{
		auto CMRng = R.fork("vm.callee.mask");
		CalleeMask = ((uint64_t)CMRng.u32() << 32) | CMRng.u32();
		if (CalleeMask == 0) CalleeMask = 0xCAFEBABE08080808ULL;
	}


	// Record return slot before stripping body
	computeReturnInfo();


	// Erase original body
	stripBody();

	// Emit globals
	buildBytecodeGlobal();
	buildCalleeGlobal();

	// Nested-VM: each eligible opcode's helper Function* must exist before
	// buildOpcodeHandlers (inside populateVMEngine, below) can emit a call to
	// it. See the sequencing note above virtualizeNestedHelpersOnce().
	if (NestedVM) {
		for (const auto& H : kNestedHelperOrder)
			if (opcodeNests(H.Op))
				getOrCreateNestedHelper(H.Op);
	}

	// Populate shared vm_engine (first function only)
	populateVMEngine();

	// Nested-VM: inner-virtualize the helper(s), once per module. Must run
	// AFTER populateVMEngine() above -- see sequencing note.
	if (NestedVM)
		virtualizeNestedHelpersOnce();

	// Extend CALL handler switches if this function introduced new FTys
	ensureCallFTyCases();

	// Build per-function handler table (uses shared OpcBB with per-function permutation)
	VMEngine::getSharedState(M, EngineId); // ensure shared state exists before table build
	SharedEngineMode = true;
	buildHandlerTable();
	SharedEngineMode = false;


	// Build thin wrapper that tail-calls vm_engine
	buildWrapper();

	// Split wrapper into phases + insert junk (hardened only)
	hardenWrapper();

	// switch-dispatch flattening of wrapper (hardened only)
	flattenWrapper();

	// MBA substitutions on wrapper arithmetic (hardened only)
	mbaHardenWrapper();

	// Encryption constructor (per-function, targets GVBytecodeRT)
	buildEncryptCtor();

	// .init_array anti-debug key-mask fold (bindAntiDebug only; must be
	// registered at a lower .init_array priority than buildEncryptCtor's
	// AES ctor above so it runs first at startup and corrupts the masked
	// key global before the AES ctor unmasks it)
	buildAntiDebugKeyBindCtor();

	// .init_array bytecode integrity hash (hardened + antiDebug)
	buildIntegrityHashCtor();

	// .init_array callee XOR masking (hardened only)
	buildCalleeXorCtor();

	++VMFunctions;
	return true;
}