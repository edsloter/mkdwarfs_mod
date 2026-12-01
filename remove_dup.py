p = r"src/writer/scanner.cpp"
s = open(p, encoding="utf-8").read()
lines = s.splitlines(keepends=True)
# remove lines 2354..2430 (1-based) => indices 2353..2429
del lines[2353:2430]
open(p, "w", encoding="utf-8").write("".join(lines))
print("done")
