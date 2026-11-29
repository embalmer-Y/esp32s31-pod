#!/usr/bin/env python3
"""s31pod_console.py —— S31 Pod(鱼鹰 FAKE POD NANO PRO)USB-Serial/JTAG 控制台小工具

用法:
  python3 tools/s31pod_console.py identify
  python3 tools/s31pod_console.py capture [--reset] [--secs 30] [--log 文件]
  python3 tools/s31pod_console.py cmd [--wait 2] [--max 10] <命令> [<命令> ...]
  python3 tools/s31pod_console.py shot [--pre <命令>]... [--max 60] <输出.bmp>
  python3 tools/s31pod_console.py rec [--secs 5] [--pre <命令>] [--delay 秒] <输出.wav>
  python3 tools/s31pod_console.py grab <输出.mp3>   (这一首先收到的 96KB 压缩数据, 复现解码问题用)

identify : 只列出匹配到的端口与访问权限(不打开, 不需要串口权限)。
capture  : 抓取串口输出, 原样回显到标准输出并写到 --log(默认 /tmp/s31pod_console.log)。
           --reset 先硬复位芯片再抓(从应用启动开始看)。复位到主机重新枚举之间的最早
           几百毫秒日志会丢, 这是 USB-Serial/JTAG 的固有特性。
cmd      : 发送 CLI 命令并打印回显。每条命令等到连续 --wait 秒没有新输出, 或达到 --max 秒。
           CLI 每 ≤100ms 轮询一次 USB 输入, 命令里有中文也可以(UTF-8 直通)。
rec      : 录音(2026-11-28 加): 让板子把混音器送进 I2S 之前的数字样本录 N 秒, 收成 WAV(48k 立体声
           16 位)。用来分清"杂音"是数字流里就有的, 还是 I2S / DAC / 供电那一段加上去的: 这个文件在
           电脑上听着干净、耳机里有杂音 → 毛病在数字流之后。设备端传的期间会关日志; 结尾有校验和。
           2026-11-29 起设备端的 `rec N` 立刻返回, 这里等它录完再发 `rec get` 取; --get 只取不录
           (取 `play rec on` 之后淡出时自动录的那一段)。
shot     : 截屏(2026-11-28 加, M3): 让板子把 LVGL 当前画面(RGB565 原始像素)按 base64 分行送出来,
           收成 BMP(自上而下、24 位)。设备端传的期间会关日志; 结尾有校验和, 对不上自动重试。
           看图: python3 tools/bmp2png.py <文件.bmp>(用系统 python3, 要 Pillow)。

端口识别 —— 只操作这块板: VID 303a / PID 1001 且 USB 序列号等于 --serial
(默认 1C:29:04:D1:5B:F8, 2026-11-27 首次接入时记下)。经 /dev/serial/by-id 定位,
不按"第几个 ttyACM"猜: 本机 ttyACM0 也曾是 P4C5 板的 CH343(p4_cli.py /
serial_log.py 的端口约定), 按序号猜会操作到别的板。

DTR/RTS 约定(USB-Serial/JTAG 外设: EN = !(RTS 且 !DTR), 启动模式脚 = !(!RTS 且 DTR);
两线同时有效或同时无效都是安全态, 序列同 esptool 的 hard_reset):
  - 打开即把两线都置为有效(一次 SET_CONTROL_LINE_STATE 同时生效, 芯片忽略) → 只读不复位;
  - 硬复位 = DTR 无效(EN 拉低) ≥0.2s → RTS 无效(EN 释放)。

运行环境: 需要 pyserial, 用 IDF 的 python(先 `. ~/esp/esp-idf/export.sh`)。
烧录不经本工具, 走 tools/s31pod_flash.sh(许可的口径见那个脚本的头部)。
"""
import argparse
import base64
import errno
import glob
import os
import subprocess
import sys
import time

from serial_excl import open_exclusive  # 独占打开(依赖 pyserial)

VENDOR_ID = "303a"
PRODUCT_ID = "1001"
SERIAL_DEFAULT = "1C:29:04:D1:5B:F8"
BAUD = 115200
BY_ID_DIR = "/dev/serial/by-id"
LOG_DEFAULT = "/tmp/s31pod_console.log"

EXIT_NOT_FOUND = 2
EXIT_NO_ACCESS = 3
EXIT_BUSY = 4


