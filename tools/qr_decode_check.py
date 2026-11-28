#!/usr/bin/env python3
"""qr_decode_check.py —— 把 test_qrcodegen / test_qr_draw 生成的二维码图像解码回来, 与原文比对

用法: python3 tools/qr_decode_check.py <test_qrcodegen 的输出目录>
可选环境变量 QR_DECODE_PY=<python 可执行文件>: 由 tools/host_tests.sh 调用时, 用它跑本脚本。

需要一个带二维码解码器的 Python 环境。本机系统的 python3 没有, IDF 的 Python 环境也不要动 ——
用一个独立的临时环境(本机 uv 可用):
    uv venv --python /usr/bin/python3 /tmp/esp-pod-qrvenv
    uv pip install --python /tmp/esp-pod-qrvenv/bin/python opencv-python-headless numpy zxing-cpp
    /tmp/esp-pod-qrvenv/bin/python tools/qr_decode_check.py /tmp/esp-pod-qr

双解码器: 优先 zxing-cpp(业界标准, 更可靠), 其次 OpenCV 的经典检测器; 任一个读出原文即算通过。
(2026-11-28 实测: zxing-cpp 70/70; OpenCV 经典检测器漏检 2/70 —— 那两张 zxing 读得出来,
 是 OpenCV 的问题, 不是码的问题。)
为什么需要它: 结构检查(查找图案、尺寸)只能证明"生成了一张像二维码的东西";
能被标准解码器读回原文, 才证明设备屏幕上画的码手机扫得出来。
退出码 0 = 全部通过; 一个解码器都没有时打印 SKIP 并返回 0(不阻塞宿主回归)。
"""
import os
import pathlib
import sys

ALPHABET = "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789"
LOGIN_PREFIX = "https://music.163.com/login?codekey="


def load_decoders():
    """返回 [(名字, 函数(灰度图 numpy 数组) → 文本 或 None)]"""
    import numpy as np  # noqa: F401  (两个解码器都要 numpy 数组)
    out = []
    try:
        import cv2
        det = cv2.QRCodeDetector()
        def via_cv2(img):
            data, pts, _ = det.detectAndDecode(img)
            return data if pts is not None else None
        out.append(("opencv", via_cv2))
    except ImportError:
        pass
    try:
        import zxingcpp
        def via_zxing(img):
            res = zxingcpp.read_barcodes(img, formats=zxingcpp.BarcodeFormat.QRCode)
            return res[0].text if res else None
        out.append(("zxing-cpp", via_zxing))
    except ImportError:
        pass
    return out


def load_gray(path):
    try:
        import cv2
        return cv2.imread(str(path), cv2.IMREAD_GRAYSCALE)
    except ImportError:
        pass
    import numpy as np
    raw = path.read_bytes()
    # P5: "P5\n<w> <h>\n<max>\n" 之后每像素 1 字节
    parts = raw.split(b"\n", 3)
    w, h = map(int, parts[1].split())
    return np.frombuffer(parts[3], dtype=np.uint8).reshape(h, w)


def main() -> int:
    if len(sys.argv) < 2:
        print(__doc__)
        return 2
    decoders = load_decoders()
    if not decoders:
        print("SKIP: 没有二维码解码器(用法见本文件头部)", file=sys.stderr)
        return 0
    d = pathlib.Path(sys.argv[1])

    cases = []                                   # (名字, 原文, 图像文件)
    manifest = d / "qr_manifest.txt"
    if not manifest.exists():
        print(f"FAIL: 缺 {manifest}", file=sys.stderr)
        return 1
    for line in manifest.read_text(encoding="utf-8").splitlines():
        if not line.strip():
            continue
        name, text = line.split("\t", 1)
        if name == "empty":
            continue        # 空内容的码没有可读信息: 解码器不报结果, 只由结构检查覆盖
        cases.append((name, text, d / f"qr_{name}.pgm"))
    for p in sorted(d.glob("qr_loginlen*.pgm")):  # 不同长度 key 的登录地址(规则见测试)
        n = int(p.stem[len("qr_loginlen"):])
        key = "".join(ALPHABET[k % len(ALPHABET)] for k in range(n))
        cases.append((p.stem[len("qr_"):], LOGIN_PREFIX + key, p))
    # 屏幕画布里的实际像素(test_qr_draw: 位图 → ui_qr_draw → RGB565 缓冲), 名字加 draw_ 前缀
    draw_manifest = d / "qr_draw_manifest.txt"
    if draw_manifest.exists():
        for line in draw_manifest.read_text(encoding="utf-8").splitlines():
            if not line.strip():
                continue
            name, text = line.split("\t", 1)
            cases.append(("draw_" + name, text, d / f"qr_draw_{name}.pgm"))

    ok = 0
    fails = []
    per = {name: 0 for name, _ in decoders}
    for name, text, path in cases:
        img = load_gray(path)
        if img is None:
            fails.append((name, "读不到图像"))
            continue
        got_any = False
        for dname, fn in decoders:
            try:
                got = fn(img)
            except Exception as e:               # 解码器自身出错不算码的问题
                got = None
                fails.append((name, f"{dname} 异常 {type(e).__name__}"))
            if got == text:
                per[dname] += 1
                got_any = True
            elif dname == decoders[0][0] and len(decoders) == 1:
                fails.append((name, f"解出 {got!r}"))
        if got_any:
            ok += 1
        elif len(decoders) > 1:
            fails.append((name, "所有解码器都没读出原文"))

    stat = ", ".join(f"{n} {c}/{len(cases)}" for n, c in per.items())
    print(f"qr_decode_check: {ok}/{len(cases)} 张解码正确(各解码器: {stat})"
          + ("" if not fails else f"; 失败 {len(fails)}: " + "; ".join(f"{n}: {m}" for n, m in fails)))
    return 0 if ok == len(cases) and cases else 1


if __name__ == "__main__":
    sys.exit(main())
