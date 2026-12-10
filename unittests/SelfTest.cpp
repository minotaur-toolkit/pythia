//===- SelfTest.cpp - Checks that need no MIR -----------------------------===//
//
// 1. Every instruction's semantics, three ways: the interpreter, the solver's
//    terms, and a reference written separately with APInt at the natural bit
//    widths. All three must agree on boundary and random operands.
// 2. The verifier proves known equivalences and refutes known differences.
// 3. The synthesizer finds a few textbook replacements, and respects the
//    feature set and the cost bound.
//
//===----------------------------------------------------------------------===//

#include "pythia/Synth.h"
#include "pythia/Verifier.h"
#include "llvm/ADT/APInt.h"
#include "llvm/Support/Format.h"
#include "llvm/Support/raw_ostream.h"
#include <random>

using namespace llvm;
using namespace pythia;

static unsigned Failures = 0;
static uint64_t NumCases = 0, NumSolverCases = 0;

#define CHECK(Cond)                                                            \
  do {                                                                         \
    if (!(Cond)) {                                                             \
      errs() << __FILE__ << ":" << __LINE__ << ": check failed: " #Cond "\n";  \
      ++Failures;                                                              \
    }                                                                          \
  } while (false)

/// The value of an instruction, written with APInt and without reference to
/// evalOp. 32-bit instructions really compute on 32-bit integers here.
static uint64_t reference(Op O, uint64_t A, uint64_t B, int64_t Imm) {
  APInt X(64, A), Y(64, B), I(64, static_cast<uint64_t>(Imm));
  APInt XW = X.trunc(32), YW = Y.trunc(32), IW = I.trunc(32);
  auto S = [](const APInt &N) { return N.sext(64).getZExtValue(); };
  auto Z = [](const APInt &N) { return N.zext(64).getZExtValue(); };
  auto V = [](const APInt &N) { return N.getZExtValue(); };
  unsigned SB = B & 63, SBW = B & 31, SI = static_cast<unsigned>(Imm) & 63;
  bool Ovf = X.isMinSignedValue() && Y.isAllOnes();
  bool OvfW = XW.isMinSignedValue() && YW.isAllOnes();
  APInt XU = XW.zext(64);

  switch (O) {
  case Op::ADD:   return V(X + Y);
  case Op::SUB:   return V(X - Y);
  case Op::AND:   return V(X & Y);
  case Op::OR:    return V(X | Y);
  case Op::XOR:   return V(X ^ Y);
  case Op::SLL:   return V(X.shl(SB));
  case Op::SRL:   return V(X.lshr(SB));
  case Op::SRA:   return V(X.ashr(SB));
  case Op::SLT:   return X.slt(Y);
  case Op::SLTU:  return X.ult(Y);
  case Op::ADDW:  return S(XW + YW);
  case Op::SUBW:  return S(XW - YW);
  case Op::SLLW:  return S(XW.shl(SBW));
  case Op::SRLW:  return S(XW.lshr(SBW));
  case Op::SRAW:  return S(XW.ashr(SBW));
  case Op::ADDI:  return V(X + I);
  case Op::ANDI:  return V(X & I);
  case Op::ORI:   return V(X | I);
  case Op::XORI:  return V(X ^ I);
  case Op::SLTI:  return X.slt(I);
  case Op::SLTIU: return X.ult(I);
  case Op::ADDIW: return S(XW + IW);
  case Op::SLLI:  return V(X.shl(SI));
  case Op::SRLI:  return V(X.lshr(SI));
  case Op::SRAI:  return V(X.ashr(SI));
  case Op::SLLIW: return S(XW.shl(SI));
  case Op::SRLIW: return S(XW.lshr(SI));
  case Op::SRAIW: return S(XW.ashr(SI));
  case Op::LUI:   return S(APInt(32, (static_cast<uint64_t>(Imm) << 12) & 0xffffffffULL));
  case Op::MUL:    return V(X * Y);
  case Op::MULH:   return V((X.sext(128) * Y.sext(128)).lshr(64).trunc(64));
  case Op::MULHSU: return V((X.sext(128) * Y.zext(128)).lshr(64).trunc(64));
  case Op::MULHU:  return V((X.zext(128) * Y.zext(128)).lshr(64).trunc(64));
  case Op::MULW:   return S(XW * YW);
  case Op::DIV:    return Y.isZero() ? ~0ULL : Ovf ? A : V(X.sdiv(Y));
  case Op::DIVU:   return Y.isZero() ? ~0ULL : V(X.udiv(Y));
  case Op::REM:    return Y.isZero() ? A : Ovf ? 0 : V(X.srem(Y));
  case Op::REMU:   return Y.isZero() ? A : V(X.urem(Y));
  case Op::DIVW:   return YW.isZero() ? ~0ULL : OvfW ? S(XW) : S(XW.sdiv(YW));
  case Op::DIVUW:  return YW.isZero() ? ~0ULL : S(XW.udiv(YW));
  case Op::REMW:   return YW.isZero() ? S(XW) : OvfW ? 0 : S(XW.srem(YW));
  case Op::REMUW:  return YW.isZero() ? S(XW) : S(XW.urem(YW));
  case Op::SH1ADD:    return V(X.shl(1) + Y);
  case Op::SH2ADD:    return V(X.shl(2) + Y);
  case Op::SH3ADD:    return V(X.shl(3) + Y);
  case Op::ADD_UW:    return V(XU + Y);
  case Op::SH1ADD_UW: return V(XU.shl(1) + Y);
  case Op::SH2ADD_UW: return V(XU.shl(2) + Y);
  case Op::SH3ADD_UW: return V(XU.shl(3) + Y);
  case Op::SLLI_UW:   return V(XU.shl(SI));
  case Op::ANDN: return V(X & ~Y);
  case Op::ORN:  return V(X | ~Y);
  case Op::XNOR: return V(~(X ^ Y));
  case Op::MAX:  return V(APIntOps::smax(X, Y));
  case Op::MAXU: return V(APIntOps::umax(X, Y));
  case Op::MIN:  return V(APIntOps::smin(X, Y));
  case Op::MINU: return V(APIntOps::umin(X, Y));
  case Op::ROL:   return V(X.rotl(SB));
  case Op::ROR:   return V(X.rotr(SB));
  case Op::ROLW:  return S(XW.rotl(SBW));
  case Op::RORW:  return S(XW.rotr(SBW));
  case Op::RORI:  return V(X.rotr(SI));
  case Op::RORIW: return S(XW.rotr(SI));
  case Op::CLZ:   return X.countl_zero();
  case Op::CLZW:  return XW.countl_zero();
  case Op::CTZ:   return X.countr_zero();
  case Op::CTZW:  return XW.countr_zero();
  case Op::CPOP:  return X.popcount();
  case Op::CPOPW: return XW.popcount();
  case Op::SEXT_B:      return S(X.trunc(8));
  case Op::SEXT_H:      return S(X.trunc(16));
  case Op::ZEXT_H_RV64: return Z(X.trunc(16));
  case Op::ORC_B: {
    uint64_t R = 0;
    for (unsigned Byte = 0; Byte < 8; ++Byte)
      if (!X.extractBits(8, Byte * 8).isZero())
        R |= 0xffULL << (Byte * 8);
    return R;
  }
  case Op::REV8_RV64: return V(X.byteSwap());
  case Op::PACK:  return V(Y.trunc(32).zext(64).shl(32) | XU);
  case Op::PACKH: return Z(Y.trunc(8).zext(16).shl(8) | X.trunc(8).zext(16));
  case Op::PACKW: return S(Y.trunc(16).zext(32).shl(16) | X.trunc(16).zext(32));
  case Op::BREV8: {
    APInt R(64, 0);
    for (unsigned Byte = 0; Byte < 8; ++Byte)
      R.insertBits(X.extractBits(8, Byte * 8).reverseBits(), Byte * 8);
    return V(R);
  }
  // The full 128-bit carry-less product, sliced three ways.
  case Op::CLMUL:  return V(APIntOps::clmul(X.zext(128), Y.zext(128)).trunc(64));
  case Op::CLMULH: return V(APIntOps::clmul(X.zext(128), Y.zext(128)).lshr(64).trunc(64));
  case Op::CLMULR: return V(APIntOps::clmul(X.zext(128), Y.zext(128)).lshr(63).trunc(64));
  case Op::BCLR:  X.clearBit(SB); return V(X);
  case Op::BEXT:  return X[SB];
  case Op::BINV:  X.flipBit(SB); return V(X);
  case Op::BSET:  X.setBit(SB); return V(X);
  case Op::BCLRI: X.clearBit(SI); return V(X);
  case Op::BEXTI: return X[SI];
  case Op::BINVI: X.flipBit(SI); return V(X);
  case Op::BSETI: X.setBit(SI); return V(X);
  case Op::CZERO_EQZ: return Y.isZero() ? 0 : A;
  case Op::CZERO_NEZ: return Y.isZero() ? A : 0;
  case Op::NumOps: break;
  }
  return 0;
}

