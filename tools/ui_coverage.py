#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
ui_coverage.py —— 量一张界面截屏里, 屏幕用了多少(2026-11-30 做)

背景: 用户几次反馈"四周留一圈空白 / 没有充分利用空间"。根因是"这块屏是圆的"这个错误前提(主开发 Agent 从上一个项目的
文档里继承、没核实就写进了 DESIGN.md; 实际是 2 寸 **方形** 460x460 AMOLED, 鱼鹰 AM200Q460460, 整块都能显示 —— 用户 2026-11-30 指出)。
本工具把"用了多少"变成数字, 验收时与改之前对比。默认按整个 460x460 方形统计; --circle 只统计内切圆内(只为和旧数据对比)。

用法(用系统 python3, 自带 Pillow):
    python3 tools/ui_coverage.py <截屏.png|bmp> [<截屏2> ...] [--y 60,120,230,340,400] [--brief]
    python3 tools/ui_coverage.py --home-rules <主页截屏>      # 主页的几条硬指标自检(2026-11-30 夜按方屏定)

输出两个比例:
  亮着的占比   与背景色不同的像素占统计范围的比例。文字页天然偏低(字是细的), 用来看主页 / 单曲页这类有大色块的页。
  铺开的占比   逐行取"这一行最左到最右的内容"覆盖的像素占比(文字也算), 用来看列表页有没有横向铺满。
背景色: 四条边中点(往里 1px)一样就用它(四周留边的页面), 否则用整张图里出现最多的颜色(铺到边的页面); 也可以用 --bg RRGGBB 指定。
"不同"的判定: 任一通道与背景相差 > 3。

主页硬指标(--home-rules, docs/UI交接说明.md §14.3; 每一条都打 [PASS] / [FAIL]):
  1. 整个 460x460 里亮着的像素 >= 85%;
  2. y=12~448 之间不允许有整行空白(相邻两块之间的分隔缝 <= 8px 算合格);
  3. 内容的外框离四条边各 <= 12px(上下左右都不许再留一圈空白);
  4. [只报告] 离任何一条边不到 16px 的"亮"像素(文字 / 图标; 判定: 任一通道 >= 200)有几个 —— 要求是 0。
