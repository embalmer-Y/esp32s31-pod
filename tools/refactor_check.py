#!/usr/bin/env python3
"""refactor_check.py —— 重构期间"行为没变"的板上证据: 采一组基线, 之后每改一批就和基线比(2026-11-29)

    python3 tools/refactor_check.py capture <目录>      采集: 逐页截屏 + 一批控制台命令的输出
    python3 tools/refactor_check.py compare <基线目录> <新目录>

采集(从硬复位开始, 所以烧录还没结束时不要跑):
  截屏(都是当前画面的原始像素, BMP): 触摸测试页 / 配网页 / 联网状态页 / 登录页 / 主页静止 / 主页播放中 /
        主页暂停 / 音量提示条 / "已跳过"提示条 / 亮屏后的画面。主页载入中的那一张尽力而为(文件名 lib_loading)
  命令输出: help key mem memcheck tasks batt audio dac vol bl net prov login ncm play tp —— 去掉日志时间戳后存文本

比较:
  截屏逐像素比, 报告不同的像素数和外接矩形。主页那几张、触摸页要求零差异; 配网页 / 联网页 / 登录页含动态信息
  (热点名、IP、电量、时间)或用户数据, 只报告、不判失败 —— 它们用来给"是不是整个布局都变了"兜底。
  新采集里缺某张(网络慢没起播)记 SKIP, 不算失败, 但要知道那张这次没比。
  命令输出: 去掉日志时间戳后比。默认做"数字无关"的结构比较(所有数字换成 #) —— 内存水位、栈余量、信号强度、
  播放统计每次都不一样; EXACT 里的命令输出是稳定的, 逐字符比。对不上时先忽略两边多 / 少的日志行再看一次
  (异步日志随时会插进某一边)。
  输出里有用户的歌名、昵称、热点名: 采集目录放仓库外(比如 ~/scratch/), 不要放进仓库。

运行环境: pyserial(系统 python3 就有)。复用 keys_check.py 里的串口会话。
"""
import difflib
import os
import re
import sys
import time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import keys_check as k      # noqa: E402

# (文件名, 判定方式, 采集步骤) —— 顺序执行
STRICT = "strict"      # 必须零差异
REPORT = "report"      # 只报告
CMDS = ["help", "key", "mem", "memcheck", "tasks", "batt", "audio", "dac", "vol", "bl",
        "net", "prov", "login", "ncm", "play", "tp"]
# 输出稳定、逐字符比的命令(login 不在其中: 它带着登录态任务的栈水位, 每次启动会差几个字节)
EXACT = {"help", "key", "bl", "vol", "dac", "memcheck", "prov", "tp"}
LOG_LINE = re.compile(r"^[IWEDV] \S")             # 异步日志行(去掉时间戳之后的样子)
NUM = re.compile(r"-?\d+")
HEX = re.compile(r"0x[0-9a-fA-F]+")


def norm(lines):
    """去掉日志行的时间戳(级别 + 毫秒)。日志行本身留着: 有的命令(mem)自己的输出就是一行日志"""
    return [re.sub(r"^([IWEDV]) \(\d+\) ", r"\1 ", x) for x in lines]


def no_async(lines):
    """去掉日志行 —— 只在两边对不上的时候用来兜底: 异步日志随时会插进某一边"""
    return [x for x in lines if not LOG_LINE.match(x)]


UNORDERED = {"tasks"}                           # 行序每次启动可能不同(系统任务表的次序): 排序后再比


STATE_LINES = {                            # 取决于"之前播过什么"的行: 只留标签(每行开头到第一个冒号 / 括号之前)
    "play": ("  play 诊断:",),
}


def canon(cmd, lines):
    if cmd in EXACT:
        return lines
    out = []
    for x in lines:
        for prefix in STATE_LINES.get(cmd, ()):
            if x.startswith(prefix):
                x = prefix + " …"
                break
        out.append(NUM.sub("#", HEX.sub("#", x)))
    if cmd in UNORDERED:
        out = sorted(x for x in out if not x.startswith("  任务 "))   # 表头偶尔被多抓一条
    return out


