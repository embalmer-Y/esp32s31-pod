# 第三方许可与出处（vendor licenses）

> 本文件是仓库内 vendored/衍生代码的许可义务清单，照 esp-cube `vendor-licenses.md` 的格式建，
> 记录"从 esp-cube 搬了什么、它们各自的出处与许可"（DESIGN.md §7.8）。
> **搬了什么就记什么**：以后每引入一份第三方代码/数据，先在这里登记、核实许可，再进仓库。
>
> 托管依赖（ESP-IDF 及 `main/idf_component.yml` 声明的 Component Registry 组件）由构建期
> 拉取、不入库，各自许可随组件分发，清单见 §2（2026-11-28 逐个读了组件自带的许可文件）。

## 0. 来源总览

| 来源 | 许可 | 进了 esp-pod 的什么 | 本文件 |
|---|---|---|---|
| esp-cube（用户自己的项目） | AGPL-3.0 | 绝大部分代码：板级驱动、cubecore、混音器、WiFi 管理、weapi、凭据存储、LVGL 绑定、字库 | — |
| lieff/minimp3 | CC0（公有领域） | MP3 解码器 | §1 |
| ESP-IDF v6.1.1 + 托管组件 | Apache-2.0 / MIT | 面板驱动、LVGL 及移植层、触摸抽象、cJSON | §2 |
| kodediy/esp_lcd_touch_cst820 v1.0.1 | Apache-2.0 | CST820 触摸驱动（原样拷贝） | §3 |
| NeteaseCloudMusicApiEnhanced/api-enhanced | MIT | `ncm_weapi.c`（其 `weapi()` 的 C 移植）；接口口径参考 | §4 |
| Noto Sans CJK | SIL OFL 1.1 | 中文字库 `ui_font_cjk18.c` 的渲染来源 | §8 |
| Project Nayuki, QR Code generator library | MIT | 二维码编码器 `components/qrcodegen/`（原样拷贝；M1 引入） | §10 |
| Lucide 1.84.0 | ISC | 界面线宽（镂空）图标位图 `ui_img_icons.c` 的渲染来源（子集字体 `tools/icons/lucide/`；2026-12-01 引入） | §11 |
| Phosphor Icons 2.1.2 | MIT | 界面实心图标位图 `ui_img_icons.c` 的渲染来源（子集字体 `tools/icons/phosphor/`；2026-12-01 引入） | §11 |

**结论（2026-11-28）：没有发现不能搬的内容。** 有五处需要履行署名义务，均已落实：
MIT（api-enhanced、cJSON、LVGL、qrcodegen）、Apache-2.0（CST820 驱动保留文件头与 `license.txt`）、
OFL（字库出处声明）。

## 1. minimp3（CC0 公有领域）

`firmware/components/minimp3/`（`minimp3.h`、`mp3dec_shim.c`、`include/mp3dec.h`）为 vendored
MP3 解码器，**原样搬自 esp-cube**（esp-cube 于 2026-11-20 用它替换了 RPSL 许可的 mp3_helix）。

- 上游：lieff/minimp3，CC0 1.0 Universal（公有领域贡献），没有版权约束。
- `mp3dec.h` / `mp3dec_shim.c` 是 esp-cube 自己写的 helix 兼容垫片，**不是** RealNetworks 的
  helix 代码（那一套是 RPSL 许可，与 AGPL 不兼容，esp-cube 已移除）。垫片把 minimp3 的
  符号加了 `espcube_mp3dec_*` 前缀（避开 esp_audio_codec 的内嵌副本）；esp-pod 不引入那个库，
  前缀保留，不改已验证代码。
- esp-pod 用到它的时间：M3（播放器）。M0 骨架里它只是被编译进静态库，没有调用方。

## 2. 托管依赖清单（构建期拉取，不入库）

版本钉在 esp-cube 在本板首板上实测的版本（`firmware/dependencies.lock` 锁定）。下表的许可
是 2026-11-28 直接读 `firmware/managed_components/<组件>/` 里的许可文件得到的：

