; The whole pipeline: stop llc after instruction selection, superoptimize the
; machine IR, and let llc finish. The machine verifier runs on the way back in.
;
; RUN: llc -mtriple=riscv64 -mattr=+zbb,+zbs,+zicond -stop-after=finalize-isel %s -o %t.mir
; RUN: pythia %t.mir -o %t.opt.mir --show-rewrites 2>&1 | FileCheck %s --check-prefix=LOG
; RUN: llc -start-after=finalize-isel -verify-machineinstrs %t.mir -o - | FileCheck %s --check-prefix=BEFORE
; RUN: llc -start-after=finalize-isel -verify-machineinstrs %t.opt.mir -o - | FileCheck %s --check-prefix=AFTER

; "Is bit 7 set" is selected as a sign extension from 8 bits followed by a
; shift of the sign bit; with Zbs it is a single bit extract.
;
; LOG: sign_bit_of_byte: (SRLI (SEXT_B %0) 63) => (BEXTI %0 7)  ; cost 2 -> 1
;
; BEFORE-LABEL: sign_bit_of_byte:
; BEFORE:       sext.b a0, a0
; BEFORE-NEXT:  srli a0, a0, 63
;
; AFTER-LABEL:  sign_bit_of_byte:
; AFTER:        bexti a0, a0, 7
; AFTER-NOT:    sext.b
define i32 @sign_bit_of_byte(i8 %x, i32 %y) {
  %s = sext i8 %x to i32
  %c = icmp slt i32 %s, 0
  %n = sub i32 0, %y
  %r = select i1 %c, i32 %n, i32 %y
  ret i32 %r
}
