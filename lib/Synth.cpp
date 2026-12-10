//===- Synth.cpp - Enumerative synthesis ----------------------------------===//

#include "pythia/Synth.h"
#include "llvm/ADT/DenseSet.h"
#include "llvm/ADT/STLFunctionalExtras.h"
#include "llvm/Support/MathExtras.h"
#include <algorithm>
#include <unordered_set>

using namespace llvm;
using namespace pythia;

namespace {

uint64_t nextRandom(uint64_t &State) {
  // SplitMix64.
  uint64_t Z = (State += 0x9e3779b97f4a7c15ULL);
  Z = (Z ^ (Z >> 30)) * 0xbf58476d1ce4e5b9ULL;
  Z = (Z ^ (Z >> 27)) * 0x94d049bb133111ebULL;
  return Z ^ (Z >> 31);
}

/// A random 64-bit value, biased towards the shapes that expose differences
/// between integer programs: boundary values, small values, sign-extended
/// 32-bit values, sparse and dense bit patterns. \p Special holds values of
/// particular interest; half the time one of them is used, sometimes with
/// random upper bits so that 32-bit instructions see it too.
uint64_t randomValue(uint64_t &State, ArrayRef<uint64_t> Special) {
  uint64_t R = nextRandom(State);
  switch (nextRandom(State) % 10) {
  case 0:
  case 1:
  case 2:
    return Special[R % Special.size()];
  case 3:
  case 4:
    return (Special[R % Special.size()] & 0xffffffffULL) |
           (nextRandom(State) << 32);
  case 5:
    return R >> (nextRandom(State) % 64);
  case 6:
    return static_cast<uint64_t>(SignExtend64<32>(R));
  case 7:
    return R & nextRandom(State);
  case 8:
    return 1ULL << (R % 64);
  default:
    return R;
  }
}

enum class Verdict { Accept, Reject, Restart };

/// One enumerated value: an input, x0, or an instruction over earlier values.
struct Val {
  enum KindTy : uint8_t { Input, Zero, Inst } Kind;
  Op O = Op::NumOps;
  int A = -1, B = -1; // operand value numbers; A is the input index for Input
  int64_t Imm = 0;
  unsigned Cost = 0;
};

class Search {
public:
  /// \p Tests assign a value to each of \p NumInputs inputs; the search may
  /// read every input except those marked in \p Hidden.
  Search(ExprContext &Ctx, const Expr *LHS, unsigned NumInputs,
         ArrayRef<bool> Hidden, unsigned Budget, unsigned Features,
         unsigned MaxInsts, const std::vector<std::vector<uint64_t>> &Tests)
      : Ctx(Ctx), NumInputs(NumInputs), Budget(Budget), Features(Features),
        MaxInsts(MaxInsts), K(Tests.size()), Seen(16, SigHash{this}, SigEq{this}) {
    Target.resize(K);
    for (unsigned T = 0; T < K; ++T)
      Target[T] = evaluate(LHS, Tests[T]);

    for (unsigned I = 0; I < NumInputs; ++I) {
      if (I < Hidden.size() && Hidden[I])
        continue;
      for (unsigned T = 0; T < K; ++T)
        Sigs.push_back(Tests[T][I]);
      Vals.push_back({Val::Input, Op::NumOps, static_cast<int>(I), -1, 0, 0});
      Seen.insert(Vals.size() - 1);
    }
    Sigs.insert(Sigs.end(), K, 0);
    Vals.push_back({Val::Zero, Op::NumOps, -1, -1, 0, 0});
    Seen.insert(Vals.size() - 1);
    NumLeaves = Vals.size();

    buildImmediatePools(LHS);
  }

