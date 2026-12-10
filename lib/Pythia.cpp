//===- Pythia.cpp - The superoptimizer driver -----------------------------===//

#include "pythia/Pythia.h"
#include "llvm/ADT/SmallPtrSet.h"
#include "llvm/CodeGen/MachineFunction.h"
#include "llvm/CodeGen/MachineInstrBuilder.h"
#include "llvm/CodeGen/MachineRegisterInfo.h"
#include "llvm/CodeGen/TargetInstrInfo.h"
#include "llvm/CodeGen/TargetSubtargetInfo.h"
#include "llvm/Support/Format.h"
#include "llvm/Support/raw_ostream.h"

using namespace llvm;
using namespace pythia;

unsigned pythia::rewrite(const Candidate &C, const Expr *RHS,
                         const TargetInfo &TI) {
  MachineInstr &Root = *C.Root;
  MachineBasicBlock &MBB = *Root.getParent();
  MachineFunction &MF = *MBB.getParent();
  MachineRegisterInfo &MRI = MF.getRegInfo();
  const TargetInstrInfo &TII = *MF.getSubtarget().getInstrInfo();
  Register RootReg = Root.getOperand(0).getReg();
  const DebugLoc &DL = Root.getDebugLoc();

  auto Leaf = [&](const Expr *E) -> Register {
    if (E->isInput()) {
      assert((E->getInputIndex() >= C.NumLHSInputs ||
              !C.Hidden[E->getInputIndex()]) &&
             "a hidden input is not a register");
      // The input gains a use here, so an earlier use is no longer its last.
      Register R = C.Inputs[E->getInputIndex()];
      MRI.clearKillFlags(R);
      return R;
    }
    assert(E->isZero() && "a program's only constant leaf is x0");
    return TI.getX0();
  };

  unsigned Added = 0;
  if (!RHS->isInst()) {
    // The value already exists. Forward it if every user of the root accepts
    // its register class, otherwise leave a copy for the coalescer.
    Register Src = Leaf(RHS);
    if (Src.isVirtual() &&
        MRI.getRegClass(RootReg)->hasSubClassEq(MRI.getRegClass(Src)))
      MRI.replaceRegWith(RootReg, Src);
    else
      BuildMI(MBB, Root, DL, TII.get(TargetOpcode::COPY), RootReg).addReg(Src);
  } else {
    // All inputs are defined before the root, so the new instructions can go
    // right in front of it. The last one takes over the root's register.
    SmallVector<const Expr *, 4> Insts;
    collectInsts(RHS, Insts);
    DenseMap<const Expr *, Register> Defs;
    for (const Expr *E : Insts) {
      Register Dst =
          E == RHS ? RootReg : MRI.createVirtualRegister(TI.getGPR());
      MachineInstrBuilder MIB =
          BuildMI(MBB, Root, DL, TII.get(TI.getLLVMOpcode(E->getOp())), Dst);
      for (unsigned I = 0; I < E->getNumOperands(); ++I) {
        const Expr *X = E->getOperand(I);
        MIB.addReg(X->isInst() ? Defs.lookup(X) : Leaf(X));
      }
      if (getOpInfo(E->getOp()).Imm != ImmKind::None)
        MIB.addImm(E->getImm());
      Defs[E] = Dst;
      ++Added;
    }
  }

  // Dying lists users before definitions, so nothing is erased while used.
  for (MachineInstr *MI : C.Dying) {
    if (MI != &Root)
      MRI.markUsesInDebugValueAsUndef(MI->getOperand(0).getReg());
    MI->eraseFromParent();
  }
  return Added;
}

