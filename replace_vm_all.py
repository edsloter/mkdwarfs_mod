import os, re
root = r"C:\Users\edslo\AppData\Local\Temp\opencode\wt-oldbase"
for dirpath,_,files in os.walk(root):
    for f in files:
        if f.endswith((".cpp",".h",".hpp")):
            p=os.path.join(dirpath,f)
            s=open(p,encoding="utf-8",errors="ignore").read()
            if "vm.contains(" in s or ".contains(" in s:
                # only replace vm.contains( to vm.count(
                s2=s.replace("vm.contains(", "vm.count(")
                if s2!=s:
                    open(p,"w",encoding="utf-8").write(s2)
print("done")
