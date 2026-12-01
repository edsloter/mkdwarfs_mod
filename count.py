p = r"src/writer/scanner.cpp"
s = open(p, encoding="utf-8").read()
lines = s.splitlines()
print(repr(lines[2429]))
br = 0
par = 0
for i in range(2430):
    for ch in lines[i]:
        if ch == "{":
            br += 1
        elif ch == "}":
            br -= 1
        elif ch == "(":
            par += 1
        elif ch == ")":
            par -= 1
print("braces", br, "parens", par)
