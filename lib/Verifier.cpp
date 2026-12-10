//===- Verifier.cpp - Equivalence checking with Z3 ------------------------===//

#include "pythia/Verifier.h"
#include <chrono>
#include <unordered_map>
#include <z3++.h>

using namespace pythia;

namespace {

/// The solver domain for evalOp: 64-bit Z3 bit-vector terms.
struct Z3Domain {
  using BV = z3::expr;
  using Bool = z3::expr;
  z3::context &Ctx;

  BV c(uint64_t V) { return Ctx.bv_val(V, 64); }
  BV add(BV A, BV B) { return A + B; }
  BV sub(BV A, BV B) { return A - B; }
  BV mul(BV A, BV B) { return A * B; }
  BV and_(BV A, BV B) { return A & B; }
  BV or_(BV A, BV B) { return A | B; }
  BV xor_(BV A, BV B) { return A ^ B; }
  BV not_(BV A) { return ~A; }
  BV shl(BV A, BV B) { return z3::shl(A, B); }
  BV lshr(BV A, BV B) { return z3::lshr(A, B); }
  BV ashr(BV A, BV B) { return z3::ashr(A, B); }
  BV udiv(BV A, BV B) { return z3::udiv(A, B); }
  BV urem(BV A, BV B) { return z3::urem(A, B); }
  BV sdiv(BV A, BV B) { return A / B; }
  BV srem(BV A, BV B) { return z3::srem(A, B); }
  BV mulhu(BV A, BV B) {
    return (z3::zext(A, 64) * z3::zext(B, 64)).extract(127, 64);
  }
  BV mulhs(BV A, BV B) {
    return (z3::sext(A, 64) * z3::sext(B, 64)).extract(127, 64);
  }
  BV mulhsu(BV A, BV B) {
    return (z3::sext(A, 64) * z3::zext(B, 64)).extract(127, 64);
  }
  BV sext(BV A, unsigned Bits) {
    return Bits == 64 ? A : z3::sext(A.extract(Bits - 1, 0), 64 - Bits);
  }
  BV zext(BV A, unsigned Bits) {
    return Bits == 64 ? A : z3::zext(A.extract(Bits - 1, 0), 64 - Bits);
  }
  Bool bit(BV A, unsigned I) { return A.extract(I, I) == Ctx.bv_val(1, 1); }
  BV clz(BV A, unsigned Bits) {
    // The outermost test is the most significant bit.
    BV R = c(Bits);
    for (unsigned I = 0; I < Bits; ++I)
      R = z3::ite(bit(A, I), c(Bits - 1 - I), R);
    return R;
  }
  BV ctz(BV A, unsigned Bits) {
    // The outermost test is bit 0.
    BV R = c(Bits);
    for (unsigned I = Bits; I-- > 0;)
      R = z3::ite(bit(A, I), c(I), R);
    return R;
  }
  BV popcnt(BV A, unsigned Bits) {
    BV X = zext(A, Bits);
    X = X - (z3::lshr(X, c(1)) & c(0x5555555555555555ULL));
    X = (X & c(0x3333333333333333ULL)) +
        (z3::lshr(X, c(2)) & c(0x3333333333333333ULL));
    X = (X + z3::lshr(X, c(4))) & c(0x0f0f0f0f0f0f0f0fULL);
    X = X + z3::lshr(X, c(8));
    X = X + z3::lshr(X, c(16));
    X = X + z3::lshr(X, c(32));
    return X & c(0x7f);
  }
  BV bswap(BV A) {
    BV R = A.extract(7, 0);
    for (unsigned I = 8; I < 64; I += 8)
      R = z3::concat(R, A.extract(I + 7, I));
    return R;
  }
  BV orcb(BV A) {
    auto Byte = [&](unsigned I) {
      return z3::ite(A.extract(I + 7, I) == Ctx.bv_val(0, 8),
                     Ctx.bv_val(0, 8), Ctx.bv_val(0xff, 8));
    };
    BV R = Byte(56);
    for (unsigned I = 56; I > 0; I -= 8)
      R = z3::concat(R, Byte(I - 8));
    return R;
  }
  BV brev8(BV A) {
    // Most significant output bit first: output bit 8b+p is input bit 8b+7-p.
    auto Out = [&](unsigned Bit) {
      unsigned In = (Bit & ~7u) | (7 - (Bit & 7));
      return A.extract(In, In);
    };
    BV R = Out(63);
    for (unsigned Bit = 63; Bit-- > 0;)
      R = z3::concat(R, Out(Bit));
    return R;
  }
  BV clmul(BV A, BV B) {
    BV R = c(0);
    for (unsigned I = 0; I < 64; ++I)
      R = R ^ z3::ite(bit(B, I), z3::shl(A, c(I)), c(0));
    return R;
  }
  BV clmulh(BV A, BV B) {
    BV R = c(0);
    for (unsigned I = 1; I < 64; ++I)
      R = R ^ z3::ite(bit(B, I), z3::lshr(A, c(64 - I)), c(0));
    return R;
  }
  BV clmulr(BV A, BV B) {
    BV R = c(0);
    for (unsigned I = 0; I < 64; ++I)
      R = R ^ z3::ite(bit(B, I), z3::lshr(A, c(63 - I)), c(0));
    return R;
  }
  Bool eq(BV A, BV B) { return A == B; }
  Bool ult(BV A, BV B) { return z3::ult(A, B); }
  Bool slt(BV A, BV B) { return A < B; }
  BV ite(Bool C, BV T, BV F) { return z3::ite(C, T, F); }
};

} // namespace

