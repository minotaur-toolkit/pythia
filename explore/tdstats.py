# usage: llvm-tblgen -I include -I lib/Target/T lib/Target/T/T.td --dump-json -o T.json; python3 tdstats.py T
import json, sys
def walk(d, acc):
    if isinstance(d, dict):
        if d.get("kind") == "dag":
            op = d.get("operator")
            if isinstance(op, dict) and op.get("kind") == "def": acc.add(op["def"])
            for a in d.get("args", []): walk(a[0] if isinstance(a, list) else a, acc)
        elif d.get("kind") == "def": acc.add(d["def"])
    elif isinstance(d, list):
        for x in d: walk(x, acc)
for T in sys.argv[1:]:
    j = json.load(open(f"{T}.json"))
    inst = [n for n in j["!instanceof"]["Instruction"] if j[n].get("Namespace") not in ("TargetOpcode",)]
    insts = set(inst)
    generic = [n for n in j["!instanceof"]["Instruction"] if j[n].get("Namespace") == "TargetOpcode"]
    pseudo = [n for n in inst if j[n].get("isPseudo")]
    cgonly = [n for n in inst if j[n].get("isCodeGenOnly") and not j[n].get("isPseudo")]
    real = [n for n in inst if not j[n].get("isPseudo") and not j[n].get("isCodeGenOnly")]
    inline = {n for n in inst if j[n].get("Pattern")}
    pats = j["!instanceof"].get("Pattern", [])
    viaPat = set()
    for p in pats:
        acc = set(); walk(j[p].get("ResultInstrs"), acc); viaPat |= (acc & insts)
    covered = inline | viaPat
    impl = [n for n in real if j[n].get("Defs") or j[n].get("Uses")]
    print(f"{T}: {len(inst)} target instrs ({len(real)} real, {len(pseudo)} pseudo, {len(cgonly)} codegen-only), "
          f"{len(generic)} generic opcodes; {len(pats)} Pat<> records")
    print(f"   with an ISel pattern (inline or via Pat<>): {len(covered)} of {len(inst)} = {100*len(covered)/len(inst):.0f}%;"
          f" real instrs covered: {len(covered & set(real))}/{len(real)} = {100*len(covered & set(real))/len(real):.0f}%;"
          f" real instrs with implicit Defs/Uses: {len(impl)}")