def read_bmp(path):
    """读 24 位 BMP → (宽, 高, 像素, 每行字节数)。像素统一成自上而下的行序"""
    d = open(path, "rb").read()
    off = int.from_bytes(d[10:14], "little")
    w = int.from_bytes(d[18:22], "little", signed=True)
    h = int.from_bytes(d[22:26], "little", signed=True)      # 负数 = 自上而下存(截屏就是这种)
    bpp = int.from_bytes(d[28:30], "little")
    if bpp != 24 or w <= 0 or h == 0:
        raise ValueError(f"{path}: 不是 24 位 BMP")
    top_down = h < 0
    h = abs(h)
    row = (w * 3 + 3) & ~3
    px = bytearray(d[off:off + row * h])
    if len(px) != row * h:
        raise ValueError(f"{path}: 数据不完整")
    if not top_down:                       # 自下而上 → 翻转行序
        px = b"".join(px[y * row:(y + 1) * row] for y in range(h - 1, -1, -1))
    return w, h, bytes(px), row


def bmp_diff(a, b):
    """返回 (不同像素数, (x0, y0, x1, y1) 或 None)"""
    w, h, da, ra = read_bmp(a)
    w2, h2, db, rb = read_bmp(b)
    if (w, h) != (w2, h2):
        return -1, None
    if da == db:
        return 0, None                      # 快速路径: 整幅字节相同
    n = 0
    box = [w, h, -1, -1]
    for y in range(h):                      # 先按整行比(460 次大块比较), 只在不一样的行里逐像素定位
        pa, pb = y * ra, y * rb
        rowa, rowb = da[pa:pa + w * 3], db[pb:pb + w * 3]
        if rowa == rowb:
            continue
        for x in range(w):
            i = x * 3
            if rowa[i:i + 3] != rowb[i:i + 3]:
                n += 1
                if x < box[0]: box[0] = x
                if y < box[1]: box[1] = y
                if x > box[2]: box[2] = x
                if y > box[3]: box[3] = y
    return n, (tuple(box) if n else None)


def stop_player(s, settle=1.5):
    """让播放器停下并等它稳住: 每张截屏之前都先归零, 网络快慢才不会影响画面"""
    s.cmd("play stop", 0.6)
    s.read(settle)


def capture(outdir):
    os.makedirs(os.path.join(outdir, "shots"), exist_ok=True)
    os.makedirs(os.path.join(outdir, "cmds"), exist_ok=True)
    s = k.Board(os.path.join(outdir, "session.log"))
    s.wait_boot()
    home = False
    end = s.el() + 150
    while s.el() < end and not home and not s.crash:
        home = any("page -> 4" in x for x in s.read(0.3))
    if home:
        s.shot(os.path.join(outdir, "shots", "lib_loading.bmp"))        # 尽力而为: 多半还在载入
    for name, page in (("touch", "touch"), ("prov", "prov"), ("net", "net"), ("login", "login")):
        s.cmd("page " + page, 1.0)
        s.read(0.8)
        s.shot(os.path.join(outdir, "shots", f"page_{name}.bmp"))
    s.cmd("page auto", 1.0)
    # 主页静止: 等歌单载完(最多再等 3 分钟)
    end = s.el() + 180
    while s.el() < end and not s.crash:
        if any("library: ready" in x for x in s.read(0.3)):
            break
    stop_player(s, 2.0)
    s.shot(os.path.join(outdir, "shots", "home_idle.bmp"))

    def wait_playing(secs):
        end = s.el() + secs
        while s.el() < end and not s.crash:
            if any("player: state: playing" in x for x in s.read(0.3)):
                return True
        return False
    s.cmd("play 0", 0.5)
    if wait_playing(90):
        s.read(3.0)
        s.shot(os.path.join(outdir, "shots", "home_playing.bmp"))
        s.cmd("play pause", 1.5)
        s.read(1.0)
        s.shot(os.path.join(outdir, "shots", "home_paused.bmp"))
    else:
        print("  (没起播: 播放中 / 暂停两张没有采到)")
    stop_player(s)
    s.cmd("vol 66", 0.3)
    time.sleep(0.6)
    s.shot(os.path.join(outdir, "shots", "hint_volume.bmp"))
    s.read(3.0)
    # "已跳过"提示: 播一首账号播不了的(第 131 首); 歌单变了就采不到, 不算失败
    first = s.cmd("play 130", 0.3)            # 结论可能在命令返回前就到了(接口快的时候)
    hit = any("not playable" in x for x in first)
    end = s.el() + 40
    while s.el() < end and not hit and not s.crash:
        hit = any("not playable" in x for x in s.read(0.2))
    if hit:
        time.sleep(0.4)
        s.shot(os.path.join(outdir, "shots", "hint_toast.bmp"))
    else:
        print("  (没触发'已跳过': 这一张没有采到)")
    stop_player(s, 2.5)                    # 这一步会起播(跳到下一首), 一定要停掉
    s.key("bottom long")
    s.read(1.0)
    s.key("bottom long")
    s.read(1.2)
    s.shot(os.path.join(outdir, "shots", "home_after_screen_on.bmp"))
    s.cmd("vol 45", 0.4)
    stop_player(s, 3.0)                    # 等音量的落盘日志输出完, 别让它插进命令快照里

    for c in CMDS:
        lines = norm(s.cmd(c, 1.2))
        with open(os.path.join(outdir, "cmds", re.sub(r"[^a-z]", "_", c) + ".txt"), "w", encoding="utf-8") as f:
            f.write("\n".join(lines) + "\n")
    crash = s.crash
    s.close()
    print(f"采集完成 → {outdir}" + ("  (!! 板子崩溃过)" if crash else ""))


