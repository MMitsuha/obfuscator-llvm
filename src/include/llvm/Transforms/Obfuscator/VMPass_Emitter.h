#pragma once
// ============================================================================
// VMPass_Emitter.h — Code Virtualisation pass: BytecodeEmitter
//
// BytecodeEmitter is a two-pass IR → bytecode compiler:
//
//   Pass 1  (size)
//       Walk every instruction in RPO and record the byte-offset of each
//       basic block's first instruction.  Also assigns all register slots in
//       declaration order: function arguments first, then entry-block allocas
//       (demoted PHI nodes), then all remaining instruction results.
//
//   Pass 2  (emit)
//       Walk every instruction again and write the actual opcode bytes into
//       the BC vector.  Every register-index byte is XOR'd with the low byte
//       of SaltConst when obfRegIdx=1.
//
// After a successful run() the public output fields are consumed by VMImpl
// to build the interpreter IR.
//
// Step 01.1 additions:
//   - FR   DenseMap<Value*, uint8_t>  — f64 SSA value → freg slot
//   - ImmLoadsF SmallVector            — constant-FP pre-loads into fregs
//   - NFR  uint8_t                    — total freg slots used
//   - newFR / fr                      — slot allocation helpers (private)
//   - f64() bytecode primitive        — emits an 8-byte IEEE-754 double LE
// ============================================================================

#include "llvm/ADT/DenseMap.h"
#include "llvm/ADT/DenseSet.h"
#include "llvm/ADT/SmallVector.h"
#include "llvm/IR/Constants.h"
#include "llvm/IR/DerivedTypes.h"
#include "llvm/IR/Function.h"
#include "llvm/IR/Instructions.h"
#include "llvm/IR/Value.h"
#include "llvm/ADT/SmallSet.h"
#include "llvm/Support/Alignment.h"
#include "llvm/Support/raw_ostream.h"

#include "llvm/Transforms/Obfuscator/VMPass_ISA.h"

#include <cstring>

namespace llvm {

	class BasicBlock;
	class ConstantInt;
	class ConstantFP;
	class DataLayout;
	class Instruction;
	class Type;

	// Aggregate-or-fixed-vector type gate.
	//
	// LLVM 23's Type::isAggregateType() covers structs and arrays ONLY --
	// fixed vectors are aggregates for this pass's contract (docs/VM.md
	// "Aggregate support on Rust-fronted IR": "struct, array or
	// fixed-vector") but not for the API. Every root/binding/rejection gate
	// in the VM pipeline (AggNorm phase scans and pre-validation, the
	// emitter's argument and return-type dispatch) uses this predicate
	// instead of the raw API, so vector SSA values take the representation
	// path exactly like structs. Scalable vectors stay out: the leaf
	// machinery does not flatten them, so they fail clean with
	// "unsupported vector leaf type".
	inline bool isVecAggType(Type* T) {
		return T->isAggregateType() || isa<FixedVectorType>(T);
	}

	// ============================================================================
	// BytecodeEmitter
	// ============================================================================

	struct BytecodeEmitter {
		static constexpr uint8_t kInvalidSlot = 0xFF;

		// ── Output fields — read by VMImpl after a successful run() ─────────

		SmallVector<uint8_t, 1024>       BC;         // raw bytecode bytes
		DenseMap<BasicBlock*, uint32_t>  BlockIP;    // first IP of each block
		DenseMap<Value*, uint8_t>        VR;         // i32  SSA value  → vreg   slot
		DenseMap<Value*, uint8_t>        VR64;       // i64  SSA value  → vreg64 slot
		DenseMap<Value*, uint8_t>        PR;         // ptr  SSA value  → preg   slot
		DenseMap<Value*, uint8_t>        FR;         // f64  SSA value  → freg   slot [Step 01.1]
		SmallVector<Value*, 8>           CalleeTab;  // callee table (CALL* targets)
		// 6.2: parallel FunctionType table -- one entry per CalleeTab slot.
		SmallVector<FunctionType*, 8>    CalleeFTyTab;