| 依赖 | 版本 | 许可（许可文件里的原文） | 版权声明 | 与 AGPL-3.0 的兼容性 |
|---|---|---|---|---|
| ESP-IDF | v6.1.1 | Apache License 2.0（`~/esp/esp-idf/LICENSE`） | Espressif Systems | 兼容（Apache-2.0 → AGPL 单向兼容） |
| espressif/esp_lcd_co5300 | 2.2.0 | Apache License 2.0（`license.txt`） | Espressif | 兼容 |
| espressif/esp_lvgl_port | 2.9.0 | Apache License 2.0（`license.txt`） | Espressif | 兼容 |
| espressif/esp_lcd_touch | 1.2.1 | Apache License 2.0（`license.txt`） | Espressif | 兼容 |
| espressif/cmake_utilities | 0.5.3（被 co5300 间接拉入） | Apache License 2.0（`license.txt`） | Espressif | 兼容 |
| lvgl/lvgl | 9.6.0 | MIT licence（`LICENCE.txt`） | Copyright (c) 2025 LVGL Kft | 兼容 |
| espressif/cjson | 1.7.19~2 | MIT（`LICENSE`） | Copyright (c) 2009-2017 Dave Gamble and cJSON contributors | 兼容 |

扫描结果：没有任何托管组件带 GPL / LGPL / AGPL 许可文件。

- **cJSON 的来源与 DESIGN.md 初稿不同**：DESIGN.md §4.4 原写"cJSON | IDF 自带"。实测
  IDF v6.1.1 的 `components/` 下**没有** json/cjson 组件（乐鑫已把它移到 Component Registry），
  所以这里显式依赖 `espressif/cjson`，DESIGN.md §4.4 已据此更正。
- 以后新增二维码编码库、其他组件时，在这一节加一行，并先核实许可（DESIGN.md §4.4）。

## 3. CST820 触摸驱动（Apache-2.0，原样拷贝）

`firmware/components/drv_touch/esp_lcd_touch_cst820.c`、`include/esp_lcd_touch_cst820.h`、
`license.txt` 来自 kodediy/esp_lcd_touch_cst820 **v1.0.1**，**原样拷贝**（连同 `idf_component.yml`
里对 `esp_lcd_touch: ^1.0.4` 的依赖声明）。

- 许可：Apache License 2.0。文件头带 `SPDX-FileCopyrightText: 2025 KODE DIY, SL` 与
  `SPDX-License-Identifier: Apache-2.0`，目录里保留完整 `license.txt` —— Apache-2.0 的署名义务
  已满足。**不要删这两个文件头和 `license.txt`**。
- esp-pod 自己写的只有同目录的 `drv_touch.c/.h`（I2C panel-io 桥接、板级配置、方向校准宏、
  采样接口）。
- 与 AGPL-3.0 兼容。

## 4. 网易云音乐（app_ncm）：api-enhanced 的 MIT 移植

**`ncm_weapi.c` 是 api-enhanced `util/crypto.js` 里 `weapi()` 函数的 C 移植。**

- 来源项目：NeteaseCloudMusicApiEnhanced/api-enhanced，MIT License，
  版权声明 `Copyright (c) 2013-2022 Binaryify`（2026-11-28 直接读了本机只读副本
  `~/scratch/ncm_refs/api-enhanced/LICENSE` 核对）。
- 移植内容：`weapi()` 的算法步骤（随机密钥 → 双层 AES-CBC → 密钥倒序做裸 RSA → 拼表单）与
  四个常量（预置密钥、初始向量、62 字符表、RSA-1024 公钥模数）。用 mbedtls PSA 的 AES 和大数
  运算重写。这些常量本身是网易云网页端自带的公开值，但实现是照那个函数移植的，**按"移植了
  MIT 代码"对待**。
- 本文件原样搬自 esp-cube（未改算法与常量），文件头已注明移植出处。
- **M2 已做的移植（2026-11-28）**：登录三个接口（取二维码 key、查扫码状态、账号信息）照 api-enhanced 的
  `module_login_qr_key.js` / `module_login_qr_check.js` / `module_login_status.js` 与 `util_request.js` 写成 C 版本 ——
  只移植"请求构造"这一小层（路径、参数、加密方式、登录 cookie 从 `Set-Cookie` 响应头里取），不含它的
  服务端、路由、cookie 管理、eapi / xeapi 加密。同样按移植对待，适用下面的 MIT 义务。
- `tools/ncm_probe.py` 是同一个 `weapi()` 函数的 **Python 移植**（电脑上探测接口口径用的，不进固件），常量与
  `ncm_weapi.c` 逐项对应；同样适用下面的 MIT 义务。它的算法和常量注释里已写明出处。
