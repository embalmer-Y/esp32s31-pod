#!/usr/bin/env python3
"""audio_gain_check.py —— 核对播放器的增益曲线(结尾淡出 / 续播淡入 / 切歌淡出): 没有耳朵时的办法。

同一首歌录两遍: 一遍不带要验的效果, 当参考; 一遍带。两段录音用互相关对齐, 再逐段算比值
    <设备, 参考> / <参考, 参考> = 这一段的增益(两次播放只差一个增益, 相关系数应接近 1.0000)。

用法:
  audio_gain_check.py fadeout <淡出录音.wav> <参考录音.wav>   增益应从 1 线性降到 0(时长见 DESIGN.md §5.4)
  audio_gain_check.py switch  <切歌录音.wav> <参考录音.wav>   手动切歌时正在响的声音应迅速降到 0(约 0.15 秒)
  audio_gain_check.py resume  <续播录音.wav> <参考录音.wav>   暂停后续播: 以最长的一段静音之后为 0, 增益应从 0 线性升到 1
  audio_gain_check.py tonefade <录音.wav>                       测试音的淡出(tone … fade): 振幅恒定, 每段有效值 ÷ 稳态就是增益
  audio_gain_check.py envelope <录音.wav>                      没有参考时只看电平和相邻样本的最大突跳

录音怎么来(tools/player_check.py 会把整套流程跑完; 前提是先 `play rec on`):
  fadeout: 每次淡出开始时设备自动录 10 秒, `rec get` 取; 参考是 `play predict off` 下的同一首歌
  switch : 同一首播两遍, 都在出声后第 20 秒开始录 6 秒; 第二遍在第 22 秒发切歌命令(网络慢的时段对不准,
           改用 tone: 不联网, 测试音走到同一条混音链路)
  resume : 同一首播两遍; 第二遍录着的时侯暂停 2.5 秒再续播
要挑歌: 有的歌结尾是静音尾巴、开头有 0.4 ~ 0.6 秒静音(编码器延迟 + 前奏), 这些段信号太小, 比值量不出来
(脚本会跳过并标 "--")。

运行环境: 要 numpy。系统 python3 没有, 用 uv 建临时环境(/tmp 重启会被清, 清了重建):
  uv venv --python /usr/bin/python3 /tmp/esp-pod-qrvenv
  uv pip install --python /tmp/esp-pod-qrvenv/bin/python numpy pyserial
  /tmp/esp-pod-qrvenv/bin/python tools/audio_gain_check.py ...
"""
import math
import sys
import wave

import numpy as np


def load(path):
    w = wave.open(path, "rb")
    n, ch, rate = w.getnframes(), w.getnchannels(), w.getframerate()
    a = np.frombuffer(w.readframes(n), dtype="<i2").reshape(-1, ch).astype(np.float64)
    return a[:, 0], rate


def resample_linear(ref, rate):
    """PC 解码出来的参考是原始采样率(44.1k 等): 按设备同样的线性插值重采样到 48k(同 cubecore 的 cube_resampler)"""
    if rate == 48000:
        return ref
    step = rate / 48000.0
    n_out = int((len(ref) - 1) / step) - 1
    x = np.arange(n_out) * step
    j = np.floor(x).astype(np.int64)
    f = x - j
    out = ref[j] * (1 - f) + ref[j + 1] * f
    out[0] = 0
    return out