		/// Metadata for an entry-block alloca created by PHI demotion.
		struct PhiAllocaDesc {
			uint8_t     Slot = 0;       // preg slot assigned to this alloca
			Type* AllocTy = nullptr;
			MaybeAlign  A;                // original alignment (if any)
			std::string Name;             // stable debug-friendly name
		};
		SmallVector<PhiAllocaDesc, 8>    PHIAllocas;  // demoted PHI allocas, in preg order

		// ── Phase 1: aggregate support ──────────────────────────────────────
		/// Aggregate-typed function parameter: Pass 1 assigns it a preg slot
		/// (like PHI allocas); buildVMEntry re-creates the alloca, stores the
		/// incoming argument into it, and points the preg slot at it. The body
		/// reaches fields through GEP+leaf load/store off that slot.
		struct AggArgDesc {
			AllocaInst* BodyAlloca = nullptr;  // the representation alloca (entry scan preg slot)
			Argument* Arg = nullptr;           // incoming aggregate parameter
			Type* AllocTy = nullptr;
			std::string Name;
		};
		SmallVector<AggArgDesc, 4> AggArgAllocas;

		// Set by VMImpl before run(): the normaliser's aggregate-repr map.
		// The Ret path consults it to encode `ret <aggregate>` as OP_RET_VOID
		// plus the representation's preg slot (recorded in AggRetPreg).
		DenseMap<Value*, Value*>* AggReprsPtr = nullptr;
		int AggRetPreg = -1;   // preg slot of the aggregate return representation

		// Pre-load lists built during slot assignment; consumed by VMImpl::buildVMEntry.
		SmallVector<std::pair<uint8_t, ConstantInt*>, 16>  ImmLoads;    // vreg   slot, ConstantInt (<=32-bit)
		SmallVector<std::pair<uint8_t, ConstantInt*>, 16>  ImmLoads64;  // vreg64 slot, ConstantInt (i64)
		SmallVector<std::pair<uint8_t, Value*>, 16> PtrLoads;    // preg   slot, global/null ptr
		SmallVector<std::pair<uint8_t, ConstantFP*>, 8>  ImmLoadsF;   // freg   slot, ConstantFP (f64/f32) [Step 01.1]

		uint8_t NVR = 0;  // total vreg   slots used
		uint8_t NVR64 = 0;  // total vreg64 slots used
		uint8_t NPR = 0;  // total preg   slots used
		uint8_t NFR = 0;  // total freg   slots used [Step 01.1]

