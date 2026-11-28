#!/usr/bin/env python3
"""ncm_probe.py —— 在电脑上直连网易云, 【不带账号】探测二维码登录相关接口的口径

DESIGN.md §5.2/§5 的接口是社区逆向路径, 文档里标着【待验证】。这个脚本不用板子、不用登录:
匿名发几个请求, 看每种"路径 + 加密方式"的组合今天通不通、返回码长什么样。固件只实现
这里验证通过的组合, 其余留作备选(要换时改 app_ncm.c 里的一个常量)。

它验证不了的东西(必须上板 + 用户扫码): 二维码图片能不能被网易云音乐 App 认出来、
803 成功响应里的 Set-Cookie 是不是真的带 MUSIC_U、带 cookie 的接口行为。

依赖: Python 标准库 + cryptography(AES)。开发机上只有 IDF 的 Python 环境带这个包 ——
    先 source ~/esp/esp-idf/export.sh, 再 `python tools/ncm_probe.py`。只借用那个环境, 不装东西。

用法(仓库根目录):
    python tools/ncm_probe.py               # 逐个探测, 打印结果
    python tools/ncm_probe.py --poll 100    # 取一个 key 后每 3 秒查一次扫码状态, 共 100 次
                                            # (看多久从 801 变成 800 = 二维码有效期)
    python tools/ncm_probe.py --host music.163.com   # 换主机再试(默认 interface.music.163.com)

纪律: 只发匿名请求, 不带 cookie, 也不提供传 cookie 的参数; 输出里只有 cookie 的名字和长度,
不打印值。weapi 的算法与常量照 firmware/components/app_ncm/ncm_weapi.c 抄, 改那边时一起改。

出处与许可: weapi() 是 NeteaseCloudMusicApiEnhanced/api-enhanced(MIT, Copyright (c) 2013-2022 Binaryify)
的 util/crypto.js 里的函数; 本文件的 weapi() / aes_b64() 是它的 Python 移植, 许可全文见 docs/vendor-licenses.md §4。
"""
import argparse
import base64
import json
import secrets
import sys
import time
import urllib.error
import urllib.parse
import urllib.request

try:
    from cryptography.hazmat.primitives.ciphers import Cipher, algorithms, modes
except ImportError:                                      # pragma: no cover
    sys.exit("缺 cryptography 包: 先 source ~/esp/esp-idf/export.sh 再运行(见文件头)")

# ---- 与 ncm_weapi.c 逐项对应的常量 ----
PRESET_KEY = b"0CoJUm6Qyw8W8jud"
IV = b"0102030405060708"
BASE62 = "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789"
RSA_N_HEX = (
    "e0b509f6259df8642dbc35662901477df22677ec152b5ff68ace615bb7b725152"
    "b3ab17a876aea8a5aa76d2e417629ec4ee341f56135fccf695280104e0312ecbd"
    "a92557c93870114af6c9d05c4f7f0c3685b7a46bee255932575cce10b424d813c"
    "fe4875d3e82047b97ddef52741d546b8e289dc6935b3ece0462db0a22b8e7"
)
assert len(RSA_N_HEX) == 256 and len(bytes.fromhex(RSA_N_HEX)) == 128

# 与 app_ncm.c 的请求头一致(Edge UA + 网易云 Referer; esp-cube 真机验证过的口径)。
# Referer 照抄设备上的写法, 这样这里的结果才代表板子会看到的
UA = ("Mozilla/5.0 (Macintosh; Intel Mac OS X 10_15_7) AppleWebKit/537.36 "
      "(KHTML, like Gecko) Chrome/124.0.0.0 Safari/537.36 Edg/124.0.0.0")
REFERER = "music.163.com"


def aes_b64(text: bytes, key: bytes) -> bytes:
    """AES-128-CBC + 手工 PKCS7 + 固定 IV, 输出 base64(对应 aes_cbc_b64)"""
    pad = 16 - len(text) % 16
    enc = Cipher(algorithms.AES(key), modes.CBC(IV)).encryptor()
    return base64.b64encode(enc.update(text + bytes([pad]) * pad) + enc.finalize())


