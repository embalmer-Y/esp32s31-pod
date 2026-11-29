#!/usr/bin/env python3
"""fade_check.py —— 结尾淡出 3 秒的比值法录音核对, 带重试: 先测 CDN 速度, 够快才录

    python3 tools/fade_check.py <歌单序号> <输出前缀> [最慢 KB/s=150] [最多试几次=6]

为什么要这个(2026-11-30):
结尾淡出要用"同一首歌、不带淡出的录音"当参考, 比值法才量得出来(player_check.py 的 ref / fade 两个模式)。参考录音要把整首歌放完,
开发环境的网络在几分钟的尺度上就会从 300KB/s 掉到几 KB/s, 两遍一断粮就对不准(对齐相关掉到 0.3 以下)—— 2026-11-29 夜里
从批次 D 到收尾连续四轮都赶上慢网, 一轮白跑十几分钟。
所以这里先 `ncm speed 0` 量一下 CDN 的速度, 够快再开始录; 对不准就等一会儿重测、重录。实测: 第 1 次测速 309KB/s、录的时候
又慢了(失败), 第 2 次 164KB/s 成功(对齐相关 1.0000, 淡出历时 3.002 秒)。测速只能说明"现在不慢", 不保证接下来两分钟不慢, 所以要重试。

每一步的输出: <输出前缀>_<第几次>_ref.wav / _fade.wav(录音, 含版权音频: 留在仓库外)、.log(设备日志, 含歌名: 同样别进仓库)、
<输出前缀>.out 里是 audio_gain_check.py fadeout 的结论。复用 tools/keys_check.py 的串口会话与 tools/player_check.py 的编排。
运行环境: pyserial(系统 python3 就有); 比较那一步要 numpy, 用 /tmp/esp-pod-qrvenv(见 audio_gain_check.py 的说明, /tmp 清了重建)。
"""
import os
import re
import subprocess
import sys
import time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import keys_check as k      # noqa: E402

PY = "/tmp/esp-pod-qrvenv/bin/python"     # 带 numpy 的临时环境(audio_gain_check 要)


def send_long(s, cmd, done_rx, secs):
    """发一条命令, 一直读到出现 done_rx 或超时(Board.cmd 最多读 2 秒, 不够等整段下载)"""
    s.read(0.2)
    s.ser.write((cmd + "\n").encode("utf-8"))
    got = []
    end = s.el() + secs
    while s.el() < end and not s.crash:
        got += s.read(0.3)
        if re.search(done_rx, "\n".join(got)):
            break
    return "\n".join(got)


def cdn_kbps(logpath):
    """硬复位启动 → 等歌单 ready → `ncm speed 0`: CDN 速度(KB/s); 失败返回 0"""
    s = k.Board(logpath)
    try:
        s.wait_boot()
        end = s.el() + 150
        ready = False
        while s.el() < end and not s.crash and not ready:
            ready = re.search(r"歌单 ready \| [1-9]\d* / \d+ 首", "\n".join(s.cmd("ncm", 0.8))) is not None
        if not ready:
            return 0
        t = send_long(s, "ncm speed 0", r"读 \d+ 字节用 \d+ ms.*\n|取不到地址", 120)
        m = re.search(r"读 (\d+) 字节用 (\d+) ms", t)
        return int(m.group(1)) / 1024 * 1000 / int(m.group(2)) if m and int(m.group(2)) > 0 else 0
    finally:
        s.close()


def run(*args, timeout=1500):
    return subprocess.run(list(args), capture_output=True, text=True, timeout=timeout).stdout


def main():
    a = sys.argv[1:]
    if len(a) < 2:
        print(__doc__)
        return 2
    index, prefix = a[0], a[1]
    min_kbps = float(a[2]) if len(a) > 2 else 150.0
    max_try = int(a[3]) if len(a) > 3 else 6
    if not os.path.exists(PY):
        print(f"找不到 {PY}: 按 tools/audio_gain_check.py 头部的命令重建 numpy 环境")
        return 2
    os.makedirs(os.path.dirname(os.path.abspath(prefix)), exist_ok=True)
    here = os.path.dirname(os.path.abspath(__file__))
    for attempt in range(1, max_try + 1):
        kbps = cdn_kbps(f"{prefix}_{attempt}_speed.log")
        print(f"[{time.strftime('%H:%M:%S')}] 第 {attempt} 次尝试: CDN {kbps:.0f} KB/s", flush=True)
        if kbps < min_kbps:
            time.sleep(120)
            continue
        pre = f"{prefix}_{attempt}"
        run("python3", os.path.join(here, "player_check.py"), "ref", index, pre + "_ref")
        run("python3", os.path.join(here, "player_check.py"), "fade", index, pre + "_fade")
        try:
            out = run(PY, os.path.join(here, "audio_gain_check.py"), "fadeout", pre + "_fade.wav", pre + "_ref.wav")
        except Exception as e:      # noqa: BLE001 —— 比较工具没跑起来也算这一次失败
            out = f"比较失败: {e}"
        print(out, flush=True)
        if "对齐不可靠" not in out and "Traceback" not in out and "不能用" not in out:
            print(f"\n成功: 第 {attempt} 次", flush=True)
            return 0
        time.sleep(60)
    print(f"\n试了 {max_try} 次仍然没赶上好网络", flush=True)
    return 1


if __name__ == "__main__":
    sys.exit(main())