def compare(base, new):
    fails = 0
    skips = 0
    print("== 截屏 ==")
    bdir, ndir = os.path.join(base, "shots"), os.path.join(new, "shots")
    for f in sorted(os.listdir(bdir)):
        if not f.endswith(".bmp"):
            continue
        mode = REPORT if f.startswith(("page_prov", "page_net", "page_login")) or f == "lib_loading.bmp" else STRICT
        bp = os.path.join(bdir, f)
        if not os.path.exists(bp):
            print(f"  [{mode:6}] {f}: 基线里没有这张, 没法比")
            if mode == STRICT:
                fails += 1
            continue
        if not os.path.exists(os.path.join(ndir, f)):
            print(f"  [{mode:6}] {f}: SKIP(这次没采到)")
            skips += 1
            continue
        n, box = bmp_diff(bp, os.path.join(ndir, f))
        if n < 0:
            print(f"  [{mode:6}] {f}: 尺寸不一样")
            fails += 1
        elif n == 0:
            print(f"  [{mode:6}] {f}: 完全一致")
        else:
            print(f"  [{mode:6}] {f}: {n} 个像素不同, 范围 x{box[0]}~{box[2]} y{box[1]}~{box[3]}")
            if mode == STRICT:
                fails += 1
    print("== 命令输出 ==")
    cdir = os.path.join(new, "cmds")
    for f in sorted(os.listdir(cdir)):
        bp = os.path.join(base, "cmds", f)
        if not os.path.exists(bp):
            print(f"  {f}: 基线里没有")
            fails += 1
            continue
        cmd = f[:-4]
        a = canon(cmd, norm(open(bp, encoding="utf-8").read().split("\n")))
        b = canon(cmd, norm(open(os.path.join(cdir, f), encoding="utf-8").read().split("\n")))
        if a == b:
            print(f"  {f}: 一致" + ("" if cmd in EXACT else "(结构)"))
        elif [x for x in no_async(a)] == [x for x in no_async(b)]:
            print(f"  {f}: 一致(忽略插进来 / 少掉的日志行)")
        else:
            print(f"  {f}: 有差异")
            fails += 1
            for line in list(difflib.unified_diff(a, b, "base", "new", lineterm="", n=0))[2:30]:
                print("      " + line[:150])
    print(f"\n结论: {'一致' if fails == 0 else str(fails) + ' 处不一致, 看上面'}" + (f"(SKIP {skips} 张没采到)" if skips else ""))
    return 1 if fails else 0


def main():
    a = sys.argv[1:]
    if len(a) >= 2 and a[0] == "capture":
        capture(a[1])
        return 0
    if len(a) >= 3 and a[0] == "compare":
        return compare(a[1], a[2])
    print(__doc__)
    return 2


if __name__ == "__main__":
    sys.exit(main())