  /// Enumerate programs in order of size, handing each that matches the
  /// target on all tests to \p Check. Stops at the first Accept or Restart.
  Verdict run(function_ref<Verdict(const Expr *)> Check);

private:
  struct SigHash {
    const Search *S;
    size_t operator()(unsigned V) const {
      uint64_t H = 0xcbf29ce484222325ULL;
      const uint64_t *P = S->sig(V);
      for (unsigned T = 0; T < S->K; ++T)
        H = (H ^ P[T]) * 0x100000001b3ULL + (H >> 29);
      return H;
    }
  };
  struct SigEq {
    const Search *S;
    bool operator()(unsigned A, unsigned B) const {
      return std::equal(S->sig(A), S->sig(A) + S->K, S->sig(B));
    }
  };

  const uint64_t *sig(unsigned V) const { return &Sigs[size_t(V) * K]; }

  bool enabled(Op O) const { return isAvailable(O, Features); }

  ArrayRef<int64_t> pool(ImmKind Kind) const {
    switch (Kind) {
    case ImmKind::SImm12: return SImm12Pool;
    case ImmKind::Shamt6: return Shamt6Pool;
    case ImmKind::Shamt5: return Shamt5Pool;
    case ImmKind::UImm20: return UImm20Pool;
    case ImmKind::None:   break;
    }
    return {};
  }

  void buildImmediatePools(const Expr *LHS);

  /// Does O applied to values A and B (-1 if absent) hit the target on every
  /// test? Gives up at the first test that differs.
  bool matches(Op O, int A, int B, int64_t Imm) const {
    const uint64_t *SA = A >= 0 ? sig(A) : nullptr;
    const uint64_t *SB = B >= 0 ? sig(B) : nullptr;
    for (unsigned T = 0; T < K; ++T) {
      uint64_t R[2] = {SA ? SA[T] : 0, SB ? SB[T] : 0};
      if (evalConcrete(O, R, Imm) != Target[T])
        return false;
    }
    return true;
  }

  unsigned costOf(Op O, int A, int B) const {
    unsigned C = getOpInfo(O).Cost;
    if (A >= 0)
      C += Vals[A].Cost;
    if (B >= 0 && B != A)
      C += Vals[B].Cost;
    return C;
  }

  const Expr *toExpr(int V) {
    const Val &X = Vals[V];
    if (X.Kind == Val::Input)
      return Ctx.getInput(X.A);
    if (X.Kind == Val::Zero)
      return Ctx.getConst(0);
    return toExpr(X.O, X.A, X.B, X.Imm);
  }
  const Expr *toExpr(Op O, int A, int B, int64_t Imm) {
    SmallVector<const Expr *, 2> Operands;
    if (A >= 0)
      Operands.push_back(toExpr(A));
    if (B >= 0)
      Operands.push_back(toExpr(B));
    return Ctx.getInst(O, Operands, Imm, /*Fold=*/false);
  }

  /// A program that matches the target on all tests. Programs made only of
  /// unit-cost instructions are checked at once, since nothing found later
  /// can be cheaper; others wait until the enumeration is done.
  /// Returns false once the search should stop.
  bool candidate(Op O, int A, int B, int64_t Imm, unsigned Level) {
    unsigned Cost = costOf(O, A, B);
    if (Cost >= Budget)
      return true;
    const Expr *E = toExpr(O, A, B, Imm);
    if (Cost > Level) {
      Deferred.push_back({Cost, E});
      return true;
    }
    Result = Check(E);
    return Result == Verdict::Reject;
  }

  /// Try O(A, B, Imm) as the last instruction of a program.
  bool tryLast(Op O, int A, int B, int64_t Imm, unsigned Level) {
    if (!matches(O, A, B, Imm))
      return true;
    return candidate(O, A, B, Imm, Level);
  }

