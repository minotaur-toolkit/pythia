//===- Semantics.h - RISC-V instruction semantics ----------------*- C++ -*-===//
//
// The meaning of every instruction in Ops.def, written once as a template
// over a value domain. Instantiated with ConcreteDomain it is an interpreter;
// instantiated with the Z3 domain (Verifier.cpp) it builds bit-vector terms.
// Keeping one definition means the interpreter that prunes candidates and the
// solver that proves them cannot disagree about an instruction.
//
// Everything is RV64: all values are 64 bits wide.
//
//===----------------------------------------------------------------------===//

#ifndef PYTHIA_SEMANTICS_H
#define PYTHIA_SEMANTICS_H

#include <cassert>
#include <cstdint>

namespace pythia {

enum class Op : uint8_t {
#define PYTHIA_OP(Name, NumRegs, Imm, Feature, Cost, Commutative) Name,
#include "pythia/Ops.def"
  NumOps
};

constexpr unsigned NumOps = static_cast<unsigned>(Op::NumOps);

enum class ImmKind : uint8_t {
  None,
  SImm12, // [-2048, 2047]
  Shamt6, // [0, 63]
  Shamt5, // [0, 31]
  UImm20, // [0, 0xfffff], the operand of LUI
};

/// Subtarget features, as a bit mask.
enum FeatureBits : unsigned {
  F_I = 0, // base ISA, always present
  F_M = 1u << 0,
  F_Zba = 1u << 1,
  F_Zbb = 1u << 2,
  F_Zbs = 1u << 3,
  F_Zicond = 1u << 4,
  F_Zbkb = 1u << 5,
  F_Zbc = 1u << 6,
  F_Zbkc = 1u << 7,
  // Instructions that more than one extension provides.
  F_Zbb_Zbkb = F_Zbb | F_Zbkb,
  F_Zbc_Zbkc = F_Zbc | F_Zbkc,
};

struct OpInfo {
  const char *Name;
  uint8_t NumRegs;
  ImmKind Imm;
  unsigned Feature; // FeatureBits, any one of which provides it; or F_I
  uint8_t Cost;
  bool Commutative;
};

const OpInfo &getOpInfo(Op O);

/// Can \p O be used on a subtarget with \p Features?
inline bool isAvailable(Op O, unsigned Features) {
  unsigned F = getOpInfo(O).Feature;
  return F == F_I || (F & Features) != 0;
}

/// Inclusive range of legal values for an immediate kind.
int64_t immMin(ImmKind K);
int64_t immMax(ImmKind K);
inline bool isLegalImm(ImmKind K, int64_t V) {
  return K != ImmKind::None && V >= immMin(K) && V <= immMax(K);
}

/// The interpreter domain: 64-bit values are uint64_t. The operations follow
/// SMT-LIB's bit-vector semantics exactly (including shifts by >= 64 and
/// division by zero) so that they agree with the Z3 domain on every input.
struct ConcreteDomain {
  using BV = uint64_t;
  using Bool = bool;

