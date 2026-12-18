import re, sys
src = open(sys.argv[1], encoding="utf-8").read()
start = src.index("inline constexpr Prop props[] = {")
end = src.index("};", start)
rows = re.findall(r'\{0x([0-9A-F]{16})ULL, "([^"]+)"', src[start:end])
hexes = "".join(h for h, _ in rows)
names = "\n".join(n for _, n in rows)
out = sys.argv[2]
with open(out + "/vicetube_props_hash.luau", "w") as f:
    f.write("-- ViceTube TV test: prop model hashes (from VISE 0.8.0 vise-menu catalog, MIT)\n")
    f.write("-- 16 hex digits per model, same order as vicetube_props_name.\n")
    f.write("return \"" + hexes + "\"\n")
with open(out + "/vicetube_props_name.luau", "w") as f:
    f.write("-- ViceTube TV test: prop model names, one per line.\n")
    f.write("return [[\n" + names + "\n]]\n")
print(len(rows))
