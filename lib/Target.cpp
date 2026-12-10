//===- Target.cpp - RISC-V backend lookups --------------------------------===//

#include "pythia/Target.h"
#include "llvm/ADT/StringMap.h"
#include "llvm/CodeGen/MachineFunction.h"
#include "llvm/CodeGen/MachineRegisterInfo.h"
#include "llvm/CodeGen/TargetInstrInfo.h"
#include "llvm/CodeGen/TargetRegisterInfo.h"
#include "llvm/CodeGen/TargetSubtargetInfo.h"

using namespace llvm;
using namespace pythia;

std::optional<TargetInfo> TargetInfo::create(const TargetSubtargetInfo &STI,
                                             std::string &Error) {
  if (!STI.getTargetTriple().isRISCV64()) {
    Error = "only riscv64 is supported";
    return std::nullopt;
  }
  TargetInfo TI;
  const TargetInstrInfo &TII = *STI.getInstrInfo();
  const TargetRegisterInfo &TRI = *STI.getRegisterInfo();

  StringMap<unsigned> ByName;
  for (unsigned Opc = 0, E = TII.getNumOpcodes(); Opc != E; ++Opc)
    ByName[TII.getName(Opc)] = Opc;
  for (unsigned I = 0; I != NumOps; ++I) {
    const char *Name = getOpInfo(static_cast<Op>(I)).Name;
    auto It = ByName.find(Name);
    if (It == ByName.end()) {
      Error = std::string("LLVM has no RISC-V instruction named ") + Name;
      return std::nullopt;
    }
    TI.ToLLVM[I] = It->second;
    TI.ToOp[It->second] = static_cast<Op>(I);
  }

  for (unsigned R = 1, E = TRI.getNumRegs(); R != E; ++R) {
    StringRef Name = TRI.getName(R);
    unsigned N;
    if (!Name.consume_front("X") || Name.getAsInteger(10, N))
      continue;
    if (N == 0)
      TI.X0 = MCRegister(R);
    else if (N >= 10 && N < 10 + NumArgRegs)
      TI.ArgRegs[N - 10] = MCRegister(R);
  }
  for (const TargetRegisterClass &RC : TRI.regclasses())
    if (StringRef(TRI.getRegClassName(&RC)) == "GPR")
      TI.GPR = &RC;
  if (!TI.X0 || !TI.GPR || !all_of(TI.ArgRegs, [](MCRegister R) { return R.isValid(); })) {
    Error = "cannot find the X registers or register class GPR";
    return std::nullopt;
  }
  return TI;
}

bool TargetInfo::isGPR(Register R, const MachineRegisterInfo &MRI) const {
  if (!R.isVirtual())
    return false;
  const TargetRegisterClass *RC = MRI.getRegClassOrNull(R);
  return RC && GPR->hasSubClassEq(RC);
}

unsigned TargetInfo::getFeatures(const MachineFunction &MF) {
  const TargetSubtargetInfo &STI = MF.getSubtarget();
  unsigned F = F_I;
  if (STI.checkFeatures("+m"))
    F |= F_M;
  if (STI.checkFeatures("+zba"))
    F |= F_Zba;
  if (STI.checkFeatures("+zbb"))
    F |= F_Zbb;
  if (STI.checkFeatures("+zbs"))
    F |= F_Zbs;
  if (STI.checkFeatures("+zicond"))
    F |= F_Zicond;
  return F;
}