def weapi(obj: dict) -> str:
    """表单正文: params=<双层 AES 的 base64>&encSecKey=<裸 RSA 的 hex>(对应 ncm_weapi_build)"""
    secret = "".join(secrets.choice(BASE62) for _ in range(16))
    plain = json.dumps(obj, separators=(",", ":"), ensure_ascii=False).encode()
    params = aes_b64(aes_b64(plain, PRESET_KEY), secret.encode())
    n = int(RSA_N_HEX, 16)
    m = int.from_bytes(secret[::-1].encode(), "big")     # secretKey 反转后做 m^e mod n
    enc_sec = pow(m, 65537, n).to_bytes(128, "big").hex()
    return "params=" + urllib.parse.quote(params, safe="") + "&encSecKey=" + enc_sec


def http_post(url: str, body: str, timeout: float = 12.0):
    """返回 (HTTP 状态码, 响应体文本, Set-Cookie 列表[原始字符串])"""
    req = urllib.request.Request(url, data=body.encode(), method="POST", headers={
        "Content-Type": "application/x-www-form-urlencoded",
        "User-Agent": UA,
        "Referer": REFERER,
    })
    try:
        with urllib.request.urlopen(req, timeout=timeout) as r:
            return r.status, r.read().decode("utf-8", "replace"), r.headers.get_all("Set-Cookie") or []
    except urllib.error.HTTPError as e:
        return e.code, e.read().decode("utf-8", "replace"), e.headers.get_all("Set-Cookie") or []


def http_get_status(url: str, timeout: float = 12.0):
    req = urllib.request.Request(url, headers={"User-Agent": UA})
    try:
        with urllib.request.urlopen(req, timeout=timeout) as r:
            return r.status, r.read().decode("utf-8", "replace")
    except urllib.error.HTTPError as e:
        return e.code, e.read().decode("utf-8", "replace")


def cookie_names(set_cookies) -> str:
    """Set-Cookie 只留名字和值长度 —— 不输出值"""
    out = []
    for c in set_cookies:
        name, _, rest = c.partition("=")
        out.append("%s(%d)" % (name.strip(), len(rest.split(";")[0])))
    return ",".join(out) if out else "-"


def summarize(label: str, path: str, res) -> dict:
    status, text, set_cookies = res
    try:
        body = json.loads(text)
    except ValueError:
        body = None
    info = {"label": label, "path": path, "http": status, "json": body is not None,
            "cookies": cookie_names(set_cookies)}
    if isinstance(body, dict):
        code = body.get("code")
        info["code"] = code
        info["code_type"] = type(code).__name__
        info["msg"] = body.get("message") or body.get("msg") or ""
        info["keys"] = sorted(body.keys())
        # 哪些顶层字段是 null(账号接口未登录时 account/profile 为 null 而 code 仍是 200)
        info["nulls"] = [k for k, v in body.items() if v is None]
        if "unikey" in body and isinstance(body["unikey"], str):
            info["unikey_len"] = len(body["unikey"])
    else:
        info["raw_len"] = len(text)
    return info


def show(info: dict) -> None:
    line = "  %-34s HTTP %s" % (info["label"], info["http"])
    if info["json"]:
        line += "  code=%s(%s)" % (info.get("code"), info.get("code_type"))
        if info.get("msg"):
            line += "  %r" % info["msg"]
        if "unikey_len" in info:
            line += "  unikey 长度 %d" % info["unikey_len"]
        line += "\n      顶层字段: %s%s | Set-Cookie: %s" % (
            ",".join(info.get("keys", [])),
            ("  [null: %s]" % ",".join(info["nulls"])) if info.get("nulls") else "",
            info["cookies"])
    else:
        line += "  非 JSON(%d 字节)" % info["raw_len"]
    print(line)