- 响应解析 `ncm_resp.c`、登录态判定 `session_logic.c` 是自己写的，不是移植；它们依赖的 cJSON 是托管组件
  `espressif/cjson`（MIT，见 §2）。宿主测试直接编译托管组件里的 cJSON 源文件。
- 后续 M3 的歌单、歌曲详情接口同理。
- **登录接口的请求样式也是照它的代码移植的（2026-11-28，登录实测后）**：明文 api 分支的请求头（UA、`os=pc` 那一组
  cookie 的拼法）照 `util_request.js` 的 'api' 分支和 `processCookieObject()`；设备 id 的格式照 `util/index.js` 的
  `generateDeviceId()`；"登录刷新"的路径照 `module/login_refresh.js`。同样按移植对待，适用下面的 MIT 义务。
  **没有搬的**：它写死在源码里的共享匿名令牌（`MUSIC_A`，那是别人注册的匿名账号凭据）、`register_anonimous`
  用到的 xeapi 加密、各种验证码接口。
- 核对用的 api-enhanced 完整源码（4.41.1，MIT）下载在仓库之外：`~/scratch/ncm_refs2/src/api-enhanced-main/`
  （只读，不执行）。之前零散下载在 `~/scratch/ncm_refs/api-enhanced/` 的那份缺了几个模块（`login_token_refresh`
  那个路径是 404，实际的模块名是 `login_refresh`）。
- **MIT 义务：保留版权声明与许可声明** —— 即下面全文：

```
The MIT License (MIT)

Copyright (c) 2013-2022 Binaryify

Permission is hereby granted, free of charge, to any person obtaining a copy
of this software and associated documentation files (the "Software"), to deal
in the Software without restriction, including without limitation the rights
to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
copies of the Software, and to permit persons to whom the Software is
furnished to do so, subject to the following conditions:

The above copyright notice and this permission notice shall be included in
all copies or substantial portions of the Software.

THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN
THE SOFTWARE.
```

**定位**：`app_ncm` 是**个人原型**——设备直连网易云的社区逆向接口，不构成官方授权，不承诺
商业分发，不绕过付费与版权限制（DESIGN.md §6）。许可兼容不改变平台风险。

## 5. CS43131 DAC 寄存器驱动（自写；参考出处）

`firmware/components/drv_audio/cs43131.c/.h`（Cirrus Logic CS43131 驱动）为 **esp-cube 自写**：
按芯片手册的寄存器语义实现，未复制任何第三方代码，不引入许可义务。原样搬入 esp-pod，
**只加了一个只读函数 `cs43131_debug_read()`**（读三个寄存器，用于排查"耳机不出声"）。

esp-cube 的核查记录（2026-11-27）：厂商仓库 `osptek/devkit-fake_pod_nano_pro` 及其组织其余
116 个仓库均无固件源码/例程；乐鑫 `esp-adf` / `esp-iot-solution` / `esp-dev-kits` / `esp-bsp` 等
无 cs43* 文件；Component Registry 搜 `cs43` / `cs4313` 无结果。实现时只把下列公开实现当作
**寄存器取值与时序的交叉核对材料**（事实不受版权保护，代码表达未采用）：

| 参考实现 | 许可 | 用途 |
|---|---|---|
| `a505283042/FakePod_S31`（同板固件） | MIT | 上电/掉电时序、晶振就绪中断、输出档位取值核对 |
| `leosongyyy/night-player-fake-pod-nano`（同板固件） | MIT | ASP 从机接口与 pop-free 序列核对 |
| `errere/cs43131_espidf` | Unlicense（公有领域） | 电源域位定义与 I2C 帧格式核对 |

同板社区项目 `JokerCatz/JukeDial`（GPL-3.0/LGPL-3.0）、`JokerCatz/TamaPoke-FakePod`
（CC BY-NC-SA 4.0）、`a505283042/FakePod_Custom`（无许可证）：**未参考、未使用**，后续也不要
从中取码（与 AGPL-3.0 不兼容或无法合规）。

## 6. AXP2101 / PCF85063 板级寄存器驱动（自写；参考出处）

