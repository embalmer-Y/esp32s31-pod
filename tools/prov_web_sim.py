#!/usr/bin/env python3
"""prov_web_sim.py —— 在电脑上模拟 esp-pod 配网设备的 HTTP 接口, 用来验证手机上看的配网页

用法(仓库根; 用系统的 python3 即可, 只用标准库):
    python3 tools/prov_web_sim.py [端口, 默认 8765]
然后用浏览器打开 http://127.0.0.1:8765/ 。配网页直接从固件源文件里抽
(firmware/components/app_prov_web/prov_page.c 的 R"HTML(...)HTML"), 所以测的永远是当前的页面。

为什么要它: 开发机没有无线网卡, 连不上设备的热点; 设备侧的判定逻辑另有宿主测试
(components/app_prov_web/test)。这个模拟器只负责验证【网页本身】: 列表渲染、选择、提交、
失败重试、以及"提交后连接被设备切断(设备切换无线信道)时改为轮询结果"这条最容易出错的路径。

模拟器的脚本(每次启动从第 1 步开始, 按收到的 POST 次数推进):
    第 1 次 POST /api/creds → {"ok": false, "error": "WiFi 密码错误"}       (正常回失败)
    第 2 次 POST /api/creds → 直接断开连接, 不回任何字节                    (模拟手机掉线)
        之后的 GET /api/status → 前两次 connecting, 然后 success
其余接口照设备的行为: GET / 是配网页; /api/scan 回 5 个热点(含开放网络、不支持的 WEP、
中文名、带空格和 emoji 的名字); 其他路径回 404 JSON。
2026-11-28 用它在浏览器里跑通了整条流程(见 docs/开发台账.md 批次 M1)。
"""
import json
import pathlib
import re
import sys
import threading
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer

PAGE_C = pathlib.Path(__file__).resolve().parent.parent / (
    "firmware/components/app_prov_web/prov_page.c")

APS = [
    {"ssid": "Home-5G", "rssi": -42, "sec": "psk", "bars": 3},
    {"ssid": "家里 的 WiFi", "rssi": -60, "sec": "psk", "bars": 2},
    {"ssid": "Guest", "rssi": -70, "sec": "open", "bars": 1},
    {"ssid": "Old-WEP", "rssi": -75, "sec": "unsupported", "bars": 1},
    {"ssid": "Cafe ☕ Free", "rssi": -88, "sec": "psk", "bars": 0},
]

S = {"posts": 0, "status_polls_after_drop": 0}
LOCK = threading.Lock()
HTML = ""


def load_html() -> str:
    m = re.search(r'R"HTML\((.*)\)HTML";', PAGE_C.read_text(encoding="utf-8"), re.S)
    if not m:
        sys.exit(f"没在 {PAGE_C} 里找到内嵌的 HTML")
    return m.group(1)


class Handler(BaseHTTPRequestHandler):
    def log_message(self, fmt, *args):            # 把请求打成一行, 方便对照
        sys.stdout.write("  %s\n" % (fmt % args))
        sys.stdout.flush()

    def _send(self, status, body, ctype):
        data = body.encode("utf-8")
        self.send_response(status)
        self.send_header("Content-Type", ctype)
        self.send_header("Content-Length", str(len(data)))
        self.send_header("Cache-Control", "no-store")
        self.send_header("Connection", "close")   # 设备的 HTTP 服务不发 keep-alive
        self.end_headers()
        self.wfile.write(data)

    def _json(self, status, obj):
        self._send(status, json.dumps(obj, ensure_ascii=False), "application/json")

    def do_GET(self):
        if self.path == "/":
            self._send(200, HTML, "text/html; charset=utf-8")
        elif self.path == "/api/scan":
            self._json(200, APS)
        elif self.path == "/api/status":
            with LOCK:
                if S["posts"] < 2:
                    st = {"state": "wait", "msg": "请用手机连接热点"}
                elif S["status_polls_after_drop"] < 2:
                    S["status_polls_after_drop"] += 1
                    st = {"state": "connecting", "msg": "正在连接 WiFi…"}
                else:
                    st = {"state": "success", "msg": "已连上 WiFi"}
            self._json(200, st)
        else:
            self._json(404, {"ok": False, "error": "not found"})

    def do_POST(self):
        n = int(self.headers.get("Content-Length", "0"))
        self.rfile.read(n) if n else None          # 请求体里有 WiFi 密码: 读掉就丢, 不记录
        with LOCK:
            S["posts"] += 1
            k = S["posts"]
        if k == 1:
            self._json(200, {"ok": False, "error": "WiFi 密码错误"})
        else:
            # 模拟设备切换无线信道: 连接直接断开, 不回任何字节
            self.close_connection = True
            try:
                self.connection.shutdown(1)
            except OSError:
                pass


def main() -> int:
    global HTML
    HTML = load_html()
    port = int(sys.argv[1]) if len(sys.argv) > 1 else 8765
    print(f"模拟 esp-pod 配网设备: http://127.0.0.1:{port}/  (Ctrl+C 停止; 页面 {len(HTML.encode())} 字节)")
    ThreadingHTTPServer(("127.0.0.1", port), Handler).serve_forever()
    return 0


if __name__ == "__main__":
    sys.exit(main())
