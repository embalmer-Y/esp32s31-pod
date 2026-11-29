#!/usr/bin/env python3
"""player_check.py —— 播放器的板上验证编排: 一个串口会话里把"复位启动 → 播放 → 按日志事件发命令 → 录音取回 → 截屏"
跑完, 结果落成文件。没有耳朵、也没有手指时, 播放器的每条路都靠它 + tools/audio_gain_check.py 核对。

用法: python3 tools/player_check.py <模式> <歌单序号> <输出前缀> [可选参数]
  ref    <序号> <前缀>              没有"预取 / 长淡出"的那一遍(play predict off): 歌快放完时自动录 10 秒, 当参考 → <前缀>.wav
  fade   <序号> <前缀> [接缝次数=2] 正常播放: 淡出开始时自动录 10 秒(<前缀>.wav); 每次接上下一首后截屏(<前缀>_seamN.bmp)、
                                    查状态和内存; 记满指定次数后停
  cmd    <序号> <前缀> <延迟:命令>...  看到"开始淡出"后按计划发命令(当前歌最后几秒、预取正在进行的窗口里), 再记 16 秒。
                                    延迟从那一行算起; 命令里的下划线换成空格: 1.5:play_next  1.5:play_pause 4.5:play_pause
  switch <序号> <前缀> [命令=play_next]     让声音停下来的淡出(换歌 / 暂停 / 停止): 同一首播两遍, 都在出声后第 20 秒开始
                                    录 6 秒; 第二遍在第 22 秒发命令(play_next / play_prev / play_pause / play_stop)
                                    → <前缀>_ref.wav / <前缀>_sw.wav, 用 audio_gain_check.py switch 比较
  pause  <序号> <前缀>              续播的淡入: 同一首播两遍; 第二遍在录着的时侯暂停 2.5 秒再续播 → <前缀>_ref.wav / <前缀>_in.wav
  tone   <前缀>                     不联网: 测试音放到第 2000 毫秒时淡出 150 毫秒后停(混音器的 audio_mixer_source_fade_out)
                                    → <前缀>_sw.wav, 用 audio_gain_check.py tonefade 看(纯音不用参考录音)

每次都从硬复位开始(启动约 13 秒载完歌单), 所以不要在烧录还没结束时跑它。<前缀>.log 是全部串口输出。
日志里的歌名、昵称是用户的数据: 这些文件别放进仓库。

运行环境: pyserial(系统 python3 就有); 截屏后的 BMP 用 tools/bmp2png.py 转 PNG(要 Pillow)。
"""
import os
import re
import sys
import time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import s31pod_console as c      # noqa: E402

# 日志里要认的事件: 标志名 → 正则。第一次出现记下时刻; gapless / loading 还记次数
EVENTS = {
    "ready":     r"library: ready",
    "playing":   r"player: state: playing",
    "paused":    r"player: state: paused",
    "idle":      r"player: state: idle",
    "fade":      r"player: fade: 开始淡出",
    "rec_auto":  r"player: fade: .*自动录音",
    "gapless":   r"player: gapless: 接上",
    "song_done": r"player: song done",
    "stop_fade": r"player: fade: [0-9]+ 毫秒淡出后停声",   # 让声音停下来(换歌 / 暂停 / 停止)时的淡出
}
ECHO = re.compile(r"player: (state|play #|fade|prefetch|gapless|song done|cdn|stream|resume|url)|membudget|Guru|panic|underrun|starved")
COUNT = {"gapless", "loading"}


