#!/usr/bin/env python3
"""check_layers.py —— 分层依赖校验器(DESIGN.md §4.1 规则的机器执行)

搬自 esp-cube tools/check_layers.py, 层表换成 esp-pod 的(DESIGN.md §4.1 分层图):
  L5  main
  L4  app_ui
  L3  app_ncm  app_player  app_session
  L2  app_net  app_prov_web  app_audio  app_storage  credstore  app_board
  L1  drv_display  drv_touch  drv_audio  drv_board
  L0  cubecore  boardcfg  minimp3  qrcodegen

扫描 firmware/components/* 的源文件 #include, 对照层表:
  - L0 全层可用;
  - 上层只依赖下层稳定公开接口, 允许跨空层; 同层只放行公开头(include/ 下);
  - 向上依赖 → 报错;
  - L4(app_ui) 只准 include 自家头(契约 ui_model.h + LVGL): 它不认识任何其他项目组件,
    连 L0 也不例外(平台无关, 只靠装配层注入);
  - 未在层表登记的组件一律构建失败(先登记再写代码)。
main 是 L5 装配层, 可依赖一切, 不校验。

用法: python3 tools/check_layers.py [repo_root]
退出码: 0 通过 / 1 有违例。
"""
import re
import sys
from pathlib import Path

# ---- 层表(与 DESIGN.md §4.1 一致; 改层先改文档再改这里) ----
# app_prov_web(M1) / app_session(M2) / app_player(M3): 先登记, 目录到对应里程碑才建
LAYERS = {
    "cubecore": 0, "boardcfg": 0, "minimp3": 0, "qrcodegen": 0,   # 后两个是 vendored 库
    "drv_audio": 1, "drv_display": 1, "drv_touch": 1, "drv_board": 1,
    "app_audio": 2, "app_net": 2, "app_prov_web": 2, "app_storage": 2,
    "credstore": 2, "app_board": 2,
    "app_ncm": 3, "app_player": 3, "app_session": 3,
    "app_ui": 4,
}
ISOLATED = {"app_ui"}      # 只准用自家头的组件
INCLUDE_RE = re.compile(r'^\s*#\s*include\s+"([^"]+)"')


def public_headers(components_root: Path) -> dict:
    """组件 → 公开头文件名集合(include/ 目录; app_ui 额外含 ui/ 契约头)。"""
    out = {}
    for comp in LAYERS:
        names = set()
        inc = components_root / comp / "include"
        if inc.is_dir():
            names |= {p.name for p in inc.glob("*.h")}
        if comp == "app_ui":
            ui = components_root / comp / "ui"
            if ui.is_dir():
                names |= {p.name for p in ui.glob("*.h")}
        out[comp] = names
    return out


def check(root: Path) -> list:
    errors = []
    comp_root = root / "firmware" / "components"
    known_dirs = {p.name for p in comp_root.iterdir() if p.is_dir()} if comp_root.is_dir() else set()
    for name in sorted(known_dirs - set(LAYERS)):
        errors.append(f"firmware/components/{name}: 组件未登记层表 —— "
                      f"请在 check_layers.py LAYERS 登记后再构建")
    for name in sorted(set(LAYERS) - known_dirs):
        print(f"  (层表登记、目录尚未建: {name})")

    pub = public_headers(comp_root)
    owner_of = {h: c for c, hs in pub.items() for h in hs}

    srcs = list(comp_root.rglob("*.c")) + list(comp_root.rglob("*.h"))
    for f in sorted(srcs):
        if "test" in f.relative_to(comp_root).parts:
            continue                         # 宿主测试不参与分层(自带桩)
        rel = f.relative_to(root)
        parts = rel.parts                    # ("firmware", "components", <comp>, ...)
        comp = parts[2]
        my_layer = LAYERS.get(comp)
        if my_layer is None:
            continue                         # 未登记组件已在上面报过
        for line in f.read_text(errors="ignore").splitlines():
            m = INCLUDE_RE.match(line)
            if not m:
                continue
            owner = owner_of.get(Path(m.group(1)).name)
            if owner is None or owner == comp:
                continue                     # 自家/系统/第三方头
            if comp in ISOLATED:
                errors.append(f"{rel}:{line.strip()}: {comp}(L{my_layer}) 只准依赖自家头与 "
                              f"LVGL, 不得 include L{LAYERS[owner]}({owner}) 的头 "
                              f"—— 违反 DESIGN.md §4.1")
                continue
            if LAYERS[owner] == 0:
                continue                     # 规则: L0 全层可用
            if LAYERS[owner] > my_layer:
                errors.append(f"{rel}:{line.strip()}: L{my_layer}({comp}) → "
                              f"L{LAYERS[owner]}({owner}) 向上依赖, 违反 DESIGN.md §4.1")
            # 同层公开头/跨层向下允许
    return errors


if __name__ == "__main__":
    root = Path(sys.argv[1] if len(sys.argv) > 1 else ".").resolve()
    errs = check(root)
    if errs:
        print(f"✗ 分层违例 {len(errs)} 处:")
        for e in errs:
            print("  " + e)
        sys.exit(1)
    print("✓ 分层依赖校验通过(include 图符合 DESIGN.md §4.1 层表)")
