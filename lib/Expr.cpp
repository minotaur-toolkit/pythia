//===- Expr.cpp - Expression DAGs ----------------------------------------===//

#include "pythia/Expr.h"
#include "llvm/ADT/DenseSet.h"
#include "llvm/Support/raw_ostream.h"
#include <algorithm>

using namespace llvm;
using namespace pythia;

const Expr *ExprContext::intern(const Expr &E) {
  Key K{E.K, static_cast<unsigned>(E.O), E.Value, E.Imm, E.Operands[0], E.Operands[1]};
  auto It = Unique.find(K);
  if (It != Unique.end())
    return It->second;
  Storage.push_back(E);
  Storage.back().Id = Storage.size() - 1;
  return Unique[K] = &Storage.back();
}

const Expr *ExprContext::getInput(unsigned Index) {
  Expr E;
  E.K = Expr::Input;
  E.Value = Index;
  return intern(E);
}

const Expr *ExprContext::getConst(uint64_t Value) {
  Expr E;
  E.K = Expr::Const;
  E.Value = Value;
  return intern(E);
}

const Expr *ExprContext::getInst(Op O, ArrayRef<const Expr *> Operands,
                                 int64_t Imm, bool Fold) {
  const OpInfo &Info = getOpInfo(O);
  assert(Operands.size() == Info.NumRegs && "wrong number of operands");
  assert((Info.Imm == ImmKind::None ? Imm == 0 : isLegalImm(Info.Imm, Imm)) &&
         "immediate out of range");

  if (Fold && all_of(Operands, [](const Expr *E) { return E->isConst(); })) {
    uint64_t Vals[2] = {0, 0};
    for (unsigned I = 0; I < Operands.size(); ++I)
      Vals[I] = Operands[I]->getConstValue();
    return getConst(evalConcrete(O, Vals, Imm));
  }

  Expr E;
  E.K = Expr::Inst;
  E.O = O;
  E.Imm = Imm;
  E.NumOperands = Operands.size();
  for (unsigned I = 0; I < Operands.size(); ++I)
    E.Operands[I] = Operands[I];
  if (Info.Commutative && E.Operands[0]->getId() > E.Operands[1]->getId())
    std::swap(E.Operands[0], E.Operands[1]);
  return intern(E);
}

static uint64_t evaluateImpl(const Expr *E, ArrayRef<uint64_t> Inputs,
                             DenseMap<const Expr *, uint64_t> &Memo) {
  switch (E->getKind()) {
  case Expr::Input:
    return Inputs[E->getInputIndex()];
  case Expr::Const:
    return E->getConstValue();
  case Expr::Inst:
    break;
  }
  auto It = Memo.find(E);
  if (It != Memo.end())
    return It->second;
  uint64_t Vals[2] = {0, 0};
  for (unsigned I = 0; I < E->getNumOperands(); ++I)
    Vals[I] = evaluateImpl(E->getOperand(I), Inputs, Memo);
  uint64_t R = evalConcrete(E->getOp(), Vals, E->getImm());
  Memo[E] = R;
  return R;
}

uint64_t pythia::evaluate(const Expr *E, ArrayRef<uint64_t> Inputs) {
  DenseMap<const Expr *, uint64_t> Memo;
  return evaluateImpl(E, Inputs, Memo);
}

static void collectInstsImpl(const Expr *E, DenseSet<const Expr *> &Seen,
                             SmallVectorImpl<const Expr *> &Out) {
  if (!E->isInst() || !Seen.insert(E).second)
    return;
  for (unsigned I = 0; I < E->getNumOperands(); ++I)
    collectInstsImpl(E->getOperand(I), Seen, Out);
  Out.push_back(E);
}

void pythia::collectInsts(const Expr *E, SmallVectorImpl<const Expr *> &Out) {
  DenseSet<const Expr *> Seen;
  collectInstsImpl(E, Seen, Out);
}

unsigned pythia::getCost(const Expr *E) {
  SmallVector<const Expr *, 8> Insts;
  collectInsts(E, Insts);
  unsigned Cost = 0;
  for (const Expr *I : Insts)
    Cost += getOpInfo(I->getOp()).Cost;
  return Cost;
}

static void visitAll(const Expr *E, DenseSet<const Expr *> &Seen,
                     function_ref<void(const Expr *)> Fn) {
  if (!Seen.insert(E).second)
    return;
  for (unsigned I = 0; I < E->getNumOperands(); ++I)
    visitAll(E->getOperand(I), Seen, Fn);
  Fn(E);
}

void pythia::collectConstants(const Expr *E, SmallVectorImpl<int64_t> &Out) {
  DenseSet<const Expr *> Seen;
  visitAll(E, Seen, [&](const Expr *N) {
    if (N->isConst())
      Out.push_back(static_cast<int64_t>(N->getConstValue()));
    else if (N->isInst() && getOpInfo(N->getOp()).Imm != ImmKind::None)
      Out.push_back(N->getImm());
  });
}

unsigned pythia::getNumInputs(const Expr *E) {
  unsigned N = 0;
  DenseSet<const Expr *> Seen;
  visitAll(E, Seen, [&](const Expr *X) {
    if (X->isInput())
      N = std::max(N, X->getInputIndex() + 1);
  });
  return N;
}

static const Expr *substituteImpl(ExprContext &Ctx, const Expr *E,
                                  unsigned First, ArrayRef<const Expr *> Repl,
                                  DenseMap<const Expr *, const Expr *> &Memo) {
  if (E->isInput())
    return E->getInputIndex() >= First ? Repl[E->getInputIndex() - First] : E;
  if (!E->isInst())
    return E;
  auto It = Memo.find(E);
  if (It != Memo.end())
    return It->second;
  SmallVector<const Expr *, 2> Ops;
  for (unsigned I = 0; I < E->getNumOperands(); ++I)
    Ops.push_back(substituteImpl(Ctx, E->getOperand(I), First, Repl, Memo));
  const Expr *R = Ctx.getInst(E->getOp(), Ops, E->getImm(), /*Fold=*/false);
  Memo[E] = R;
  return R;
}

const Expr *pythia::substitute(ExprContext &Ctx, const Expr *E, unsigned First,
                               ArrayRef<const Expr *> Repl) {
  if (Repl.empty())
    return E;
  DenseMap<const Expr *, const Expr *> Memo;
  return substituteImpl(Ctx, E, First, Repl, Memo);
}

void pythia::print(raw_ostream &OS, const Expr *E) {
  switch (E->getKind()) {
  case Expr::Input:
    OS << '%' << E->getInputIndex();
    return;
  case Expr::Const:
    OS << static_cast<int64_t>(E->getConstValue());
    return;
  case Expr::Inst:
    break;
  }
  OS << '(' << getOpInfo(E->getOp()).Name;
  for (unsigned I = 0; I < E->getNumOperands(); ++I) {
    OS << ' ';
    print(OS, E->getOperand(I));
  }
  if (getOpInfo(E->getOp()).Imm != ImmKind::None)
    OS << ' ' << E->getImm();
  OS << ')';
}

std::string pythia::toString(const Expr *E) {
  std::string S;
  raw_string_ostream OS(S);
  print(OS, E);
  return S;
}