def align(dev, ref, t_from, t_len, span=None, step0=48):
    """在 dev[t_from : t_from+span] 里挑能量最大的 t_len 帧当模板(安静段里两次录音只剩互不相关的噪声, 对不准),
    到 ref 里找互相关最大的位置。音乐里相似的乐句会重复, 短模板容易认错地方 —— 所以粗搜留下前几个候选,
    再各自用"模板加前后各一段"的长模板精算, 取相关最高的。span 省略 = 就用 dev[t_from : t_from+t_len]。
    返回 (相关系数, 偏移: 参考帧号 = 设备帧号 + 偏移)"""
    if span is not None and span > t_len:
        seg = dev[t_from:t_from + span]
        e = np.convolve(seg ** 2, np.ones(t_len) / t_len, mode="valid")   # 每个起点的 t_len 帧能量
        t_from = t_from + int(np.argmax(e))
    tpl = dev[t_from:t_from + t_len]
    cands = []
    for k in range(0, len(ref) - t_len, step0):
        s_ = ref[k:k + t_len]
        cands.append((float(np.dot(s_, tpl) / (np.linalg.norm(s_) * np.linalg.norm(tpl) + 1e-9)), k))
    cands.sort(reverse=True)
    # 长模板: 模板前后各扩展 t_len(到 dev 的边界为止); ext 从 dev 的第 e_from 帧起
    e_from = max(0, t_from - t_len)
    e_to = min(len(dev), t_from + 2 * t_len)
    ext = dev[e_from:e_to]
    best = (-1.0, 0)                     # (相关系数, ext 在 ref 里的起点)
    seen = set()
    for _, k0 in cands[:6]:
        lo = max(0, k0 - (t_from - e_from) - step0)
        hi = min(len(ref) - len(ext), k0 - (t_from - e_from) + step0)
        for k in range(lo, hi + 1):
            if k in seen:
                continue
            seen.add(k)
            s_ = ref[k:k + len(ext)]
            c = float(np.dot(s_, ext) / (np.linalg.norm(s_) * np.linalg.norm(ext) + 1e-9))
            if c > best[0]:
                best = (c, k)
    return best[0], best[1] - e_from


def gains(dev, ref, off, win, start=0, stop=None, thr=20.0):
    """逐窗比值。返回 [(相对 start 的秒, 增益或 None, 参考窗的有效值)]; 参考窗的有效值不到 thr(约 -64 dBFS,
    歌的尾音、结尾后的静音 —— 只剩几个 LSB 的量化噪声)时比值没有意义, 记 None"""
    stop = len(dev) if stop is None else stop
    rows = []
    for s in range(start, min(stop, len(dev)) - win, win):
        a, b = s, s + off
        if b < 0 or b + win > len(ref):
            continue
        d, r = dev[a:a + win], ref[b:b + win]
        e = float(np.dot(r, r))
        rms = math.sqrt(e / win)
        rows.append(((s - start) / 48000.0, (float(np.dot(d, r) / e) if rms >= thr else None), rms))
    return rows


def fit_line(rows, lo, hi, base=1.0):
    """取 lo <= 增益 <= hi 的点做直线拟合; 先拟合一次, 把离直线超过 0.08 的点当离群点剔掉再拟合一次
    (个别窗里参考信号刚好很小, 比值是噪声)。返回说明文字或 None"""
    pts = [(t, g / base) for t, g, _ in rows if g is not None and lo <= g / base <= hi]
    if len(pts) < 4:
        return None
    dropped = 0
    for _ in range(2):
        ts = np.array([t for t, _ in pts])
        gs = np.array([g for _, g in pts])
        a1, a0 = np.polyfit(ts, gs, 1)
        res = gs - (a1 * ts + a0)
        keep = [p for p, r in zip(pts, res) if abs(r) <= 0.08]
        if len(keep) == len(pts) or len(keep) < 4:
            break
        dropped += len(pts) - len(keep)
        pts = keep
    if a1 == 0:
        return None
    res = gs - (a1 * ts + a0)
    return (f"有效段 {pts[0][0]:.3f} ~ {pts[-1][0]:.3f} 秒({len(pts)} 段{'' if not dropped else f', 另剔除 {dropped} 个离群点'}): "
            f"斜率 {a1:+.4f}/秒 → g=1 在 {(1 - a0) / a1:.3f} 秒, g=0 在 {-a0 / a1:.3f} 秒, 历时 {1 / abs(a1):.3f} 秒; "
            f"离直线最大 {100 * np.max(np.abs(res)):.1f} 个百分点, 均方根 {100 * np.sqrt(np.mean(res ** 2)):.2f} 个百分点")


