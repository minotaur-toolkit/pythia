#!/bin/bash
# columns of the result file: test-file function sdag-instr-count gisel-instr-count
# run: ls $LLVM/llvm/test/CodeGen/AArch64/*.ll | xargs -P 30 -n 1 ./sdag-vs-gisel-one.sh > sdag-vs-gisel-aarch64.txt
# one.sh <file.ll> : compile with both AArch64 selectors, emit "file func sdag_count gisel_count"
B=${LLVM_BIN:?set LLVM_BIN to the directory containing llc}
f=$1; t=$(mktemp -d)
timeout 30 $B/llc -mtriple=aarch64 -O2 "$f" -o $t/s.s 2>/dev/null || { rm -rf $t; exit 0; }
timeout 30 $B/llc -mtriple=aarch64 -O2 -global-isel -global-isel-abort=2 "$f" -o $t/g.s 2>$t/g.err || { rm -rf $t; exit 0; }
cnt() { awk '/^[A-Za-z_.$][A-Za-z0-9_.$]*:/ { l=$1; sub(/:.*/,"",l); if (l !~ /^\.L/) cur=l } /^\.Lfunc_end/ { cur="" } /^\t[a-z]/ { if (cur!="") n[cur]++ } END { for (k in n) print k, n[k] }' $1 | sort; }
fb=$(grep -o "in function: [^)]*" $t/g.err | sed 's/in function: //' | sort -u)
join <(cnt $t/s.s) <(cnt $t/g.s) | while read fn a b; do echo "$fb" | grep -qx "$fn" && continue; echo "$(basename $f) $fn $a $b"; done
rm -rf $t