bool Superoptimizer::runOnFunction(MachineFunction &MF) {
  MachineRegisterInfo &MRI = MF.getRegInfo();
  if (!MRI.isSSA())
    return false;
  ++S.Functions;
  unsigned Features = TargetInfo::getFeatures(MF);
  Harvester H(MF, TI, Ctx, Opts.Harvest);

  // Visit each block bottom-up, so the root with the largest slice is tried
  // first and smaller slices inside it only if that fails.
  SmallVector<MachineInstr *, 64> Worklist;
  for (MachineBasicBlock &MBB : MF)
    for (MachineInstr &MI : reverse(MBB))
      if (H.classify(MI))
        Worklist.push_back(&MI);

  bool Changed = false;
  SmallPtrSet<MachineInstr *, 32> Erased;
  for (MachineInstr *Root : Worklist) {
    if (Erased.count(Root))
      continue;
    if (MRI.use_nodbg_empty(Root->getOperand(0).getReg()))
      continue;
    Candidate C;
    if (!H.harvest(*Root, C))
      continue;
    ++S.Roots;
    if (Opts.CountLeaves)
      for (unsigned I = 0; I < C.NumLHSInputs; ++I) {
        const MachineInstr *Def = MRI.getVRegDef(C.Inputs[I]);
        std::string Name = MF.getSubtarget().getInstrInfo()->getName(Def->getOpcode()).str();
        if (Def->isCopy())
          Name += Def->getOperand(1).getReg().isPhysical() ? " (physical register)" : " (other)";
        if (C.Hidden[I])
          Name += ", upper bits known";
        ++S.Leaves[Name];
      }
    const Expr *RHS = Synth.synthesize(C.LHS, C.NumLHSInputs, C.Cost, Features,
                                       C.Available, C.Hidden);
    if (!RHS)
      continue;

    // The replacement reads its inputs at the root. Drop it if that keeps
    // one of them alive across a call.
    SmallVector<bool, 8> Used(C.Inputs.size(), false);
    SmallVector<const Expr *, 8> Work = {RHS};
    while (!Work.empty()) {
      const Expr *E = Work.pop_back_val();
      if (E->isInput())
        Used[E->getInputIndex()] = true;
      for (unsigned I = 0; I < E->getNumOperands(); ++I)
        Work.push_back(E->getOperand(I));
    }
    bool Stretches = false;
    for (unsigned I = 0; I < Used.size() && !Stretches; ++I)
      Stretches = Used[I] && !H.isCheapToRead(C.Inputs[I], *Root);
    if (Stretches) {
      ++S.LiveRange;
      continue;
    }

    unsigned NewCost = getCost(RHS);
    if (Opts.Log) {
      *Opts.Log << MF.getName() << ": ";
      print(*Opts.Log, C.LHS);
      *Opts.Log << " => ";
      print(*Opts.Log, RHS);
      *Opts.Log << "  ; cost " << C.Cost << " -> " << NewCost;
      // Name the live values the replacement reads.
      for (unsigned J = 0; J < C.Available.size(); ++J)
        if (Used[C.NumLHSInputs + J]) {
          *Opts.Log << ", %" << (C.NumLHSInputs + J) << " = ";
          print(*Opts.Log, C.Available[J]);
        }
      *Opts.Log << '\n';
    }
    ++S.Rewrites;
    S.CostBefore += C.Cost;
    S.CostAfter += NewCost;
    if (!Opts.Rewrite)
      continue;

    for (MachineInstr *MI : C.Dying) {
      Erased.insert(MI);
      if (TI.getOp(MI->getOpcode()))
        ++S.InstsRemoved;
    }
    S.InstsAdded += rewrite(C, RHS, TI);
    Changed = true;
  }
  return Changed;
}

void Superoptimizer::printStats(raw_ostream &OS) const {
  const SynthStats &SS = Synth.getStats();
  OS << "pythia: " << S.Functions << " functions, " << S.Roots << " roots, "
     << (SS.Queries - SS.CacheHits) << " distinct left-hand sides\n";
  OS << "pythia: " << S.Rewrites << " replacements (" << S.LiveRange
     << " more dropped to keep live ranges short), cost " << S.CostBefore
     << " -> " << S.CostAfter;
  if (Opts.Rewrite)
    OS << ", " << S.InstsRemoved << " instructions removed, " << S.InstsAdded
       << " added";
  OS << '\n';
  for (const auto &[Name, Count] : S.Leaves)
    OS << "pythia: leaf " << Count << ' ' << Name << '\n';
  OS << "pythia: solver: " << V.getNumQueries() << " queries, "
     << format("%.2f", V.getSeconds()) << " s, " << SS.Refuted << " refuted, "
     << SS.Unknown << " gave up\n";
}