struct Verifier::Impl {
  z3::context Ctx;
  unsigned TimeoutMs;

  z3::expr input(unsigned I) {
    return Ctx.bv_const(("x" + std::to_string(I)).c_str(), 64);
  }

  z3::expr build(const Expr *E,
                 std::unordered_map<const Expr *, z3::expr> &Memo) {
    Z3Domain D{Ctx};
    switch (E->getKind()) {
    case Expr::Input:
      return input(E->getInputIndex());
    case Expr::Const:
      return D.c(E->getConstValue());
    case Expr::Inst:
      break;
    }
    auto It = Memo.find(E);
    if (It != Memo.end())
      return It->second;
    z3::expr Ops[2] = {D.c(0), D.c(0)};
    for (unsigned I = 0; I < E->getNumOperands(); ++I)
      Ops[I] = build(E->getOperand(I), Memo);
    z3::expr R = pythia::evalOp(D, E->getOp(), Ops, E->getImm());
    Memo.emplace(E, R);
    return R;
  }
};

Verifier::Verifier(unsigned TimeoutMs) : P(std::make_unique<Impl>()) {
  P->TimeoutMs = TimeoutMs;
}

Verifier::~Verifier() = default;

Verifier::Result Verifier::check(const Expr *A, const Expr *B,
                                 std::vector<uint64_t> *Counterexample) {
  if (A == B)
    return Equal;
  ++NumQueries;
  auto Start = std::chrono::steady_clock::now();
  Result Res = Unknown;
  try {
    std::unordered_map<const Expr *, z3::expr> Memo;
    z3::expr EA = P->build(A, Memo);
    z3::expr EB = P->build(B, Memo);
    z3::solver S(P->Ctx);
    z3::params Params(P->Ctx);
    Params.set("timeout", P->TimeoutMs);
    S.set(Params);
    S.add(EA != EB);
    switch (S.check()) {
    case z3::unsat:
      Res = Equal;
      break;
    case z3::sat: {
      Res = NotEqual;
      if (Counterexample) {
        z3::model M = S.get_model();
        unsigned N = std::max(getNumInputs(A), getNumInputs(B));
        Counterexample->assign(N, 0);
        for (unsigned I = 0; I < N; ++I)
          (*Counterexample)[I] =
              M.eval(P->input(I), /*model_completion=*/true).get_numeral_uint64();
      }
      break;
    }
    case z3::unknown:
      break;
    }
  } catch (const z3::exception &) {
    Res = Unknown;
  }
  Seconds += std::chrono::duration<double>(std::chrono::steady_clock::now() - Start).count();
  return Res;
}

uint64_t Verifier::evalOp(Op O, const uint64_t *R, int64_t Imm) {
  Z3Domain D{P->Ctx};
  z3::expr Ops[2] = {D.c(R[0]), D.c(R[1])};
  return pythia::evalOp(D, O, Ops, Imm).simplify().get_numeral_uint64();
}
