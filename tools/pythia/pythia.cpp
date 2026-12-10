//===- pythia.cpp - Superoptimize a RISC-V MIR file -----------------------===//
//
//   llc -mtriple=riscv64 -stop-after=finalize-isel in.ll -o in.mir
//   pythia in.mir -o out.mir
//   llc -start-after=finalize-isel out.mir -o out.s
//
//===----------------------------------------------------------------------===//

#include "pythia/Pythia.h"
#include "llvm/CodeGen/CommandFlags.h"
#include "llvm/CodeGen/MIRParser/MIRParser.h"
#include "llvm/CodeGen/MIRPrinter.h"
#include "llvm/CodeGen/MachineFunction.h"
#include "llvm/CodeGen/MachineModuleInfo.h"
#include "llvm/CodeGen/MachineModuleSlotTracker.h"
#include "llvm/CodeGen/MachineRegisterInfo.h"
#include "llvm/CodeGen/TargetSubtargetInfo.h"
#include "llvm/IR/LLVMContext.h"
#include "llvm/IR/Module.h"
#include "llvm/MC/TargetRegistry.h"
#include "llvm/Support/CommandLine.h"
#include "llvm/Support/Error.h"
#include "llvm/Support/FileSystem.h"
#include "llvm/Support/Format.h"
#include "llvm/Support/MemoryBuffer.h"
#include "llvm/Support/InitLLVM.h"
#include "llvm/Support/SourceMgr.h"
#include "llvm/Support/TargetSelect.h"
#include "llvm/Support/ToolOutputFile.h"
#include "llvm/Support/WithColor.h"
#include "llvm/Target/TargetMachine.h"
#include "llvm/TargetParser/Triple.h"

using namespace llvm;

static cl::OptionCategory PythiaCat("Pythia options");

static cl::opt<std::string> InputFilename(cl::Positional,
                                          cl::desc("<input.mir>"),
                                          cl::init("-"), cl::cat(PythiaCat));
static cl::opt<std::string> OutputFilename("o", cl::desc("Output MIR file"),
                                           cl::value_desc("filename"),
                                           cl::init("-"), cl::cat(PythiaCat));
static cl::opt<std::string>
    TargetTriple("mtriple", cl::desc("Override the target triple of the input"),
                 cl::cat(PythiaCat));
static cl::opt<unsigned>
    MaxInsts("max-insts", cl::desc("Most instructions in a replacement (0-2)"),
             cl::init(2), cl::cat(PythiaCat));
static cl::opt<unsigned>
    MaxDepth("max-depth",
             cl::desc("Longest instruction chain followed back from a root"),
             cl::init(5), cl::cat(PythiaCat));
static cl::opt<unsigned>
    SolverTimeout("solver-timeout",
                  cl::desc("Solver time limit per query, in milliseconds"),
                  cl::init(5000), cl::cat(PythiaCat));
static cl::opt<bool>
    DryRun("dry-run", cl::desc("Report replacements without applying them"),
           cl::cat(PythiaCat));
static cl::opt<bool>
    ShowRewrites("show-rewrites",
                 cl::desc("Print each replacement to stderr as LHS => RHS"),
                 cl::cat(PythiaCat));
static cl::opt<bool> Summary("summary", cl::desc("Print statistics to stderr"),
                             cl::cat(PythiaCat));
static cl::opt<bool>
    LeafStats("leaf-stats",
              cl::desc("With --summary, also count the instructions that "
                       "slices stop at"),
              cl::cat(PythiaCat));
static cl::opt<std::string>
    EvalFile("eval",
             cl::desc("Do not optimize. Instead interpret each function on the "
                      "argument vectors in this file (one per line) and print "
                      "the values it returns"),
             cl::value_desc("filename"), cl::cat(PythiaCat));
static cl::opt<bool>
    CheckMIR("check-mir",
             cl::desc("Run the machine verifier on every function afterwards"),
             cl::cat(PythiaCat));

