# esp-pod · ESP32-S31 Pod 上的网易云音乐播放器

跑在 ESP32-S31 + 2 寸方屏(460×460 AMOLED)+ 触摸上的便携音乐播放器固件: 手机网页配网 → 屏上二维码扫码登录网易云音乐 →
在"每日推荐 / 热门歌曲 / 我喜欢的音乐"里点歌播放, 单曲页有 7 行滚动歌词和播放动画。声音从耳机口出(没有喇叭)。

代码绝大部分来自作者的另一个项目 [esp-cube](https://github.com/embalmer-Y/esp-cube)(AGPL-3.0)。
**网易云 API 部分移植自 [NeteaseCloudMusicApiEnhanced/api-enhanced](https://github.com/NeteaseCloudMusicApiEnhanced/api-enhanced)(MIT)**, 出处与移植范围见下文"网易云 API 的来源"。

> [!IMPORTANT]
> 这是非官方项目。网易云部分走的不是官方接口, 而是社区逆向出来的路径, 可能随时失效; 使用这类接口可能违反平台的服务条款, 账号风险自担。
> 仅供学习交流, 请勿用于商业用途, 不要用它绕过付费与版权限制。

## 当前状态

**[v0.1.0-pre.1](https://github.com/embalmer-Y/esp32s31-pod/releases/tag/v0.1.0-pre.1) —— 第一个预发布版本(2026-12-02)。** 已经能用, 但离首版还差几块。

| 已经能用 | 还没有 / 没验过 |
|---|---|
| 网页配网(设备开热点, 手机填 WiFi); 二维码扫码登录, 登录态加密保存、重启后保持 | 封面图、进度拖动、电量显示、设置菜单、记住上次播放的歌曲和进度 |
| 三个歌单源, 列表里点歌即播; 8MB 环形缓冲、预取下一首, 切歌和暂停都带淡入淡出 | 登录失效处理、退出登录、非 VIP 账号(没在板子上验过) |
| 方屏三页界面: 推荐主页 / 播放列表 / 单曲页(滚动歌词、播放动画) | 长时间播放、弱网、断网重连、登录过期(没有做过专项验证) |
| 按键、音量、亮度记忆、熄屏亮屏; USB 控制台排障命令 | 配网 / 联网 / 登录这几个系统页还是最早的居中排法 |

逐项的完成情况与验证状态见 [DESIGN.md](DESIGN.md) 的 §8、§10; 开发过程、每一步的实测数字和踩过的坑都记在 [docs/开发台账.md](docs/开发台账.md)。

## 网易云 API 的来源

**移植自 [NeteaseCloudMusicApiEnhanced/api-enhanced](https://github.com/NeteaseCloudMusicApiEnhanced/api-enhanced)** —— MIT License, 版权声明 `Copyright (c) 2013-2022 Binaryify`; 接口口径对照的是它的 v4.41.1。

上游是 Node.js 写的网易云接口服务。esp-pod 不部署它, 而是把"设备自己发请求"需要的那一小层移植成了 C, 放在 `firmware/components/app_ncm/`:

| 移植了什么 | 对应上游 | 在 esp-pod 里 |
|---|---|---|
| weapi 加密算法 | `util/crypto.js` 的 `weapi()`(随机密钥 → 双层 AES-CBC → 密钥倒序做裸 RSA → 拼表单) | `ncm_weapi.c`: 用 mbedtls 重写的 C 版, 步骤和常量与原函数一一对应。`tools/ncm_probe.py` 是同一个函数的 Python 版(电脑上探测接口用, 不进固件) |
| 接口口径: 路径、参数、加密方式 | 登录三个模块(`login_qr_key` / `login_qr_check` / `login_status`)、`login_refresh`、`user_playlist`、`playlist_detail`、`song_detail`、`song_url`、`recommend_songs`、`lyric` | `ncm_login_api.c`、`ncm_lib_api.c`: 照上游模块写成 C 版 |
| 请求样式 | `util_request.js` 明文 api 分支的请求头和 Cookie 拼法(`processCookieObject()`); `util/index.js` 的 `generateDeviceId()`(52 位大写十六进制的设备 id) | `ncm_http.c` |

- **没有移植的**: 上游的服务端、路由、cookie 管理、eapi / xeapi 加密、各种验证码接口。上游源码里写死的共享匿名令牌(`MUSIC_A`)也**没有搬**。
- **和上游不一样的两处**(都是板上实测之后的取舍): 歌单详情请求带 `n=1`(上游是 `n=100000`; 我们只要歌曲 id, 上游那个取法在几百首的歌单上响应有几 MB, 读到一半会断);
  取播放地址请求带 `br=320000`(上游是 `999000`, 会给 VIP 账号返回 FLAC, 而播放器只解 MP3)。
- 响应解析(`ncm_resp.c`)和登录态判定(`session_logic.c`)是自己写的, 不是移植。
- **许可义务**: MIT 要求保留版权声明和许可声明, 全文收在 [docs/vendor-licenses.md §4](docs/vendor-licenses.md), 移植文件的文件头也注明了出处。

这些接口都是社区逆向的, 不是网易云的官方接口。上游是 MIT 许可, 只说明代码可以这么用, 不代表平台允许。

## 开源许可

本项目以 **[GNU AGPL-3.0](LICENSE)** 发布。第三方内容和各自的许可义务完整列在 [docs/vendor-licenses.md](docs/vendor-licenses.md), 主要几项:

| 来源 | 许可 | 用在哪 |
|---|---|---|
| [NeteaseCloudMusicApiEnhanced/api-enhanced](https://github.com/NeteaseCloudMusicApiEnhanced/api-enhanced) | MIT | 网易云 API 的移植(见上一节) |
| [lieff/minimp3](https://github.com/lieff/minimp3) | CC0 | MP3 解码 |
| LVGL、esp_lvgl_port、esp_lcd_co5300、cJSON(构建时从乐鑫组件仓库下载) | MIT / Apache-2.0 | 界面框架、显示、JSON 解析 |
| [kodediy/esp_lcd_touch_cst820](https://github.com/kodediy/esp_lcd_touch_cst820) | Apache-2.0 | CST820 触摸驱动(原样拷贝) |
| Project Nayuki, QR Code generator | MIT | 配网页的二维码 |
| Noto Sans CJK | SIL OFL 1.1 | 中文字库位图 |
| [Lucide](https://lucide.dev/)、[Phosphor Icons](https://phosphoricons.com/) | ISC、MIT | 界面图标 |

## 硬件

固件是给一块板子写的(**S31 Pod**, 鱼鹰 FAKE POD NANO PRO), 别的板子没试过。

| 部件 | 规格 |
|---|---|
| 主控 | ESP32-S31, 封装内 16MB Flash + 16MB PSRAM |
| 屏幕 | 2 寸方形 460×460 AMOLED(CO5300 控制器, QSPI; 鱼鹰 AM200Q460460FLS1), 整块都能显示; CST820 电容触摸 |
| 声音 | CS43131 DAC 直出耳机, **没有喇叭** |
| 输入 | 触摸、底部按键、电源键 |
| 电源 | AXP2101 电源管理 + 电池; PCF85063 RTC; QMI8658 IMU |
| 其它 | TF 卡槽(SDMMC 4-bit)、USB-C(USB-Serial/JTAG)、WiFi |

## 怎么用

1. **首次开机**: 没有 WiFi 时设备自己开热点, 手机连上后用浏览器打开 `http://192.168.4.1`(屏上有二维码), 选 WiFi、填密码。
2. **登录**: 屏上出二维码, 用手机上的网易云音乐 App 扫码。
3. **主页**是三张卡片 —— 每日推荐、热门歌曲、我喜欢的音乐。点进去是列表, 点哪首播哪首; 点"正在播放的那一行"进单曲页。
4. **单曲页**: 歌词和播放动画, 轻点中间切换; 底栏是上一首 / 播放暂停 / 下一首。从左往右滑返回上一页。
5. **按键**: 底部按键短按音量 −5%, 按住 0.8 秒亮屏 / 熄屏(熄屏时播放不停、触摸不响应); 电源键短按音量 +5%, 长按开关机。

## 仓库结构

```
firmware/               ESP-IDF 工程
  main/                 L5 装配: 初始化顺序、应用控制器(页面路由 / 按键语义)、USB 控制台、LVGL 的设备端(显示 / 触摸 / 数据同步)
  partitions.csv        分区表(16MB 闪存: NVS、PHY、12MB 的 factory)
  components/
    app_ui/             L4 LVGL 页面: 推荐主页 / 播放列表 / 单曲页, 以及配网、联网、登录、触摸测试页
    app_ncm/            L3 网易云接口(上面说的移植)
    app_player/         L3 播放器: 取流、MP3 解码、8MB 环形缓冲、预取、淡入淡出
    app_session/        L3 登录态
    app_net/ app_prov_web/ app_audio/ app_storage/ app_board/ app_settings/ app_kv/ credstore/
                        L2 系统服务: WiFi、配网页、音频混音、SD 卡、板级外设、设置、NVS 键值、凭据加密存储
    drv_display/ drv_touch/ drv_audio/ drv_board/      L1 驱动
    cubecore/ boardcfg/ minimp3/ qrcodegen/ pod_events/  L0 基础库: 事件总线、环形缓冲、重采样、板级常量、MP3 解码、二维码、事件词汇表
DESIGN.md               设计文档(分层规则、界面、核心流程、凭据与合规边界)
docs/                   开发台账、界面交接说明、许可清单、内存预算表等
tools/                  宿主测试、分层检查、字库与图标生成、板验与排障脚本
```

分层规则是"下层不认识上层", 由 `tools/check_layers.py` 自动校验。

## 构建

需要 **ESP-IDF v6.1.1**(本项目只在这个版本上构建过; S31 在这个版本里还是 bringup 目标)。LVGL 等组件由组件管理器在第一次构建时联网下载, 版本锁在 `firmware/dependencies.lock`。

```bash
. <ESP-IDF 安装目录>/export.sh
cd firmware
idf.py -DIDF_TARGET=esp32s31 build      # 第一次会按 sdkconfig.defaults 生成 sdkconfig
```

产物在 `firmware/build/`: `bootloader/bootloader.bin`、`partition_table/partition-table.bin`、`esp_pod.bin`。
字库和图标的生成结果已经入库, 平时构建不需要再跑 `tools/gen_lv_font.py`、`tools/gen_icons.py`。

不依赖板子的检查(在仓库根目录; 宿主测试需要 gcc):

```bash
tools/host_tests.sh              # 宿主回归(带 ASan / UBSan), 末尾的内存预算校验要先构建过
python3 tools/check_layers.py    # 分层依赖检查
```

## 烧录

```bash
python3 -m esptool --chip esp32s31 --port <串口> -b 460800 \
    --before default-reset --after no-reset --no-stub \
    --flash-mode dio --flash-freq 80m --flash-size 16MB \
    write-flash 0x2000  firmware/build/bootloader/bootloader.bin \
                 0x8000  firmware/build/partition_table/partition-table.bin \
                 0x20000 firmware/build/esp_pod.bin
```

烧完给板子断电重启(或按复位)。`--no-stub` 是 S31 在 IDF 6.1.1 下的烧法。这条命令不碰 `0x9000` 的 NVS 分区, 板上已经配好的 WiFi 和登录态会保留。
不想自己构建的话, [发布页](https://github.com/embalmer-Y/esp32s31-pod/releases)上有预编译的三个文件。

## USB 控制台

固件在 USB-Serial/JTAG 上提供一个命令行, `help` 列出全部命令: 截屏、注入触摸、帧耗时(`uistat`)、输入设备状态(`tp`)、模拟按键、播放器诊断等。

`tools/s31pod_console.py` 是配套的上位机脚本(需要 pyserial): `identify` 找板子, `capture --reset` 从开机开始抓日志, `cmd <命令…>` 发命令, `shot <文件>` 截屏。
它按板子的 USB 序列号找串口, 默认值是作者这块板, 别的板子要加 `--serial <序列号>`。