  /// Record O(A, B, Imm) as a value later instructions can use, unless a
  /// value with the same behaviour on the tests already exists.
  void addValue(Op O, int A, int B, int64_t Imm) {
    size_t Base = Sigs.size();
    Sigs.resize(Base + K);
    const uint64_t *SA = A >= 0 ? sig(A) : nullptr;
    const uint64_t *SB = B >= 0 ? sig(B) : nullptr;
    for (unsigned T = 0; T < K; ++T) {
      uint64_t R[2] = {SA ? SA[T] : 0, SB ? SB[T] : 0};
      Sigs[Base + T] = evalConcrete(O, R, Imm);
    }
    Vals.push_back({Val::Inst, O, A, B, Imm, costOf(O, A, B)});
    if (!Seen.insert(Vals.size() - 1).second) {
      Vals.pop_back();
      Sigs.resize(Base);
    }
  }

  /// Try every register-immediate instruction on value A as the last
  /// instruction, with the immediate chosen to fit the target.
  bool tryLastWithImm(int A, unsigned Level);

  ExprContext &Ctx;
  unsigned NumInputs, Budget, Features, MaxInsts, K;
  std::vector<uint64_t> Target;
  std::vector<Val> Vals;
  std::vector<uint64_t> Sigs; // K results per value
  std::unordered_set<unsigned, SigHash, SigEq> Seen;
  unsigned NumLeaves = 0;
  std::vector<int64_t> SImm12Pool, Shamt6Pool, Shamt5Pool, UImm20Pool;
  std::vector<std::pair<unsigned, const Expr *>> Deferred;
  function_ref<Verdict(const Expr *)> Check = nullptr;
  Verdict Result = Verdict::Reject;
};

void Search::buildImmediatePools(const Expr *LHS) {
  for (int64_t S = 0; S < 64; ++S)
    Shamt6Pool.push_back(S);
  for (int64_t S = 0; S < 32; ++S)
    Shamt5Pool.push_back(S);

  // Twelve-bit immediates: a few generally useful ones, plus values derived
  // from the constants of the left-hand side.
  std::vector<int64_t> Wide = {1,  -1, 2,  -2, 3,   4,   -4,  7,    8,    -8,
                               15, 16, 31, 32, 63,  64,  127, 255,  -256, 1023,
                               2047, -2048};
  SmallVector<int64_t, 8> Consts;
  collectConstants(LHS, Consts);
  for (int64_t C : Consts) {
    uint64_t U = static_cast<uint64_t>(C);
    for (uint64_t D : {U, 0 - U, ~U, U + 1, U - 1, 0 - U - 1, 1 - U})
      Wide.push_back(static_cast<int64_t>(D));
    if (C > 0 && C < 64) {
      uint64_t Bit = 1ULL << C;
      for (uint64_t D : {Bit, Bit - 1, 0 - Bit, 64 - U, 32 - U})
        Wide.push_back(static_cast<int64_t>(D));
    }
    UImm20Pool.push_back((U >> 12) & 0xfffff);
    UImm20Pool.push_back(((U + 0x800) >> 12) & 0xfffff);
  }
  for (int64_t W : Wide)
    if (isLegalImm(ImmKind::SImm12, W))
      SImm12Pool.push_back(W);
  for (std::vector<int64_t> *P : {&SImm12Pool, &UImm20Pool}) {
    std::sort(P->begin(), P->end());
    P->erase(std::unique(P->begin(), P->end()), P->end());
  }
}

bool Search::tryLastWithImm(int A, unsigned Level) {
  const uint64_t *SA = sig(A);
  auto Try = [&](Op O, int64_t Imm) {
    if (!enabled(O) || !isLegalImm(getOpInfo(O).Imm, Imm))
      return true;
    return tryLast(O, A, -1, Imm, Level);
  };

  // An immediate that the first test determines.
  if (!Try(Op::ADDI, static_cast<int64_t>(Target[0] - SA[0])) ||
      !Try(Op::ADDIW, SignExtend64<32>(Target[0] - SA[0])) ||
      !Try(Op::XORI, static_cast<int64_t>(Target[0] ^ SA[0])))
    return false;

  // ANDI and ORI: collect the bits the immediate must and must not have, and
  // take the smallest immediate with that shape. A 12-bit immediate is
  // sign-extended, so bits 11 and up are all equal.
  auto Fit = [](uint64_t MustSet) {
    uint64_t Low = MustSet & 0x7ff;
    return static_cast<int64_t>((MustSet >> 11) ? (Low | ~0x7ffULL) : Low);
  };
  uint64_t AndSet = 0, AndClear = 0, OrSet = 0;
  for (unsigned T = 0; T < K; ++T) {
    AndSet |= Target[T];
    AndClear |= SA[T] & ~Target[T];
    OrSet |= Target[T] & ~SA[T];
  }
  if (!(AndSet & AndClear) && !Try(Op::ANDI, Fit(AndSet)))
    return false;
  if (!Try(Op::ORI, Fit(OrSet)))
    return false;

  // Everything else: try each immediate in the pool. For shift amounts the
  // pool is every legal value.
  for (unsigned I = 0; I != NumOps; ++I) {
    Op O = static_cast<Op>(I);
    const OpInfo &Info = getOpInfo(O);
    if (Info.NumRegs != 1 || Info.Imm == ImmKind::None || !enabled(O))
      continue;
    if (O == Op::ADDI || O == Op::ADDIW || O == Op::XORI || O == Op::ANDI ||
        O == Op::ORI)
      continue;
    for (int64_t Imm : pool(Info.Imm))
      if (!tryLast(O, A, -1, Imm, Level))
        return false;
  }
  return true;
}

Verdict Search::run(function_ref<Verdict(const Expr *)> CheckFn) {
  Check = CheckFn;
  Result = Verdict::Reject;

  // No new instruction: the target is an input or zero.
  for (unsigned V = 0; V < NumLeaves; ++V)
    if (std::equal(Target.begin(), Target.end(), sig(V))) {
      Result = Check(toExpr(V));
      if (Result != Verdict::Reject)
        return Result;
    }

  // Every instruction costs at least 1 and the total must stay below Budget.
  unsigned MaxLevel = std::min(MaxInsts, Budget ? Budget - 1 : 0);
  if (MaxLevel == 0)
    return Verdict::Reject;

  // One instruction over the leaves. Each is tried as a complete program,
  // and, if a second instruction is allowed, recorded as a value for it.
  bool KeepValues = MaxLevel >= 2;
  for (unsigned I = 0; I != NumOps; ++I) {
    Op O = static_cast<Op>(I);
    const OpInfo &Info = getOpInfo(O);
    if (!enabled(O) || Info.Cost >= Budget)
      continue;
    if (Info.NumRegs == 0) {
      for (int64_t Imm : pool(Info.Imm)) {
        if (!tryLast(O, -1, -1, Imm, 1))
          return Result;
        if (KeepValues)
          addValue(O, -1, -1, Imm);
      }
    } else if (Info.NumRegs == 1) {
      for (unsigned A = 0; A < NumLeaves; ++A) {
        if (Info.Imm == ImmKind::None) {
          if (!tryLast(O, A, -1, 0, 1))
            return Result;
          if (KeepValues)
            addValue(O, A, -1, 0);
        } else if (KeepValues) {
          for (int64_t Imm : pool(Info.Imm))
            addValue(O, A, -1, Imm);
        }
      }
    } else {
      for (unsigned A = 0; A < NumLeaves; ++A)
        for (unsigned B = 0; B < NumLeaves; ++B) {
          if (Info.Commutative && B < A)
            continue;
          if (!tryLast(O, A, B, 0, 1))
            return Result;
          if (KeepValues)
            addValue(O, A, B, 0);
        }
    }
  }
  for (unsigned A = 0; A < NumLeaves; ++A)
    if (!tryLastWithImm(A, 1))
      return Result;

  // A second instruction that uses a one-instruction value.
  unsigned End = Vals.size();
  for (unsigned A = NumLeaves; MaxLevel >= 2 && A < End; ++A) {
    if (Vals[A].Cost + 1 >= Budget)
      continue;
    for (unsigned I = 0; I != NumOps; ++I) {
      Op O = static_cast<Op>(I);
      const OpInfo &Info = getOpInfo(O);
      if (!enabled(O) || Vals[A].Cost + Info.Cost >= Budget)
        continue;
      if (Info.NumRegs == 1 && Info.Imm == ImmKind::None) {
        if (!tryLast(O, A, -1, 0, 2))
          return Result;
      } else if (Info.NumRegs == 2) {
        if (!tryLast(O, A, A, 0, 2))
          return Result;
        for (unsigned B = 0; B < NumLeaves; ++B) {
          if (!tryLast(O, A, B, 0, 2))
            return Result;
          if (!Info.Commutative && !tryLast(O, B, A, 0, 2))
            return Result;
        }
      }
    }
    if (!tryLastWithImm(A, 2))
      return Result;
  }

  // Programs with an expensive instruction, cheapest first.
  std::stable_sort(Deferred.begin(), Deferred.end(),
                   [](const auto &X, const auto &Y) { return X.first < Y.first; });
  for (auto &[Cost, E] : Deferred) {
    Result = Check(E);
    if (Result != Verdict::Reject)
      return Result;
  }
  return Verdict::Reject;
}

/// Spell instructions the way the backend does, so that later passes and the
/// assembler recognize them: sext.w is ADDIW x, 0; zext.w is ADD_UW x, x0;
/// a single set bit is BSET(I) on x0.
const Expr *canonicalize(ExprContext &Ctx, const Expr *E) {
  if (!E->isInst())
    return E;
  SmallVector<const Expr *, 2> Ops;
  for (unsigned I = 0; I < E->getNumOperands(); ++I)
    Ops.push_back(canonicalize(Ctx, E->getOperand(I)));
  Op O = E->getOp();
  int64_t Imm = E->getImm();
  if (O == Op::ADDW && (Ops[0]->isZero() || Ops[1]->isZero()))
    return Ctx.getInst(Op::ADDIW, {Ops[0]->isZero() ? Ops[1] : Ops[0]}, 0, false);
  if (O == Op::SLLI_UW && Imm == 0)
    return Ctx.getInst(Op::ADD_UW, {Ops[0], Ctx.getConst(0)}, 0, false);
  if (O == Op::BINV && Ops[0]->isZero())
    O = Op::BSET;
  if (O == Op::BINVI && Ops[0]->isZero())
    O = Op::BSETI;
  return Ctx.getInst(O, Ops, Imm, false);
}

} // namespace

