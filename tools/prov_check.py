#!/usr/bin/env python3
"""prov_check.py —— 配网窗口的板上冒烟(没有手机时能验的那一部分; 2026-11-29 架构重构批次 E)

    python3 tools/prov_check.py <输出前缀> [次数=7]

开发机没有无线网卡, 连不上设备的热点: "手机提交 WiFi → 试连 → 落盘"这一段只能请用户用手机实测。
这里验的是开窗 / 关窗本身(从硬复位开始, 要已联网):
  1. 开窗 7 次, 每次都要: 热点起来 + 网页服务起来 + 屏幕显示配网页(第一次截屏 <前缀>_prov.bmp) + 状态是"等手机"
  2. 每次关窗后都回到 STA 并重新拿到 IP
  —— 2026-11-28 抓到过一个 bug: 关窗时事件订阅不释放, 订阅表只有 8 个槽, 第 6 次开窗起窗口再也开不了。
     所以反复开窗是有过前科的回归点(现在订阅表 12 槽, 配网每次只占 1 槽、关窗即释放)
  3. 全程之后: 仍是已联网、仍是登录态; 没有崩溃

输出里有热点名和密码(一次性): 别放进仓库。运行环境: pyserial。复用 keys_check.py 的串口会话。
"""
import os
import re
import sys
import time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import keys_check as k      # noqa: E402

results = []


def check(name, ok, detail=""):
    tag = "PASS" if ok is True else "FAIL" if ok is False else "SKIP"
    results.append(tag)
    print(f"[{tag}] {name}" + (f" —— {detail}" if detail else ""), flush=True)


wait_log = lambda s, pattern, secs, since: s.wait_log(pattern, secs, since)   # 在 Board 里; 每一轮从 since 之后找

def run(prefix, times):
    s = k.Board(prefix + ".log")
    s.wait_boot()
    # 不等"got ip"那行日志: 它出现在开机第 4 秒, 硬复位后串口还没重新枚举(那一段日志必然丢)。直接问设备
    got = False
    end = s.el() + 60
    while s.el() < end and not got and not s.crash:
        got = "已联网" in "\n".join(s.cmd("net", 0.8))
    check("0 开机后已联网", got, f"开机后 {s.el():.0f} 秒" if got else "60 秒内没有")
    if s.crash:
        return finish(s, prefix)

    ok_all = True
    first = True
    for i in range(1, times + 1):
        if s.crash:
            ok_all = False
            break
        here = s.mark()                           # 开窗 / 关窗 / 重连都只认这一轮之内的日志
        lines = s.cmd("prov start", 0.5)
        # 只看 prov start 自己那一行: 同一批读取里常夹着别的任务的报错(停 WiFi 的那一下, 正在进行的
        # 网易云请求被掐断会打一行 ESP_ERR_INVALID_STATE —— 那不是开窗失败, 第一次跑时误判过)
        bad = [x.strip() for x in lines
               if (m := re.search(r"\bprov start: (ESP_\w+)", x)) and m.group(1) != "ESP_OK"]
        if bad:
            ok_all = False
            print(f"  第 {i} 次 prov start 报错: {bad}", flush=True)
            break
        opened = wait_log(s, r"window open: ap=", 25, here) is not None
        st = "\n".join(s.cmd("prov", 0.8))
        waiting = re.search(r"(wait|等手机|等待手机)", st) is not None
        if first and opened:
            first = False
            s.shot(prefix + "_prov.bmp")
        s.cmd("prov stop", 0.5)
        closed = wait_log(s, r"window closed", 25, here) is not None
        reip = wait_log(s, r"net: got ip", 60, here) is not None
        ok = opened and waiting and closed and reip
        ok_all = ok_all and ok
        print(f"  第 {i} 次: 开窗 {'ok' if opened else 'FAIL'} / 状态{'等手机' if waiting else '不对: ' + st[-80:]} / "
              f"关窗 {'ok' if closed else 'FAIL'} / 重新联网 {'ok' if reip else 'FAIL'}", flush=True)
    check(f"1~2 反复开窗 {times} 次: 每次都开成、状态是等手机、关窗后重新联网", ok_all)

    net = "\n".join(s.cmd("net", 1.0))
    check("3 之后仍是已联网", "已联网" in net)
    # 登录态: 每次断网重连, 登录态组件都重新向服务器核对一次(刚重连时要几秒)。轮询到它说"是"为止。
    # (第一版写的是 "已登录" in 文本 —— 而"已登录 否"里也有这四个字, 是个空判定)
    end = s.el() + 60
    logged = False
    while s.el() < end and not logged and not s.crash:
        logged = "已登录 是" in "\n".join(s.cmd("login", 0.8))
    check("3 之后仍是登录态", logged, "" if logged else "60 秒内没有回到'已登录 是', 看 login.out 之前的 login 文本")
    # 歌单: 开窗会把正在进行的载入掐断(每次断网重连都会重新核对登录态, 核对成功后歌单组件重新载入)。等它回来
    here = s.mark()
    end = s.el() + 120
    lib = ""
    while s.el() < end and not s.crash:
        lib = "\n".join(s.cmd("ncm", 0.8))
        if re.search(r"歌单 ready \| [1-9]\d* / \d+ 首", lib):
            break
    m = re.search(r"歌单 (\S+) \| (\d+) / (\d+) 首", lib)
    check("3 之后歌单回来了", bool(m and m.group(1) == "ready" and int(m.group(2)) > 0),
          f"{m.group(1)} {m.group(2)} / {m.group(3)} 首" if m else lib[-160:])
    return finish(s, prefix)


def finish(s, prefix):
    check("3 全程没有崩溃", not s.crash)
    s.close()
    n_fail = results.count("FAIL")
    print(f"\n结束: {len(results)} 项, FAIL {n_fail}" + (f"  —— 看 {prefix}.log" if n_fail else ""))
    return 1 if n_fail else 0


def main():
    a = sys.argv[1:]
    if len(a) < 1:
        print(__doc__)
        return 2
    os.makedirs(os.path.dirname(os.path.abspath(a[0])), exist_ok=True)
    return run(a[0], int(a[1]) if len(a) > 1 else 7)


if __name__ == "__main__":
    sys.exit(main())
