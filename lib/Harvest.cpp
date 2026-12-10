//===- Harvest.cpp - Extract left-hand sides from SSA MIR -----------------===//

#include "pythia/Harvest.h"
#include "llvm/ADT/DenseSet.h"
#include "llvm/CodeGen/MachineFunction.h"
#include "llvm/CodeGen/MachineInstr.h"
#include "llvm/CodeGen/MachineRegisterInfo.h"
#include "llvm/CodeGen/TargetInstrInfo.h"
#include "llvm/CodeGen/TargetSubtargetInfo.h"
#include "llvm/IR/Function.h"

using namespace llvm;
using namespace pythia;

Harvester::Harvester(MachineFunction &MF, const TargetInfo &TI,
                     ExprContext &Ctx, const HarvestOptions &Opts)
    : MF(MF), TI(TI), Ctx(Ctx), Opts(Opts) {
  findArgumentExtensions();
}

/// Work out which IR parameter arrives in each of a0..a7, and what its
/// attributes promise. Only the plain case is handled: the C calling
/// convention, and a leading run of parameters that each take exactly one
/// integer register. The first parameter that does not (a float, an i128, an
/// aggregate, a special attribute) ends the run, because where later ones
/// land then depends on details of the ABI.
void Harvester::findArgumentExtensions() {
  const Function &F = MF.getFunction();
  if (F.getCallingConv() != CallingConv::C || F.isVarArg())
    return;
  unsigned Reg = 0;
  for (const Argument &A : F.args()) {
    if (Reg == TargetInfo::NumArgRegs)
      break;
    Type *T = A.getType();
    bool OneRegister = T->isPointerTy() ||
                       (T->isIntegerTy() && T->getIntegerBitWidth() <= 64);
    for (Attribute::AttrKind K :
         {Attribute::Nest, Attribute::SwiftError, Attribute::SwiftSelf,
          Attribute::SwiftAsync, Attribute::InAlloca, Attribute::Preallocated})
      OneRegister &= !A.hasAttribute(K);
    if (!OneRegister)
      break;
    if (T->isIntegerTy() && T->getIntegerBitWidth() < 64) {
      if (A.hasSExtAttr())
        ArgExt[Reg] = Extension{true, T->getIntegerBitWidth()};
      else if (A.hasZExtAttr())
        ArgExt[Reg] = Extension{false, T->getIntegerBitWidth()};
    }
    ++Reg;
  }
}

std::optional<Extension>
Harvester::knownExtension(const MachineInstr &Def) const {
  if (std::optional<Extension> E = TI.getResultExtension(Def.getOpcode())) {
    const MachineOperand &MO = Def.getOperand(0);
    if (Def.getNumExplicitDefs() == 1 && MO.isReg() && MO.isDef() &&
        !MO.getSubReg())
      return E;
    return std::nullopt;
  }

  if (!Def.isCopy() || Def.getOperand(0).getSubReg() ||
      Def.getOperand(1).getSubReg())
    return std::nullopt;
  Register Src = Def.getOperand(1).getReg();
  if (!Src.isPhysical())
    return std::nullopt;
  const MachineBasicBlock &MBB = *Def.getParent();
  const TargetSubtargetInfo &STI = MF.getSubtarget();

  // A call result: CALL @f; ADJCALLSTACKUP; %r = COPY $a0. The callee's
  // signature says how it extends what it returns.
  MachineBasicBlock::const_iterator I = Def.getIterator();
  if (Src == TI.getArgReg(0) && I != MBB.begin() &&
      std::prev(I)->getOpcode() ==
          STI.getInstrInfo()->getCallFrameDestroyOpcode()) {
    --I;
    if (I == MBB.begin())
      return std::nullopt;
    const MachineInstr &Call = *std::prev(I);
    if (!Call.isCall() || Call.getNumOperands() == 0 ||
        !Call.getOperand(0).isGlobal())
      return std::nullopt;
    const auto *Callee = dyn_cast<Function>(Call.getOperand(0).getGlobal());
    if (!Callee)
      return std::nullopt;
    const auto *Ty = dyn_cast<IntegerType>(Callee->getReturnType());
    if (!Ty || Ty->getBitWidth() >= 64)
      return std::nullopt;
    if (Callee->hasRetAttribute(Attribute::SExt))
      return Extension{true, Ty->getBitWidth()};
    if (Callee->hasRetAttribute(Attribute::ZExt))
      return Extension{false, Ty->getBitWidth()};
    return std::nullopt;
  }

  // An incoming argument: a copy in the entry block, with nothing before it
  // that could have changed the register.
  if (&MBB != &MF.front())
    return std::nullopt;
  for (unsigned A = 0; A < TargetInfo::NumArgRegs; ++A) {
    if (Src != TI.getArgReg(A))
      continue;
    if (!ArgExt[A])
      return std::nullopt;
    for (const MachineInstr &MI : MBB) {
      if (&MI == &Def)
        return ArgExt[A];
      if (MI.isCall() || MI.modifiesRegister(Src, STI.getRegisterInfo()))
        return std::nullopt;
    }
  }
  return std::nullopt;
}

