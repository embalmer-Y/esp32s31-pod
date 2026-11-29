#!/usr/bin/env bash
# s31pod_flash.sh —— esp-pod 固件烧录命令(会覆盖板上的固件!)
#
# 用法: tools/s31pod_flash.sh [--yes] [--erase-nvs]
#   不带 --yes       只打印将要做的事(干跑), 不碰板子以外的任何写入
#   --erase-nvs      同时把 NVS 分区(0x9000, 32KB)写成全 0xFF(= 擦除)
#
# ⚠ 许可的口径(用户 2026-11-28 定): 普通的升级重烧(不带 --erase-nvs)已有长期授权, 不必再问。
#   不在授权范围里的仍要用户【当次】明确许可: --erase-nvs(清掉 WiFi 和登录态)、擦除整片 flash、
#   动原厂固件的备份。本脚本只是把命令固定下来, 不代表许可。
#   烧录一律前台等它结束: 后台烧录还没完就去抓串口会抢端口、把烧录打断(2026-11-28 踩过)。
#
# 沿用 esp-cube 在 S31 上验证过的烧录做法(tools/s31pod_flash.sh):
#   - --no-stub: IDF 6.1.1 里 S31 是 IDF_ENV_BRINGUP, 这是官方支持路径(实测 631 kbit/s);
#   - --after no-reset: 烧完停在下载模式, 随后用 tools/s31pod_console.py capture --reset
#     从应用启动开始抓日志;
#   - 端口按 USB 序列号定位(tools/s31pod_console.py identify), 不按 ttyACM 序号猜。
#
# 什么时候用 --erase-nvs: 板上 NVS 里留着别的固件(原厂 / esp-cube 调试镜像)写的数据时。
# esp-cube 的镜像往 NVS 存过占位的 WiFi 配置("your-ssid"), 不擦的话 esp-pod 开机会把它
# 当成"已有凭据"去连一个不存在的热点。只擦 NVS 分区(0x9000~0x11000), 不碰别的分区。
# 平时升级重烧【不要】带它 —— 那会清掉用户配好的 WiFi 和登录态。
set -euo pipefail

root="$(cd "$(dirname "$0")/.." && pwd)"
confirm=""
erase_nvs=""
nvs_img=""
for arg in "$@"; do
    case "$arg" in
        --yes) confirm="--yes" ;;
        --erase-nvs) erase_nvs="--erase-nvs" ;;
        *) echo "用法: $0 [--yes] [--erase-nvs]"; exit 2 ;;
    esac
done

img="$root/firmware/build"
app_bin="$img/esp_pod.bin"
[ -s "$app_bin" ] || { echo "没有镜像: $app_bin (先在 firmware/ 下构建)"; exit 4; }
# 镜像必须是当前源码编出来的: 有会影响构建的文件比 app 二进制新 → 拒绝
# (防"编译失败却烧了旧镜像" —— esp-cube 首板时实际踩过一次)。
# 只看会影响构建的文件(源码/头文件/构建脚本/配置); 说明文档、测试、许可文件不参与构建, 改了不算。
# grep -v 在"没有要过滤掉的行"时以 1 退出, 严格模式下会让脚本静默退出 → 必须 || true
stale="$(find "$root/firmware/components" "$root/firmware/main" "$root/firmware/partitions.csv" \
              "$root/firmware/CMakeLists.txt" "$root/firmware/sdkconfig.defaults" \
              "$root/firmware/sdkconfig.defaults.esp32s31" "$root/firmware/sdkconfig" \
              -newer "$app_bin" -type f 2>/dev/null \
        | /bin/grep -E '\.(c|h|cpp|S|csv|yml|txt|projbuild)$|Kconfig|sdkconfig' \
        | /bin/grep -v -E "/build|__pycache__|/test/" | head -5 || true)"
if [ -n "$stale" ]; then
    echo "拒绝: 下列源文件比镜像新, 先重新编译:"
    echo "$stale"
    exit 5
fi

. "$HOME/esp/esp-idf/export.sh" >/dev/null 2>&1
port="$(python3 "$root/tools/s31pod_console.py" identify | sed -n 's/^端口: //p')" || {
    echo "板子不可访问(identify 失败, 见上方提示: 2=未接板子 3=无串口权限)"; exit 3; }
[ -n "$port" ] || { echo "没找到板子"; exit 3; }

files=(
    0x2000  "$img/bootloader/bootloader.bin"
    0x8000  "$img/partition_table/partition-table.bin"
    0x20000 "$img/esp_pod.bin"
)
if [ -n "$erase_nvs" ]; then
    # 全 0xFF 的 32KB = 擦除后的 NVS 分区(用 write-flash 写, 不依赖 erase-region)
    nvs_img="$(mktemp /tmp/esp-pod-nvs-ff.XXXXXX.bin)"
    head -c $((0x8000)) /dev/zero | tr '\000' '\377' > "$nvs_img"
    files+=(0x9000 "$nvs_img")
fi
for f in "${files[@]}"; do
    case "$f" in 0x*) ;; *) [ -s "$f" ] || { echo "缺文件或为空: $f"; exit 4; } ;; esac
done

cmd=(python3 -m esptool --chip esp32s31 --port "$port" -b 460800
     --before default-reset --after no-reset --no-stub
     write-flash "${files[@]}")
echo "将把 esp-pod 镜像写入 $port:"
printf '  '; printf '%s ' "${cmd[@]}"; echo
if [ -n "$erase_nvs" ]; then
    echo "  (含 NVS 分区擦除: 0x9000 起 32KB → 板上原有的 NVS 数据会被清掉)"
fi
if [ "$confirm" != "--yes" ]; then
    echo "(干跑; 加 --yes 才真正写入 —— 许可的口径见本脚本头部)"
    [ -n "$nvs_img" ] && rm -f "$nvs_img"
    exit 0
fi

t0=$(date +%s)
"${cmd[@]}"
[ -n "$nvs_img" ] && rm -f "$nvs_img"
echo "烧录完成 ($(( $(date +%s) - t0 ))s), 芯片停在下载模式。接着抓启动日志:"
echo "  python3 $root/tools/s31pod_console.py capture --reset --secs 60"
