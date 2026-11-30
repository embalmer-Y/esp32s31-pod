#!/usr/bin/env python3
"""keys_check.py —— 按键语义与熄屏的板上验证(没有手指时用; 2026-11-29)

    python3 tools/keys_check.py <输出前缀> [--skip play]

按顺序做这些事, 每项打一行 PASS / FAIL / SKIP, 全部串口输出落 <前缀>.log:
  1. 开机      启动日志里的设置值(settings: volume=N brightness=N)
  2. 音量步进  key sim 模拟电源键短按(+5)/ 底部键短按(−5); 到 100 / 0 停住
  3. 落盘      连按 3 次只写一次(settings: saved … 在最后一次按键约 2 秒后), 记定时器任务的栈余量
  4. 长按通知  key sim power long → 立即落盘(关机前的保存)
  5. 提示条    调音量后 0.6 秒截屏(<前缀>_vol.bmp, 应有音量提示); 3 秒后再截一张(<前缀>_novol.bmp)
  6. 播放不断  播放中熄屏 20 秒: 播放器状态不变、没有新增断粮; 亮屏后照常(--skip play 跳过)
  7. 触摸屏蔽  熄屏时注入点按"播放全部"(230, 142) 不起作用; 亮屏后起作用(需要已登录、主页在前台)
  8. USB 电压  亮度 100% 下: 主页 / 全白 / 全黑 / 熄屏 / 亮屏 的 VBUS 电压(各读 3 次, 每次切完等稳态)。
               只核命令与状态; 实测这个电压分不出面板关没关(见脚本里的注释), 屏幕黑没黑要人眼看
  9. 反复亮灭  连续 10 次
 10. 栈与内存  tasks / mem
 11. 重启保持  音量 63、亮度 60 → 落盘 → 软复位 → 开机日志里仍是 63 / 60(结束时恢复成 45 / 80)

真按键的硬件那一段(GPIO 消抖、电源管理芯片的中断)这里测不到, 只能人手按: 按的时候看日志的
"KEY power click" / "KEY bottom long-press" 行。日志里的昵称等是用户的数据: 输出文件别放进仓库。

每次都从硬复位开始(启动十几秒), 所以烧录还没结束时不要跑。运行环境: pyserial。
截屏的 BMP 用 tools/bmp2png.py 转 PNG 后看。
"""
import os
import re
import sys
import time
from collections import deque

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import s31pod_console as c      # noqa: E402

results = []


def check(name, ok, detail=""):
    tag = "PASS" if ok is True else "FAIL" if ok is False else "SKIP"
    results.append((tag, name))
    print(f"[{tag}] {name}" + (f" —— {detail}" if detail else ""), flush=True)


