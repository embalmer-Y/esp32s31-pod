#!/usr/bin/env python3
"""s31pod_console.py —— S31 Pod(鱼鹰 FAKE POD NANO PRO)USB-Serial/JTAG 控制台小工具

用法:
  python3 tools/s31pod_console.py identify
  python3 tools/s31pod_console.py capture [--reset] [--secs 30] [--log 文件]
  python3 tools/s31pod_console.py cmd [--wait 2] [--max 10] <命令> [<命令> ...]

identify : 只列出匹配到的端口与访问权限(不打开, 不需要串口权限)。
capture  : 抓取串口输出, 原样回显到标准输出并写到 --log(默认 /tmp/s31pod_console.log)。
           --reset 先硬复位芯片再抓(从应用启动开始看)。复位到主机重新枚举之间的最早
           几百毫秒日志会丢, 这是 USB-Serial/JTAG 的固有特性。
cmd      : 发送 CLI 命令并打印回显。每条命令等到连续 --wait 秒没有新输出, 或达到 --max 秒。
           CLI 每 ≤100ms 轮询一次 USB 输入, 命令里有中文也可以(UTF-8 直通)。

端口识别 —— 只操作这块板: VID 303a / PID 1001 且 USB 序列号等于 --serial
(默认 1C:29:04:D1:5B:F8, 2026-11-27 首次接入时记下)。经 /dev/serial/by-id 定位,
不按"第几个 ttyACM"猜: 本机 ttyACM0 也曾是 P4C5 板的 CH343(p4_cli.py /
serial_log.py 的端口约定), 按序号猜会操作到别的板。

DTR/RTS 约定(USB-Serial/JTAG 外设: EN = !(RTS 且 !DTR), 启动模式脚 = !(!RTS 且 DTR);
两线同时有效或同时无效都是安全态, 序列同 esptool 的 hard_reset):
  - 打开即把两线都置为有效(一次 SET_CONTROL_LINE_STATE 同时生效, 芯片忽略) → 只读不复位;
  - 硬复位 = DTR 无效(EN 拉低) ≥0.2s → RTS 无效(EN 释放)。

运行环境: 需要 pyserial, 用 IDF 的 python(先 `. ~/esp/esp-idf/export.sh`)。
烧录不经本工具, 走 idf.py/esptool 且每次都要用户当次明确许可。
"""
import argparse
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

    args = parser.parse_args()
    return args.func(args)


if __name__ == "__main__":
    sys.exit(main())