/// The value of a register that holds an extended value, written with the
/// instructions that perform the extension. \p In stands for the value
/// before extension, which no register holds.
const Expr *Harvester::extend(const Expr *In, Extension E) {
  auto Unary = [&](Op O, int64_t Imm = 0) {
    return Ctx.getInst(O, {In}, Imm, /*Fold=*/true);
  };
  auto Shifts = [&](Op Right) {
    const Expr *Up = Unary(Op::SLLI, 64 - E.Bits);
    return Ctx.getInst(Right, {Up}, 64 - E.Bits, /*Fold=*/true);
  };
  if (E.Signed) {
    if (E.Bits == 32)
      return Unary(Op::ADDIW);
    if (E.Bits == 16)
      return Unary(Op::SEXT_H);
    if (E.Bits == 8)
      return Unary(Op::SEXT_B);
    return Shifts(Op::SRAI);
  }
  if (E.Bits == 32)
    return Ctx.getInst(Op::ADD_UW, {In, Ctx.getConst(0)}, 0, /*Fold=*/true);
  if (E.Bits == 16)
    return Unary(Op::ZEXT_H_RV64);
  if (E.Bits <= 11)
    return Unary(Op::ANDI, (1 << E.Bits) - 1);
  return Shifts(Op::SRLI);
}

struct Harvester::State {
  DenseMap<Register, const Expr *> Memo;
  SmallVector<Register, 8> Inputs;
  SmallVector<bool, 8> Hidden;
  /// Input registers with known upper bits, and what they hold.
  SmallVector<std::pair<Register, const Expr *>, 4> Known;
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
    // The slice stops here; R is an input. If its upper bits are known, R is
    // an extension of a hidden input instead.
    if (!Def || Def->isImplicitDef())
      S.ReadsUndef = true;
    E = Ctx.getInput(S.Inputs.size());
    S.Inputs.push_back(R);
    std::optional<Extension> Ext =
        Def ? knownExtension(*Def) : std::nullopt;
    S.Hidden.push_back(Ext.has_value());
    if (Ext) {
      E = extend(E, *Ext);
      S.Known.push_back({R, E});
    }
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
  C.Hidden = S.Hidden;
  C.Available.clear();
  for (auto &[Reg, E] : S.Known) {
    C.Available.push_back(E);
    C.Inputs.push_back(Reg);
  }
  C.NumKnown = S.Known.size();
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
  DenseSet<const Expr *> Offered(C.Available.begin(), C.Available.end());
  for (MachineInstr *MI : reverse(S.Slice)) {
    if (C.Available.size() >= C.NumKnown + Opts.MaxAvailable)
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