def longest_flat(rows, base=1.0, drop=0.002, lo=0.03):
    """增益连续不下降(每段降幅不到 drop)的最长一段有多长 —— 淡出曲线上不该有"平台\"。只看增益 >= lo 的段
    (快到 0 的时候每段只降千分之几, 量不出来, 不算)"""
    run = best = 0.0
    prev = None
    for t, g, _ in rows:
        if g is None:
            prev = None
            continue
        g /= base
        if g < lo:
            prev = None
            continue
        if prev is not None and g >= prev - drop:
            run += 1
            best = max(best, run)
        else:
            run = 0
        prev = g
    return best


def max_jump(dev, start=0, stop=None):
    stop = len(dev) if stop is None else stop
    return int(np.max(np.abs(np.diff(dev[start:stop])))) if stop - start > 2 else 0


def fmt_rows(rows, base=1.0, until=9.0, every=0.1):
    out = []
    last = -1.0
    for t, g, _ in rows:
        if t >= until or t - last < every - 1e-9:
            continue
        last = t
        out.append(f"{t:.2f}:{g / base:+.3f}" if g is not None else f"{t:.2f}:  -- ")
    return out


def show(title, lines, width=118):
    print(title)
    for ln in lines:
        for i in range(0, len(ln), width):
            print("  " + ln[i:i + width])


def fadeout(dev_path, ref_path):
    dev, rate = load(dev_path)
    ref, rr = load(ref_path)
    ref = resample_linear(ref, rr)
    c, off = align(dev, ref, 0, int(0.4 * 48000), int(2.0 * 48000))
    print(f"淡出录音 {len(dev) / 48000:.2f} 秒, 参考录音 {len(ref) / 48000:.2f} 秒; 对齐: 相关系数 {c:.4f}, "
          f"参考帧号 = 淡出录音帧号 + {off}(= 参考里第 {off / 48000:.3f} 秒)")
    if c < 0.9:
        print("!! 对齐不可靠(相关系数 < 0.9), 下面的数不能用")
        return 2
    W = 960                                      # 20 ms
    rows = gains(dev, ref, off, W)
    show("增益(每 100 毫秒一段; 1.000 = 没衰减, -- = 参考信号太小量不出):", [" ".join(fmt_rows(rows))])
    base = np.median([g for t, g, _ in rows if g is not None and g > 0.9])
    f = fit_line(rows, 0.02, 0.98, base)
    if f:
        print("淡出: " + f)
    first_i = next((i for i, (t, g, _) in enumerate(rows) if g is not None and g / base < 0.98), None)
    first = None if first_i is None else rows[first_i][0]
    last = next((t for t, g, _ in rows if g is not None and 0.0 < g / base < 0.05), None)
    if first is not None:
        print(f"第一次量到增益 < 0.98: {first:.2f} 秒(开头那一段增益恒为 1 的是混音器里压着的、还没轮到播的音频); "
              f"最后一次量到 0 < 增益 < 0.05: {last if last is None else f'{last:.2f} 秒'}")
    flat = longest_flat(rows[first_i:], base) if first_i is not None else 0.0
    print(f"淡出段里最长的不下降段(增益 0.03 ~ 1 之间): {flat * 0.02 * 1000:.0f} 毫秒")
    print(f"相邻样本突跳 > 6000 的个数: {int(np.sum(np.abs(np.diff(dev)) > 6000))}; 全段相邻样本最大突跳 {max_jump(dev)}")
    return 0