def udev_prop(node, prop):
    """读 udev 属性(不需要设备权限); 读不到返回 None。"""
    try:
        out = subprocess.run(["udevadm", "info", "-q", "property", "-n", node],
                             capture_output=True, text=True, timeout=5).stdout
    except (OSError, subprocess.SubprocessError):
        return None
    for line in out.splitlines():
        if line.startswith(prop + "="):
            return line.split("=", 1)[1]
    return None


def find_port(serial_no):
    """按 USB 序列号定位端口并复核 VID/PID; 板子不在返回 None。"""
    want = f"usb-Espressif_USB_JTAG_serial_debug_unit_{serial_no}-if00"
    for link in sorted(glob.glob(os.path.join(BY_ID_DIR, "*"))):
        if os.path.basename(link) != want:
            continue
        node = os.path.realpath(link)
        if (udev_prop(node, "ID_VENDOR_ID"), udev_prop(node, "ID_MODEL_ID")) == (
                VENDOR_ID, PRODUCT_ID):
            return node
    return None


def permission_hint(node):
    user = os.environ.get("USER") or str(os.getuid())
    return (f"串口 {node} 无权限(当前用户 {user} 不在 dialout 组)。需要 sudo 密码, 请自行执行其一:\n"
            f"  一次性(重新插拔后失效): sudo setfacl -m u:{user}:rw {node}\n"
            f"  永久(重新登录后生效):   sudo usermod -aG dialout {user}")


def open_board(serial_no, tries=5):
    """打开端口(两线有效 = 不复位), 返回 serial 句柄。设备尚在重新枚举时按 0.3s 间隔重试。"""
    last = None
    for attempt in range(tries):
        node = find_port(serial_no)
        if node is None:
            last = "未找到板子(VID 303a/PID 1001, 序列号 %s)" % serial_no
        else:
            try:
                ser = open_exclusive(node, BAUD, dtr=True, rts=True)
                ser.timeout = 0.2
                return ser
            except OSError as exc:
                last = f"{node}: {exc}"
                if exc.errno in (errno.EACCES, errno.EPERM):
                    print(permission_hint(node), file=sys.stderr)
                    sys.exit(EXIT_NO_ACCESS)
                if exc.errno == errno.EBUSY:
                    print(f"{exc}(用 fuser -v {node} 查占用者)", file=sys.stderr)
                    sys.exit(EXIT_BUSY)
        if attempt + 1 < tries:
            time.sleep(0.3)
    sys.exit(f"打不开端口: {last}")


def close_quietly(ser):
    try:
        ser.close()
    except OSError:
        pass          # 芯片复位/掉线后句柄已失效


def hard_reset(ser):
    """EN 拉低 ≥0.2s 后释放。拉低瞬间 USB 设备即消失, 其后的异常一律忽略。"""
    try:
        ser.dtr = False            # (DTR=0, RTS=1) → EN 低
        time.sleep(0.2)
        ser.rts = False            # (0, 0) → EN 高, 芯片重新启动
    except OSError:
        pass


def emit(data):
    text = data.decode("utf-8", errors="replace")
    sys.stdout.write(text)
    sys.stdout.flush()
    return text


def cmd_identify(args):
    node = find_port(args.serial)
    if node is None:
        print(f"未找到 S31 Pod(VID {VENDOR_ID}/PID {PRODUCT_ID}, 序列号 {args.serial})")
        present = sorted(glob.glob(os.path.join(BY_ID_DIR, "*")))
        if present:
            print("当前在位的串口设备:")
            for link in present:
                print("  ", os.path.basename(link), "->", os.path.realpath(link))
        return EXIT_NOT_FOUND
    print(f"端口: {node}")
    for prop in ("ID_VENDOR", "ID_MODEL", "ID_SERIAL_SHORT", "ID_PATH", "ID_USB_DRIVER"):
        print(f"  {prop} = {udev_prop(node, prop)}")
    if os.access(node, os.R_OK | os.W_OK):
        print("  访问权限: 可读写")
        return 0
    print("  访问权限: 不可读写")
    print(permission_hint(node), file=sys.stderr)
    return EXIT_NO_ACCESS