/// Interpret a straight-line function with Pythia's semantics: slice back from
/// the value it returns in a0 to its arguments, and evaluate that on each
/// argument vector. This is how utils/isel-crosscheck.py compares the
/// semantics with what LLVM's instruction selector believes.
static void evalFunction(MachineFunction &MF, const pythia::TargetInfo &TI,
                         ArrayRef<std::vector<uint64_t>> Vectors,
                         raw_ostream &OS) {
  MachineRegisterInfo &MRI = MF.getRegInfo();
  OS << MF.getName() << ':';
  auto Unsupported = [&](const char *Why) { OS << " unsupported (" << Why << ")\n"; };

  Register Ret;
  unsigned NumRets = 0;
  for (MachineBasicBlock &MBB : MF)
    if (MBB.isReturnBlock())
      for (MachineInstr &MI : MBB)
        if (MI.isCopy() && MI.getOperand(0).getReg() == TI.getArgReg(0)) {
          Ret = MI.getOperand(1).getReg();
          ++NumRets;
        }
  if (NumRets != 1 || !Ret.isVirtual())
    return Unsupported("no single returned register");

  pythia::ExprContext Ctx;
  pythia::HarvestOptions HO;
  HO.MaxDepth = HO.MaxInsts = ~0u;
  pythia::Harvester H(MF, TI, Ctx, HO);
  pythia::Candidate C;
  MachineInstr *Def = MRI.getVRegDef(Ret);
  if (!Def || !H.harvest(*Def, C))
    return Unsupported("returned value is not modelled");

  SmallVector<unsigned, 8> ArgOf;
  for (Register In : ArrayRef<Register>(C.Inputs).take_front(C.NumLHSInputs)) {
    MachineInstr *D = MRI.getVRegDef(In);
    unsigned Arg = pythia::TargetInfo::NumArgRegs;
    if (D && D->isCopy())
      for (unsigned I = 0; I < pythia::TargetInfo::NumArgRegs; ++I)
        if (D->getOperand(1).getReg() == TI.getArgReg(I))
          Arg = I;
    if (Arg == pythia::TargetInfo::NumArgRegs)
      return Unsupported("depends on something other than its arguments");
    ArgOf.push_back(Arg);
  }
  for (const std::vector<uint64_t> &Vec : Vectors) {
    std::vector<uint64_t> In;
    for (unsigned Arg : ArgOf)
      In.push_back(Arg < Vec.size() ? Vec[Arg] : 0);
    OS << ' ' << format_hex(pythia::evaluate(C.LHS, In), 18);
  }
  OS << '\n';
}

