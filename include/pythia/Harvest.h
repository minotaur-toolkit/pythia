//===- Harvest.h - Extract left-hand sides from SSA MIR ---------*- C++ -*-===//

#ifndef PYTHIA_HARVEST_H
#define PYTHIA_HARVEST_H

#include "pythia/Expr.h"
#include "pythia/Target.h"
#include "llvm/ADT/SmallVector.h"
#include "llvm/CodeGen/Register.h"

namespace llvm {
class MachineFunction;
class MachineInstr;
} // namespace llvm

namespace pythia {

/// The backward slice of one instruction: what its result computes, in terms
/// of the values where the slice stops. A slice follows GPR copies and the
/// instructions of Ops.def.
struct Candidate {
  llvm::MachineInstr *Root = nullptr;
  /// The value Root defines, over inputs %0..%n-1 with n = NumLHSInputs.
  const Expr *LHS = nullptr;
  unsigned NumLHSInputs = 0;
  /// Hidden[i] is set if input %i is not a register a replacement can read.
  /// That is how a register with known upper bits is described: a load of a
  /// byte is zext8(%i) for an unconstrained %i that exists only in the
  /// expression, and the loaded register itself is one of the Available
  /// values.
  llvm::SmallVector<bool, 8> Hidden;
  /// Values a replacement may read for free, each as an expression over the
  /// LHS inputs; it sees Available[j] as input %(NumLHSInputs + j). First
  /// come the NumKnown registers with known upper bits, then values inside
  /// the slice that stay alive whatever happens to Root.
  llvm::SmallVector<const Expr *, 4> Available;
  unsigned NumKnown = 0;
  /// The virtual register behind each input, LHS inputs first, then the
  /// available values. For a hidden input this is the register it describes.
  llvm::SmallVector<llvm::Register, 8> Inputs;
  /// The instructions in Root's block that become dead once Root's result is
  /// computed some other way: Root itself and everything that only feeds it.
  /// Users come before the instructions they use.
  llvm::SmallVector<llvm::MachineInstr *, 8> Dying;
  /// Total cost of Dying; a replacement has to beat this.
  unsigned Cost = 0;
};

struct HarvestOptions {
  /// Longest chain of instructions followed back from the root.
  unsigned MaxDepth = 5;
  /// Most instructions in one slice.
  unsigned MaxInsts = 16;
  /// Most live intermediate values offered to a replacement.
  unsigned MaxAvailable = 4;
};

class Harvester {
public:
  Harvester(llvm::MachineFunction &MF, const TargetInfo &TI, ExprContext &Ctx,
            const HarvestOptions &Opts);

  /// The instruction of Ops.def that \p MI is, if Pythia can model it: a
  /// supported opcode whose operands are GPR virtual registers, x0 or plain
  /// immediates, and nothing else.
  std::optional<Op> classify(const llvm::MachineInstr &MI) const;

  /// Slice back from \p Root. Fails if Root is not modelled or the slice
  /// reads an undefined value.
  bool harvest(llvm::MachineInstr &Root, Candidate &C);

  /// Can a new instruction placed at \p Root read \p R without keeping it
  /// alive across a call? A register that has to survive a call needs a
  /// callee-saved register or a spill, which costs more than the instruction
  /// a replacement saves. This looks only at Root's block: R qualifies if
  /// Root or a later instruction there uses it, or if no call separates Root
  /// from the nearest earlier instruction that mentions R.
  bool isCheapToRead(llvm::Register R, const llvm::MachineInstr &Root) const;

  /// What is known about the upper bits of the register \p Def defines,
  /// when Def is not an instruction Pythia models: a narrow load, a float
  /// comparison or conversion, an incoming argument or a call result whose
  /// IR type is narrower than 64 bits and marked signext or zeroext.
  std::optional<Extension> knownExtension(const llvm::MachineInstr &Def) const;

private:
  struct State;
  const Expr *build(llvm::Register R, unsigned Depth, State &S);
  const Expr *extend(const Expr *In, Extension E);
  void findArgumentExtensions();

  llvm::MachineFunction &MF;
  const TargetInfo &TI;
  ExprContext &Ctx;
  HarvestOptions Opts;
  /// What the IR signature says about the argument arriving in a0..a7.
  std::optional<Extension> ArgExt[TargetInfo::NumArgRegs];
};

} // namespace pythia

#endif