		// ── F11: liveness-based slot recycling (overflow-only) ──────────────
		//
		// The four register-file banks historically hard-capped at 250 slots
		// (u8 operand space) and safe-skipped any function whose TOTAL value
		// count exceeded the cap per bank -- a 300-instruction straight-line
		// function was rejected even though only a couple of values are ever
		// simultaneously live. What matters is liveness, so computeLiveMasks()
		// runs before pre-assignment and classifies every recyclable pool
		// value:
		//
		//   - CROSS-BLOCK values (live set spans >1 block) get a block mask
		//     from a KILL-corrected liveness fixpoint. A slot may host them
		//     only when the mask is disjoint from the union of all cross-block
		//     hosts ever placed in it, and no block-local host in the slot
		//     sits in one of the mask's blocks (the live-in backward closure
		//     makes "B not in mask" exactly "B never executes inside the
		//     value's live window").
		//   - BLOCK-LOCAL values (live set == their single defining block)
		//     get an in-block instruction-interval envelope: a slot may host
		//     them in the same block only in non-overlapping def/last-read
		//     order (operands read before results write within one
		//     instruction, so lastRead(prev) == def(next) is safe), and in
		//     ANY order across different blocks (two block-local values in
		//     different blocks never interleave: each completes its whole
		//     live window inside its own block visit).
		//
		// Recycling triggers ONLY when a bank actually hits its cap, so
		// functions that fit today get byte-identical slot assignment (the
		// hardening layers -- reg-enc keys, rolling keys, index masks,
		// verifier -- observe no change at all).
		//
		// Exclusive values -- arguments, entry allocas (demoted PHIs,
		// aggregate representations), materialised constants (preloaded into
		// the register files at function entry) and aggregate-return
		// representations (read back by the wrapper AFTER the engine
		// returns, invisible to in-body liveness) -- are never in the pool
		// and fail at the cap exactly as before.
		//
		// Design reference: amice vm_virtualize's register-pressure model
		// (Apache-2.0); see docs/VM_RUST_PLAN.md F11/§1.6. True saturation
		// (>250 simultaneously live values in one bank) still safe-skips --
		// the cap remains the backstop.
		static constexpr unsigned kMaskWords = 8;               // 512 blocks
		static constexpr unsigned kMaxMaskBlocks = kMaskWords * 64;
		static constexpr unsigned kSlotCap = 250;
		struct LiveMask {
			uint64_t W[kMaskWords] = {};
			void setBit(unsigned B) { W[B >> 6] |= (uint64_t)1 << (B & 63); }
			bool hasBit(unsigned B) const {
				return (W[B >> 6] >> (B & 63)) & 1u;
			}
			bool intersects(const LiveMask& O) const {
				uint64_t acc = 0;
				for (unsigned i = 0; i < kMaskWords; ++i) acc |= W[i] & O.W[i];
				return acc != 0;
			}
			void unionWith(const LiveMask& O) {
				for (unsigned i = 0; i < kMaskWords; ++i) W[i] |= O.W[i];
			}
			// Single-bit test: returns the bit's index when exactly one bit
			// is set, kNoBlock otherwise (portable C++17 -- no CTZ intrinsic).
			static constexpr unsigned kNoBlock = 0xFFFFFFFFu;
			unsigned singleBit() const {
				unsigned Found = kNoBlock, Count = 0;
				for (unsigned i = 0; i < kMaskWords; ++i) {
					uint64_t x = W[i];
					unsigned b = i * 64;
					while (x) {
						if (!(x & 1u)) { ++b; x >>= 1; continue; }
						++Count;
						if (Count == 1) Found = b;
						else return kNoBlock;
						x >>= 1; ++b;
					}
				}
				return Count == 1 ? Found : kNoBlock;
			}
		};
		struct PoolInfo {
			LiveMask Mask;          // live blocks (cross-block: >1 bit)
			bool BlockLocal = false;
			bool ForceCross = false; // constants: entry-preload window, never
									 // block-local (no instruction def order)
			unsigned Block = 0;     // the single live block (BlockLocal only)
			unsigned DefIdx = 0;    // instruction index of the def in Block
			unsigned LastRead = 0;  // max instruction index reading V (BlockLocal)
		};
		struct SlotRecs {
			LiveMask Union[kSlotCap];                    // cross-block hosts
			DenseMap<unsigned, unsigned> Env[kSlotCap];  // block-local hosts: block -> lastRead
		};
		bool LiveRecycling = false;      // false => exact historical behavior
		unsigned NumLiveBlocks = 0;
		DenseMap<BasicBlock*, unsigned> LiveBlockIdx;
		LiveMask AllLiveMask;            // every block bit set (exclusive)
		DenseMap<Value*, unsigned> PoolValueIdx;    // pool value -> dense index
		SmallVector<PoolInfo, 64> PoolInfos;        // dense index -> info
		SlotRecs VRRecs, VR64Recs, PRRecs, FRRecs;

		// Bank ids for PoolInfo bookkeeping.
		static constexpr unsigned kBankVR = 0, kBankVR64 = 1, kBankPR = 2,
								 kBankFR = 3, kBankNone = 4;
		SmallVector<unsigned, 64> PoolBank;         // pool idx -> bank
		// Constants discovered by the operand scan, in scan order. When a
		// bank's total demand (args+allocas already placed + pool + consts)
		// exceeds the cap, that bank's constants are PRE-ASSIGNED before the
		// instruction-result pre-assignment (preAssignConstants): lazy
		// materialisation would otherwise arrive at an exhausted bank with
		// nowhere to go, and a constant's entry-preload window can overlap
		// every recycled slot. Functions that fit keep the historical lazy
		// order -- byte-identical.
		SmallVector<Value*, 16> ConstPool;
		bool ConstPreVR = false, ConstPreVR64 = false,
			 ConstPrePR = false, ConstPreFR = false;

		void initLiveBlocks(Function& F);
		void computeLiveMasks(Function& F);
		void preAssignConstants();
		const PoolInfo* poolInfo(Value* V) const {
			auto It = PoolValueIdx.find(V);
			if (It == PoolValueIdx.end()) return nullptr;  // dedicated/exclusive
			return &PoolInfos[It->second];
		}
		// F11: first compatible slot in the bank's records (and absorb the
		// candidate's host record into it), or -1 when recycling is off or
		// nothing is compatible.
		int findRecyclableSlot(const PoolInfo& PI, SlotRecs& R, unsigned N);