int main(int argc, char **argv) {
  InitLLVM X(argc, argv);
  LLVMInitializeRISCVTargetInfo();
  LLVMInitializeRISCVTarget();
  LLVMInitializeRISCVTargetMC();
  LLVMInitializeRISCVAsmParser();
  LLVMInitializeRISCVAsmPrinter();

  LLVMContext Context;
  cl::parseCommandLineOptions(Context.getLibraryOptions(),
                              codegen::getToolOptions(), ArrayRef(argv, argc),
                              "Pythia: a superoptimizer for RISC-V machine IR\n");
  const cl::LibraryOptionsContext &LibOpts = Context.getLibraryOptions();
  ExitOnError ExitOnErr(std::string(argv[0]) + ": error: ");

  std::string CPU = codegen::getCPUStr(LibOpts);
  std::string TuneCPU = codegen::getTuneCPUStr(LibOpts);
  std::string Features = codegen::getFeaturesStr(LibOpts);
  auto SetFunctionAttributes = [&](Function &F) {
    codegen::setFunctionAttributes(F, CPU, Features, TuneCPU);
  };

  SMDiagnostic Err;
  std::unique_ptr<MIRParser> MIR = createMIRParserFromFile(
      InputFilename, Err, Context, SetFunctionAttributes);
  if (!MIR) {
    Err.print(argv[0], WithColor::error(errs(), argv[0]));
    return 1;
  }

  std::unique_ptr<TargetMachine> TM;
  Triple TheTriple;
  auto SetDataLayout = [&](StringRef IRTriple,
                           StringRef) -> std::optional<std::string> {
    TheTriple = Triple(TargetTriple.empty() ? IRTriple.str()
                                            : Triple::normalize(TargetTriple));
    if (TheTriple.getTriple().empty())
      ExitOnErr(createStringError("the input has no target triple; pass -mtriple"));
    TM = ExitOnErr(codegen::createTargetMachineForTriple(LibOpts, TheTriple));
    return TM->createDataLayout().getStringRepresentation();
  };
  std::unique_ptr<Module> M = MIR->parseIRModule(SetDataLayout);
  if (!M) {
    Err.print(argv[0], WithColor::error(errs(), argv[0]));
    return 1;
  }
  M->setTargetTriple(TheTriple);

  MachineModuleInfo MMI(TM.get());
  if (MIR->parseMachineFunctions(*M, MMI))
    return 1;

  pythia::Options Opts;
  Opts.Synth.MaxInsts = std::min<unsigned>(MaxInsts, 2);
  Opts.Harvest.MaxDepth = MaxDepth;
  Opts.SolverTimeoutMs = SolverTimeout;
  Opts.Rewrite = !DryRun;
  if (ShowRewrites)
    Opts.Log = &errs();
  Opts.CountLeaves = LeafStats;

  std::vector<std::vector<uint64_t>> EvalVectors;
  if (!EvalFile.empty()) {
    auto Buf = ExitOnErr(errorOrToExpected(MemoryBuffer::getFile(EvalFile)));
    SmallVector<StringRef, 64> Lines;
    Buf->getBuffer().split(Lines, '\n', -1, /*KeepEmpty=*/false);
    for (StringRef Line : Lines) {
      SmallVector<StringRef, 8> Words;
      Line.split(Words, ' ', -1, /*KeepEmpty=*/false);
      std::vector<uint64_t> Vec(Words.size());
      for (unsigned I = 0; I < Words.size(); ++I)
        if (Words[I].getAsInteger(0, Vec[I]))
          ExitOnErr(createStringError("bad number in " + EvalFile + ": " + Words[I]));
      EvalVectors.push_back(Vec);
    }
  }

  std::optional<pythia::TargetInfo> TI;
  std::unique_ptr<pythia::Superoptimizer> SO;
  for (Function &F : *M) {
    MachineFunction *MF = MMI.getMachineFunction(F);
    if (!MF)
      continue;
    if (!SO) {
      std::string Error;
      TI = pythia::TargetInfo::create(MF->getSubtarget(), Error);
      if (!TI)
        ExitOnErr(createStringError(Error));
      SO = std::make_unique<pythia::Superoptimizer>(*TI, Opts);
    }
    if (!EvalFile.empty()) {
      evalFunction(*MF, *TI, EvalVectors, outs());
      continue;
    }
    SO->runOnFunction(*MF);
    if (CheckMIR)
      MF->verify(nullptr, "after pythia", &errs(), /*AbortOnError=*/true);
  }
  if (!EvalFile.empty())
    return 0;
  if (Summary && SO)
    SO->printStats(errs());

  std::error_code EC;
  ToolOutputFile Out(OutputFilename, EC, sys::fs::OF_Text);
  if (EC)
    ExitOnErr(createStringError(EC, "cannot open " + OutputFilename));
  M->renumberMetadataForAssembly();
  printMIR(Out.os(), *M);
  for (Function &F : *M)
    if (MachineFunction *MF = MMI.getMachineFunction(F)) {
      MachineModuleSlotTracker MST(
          [&](const Function &Fn) { return MMI.getMachineFunction(Fn); }, MF);
      MST.renumberMetadataForAssembly();
      printMIR(Out.os(), MMI, *MF);
    }
  Out.keep();
  return 0;
}
