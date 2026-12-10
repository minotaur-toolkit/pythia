//===- Harvest.cpp - Extract left-hand sides from SSA MIR -----------------===//

#include "pythia/Harvest.h"
#include "llvm/ADT/DenseSet.h"
#include "llvm/CodeGen/MachineFunction.h"
#include "llvm/CodeGen/MachineInstr.h"
#include "llvm/CodeGen/MachineRegisterInfo.h"

using namespace llvm;
using namespace pythia;

struct Harvester::State {
  DenseMap<Register, const Expr *> Memo;
  SmallVector<Register, 8> Inputs;
  /// Instructions looked through, each after the instructions it uses.
  SmallVector<MachineInstr *, 16> Slice;
  unsigned NumInsts = 0;
  bool ReadsUndef = false;
};

std::optional<Op> Harvester::classify(const MachineInstr &MI) const {
  std::optional<Op> O = TI.getOp(MI.getOpcode());
  if (!O)
    return std::nullopt;
  const OpInfo &Info = getOpInfo(*O);
  const MachineRegisterInfo &MRI = MF.getRegInfo();
  bool HasImm = Info.Imm != ImmKind::None;
  if (MI.getNumOperands() != 1u + Info.NumRegs + HasImm)
    return std::nullopt;

  const MachineOperand &Def = MI.getOperand(0);
  if (!Def.isReg() || !Def.isDef() || Def.getSubReg() ||
      !TI.isGPR(Def.getReg(), MRI))
    return std::nullopt;
  for (unsigned I = 1; I <= Info.NumRegs; ++I) {
    const MachineOperand &MO = MI.getOperand(I);
    if (!MO.isReg() || !MO.isUse() || MO.getSubReg() || MO.isUndef())
      return std::nullopt;
    if (MO.getReg() != TI.getX0() && !TI.isGPR(MO.getReg(), MRI))
      return std::nullopt;
  }
  if (HasImm) {
    // Symbolic operands (globals, frame indices, ...) are not immediates.
    const MachineOperand &MO = MI.getOperand(MI.getNumOperands() - 1);
    if (!MO.isImm() || !isLegalImm(Info.Imm, MO.getImm()))
      return std::nullopt;
  }
  return O;
}

const Expr *Harvester::build(Register R, unsigned Depth, State &S) {
  if (R == TI.getX0())
    return Ctx.getConst(0);
  auto It = S.Memo.find(R);
  if (It != S.Memo.end())
    return It->second;

  const MachineRegisterInfo &MRI = MF.getRegInfo();
  MachineInstr *Def = MRI.getVRegDef(R);
  const Expr *E = nullptr;

  if (Def && Def->isCopy()) {
    // Copies between GPRs, and copies of x0, are transparent.
    const MachineOperand &Src = Def->getOperand(1);
    if (!Def->getOperand(0).getSubReg() && !Src.getSubReg() && !Src.isUndef() &&
        (Src.getReg() == TI.getX0() || TI.isGPR(Src.getReg(), MRI))) {
      E = build(Src.getReg(), Depth, S);
      S.Slice.push_back(Def);
    }
  } else if (Def && Depth < Opts.MaxDepth && S.NumInsts < Opts.MaxInsts) {
    if (std::optional<Op> O = classify(*Def)) {
      const OpInfo &Info = getOpInfo(*O);
      ++S.NumInsts;
      SmallVector<const Expr *, 2> Operands;
      for (unsigned I = 1; I <= Info.NumRegs; ++I)
        Operands.push_back(build(Def->getOperand(I).getReg(), Depth + 1, S));
      int64_t Imm = Info.Imm == ImmKind::None
                        ? 0
                        : Def->getOperand(Def->getNumOperands() - 1).getImm();
      E = Ctx.getInst(*O, Operands, Imm, /*Fold=*/true);
      S.Slice.push_back(Def);
    }
  }

  if (!E) {
    // The slice stops here; R is an input.
    if (!Def || Def->isImplicitDef())
      S.ReadsUndef = true;
    E = Ctx.getInput(S.Inputs.size());
    S.Inputs.push_back(R);
  }
  S.Memo[R] = E;
  return E;
}

