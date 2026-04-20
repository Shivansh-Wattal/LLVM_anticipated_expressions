//===----------------------------------------------------------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
///
/// This pass hoists expressions from branches to a common dominator. Iter uses
/// Anticipated Expression analysis to discover expressions computing the same
/// values. The primary goal of code-hoisting is:
/// 1. To reduce the code size.
///
//===----------------------------------------------------------------------===//

#include "llvm/Transforms/Scalar/HoistAnticipatedExpressions.h"
#include "llvm/ADT/DenseMap.h"
#include "llvm/ADT/SmallVector.h"
#include "llvm/Analysis/CFG.h"
#include "llvm/IR/BasicBlock.h"
#include "llvm/IR/Dominators.h"
#include "llvm/IR/Function.h"
#include "llvm/IR/InstIterator.h"
#include "llvm/IR/Instruction.h"
#include "llvm/IR/Instructions.h"
#include "llvm/IR/PassManager.h"
#include "llvm/IR/Value.h"
#include "llvm/Transforms/Utils/Local.h"

using namespace llvm;

#define DEBUG_TYPE "hoist-anticipated-expressions"

namespace {

// Check if the instruction should be considered for hoisting - is it "safe"
static bool considerInstruction(const Instruction &I) {
  if (I.isTerminator() || isa<PHINode>(I) || isa<AllocaInst>(I))
    return false;
  if (isa<BinaryOperator>(I) || isa<CmpInst>(I) || isa<CastInst>(I))
    return true;
  // For a cll instruction to be safe it should not access memory
  if (auto *Inst = dyn_cast<CallBase>(&I))
    return Inst->doesNotAccessMemory();
  return false;
}

// Extract and store the fields of the instruction
struct InstructionFields {
  unsigned Opcode = 0;
  Type *Ty = nullptr;
  SmallVector<Value *, 4> Operands;
  // Only for compare
  unsigned Predicate = 0;
  // Only for calls
  Function *Callee = nullptr;
  FunctionType *CalleeFunTy = nullptr;
};

static InstructionFields getFields(const Instruction &I) {
  InstructionFields F;
  F.Opcode = I.getOpcode();
  F.Ty = I.getType();
  if (auto *Inst = dyn_cast<CmpInst>(&I))
    F.Predicate = (unsigned)Inst->getPredicate();
  if (auto *Inst = dyn_cast<CallBase>(&I)) {
    F.Callee = Inst->getCalledFunction();
    F.CalleeFunTy = Inst->getFunctionType();
    for (unsigned Iter = 0; Iter < Inst->arg_size(); ++Iter)
      F.Operands.push_back(Inst->getArgOperand(Iter));
    return F;
  }
  for (unsigned Iter = 0; Iter < I.getNumOperands(); ++Iter)
    F.Operands.push_back(I.getOperand(Iter));
  return F;
}

// Check instruction fields
static bool operator==(const InstructionFields &A, const InstructionFields &B) {
  return A.Opcode == B.Opcode && A.Ty == B.Ty && A.Predicate == B.Predicate &&
         A.Callee == B.Callee && A.CalleeFunTy == B.CalleeFunTy &&
         A.Operands == B.Operands;
}
static bool operator!=(const InstructionFields &A, const InstructionFields &B) {
  return !(A == B);
}

using InstSet = SmallVector<InstructionFields, 16>;

static bool containsInstField(const InstSet &F, const InstructionFields &X) {
  for (const InstructionFields &E : F)
    if (E == X)
      return true;
  return false;
}

static bool insertInstField(InstSet &F, const InstructionFields &X) {
  if (containsInstField(F, X))
    return false;
  F.push_back(X);
  return true;
}

// Set operations
static InstSet setUnion(const InstSet &A, const InstSet &B) {
  InstSet R = A;
  for (const InstructionFields &X : B)
    insertInstField(R, X);
  return R;
}

static InstSet setIntersect(const InstSet &A, const InstSet &B) {
  InstSet R;
  for (const InstructionFields &X : A)
    if (containsInstField(B, X))
      R.push_back(X);
  return R;
}

static bool sameSet(const InstSet &A, const InstSet &B) {
  if (A.size() != B.size())
    return false;
  for (const InstructionFields &X : A)
    if (!containsInstField(B, X))
      return false;
  return true;
}

// Calculating GEN by inserting all "safe" instructions from the block
static InstSet computeGEN(BasicBlock &BB) {
  InstSet GEN;
  for (Instruction &I : BB)
    if (considerInstruction(I))
      insertInstField(GEN, getFields(I));
  return GEN;
}

// Perform cleanup to remove dead instructions
static void cleanup(Function &F) {
  for (BasicBlock &BB : F) {
    for (auto Iter = BB.begin(), End = BB.end(); Iter != End;) {
      Instruction *I = &*Iter++;
      if (isInstructionTriviallyDead(I))
        RecursivelyDeleteTriviallyDeadInstructions(I);
    }
  }
}

// When hoisting code , need to check if all operands are available at insertion
// point
static bool operandsAvailable(Instruction *InsertPtr,
                              const InstructionFields &F, DominatorTree &DT) {
  for (Value *V : F.Operands) {
    if (auto *DefI = dyn_cast<Instruction>(V)) {
      if (!DefI->getParent())
        return false;
      if (!DT.dominates(DefI, InsertPtr))
        return false;
    }
  }
  return true;
}

// Clone the instruction at insertion point
static Instruction *cloneInst(const InstructionFields &F,
                              Instruction *InsertPtr, Instruction *Template) {
  (void)F;
  Instruction *NewInst = Template->clone();
  NewInst->insertBefore(*InsertPtr->getParent(), InsertPtr->getIterator());
  return NewInst;
}

} // end anonymous namespace