注意: 截屏里有用户歌名, 不要把截屏写进文档或仓库; 这里只输出数字。
"""
import argparse
import math
import sys
from collections import Counter

from PIL import Image

W = H = 460
DIFF = 3
EDGE = 2          # 最外圈这么宽的像素不参与"亮着"的统计(四角各有 2×2 个像素偏亮, 原因没查)


def pick_bg(im):
    """背景色: 四条边中点往里 1px 的那四个像素一样就用它(设计里四周留边时, 那里一定是背景); 否则(铺到边的页面, 或者卡片多到成了"最多"
    的颜色)退回"出现最多的颜色"。卡片铺满大部分屏幕时"出现最多的颜色"会是卡片色, 所以先看边。不看四个角: 这块屏截屏的四角各有
    2×2 个像素比别处亮一档(实测 (16,16,16) 对 (8,8,8)), 原因没查, 不影响使用。"""
    px = im.load()
    corners = {px[W // 2, 1], px[1, H // 2], px[W - 2, H // 2], px[W // 2, H - 2]}
    if len(corners) == 1:
        return corners.pop()
    raw = im.tobytes()
    return Counter(zip(raw[0::3], raw[1::3], raw[2::3])).most_common(1)[0][0]


def analyze(path, circle=False, bg=None):
    im = Image.open(path).convert("RGB")
    if im.size != (W, H):
        sys.exit(f"{path}: 尺寸是 {im.size}, 不是 {W}x{H}")
    px = im.load()
    if bg is None:
        bg = pick_bg(im)

    def lit(x, y):
        r, g, b = px[x, y]
        return abs(r - bg[0]) > DIFF or abs(g - bg[1]) > DIFF or abs(b - bg[2]) > DIFF

    def span(y):
        """这一行的统计范围 x0..x1"""
        if not circle:
            return 0, W - 1
        dy = y - H / 2 + 0.5
        if dy * dy > (W / 2) ** 2:
            return None
        half = math.sqrt((W / 2) ** 2 - dy * dy)
        return max(0, int(math.ceil(W / 2 - half))), min(W - 1, int(math.floor(W / 2 + half)))

    inside = n_lit = spread = 0
    xs, ys = [], []
    rows = {}                      # y -> (最左, 最右) 有内容的 x
    for y in range(H):
        x0, x1 = span(y)
        if x0 is None:
            continue
        inside += x1 - x0 + 1
        first = last = None
        for x in range(x0, x1 + 1):
            if not lit(x, y):
                continue
            if x < EDGE or x > W - 1 - EDGE or y < EDGE or y > H - 1 - EDGE:
                continue        # 最外圈 2px: 这块屏的四角各有 2x2 个像素比别处亮一档, 不算内容(见 pick_bg)
            n_lit += 1
            first = x if first is None else first
            last = x
        if first is not None:
            rows[y] = (first, last)
            spread += last - first + 1
            xs += [first, last]
            ys.append(y)
    return {
        "path": path, "bg": bg, "inside": inside, "lit": n_lit, "spread": spread, "rows": rows, "span": span,
        "bbox": (min(xs), min(ys), max(xs), max(ys)) if xs else None,
    }


def home_rules(path, bg=None):
    """主页硬指标自检(方屏)。返回不合格的条数(0 = 全部通过)"""
    a = analyze(path, bg=bg)
    px = Image.open(path).convert("RGB").load()
    bg, rows = a["bg"], a["rows"]
    pct = 100 * a["lit"] / a["inside"]

    # y=12~448 里的整行空白
    empty = [y for y in range(12, 449) if y not in rows]
    runs, start, prev = [], None, None
    for y in empty:
        if start is None:
            start = prev = y
        elif y == prev + 1:
            prev = y
        else:
            runs.append((start, prev))
            start = prev = y
    if start is not None:
        runs.append((start, prev))
    widest = max((b - p + 1 for p, b in runs), default=0)

    x0, y0, x1, y1 = a["bbox"] if a["bbox"] else (230, 230, 229, 229)
    m_l, m_r, m_t, m_b = x0, (W - 1) - x1, y0, (H - 1) - y1

    bright_near = 0
    for y in range(H):
        for x in range(W):
            if (x < 16 or x > W - 17 or y < 16 or y > H - 17) and max(px[x, y]) >= 200:
                if abs(px[x, y][0] - bg[0]) > DIFF or abs(px[x, y][1] - bg[1]) > DIFF or abs(px[x, y][2] - bg[2]) > DIFF:
                    bright_near += 1

    fails = 0

    def check(ok, text):
        nonlocal fails
        fails += not ok
        print(f"  [{'PASS' if ok else 'FAIL'}] {text}")

    print(f"{path}: 主页硬指标自检(按整个 {W}x{H} 方形; 背景 #{bg[0]:02X}{bg[1]:02X}{bg[2]:02X})")
    check(pct >= 85.0, f"整个方形里亮着的像素 {pct:.1f}%(要求 >= 85%)")
    check(widest <= 8, f"y=12~448 的整行空白: {len(runs)} 段" +
          ("".join(f" y={p}~{q}" for p, q in runs[:6]) if runs else "") + f", 最宽 {widest}px(要求 <= 8px)")
    check(m_l <= 12 and m_r <= 12 and m_t <= 12 and m_b <= 12,
          f"内容外框 ({x0},{y0})~({x1},{y1}): 左 {m_l}px、右 {m_r}px、上 {m_t}px、下 {m_b}px(要求各 <= 12px)")
    print(f"  [信息] 离任何一条边不到 16px 的'亮'像素(文字 / 图标)有 {bright_near} 个(要求是 0)")
    return fails


def main():
    ap = argparse.ArgumentParser(description="量 460x460 截屏里屏幕用了多少")
    ap.add_argument("--home-rules", metavar="截屏", help="主页硬指标自检(只传一张)")
    ap.add_argument("--circle", action="store_true", help="只统计内切圆内(与'圆屏'时代的旧数据对比用)")
    ap.add_argument("--bg", metavar="RRGGBB", help="背景色(默认: 四个角一样就用它, 否则用出现最多的颜色)")
    ap.add_argument("shots", nargs="*", help="460x460 的截屏(BMP 或 PNG)")
    ap.add_argument("--y", default="60,120,230,340,400", help="逐行报告左右各空多少的 y 坐标(逗号分隔)")
    ap.add_argument("--brief", action="store_true", help="每个文件只打一行")
    args = ap.parse_args()
    if args.bg is not None:
        try:
            args.bg = tuple(int(args.bg[i:i + 2], 16) for i in (0, 2, 4)) if len(args.bg) == 6 else sys.exit("--bg 要写成 RRGGBB")
        except ValueError:
            sys.exit("--bg 要写成 RRGGBB")
    if args.home_rules:
        sys.exit(1 if home_rules(args.home_rules, bg=args.bg) else 0)
    if not args.shots:
        ap.error("要给至少一张截屏(或用 --home-rules)")
    ys = [int(v) for v in args.y.split(",") if v.strip()]
    scope = "圆内" if args.circle else "方形内"
    for path in args.shots:
        a = analyze(path, circle=args.circle, bg=args.bg)
        bg = a["bg"]
        print(f"{path}: 背景 #{bg[0]:02X}{bg[1]:02X}{bg[2]:02X}  亮着 {100 * a['lit'] / a['inside']:.1f}%  "
              f"铺开 {100 * a['spread'] / a['inside']:.1f}%  内容外框 {a['bbox']}  (按{scope}统计)")
        if args.brief:
            continue
        for y in ys:
            if y < 0 or y > H - 1:
                continue
            x0, x1 = a["span"](y)
            if x0 is None:
                print(f"    y={y:>3}: 在统计范围之外")
            elif y not in a["rows"]:
                print(f"    y={y:>3}: 这一行宽 {x1 - x0 + 1:>3}px, 整行都是空的")
            else:
                first, last = a["rows"][y]
                print(f"    y={y:>3}: 这一行宽 {x1 - x0 + 1:>3}px, 内容从 x={first} 到 {last}(宽 {last - first + 1}), "
                      f"左边空 {first - x0:>3}px、右边空 {x1 - last:>3}px")


if __name__ == "__main__":
    main()