const Expr *Synthesizer::synthesize(const Expr *LHS, unsigned NumInputs,
                                    unsigned LHSCost, unsigned Features,
                                    ArrayRef<const Expr *> Available,
                                    ArrayRef<bool> Hidden) {
  ++Stats.Queries;
  assert(getNumInputs(LHS) <= NumInputs && "LHS uses an input it does not have");
  auto Key = std::make_tuple(LHS, NumInputs, LHSCost, Features,
                             std::vector<const Expr *>(Available.begin(), Available.end()),
                             std::vector<bool>(Hidden.begin(), Hidden.end()));
  auto It = Cache.find(Key);
  if (It != Cache.end()) {
    ++Stats.CacheHits;
    return It->second;
  }
  const Expr *&Slot = Cache[Key];
  Slot = nullptr;

  unsigned Readable = NumInputs - llvm::count(Hidden, true);
  if (LHSCost == 0 || Readable > Opts.MaxInputs)
    return nullptr;
  // Leaves beyond the limit are dropped. Registers with known upper bits come
  // first and then the nearest live values, so those are the ones kept.
  Available = Available.take_front(Opts.MaxInputs - Readable);
  unsigned NumLeaves = NumInputs + Available.size();
  // A test vector holds the inputs followed by the available values, which
  // makes the latter look like ordinary inputs to the search.
  auto Extend = [&](std::vector<uint64_t> In) {
    In.resize(NumInputs);
    for (const Expr *A : Available)
      In.push_back(evaluate(A, ArrayRef<uint64_t>(In).take_front(NumInputs)));
    return In;
  };
  // What a candidate computes in terms of the inputs alone.
  auto Expand = [&](const Expr *RHS) {
    return substitute(Ctx, RHS, NumInputs, Available);
  };

  // Test inputs: boundary values and the constants of the left-hand side
  // (and their neighbours) are mixed in with random ones.
  std::vector<uint64_t> Special = {0, 1, 2, ~0ULL, ~1ULL, 1ULL << 63, ~0ULL >> 1,
                                   0x7fffffffULL, 0x80000000ULL, 0xffffffffULL,
                                   0x100000000ULL, 0xffffffff80000000ULL,
                                   0xff, 0x80, 0xffff, 0x8000, 31, 32, 63, 64,
                                   0x5555555555555555ULL, 0xaaaaaaaaaaaaaaaaULL};
  SmallVector<int64_t, 8> Consts;
  collectConstants(LHS, Consts);
  for (int64_t C : Consts) {
    uint64_t U = static_cast<uint64_t>(C);
    for (uint64_t Base : {U, 0 - U, ~U})
      for (uint64_t D : {~0ULL, 0ULL, 1ULL})
        Special.push_back(Base + D);
  }

  auto RandomInput = [&] {
    std::vector<uint64_t> In(NumInputs);
    for (uint64_t &X : In)
      X = randomValue(RngState, Special);
    return Extend(In);
  };
  std::vector<std::vector<uint64_t>> Tests;
  // The first tests decide most comparisons, so make them fully random.
  for (unsigned T = 0; T < 2; ++T) {
    std::vector<uint64_t> In(NumInputs);
    for (uint64_t &X : In)
      X = nextRandom(RngState);
    Tests.push_back(Extend(In));
  }
  Tests.push_back(Extend(std::vector<uint64_t>(NumInputs, 0)));
  Tests.push_back(Extend(std::vector<uint64_t>(NumInputs, ~0ULL)));
  while (Tests.size() < Opts.NumTests)
    Tests.push_back(RandomInput());

  DenseSet<const Expr *> GaveUp;
  unsigned NumUnknown = 0;
  const Expr *Found = nullptr;
  for (unsigned Attempt = 0; Attempt <= Opts.MaxRestarts; ++Attempt) {
    Search S(Ctx, LHS, NumLeaves, Hidden, LHSCost, Features, Opts.MaxInsts,
             Tests);
    Verdict Res = S.run([&](const Expr *RHS) {
      if (GaveUp.count(RHS))
        return Verdict::Reject;
      for (unsigned T = 0; T < Opts.NumExtraTests; ++T) {
        std::vector<uint64_t> In = RandomInput();
        if (evaluate(LHS, In) != evaluate(RHS, In)) {
          Tests.push_back(In);
          return Verdict::Restart;
        }
      }
      std::vector<uint64_t> Cex;
      switch (V.check(LHS, Expand(RHS), &Cex)) {
      case Verifier::Equal: {
        // Prefer the canonical spelling, but only if it is proved as well.
        const Expr *Canon = canonicalize(Ctx, RHS);
        Found = Canon != RHS && getCost(Canon) <= getCost(RHS) &&
                        V.check(LHS, Expand(Canon)) == Verifier::Equal
                    ? Canon
                    : RHS;
        return Verdict::Accept;
      }
      case Verifier::NotEqual:
        ++Stats.Refuted;
        Tests.push_back(Extend(Cex));
        return Verdict::Restart;
      case Verifier::Unknown:
        ++Stats.Unknown;
        GaveUp.insert(RHS);
        // Accept with nothing found ends the search.
        return ++NumUnknown >= Opts.MaxUnknown ? Verdict::Accept
                                               : Verdict::Reject;
      }
      return Verdict::Reject;
    });
    if (Res != Verdict::Restart)
      break;
    ++Stats.Restarts;
  }

  if (Found)
    ++Stats.Found;
  Slot = Found;
  return Found;
}