		// When an instruction cannot be virtualised Unsupported is set and run()
		// returns false.  FailReason describes the first problem found.
		bool         Unsupported = false;
		Instruction* FirstUnsupportedInst = nullptr;
		Value* FirstUnsupportedVal = nullptr;
		std::string  FirstUnsupportedWhy;
		std::string  FailReason;

		// ── Public interface ─────────────────────────────────────────────────

		StringRef getFailReason() const { return FailReason; }

		/// Set the per-function opcode permutation map before calling run().
		void setOpcodeMap(const VMOpcodeMap* M) { OpMap = M; }

		/// P3-B: configure branch-target blinding. saltFull is the full 32-bit
		/// per-function salt (SaltConst); on is the blindTargets knob.
		void setTargetBlind(uint32_t saltFull, bool on) { SaltFull = saltFull; BlindTargets = on; }

		/// Move int/i64/fp constant slot seeding into the encrypted bytecode
		/// stream (as an OP_LOADI*/OP_LOADI64/OP_LOADI_F prologue) instead of
		/// leaving it for the wrapper's plaintext preload stores.
		void setConstInStream(bool on) { ConstInStream = on; }

		/// keyedDispatch: XOR each written opcode byte with a per-IP compile-time
		/// key derived from saltFull (see opKeyByteCT); on is the knob.
		void setKeyedDispatch(uint32_t saltFull, bool on) { KeyedSalt = saltFull; KeyedDispatch = on; }

		/// superOps: fuse eligible i32 `mul`+`add` chains into a single
		/// OP_MULADD opcode instead of two OP_BINOP opcodes.
		void setSuperOps(bool on) { SuperOps = on; }

		/// randISA (P9-A): module-uniform permutation of semantic operand-field
		/// byte encodings. When null (or identity), subop bytes are written raw
		/// (byte-identical to pre-feature). The pointed-to map must be the same
		/// module-wide instance the shared handler switch-cases were built from.
		void setISAEnc(const ISAEnc* E) { IsaEnc = E; }

		/// Compile F into bytecode.  Salt is the CTSalt byte used to XOR register
		/// index bytes (0 when obfRegIdx is disabled).
		/// Returns false on failure; FailReason is populated.
		bool run(Function& F, uint8_t Salt, const DataLayout& DL);

	private:
		uint8_t            Salt = 0;
		const DataLayout* DL = nullptr;
		const VMOpcodeMap* OpMap = nullptr;
		uint32_t           SaltFull = 0;
		bool               BlindTargets = false;
		bool               ConstInStream = false;
		uint32_t           KeyedSalt = 0;
		bool               KeyedDispatch = false;
		bool               SuperOps = false;
		const ISAEnc* IsaEnc = nullptr;

		/// Apply the RandISA BinSubop permutation (identity when off/null).
		uint8_t encBinSubop(uint8_t Logical) const {
			return IsaEnc ? IsaEnc->encBinSubop(Logical) : Logical;
		}

		/// Apply the RandISA ICmp-predicate permutation (identity when off/null).
		uint8_t encIcmpPred(uint8_t Pred) const {
			return IsaEnc ? IsaEnc->encIcmpPred(Pred) : Pred;
		}

		/// Apply the RandISA CastKind permutation (identity when off/null).
		uint8_t encCastKind(uint8_t Kind) const {
			return IsaEnc ? IsaEnc->encCastKind(Kind) : Kind;
		}

		/// Apply the RandISA FBinSubop permutation to the op part (identity when
		/// off/null). Caller masks off / re-applies the bit-7 f32 flag.
		uint8_t encFBinSubop(uint8_t Op) const {
			return IsaEnc ? IsaEnc->encFBinSubop(Op) : Op;
		}

		/// Apply the RandISA FCmp-predicate permutation (identity when off/null).
		uint8_t encFcmpPred(uint8_t Pred) const {
			return IsaEnc ? IsaEnc->encFcmpPred(Pred) : Pred;
		}