def switch(dev_path, ref_path):
    dev, rate = load(dev_path)
    ref, rr = load(ref_path)
    ref = resample_linear(ref, rr)
    c, off = align(dev, ref, 0, int(0.5 * 48000), int(1.8 * 48000))
    print(f"切歌录音 {len(dev) / 48000:.2f} 秒, 参考录音 {len(ref) / 48000:.2f} 秒; 对齐(用切歌前能量最大的半秒): 相关系数 {c:.4f}")
    if c < 0.9:
        print("!! 对齐不可靠, 下面的数不能用")
        return 2
    W = 480                                      # 10 ms
    rows = gains(dev, ref, off, W)
    show("增益(切歌命令前后, 每 10 毫秒; 从第一次低于 0.98 的前 0.2 秒起):", [])
    first_i = next((i for i, (t, g, _) in enumerate(rows) if g is not None and g < 0.97), None)
    if first_i is None:
        print("没有看到淡出: 整段增益都接近 1")
        return 1
    seg = rows[max(0, first_i - 20):first_i + 40]
    print("  " + " ".join(f"{t:.3f}:{g:+.3f}" if g is not None else f"{t:.3f}: --" for t, g, _ in seg))
    base = np.median([g for g in (g for _, g, _ in rows[:max(1, first_i - 20)] if g is not None)] or [1.0])
    f = fit_line(rows[max(0, first_i - 10):first_i + 60], 0.03, 0.97, base)
    print("切歌淡出: " + (f or "能比的点太少"))
    z = (dev == 0)
    i0 = int(rows[first_i][0] * 48000)
    j = i0
    while j < len(z) and not z[j]:
        j += 1
    k = j
    while k < len(z) and z[k]:
        k += 1
    print(f"淡出之后的第一段数字零: {(j - i0) / 48000:.3f} ~ {(k - i0) / 48000:.3f} 秒(相对第一次低于 0.97, 共 {(k - j) / 48:.0f} 毫秒)"
          f" —— 换歌的间隙; 之后是新歌")
    print(f"切歌前 0.5 秒相邻样本最大突跳 {max_jump(dev, max(0, i0 - 24000), i0)}, 淡出段里 {max_jump(dev, i0, min(len(dev), i0 + 12000))}")
    return 0


def resume(dev_path, ref_path):
    dev, rate = load(dev_path)
    ref, rr = load(ref_path)
    ref = resample_linear(ref, rr)
    w = wave.open(dev_path, "rb")
    st = np.frombuffer(w.readframes(w.getnframes()), dtype="<i2").reshape(-1, w.getnchannels())
    z = (st == 0).all(axis=1)
    runs, i = [], 0
    while i < len(z):
        if z[i]:
            j = i
            while j < len(z) and z[j]:
                j += 1
            runs.append((j - i, i, j))
            i = j
        else:
            i += 1
    runs.sort(reverse=True)
    if not runs:
        print("录音里没有静音段(没暂停?)")
        return 1
    sil = runs[0]
    res = sil[2]
    print(f"续播录音 {len(dev) / 48000:.2f} 秒; 最长的静音段 {sil[0] / 48000:.2f} 秒(暂停期间, 在 {sil[1] / 48000:.2f} ~ {res / 48000:.2f} 秒)")
    c, off = align(dev, ref, res + 24000, 24000, res + 96000)   # 用续播后前 2 秒里能量最大的半秒对齐
    print(f"对齐: 相关系数 {c:.4f}")
    if c < 0.9:
        print("!! 对齐不可靠, 下面的数不能用")
        return 2
    W = 480
    rows = gains(dev, ref, off, W, start=res - 2400, stop=res + 48000)
    base = np.median([g for t, g, _ in rows if 0.6 <= t - 0.05 <= 1.4 and g is not None])
    print(f"淡入之后的平均比值 {base:.4f}")
    show("淡入增益(每 10 毫秒; t 从静音段结束后算, 1.0 = 淡入之后):",
         [" ".join(f"{t - 0.05:+.3f}:{g / base:.2f}" if g is not None else f"{t - 0.05:+.3f}: --" for t, g, _ in rows if t < 0.45)])
    shifted = [(t - 0.05, g, pk) for t, g, pk in rows]
    f = fit_line(shifted, 0.03, 0.97, base)
    print("淡入: " + (f or "能比的点太少") + " (设计: 0 → 0.300 秒)")
    print(f"暂停瞬间(静音前 2 毫秒)相邻样本最大突跳 {max_jump(dev, max(0, sil[1] - 96), sil[1])}; "
          f"参考(乘 {base:.4f})同一处 {int(np.max(np.abs(np.diff(ref[max(0, sil[1] - 96 + off):sil[1] + off]))) * base)}")
    return 0