def cmd_capture(args):
    ser = open_board(args.serial)
    if args.reset:
        hard_reset(ser)
        close_quietly(ser)
        time.sleep(0.2)
        ser = open_board(args.serial, tries=40)     # 等主机重新枚举(最长约 12s)
    ser.timeout = 0.5
    chunks = []
    deadline = time.time() + args.secs
    interrupted = None
    while time.time() < deadline:
        try:
            data = ser.read(4096)
        except OSError as exc:                      # 设备消失(复位/掉线)
            interrupted = exc
            break
        if data:
            chunks.append(emit(data))
    close_quietly(ser)
    text = "".join(chunks)
    with open(args.log, "w", encoding="utf-8") as f:
        f.write(text)
    if interrupted is not None:
        print(f"\n[端口中断: {interrupted}]")
    print(f"--- 抓到 {len(text)} 字符 -> {args.log}")
    return 0


def cmd_cmd(args):
    ser = open_board(args.serial)
    ser.timeout = 0.2
    try:
        ser.read(4096)                              # 丢掉积压输出
        for cmd in args.commands:
            ser.write((cmd + "\n").encode("utf-8"))
            print(f"\n>>> {cmd}")
            start = last = time.time()
            while time.time() - last < args.wait and time.time() - start < args.max:
                data = ser.read(4096)
                if data:
                    emit(data)
                    last = time.time()
    finally:
        close_quietly(ser)
    return 0


B64_CHARS = set(b"ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/=")
B64_STR = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/="   # 逐字符判断用


def bmp_header(w, h):
    """24 位、自上而下的 BMP 文件头(54 字节)"""
    import struct
    row = w * 3
    image_size = row * h
    return struct.pack("<2sIHHI", b"BM", 54 + image_size, 0, 0, 54) + \
        struct.pack("<IiiHHIIiiII", 40, w, -h, 1, 24, 0, image_size, 0, 0, 0, 0)


def cmd_shot(args):
    """截屏: 发 `shot`, 收到 SHOT-END 为止。数据是 RGB565 原始像素(每行 w×2 字节)的 base64,
    每行 base64 自足(字节数是 3 的倍数), 夹进来的别的行(日志 / 回显)跳过并计数。
    校验和对不上自动重试(最多 --tries 次)。"""
    ser = open_board(args.serial)
    ser.timeout = 0.5
    try:
        ser.read(4096)                              # 丢掉积压输出
        for attempt in range(1, args.tries + 1):
            rc, data, dims = shot_once(ser, args.max, args.pre, args.delay)
            if rc == 0:
                break
            print(f"shot: 第 {attempt} 次没成功({rc}), 重试" if attempt < args.tries else f"shot: {rc}")
        if rc != 0:
            return 1
        w, h = dims
        rows = bytearray()
        for y in range(h):                          # RGB565(小端) → RGB888
            row = data[y * w * 2:(y + 1) * w * 2]
            out = bytearray(w * 3)
            for x in range(w):
                px = row[2 * x] | (row[2 * x + 1] << 8)
                # BMP 的像素按 B, G, R 存
                out[3 * x] = (px & 0x1F) << 3
                out[3 * x + 1] = ((px >> 5) & 0x3F) << 2
                out[3 * x + 2] = ((px >> 11) & 0x1F) << 3
            rows += out
        with open(args.out, "wb") as f:
            f.write(bmp_header(w, h))
            f.write(rows)
        print(f"shot: {w}x{h} → {args.out}({len(rows) + 54} 字节)")
        return 0
    finally:
        close_quietly(ser)


