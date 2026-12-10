; small integer functions with a known-better form somewhere
define i32 @clear_lowest(i32 %x) {            ; x & (x - 1)
  %a = sub i32 %x, 1
  %r = and i32 %a, %x
  ret i32 %r
}
define i64 @mask_merge(i64 %a, i64 %b, i64 %m) { ; (a & m) | (b & ~m)
  %nm = xor i64 %m, -1
  %t0 = and i64 %a, %m
  %t1 = and i64 %b, %nm
  %r  = or i64 %t0, %t1
  ret i64 %r
}
define i32 @abs_diff(i32 %a, i32 %b) {        ; |a - b| via select
  %c = icmp sgt i32 %a, %b
  %d0 = sub i32 %a, %b
  %d1 = sub i32 %b, %a
  %r = select i1 %c, i32 %d0, i32 %d1
  ret i32 %r
}
define i64 @mul_then_add_const(i64 %x) {      ; x*9 + 72 == (x+8)*9
  %m = mul i64 %x, 9
  %r = add i64 %m, 72
  ret i64 %r
}
define i32 @sext_cmp(i8 %x, i32 %y) {         ; redundant extend around compare/select
  %s = sext i8 %x to i32
  %c = icmp slt i32 %s, 0
  %n = sub i32 0, %y
  %r = select i1 %c, i32 %n, i32 %y
  ret i32 %r
}
define i64 @bswap_and(i64 %x) {               ; bswap(x) & 0xff == x >> 56
  %b = call i64 @llvm.bswap.i64(i64 %x)
  %r = and i64 %b, 255
  ret i64 %r
}
declare i64 @llvm.bswap.i64(i64)