		// superOps: `add` -> the `mul` fused into it. The fused OP_MULADD is
		// emitted where the ADD naturally sits in program order (not the
		// mul's position) -- SSA dominance already guarantees every operand
		// of the add (including the mul's own inputs) is available there, in
		// any block relationship between the two, with no extra checks
		// needed. Populated by scanSuperOps() before slot pre-assignment;
		// consumed by emit(Instruction*).
		DenseMap<Instruction*, Instruction*> FusedAddToMul;
		// superOps: `mul` instructions folded away -- they get no vreg slot
		// (pre-assignment loop) and emit no bytes (emit(Instruction*));
		// their result is computed inline by the fused OP_MULADD instead.
		DenseSet<Instruction*> SkippedMuls;

		// superOps: `add` -> the `shl` fused into it (OP_SHLADD). Same
		// position/dominance argument as FusedAddToMul.
		DenseMap<Instruction*, Instruction*> FusedAddToShl;
		// superOps: `shl` folded away -- no vreg slot, emits no bytes.
		DenseSet<Instruction*> SkippedShls;

		// superOps: `select` -> the `icmp` fused into it as its condition
		// (OP_CMPSEL). The icmp (and any dead extra users of it) is folded
		// away (no slot, no bytes).
		DenseMap<Instruction*, Instruction*> FusedSelToCmp;
		DenseSet<Instruction*> SkippedCmps;

		// superOps: `icmp eq|ne %m,0` -> the `and` fused into it (OP_ANDCMPZ).
		// The `and` is folded away (no slot, no bytes); OP_ANDCMPZ is emitted
		// at the compare's position and yields the compare's i32 0/1 result.
		DenseMap<Instruction*, Instruction*> FusedCmpToAnd;
		DenseSet<Instruction*> SkippedAnds;

		// superOps: identify fusion candidates in F -- `%m = mul i32 %a,%b`
		// with exactly one use, that use being a direct `%d = add i32 %m,%c`
		// (i32, any block). No availability check is needed for %c: since
		// emission happens at %d's own position, every operand %d has in the
		// original program (including %m's inputs %a/%b, which dominate %m
		// and therefore %d) is already resolvable there.
		void scanSuperOps(Function& F);
		// keyedDispatch: pre-splice IP of every opcode byte written by bop(), in
		// emission order. Consumed by the constInStream prologue-splice step in
		// run() to re-key body opcode bytes once their final (post-splice) IP is
		// known; unused (and left empty) otherwise.
		SmallVector<uint32_t, 64> KeyedOpIPs;

		// keyedDispatch: per-IP opcode-byte XOR key mix. Mirrors VMImpl::opKeyByteIR
		// op-for-op and is duplicated verbatim in verifyBytecode() (VMPass_Verifier.cpp)
		// so all three sites decode the same physical byte the same way.
		static uint8_t opKeyByteCT(uint32_t salt, uint32_t ip) {
			uint32_t k = (salt * (ip + 1u)) ^ (salt >> 8);
			return (uint8_t)(k & 0xFFu);
		}

		// P3-B: compile-time branch-target blinding key mix. Mirrors VMImpl::tgtKeyIR
		// op-for-op; distinct constants from ksByteCT (Layer-1 keystream) so the two
		// blinding layers don't share a constant.
		static uint32_t tgtKeyCT(uint32_t salt) {
			uint32_t k = salt ^ 0x2545F491u;
			k *= 0x9E3779B1u;
			k ^= k >> 16;
			return k;
		}

		// ── Idempotent slot allocation (safe to call in both passes) ─────────

		uint8_t newVR(Value* V) {
			auto It = VR.find(V);
			if (It != VR.end()) return It->second;
			const PoolInfo* PI = poolInfo(V);
			if (NVR >= kSlotCap) {
				// F11: bank exhausted -- recycle a compatible slot before
				// giving up (safe-skip backstop). Dedicated values (PI ==
				// nullptr) are never recycled.
				if (PI) {
					int S = findRecyclableSlot(*PI, VRRecs, NVR);
					if (S >= 0) { VR[V] = (uint8_t)S; return (uint8_t)S; }
				}
				Unsupported = true;
				if (FailReason.empty()) FailReason = "vreg file overflow (>250 slots)";
				return kInvalidSlot;
			}
			uint8_t S = NVR++;
			VR[V] = S;
			if (LiveRecycling) {
				if (!PI) VRRecs.Union[S] = AllLiveMask;         // dedicated
				else if (PI->BlockLocal)
					VRRecs.Env[S][PI->Block] = PI->LastRead;    // block-local host
				else VRRecs.Union[S].unionWith(PI->Mask);       // cross-block host
			}
			return S;
		}