namespace llvm {

PreservedAnalyses
HoistAnticipatedExpressionsPass::run(Function &F, FunctionAnalysisManager &AM) {
  if (F.isDeclaration())
    return PreservedAnalyses::all();

  // Get dominator tree. This is needed to get the common dominators
  DominatorTree &DT = AM.getResult<DominatorTreeAnalysis>(F);

  bool IRChanged = false;
  bool NextIter = true;

  while (NextIter) {
    NextIter = false;
    // Collect all basic blocks
    SmallVector<BasicBlock *, 32> Blocks;
    for (BasicBlock &BB : F)
      Blocks.push_back(&BB);
    // IN , OUT , GEN for all blocks
    // KILL is empty for all blocks in SSA form
    DenseMap<BasicBlock *, InstSet> GEN, IN, OUT;
    InstSet U;
    for (BasicBlock &BB : F) {
      GEN[&BB] = computeGEN(BB);
      // U is the universe set which is the union of all GEN
      U = setUnion(U, GEN[&BB]);
    }
    // Initialization of IN , OUT
    for (BasicBlock *BB : Blocks) {
      IN[BB] = U;
      OUT[BB] = U;
      if (succ_empty(BB)) {
        OUT[BB].clear();
        IN[BB] = GEN[BB];
      }
    }
    // Calculating IN , OUT
    // OUT = Intersection of IN of successors
    // IN = OUT union GEN
    bool Change = true;
    while (Change) {
      Change = false;
      for (BasicBlock *BB : Blocks) {
        InstSet NewOUT = U;
        for (BasicBlock *F : successors(BB)) {
          NewOUT = setIntersect(NewOUT, IN[F]);
        }
        if (succ_empty(BB))
          NewOUT.clear();
        if (!sameSet(NewOUT, OUT[BB])) {
          OUT[BB] = NewOUT;
          Change = true;
        }
        InstSet NewIN = setUnion(OUT[BB], GEN[BB]);
        if (!sameSet(NewIN, IN[BB])) {
          IN[BB] = std::move(NewIN);
          Change = true;
        }
      }
    }
    // Collect similar instructions
    struct SimilarInst {
      InstructionFields F;
      SmallVector<Instruction *, 8> InstPresent;
    };
    SmallVector<SimilarInst, 32> Group;
    auto AddToGroup = [&](Instruction *I) {
      InstructionFields F = getFields(*I);
      for (SimilarInst &G : Group) {
        if (G.F == F) {
          G.InstPresent.push_back(I);
          return;
        }
      }
      Group.push_back(SimilarInst{F, {I}});
    };
    for (Instruction &I : instructions(F))
      if (considerInstruction(I))
        AddToGroup(&I);
    // Check all groups
    for (SimilarInst &G : Group) {
      // If instruction appears less than 2 times it can be skipped
      if (G.InstPresent.size() < 2)
        continue;
      // Find nearest common dominator of all the similar instructions
      // This is the block where instruction will be hoisted to
      BasicBlock *DomBB = G.InstPresent.front()->getParent();
      for (Instruction *I : G.InstPresent)
        DomBB = DT.findNearestCommonDominator(DomBB, I->getParent());
      if (!DomBB)
        continue;
      // Check if instruction is anticipated
      if (!containsInstField(IN[DomBB], G.F))
        continue;
      // Add instruction at the end of the block , just before the terminator
      Instruction *InsertPtr = DomBB->getTerminator();
      if (!InsertPtr)
        continue;
      // All operands should be available : def should dominate use
      if (!operandsAvailable(InsertPtr, G.F, DT))
        continue;
      // Finally copy the instruction to the common dominator
      Instruction *Hoisted = nullptr;
      for (Instruction &I : *DomBB) {
        if (!considerInstruction(I))
          continue;
        if (getFields(I) == G.F) {
          Hoisted = &I;
          break;
        }
      }
      Instruction *Template = nullptr;
      for (Instruction *I : G.InstPresent)
        if (I && I->getParent()) {
          Template = I;
          break;
        }
      if (!Template)
        continue;
      if (!Hoisted)
        Hoisted = cloneInst(G.F, InsertPtr, Template);
      // Perform cleanup of redundant instructions
      bool ReplacedAny = false;
      for (Instruction *I : G.InstPresent) {
        if (!I || !I->getParent())
          continue;
        // Should not remove the hoisted instruction itself
        if (I == Hoisted)
          continue;
        if (!DT.dominates(DomBB, I->getParent()))
          continue;
        if (getFields(*I) != G.F)
          continue;
        I->replaceAllUsesWith(Hoisted);
        I->eraseFromParent();
        ReplacedAny = true;
      }
      // If the IR has been changed we need to perform the optimization again as
      // new instructions might have become anticipated
      if (ReplacedAny) {
        NextIter = true;
        IRChanged = true;
      } else {
        if (Hoisted && Hoisted->getParent() == DomBB && Hoisted->use_empty())
          Hoisted->eraseFromParent();
      }
    }
    // Perform final cleanup before going to next iteration
    if (NextIter)
      cleanup(F);
  }
  return IRChanged ? PreservedAnalyses::none() : PreservedAnalyses::all();
}
} // end namespace llvm
