#!/usr/bin/env python3
"""ncm_check.py —— 网易云接口组件的板上验证(2026-11-29 架构重构批次 C 写的; 没有手指时用)

    python3 tools/ncm_check.py <输出前缀>

要登录着、网络能用(它会真的向网易云发请求)。一个串口会话里做完, 每项打 PASS / FAIL / SKIP:
  1. 开机载入   登录恢复 → 歌单载入完成(看日志里的 library: ready 与首数)
  2. 取地址     控制台 `ncm url <序号>` 要一个地址, 拿到结论(不打印地址)
  3. 互不干扰   播放中再让控制台取另一首的地址: 控制台拿到自己的结果, 播放器照常在播、没有因此断粮
                (2026-11-29 之前是一条共用的结果队列, 两边会互相吃掉对方的结果)
  4. 置灰       播真实歌单里账号播不了的那一首(序号 130): 播放器判出播不了 → 丢给歌单任务 → 日志里出现
                "library: song 130 marked unplayable"(这一行的服务器标记本来就是"不可播", 看不出变化, 所以看日志)
  5. 恢复       `ncm load` 重新载入一遍
  6. 探测       `ncm probe 1`(歌单列表接口)跑完, 日志里有 "probe 1 done"
  8. 全程没有崩溃

日志里有用户的歌名: 输出文件别放进仓库。运行环境: pyserial。复用 keys_check.py 的串口会话。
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


def wait_log(s, pattern, secs):
    """等日志里出现 pattern; 返回第一次出现的行(超时 None)"""
    rx = re.compile(pattern)
    end = s.el() + secs
    while s.el() < end and not s.crash:
        for line in s.read(0.3):
            m = rx.search(line)
            if m:
                return line
    return None


def play_stat(txt):
    a = re.search(r"play: (\S+?) \|", txt)
    u = re.search(r"混音器断粮 (\d+) 次", txt)
    return (a.group(1) if a else "?", int(u.group(1)) if u else -1)


def playable_word(s, index):
    """这一行现在标的是"可播"还是"不可播"(只回这个结论, 不回歌名)。`ncm list <起点>` 固定列 20 行:
    只看以"  <index>  id"开头的第一行"""
    for line in s.cmd(f"ncm list {index}", 1.0):
        t = line.strip()
        if re.match(rf"^{index}\s+id \d+", t):
            return "不可播" if " 不可播 " in t else ("可播" if " 可播 " in t else "?")
    return "?"


def run(prefix):
    s = k.Board(prefix + ".log")
    s.wait_boot()

    # 1 开机载入
    line = wait_log(s, r"library: ready \(\d+ / \d+ songs\)", 240)
    if line:
        m = re.search(r"ready \((\d+) / (\d+) songs\)", line)
        check("1 开机载入: 歌单载入完成", int(m.group(1)) == int(m.group(2)) and int(m.group(1)) > 0,
              f"{m.group(1)} / {m.group(2)} 首, 开机后 {s.el():.0f} 秒")
        n = int(m.group(1))
    else:
        check("1 开机载入", False, "240 秒内没有载入完成(网络? 没登录?)")
        n = 0
    if s.crash or n == 0:
        return finish(s, prefix)

    # 2 取地址(控制台)
    txt = "\n".join(s.cmd(f"ncm url {n - 1}", 0.5) + s.read(12.0))
    got = "请求 ESP_OK" in txt                 # 拿到结论(可播或播不了都算); 请求本身失败不算
    check("2 控制台取地址: 拿到结论(不打印地址)", got, "见日志 ncm: url for song …" if got else txt[-200:])

    # 3 互不干扰: 播放中让控制台取另一首
    s.cmd("play 0", 0.5)
    if wait_log(s, r"player: state: playing", 90):
        s.read(8.0)
        before = play_stat("\n".join(s.cmd("play", 1.0)))
        txt = "\n".join(s.cmd(f"ncm url {n - 1}", 0.5) + s.read(12.0))
        cli_got = "请求 ESP_OK" in txt
        after = play_stat("\n".join(s.cmd("play", 1.0)))
        check("3 互不干扰: 播放中控制台取到了另一首的地址", cli_got)
        check("3 互不干扰: 播放器没被打断, 没有因此断粮",
              before[0] == "播放中" and after[0] == "播放中" and after[1] == before[1],
              f"之前 {before} → 之后 {after}(状态, 断粮次数; 弱网下断粮会涨, 那是网络)")
    else:
        check("3 互不干扰", None, "90 秒内没起播(网络慢)")
    s.cmd("play stop", 1.5)

    # 5 探测
    s.cmd("ncm probe 1", 0.5)
    line = wait_log(s, r"probe 1 done", 60)
    check("5 探测: `ncm probe 1` 跑完", line is not None)

    # 6 置灰(真实歌单里账号播不了的那一首: 序号 130。它的服务器标记本来就是"不可播", 所以不能靠
    #   `ncm list` 看变化 —— 用设备日志: 播放器判出播不了之后, 歌单任务要打出 "marked unplayable"。
    #   2026-11-29 之前是播放器跨任务直接写, 日志里看不见; 现在是丢给歌单任务做, 走没走通看这一行。
    #   (试过用假歌单验, 不行: 编的 id 恰好是真实存在的歌, 服务器照样给地址)
    if n > 130:
        # 两条日志要一起找: 播放器"判出播不了"之后十几毫秒歌单任务就置灰了, 两行常常落在同一批读取里
        # (第一版脚本分两步等, 第二步永远等不到 —— 2026-11-29 踩过)。所以先把读到的行都存下来再找
        first = s.cmd("play 130", 0.3)        # 接口回得快时结论在命令返回前就到了: 这几行也要看
        seen = list(first)
        end = s.el() + 40
        while s.el() < end and not s.crash and not any("marked unplayable" in x for x in seen):
            seen += s.read(0.2)
        hit = any("not playable" in x for x in seen)
        line = next((x for x in seen if "library: song 130 marked unplayable" in x), None)
        s.read(2.0)
        s.cmd("play stop", 1.5)
        check("6 置灰: 播放器判出播不了之后, 歌单任务把这一行标成不可播", hit and line is not None,
              f"播放器判出播不了: {'是' if hit else '否'}; 歌单任务的日志: {'有' if line else '没有'}")
    else:
        check("6 置灰", None, f"歌单只有 {n} 首")

    # 7 重新载入回真的歌单
    s.cmd("ncm load", 0.5)
    line = wait_log(s, r"library: ready \(\d+ / \d+ songs\)", 240)
    m2 = re.search(r"ready \((\d+) / (\d+) songs\)", line) if line else None
    check("7 `ncm load` 重新载入回真的歌单", m2 is not None and int(m2.group(1)) == n,
          (f"{m2.group(1)} 首" if m2 else "240 秒内没载完"))
    return finish(s, prefix)


def finish(s, prefix):
    check("8 全程没有崩溃", not s.crash)
    s.close()
    n_fail = results.count("FAIL")
    print(f"\n结束: {len(results)} 项, FAIL {n_fail}" + (f"  —— 看 {prefix}.log" if n_fail else ""))
    return 1 if n_fail else 0


def main():
    a = sys.argv[1:]
    if len(a) != 1:
        print(__doc__)
        return 2
    os.makedirs(os.path.dirname(os.path.abspath(a[0])), exist_ok=True)
    return run(a[0])


if __name__ == "__main__":
    sys.exit(main())