static void testSemantics() {
  const uint64_t Corner[] = {0, 1, 2, 3, 7, 8, 31, 32, 33, 63, 64, 65, 0x7f,
                             0x80, 0xff, 0x100, 0x7fff, 0x8000, 0xffff,
                             0x7fffffffULL, 0x80000000ULL, 0xffffffffULL,
                             0x100000000ULL, 0xffffffff80000000ULL,
                             0xffffffff7fffffffULL, 0x8000000000000000ULL,
                             0x7fffffffffffffffULL, ~0ULL, ~1ULL,
                             0x00ff00ff00ff00ffULL, 0x0100000000000001ULL};
  std::mt19937_64 Rng(42);
  Verifier Z(1000);
  for (unsigned I = 0; I != NumOps; ++I) {
    Op O = static_cast<Op>(I);
    const OpInfo &Info = getOpInfo(O);
    std::vector<int64_t> Imms = {0};
    if (Info.Imm != ImmKind::None) {
      Imms = {immMin(Info.Imm), immMax(Info.Imm), immMax(Info.Imm) / 2, 1};
      for (int N = 0; N < 4; ++N)
        Imms.push_back(immMin(Info.Imm) +
                       static_cast<int64_t>(Rng() % (immMax(Info.Imm) - immMin(Info.Imm) + 1)));
    }
    // The solver is slower than the other two, so it sees every eleventh case.
    unsigned Mismatch = 0, Count = 0;
    auto Test = [&](uint64_t A, uint64_t B, int64_t Imm) {
      uint64_t R[2] = {A, B};
      uint64_t Got = evalConcrete(O, R, Imm);
      bool UseSolver = Count++ % 11 == 0;
      ++NumCases;
      NumSolverCases += UseSolver;
      if (Got != reference(O, A, B, Imm) || (UseSolver && Got != Z.evalOp(O, R, Imm)))
        if (Mismatch++ == 0)
          errs() << Info.Name << "(" << format_hex(A, 18) << ", "
                 << format_hex(B, 18) << ", " << Imm << ") disagrees\n";
    };
    for (int64_t Imm : Imms) {
      for (uint64_t A : Corner)
        for (uint64_t B : Corner)
          Test(A, B, Imm);
      for (int N = 0; N < 2000; ++N)
        Test(Rng(), N % 4 == 0 ? Rng() % 70 : Rng(), Imm);
    }
    CHECK(Mismatch == 0);
  }
}