def shot_once(ser, max_secs, pre=(), delay=0.0):
    """发一次 `shot` 并收数据。返回 (0, 像素字节, (w, h)) 或 (错误说明, None, None)。
    pre 里的命令在 `shot` 之前紧挨着发(抓 2 秒就消失的提示用)"""
    for c in pre:
        ser.write((c + "\n").encode("utf-8"))
    if pre and delay > 0:
        ser.read(65536)                     # 等的期间把输出读走(不清会积压)
        time.sleep(delay)
    ser.write(b"shot\n")
    t0 = time.time()
    dims = None
    chunks = []
    skipped = 0
    sum_want = None
    buf = b""
    while time.time() - t0 < max_secs and sum_want is None:
        data = ser.read(16384)
        if not data:
            continue
        buf += data
        while b"\n" in buf:
            line, buf = buf.split(b"\n", 1)
            s = line.decode("ascii", errors="replace").strip()
            if s.startswith("SHOT-BEGIN"):
                dims = tuple(int(v) for v in s.split()[1:3])
                continue
            if s.startswith("SHOT-END"):
                sum_want = int(s.split()[1])
                break
            if dims is None or not s or any(c not in B64_STR for c in s):
                skipped += 1
                continue
            try:
                chunks.append(base64.b64decode(s, validate=True))
            except ValueError:
                skipped += 1
    if sum_want is None:
        return f"{max_secs:g} 秒内没收到结尾(收到 {sum(len(c) for c in chunks)} 字节)", None, None
    data = b"".join(chunks)
    w, h = dims
    want_bytes = w * h * 2
    got_sum = sum(data) & 0xFFFF
    elapsed = time.time() - t0
    if len(data) != want_bytes or got_sum != sum_want:
        return (f"数据不完整 —— {len(data)} / {want_bytes} 字节, 校验和 {got_sum} / {sum_want}"
                f"(跳过 {skipped} 行, {elapsed:.1f} 秒)"), None, None
    print(f"shot: 传输 {want_bytes} 字节用 {elapsed:.1f} 秒({want_bytes / elapsed / 1024:.0f} KB/s), 跳过 {skipped} 行")
    return 0, data, dims


def cmd_rec(args):
    """录音: 发 `rec N`(立刻返回), 录完发 `rec get`, 收到 REC-END 为止, 写成 WAV。校验和对不上自动重试。"""
    ser = open_board(args.serial)
    ser.timeout = 0.5
    try:
        ser.read(4096)                              # 丢掉积压输出
        for attempt in range(1, args.tries + 1):
            rc, data = rec_once(ser, args.secs, args.max, args.pre, args.delay, args.get)
            if rc == 0:
                break
            print(f"rec: 第 {attempt} 次没成功({rc}), 重试" if attempt < args.tries else f"rec: {rc}")
        if rc != 0:
            return 1
        with open(args.out, "wb") as f:
            f.write(data)
        print(f"rec: {len(data)} 字节({len(data) // 4} 帧 = {len(data) * 1000 // 192000} 毫秒)→ {args.out}")
        return 0
    finally:
        close_quietly(ser)


def rec_once(ser, secs, max_secs, pre=(), delay=0.0, get_only=False):
    """录一次并收数据: `rec N` 立刻返回, 等它录完再 `rec get` 收。get_only = 不录, 只取已经录好的。
    返回 (0, WAV 字节) 或 (错误说明, None)"""
    for c in pre:
        ser.write((c + "\n").encode("utf-8"))
    if pre and delay > 0:
        ser.read(65536)
        time.sleep(delay)
    if get_only:
        return bulk_once(ser, "rec get", "REC", max_secs)
    ser.write(f"rec {secs}\n".encode("ascii"))
    time.sleep(secs + 0.8)                         # 固件从现在开始录 secs 秒(多等一点)
    return bulk_once(ser, "rec get", "REC", max_secs)


def cmd_grab(args):
    """抓压缩数据: 发 `pgrab`, 收到 GRAB-END 为止, 原样存成文件。"""
    ser = open_board(args.serial)
    ser.timeout = 0.5
    try:
        ser.read(4096)
        for attempt in range(1, args.tries + 1):
            rc, data = bulk_once(ser, "pgrab", "GRAB", 90.0, args.pre, args.delay)
            if rc == 0:
                break
            print(f"grab: 第 {attempt} 次没成功({rc}), 重试" if attempt < args.tries else f"grab: {rc}")
        if rc != 0:
            return 1
        with open(args.out, "wb") as f:
            f.write(data)
        print(f"grab: {len(data)} 字节 → {args.out}")
        return 0
    finally:
        close_quietly(ser)


