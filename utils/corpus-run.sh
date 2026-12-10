#!/bin/bash
# Run Pythia over a directory of post-ISel RISC-V MIR files and report what it
# did to the final code.
#
#   utils/corpus-run.sh <mir-dir> <out-dir> [jobs]
#
# For every <mir-dir>/*.mir this writes <out-dir>/<name>.opt.mir and
# <name>.log (Pythia's replacements and statistics), then lets llc finish
# code generation on both the original and the optimized MIR (with the machine
# verifier on) and counts instructions in the two assembly files.
#
# To make MIR from IR:
#   llc -mtriple=riscv64 -mattr=+m,+zba,+zbb,+zbs -O2 -stop-after=finalize-isel f.ll -o f.mir
#
# Environment: LLVM_BIN (directory with llc), PYTHIA (the pythia executable).

set -u
here=$(cd "$(dirname "$0")" && pwd)
LLVM_BIN=${LLVM_BIN:?set LLVM_BIN to the directory containing llc}
PYTHIA=${PYTHIA:-$here/../build/bin/pythia}
in=${1:?usage: corpus-run.sh <mir-dir> <out-dir> [jobs]}
out=${2:?usage: corpus-run.sh <mir-dir> <out-dir> [jobs]}
jobs=${3:-$(nproc)}
mkdir -p "$out"

one() {
  f=$1; n=$(basename "$f" .mir)
  if ! timeout 900 "$PYTHIA" "$f" -o "$out/$n.opt.mir" --show-rewrites --summary --check-mir 2> "$out/$n.log"; then
    echo "PYTHIA-FAIL $f"; return
  fi
  timeout 300 "$LLVM_BIN/llc" -O2 -start-after=finalize-isel "$f" -o "$out/$n.before.s" 2> /dev/null ||
    { echo "LLC-FAIL-ORIGINAL $f"; return; }
  timeout 300 "$LLVM_BIN/llc" -O2 -start-after=finalize-isel -verify-machineinstrs "$out/$n.opt.mir" -o "$out/$n.after.s" 2> "$out/$n.llc.err" ||
    { echo "LLC-FAIL-OPTIMIZED $f"; return; }
  echo "OK $f $(grep -c -P '^\t[a-z]' "$out/$n.before.s") $(grep -c -P '^\t[a-z]' "$out/$n.after.s")"
}
export -f one; export LLVM_BIN PYTHIA out

ls "$in"/*.mir | xargs -P "$jobs" -I{} bash -c 'one {}' > "$out/status.txt" 2> /dev/null

awk '{ n[$1]++ } END { for (k in n) printf "%-20s %d files\n", k, n[k] }' "$out/status.txt" | sort
cat "$out"/*.log | awk '
  /^pythia: .* roots,/        { fn += $2; roots += $4 }
  /^pythia: .* replacements / { repl += $2; dropped += $4 }
  /^pythia: solver:/          { q += $3; secs += $5; gaveup += $9 }
  END { printf "%d functions, %d roots, %d replacements (%d dropped for live range)\n", fn, roots, repl, dropped
        printf "solver: %d queries, %.1f s, gave up on %d\n", q, secs, gaveup }'
awk '$1 == "OK" { a += $3; b += $4; if ($4 < $3) better++; if ($4 > $3) worse++ }
     END { if (a) printf "assembly instructions: %d -> %d (%.2f%% fewer); %d files shorter, %d longer\n",
                          a, b, 100 * (a - b) / a, better, worse }' "$out/status.txt"
echo "most frequent replacements:"
cat "$out"/*.log | grep ' => ' | sed 's/^[^:]*: //; s/  ; cost.*//' | sort | uniq -c | sort -rn | head -15