def tonefade(path):
    """测试音(tone … fade)的淡出: 纯音的振幅恒定, 所以每一小段的峰值 ÷ 稳态峰值 就是增益 —— 不用参考录音,
    也不用互相关对齐(纯音是周期信号, 互相关的峰到处都是, 对不准)。用峰值而不用有效值: 5 毫秒的窗里只装得下
    两三个周期, 有效值会随窗里装了几个周期抖动"""
    dev, rate = load(path)
    W = 240                                      # 5 ms
    n = len(dev) // W
    pk = np.array([np.max(np.abs(dev[i * W:(i + 1) * W])) for i in range(n)])
    on = np.flatnonzero(pk > pk.max() * 0.5)
    if len(on) < 60:
        print("录音里没有找到持续的测试音")
        return 1
    start = int(on[0])
    steady = float(np.median(pk[start + 30:start + 300]))    # 跳过开头 150 毫秒(起播自己的 20 毫秒淡入)
    g = pk / steady
    print(f"{path}: 测试音从 {start * W / 48000:.3f} 秒起, 稳态峰值 {steady:.0f}; 稳态段增益 "
          f"{np.min(g[start + 30:start + 300]):.3f} ~ {np.max(g[start + 30:start + 300]):.3f}")
    below = np.flatnonzero(g[start + 30:] < 0.95)
    if len(below) == 0:
        print("没有淡出: 直到测试音结束增益都接近 1")
        return 0
    first = start + 30 + int(below[0])
    # 淡出段 = 从 first 往后、连续下降到 < 0.03 的那一段
    last = first + int(np.flatnonzero(g[first:] < 0.03)[0])
    ts = (np.arange(first - 1, last + 1) - (first - 1)) * W / 48000.0
    gs = g[first - 1:last + 1]                   # 带上起点之前的那一段(它还是满的): 斜坡从那里开始
    a1, a0 = np.polyfit(ts, gs, 1)
    res = gs - (a1 * ts + a0)
    print(f"淡出: 从录音的 {(first - 1) * W / 48000:.3f} 秒开始, 历时 {(len(gs) - 1) * 5} 毫秒降到 0 附近; "
          f"直线拟合 g=1 在 {-a0 / a1 * 1000:.0f} 毫秒、g=0 在 {(1 - a0) / a1 * 1000:.0f} 毫秒(相对起点), "
          f"历时 {1 / abs(a1) * 1000:.0f} 毫秒; 离直线最大 {100 * np.max(np.abs(res)):.1f} 个百分点, "
          f"均方根 {100 * np.sqrt(np.mean(res ** 2)):.2f}")
    print("增益(每 5 毫秒): " + " ".join(f"{v:.2f}" for v in gs))
    after = pk[last + 1:last + 1 + 40]
    print(f"淡出之后 200 毫秒里的最大峰值: {after.max() if len(after) else 0:.0f}(0 = 已经停掉)")
    return 0


def envelope(path):
    dev, rate = load(path)
    W = 2400                                     # 50 ms
    cells = []
    for s in range(0, len(dev) - W, W):
        seg = dev[s:s + W]
        rms = float(np.sqrt(np.mean(seg ** 2)))
        db = 20 * math.log10(max(rms, 1e-9) / 32768)
        cells.append(f"{s / 48000:.2f}:{db:.0f}")
    print(f"{path}: {len(dev) / 48000:.2f} 秒")
    show("电平(dBFS, 每 50 毫秒):", [" ".join(cells)])
    print(f"相邻样本最大突跳 {max_jump(dev)}")
    return 0


def main():
    if len(sys.argv) < 3:
        print(__doc__)
        return 2
    mode = sys.argv[1]
    if mode == "fadeout" and len(sys.argv) == 4:
        return fadeout(sys.argv[2], sys.argv[3])
    if mode == "switch" and len(sys.argv) == 4:
        return switch(sys.argv[2], sys.argv[3])
    if mode == "resume" and len(sys.argv) == 4:
        return resume(sys.argv[2], sys.argv[3])
    if mode == "tonefade" and len(sys.argv) == 3:
        return tonefade(sys.argv[2])
    if mode == "envelope" and len(sys.argv) == 3:
        return envelope(sys.argv[2])
    print(__doc__)
    return 2


if __name__ == "__main__":
    sys.exit(main())