class Session:
    def __init__(self, logpath):
        ser = c.open_board(c.SERIAL_DEFAULT)
        c.hard_reset(ser)
        c.close_quietly(ser)
        time.sleep(0.2)
        self.ser = c.open_board(c.SERIAL_DEFAULT, tries=40)      # 等主机重新枚举
        self.ser.timeout = 0.2
        self.ser.reset_input_buffer()
        self.log = open(logpath, "w", encoding="utf-8", errors="replace")
        self.buf = b""
        self.t0 = time.time()
        self.at = {}                     # 标志 → 第一次出现的时刻
        self.n = {}                      # 计数
        self.crash = False

    def el(self):
        return time.time() - self.t0

    def line(self, s, echo=True):
        self.log.write(s + "\n")
        self.log.flush()
        for key, pat in EVENTS.items():
            if re.search(pat, s):
                self.at.setdefault(key, time.time())
                self.n[key] = self.n.get(key, 0) + 1
        if re.search(r"player: state: loading", s):
            self.n["loading"] = self.n.get("loading", 0) + 1
            self.at["loading"] = time.time()
        if "Guru Meditation" in s or "panic'ed" in s:
            self.crash = True
        if echo and ECHO.search(s):
            print(f"[{self.el():7.1f}s] {s[:190]}", flush=True)

    def read(self, secs=0.0, echo=True):
        """读 secs 秒(有数据就继续读完); 每一行进日志"""
        end = time.time() + secs
        while not self.crash:
            d = self.ser.read(8192)
            b = self.buf + d
            while b"\n" in b:
                raw, b = b.split(b"\n", 1)
                self.line(raw.decode("utf-8", errors="replace").rstrip("\r"), echo)
            self.buf = b
            if time.time() >= end and not d:
                return

    def cmd(self, s, wait=0.4, echo=True):
        self.read(0.15, echo)                    # 先把积压的输出收进日志
        self.ser.write((s + "\n").encode("utf-8"))
        print(f"[{self.el():7.1f}s] >>> {s}", flush=True)
        self.read(wait, echo)

    def until(self, key, timeout, echo=True):
        """等到某个标志出现(或崩溃 / 超时)。返回是否等到"""
        end = time.time() + timeout
        while key not in self.at and not self.crash and time.time() < end:
            self.read(0.2, echo)
        return key in self.at

    def wait_until(self, t, echo=True):
        while time.time() < t and not self.crash:
            self.read(0.1, echo)

    def grab(self, path):
        """把已经录好的送回来存成 WAV(还在录的话 rec get 会等它录完)"""
        self.read(0.2, False)
        rc, data = c.bulk_once(self.ser, "rec get", "REC", 120.0)
        print(f"[{self.el():7.1f}s] rec get: rc={rc} {len(data) if data else 0} 字节 → {os.path.basename(path)}", flush=True)
        if rc == 0:
            with open(path, "wb") as f:
                f.write(data)
        return rc == 0

    def shot(self, path):
        self.read(0.2, False)
        rc, data, dims = c.shot_once(self.ser, 60)
        if rc != 0:
            print(f"截屏失败: {rc}", flush=True)
            return False
        w, h = dims
        rows = bytearray()
        for y in range(h):                      # RGB565(小端) → BMP 的 BGR
            row = data[y * w * 2:(y + 1) * w * 2]
            out = bytearray(w * 3)
            for x in range(w):
                px = row[2 * x] | (row[2 * x + 1] << 8)
                out[3 * x] = (px & 0x1F) << 3
                out[3 * x + 1] = ((px >> 5) & 0x3F) << 2
                out[3 * x + 2] = ((px >> 11) & 0x1F) << 3
            rows += out
        with open(path, "wb") as f:
            f.write(c.bmp_header(w, h))
            f.write(rows)
        print(f"截屏 → {os.path.basename(path)}", flush=True)
        return True

    def close(self):
        try:
            self.ser.write(b"play rec off\n")
            time.sleep(0.2)
            self.ser.write(b"play predict on\n")
            time.sleep(0.2)
            self.ser.write(b"play stop\n")
            time.sleep(0.5)
            self.read(0.5, False)
        except OSError:
            pass
        self.log.close()
        c.close_quietly(self.ser)


def start_play(s, song, pre=()):
    """等歌单好 → (先发 pre 里的命令) → play <序号> → 等"播放中"。返回"播放中"那一刻(主机时间)"""
    s.until("ready", 120)
    time.sleep(1.0)
    for p in pre:
        s.cmd(p, 0.3)
    s.at.pop("playing", None)
    s.cmd(f"play {song}", 0.5)
    if not s.until("playing", 40):
        print("!! 40 秒内没有进入播放中", flush=True)
    return s.at.get("playing", time.time())


def finish(s, prefix, more=("play", "mem", "tasks")):
    for m in more:
        s.cmd(m, 1.2, echo=(m == "play"))
    s.close()
    print(f"结束: {time.time() - s.t0:.0f} 秒 → {prefix}.log" + ("  (!! 板子崩溃过)" if s.crash else ""))
    return 1 if s.crash else 0


def mode_ref(song, prefix):
    s = Session(prefix + ".log")
    start_play(s, song, ("play predict off", "play rec on"))
    if s.until("rec_auto", 600):
        s.wait_until(s.at["rec_auto"] + 11.5)
        s.grab(prefix + ".wav")
    s.cmd("play", 1.0)
    return finish(s, prefix, ())


def mode_fade(song, prefix, seams=2):
    s = Session(prefix + ".log")
    start_play(s, song, ("play rec on",))
    if s.until("rec_auto", 600):
        s.wait_until(s.at["rec_auto"] + 11.5)
        s.grab(prefix + ".wav")
    # 接缝可能在取录音的那几秒里就发生了(事件已经记下), 所以按"处理过几次"数, 不按"出现过几次"
    done = 0
    while done < seams and not s.crash and s.el() < 1200:
        s.until("gapless", 600)
        if "gapless" not in s.at:
            break
        t = max(s.at["gapless"], time.time())
        done += 1
        s.at.pop("gapless")
        s.wait_until(t + 1.5)
        s.shot(f"{prefix}_seam{done}.bmp")
        s.wait_until(t + 6)
        s.cmd("play", 1.2)
        s.cmd("mem", 1.5, echo=False)
        s.wait_until(t + 20)
    return finish(s, prefix)