bool Harvester::isCheapToRead(Register R, const MachineInstr &Root) const {
  auto Mentions = [R](const MachineInstr &MI) {
    if (MI.isDebugInstr())
      return false;
    for (const MachineOperand &MO : MI.operands())
      if (MO.isReg() && MO.getReg() == R)
        return true;
    return false;
  };
  const MachineBasicBlock &MBB = *Root.getParent();
  // Already alive at Root, or past it?
  if (Mentions(Root))
    return true;
  for (MachineBasicBlock::const_iterator I = std::next(Root.getIterator()),
                                         E = MBB.end();
       I != E; ++I)
    if (Mentions(*I))
      return true;
  // Otherwise its live range grows from its last mention up to Root.
  for (MachineBasicBlock::const_reverse_iterator I = Root.getReverseIterator(),
                                                 E = MBB.rend();
       ++I != E;) {
    if (Mentions(*I))
      return true;
    if (I->isCall())
      return false;
  }
  // Not mentioned in this block at all; how far it would be stretched is
  // unknown.
  return false;
}

bool Harvester::harvest(MachineInstr &Root, Candidate &C) {
  if (!classify(Root))
    return false;
  const MachineRegisterInfo &MRI = MF.getRegInfo();
  State S;
  const Expr *LHS = build(Root.getOperand(0).getReg(), 0, S);
  if (S.ReadsUndef || S.Slice.empty() || S.Slice.back() != &Root)
    return false;

  C.Root = &Root;
  C.LHS = LHS;
  C.NumLHSInputs = S.Inputs.size();
  C.Inputs = S.Inputs;
  C.Available.clear();
  C.Dying.clear();
  C.Cost = 0;

  // Root dies; so does any slice instruction all of whose users die. Slice
  // lists definitions before users, so walk it backwards.
  //
  // Only instructions in Root's block are counted. One in another block may
  // run less often than Root (it may have been hoisted out of a loop), so
  // trading it for an instruction next to Root is not the saving it looks
  // like. Such instructions still tell us what the slice computes; if they
  // end up unused, ordinary dead code elimination removes them later.
  SmallPtrSet<MachineInstr *, 16> Dead;
  for (MachineInstr *MI : reverse(S.Slice)) {
    if (MI != &Root) {
      if (MI->getParent() != Root.getParent())
        continue;
      Register Def = MI->getOperand(0).getReg();
      bool AllUsersDie = true;
      for (MachineInstr &User : MRI.use_nodbg_instructions(Def))
        if (!Dead.count(&User)) {
          AllUsersDie = false;
          break;
        }
      if (!AllUsersDie)
        continue;
    }
    Dead.insert(MI);
    C.Dying.push_back(MI);
    if (std::optional<Op> O = TI.getOp(MI->getOpcode()))
      C.Cost += getOpInfo(*O).Cost;
  }

  // Whatever survives is computed anyway and dominates Root, so a replacement
  // can read it at no cost. Offer the values nearest to Root first. Copies
  // are skipped: they carry the same value as their source.
  DenseSet<const Expr *> Offered;
  for (MachineInstr *MI : reverse(S.Slice)) {
    if (C.Available.size() >= Opts.MaxAvailable)
      break;
    if (Dead.count(MI) || MI->isCopy())
      continue;
    Register Def = MI->getOperand(0).getReg();
    const Expr *E = S.Memo.lookup(Def);
    if (!E || E->isInput() || E->isZero() || !isCheapToRead(Def, Root) ||
        !Offered.insert(E).second)
      continue;
    C.Available.push_back(E);
    C.Inputs.push_back(Def);
  }
  return true;
}
