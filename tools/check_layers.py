#!/usr/bin/env python3
"""check_layers.py —— 分层依赖校验器(DESIGN.md §4.1 规则的机器执行)

搬自 esp-cube tools/check_layers.py, 层表换成 esp-pod 的(DESIGN.md §4.1 分层图):
  L5  main              装配(main.c) + 应用控制器(shell) + 控制台
  L4  app_ui
  L3  app_ncm  app_player  app_session
  L2  app_net  app_prov_web  app_audio  app_storage  app_board  credstore  app_kv  app_settings
  L1  drv_display  drv_touch  drv_audio  drv_board
  L0  cubecore  boardcfg  minimp3  qrcodegen  pod_events(纯头: 全机事件词汇表)

扫描 firmware/components/ 与 firmware/main/ 的 #include "..."(项目头都用引号; 系统头也有用引号的,
按"这个名字在项目里有没有"来区分 —— 项目内头文件没有重名):
  - L0 全层可用;
  - 上层只依赖下层稳定公开接口, 允许跨空层; 同层只放行公开头(include/ 下; app_ui 另含 ui/ 契约头);
  - 向上依赖 → 报错;
  - 任何组件都不得 include 别的组件的私有头(2026-11-29 加: 原先对没登记归属的头静默放行);
  - L4(app_ui) 只准 include 自家头与 LVGL: 它不认识任何其他项目组件, 连 L0 也不例外;
  - main(L5) 只准 include 各组件 include/ 下的公开头和 main 自己的头, 不准用组件的私有头(2026-11-29 加);
  - include 图里有依赖、组件的 CMakeLists 却没在 REQUIRES 里声明 → 报错(2026-11-29 加);
  - 未在层表登记的组件一律报错(先登记再写代码)。

重构期间已知、随后续批次消除的违例登记在 EXEMPT 里(每条写明哪个批次消除); 批次完成后把豁免删掉。

用法: python3 tools/check_layers.py [repo_root]
退出码: 0 通过 / 1 有违例。
"""
import re
import sys
from pathlib import Path

# ---- 层表(与 DESIGN.md §4.1 一致; 改层先改文档再改这里) ----
LAYERS = {
    "cubecore": 0, "boardcfg": 0, "minimp3": 0, "qrcodegen": 0,   # 后两个是 vendored 库
    "pod_events": 0,                                              # 纯头文件组件: 事件词汇表(架构重构批次 B 建)
    "drv_audio": 1, "drv_display": 1, "drv_touch": 1, "drv_board": 1,
    "app_audio": 2, "app_net": 2, "app_prov_web": 2, "app_storage": 2,
    "credstore": 2, "app_board": 2,
    "app_kv": 2, "app_settings": 2,                               # NVS 键值存储 / 设置的保存(架构重构批次 B 建)
    "app_ncm": 3, "app_player": 3, "app_session": 3,
    "app_ui": 4,
}
ISOLATED = {"app_ui"}      # 只准用自家头的组件
INCLUDE_RE = re.compile(r'^\s*#\s*include\s+"([^"]+)"')
CMDS = ("SRCS", "INCLUDE_DIRS", "REQUIRES", "PRIV_REQUIRES", "EMBED_FILES", "EMBED_TXTFILES",
        "WHOLE_ARCHIVE", "EXCLUDE_COMPONENTS", "SRC_DIRS")

# 已知违例的豁免: (文件相对路径, include 的头) → 哪个批次消除
EXEMPT = {
}


def header_owner(root: Path):
    """项目头 → (所属组件, 是否公开头)。组件的 include/ 下是公开头; app_ui 的 ui/ 也算公开(契约);
    其余位置是私有头。main 的头自成一组(owner = "main", 公开)"""
    out = {}
    for area in ("components", "main"):
        base = root / "firmware" / area
        if not base.is_dir():
            continue
        for f in base.rglob("*.h"):
            if "test" in f.parts or "managed_components" in f.parts or "build" in f.parts:
                continue
            rel = f.relative_to(base)
            comp = "main" if area == "main" else rel.parts[0]
            parts = rel.parts
            if area == "main" or LAYERS.get(comp) == 0:
                public = True              # main 自家的头; L0 基础库(vendored 库没有 include/ 目录)一律公开
            elif len(parts) >= 3 and parts[1] == "include":
                public = True
            elif comp == "app_ui" and len(parts) >= 3 and parts[1] == "ui":
                public = True
            else:
                public = False
            out[f.name] = (comp, public)
    return out