def probe(host: str, poll: int) -> int:
    base_weapi = "https://%s/weapi/" % host
    base_plain = "https://%s/api/" % host
    form = urllib.parse.urlencode

    print("主机: %s\n" % host)

    # ---- 1. 取二维码 key: weapi 版(DESIGN.md 的主路径)与明文 api 版(备选) ----
    r_key_weapi = http_post(base_weapi + "login/qrcode/unikey", weapi({"type": 3, "csrf_token": ""}))
    k1 = summarize("unikey / weapi", "/weapi/login/qrcode/unikey", r_key_weapi)
    show(k1)

    r_key_plain = http_post(base_plain + "login/qrcode/unikey", form({"type": 3}))
    k2 = summarize("unikey / 明文 api", "/api/login/qrcode/unikey", r_key_plain)
    show(k2)

    # ---- 2. 查扫码状态(用一个刚取的 key; 没人扫, 预期 801 等待扫码) ----
    keys = {}
    for tag, r in (("weapi", r_key_weapi), ("plain", r_key_plain)):
        try:
            k = json.loads(r[1]).get("unikey")
        except (ValueError, AttributeError):
            k = None
        if isinstance(k, str) and k:
            keys[tag] = k
    for tag, key in keys.items():
        if tag == "weapi":
            r = http_post(base_weapi + "login/qrcode/client/login", weapi({"key": key, "type": 3, "csrf_token": ""}))
            show(summarize("client/login / weapi", "/weapi/login/qrcode/client/login", r))
        else:
            r = http_post(base_plain + "login/qrcode/client/login", form({"key": key, "type": 3}))
            show(summarize("client/login / 明文 api", "/api/login/qrcode/client/login", r))

    # ---- 3. 账号信息(不带 cookie = 未登录): 看未登录时的返回码, 设备靠它判断"登录失效" ----
    r = http_post(base_weapi + "w/nuser/account/get", weapi({"csrf_token": ""}))
    show(summarize("account/get 未登录 / weapi", "/weapi/w/nuser/account/get", r))
    r = http_post(base_plain + "nuser/account/get", form({}))
    show(summarize("account/get 未登录 / 明文", "/api/nuser/account/get", r))

    # ---- 4. 二维码内容: 社区通行的登录地址, 这里只能确认它是个能打开的网页 ----
    if "weapi" in keys:
        st, html = http_get_status("https://music.163.com/login?codekey=" + urllib.parse.quote(keys["weapi"]))
        print("  二维码指向的网页 https://music.163.com/login?codekey=<key>: HTTP %d, 页面 %d 字节, 页面里出现该 key: %s"
              % (st, len(html), keys["weapi"] in html))

    # ---- 5. 可选: 盯着一个 key 轮询, 看多久过期 ----
    if poll > 0 and "weapi" in keys:
        print("\n轮询 %d 次(间隔 3 秒), 没有人扫码, 观察 801 → 800:" % poll)
        t0 = time.time()
        last = None
        run_len = 0
        for i in range(poll):
            r = http_post(base_weapi + "login/qrcode/client/login", weapi({"key": keys["weapi"], "type": 3, "csrf_token": ""}))
            try:
                code = json.loads(r[1]).get("code")
            except ValueError:
                code = "非JSON"
            elapsed = int(time.time() - t0)
            if code == last:
                run_len += 1
                continue
            if last is not None:
                print("    code %s 持续 %d 次, 到第 %d 秒" % (last, run_len, elapsed))
            print("    第 %4d 秒: code %s" % (elapsed, code))
            last, run_len = code, 1
            if code in (800, 802, 803):          # 过期, 或有人扫了(803 只可能出现在用户授权之后)
                break
            time.sleep(3)
        if last is not None:
            print("    结束: code %s(共 %d 次)" % (last, run_len))
    return 0


def main() -> int:
    ap = argparse.ArgumentParser(description="不带账号探测网易云二维码登录接口的口径(见文件头)")
    ap.add_argument("--host", default="interface.music.163.com", help="接口主机(默认 interface.music.163.com)")
    ap.add_argument("--poll", type=int, default=0, help="取 key 后轮询扫码状态的次数(每次间隔 3 秒)")
    args = ap.parse_args()
    try:
        return probe(args.host, args.poll)
    except (urllib.error.URLError, OSError) as e:
        print("网络错误: %s" % e)
        return 2


if __name__ == "__main__":
    sys.exit(main())