static void testVerifier() {
  ExprContext Ctx;
  Verifier V(5000);
  const Expr *A = Ctx.getInput(0), *B = Ctx.getInput(1);
  auto Inst = [&](Op O, std::initializer_list<const Expr *> Ops, int64_t Imm = 0) {
    return Ctx.getInst(O, ArrayRef<const Expr *>(Ops.begin(), Ops.size()), Imm, false);
  };

  CHECK(V.check(Inst(Op::SH1ADD, {A, B}),
                Inst(Op::ADD, {Inst(Op::SLLI, {A}, 1), B})) == Verifier::Equal);
  CHECK(V.check(Inst(Op::ZEXT_H_RV64, {A}),
                Inst(Op::SRLI, {Inst(Op::SLLI, {A}, 48)}, 48)) == Verifier::Equal);
  CHECK(V.check(Inst(Op::CPOPW, {A}), Inst(Op::CPOP, {Inst(Op::SLLI_UW, {A}, 0)})) ==
        Verifier::Equal);
  CHECK(V.check(Inst(Op::REV8_RV64, {Inst(Op::REV8_RV64, {A})}), A) == Verifier::Equal);

  std::vector<uint64_t> Cex;
  const Expr *L = Inst(Op::SUB, {A, B}), *R = Inst(Op::SUB, {B, A});
  CHECK(V.check(L, R, &Cex) == Verifier::NotEqual);
  CHECK(Cex.size() == 2 && evaluate(L, Cex) != evaluate(R, Cex));
  // sext.w is not a no-op.
  CHECK(V.check(Inst(Op::ADDIW, {A}, 0), A) == Verifier::NotEqual);
}

