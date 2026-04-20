#ifndef LLVM_TRANSFORMS_SCALAR_HOISTANTICIPATEDEXPRESSIONS_H
#define LLVM_TRANSFORMS_SCALAR_HOISTANTICIPATEDEXPRESSIONS_H

#include "llvm/IR/PassManager.h"

namespace llvm {

class Function;

class HoistAnticipatedExpressionsPass
    : public PassInfoMixin<HoistAnticipatedExpressionsPass> {
public:
  PreservedAnalyses run(Function &F, FunctionAnalysisManager &AM);
};

} // namespace llvm

#endif // LLVM_TRANSFORMS_SCALAR_HOISTANTICIPATEDEXPRESSIONS_H
