p = r"tools/src/mkdwarfs_main.cpp"
s = open(p, encoding="utf-8").read()
s = s.replace("vm.contains(", "vm.count(")
open(p, "w", encoding="utf-8").write(s)
print("done")
