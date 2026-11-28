#!/usr/bin/env python3
"""mem_budget_check.py —— 内存预算 map 校验(docs/内存预算表 的零设备执法点)

搬自 esp-cube tools/mem_budget_check.py, 预算换成 esp-pod 的。解析 GNU map, 校验:
  1. HP DRAM 静态栈符号在位且尺寸正确(链接期占位, 运行期不会被"创建失败");
  2. RTCRAM 定置段(.rtc.bss)总量在预算窗口内;
  3. .dram0.bss 总量不越上限(失控静态增长哨兵);
  4. 列出 >4KB 的 .bss 单体(供人工审: 入表或移 PSRAM);
  5. S31: 内部 SRAM 静态总量(iram0.text + dram0.data + dram0.bss)不越上限
     —— S31 的 IRAM 与 DRAM 共用一个 492KB 的池, 每字节静态都直接挤占堆。

用法: python3 tools/mem_budget_check.py [firmware_dir]
退出码 0=通过。依赖: 仅标准库(纯 map 文本解析, 不需要工具链)。
"""
import re
import sys
from pathlib import Path

BUILD = "build"
MAP_NAME = "esp_pod.map"

# HP DRAM 静态栈: (符号前缀, 期望字节数, 说明) —— 与 cube_tasks.h / docs/内存预算表 一致
STACKS = [
    ("s_mixer_stack",    8192, "mixer 8192"),
    ("s_board_stack",    4096, "board 4096"),
]
# RTCRAM 定置总量窗口: cli 8192(允许 IDF 自己在 .rtc.bss 放少量数据, 窗口放宽)
RTC_WINDOW = (0x2000, 0x3000)
# .bss 总量上限(超限 = 有失控静态增长)。参照(2026-11-28 map 实读): esp-cube 全功能镜像 147,872B、
# 精简镜像 91,184B、esp-pod 骨架 50,944B。上限沿用 esp-cube 全功能镜像之上的余量口径
BSS_LIMIT = 160 * 1024
# 内部 SRAM 静态总量上限(esp-cube 全功能镜像 305,324B 时的余量口径; esp-pod 骨架 170,114B)
STATIC_TOTAL_LIMIT = 310 * 1024
BIG_BSS = 4 * 1024            # 单体超此值即列出供审
BIG_WHITELIST = {"s_mixer_stack", "s_board_stack"}   # 已入表的栈

SEC_RE = re.compile(
    r"^\s+\.bss\.([A-Za-z_][\w]*)[0-9.]*\s+0x[0-9a-f]+\s+0x([0-9a-f]+)")
# 长符号名换行: 名占一行, 地址/尺寸在下一行
SEC_WRAP_RE = re.compile(r"^\s+\.bss\.([A-Za-z_][\w]*)[0-9.\s]*$")
NEXT_SZ_RE = re.compile(r"^\s+0x[0-9a-f]+\s+0x([0-9a-f]+)")
TOT_RE = re.compile(r"^\.dram0\.bss\s+0x[0-9a-f]+\s+0x([0-9a-f]+)")
DATA_RE = re.compile(r"^\.dram0\.data\s+0x[0-9a-f]+\s+0x([0-9a-f]+)")
IRAM_RE = re.compile(r"^\.iram0\.text\s+0x[0-9a-f]+\s+0x([0-9a-f]+)")
RTC_RE = re.compile(r"^\.rtc\.bss\s+0x[0-9a-f]+\s+0x([0-9a-f]+)")


def check_map(map_path: Path) -> int:
    fails = 0
    syms: dict[str, int] = {}
    bss_total = rtc_total = data_total = iram_total = 0
    lines = map_path.read_text(errors="replace").splitlines()
    for i, line in enumerate(lines):
        m = SEC_RE.match(line)
        if m:
            sym, size = m.group(1), int(m.group(2), 16)
            syms[sym] = syms.get(sym, 0) + size   # 同名多段(罕见)合并
        else:
            w = SEC_WRAP_RE.match(line)
            if w and i + 1 < len(lines):
                n = NEXT_SZ_RE.match(lines[i + 1])
                if n:
                    syms[w.group(1)] = syms.get(w.group(1), 0) + int(n.group(1), 16)
        t = TOT_RE.match(line)
        if t:
            bss_total = int(t.group(1), 16)
        d = DATA_RE.match(line)
        if d:
            data_total = int(d.group(1), 16)
        m = IRAM_RE.match(line)
        if m:
            iram_total = int(m.group(1), 16)
        r = RTC_RE.match(line)
        if r:
            rtc_total = int(r.group(1), 16)

    for pref, want, desc in STACKS:
        got = syms.pop(pref, 0)
        if got == 0:
            print(f"  FAIL: 栈符号缺失 .bss.{pref} ({desc})")
            fails += 1
        elif got != want:
            print(f"  FAIL: {pref} 尺寸 {got} != {want} ({desc})")
            fails += 1

    lo, hi = RTC_WINDOW
    print(f"  dram0.bss={bss_total} (上限 {BSS_LIMIT}) | rtc.bss={rtc_total} (窗口 {lo}~{hi})")
    if rtc_total < lo or rtc_total > hi:
        print("  FAIL: rtc.bss 越窗口(RTCRAM 32KB 内定置失控?)")
        fails += 1
    if bss_total > BSS_LIMIT:
        print("  FAIL: bss 超上限")
        fails += 1
    static_total = iram_total + data_total + bss_total
    print(f"  内部静态总量 iram={iram_total}+data={data_total}+bss={bss_total}"
          f"={static_total} (上限 {STATIC_TOTAL_LIMIT}, 余 {STATIC_TOTAL_LIMIT - static_total})")
    if static_total > STATIC_TOTAL_LIMIT:
        print("  FAIL: 内部 SRAM 静态总量超上限(每字节都挤占堆)")
        fails += 1

    for sname, size in sorted(syms.items(), key=lambda kv: -kv[1]):
        if size > BIG_BSS and sname not in BIG_WHITELIST:
            print(f"  审: .bss.{sname} = {size} (>4KB, 请入 docs/内存预算表 或移 PSRAM)")
    return fails


def main() -> int:
    fw = Path(sys.argv[1] if len(sys.argv) > 1 else "firmware")
    mp = fw / BUILD / MAP_NAME
    if not mp.exists():
        print(f"mem_budget_check: SKIP(缺 {mp}, 未构建; 构建批时须复检)")
        return 0
    fails = check_map(mp)
    print("mem_budget_check:", "PASS" if fails == 0 else f"{fails} 项 FAIL")
    return 1 if fails else 0


if __name__ == "__main__":
    sys.exit(main())