`firmware/components/drv_board/` 下的 `axp2101.c`（X-Powers AXP2101 PMIC）、`pcf85063.c`
（NXP PCF85063 RTC）为 **esp-cube 自写**：按数据手册的寄存器语义实现，未复制任何第三方代码。
原样搬入 esp-pod。**QMI8658（IMU）驱动没有搬** —— esp-pod 没有姿态类功能。

esp-cube 的核查记录（2026-11-27）：IDF v6.1.1 不含 PMIC / RTC 芯片驱动组件；espressif 组织下
无 PMIC 仓库；Component Registry `espressif/esp_pmic` 不存在（404）。下列材料只用作**寄存器
地址、位定义与时序事实的交叉核对**：

| 器件 | 一手依据 | 交叉核对（许可） |
|---|---|---|
| AXP2101 | 《AXP2101 Datasheet V1.4_en》§6.13 寄存器描述（厂商文档，仅读事实；厂商声明不得再分发） | `lewisxhe/XPowersLib`（MIT）；`kevin-assen/axp2101`（MIT）；同板 `leosongyyy/night-player-fake-pod-nano`（MIT，仅取"PMU IRQ 开漏低有效""本板 TS 为固定电阻无 NTC""电源轨寄存器不可写"三条板级事实） |
| PCF85063 | Linux 主线 `drivers/rtc/rtc-pcf85063.c`（GPL-2.0，**仅核对寄存器地址与位定义**，代码表达未采用） | `lewisxhe/SensorLib`（MIT）`SensorPCF85063.hpp` |

CS43131 空闲下电/唤醒序列（`cs43131.c` 的 sleep/wake 接口）沿用 §5 的出处，按手册 Example 5-6
的步骤顺序实现。无许可证的社区仓库（如 `velijv/LILYGO-T-Watch-S3-ESPHome`、
`Xinyuan-LilyGO/*`、`eggfly/AXP2101`）**未参考、未使用**。

## 7. CO5300 面板初始化序列（事实来源；命令表自写）

`firmware/components/drv_display/drv_display_qspi.c` 里的初始化命令表 `s_stock_init` 为
**esp-cube 自写**，驱动本体是乐鑫 `espressif/esp_lcd_co5300`（Apache-2.0，托管依赖，见 §2）。
表里的命令字与参数是让面板工作的硬件事实：

| 表 | 适用板 | 事实来源 |
|---|---|---|
| `s_stock_init`（esp-pod 唯一的一张） | S31 Pod 内置屏 | 板上原厂固件（esp-cube 只读备份）反汇编读出的 10 条命令与参数（2026-11-28） |

esp-cube 里另有一张"鱼鹰模组例程"表（旧核心板用，来源 `osptek/display-amoled-2inch-460x460`
的 `co5300_init_cmds.h`）—— **esp-pod 没有搬**（它在 Pod 上不能正常显示）。

esp-cube 的如实补记（2026-11-28）：从原厂固件读出序列**之后**，为核对寄存器含义读了同板社区
项目 `JokerCatz/TamaPoke-FakePod` 的 `co5300.c` 的**注释**（该文件声明 LGPL-2.1-or-later，
仓库整体 CC BY-NC-SA 4.0 —— 两种许可都与 AGPL-3.0 不兼容，**代码表达未采用**）。本项目没有
复制其任何代码或表。读时未见 CO5300 手册，寄存器含义仅有"原厂实际这样下发"这一层依据。

## 8. 中文字库 `ui_font_cjk18.c`（Noto Sans CJK，SIL OFL 1.1）

`firmware/components/app_ui/ui/ui_font_cjk18.c` 由 `tools/gen_lv_font.py` 用系统字体
**Noto Sans CJK SC Regular**（Debian 包 `fonts-noto-cjk`，
`/usr/share/fonts/opentype/noto/NotoSansCJK-Regular.ttc#2`）渲染生成，18px A8。字体许可是
**SIL Open Font License 1.1**。

- esp-cube 时期的范围（到 2026-11-28 M2）：全 GB2312 汉字区 + ASCII + 常用符号，6886 字符，位图 2093KB。
- **2026-11-28（M3）扩大**：加上 GB2312 第 1 区（符号）、第 2 区（数码）、第 4 / 5 区（平 / 片假名）、第 6 区（希腊）、
  第 7 区（西里尔），外加 `ー・〜°`、半角假名（U+FF61 ~ U+FF9F）和 `♪♫♬♩♥♡▶◀‖`。现在 7391 字符，位图 2181KB。
  字体和脚本没变，只是字符范围变大（脚本默认开，`--no-extra-rows` 回到原来的范围）。