def mode_cmd(song, prefix, plan):
    s = Session(prefix + ".log")
    start_play(s, song)
    if s.until("fade", 600):
        t = s.at["fade"]
        for delay, cmd in plan:
            s.wait_until(t + delay)
            s.cmd(cmd, 0.3)
        s.wait_until(t + plan[-1][0] + 16)
    return finish(s, prefix)


def mode_switch(song, prefix, sw_cmd):
    """第一遍: 录 6 秒当参考; 第二遍: 同一时刻录, 并在 2 秒后切歌"""
    s = Session(prefix + ".log")
    tp = start_play(s, song)
    s.wait_until(tp + 20)
    s.cmd("rec 6", 0.2)
    s.wait_until(tp + 27.5)
    s.grab(prefix + "_ref.wav")
    s.cmd("play stop", 1.0)
    tp = start_play(s, song)
    s.wait_until(tp + 20)
    s.cmd("rec 6", 0.2)
    s.wait_until(tp + 22.0)
    n_load = s.n.get("loading", 0)
    s.cmd(sw_cmd, 0.3)
    s.wait_until(tp + 27.8)
    s.grab(prefix + "_sw.wav")
    loads = s.n.get("loading", 0) - n_load
    last = max((t, k) for k, t in s.at.items() if k in ("playing", "paused", "idle"))[1]
    print(f"切歌命令之后 state: loading 出现了 {loads} 次; 现在的状态: {last}; "
          f"{'淡出了' if 'stop_fade' in s.at else '没有淡出(立即停)'}")
    return finish(s, prefix, ("play",))


def mode_tone(prefix):
    """不联网的停声淡出核对: 测试音走同一条混音链路。两遍: 一遍不淡出当参考; 一遍放到第 2000 毫秒时淡出 150 毫秒后停"""
    s = Session(prefix + ".log")
    time.sleep(6.0)                            # 测试音不依赖歌单, 不等它载入(慢的时段要两分钟)
    for tag, tail in (("_ref", ""), ("_sw", " fade 2000 150")):
        s.cmd("rec 6", 0.2)
        s.cmd("tone 440 4000 30" + tail, 5.0)   # 同步阻塞, 返回时声音已经放完 / 淡出完了
        s.grab(prefix + tag + ".wav")
    return finish(s, prefix, ())


def mode_pause(song, prefix):
    """第一遍: 出声后第 17 秒录 10 秒当参考; 第二遍: 同一时刻录, 1.5 秒后暂停, 4 秒后续播"""
    s = Session(prefix + ".log")
    tp = start_play(s, song)
    s.wait_until(tp + 17)
    s.cmd("rec 10", 0.2)
    s.wait_until(tp + 28)
    s.grab(prefix + "_ref.wav")
    tp = start_play(s, song)
    s.wait_until(tp + 17)
    s.cmd("rec 10", 0.2)
    s.wait_until(tp + 18.5)
    s.cmd("play pause", 0.3)
    s.wait_until(tp + 21.0)
    s.cmd("play pause", 0.3)
    s.wait_until(tp + 28.5)
    s.grab(prefix + "_in.wav")
    return finish(s, prefix, ("play",))


def main():
    args = sys.argv[1:]
    if args and args[0] == "tone":             # 不带歌单序号
        if len(args) != 2:
            print(__doc__)
            return 2
        os.makedirs(os.path.dirname(os.path.abspath(args[1])), exist_ok=True)
        return mode_tone(args[1])
    if len(args) < 3:
        print(__doc__)
        return 2
    mode, song, prefix = args[0], int(args[1]), args[2]
    os.makedirs(os.path.dirname(os.path.abspath(prefix)), exist_ok=True)
    if mode == "ref" and len(args) == 3:
        return mode_ref(song, prefix)
    if mode == "fade":
        return mode_fade(song, prefix, int(args[3]) if len(args) > 3 else 2)
    if mode == "cmd":
        plan = []
        for a in args[3:]:
            d, cmd = a.split(":", 1)
            plan.append((float(d), cmd.replace("_", " ")))
        if not plan:
            print(__doc__)
            return 2
        return mode_cmd(song, prefix, sorted(plan))
    if mode == "switch":
        return mode_switch(song, prefix, args[3].replace("_", " ") if len(args) > 3 else "play next")
    if mode == "pause" and len(args) == 3:
        return mode_pause(song, prefix)
    if mode == "tone" and len(args) == 2:
        return mode_tone(args[1])
    print(__doc__)
    return 2


if __name__ == "__main__":
    sys.exit(main())