def cmake_requires(root: Path):
    """组件 → CMakeLists 里声明的依赖集合(REQUIRES + PRIV_REQUIRES, 只留项目组件名)。解析不了的不返回"""
    out = {}
    for area in ("components", "main"):
        base = root / "firmware" / area
        dirs = [base] if area == "main" else ([p for p in base.iterdir() if p.is_dir()] if base.is_dir() else [])
        for d in dirs:
            cm = d / "CMakeLists.txt"
            if not cm.is_file():
                continue
            text = "\n".join(x.split("#", 1)[0] for x in cm.read_text(errors="ignore").splitlines())
            m = re.search(r"idf_component_register\s*\(", text)
            if not m:
                continue
            depth, i, body = 1, m.end(), ""
            while i < len(text) and depth > 0:
                ch = text[i]
                if ch == "(":
                    depth += 1
                elif ch == ")":
                    depth -= 1
                body += ch
                i += 1
            if depth != 0:
                continue
            reqs, field = set(), None
            for tok in re.findall(r'"[^"]*"|\S+', body):
                if tok in CMDS:
                    field = tok
                    continue
                name = tok.strip('"')
                if field in ("REQUIRES", "PRIV_REQUIRES"):
                    if name in LAYERS:
                        reqs.add(name)
            out["main" if area == "main" else d.name] = reqs
    return out


def check(root: Path):
    errors, notes = [], []
    comp_root = root / "firmware" / "components"
    known_dirs = {p.name for p in comp_root.iterdir() if p.is_dir()} if comp_root.is_dir() else set()
    for name in sorted(known_dirs - set(LAYERS)):
        errors.append(f"firmware/components/{name}: 组件未登记层表 —— "
                      f"请在 check_layers.py LAYERS 登记后再构建")
    for name in sorted(set(LAYERS) - known_dirs):
        notes.append(f"层表登记、目录尚未建: {name}")

    owner = header_owner(root)
    includes = {}                      # 组件 → {被依赖组件: [(文件, 头, 行号)]}
    srcs = []
    if comp_root.is_dir():
        srcs += list(comp_root.rglob("*.c")) + list(comp_root.rglob("*.h"))
    if (root / "firmware" / "main").is_dir():
        srcs += list((root / "firmware" / "main").glob("*.c")) + list((root / "firmware" / "main").glob("*.h"))
    for f in sorted(srcs):
        if "test" in f.relative_to(root).parts:
            continue                         # 宿主测试不参与分层(自带桩)
        rel = f.relative_to(root)
        parts = rel.parts
        if parts[1] == "main":
            comp, my_layer = "main", 5
        else:
            comp, my_layer = parts[2], LAYERS.get(parts[2])
            if my_layer is None:
                continue                     # 未登记组件已在上面报过
        for no, line in enumerate(f.read_text(errors="ignore").splitlines(), 1):
            m = INCLUDE_RE.match(line)
            if not m:
                continue
            name = Path(m.group(1)).name
            o = owner.get(name)
            if o is None or o[0] == comp:
                continue                     # 自家/系统/第三方头
            ocomp, public = o
            includes.setdefault(comp, {}).setdefault(ocomp, []).append((str(rel), m.group(1), no))
            if comp in ISOLATED:
                err = (f"{rel}:{no}: {comp}(L{my_layer}) 只准依赖自家头与 LVGL, 不得 include "
                       f"L{LAYERS[ocomp]}({ocomp}) 的头 —— 违反 DESIGN.md §4.1")
            elif not public:
                err = (f"{rel}:{no}: {comp} 不得 include {ocomp} 的私有头 {m.group(1)}"
                       f"(私有头只有本组件能用)")
            elif comp == "main":
                continue                     # main 可依赖一切层的公开头
            elif LAYERS[ocomp] == 0:
                continue                     # 规则: L0 全层可用
            elif LAYERS[ocomp] > my_layer:
                err = (f"{rel}:{no}: L{my_layer}({comp}) → L{LAYERS[ocomp]}({ocomp}) "
                       f"向上依赖, 违反 DESIGN.md §4.1")
            else:
                continue
            why = EXEMPT.get((str(rel), m.group(1)))
            if why:
                notes.append(f"豁免 {rel}:{no} include {m.group(1)} —— {why}")
            else:
                errors.append(err)

    # include 图与 CMake 声明交叉核对
    reqs = cmake_requires(root)
    for comp in sorted(includes):
        if comp not in reqs:
            notes.append(f"{comp}: CMakeLists 解析不了, 没做 REQUIRES 核对")
            continue
        for dep in sorted(set(includes[comp]) - reqs[comp]):
            where = ", ".join(f"{a}:{c}" for a, _, c in includes[comp][dep][:3])
            errors.append(f"{comp} include 了 {dep} 的头, 但 CMakeLists.txt 的 REQUIRES 里没有声明 ({where})")
    return errors, notes


if __name__ == "__main__":
    root = Path(sys.argv[1] if len(sys.argv) > 1 else ".").resolve()
    errs, notes = check(root)
    for n in notes:
        print("  ( " + n + " )")
    if errs:
        print(f"✗ 分层违例 {len(errs)} 处:")
        for e in errs:
            print("  " + e)
        sys.exit(1)
    print("✓ 分层依赖校验通过(include 图与 CMake 声明符合 DESIGN.md §4.1 层表)")
