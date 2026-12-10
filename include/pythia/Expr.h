//===- Expr.h - Expression DAGs over RISC-V instructions --------*- C++ -*-===//
//
// An Expr is a 64-bit value: one of the inputs of a harvested slice, a
// constant, or the result of an instruction applied to other Exprs. Exprs are
// immutable and uniqued by their ExprContext, so structural equality is
// pointer equality.
//
// The same type serves two roles. A left-hand side is built with constant
// folding and describes only what a slice computes. A right-hand side is built
// without folding and is a program: each instruction node is one machine
// instruction to emit, and a constant-zero leaf is the register x0.
//
//===----------------------------------------------------------------------===//

#ifndef PYTHIA_EXPR_H
#define PYTHIA_EXPR_H

#include "pythia/Semantics.h"
#include "llvm/ADT/ArrayRef.h"
#include "llvm/ADT/DenseMap.h"
#include "llvm/ADT/SmallVector.h"
#include <deque>
#include <string>
#include <tuple>
#include <map>

namespace llvm {
class raw_ostream;
}

namespace pythia {

class Expr {
public:
  enum Kind : uint8_t { Input, Const, Inst };

  Kind getKind() const { return K; }
  bool isInput() const { return K == Input; }
  bool isConst() const { return K == Const; }
  bool isInst() const { return K == Inst; }

  /// Index of an input.
  unsigned getInputIndex() const { assert(isInput()); return static_cast<unsigned>(Value); }
  /// Value of a constant.
  uint64_t getConstValue() const { assert(isConst()); return Value; }
  bool isZero() const { return isConst() && Value == 0; }

  Op getOp() const { assert(isInst()); return O; }
  int64_t getImm() const { assert(isInst()); return Imm; }
  unsigned getNumOperands() const { return NumOperands; }
  const Expr *getOperand(unsigned I) const { assert(I < NumOperands); return Operands[I]; }

  /// Dense number, unique within the owning context.
  unsigned getId() const { return Id; }

private:
  friend class ExprContext;
  Kind K = Const;
  Op O = Op::NumOps;
  uint8_t NumOperands = 0;
  unsigned Id = 0;
  uint64_t Value = 0;
  int64_t Imm = 0;
  const Expr *Operands[2] = {nullptr, nullptr};
};

class ExprContext {
public:
  const Expr *getInput(unsigned Index);
  const Expr *getConst(uint64_t Value);
  /// An instruction node. With \p Fold, an instruction whose operands are all
  /// constants is replaced by the constant it computes. The operands of a
  /// commutative instruction are put in a canonical order either way.
  const Expr *getInst(Op O, llvm::ArrayRef<const Expr *> Operands, int64_t Imm,
                      bool Fold);

private:
  using Key = std::tuple<unsigned, unsigned, uint64_t, int64_t, const Expr *, const Expr *>;
  const Expr *intern(const Expr &E);
  std::deque<Expr> Storage;
  std::map<Key, const Expr *> Unique;
};

/// The value of \p E when input i has value \p Inputs[i].
uint64_t evaluate(const Expr *E, llvm::ArrayRef<uint64_t> Inputs);

/// The distinct instruction nodes of \p E, operands before users.
void collectInsts(const Expr *E, llvm::SmallVectorImpl<const Expr *> &Out);

/// Sum of the costs of the distinct instructions of \p E.
unsigned getCost(const Expr *E);

/// Every constant leaf and immediate that appears in \p E.
void collectConstants(const Expr *E, llvm::SmallVectorImpl<int64_t> &Out);

/// One past the largest input index used by \p E.
unsigned getNumInputs(const Expr *E);

/// \p E with every input %i, i >= \p First, replaced by \p Repl[i - First].
const Expr *substitute(ExprContext &Ctx, const Expr *E, unsigned First,
                       llvm::ArrayRef<const Expr *> Repl);

/// Print as an S-expression, e.g. (ADDW (SLLI %0 3) %1).
void print(llvm::raw_ostream &OS, const Expr *E);
std::string toString(const Expr *E);

} // namespace pythia

#endif