		uint8_t newVR64(Value* V) {
			auto It = VR64.find(V);
			if (It != VR64.end()) return It->second;
			const PoolInfo* PI = poolInfo(V);
			if (NVR64 >= kSlotCap) {
				// F11: see newVR -- recycle before failing.
				if (PI) {
					int S = findRecyclableSlot(*PI, VR64Recs, NVR64);
					if (S >= 0) { VR64[V] = (uint8_t)S; return (uint8_t)S; }
				}
				Unsupported = true;
				if (FailReason.empty()) FailReason = "vreg64 file overflow (>250 slots)";
				return kInvalidSlot;
			}
			uint8_t S = NVR64++;
			VR64[V] = S;
			if (LiveRecycling) {
				if (!PI) VR64Recs.Union[S] = AllLiveMask;
				else if (PI->BlockLocal)
					VR64Recs.Env[S][PI->Block] = PI->LastRead;
				else VR64Recs.Union[S].unionWith(PI->Mask);
			}
			return S;
		}


		uint8_t newPR(Value* V) {
			auto It = PR.find(V);
			if (It != PR.end()) return It->second;
			const PoolInfo* PI = poolInfo(V);
			if (NPR >= kSlotCap) {
				// F11: see newVR -- recycle before failing.
				if (PI) {
					int S = findRecyclableSlot(*PI, PRRecs, NPR);
					if (S >= 0) { PR[V] = (uint8_t)S; return (uint8_t)S; }
				}
				Unsupported = true;
				if (FailReason.empty()) FailReason = "preg file overflow (>250 slots)";
				return kInvalidSlot;
			}
			uint8_t S = NPR++;
			PR[V] = S;
			if (LiveRecycling) {
				if (!PI) PRRecs.Union[S] = AllLiveMask;
				else if (PI->BlockLocal)
					PRRecs.Env[S][PI->Block] = PI->LastRead;
				else PRRecs.Union[S].unionWith(PI->Mask);
			}
			return S;
		}

		// ── Float register slot allocation ───────────────────────
		//
		// The freg file holds f64 (double) values.  f32 values from the LLVM IR
		// are widened to f64 on slot assignment and narrowed to f32 on STORE_F /
		// RET_F by the handler, transparently to the bytecode encoding.

		uint8_t newFR(Value* V) {
			auto It = FR.find(V);
			if (It != FR.end()) return It->second;
			const PoolInfo* PI = poolInfo(V);
			if (NFR >= kSlotCap) {
				// F11: see newVR -- recycle before failing.
				if (PI) {
					int S = findRecyclableSlot(*PI, FRRecs, NFR);
					if (S >= 0) { FR[V] = (uint8_t)S; return (uint8_t)S; }
				}
				Unsupported = true;
				if (FailReason.empty()) FailReason = "freg file overflow (>250 slots)";
				return kInvalidSlot;
			}
			uint8_t S = NFR++;
			FR[V] = S;
			if (LiveRecycling) {
				if (!PI) FRRecs.Union[S] = AllLiveMask;
				else if (PI->BlockLocal)
					FRRecs.Env[S][PI->Block] = PI->LastRead;
				else FRRecs.Union[S].unionWith(PI->Mask);
			}
			return S;
		}

		uint8_t xorSalt(uint8_t S) const { return S ^ Salt; }

		void setFail(StringRef R) { if (FailReason.empty()) FailReason = R.str(); }

		std::string describeUnsupported() const {
			std::string S;
			raw_string_ostream OS(S);
			if (!FirstUnsupportedWhy.empty())
				OS << FirstUnsupportedWhy << ": ";
			if (FirstUnsupportedInst)
				FirstUnsupportedInst->print(OS);
			else if (FirstUnsupportedVal)
				FirstUnsupportedVal->print(OS);
			else
				OS << "<unknown>";
			OS.flush();
			for (char& C : S) if (C == '\n' || C == '\r') C = ' ';
			return S;
		}

