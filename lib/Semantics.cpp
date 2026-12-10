//===- Semantics.cpp - Instruction table ----------------------------------===//

#include "pythia/Semantics.h"

using namespace pythia;

static const OpInfo Table[] = {
#define PYTHIA_OP(Name, NumRegs, ImmK, Feat, Cost, Commutative)                \
  {#Name, NumRegs, ImmKind::ImmK, F_##Feat, Cost, Commutative != 0},
#include "pythia/Ops.def"
};

const OpInfo &pythia::getOpInfo(Op O) {
  assert(O < Op::NumOps);
  return Table[static_cast<unsigned>(O)];
}

int64_t pythia::immMin(ImmKind K) {
  return K == ImmKind::SImm12 ? -2048 : 0;
}

int64_t pythia::immMax(ImmKind K) {
  switch (K) {
  case ImmKind::None:   return -1;
  case ImmKind::SImm12: return 2047;
  case ImmKind::Shamt6: return 63;
  case ImmKind::Shamt5: return 31;
  case ImmKind::UImm20: return 0xfffff;
  }
  return -1;
}