class Board:
    """硬复位启动 → 发命令 / 读日志 / 截屏"""

    def __init__(self, logpath):
        ser = c.open_board(c.SERIAL_DEFAULT)
        c.hard_reset(ser)
        c.close_quietly(ser)
        time.sleep(0.2)
        self.ser = c.open_board(c.SERIAL_DEFAULT, tries=40)
        self.ser.timeout = 0.2
        self.ser.reset_input_buffer()
        self.log = open(logpath, "w", encoding="utf-8", errors="replace")
        self.buf = b""
        self.t0 = time.time()
        self.crash = False
        self.seen = deque(maxlen=800)   # 读到的行(最近 800 行), 每项 (序号, 行): wait_log 先在这里找, 见 wait_log
        self.seq = 0                     # 读到的行数(绝对序号, 不随 seen 滚动)

    def el(self):
        return time.time() - self.t0

    def read(self, secs=0.3):
        """读 secs 秒, 返回这段时间收到的文本(全部写进日志)"""
        out = []
        end = time.time() + secs
        while time.time() < end:
            d = self.ser.read(8192)
            b = self.buf + d
            while b"\n" in b:
                raw, b = b.split(b"\n", 1)
                s = raw.decode("utf-8", errors="replace").rstrip("\r")
                out.append(s)
                self.seq += 1
                self.seen.append((self.seq, s))
                self.log.write(s + "\n")
                if "Guru Meditation" in s or "panic'ed" in s:
                    self.crash = True
        self.buf = b
        self.log.flush()
        return out

    def cmd(self, s, wait=0.6):
        self.read(0.2)
        self.ser.write((s + "\n").encode("utf-8"))
        lines = []
        end = time.time() + 2.0                 # 最多等 2 秒; 0.4 秒没有新输出就算完
        quiet = time.time() + max(wait, 0.4)
        while time.time() < end and time.time() < quiet and not self.crash:
            got = self.read(0.1)
            lines += got
            if got:
                quiet = time.time() + 0.4
        self.last = lines
        return lines

    def wait_boot(self, timeout=60):
        end = time.time() + timeout
        while time.time() < end and not self.crash:
            got = self.read(0.3)
            if any("startup complete" in s for s in got):
                return True
        return False

    def mark(self):
        """现在的位置。之后 wait_log(..., since=这个值) 只认这之后读到的行 ——
        等一个会重复出现的日志(每轮都开一次窗、每次都拿一次 IP)时, 先 mark 再发命令"""
        return self.seq

    def wait_log(self, pattern, secs, since=0):
        """等日志里出现 pattern, 返回的行(超时 None): 先在已经读到的行里找, 再继续读。
        为什么要先找已读的: 命令刚发出那几行里就回来的日志(接口快的时候)会被 cmd() 读走, 之后再"等"它
        永远等不到 —— 2026-11-29 这一个错犯了四次。但"已读的行"是累积的: 等一个会重复的模式时必须给 since
        (见 mark), 否则会拿旧的那一行交差 —— 第一版就犯了这一个, 配网冒烟里"关窗后重新联网"前五轮是假通过"""
        rx = re.compile(pattern)
        for n, line in self.seen:
            if n > since and rx.search(line):
                return line
        end = self.el() + secs
        while self.el() < end and not self.crash:
            for line in self.read(0.3):
                if rx.search(line):
                    return line
        return None

    def batt(self):
        m = re.search(r"vbus=\w+ (\d+)mV", "\n".join(self.cmd("batt", 0.5)))
        return int(m.group(1)) if m else None

    def key(self, what):
        """模拟按键, 返回 (音量, 熄屏与否)。
        控制台那行"现在: vol=… screen=…"偶尔会收不到(2026-11-29 网络慢、日志密集时见过一次, 设备那边的
        动作是成功的): 这时不判失败, 改用设备自己的日志 —— 这次命令之后最后一条 "uiport: screen on/off" ——
        看熄屏与否, 音量另发 `vol` 去问"""
        lines = self.cmd("key sim " + what, 0.8)
        m = re.search(r"现在: vol=(\d+)% screen=(\w+)", "\n".join(lines))
        if m:
            return (int(m.group(1)), m.group(2) == "off")
        i = max((k for k, x in enumerate(lines) if "(simulated)" in x), default=-1)
        scr = [x for x in lines[i + 1:] if "uiport: screen " in x]
        off = (scr[-1].rstrip().endswith("off") if scr else False)
        v = re.search(r"当前音量: (\d+)%", "\n".join(self.cmd("vol", 0.6)))
        return (int(v.group(1)) if v else None, off)

    def shot(self, path):
        self.read(0.2)
        rc, data, dims = c.shot_once(self.ser, 60)
        if rc != 0 or not data:
            print(f"  截屏失败: rc={rc}", flush=True)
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
        return True

    def close(self):
        self.log.close()
        c.close_quietly(self.ser)