- **2026-11-30 更换**（用户要求"语言最多的同时占用内存较小的"，选型依据见 `docs/字库调研.md`）：位深 8 → **4 位/像素**；字符集扩到汉字全集（CJK 统一表意文字 + 扩展 A）、谚文、拉丁扩展、全角等，**41,282 字符**，字库 6.93MB（位图 6,182,665 字节放在 `ui_font_cjk18.bin`，由 `ui_font_cjk18.S` 用 `.incbin` 嵌进镜像；`.c` 里只剩描述表与码点表）。**字体和许可没变**，仍是同一个 Noto Sans CJK SC；渲染脚本加了 `--bpp` / `--charset` / `--bin` 三个选项。**全机只有 18px 这一张字号**（用户定了不做 24px）。

- 位图字库文件里原先没有写字体出处（esp-cube 的遗留待办）。**esp-pod 已补**：
  - 字库 `.c` 文件头加了"由 Noto Sans CJK（SIL Open Font License 1.1）渲染生成"的声明；
  - `tools/gen_lv_font.py` 的输出头部也会写出处声明（以后生成别的字号时自动带上）。
- 位图字库算不算字体的衍生作品有不同理解；稳妥做法是声明出处（DESIGN.md §7.8）。
- **核实记录（2026-11-28）**：用改过的 `tools/gen_lv_font.py`（系统 python3 + Pillow 12.1.1）
  以同一字体重新生成 18px 全量字库，与仓库里的文件**逐字节一致**（从 `#include "lvgl.h"` 起
  比对）—— 证明它确实由该脚本 + Noto Sans CJK SC 生成，且工具的额外符号表扩充不影响 18px
  全量字库的输出。
- **扩大范围的核实记录（2026-11-28，M3）**：先用脚本原样重新生成，与仓库里的版本逐字节一致（忽略注释）；扩大范围后
  用脚本逐个码位比对 —— **原有 6886 个字形的位图和度量零改动**，新增 505 个；新增的符号先用 Pillow 逐个核对在
  Noto Sans CJK 里**真有字形**（`⏸ ⏭ ▮ ▯ ❤` 在这个字体里是空框，没有收）。
- 以后要生成别的字号时（24px 子集 **不做了**，用户 2026-11-30 定；14px 中文字库也没有），仍用 Noto Sans CJK；**换别的字体前先核实
  其许可允许嵌入与再分发**。

## 9. 以后引入第三方内容时的规矩（从用户指令与 DESIGN.md §7.7-7.8 带来）

1. 引入任何第三方代码前先核实许可证；**不使用** GPL、CC BY-NC-SA、无许可证的代码。
2. 下载的第三方内容一律当不可信数据：放在独立的空目录里，只读，不执行。
3. 记录"搬了什么就记什么"：本文件随代码更新。
4. 当前已知**不能用**的同板社区项目：`JokerCatz/JukeDial`（GPL-3.0/LGPL-3.0）、
   `JokerCatz/TamaPoke-FakePod`（CC BY-NC-SA 4.0）、`a505283042/FakePod_Custom`（无许可证）。

## 10. qrcodegen —— QR Code generator（MIT，原样拷贝；M1 引入）

`firmware/components/qrcodegen/qrcodegen.c`、`qrcodegen.h` 来自 Project Nayuki 的
*QR Code generator library*（C 版）：https://github.com/nayuki/QR-Code-generator ，上游提交
`9a217d443937f60cc56c1458c39a211d7f2d3af5`（2026-11-03）。

- **用途**（DESIGN.md §3.2、§4.4）：屏上显示二维码 —— 配网页的地址码（M1）、登录页的登录码（M2）。
- **许可：MIT**，`Copyright (c) Project Nayuki. (MIT License)`。上游仓库根目录没有单独的 LICENSE 文件，
  许可全文写在每个源文件头部；`Readme.markdown` 里也有。本目录的 `LICENSE` 是从 `qrcodegen.h` 文件头
  提取的 MIT 全文。**MIT 义务：保留版权声明与许可声明** —— 两个源文件头部的声明原样保留，另附 `LICENSE`。