static void testSynthesis() {
  ExprContext Ctx;
  Verifier V(5000);
  Synthesizer Synth(Ctx, V, SynthOptions());
  const Expr *A = Ctx.getInput(0), *B = Ctx.getInput(1);
  auto Inst = [&](Op O, std::initializer_list<const Expr *> Ops, int64_t Imm = 0) {
    return Ctx.getInst(O, ArrayRef<const Expr *>(Ops.begin(), Ops.size()), Imm, true);
  };
  auto Expect = [&](const Expr *LHS, unsigned Cost, unsigned Features,
                    const char *Want, int Line) {
    const Expr *RHS = Synth.synthesize(LHS, getNumInputs(LHS), Cost, Features);
    std::string Got = RHS ? toString(RHS) : "none";
    if (Got != Want) {
      errs() << __FILE__ << ":" << Line << ": " << toString(LHS) << " gave "
             << Got << ", expected " << Want << "\n";
      ++Failures;
    }
    if (RHS) {
      CHECK(getCost(RHS) < Cost);
      CHECK(V.check(LHS, RHS) == Verifier::Equal);
    }
  };
  unsigned All = F_M | F_Zba | F_Zbb | F_Zbs | F_Zicond;
#define EXPECT_RHS(LHS, Cost, Features, Want) Expect(LHS, Cost, Features, Want, __LINE__)

  // An existing value.
  EXPECT_RHS(Inst(Op::XOR, {Inst(Op::XOR, {A, B}), B}), 2, F_I, "%0");
  EXPECT_RHS(Inst(Op::SUB, {A, A}), 1, F_I, "0");
  // Two instructions become one.
  EXPECT_RHS(Inst(Op::ANDI, {Inst(Op::ANDI, {A}, 255)}, 15), 2, F_I, "(ANDI %0 15)");
  EXPECT_RHS(Inst(Op::SLLI, {Inst(Op::SRLI, {A}, 3)}, 3), 2, F_I, "(ANDI %0 -8)");
  EXPECT_RHS(Inst(Op::ADDIW, {Inst(Op::ADDW, {A, B})}, 0), 2, F_I, "(ADDW %0 %1)");
  EXPECT_RHS(Inst(Op::ADDI, {Inst(Op::ADDI, {A}, 100)}, -30), 2, F_I, "(ADDI %0 70)");
  // Constants fold, and are materialized from x0.
  EXPECT_RHS(Inst(Op::ADDI, {Inst(Op::ADDI, {Ctx.getConst(0)}, 5)}, 7), 2, F_I,
             "(ADDI 0 12)");
  // Extensions change what is possible.
  const Expr *ZextH = Inst(Op::SRLI, {Inst(Op::SLLI, {A}, 48)}, 48);
  EXPECT_RHS(ZextH, 2, F_I, "none");
  EXPECT_RHS(ZextH, 2, All, "(ZEXT_H_RV64 %0)");
  const Expr *Sh3Add = Inst(Op::ADD, {Inst(Op::SLLI, {A}, 3), B});
  EXPECT_RHS(Sh3Add, 2, F_I, "none");
  EXPECT_RHS(Sh3Add, 2, All, "(SH3ADD %0 %1)");
  // Three instructions become two.
  EXPECT_RHS(Inst(Op::AND, {Inst(Op::XORI, {A}, -1), Inst(Op::ADDI, {A}, -1)}), 3, All,
             "(ANDN (ADDI %0 -1) %0)");
  EXPECT_RHS(Inst(Op::SRLI, {Inst(Op::SLLI, {Inst(Op::ADD, {A, B})}, 32)}, 32), 3, All,
             "(ADD_UW (ADD %0 %1) 0)");
  // A multiply is worth two simple instructions, not one more.
  EXPECT_RHS(Inst(Op::MUL, {A, Inst(Op::ADDI, {Ctx.getConst(0)}, 9)}), 4, All,
             "(SH3ADD %0 %0)");
  // Nothing is cheaper than free.
  EXPECT_RHS(Inst(Op::ADD, {A, B}), 1, All, "none");
  // The bound is the cost of what dies, not of the whole expression.
  EXPECT_RHS(Inst(Op::ANDI, {Inst(Op::ANDI, {A}, 255)}, 15), 1, F_I, "none");
#undef EXPECT_RHS

  // A value that stays alive can be read for free: here the inner ADDW has
  // another user, so only the sign extension dies, and it is redundant.
  const Expr *Sum = Inst(Op::ADDW, {A, B});
  const Expr *Avail[] = {Sum};
  const Expr *Redundant = Inst(Op::ADDIW, {Sum}, 0);
  const Expr *RHS = Synth.synthesize(Redundant, 2, 1, F_I, Avail);
  CHECK(RHS && RHS->isInput() && RHS->getInputIndex() == 2);
  CHECK(Synth.synthesize(Redundant, 2, 1, F_I) == nullptr);

  // A register with known upper bits: %0 is hidden, and the register is the
  // available value zext8(%0). Masking it again is redundant. A replacement
  // can read the register (%1) but never the hidden input itself.
  const Expr *Byte = Inst(Op::ANDI, {A}, 255);
  const Expr *Known[] = {Byte};
  const bool Hidden[] = {true};
  RHS = Synth.synthesize(Inst(Op::ANDI, {Byte}, 255), 1, 1, F_I, Known, Hidden);
  CHECK(RHS && RHS->isInput() && RHS->getInputIndex() == 1);
  // sext.b of a zero-extended byte is not free, and x itself is off limits.
  RHS = Synth.synthesize(Inst(Op::SEXT_B, {Byte}), 1, 2, All, Known, Hidden);
  CHECK(RHS && toString(RHS) == "(SEXT_B %1)");
  // (x & 255) >> 8 is zero whatever x is.
  RHS = Synth.synthesize(Inst(Op::SRLI, {Byte}, 8), 1, 1, F_I, Known, Hidden);
  CHECK(RHS && RHS->isZero());

  // Extensions that share instructions: Zbkb alone provides the rotates and
  // pack, but not zext.h, which is then a packw with x0.
  const Expr *ZextH2 = Inst(Op::SRLI, {Inst(Op::SLLI, {A}, 48)}, 48);
  RHS = Synth.synthesize(ZextH2, 1, 2, F_Zbkb);
  CHECK(RHS && toString(RHS) == "(PACKW %0 0)");
  const Expr *Rot = Inst(Op::OR, {Inst(Op::SLLI, {A}, 13), Inst(Op::SRLI, {A}, 51)});
  RHS = Synth.synthesize(Rot, 1, 3, F_Zbkb);
  CHECK(RHS && toString(RHS) == "(RORI %0 51)");
  CHECK(Synth.synthesize(Rot, 1, 3, F_Zba | F_Zbs) == nullptr);
}

int main() {
  testSemantics();
  testVerifier();
  testSynthesis();
  if (Failures) {
    errs() << Failures << " check(s) failed\n";
    return 1;
  }
  outs() << "pythia-selftest: all checks passed (" << NumCases
         << " instruction evaluations, " << NumSolverCases
         << " also through the solver)\n";
  return 0;
}
