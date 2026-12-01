p = r"src/writer/scanner.cpp"
s = open(p, encoding="utf-8").read()
lines = s.splitlines()
start = 2283 - 1
par = 0
for i in range(start, 2430):
    for ch in lines[i]:
        if ch == "(":
            par += 1
        elif ch == ")":
            par -= 1
    if par < 1:
        print("low at line", i+1, "par", par)
        print(lines[i])
        # don't break, continue to see
print("final par before close", par)
