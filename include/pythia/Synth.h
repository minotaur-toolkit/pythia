//===- Synth.h - Enumerative synthesis of cheaper programs ------*- C++ -*-===//

#ifndef PYTHIA_SYNTH_H
#define PYTHIA_SYNTH_H

#include "pythia/Expr.h"
#include "pythia/Verifier.h"
#include <map>
#include <tuple>
#include <vector>

namespace pythia {

struct SynthOptions {
  /// Most instructions in a replacement (0, 1 or 2).
  unsigned MaxInsts = 2;
  /// Most values a replacement may read: the inputs of the left-hand side
  /// plus the available values.
  unsigned MaxInputs = 10;
  /// Input vectors used to tell candidates apart before the solver is asked.
  unsigned NumTests = 32;
  /// Extra random vectors a candidate must pass before the solver is asked.
  unsigned NumExtraTests = 256;
  /// How often a refuted candidate may restart the search with one more test.
  unsigned MaxRestarts = 16;
  /// How many candidates the solver may give up on before the whole query is
  /// abandoned. Each costs a full solver timeout, and a left-hand side the
  /// solver cannot reason about tends to produce many of them.
  unsigned MaxUnknown = 2;
};

struct SynthStats {
  uint64_t Queries = 0;   // calls to synthesize()
  uint64_t CacheHits = 0; // answered from the cache
  uint64_t Found = 0;     // distinct left-hand sides with a replacement
  uint64_t Refuted = 0;   // candidates the solver refuted
  uint64_t Unknown = 0;   // candidates the solver gave up on
  uint64_t Restarts = 0;
};

/// Finds, for a left-hand side, a program over the same inputs that computes
/// the same value at lower cost.
///
/// The search is bottom-up enumeration: every value computable with one
/// instruction from the leaves (the inputs, x0 and the available values), then
/// every value one more instruction away. Values are compared on a set of test inputs, so two programs that
/// agree on all tests count as one, and only programs that agree with the
/// left-hand side on every test reach the solver. A program is returned only
/// after the solver proves it equivalent for all inputs.
///
/// Immediates of the last instruction are solved for exactly; immediates of
/// an earlier instruction are drawn from constants related to those in the
/// left-hand side, so the search is not complete.
class Synthesizer {
public:
  Synthesizer(ExprContext &Ctx, Verifier &V, const SynthOptions &Opts)
      : Ctx(Ctx), V(V), Opts(Opts) {}

  /// A verified program costing less than \p LHSCost that uses only
  /// instructions available with \p Features, or null. The result is built
  /// without constant folding: each instruction node is one instruction.
  ///
  /// \p LHS is over inputs %0..%NumInputs-1. \p Available lists further
  /// values, as expressions over those inputs, that the program may read for
  /// free; in the result, Available[j] appears as input %(NumInputs + j).
  /// The program never reads an input %i with \p Hidden[i] set.
  const Expr *synthesize(const Expr *LHS, unsigned NumInputs, unsigned LHSCost,
                         unsigned Features,
                         llvm::ArrayRef<const Expr *> Available = {},
                         llvm::ArrayRef<bool> Hidden = {});

  const SynthStats &getStats() const { return Stats; }

private:
  ExprContext &Ctx;
  Verifier &V;
  SynthOptions Opts;
  SynthStats Stats;
  std::map<std::tuple<const Expr *, unsigned, unsigned, unsigned,
                      std::vector<const Expr *>, std::vector<bool>>,
           const Expr *>
      Cache;
  uint64_t RngState = 0x9e3779b97f4a7c15ULL;
};

} // namespace pythia

#endif
