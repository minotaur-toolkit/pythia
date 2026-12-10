#!/bin/bash
# usage: stages.sh <file.ll> <outdir>   -- dump each backend stage for AArch64 (SDAG + GISel), RV64 and x86-64
B=${LLVM_BIN:?set LLVM_BIN to the directory containing llc}
IN=$1; O=$2; mkdir -p $O
# AArch64, SelectionDAG path
$B/llc -mtriple=aarch64 -O2 $IN -stop-after=finalize-isel -o $O/a64.sdag.isel.mir
$B/llc -mtriple=aarch64 -O2 $IN -stop-after=peephole-opt  -o $O/a64.sdag.ssaopt.mir
$B/llc -mtriple=aarch64 -O2 $IN -o $O/a64.sdag.s
# AArch64, GlobalISel path
$B/llc -mtriple=aarch64 -O2 -global-isel -global-isel-abort=1 $IN -stop-after=ir-translator -o $O/a64.gisel.0-irtranslator.mir
$B/llc -mtriple=aarch64 -O2 -global-isel -global-isel-abort=1 $IN -stop-after=aarch64-prelegalizer-combiner -o $O/a64.gisel.1-precombine.mir
$B/llc -mtriple=aarch64 -O2 -global-isel -global-isel-abort=1 $IN -stop-after=legalizer -o $O/a64.gisel.2-legalized.mir
$B/llc -mtriple=aarch64 -O2 -global-isel -global-isel-abort=1 $IN -stop-after=instruction-select -o $O/a64.gisel.3-selected.mir
$B/llc -mtriple=aarch64 -O2 -global-isel -global-isel-abort=1 $IN -o $O/a64.gisel.s
# RV64 (+Zba,Zbb,Zbs) and x86-64, SelectionDAG path
$B/llc -mtriple=riscv64 -mattr=+m,+zba,+zbb,+zbs -O2 $IN -stop-after=finalize-isel -o $O/rv64.sdag.isel.mir
$B/llc -mtriple=riscv64 -mattr=+m,+zba,+zbb,+zbs -O2 $IN -o $O/rv64.sdag.s
$B/llc -mtriple=x86_64 -mattr=+bmi,+bmi2 -O2 $IN -stop-after=finalize-isel -o $O/x64.sdag.isel.mir
$B/llc -mtriple=x86_64 -mattr=+bmi,+bmi2 -O2 $IN -o $O/x64.sdag.s