def bulk_once(ser, command, tag, max_secs, pre=(), delay=0.0):
    """发一条命令, 收 tag-BEGIN / base64 / tag-END 的数据流。返回 (0, 字节) 或 (错误说明, None)"""
    for c in pre:
        ser.write((c + "\n").encode("utf-8"))
    if pre and delay > 0:
        ser.read(65536)
        time.sleep(delay)
    ser.write((command + "\n").encode("ascii"))
    t0 = time.time()
    want_bytes = None
    chunks = []
    skipped = 0
    sum_want = None
    buf = b""
    begin, end = tag + "-BEGIN", tag + "-END"
    while time.time() - t0 < max_secs and sum_want is None:
        data = ser.read(16384)
        if not data:
            continue
        buf += data
        while b"\n" in buf:
            line, buf = buf.split(b"\n", 1)
            s = line.decode("ascii", errors="replace").strip()
            if s.startswith(begin):
                want_bytes = int(s.split()[1])
                continue
            if s.startswith(end):
                sum_want = int(s.split()[1])
                break
            if want_bytes is None or not s or any(c not in B64_STR for c in s):
                skipped += 1
                continue
            try:
                chunks.append(base64.b64decode(s, validate=True))
            except ValueError:
                skipped += 1
    if sum_want is None:
        return f"{max_secs:g} 秒内没收到结尾(收到 {sum(len(c) for c in chunks)} 字节)", None
    data = b"".join(chunks)
    got_sum = sum(data) & 0xFFFF
    elapsed = time.time() - t0
    if len(data) != want_bytes or got_sum != sum_want:
        return (f"数据不完整 —— {len(data)} / {want_bytes} 字节, 校验和 {got_sum} / {sum_want}"
                f"(跳过 {skipped} 行, {elapsed:.1f} 秒)"), None
    print(f"rec: 传输 {want_bytes} 字节, 共 {elapsed:.1f} 秒, 跳过 {skipped} 行")
    return 0, data


def main():
    parser = argparse.ArgumentParser(description="S31 Pod USB-Serial/JTAG 控制台小工具")
    parser.add_argument("--serial", default=SERIAL_DEFAULT, help="板的 USB 序列号")
    sub = parser.add_subparsers(dest="action", required=True)

    p = sub.add_parser("identify", help="定位端口并检查访问权限(不打开)")
    p.set_defaults(func=cmd_identify)

    p = sub.add_parser("capture", help="抓取串口输出")
    p.add_argument("--reset", action="store_true", help="先硬复位再抓")
    p.add_argument("--secs", type=float, default=30.0)
    p.add_argument("--log", default=LOG_DEFAULT)
    p.set_defaults(func=cmd_capture)

    p = sub.add_parser("cmd", help="发送 CLI 命令并打印回显")
    p.add_argument("--wait", type=float, default=2.0, help="连续无输出多少秒算结束")
    p.add_argument("--max", type=float, default=10.0, help="每条命令读取上限秒数")
    p.add_argument("commands", nargs="+")
    p.set_defaults(func=cmd_cmd)

    p = sub.add_parser("rec", help="录音: 把混音器的输出(送进 I2S 之前)录成 WAV 文件")
    p.add_argument("--secs", type=int, default=5, help="录几秒(1~10)")
    p.add_argument("--max", type=float, default=90.0, help="最长等多少秒")
    p.add_argument("--tries", type=int, default=3, help="校验不过时最多重试几次")
    p.add_argument("--pre", action="append", default=[], help="录音前先发的 CLI 命令(可多次)")
    p.add_argument("--delay", type=float, default=0.0, help="前置命令之后等多少秒再开始录")
    p.add_argument("--get", action="store_true", help="不录, 只取回已经录好的(播放器 play rec on 自动录的那一段)")
    p.add_argument("out", help="输出 .wav 文件")
    p.set_defaults(func=cmd_rec)

    p = sub.add_parser("grab", help="抓压缩数据: 这一首先收到的 96KB(MP3 流), 原样存成文件")
    p.add_argument("--tries", type=int, default=3)
    p.add_argument("--pre", action="append", default=[])
    p.add_argument("--delay", type=float, default=0.0)
    p.add_argument("out", help="输出文件(.mp3)")
    p.set_defaults(func=cmd_grab)

    p = sub.add_parser("shot", help="截屏: 把板子当前的 LVGL 画面收成 BMP 文件")
    p.add_argument("--max", type=float, default=60.0, help="最长等多少秒")
    p.add_argument("--tries", type=int, default=3, help="校验不过时最多重试几次")
    p.add_argument("--pre", action="append", default=[], help="截图前先发的 CLI 命令(可多次)")
    p.add_argument("--delay", type=float, default=0.0, help="前置命令之后等多少秒再截(抓 2 秒的提示用)")
    p.add_argument("out", help="输出 .bmp 文件")
    p.set_defaults(func=cmd_shot)

    args = parser.parse_args()
    return args.func(args)


if __name__ == "__main__":
    sys.exit(main())