- **改动：无。** 两个文件与上游逐字节一致（引入时用 `cmp` 核对）。
- **引入前的审查（2026-11-28，规矩：下载的第三方内容当不可信数据，放独立只读目录，只读不执行）**：
  - 下载到 `~/scratch/esp-pod_refs/qrcodegen/`（独立空目录，设为只读）后通读结构；
  - `#include` 只有标准头：`assert.h` `limits.h` `stdlib.h` `string.h` `stdbool.h` `stddef.h` `stdint.h`；
  - 被调用的外部函数只有 `assert`（53 处）、`memcpy`（1）、`memmove`（2）、`memset`（9）、`strlen`（3）——
    **没有**文件 / 网络 / 系统 / 动态内存 / 环境变量调用；
  - 没有全局可变状态；唯一的条件编译是 `QRCODEGEN_TEST`（给上游测试暴露内部函数，默认不用）。
  - 结论：只做纯计算，可以引入。
- **功能验证（宿主，2026-11-28）**：`components/qrcodegen/test/test_qrcodegen.c` 做结构检查（尺寸、
  三个角的查找图案及其分隔环、两次生成逐位相同、超长输入被拒绝），并把每个测试文本渲染成图像，再用
  两个独立解码器读回来与原文比对（`tools/qr_decode_check.py`）：**zxing-cpp 70/70、OpenCV 68/70**
  （OpenCV 漏检的 2 张 zxing 读得出来，是 OpenCV 的问题）。覆盖配网页地址（18 字节，版本 2）和 1~64
  字节 key 的登录地址（37~100 字节，版本 2~5）。


## 11. 图标位图 `ui_img_icons.c`（Lucide 1.84.0 ISC + Phosphor Icons 2.1.2 MIT）

用户 2026-12-01: "我们整体的UI图标样式可以直接在网上下载现成的"。比较了 Lucide / Phosphor / Tabler / Remix 四套
（都下载到仓库外的独立目录渲染成对比图看过）。当天的分工定成: **线宽（镂空）的图标用 Lucide, 实心的用 Phosphor**
（用户看了对比图: "candidates.png中的镂空简约图标我觉得就挺好的"; Lucide 没有实心版, 红心 / 柱状图保留 Phosphor 的实心）。
两套都可以从 npm registry 取（`lucide-static@1.84.0`、`@phosphor-icons/web@2.1.2` 的 tarball）, 下载于 2026-12-01。

- **进了仓库的东西**（`tools/icons/`）:
  - `lucide/Lucide.subset.ttf`（1,808 字节）: skip-back / skip-forward / play / pause / chevron-right 五个字形;
    `lucide/LICENSE`: 上游 LICENSE 原文（**ISC**, `Copyright (c) 2026 Lucide Icons and Contributors`）。
    上游 `font/lucide.ttf` sha256 = `caafe0b9…9d5a2`。子集化前先把 GSUB / GPOS / GDEF 三张表剥掉了（fontTools 解析不了它的 GSUB;
    图标字体用不到排版特性）—— 这是与上游唯一的差别, 字形轮廓未改。
  - `phosphor/Phosphor-Fill.subset.ttf`（2,112 字节）: heart / chart-bar / calendar-blank; `phosphor/LICENSE`: 上游 LICENSE 原文
    （**MIT**, `Copyright (c) 2020-2021 Phosphor Icons`）。上游 `src/fill/Phosphor-Fill.ttf` sha256 = `a53f5d26…2940a`。
  - `--name-IDs='*'` 保留了字体里的版权与许可记录。
- **生成的位图**: `firmware/components/app_ui/ui/ui_img_icons.c` / `.h`（`tools/gen_icons.py`, 共 14,096 字节, 全在 flash）。
- **许可: ISC / MIT**, 都与 AGPL-3.0 兼容。义务是保留版权声明与许可声明: 子集字体的 name 表里保留了, 两份 LICENSE 随字体入库,
  生成的 `.c` / `.h` 文件头写明出处。
- **换图标 / 加图标的做法**写在 `tools/gen_icons.py` 头部与 `tools/icons/README.md`; 规矩（`docs/UI交接说明.md` §15）: **界面上的图标不手画, 一律从这两套里取。**
