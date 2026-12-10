# Pythia

Pythia is a superoptimizer for the LLVM backend. Where Souper and Minotaur
work on LLVM IR, Pythia works on machine IR after instruction selection: it
looks at the RISC-V instructions the selector chose, and searches for a
cheaper sequence of RISC-V instructions that provably computes the same value.

It is a research prototype. It targets RV64 integer code: RV64I, M, Zba, Zbb,
Zbs, Zbkb, Zbc/Zbkc and Zicond, 91 instructions in all.

## How it works

Pythia runs on SSA machine IR, the form code has between `finalize-isel` and
PHI elimination. At that point both of LLVM's instruction selectors have
produced target instructions, values still live in virtual registers, and LLVM
can write the function to a `.mir` file and read it back.

1. **Harvest.** For each instruction, follow its operands backwards through
   the instructions Pythia models. The result is an expression over the
   values where the slice stops (arguments, loads, call results, PHIs). Some
   of those are known to be sign- or zero-extended, and the expression says
   so: narrow loads, float comparisons and conversions, and arguments and
   call results that the IR marks `signext` or `zeroext`.
2. **Cost.** The instructions that would become dead if the value were
   computed some other way are the cost to beat. Only instructions in the same
   block count, because one in another block may run less often.
3. **Synthesize.** Enumerate programs of zero, one and two instructions over
   the slice's inputs, `x0`, and intermediate values that stay alive anyway.
   Programs are compared on test inputs first; only one that matches the
   original on every test goes to the solver.
4. **Verify.** Z3 proves the candidate equal to the original for all inputs.
   RISC-V integer instructions are total and have no undefined behaviour, so
   equality is the whole condition.
5. **Rewrite.** Emit the new instructions in front of the old root, hand over
   its register, and delete what died.

The instruction semantics are written once, as a template over a value domain
(`include/pythia/Semantics.h`), and instantiated twice: as an interpreter and
as a builder of Z3 terms. The interpreter that prunes and the solver that
proves therefore cannot disagree about an instruction.

## Building

Pythia needs an LLVM build tree with the RISC-V target, and Z3.

    cmake -S . -B build -G Ninja \
      -DLLVM_DIR=<llvm-build>/lib/cmake/llvm \
      -DZ3_ROOT=<dir with include/z3++.h and lib/libz3.so>
    ninja -C build
    ninja -C build check

It is developed against LLVM `main`. LLVM's RISC-V opcode and register numbers
live in backend-private headers; Pythia looks them up by name at start-up
instead of including those headers, so it builds against an ordinary LLVM
build tree.

## Using it

    llc -mtriple=riscv64 -mattr=+m,+zba,+zbb,+zbs -O2 -stop-after=finalize-isel f.ll -o f.mir
    build/bin/pythia f.mir -o f.opt.mir --show-rewrites --summary
    llc -O2 -start-after=finalize-isel f.opt.mir -o f.s

`--show-rewrites` prints each replacement as `LHS => RHS` with the cost before
and after. `--dry-run` reports without changing anything. `--check-mir` runs
LLVM's machine verifier on the result. The instructions Pythia may use in a
replacement are those the function's subtarget features allow.

`utils/corpus-run.sh` does this for a directory of `.mir` files and totals the
effect on the final assembly.

## How the semantics are checked

The semantics are written by hand from the ISA manual, so they are checked
three ways:

- `pythia-selftest` evaluates every instruction on boundary and random
  operands with the interpreter, with the Z3 terms, and with a separate
  reference written with `APInt` at the natural bit widths.
- `utils/isel-crosscheck.py` compares against LLVM itself. For 97 small IR
  functions, `opt` constant-folds a call (the reference), while `llc` selects
  instructions and `pythia --eval` interprets them. This exercises 90 of the
  91 instructions; `ORC_B` has no IR pattern.
- The lit tests in `test/` cover harvesting, cost accounting and rewriting.

None of this runs the generated code. There is no RISC-V emulator in the
loop yet.

## First results

Measured on 2026-12-10 against LLVM `eed6d60d`, on 916 machine-IR files made
with `-mattr=+m,+zba,+zbb,+zbs,+zicond -O2`: 752 from LLVM's own RISC-V
codegen tests and 164 from compiler-rt's builtins.

- 902 files went through; the other 14 cannot be read back or finished by
  `llc` even untouched (limits of the MIR format, not of Pythia).
- 727 replacements in 8,893 functions. Every optimized file passed the machine
  verifier and the rest of the backend.
- Final assembly: 99,196 instructions before, 97,071 after (2.1% fewer). No
  file got longer; 148 got shorter. Two of LLVM's tests (`clmulr.ll`,
  `clmulh.ll`) account for most of that: with Zicond the backend emits
  `czero.eqz x, x, zero`, which is always zero, a few hundred times. Without
  them the reduction is 0.80%.
- compiler-rt builtins alone, which is ordinary C compiled by clang: 1.45%
  fewer instructions, 51 of 164 files shorter.
- The most common single replacement is a `sext.w` of a register that is
  already sign-extended. LLVM removes many of those itself in a later pass,
  so they add less to the final count than their number suggests.

Instruction count is not speed, and the LLVM tests are not normally run with
this feature set, so read these as "the approach finds real things", not as a
performance claim.

## Limits

- Replacements have at most two instructions.
- Immediates of the last instruction are solved for exactly. Immediates of
  the first come from constants related to those in the original, so the
  search is not complete.
- The cost model is a fixed table (`Ops.def`): 1 for simple instructions, 3
  for multiplies, 20 for divides. It knows nothing about a particular core.
- Loads, stores, floating point, vectors, compares-and-branches and calls are
  not modelled. Their results are inputs, of which Pythia knows at most how
  they are extended. It does not know which bits a store or a branch ignores.
- Arguments are matched to registers only for the C calling convention and
  only up to the first parameter that is not a pointer or an integer of at
  most 64 bits.
- A replacement may not read a value in a way that keeps it alive across a
  call. The check is local to the block and conservative.
- The solver gives up on many equivalences that involve 64-bit multiplication
  or division; those left-hand sides are skipped.
- One pass over each function; replacements are not re-examined.

## Layout

    include/pythia/Ops.def       the instructions Pythia knows
    include/pythia/Semantics.h   what they compute
    lib/Harvest.cpp              machine IR -> expressions
    lib/Synth.cpp                enumerative search
    lib/Verifier.cpp             equivalence checking with Z3
    lib/Pythia.cpp               driver and rewriting
    tools/pythia/                the command-line tool
    unittests/, test/, utils/    self-test, lit tests, cross-check and corpus scripts
    explore/                     scripts from the initial survey of LLVM's backends
