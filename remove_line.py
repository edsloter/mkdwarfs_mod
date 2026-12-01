p = r"tools/src/mkdwarfs_main.cpp"
s = open(p, encoding="utf-8").read()
s = s.replace("  writer::fragment_order_parser order_parser(iol.file);\n", "", 1)
open(p, "w", encoding="utf-8").write(s)
print("done")