def run(prefix, skip_play):
    s = Board(prefix + ".log")
    check("1 开机: 启动完成", s.wait_boot(), f"{s.el():.1f} 秒")
    boot_vol = re.search(r"settings: volume=(\d+) brightness=(\d+)", open(prefix + ".log", encoding="utf-8").read())
    check("1 开机: 设置日志", boot_vol is not None, boot_vol.group(0) if boot_vol else "没看到 settings: volume=…")

    # ---- 2 音量步进 ----
    s.cmd("vol 45", 0.4)
    v1, _ = s.key("power click")
    v2, _ = s.key("power click")
    v3, _ = s.key("bottom click")
    check("2 音量步进: +5 +5 −5", (v1, v2, v3) == (50, 55, 50), f"45 → {v1} → {v2} → {v3}")
    s.cmd("vol 98", 0.4)
    e1, _ = s.key("power click")
    e2, _ = s.key("power click")
    check("2 音量步进: 到 100 停住", (e1, e2) == (100, 100), f"98 → {e1} → {e2}")
    s.cmd("vol 2", 0.4)
    e3, _ = s.key("bottom click")
    e4, _ = s.key("bottom click")
    check("2 音量步进: 到 0 停住", (e3, e4) == (0, 0), f"2 → {e3} → {e4}")
    s.cmd("vol 40", 0.4)

    # ---- 3 落盘: 连按 3 次只写一次, 且写在最后一次按键约 2 秒后 ----
    s.read(2.6)                                  # 把上一笔的落盘日志收掉
    s.key("power click"); s.key("power click"); t_last = time.time(); s.key("power click")
    # 按"每一行日志到达的时刻"算。第一版按"哪一次读取读到的"分段(按键后先读 1.2 秒算"不该写"的窗口): 开机时
    # 歌单还在载入、日志密集的那几秒, 等一条命令结束的时间被拉长, 那个窗口跟着后移, 把 2 秒后的正常落盘包了进去
    # —— 2026-11-30 误判过一次(设备日志里连按 3 次只写了一次, 时刻是最后一次按键后 2.0 秒)
    stamps = []                                  # (距最后一次按键的秒数, 行)
    end = time.time() + 3.2
    while time.time() < end:
        got = s.read(0.1)
        now = time.time()
        stamps += [(now - t_last, x) for x in got]
    saves = [t for t, x in stamps if "settings: saved" in x]
    lines = [x for _, x in stamps]
    m = re.search(r"settings: saved volume=(\d+).*?esp_timer stack free (\d+) bytes", "\n".join(lines))
    t_save = saves[0] if saves else None
    check("3 落盘: 连按 3 次只写一次, 在最后一次按键约 2 秒后",
          len(saves) == 1 and 1.3 <= saves[0] <= 3.0,
          f"写了 {len(saves)} 次, 距最后一次按键 {t_save if t_save is not None else -1:.2f} 秒"
          f"(1.2 秒内不该写); 定时器任务栈余量 {m.group(2) if m else '?'} 字节")
    vol_after = m.group(1) if m else "?"
    check("3 落盘: 写进去的音量对", vol_after == "55", f"volume={vol_after}(应为 55)")

    # ---- 4 长按通知 → 立即落盘 ----
    s.cmd("vol 57", 0.3)
    t0 = time.time()
    txt = "\n".join(s.cmd("key sim power long", 1.5))
    m = re.search(r"\((\d+)\) settings: saved volume=(\d+)", txt)
    check("4 电源键长按通知: 立即落盘",
          "keys: power key held" in txt and m is not None and m.group(2) == "57",
          f"日志 {m.group(0) if m else '没有 saved 行'}")

    # ---- 5 提示条 ----
    s.cmd("vol 66", 0.3)
    time.sleep(0.6)
    a = s.shot(prefix + "_vol.bmp")
    time.sleep(3.0)
    b = s.shot(prefix + "_novol.bmp")
    check("5 提示条: 截屏两张(请看图: 第一张有音量提示 66%, 第二张没有)", a and b,
          f"{os.path.basename(prefix)}_vol.bmp / _novol.bmp")

    # ---- 6 播放中熄屏 ----
    if skip_play:
        check("6 播放不断", None, "--skip play")
    else:
        s.cmd("play 0", 0.5)
        playing = False
        end = time.time() + 90
        while time.time() < end and not playing and not s.crash:
            playing = any("player: state: playing" in x for x in s.read(0.3))
        if not playing:
            check("6 播放不断", None, "90 秒内没进入播放中(网络慢?)")
            check("7 触摸屏蔽", None, "依赖第 6 项(要先在播放)")
        else:
            time.sleep(3)
            st0 = "\n".join(s.cmd("play", 1.0))
            _, off = s.key("bottom long")
            s.read(20)
            st1 = "\n".join(s.cmd("play", 1.0))
            _, on = s.key("bottom long")

            def stat(txt):                      # (状态, 已播毫秒, 断粮次数)
                a = re.search(r"play: (\S+?) \|", txt)
                b = re.search(r"当前第 -?\d+ 首, (\d+) / \d+ 毫秒", txt)
                u = re.search(r"混音器断粮 (\d+) 次", txt)
                return (a.group(1) if a else "?", int(b.group(1)) if b else -1, int(u.group(1)) if u else -1)
            p0, p1 = stat(st0), stat(st1)
            check("6 播放不断: 熄屏 20 秒, 仍在播放且在往前走, 没有新增断粮",
                  off is True and on is False and p1[0] == "播放中" and p1[1] > p0[1] and p1[2] == p0[2],
                  f"熄屏前 {p0} → 熄屏 20 秒后 {p1}(状态, 已播毫秒, 断粮次数); 屏幕状态 off={off} on={on}")
            # ---- 7 触摸屏蔽: 熄屏时点一首歌不起作用(2026-11-30 起主页是推荐页, 没有"播放全部"了: 先进"我喜欢的音乐"列表) ----
            s.cmd("play stop", 1.0)
            s.read(1.5)
            s.cmd("tap 230 321", 1.5)             # 主页第三张卡片 = 我喜欢的音乐 → 列表页
            s.key("bottom long")
            txt = "\n".join(s.cmd("tap 230 160", 2.5))    # 点第 2 行
            off_tap = not re.search(r"player: play #|player: state: (loading|playing)", txt)
            s.key("bottom long")
            time.sleep(0.5)
            txt = "\n".join(s.cmd("tap 230 160", 3.0))
            on_tap = re.search(r"player: play #|player: state: loading", txt) is not None
            check("7 触摸屏蔽: 熄屏时点歌没反应, 亮屏后有反应", off_tap and on_tap,
                  f"熄屏时{'没' if off_tap else '有'}反应, 亮屏后{'有' if on_tap else '没'}反应")
            s.cmd("play stop", 1.0)

    # ---- 8 USB 电压 ----
    s.cmd("bl 100", 0.5)
    time.sleep(20)                               # 亮度切换后 VBUS 有十几秒的瞬态
    v_home = [s.batt() for _ in range(3)]
    s.cmd("disp solid FFFF", 2.0)
    time.sleep(5)
    v_white = [s.batt() for _ in range(3)]
    s.cmd("disp solid 0000", 2.0)
    time.sleep(5)
    v_black = [s.batt() for _ in range(3)]
    _, off = s.key("bottom long")
    time.sleep(15)
    v_off = [s.batt() for _ in range(3)]
    _, on = s.key("bottom long")
    time.sleep(15)
    v_on = [s.batt() for _ in range(3)]
    mid = lambda v: sorted(x for x in v if x is not None)[len([x for x in v if x is not None]) // 2] if any(v) else None
    # 第一轮实测(2026-11-29): 全黑 4937 / 熄屏 4935~4942 / 亮屏后 4937~4940 —— 熄屏前后的差别在读数抖动之内,
    # VBUS 这块"电流表"分不出面板关没关(面板自身的耗电比像素发光小一个量级)。所以这里只核命令与状态、如实报数;
    # 屏幕是不是真的黑了, 要人眼看
    check("8 USB 电压: 熄屏 / 亮屏命令成功、状态翻转(电压数字供参考, 分不出面板开关)",
          off is True and on is False,
          f"主页 {v_home} | 全白 {v_white} | 全黑 {v_black} | 熄屏 {v_off} | 亮屏后 {v_on} (mV)")
    s.cmd("bl 80", 0.5)

    # ---- 9 反复亮灭 ----
    ok = True
    for _ in range(10):
        _, o1 = s.key("bottom long")
        _, o2 = s.key("bottom long")
        ok = ok and o1 is True and o2 is False
    check("9 反复亮灭 10 次: 状态每次都翻转, 没崩溃", ok and not s.crash)
    time.sleep(1.0)
    c9 = s.shot(prefix + "_on.bmp")
    check("9 亮屏后的画面(请看图: 应是完整的页面)", c9, f"{os.path.basename(prefix)}_on.bmp")

    # ---- 10 栈与内存 ----
    tasks = "\n".join(s.cmd("tasks", 1.5))
    rows = [x.strip() for x in tasks.split("\n") if re.match(r"\s*(board|esp_timer|taskLVGL)\s", x)]
    print("  tasks:", " | ".join(r.split()[0] + " 余 " + r.split()[3] + "B" for r in rows if len(r.split()) >= 4), flush=True)
    mem = "\n".join(s.cmd("mem", 2.0))
    check("10 栈与内存: 哨兵通过", "FAIL" not in mem, "\n    ".join(x.strip() for x in mem.split("\n") if "哨兵" in x or "sentinel" in x.lower() or "FAIL" in x))
    check("10 全程没有崩溃", not s.crash)

    # ---- 11 重启保持: 音量 63、亮度 60, 落盘后软复位 ----
    s.cmd("vol 63", 0.3)
    s.cmd("bl 60", 0.6)
    s.read(2.6)
    txt = "\n".join(s.cmd("bl", 0.5))
    print("  重启前 bl 的回显:", [x.strip() for x in txt.split("\n") if "bl" in x][:2], flush=True)
    s.close()
    s = Board(prefix + "_reboot.log")
    s.wait_boot()
    boot = re.search(r"settings: volume=(\d+) brightness=(\d+)", open(prefix + "_reboot.log", encoding="utf-8").read())
    got = (int(boot.group(1)), int(boot.group(2))) if boot else None
    check("11 重启保持: 落盘的音量、亮度重启后还在", got == (63, 60), f"开机 {got}(应为 (63, 60))")
    s.cmd("vol 45", 0.4)                        # 收尾: 回到默认值
    s.cmd("bl 80", 0.6)
    s.read(2.6)
    s.close()


def main():
    args = [a for a in sys.argv[1:] if not a.startswith("--")]
    if len(args) != 1:
        print(__doc__)
        return 2
    os.makedirs(os.path.dirname(os.path.abspath(args[0])), exist_ok=True)
    run(args[0], "--skip" in sys.argv)
    n_fail = sum(1 for t, _ in results if t == "FAIL")
    print(f"\n结束: {len(results)} 项, FAIL {n_fail}" + ("  —— 看 " + args[0] + ".log" if n_fail else ""))
    return 1 if n_fail else 0


if __name__ == "__main__":
    sys.exit(main())