		void markUnsupported(Instruction* I, StringRef Why = "unsupported instruction") {
			Unsupported = true;
			if (!FirstUnsupportedInst && !FirstUnsupportedVal) {
				FirstUnsupportedInst = I;
				FirstUnsupportedWhy = Why.str();
			}
		}

		void markUnsupportedValue(Value* V, StringRef Why = "unsupported value") {
			Unsupported = true;
			if (!FirstUnsupportedInst && !FirstUnsupportedVal) {
				FirstUnsupportedVal = V;
				FirstUnsupportedWhy = Why.str();
			}
		}

		// ── Slot resolution with constant materialisation ────────────────────

		// resolve vreg slot, materialising ConstantInt on first use.
		// UndefValue concretises to zero: dead-path PHI incoming values
		// (rustc -O3 `phi i64 [undef, %start]`) survive demotion as
		// `store i64 undef`, and undef is neither a ConstantInt (materialised
		// below) nor an instruction result (pass-1 slot-assigned), so without
		// this the accessor asserts. Any concretisation is legal for undef;
		// zero keeps the bytecode deterministic. ConstantExpr operands are
		// likewise invisible to slot assignment -- fail gracefully instead.
		uint8_t vr(Value* V) {
			if (isa<UndefValue>(V))
				V = ConstantInt::get(V->getType(), 0);
			if (auto* CI = dyn_cast<ConstantInt>(V)) {
				if (CI->getType()->getIntegerBitWidth() > 32) { markUnsupportedValue(V); return 0; }
				auto It = VR.find(V);
				if (It != VR.end()) return It->second;
				uint8_t S = newVR(V);
				ImmLoads.push_back({ S, CI });
				return S;
			}
			if (isa<ConstantExpr>(V)) {
				markUnsupportedValue(V, "constant-expression operand");
				return 0;
			}
			auto It = VR.find(V);
			assert(It != VR.end() && "vr(): untracked value");
			return It->second;
		}

		uint8_t vr64(Value* V) {
			// UndefValue → zero, ConstantExpr → graceful fail (see vr()).
			if (isa<UndefValue>(V))
				V = ConstantInt::get(Type::getInt64Ty(V->getContext()), 0);
			if (auto* CI = dyn_cast<ConstantInt>(V)) {
				if (!CI->getType()->isIntegerTy(64)) { markUnsupportedValue(V); return 0; }
				auto It = VR64.find(V);
				if (It != VR64.end()) return It->second;
				uint8_t S = newVR64(V);
				ImmLoads64.push_back({ S, CI });
				return S;
			}
			if (isa<ConstantExpr>(V)) {
				markUnsupportedValue(V, "constant-expression operand");
				return 0;
			}
			auto It = VR64.find(V);
			assert(It != VR64.end() && "vr64(): untracked value");
			return It->second;
		}

		// resolve preg slot, materialising ptr constant on first use
		uint8_t pr(Value* V) {
			auto It = PR.find(V);
			if (It != PR.end()) return It->second;
			// UndefValue pointers concretise to null (see vr()).
			if (isa<UndefValue>(V))
				V = Constant::getNullValue(V->getType());
			assert(isa<Constant>(V) && "pr(): untracked non-const ptr");
			uint8_t S = newPR(V);
			PtrLoads.push_back({ S, V });
			return S;
		}

		// ── [Step 01.1] Float constant materialisation ───────────────────────
		//
		// resolve freg slot, materialising ConstantFP on first use.
		// Both f32 and f64 ConstantFP values are accepted — the handler widens
		// f32 to f64 when loading the slot via OP_LOADI_F (ImmLoadsF path).

		uint8_t fr(Value* V) {
			// UndefValue floats concretise to +0.0 (see vr()).
			if (isa<UndefValue>(V))
				V = ConstantFP::get(V->getType(), 0.0);
			if (auto* CFP = dyn_cast<ConstantFP>(V)) {
				Type* Ty = CFP->getType();
				if (!Ty->isFloatTy() && !Ty->isDoubleTy()) {
					markUnsupportedValue(V, "unsupported FP constant type (not f32/f64)");
					return 0;
				}
				auto It = FR.find(V);
				if (It != FR.end()) return It->second;
				uint8_t S = newFR(V);
				ImmLoadsF.push_back({ S, CFP });
				return S;
			}
			auto It = FR.find(V);
			assert(It != FR.end() && "fr(): untracked float value");
			return It->second;
		}

