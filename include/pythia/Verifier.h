//===- Verifier.h - Equivalence checking with an SMT solver -----*- C++ -*-===//

#ifndef PYTHIA_VERIFIER_H
#define PYTHIA_VERIFIER_H

#include "pythia/Expr.h"
#include <memory>
#include <vector>

namespace pythia {

/// Proves or refutes that two expressions compute the same value for every
/// assignment to their inputs. RISC-V integer instructions are total and have
/// no undefined behaviour, so equivalence is the whole correctness condition.
class Verifier {
public:
  enum Result { Equal, NotEqual, Unknown };

  explicit Verifier(unsigned TimeoutMs);
  ~Verifier();

  /// On NotEqual, \p Counterexample (if given) receives input values on which
  /// \p A and \p B differ. Unknown means the solver gave up.
  Result check(const Expr *A, const Expr *B,
               std::vector<uint64_t> *Counterexample = nullptr);

  /// Evaluate one instruction by building its term and asking the solver to
  /// simplify it. Used to test that the solver agrees with the interpreter.
  uint64_t evalOp(Op O, const uint64_t *R, int64_t Imm);

  unsigned getNumQueries() const { return NumQueries; }
  double getSeconds() const { return Seconds; }

private:
  struct Impl;
  std::unique_ptr<Impl> P;
  unsigned NumQueries = 0;
  double Seconds = 0;
};

} // namespace pythia

#endif