  BV c(uint64_t V) { return V; }
  BV add(BV A, BV B) { return A + B; }
  BV sub(BV A, BV B) { return A - B; }
  BV mul(BV A, BV B) { return A * B; }
  BV and_(BV A, BV B) { return A & B; }
  BV or_(BV A, BV B) { return A | B; }
  BV xor_(BV A, BV B) { return A ^ B; }
  BV not_(BV A) { return ~A; }
  BV shl(BV A, BV B) { return B >= 64 ? 0 : A << B; }
  BV lshr(BV A, BV B) { return B >= 64 ? 0 : A >> B; }
  BV ashr(BV A, BV B) {
    return static_cast<uint64_t>(static_cast<int64_t>(A) >> (B >= 64 ? 63 : B));
  }
  BV udiv(BV A, BV B) { return B == 0 ? ~0ULL : A / B; }
  BV urem(BV A, BV B) { return B == 0 ? A : A % B; }
  BV sdiv(BV A, BV B) {
    int64_t SA = static_cast<int64_t>(A), SB = static_cast<int64_t>(B);
    if (SB == 0)
      return SA < 0 ? 1 : ~0ULL;
    if (SA == INT64_MIN && SB == -1)
      return A;
    return static_cast<uint64_t>(SA / SB);
  }
  BV srem(BV A, BV B) {
    int64_t SA = static_cast<int64_t>(A), SB = static_cast<int64_t>(B);
    if (SB == 0)
      return A;
    if (SA == INT64_MIN && SB == -1)
      return 0;
    return static_cast<uint64_t>(SA % SB);
  }
  BV mulhu(BV A, BV B) {
    return static_cast<uint64_t>(
        (static_cast<unsigned __int128>(A) * static_cast<unsigned __int128>(B)) >> 64);
  }
  BV mulhs(BV A, BV B) {
    return static_cast<uint64_t>(
        (static_cast<__int128>(static_cast<int64_t>(A)) *
         static_cast<__int128>(static_cast<int64_t>(B))) >> 64);
  }
  /// High half of signed A times unsigned B.
  BV mulhsu(BV A, BV B) {
    return static_cast<uint64_t>(
        (static_cast<__int128>(static_cast<int64_t>(A)) *
         static_cast<__int128>(static_cast<unsigned __int128>(B))) >> 64);
  }
  /// Sign- / zero-extend the low \p Bits bits to 64.
  BV sext(BV A, unsigned Bits) {
    unsigned S = 64 - Bits;
    return static_cast<uint64_t>(static_cast<int64_t>(A << S) >> S);
  }
  BV zext(BV A, unsigned Bits) { return Bits == 64 ? A : A & ((1ULL << Bits) - 1); }
  /// Leading / trailing zeros and population count of the low \p Bits bits.
  /// clz and ctz return \p Bits when those bits are all zero.
  BV clz(BV A, unsigned Bits) {
    A = zext(A, Bits);
    return A == 0 ? Bits : static_cast<unsigned>(__builtin_clzll(A)) - (64 - Bits);
  }
  BV ctz(BV A, unsigned Bits) {
    A = zext(A, Bits);
    return A == 0 ? Bits : static_cast<unsigned>(__builtin_ctzll(A));
  }
  BV popcnt(BV A, unsigned Bits) {
    return static_cast<unsigned>(__builtin_popcountll(zext(A, Bits)));
  }
  BV bswap(BV A) { return __builtin_bswap64(A); }
  /// Each byte becomes 0xff if it is nonzero and 0x00 otherwise.
  BV orcb(BV A) {
    uint64_t R = 0;
    for (unsigned I = 0; I < 64; I += 8)
      if ((A >> I) & 0xff)
        R |= 0xffULL << I;
    return R;
  }
  /// Reverse the bits within each byte.
  BV brev8(BV A) {
    uint64_t R = 0;
    for (unsigned I = 0; I < 64; ++I)
      if ((A >> I) & 1)
        R |= 1ULL << ((I & ~7u) | (7 - (I & 7)));
    return R;
  }
  /// Carry-less product of A and B: bits 63..0, 127..64 and 126..63.
  BV clmul(BV A, BV B) {
    uint64_t R = 0;
    for (unsigned I = 0; I < 64; ++I)
      if ((B >> I) & 1)
        R ^= A << I;
    return R;
  }
  BV clmulh(BV A, BV B) {
    uint64_t R = 0;
    for (unsigned I = 1; I < 64; ++I)
      if ((B >> I) & 1)
        R ^= A >> (64 - I);
    return R;
  }
  BV clmulr(BV A, BV B) {
    uint64_t R = 0;
    for (unsigned I = 0; I < 64; ++I)
      if ((B >> I) & 1)
        R ^= A >> (63 - I);
    return R;
  }
  Bool eq(BV A, BV B) { return A == B; }
  Bool ult(BV A, BV B) { return A < B; }
  Bool slt(BV A, BV B) { return static_cast<int64_t>(A) < static_cast<int64_t>(B); }
  BV ite(Bool C, BV T, BV F) { return C ? T : F; }
};

/// The value an instruction computes. \p R holds its register operands in
/// operand order and \p Imm its immediate, both as the instruction sees them
/// in MIR. Semantics follow the RISC-V unprivileged specification.
template <class D>
typename D::BV evalOp(D &Dom, Op O, const typename D::BV *R, int64_t Imm) {
  using BV = typename D::BV;
  auto C = [&](uint64_t V) { return Dom.c(V); };
  auto SX32 = [&](BV V) { return Dom.sext(V, 32); };
  auto ZX32 = [&](BV V) { return Dom.zext(V, 32); };
  auto Amt6 = [&](BV V) { return Dom.and_(V, C(63)); };
  auto Amt5 = [&](BV V) { return Dom.and_(V, C(31)); };
  auto Bit = [&](typename D::Bool B) { return Dom.ite(B, C(1), C(0)); };
  auto IsZero = [&](BV V) { return Dom.eq(V, C(0)); };
  // x rotated left by S, where S is already reduced modulo 64.
  auto Rotl64 = [&](BV X, BV S) {
    return Dom.or_(Dom.shl(X, S), Dom.lshr(X, Amt6(Dom.sub(C(64), S))));
  };
  auto Rotr64 = [&](BV X, BV S) {
    return Dom.or_(Dom.lshr(X, S), Dom.shl(X, Amt6(Dom.sub(C(64), S))));
  };
  // The low 32 bits of X rotated by S (already modulo 32), sign-extended.
  auto Rotl32 = [&](BV X, BV S) {
    BV L = ZX32(X);
    return SX32(Dom.or_(Dom.shl(L, S), Dom.lshr(L, Amt5(Dom.sub(C(32), S)))));
  };
  auto Rotr32 = [&](BV X, BV S) {
    BV L = ZX32(X);
    return SX32(Dom.or_(Dom.lshr(L, S), Dom.shl(L, Amt5(Dom.sub(C(32), S)))));
  };
  auto OneHot = [&](BV S) { return Dom.shl(C(1), Amt6(S)); };
  const BV I = C(static_cast<uint64_t>(Imm));

  switch (O) {
  case Op::ADD:   return Dom.add(R[0], R[1]);
  case Op::SUB:   return Dom.sub(R[0], R[1]);
  case Op::AND:   return Dom.and_(R[0], R[1]);
  case Op::OR:    return Dom.or_(R[0], R[1]);
  case Op::XOR:   return Dom.xor_(R[0], R[1]);
  case Op::SLL:   return Dom.shl(R[0], Amt6(R[1]));
  case Op::SRL:   return Dom.lshr(R[0], Amt6(R[1]));
  case Op::SRA:   return Dom.ashr(R[0], Amt6(R[1]));
  case Op::SLT:   return Bit(Dom.slt(R[0], R[1]));
  case Op::SLTU:  return Bit(Dom.ult(R[0], R[1]));
  case Op::ADDW:  return SX32(Dom.add(R[0], R[1]));
  case Op::SUBW:  return SX32(Dom.sub(R[0], R[1]));
  case Op::SLLW:  return SX32(Dom.shl(R[0], Amt5(R[1])));
  case Op::SRLW:  return SX32(Dom.lshr(ZX32(R[0]), Amt5(R[1])));
  case Op::SRAW:  return Dom.ashr(SX32(R[0]), Amt5(R[1]));

  case Op::ADDI:  return Dom.add(R[0], I);
  case Op::ANDI:  return Dom.and_(R[0], I);
  case Op::ORI:   return Dom.or_(R[0], I);
  case Op::XORI:  return Dom.xor_(R[0], I);
  case Op::SLTI:  return Bit(Dom.slt(R[0], I));
  case Op::SLTIU: return Bit(Dom.ult(R[0], I));
  case Op::ADDIW: return SX32(Dom.add(R[0], I));
  case Op::SLLI:  return Dom.shl(R[0], I);
  case Op::SRLI:  return Dom.lshr(R[0], I);
  case Op::SRAI:  return Dom.ashr(R[0], I);
  case Op::SLLIW: return SX32(Dom.shl(R[0], I));
  case Op::SRLIW: return SX32(Dom.lshr(ZX32(R[0]), I));
  case Op::SRAIW: return Dom.ashr(SX32(R[0]), I);
  case Op::LUI:
    return Dom.sext(C((static_cast<uint64_t>(Imm) & 0xfffff) << 12), 32);

  case Op::MUL:    return Dom.mul(R[0], R[1]);
  case Op::MULH:   return Dom.mulhs(R[0], R[1]);
  case Op::MULHSU: return Dom.mulhsu(R[0], R[1]);
  case Op::MULHU:  return Dom.mulhu(R[0], R[1]);
  case Op::MULW:   return SX32(Dom.mul(R[0], R[1]));
  // Division never traps: x/0 is all ones, x%0 is x, and the signed overflow
  // case MIN/-1 yields MIN with remainder 0.
  case Op::DIV:
    return Dom.ite(IsZero(R[1]), C(~0ULL), Dom.sdiv(R[0], R[1]));
  case Op::DIVU:
    return Dom.ite(IsZero(R[1]), C(~0ULL), Dom.udiv(R[0], R[1]));
  case Op::REM:
    return Dom.ite(IsZero(R[1]), R[0], Dom.srem(R[0], R[1]));
  case Op::REMU:
    return Dom.ite(IsZero(R[1]), R[0], Dom.urem(R[0], R[1]));
  case Op::DIVW: {
    BV A = SX32(R[0]), B = SX32(R[1]);
    return Dom.ite(IsZero(B), C(~0ULL), SX32(Dom.sdiv(A, B)));
  }
  case Op::DIVUW: {
    BV A = ZX32(R[0]), B = ZX32(R[1]);
    return Dom.ite(IsZero(B), C(~0ULL), SX32(Dom.udiv(A, B)));
  }
  case Op::REMW: {
    BV A = SX32(R[0]), B = SX32(R[1]);
    return Dom.ite(IsZero(B), A, SX32(Dom.srem(A, B)));
  }
  case Op::REMUW: {
    BV A = ZX32(R[0]), B = ZX32(R[1]);
    return Dom.ite(IsZero(B), SX32(A), SX32(Dom.urem(A, B)));
  }

  case Op::SH1ADD:    return Dom.add(Dom.shl(R[0], C(1)), R[1]);
  case Op::SH2ADD:    return Dom.add(Dom.shl(R[0], C(2)), R[1]);
  case Op::SH3ADD:    return Dom.add(Dom.shl(R[0], C(3)), R[1]);
  case Op::ADD_UW:    return Dom.add(ZX32(R[0]), R[1]);
  case Op::SH1ADD_UW: return Dom.add(Dom.shl(ZX32(R[0]), C(1)), R[1]);
  case Op::SH2ADD_UW: return Dom.add(Dom.shl(ZX32(R[0]), C(2)), R[1]);
  case Op::SH3ADD_UW: return Dom.add(Dom.shl(ZX32(R[0]), C(3)), R[1]);
  case Op::SLLI_UW:   return Dom.shl(ZX32(R[0]), I);

  case Op::ANDN: return Dom.and_(R[0], Dom.not_(R[1]));
  case Op::ORN:  return Dom.or_(R[0], Dom.not_(R[1]));
  case Op::XNOR: return Dom.not_(Dom.xor_(R[0], R[1]));
  case Op::MAX:  return Dom.ite(Dom.slt(R[0], R[1]), R[1], R[0]);
  case Op::MAXU: return Dom.ite(Dom.ult(R[0], R[1]), R[1], R[0]);
  case Op::MIN:  return Dom.ite(Dom.slt(R[0], R[1]), R[0], R[1]);
  case Op::MINU: return Dom.ite(Dom.ult(R[0], R[1]), R[0], R[1]);
  case Op::ROL:   return Rotl64(R[0], Amt6(R[1]));
  case Op::ROR:   return Rotr64(R[0], Amt6(R[1]));
  case Op::ROLW:  return Rotl32(R[0], Amt5(R[1]));
  case Op::RORW:  return Rotr32(R[0], Amt5(R[1]));
  case Op::RORI:  return Rotr64(R[0], I);
  case Op::RORIW: return Rotr32(R[0], I);
  case Op::CLZ:   return Dom.clz(R[0], 64);
  case Op::CLZW:  return Dom.clz(R[0], 32);
  case Op::CTZ:   return Dom.ctz(R[0], 64);
  case Op::CTZW:  return Dom.ctz(R[0], 32);
  case Op::CPOP:  return Dom.popcnt(R[0], 64);
  case Op::CPOPW: return Dom.popcnt(R[0], 32);
  case Op::SEXT_B:      return Dom.sext(R[0], 8);
  case Op::SEXT_H:      return Dom.sext(R[0], 16);
  case Op::ZEXT_H_RV64: return Dom.zext(R[0], 16);
  case Op::ORC_B:       return Dom.orcb(R[0]);
  case Op::REV8_RV64:   return Dom.bswap(R[0]);

  case Op::PACK:
    return Dom.or_(ZX32(R[0]), Dom.shl(R[1], C(32)));
  case Op::PACKH:
    return Dom.or_(Dom.zext(R[0], 8), Dom.shl(Dom.zext(R[1], 8), C(8)));
  case Op::PACKW:
    return SX32(Dom.or_(Dom.zext(R[0], 16), Dom.shl(Dom.zext(R[1], 16), C(16))));
  case Op::BREV8:  return Dom.brev8(R[0]);
  case Op::CLMUL:  return Dom.clmul(R[0], R[1]);
  case Op::CLMULH: return Dom.clmulh(R[0], R[1]);
  case Op::CLMULR: return Dom.clmulr(R[0], R[1]);

  case Op::BCLR:  return Dom.and_(R[0], Dom.not_(OneHot(R[1])));
  case Op::BEXT:  return Dom.and_(Dom.lshr(R[0], Amt6(R[1])), C(1));
  case Op::BINV:  return Dom.xor_(R[0], OneHot(R[1]));
  case Op::BSET:  return Dom.or_(R[0], OneHot(R[1]));
  case Op::BCLRI: return Dom.and_(R[0], Dom.not_(OneHot(I)));
  case Op::BEXTI: return Dom.and_(Dom.lshr(R[0], I), C(1));
  case Op::BINVI: return Dom.xor_(R[0], OneHot(I));
  case Op::BSETI: return Dom.or_(R[0], OneHot(I));

  case Op::CZERO_EQZ: return Dom.ite(IsZero(R[1]), C(0), R[0]);
  case Op::CZERO_NEZ: return Dom.ite(IsZero(R[1]), R[0], C(0));

  case Op::NumOps:
    break;
  }
  assert(false && "unknown op");
  return C(0);
}

/// Interpret one instruction on concrete operands.
inline uint64_t evalConcrete(Op O, const uint64_t *R, int64_t Imm) {
  ConcreteDomain D;
  return evalOp(D, O, R, Imm);
}

} // namespace pythia

#endif
