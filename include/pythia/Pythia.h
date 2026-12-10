//===- Pythia.h - The superoptimizer driver ---------------------*- C++ -*-===//

#ifndef PYTHIA_PYTHIA_H
#define PYTHIA_PYTHIA_H

#include "pythia/Harvest.h"
#include "pythia/Synth.h"
#include "pythia/Verifier.h"
#include <map>
#include <string>

namespace llvm {
class MachineFunction;
class raw_ostream;
} // namespace llvm

namespace pythia {

struct Options {
  HarvestOptions Harvest;
  SynthOptions Synth;
  unsigned SolverTimeoutMs = 5000;
  /// Apply the replacements found. If false, only report them.
  bool Rewrite = true;
  /// If set, each replacement is printed here as "LHS => RHS".
  llvm::raw_ostream *Log = nullptr;
  /// Count which instructions the slices stop at (see Stats::Leaves).
  bool CountLeaves = false;
};

struct Stats {
  unsigned Functions = 0;
  unsigned Roots = 0;       // instructions a slice was harvested from
  unsigned Rewrites = 0;    // roots replaced
  unsigned LiveRange = 0;   // replacements dropped: would stretch a live range
  unsigned CostBefore = 0;  // of the replaced slices
  unsigned CostAfter = 0;
  unsigned InstsRemoved = 0;
  unsigned InstsAdded = 0;
  /// For each opcode, how many slice inputs it defines. These are the
  /// instructions Pythia would have to understand to see further.
  std::map<std::string, unsigned> Leaves;
};

/// Replace the instructions in \p C.Dying by the program \p RHS, which
/// computes the value of \p C.Root. Returns the number of instructions added.
unsigned rewrite(const Candidate &C, const Expr *RHS, const TargetInfo &TI);

/// Superoptimizes RISC-V machine functions that are still in SSA form.
class Superoptimizer {
public:
  Superoptimizer(const TargetInfo &TI, const Options &Opts)
      : TI(TI), Opts(Opts), V(Opts.SolverTimeoutMs), Synth(Ctx, V, Opts.Synth) {}

  /// Returns true if \p MF was changed.
  bool runOnFunction(llvm::MachineFunction &MF);

  void printStats(llvm::raw_ostream &OS) const;
  const Stats &getStats() const { return S; }

private:
  const TargetInfo &TI;
  Options Opts;
  ExprContext Ctx;
  Verifier V;
  Synthesizer Synth;
  Stats S;
};

} // namespace pythia

#endif
