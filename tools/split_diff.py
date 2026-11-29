#!/usr/bin/env python3
"""split_diff.py —— 拆文件之后的等价性核对: 拆分前的函数在拆分后还在不在、函数体一不一样

    python3 tools/split_diff.py <拆分前的文件> <拆分后的目录或文件>...

重构里把一个大文件按职责拆成几个(架构重构批次 C / D / …), 要求"行为不变"。靠人眼逐个函数对不现实:
这个工具把拆分前后的函数都抠出来(行首的函数定义到配对的右花括号), 按**函数名**比:
  - 丢了哪些(拆分前有、拆分后没有的): 应该只有有意改名的;
  - 新增哪些(应当只有新写的那几个);
  - 同名的函数里, 哪些函数体逐字节相同(只忽略开头的 static)、哪些变了 —— 变了的逐个看 diff。
"拆分后的文件"可以是目录(目录下所有 .c / .h 都算)。拆分前的文件用 `git show <提交>:<路径>` 存到临时文件。
输出的 diff 里会带源码: 含用户数据的地方(日志里的歌名之类)不会出现在源码里, 但别把含凭据的输出贴到别处。

只认"返回类型 名字(…)"后面紧跟换行再左花括号的定义(本项目统一这个写法); 认不出的函数会被漏掉 ——
所以"丢了"和"变了"的清单要看一眼,"相同的个数"和函数总数对不对得上也要看一眼。
"""
import difflib
import glob
import os
import re
import sys

DEF = re.compile(r"^((?:static\s+|inline\s+|const\s+)*[A-Za-z_][\w\s\*]*?\b([A-Za-z_]\w*)\s*\([^;{]*\))\s*\n\{", re.M)


def bodies(text):
    out = {}
    for m in DEF.finditer(text):
        i = m.end()
        depth = 1
        while i < len(text) and depth:
            c = text[i]
            if c == "{":
                depth += 1
            elif c == "}":
                depth -= 1
            i += 1
        out[m.group(2)] = text[m.start():i]
    return out


def read_all(paths):
    files = []
    for p in paths:
        if os.path.isdir(p):
            files += sorted(glob.glob(os.path.join(p, "**", "*.c"), recursive=True) +
                            glob.glob(os.path.join(p, "**", "*.h"), recursive=True))
        else:
            files.append(p)
    text = ""
    for f in files:
        if os.sep + "test" + os.sep in f:
            continue
        text += open(f, encoding="utf-8", errors="replace").read() + "\n"
    return text


def main():
    a = sys.argv[1:]
    if len(a) < 2:
        print(__doc__)
        return 2
    b0 = bodies(open(a[0], encoding="utf-8", errors="replace").read())
    b1 = bodies(read_all(a[1:]))
    lost = sorted(set(b0) - set(b1))
    new = sorted(set(b1) - set(b0))
    same, changed = [], []
    for name in sorted(set(b0) & set(b1)):
        x = re.sub(r"^static\s+", "", b0[name])
        y = re.sub(r"^static\s+", "", b1[name])
        (same if x == y else changed).append(name)
    print(f"拆分前 {len(b0)} 个函数; 拆分后 {len(b1)} 个(含新文件里原有的)")
    print(f"逐字节相同: {len(same)}")
    print("丢了(应只有有意改名的):", lost or "无")
    print("新增(应只有新写的):", new or "无")
    print("函数体有变化的:", changed or "无")
    for name in changed:
        x = re.sub(r"^static\s+", "", b0[name])
        y = re.sub(r"^static\s+", "", b1[name])
        print(f"\n===== {name}")
        for line in difflib.unified_diff(x.split("\n"), y.split("\n"), "前", "后", lineterm="", n=1):
            if not line.startswith(("---", "+++", "@@")):
                print("   " + line[:160])
    return 0


if __name__ == "__main__":
    sys.exit(main())
