//===- Target.h - What Pythia needs to know about the RISC-V backend -*- C++ -*-===//
//
// LLVM keeps RISC-V opcode and register numbers in backend-private headers.
// Rather than include those, Pythia resolves the instructions of Ops.def, the
// GPR register class and x0 by name at start-up.
//
//===----------------------------------------------------------------------===//

#ifndef PYTHIA_TARGET_H
#define PYTHIA_TARGET_H

#include "pythia/Semantics.h"
#include "llvm/ADT/DenseMap.h"
#include "llvm/CodeGen/Register.h"
#include "llvm/CodeGen/TargetRegisterInfo.h"
#include "llvm/MC/MCRegister.h"
#include <optional>
#include <string>

namespace llvm {
class MachineFunction;
class MachineRegisterInfo;
class TargetSubtargetInfo;
} // namespace llvm

namespace pythia {

/// A register known to hold the low \p Bits bits of some value, sign- or
/// zero-extended to 64 bits.
struct Extension {
  bool Signed;
  unsigned Bits;
};

class TargetInfo {
public:
  /// Fails (returning a message) if the subtarget is not RV64 or LLVM does not
  /// know one of the instructions in Ops.def.
  static std::optional<TargetInfo> create(const llvm::TargetSubtargetInfo &STI,
                                          std::string &Error);

  std::optional<Op> getOp(unsigned LLVMOpcode) const {
    auto It = ToOp.find(LLVMOpcode);
    if (It == ToOp.end())
      return std::nullopt;
    return It->second;
  }
  unsigned getLLVMOpcode(Op O) const { return ToLLVM[static_cast<unsigned>(O)]; }

  /// For an instruction Pythia does not model but whose result has known
  /// upper bits: narrow loads, float comparisons and conversions.
  std::optional<Extension> getResultExtension(unsigned LLVMOpcode) const {
    auto It = ResultExt.find(LLVMOpcode);
    if (It == ResultExt.end())
      return std::nullopt;
    return It->second;
  }

  llvm::MCRegister getX0() const { return X0; }
  /// The register that carries integer argument \p I (a0..a7); a0 also
  /// carries the return value.
  llvm::MCRegister getArgReg(unsigned I) const { return ArgRegs[I]; }
  static constexpr unsigned NumArgRegs = 8;
  const llvm::TargetRegisterClass *getGPR() const { return GPR; }
  /// True if \p R is a virtual register that holds a full 64-bit GPR value.
  bool isGPR(llvm::Register R, const llvm::MachineRegisterInfo &MRI) const;

  /// The FeatureBits the subtarget of \p MF provides.
  static unsigned getFeatures(const llvm::MachineFunction &MF);

private:
  llvm::DenseMap<unsigned, Op> ToOp;
  llvm::DenseMap<unsigned, Extension> ResultExt;
  unsigned ToLLVM[NumOps] = {};
  llvm::MCRegister X0;
  llvm::MCRegister ArgRegs[NumArgRegs];
  const llvm::TargetRegisterClass *GPR = nullptr;
};

} // namespace pythia

#endif
