p = r"src/writer/scanner.cpp"
s = open(p, encoding="utf-8").read()
lines = s.splitlines()
par = 0
for i in range(2430):
    for ch in lines[i]:
        if ch == "(":
            par += 1
        elif ch == ")":
            par -= 1
    if par < 0:
        print("first negative at line", i+1, "par", par)
        print(lines[i])
        break
else:
    print("no negative, final", par)