		uint8_t callee(Value* C) {
			for (unsigned I = 0; I < CalleeTab.size(); ++I) if (CalleeTab[I] == C) return (uint8_t)I;
			assert(CalleeTab.size() < 252); CalleeTab.push_back(C);
			return (uint8_t)(CalleeTab.size() - 1);
		}

		// 6.2: callee registration with its FunctionType.
		uint8_t callee(Value* C, FunctionType* FTy) {
			// Vararg callees are never deduplicated: each call site has a
			// unique concrete FTy (arg count may differ between call sites).
			if (!FTy->isVarArg())
				for (unsigned I = 0; I < CalleeTab.size(); ++I) if (CalleeTab[I] == C) return (uint8_t)I;
			assert(CalleeTab.size() < 252); CalleeTab.push_back(C); CalleeFTyTab.push_back(FTy);
			return (uint8_t)(CalleeTab.size() - 1);
		}

		// ── Bytecode emission primitives ──────────────────────────────────────

		uint8_t encOp(VMOp Op) const { return OpMap ? OpMap->encode(Op) : (uint8_t)Op; }
		void bop(VMOp Op) {
			uint8_t v = encOp(Op);
			// keyedDispatch: K(IP) is baked in using ip() as it stands right now.
			// When constInStream later splices a prologue in front of the
			// already-emitted body, every body opcode byte's final position moves
			// by PrologueLen -- the baked-in mask no longer matches. Record this
			// byte's pre-splice IP so run()'s constInStream block can re-key it
			// once the real final position is known (see the KeyedOpIPs walk
			// there). Prologue opcodes are written after the splice point is
			// decided, so their ip() is already final and never need correcting.
			if (KeyedDispatch) {
				uint32_t IP = ip();
				v ^= opKeyByteCT(KeyedSalt, IP);
				KeyedOpIPs.push_back(IP);
			}
			b8(v);
		}

		void     b8(uint8_t v) { BC.push_back(v); }
		void     u16(uint16_t v) { b8(v & 0xFF); b8(v >> 8); }
		void     u32(uint32_t v) { b8(v); b8(v >> 8); b8(v >> 16); b8(v >> 24); }
		void     u64(uint64_t v) { u32((uint32_t)v); u32((uint32_t)(v >> 32)); }
		uint32_t ip() const { return (uint32_t)BC.size(); }

		/// [Step 01.1] Emit an f64 value as 8 bytes, little-endian IEEE-754.
		/// Used by OP_LOADI_F during pass 2 (emit).
		void f64(double V) {
			uint64_t Bits;
			static_assert(sizeof(Bits) == sizeof(V), "f64 size mismatch");
			std::memcpy(&Bits, &V, 8);
			b8((uint8_t)(Bits));
			b8((uint8_t)(Bits >> 8));
			b8((uint8_t)(Bits >> 16));
			b8((uint8_t)(Bits >> 24));
			b8((uint8_t)(Bits >> 32));
			b8((uint8_t)(Bits >> 40));
			b8((uint8_t)(Bits >> 48));
			b8((uint8_t)(Bits >> 56));
		}

		void emit(BasicBlock* BB);
		void emit(Instruction* I);

		// ── Pass 1: sizing (kept for reference; unused by run() after Phase 2) ────────────────
		uint32_t isize(Instruction* I);
		uint32_t bsize(BasicBlock* BB);

	private:
		// ── Forward-branch fixup table ────────────────────────────────────────────────────────
		// fixup_u32() emits a 4-byte placeholder (0x00000000) and records its
		// offset so the patch loop in run() can fill in the resolved BlockIP.
		struct Fixup { uint32_t Offset; BasicBlock* Target; };
		SmallVector<Fixup, 32> Fixups;

		void fixup_u32(BasicBlock* BB) {
			Fixups.push_back({ ip(), BB });
			u32(0);  // placeholder — overwritten by run() patch loop
		}
	};

} // namespace llvm