//===- Flattening.cpp - Flattening Obfuscation pass------------------------===//
//
//                     The LLVM Compiler Infrastructure
//
// This file is distributed under the University of Illinois Open Source
// License. See LICENSE.TXT for details.
//
//===----------------------------------------------------------------------===//
//
// This file implements the flattening pass
//
//===----------------------------------------------------------------------===//

#include "Flattening.h"
#include "utils/Utils.h"
#include "llvm/Analysis/AssumptionCache.h"
#include "llvm/Analysis/LazyValueInfo.h"
#include "llvm/IR/IRBuilder.h"
#include "llvm/IR/PassManager.h"
#include "llvm/Passes/PassBuilder.h"
#include "llvm/Transforms/Scalar.h"
#include "llvm/Transforms/Utils.h"
#include "llvm/Transforms/Utils/LowerSwitch.h"

#if __has_include("llvm/Plugins/PassPlugin.h")
#include "llvm/Plugins/PassPlugin.h"
#else
#include "llvm/Passes/PassPlugin.h"
#endif

#include "utils/CryptoUtils.h"

#include <algorithm>

#define DEBUG_TYPE "flattening"

using namespace llvm;

// Stats
STATISTIC(Flattened, "Functions flattened");

namespace llvm {

bool Flattening::flatten(Function *f) {
  std::vector<BasicBlock *> origBB;
  BasicBlock *loopEntry;
  BasicBlock *loopEnd;
  LoadInst *load;
  SwitchInst *switchI;
  AllocaInst *switchVar;
  // SCRAMBLER
  char scrambling_key[16];
  llvm::cryptoutils->get_bytes(scrambling_key, 16);
  // END OF SCRAMBLER

  Type *I32Ty = Type::getInt32Ty(f->getContext());

  // Save all original BB.
  //
  // Validate every terminator up front, before anything is rewritten: the
  // flattening loop below can only deal with branches (0/1/2 successors),
  // returns and unreachables. Bailing out half way through would leave the
  // function partially flattened, which is worse than not flattening it.
  for (Function::iterator i = f->begin(); i != f->end(); ++i) {
    BasicBlock *tmp = &*i;
    if (tmp->isEHPad() || tmp->isLandingPad()) {
      return false;
    }
    origBB.push_back(tmp);

    Instruction *Term = tmp->getTerminator();
    // BranchInst itself is deprecated in favour of UncondBrInst/CondBrInst.
    if (Term == nullptr || isa<InvokeInst>(Term) ||
        !(isa<UncondBrInst>(Term) || isa<CondBrInst>(Term) ||
          isa<ReturnInst>(Term) || isa<UnreachableInst>(Term))) {
      return false;
    }
  }

  // Nothing to flatten
  if (origBB.size() <= 1) {
    return false;
  }
  // Remove first BB
  origBB.erase(origBB.begin());

  // Get a pointer on the first BB
  Function::iterator tmp = f->begin(); //++tmp;
  BasicBlock *insert = &*tmp;

  // If main begin with an if
  CondBrInst *br = nullptr;
  if (auto *CondBr = dyn_cast<CondBrInst>(insert->getTerminator())) {
    br = CondBr;
  }

  if (br != nullptr) {
    BasicBlock::iterator i = insert->end();
    --i;

    if (insert->size() > 1) {
      --i;
    }

    BasicBlock *tmpBB = insert->splitBasicBlock(i, "first");
    origBB.insert(origBB.begin(), tmpBB);
  } else {
    /* The entry block falls through to exactly one successor, and that block
     * -- not whichever one happens to sit first in the function's block list
     * -- is where the flattened dispatch has to start, because it is the one
     * that receives scramble32(0), the value stored into switchVar up front.
     *
     * Optimizers are free to reorder basic blocks: LoopRotate/SimplifyCFG
     * routinely leave a function's exit block *before* its loop header. Relying
     * on block order therefore made the pass start the flattened loop in the
     * wrong block and read an uninitialised accumulator.
     */
    Instruction *EntryTerm = insert->getTerminator();
    if (EntryTerm != nullptr && EntryTerm->getNumSuccessors() == 1) {
      BasicBlock *Succ = EntryTerm->getSuccessor(0);
      auto It = std::find(origBB.begin(), origBB.end(), Succ);
      if (It != origBB.end()) {
        origBB.insert(origBB.begin(), *It);
        origBB.erase(It + 1);
      }
    }
  }

  // Remove jump
  insert->getTerminator()->eraseFromParent();

  // Create switch variable and set as it
  IRBuilder<> HeadBuilder(insert);
  switchVar = HeadBuilder.CreateAlloca(I32Ty, nullptr, "switchVar");
  HeadBuilder.CreateStore(
      ConstantInt::get(I32Ty,
                       llvm::cryptoutils->scramble32(0, scrambling_key)),
      switchVar);
  // Create main loop
  loopEntry = BasicBlock::Create(f->getContext(), "loopEntry", f, insert);
  loopEnd = BasicBlock::Create(f->getContext(), "loopEnd", f, insert);

  IRBuilder<> LoopEntryBuilder(loopEntry);
  load = LoopEntryBuilder.CreateLoad(I32Ty, switchVar, "switchVar");

  // Move first BB on top
  insert->moveBefore(loopEntry);
  IRBuilder<> EntryBuilder(insert);
  EntryBuilder.CreateBr(loopEntry);

  // loopEnd jump to loopEntry
  IRBuilder<> LoopEndBuilder(loopEnd);
  LoopEndBuilder.CreateBr(loopEntry);

  // The switch's default destination falls back into the loop tail. NOTE: this
  // needs its own builder -- BranchInst::Create/IRBuilder::CreateBr take the
  // *destination* first and the insertion point second, so reusing
  // LoopEndBuilder here would append a second terminator to loopEnd and leave
  // switchDefault empty.
  BasicBlock *swDefault =
      BasicBlock::Create(f->getContext(), "switchDefault", f, loopEnd);
  IRBuilder<> SwDefaultBuilder(swDefault);
  SwDefaultBuilder.CreateBr(loopEnd);

  // Create switch instruction itself and set condition
  switchI = LoopEntryBuilder.CreateSwitch(load, swDefault, 0);

  // Remove branch jump from 1st BB and make a jump to the while
  f->begin()->getTerminator()->eraseFromParent();
  IRBuilder<> FirstBuilder(&*f->begin());
  FirstBuilder.CreateBr(loopEntry);

  // Put all BB in the switch
  for (BasicBlock *i : origBB) {
    // Move the BB inside the switch (only visual, no code logic)
    i->moveBefore(loopEnd);

    // Add case to switch
    ConstantInt *numCase = cast<ConstantInt>(ConstantInt::get(
        I32Ty, llvm::cryptoutils->scramble32(switchI->getNumCases(),
                                             scrambling_key)));
    switchI->addCase(numCase, i);
  }
  // Recalculate switchVar
  for (BasicBlock *i : origBB) {
    Instruction *Term = i->getTerminator();
    if (Term == nullptr) {
      continue;
    }

    // Ret BB
    if (Term->getNumSuccessors() == 0) {
      continue;
    }

    // If it's a non-conditional jump
    if (Term->getNumSuccessors() == 1) {
      // Get successor and delete terminator
      BasicBlock *succ = Term->getSuccessor(0);
      i->getTerminator()->eraseFromParent();

      // Get next case
      ConstantInt *numCase = switchI->findCaseDest(succ);

      // If next case == default case (switchDefault)
      if (numCase == nullptr) {
        numCase = cast<ConstantInt>(
            ConstantInt::get(I32Ty, llvm::cryptoutils->scramble32(
                                        switchI->getNumCases() - 1,
                                        scrambling_key)));
      }

      // Update switchVar and jump to the end of loop
      IRBuilder<> BBBuilder(i);
      BBBuilder.CreateStore(numCase, load->getPointerOperand());
      BBBuilder.CreateBr(loopEnd);
      continue;
    }

    // If it's a conditional jump
    if (Term->getNumSuccessors() == 2) {
      // Get next cases
      ConstantInt *numCaseTrue = switchI->findCaseDest(Term->getSuccessor(0));
      ConstantInt *numCaseFalse = switchI->findCaseDest(Term->getSuccessor(1));

      // Check if next case == default case (switchDefault)
      if (numCaseTrue == nullptr) {
        numCaseTrue = cast<ConstantInt>(
            ConstantInt::get(I32Ty, llvm::cryptoutils->scramble32(
                                        switchI->getNumCases() - 1,
                                        scrambling_key)));
      }

      if (numCaseFalse == nullptr) {
        numCaseFalse = cast<ConstantInt>(
            ConstantInt::get(I32Ty, llvm::cryptoutils->scramble32(
                                        switchI->getNumCases() - 1,
                                        scrambling_key)));
      }

      // Create a SelectInst
      auto *CondBr = cast<CondBrInst>(Term);
      SelectInst *sel = SelectInst::Create(
          CondBr->getCondition(), numCaseTrue, numCaseFalse, "",
          Term->getIterator());

      // Erase terminator
      i->getTerminator()->eraseFromParent();

      // Update switchVar and jump to the end of loop
      IRBuilder<> BBBuilder(i);
      BBBuilder.CreateStore(sel, load->getPointerOperand());
      BBBuilder.CreateBr(loopEnd);
      continue;
    }

    // Unreachable: the terminator validation above guarantees that every
    // block ends in a return, unreachable, unconditional or conditional
    // branch, i.e. exactly the 0, 1 and 2 successor cases handled above.
    llvm_unreachable("unexpected terminator in flatten()");
  }

  fixStack(f);

  return true;
}

bool Flattening::runFlattening(Function &F) {
  Function *tmp = &F;
  // Do we obfuscate
  if (toObfuscate(true, tmp, "fla")) {
    if (flatten(tmp)) {
      ++Flattened;
      return true;
    }
  }

  return false;
}

FlatteningObfuscatorPass::FlatteningObfuscatorPass() {}

PreservedAnalyses FlatteningObfuscatorPass::run(Function &F,
                                                FunctionAnalysisManager &AM) {

  PreservedAnalyses analysis = PreservedAnalyses::all();

  analysis.intersect(LowerSwitchPass().run(F, AM));

  analysis.intersect(runFlattening(F) ? PreservedAnalyses::none()
                                      : PreservedAnalyses::all());

  return analysis;
}
} // namespace llvm