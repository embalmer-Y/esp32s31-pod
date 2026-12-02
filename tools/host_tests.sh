#!/usr/bin/env bash
# host_tests.sh —— 宿主回归统一入口(零设备/零网络/零凭据)
#
# 搬自 esp-cube tools/host_tests.sh, 只保留 esp-pod 搬进来的纯 C 模块:
#   RTC 日历编解码 / 板级按键消抖判定 / 信任区+EPSCV2 容器 / 凭据存储
#   外加 esp-pod 自己的纯逻辑: PCM 增益斜坡 / 配网判定 / 响应解析 / 登录判定 / 播放器判定
#   外加基础库(2026-11-29 架构重构补): 小工具 / 重采样 / 环形缓冲 / 事件总线(后两个用单线程 FreeRTOS 桩)
# 外加两个静态检查: 分层依赖、内存预算 map(需先构建)。
#
# 用法: tools/host_tests.sh
# 退出码 0 = 全绿。构建退出码独立检查(勿与运行混判)。
set -u
cd "$(dirname "$0")/.."

FAIL=0
# store_crypt 的解密缓存按固件语义常驻不释放(直接用 store_crypt 的测试结束时它还活着);
# 与 esp-cube 同口径关闭泄漏检测 —— 真正的越界/未定义行为仍由 ASan/UBSan 抓
export ASAN_OPTIONS=detect_leaks=0
C=firmware/components
STUBS="-I tools/host_stubs"
SAN="-fsanitize=address,undefined -fno-sanitize-recover=all -fno-omit-frame-pointer"
run() {   # run <名字> <可执行文件> <源文件...>
    local name="$1" bin="$2"; shift 2
    if ! gcc -std=c11 -g -O1 $SAN -Wall -Wextra -Wno-unused-parameter "$@" -o "$bin"; then
        echo "BUILD FAIL: $name"; FAIL=1; return
    fi
    "$bin" || FAIL=1
}

echo "== RTC 日历编解码( drv_board/rtc_time.c ) =="
run test_rtc_time /tmp/esp-pod-test_rtc_time -I "$C/drv_board" \
    "$C/drv_board/test/test_rtc_time.c" "$C/drv_board/rtc_time.c"

echo "== 板级按键消抖判定( app_board/board_logic.c ) =="
run test_board_logic /tmp/esp-pod-test_board_logic -I "$C/app_board" \
    "$C/app_board/test/test_board_logic.c" "$C/app_board/board_logic.c"

echo "== 信任区 + EPSCV2 容器( credstore ) =="
run test_trust_crypt /tmp/esp-pod-test_trust_crypt -I "$C/credstore/include" $STUBS \
    "$C/credstore/test/test_trust_crypt.c" \
    "$C/credstore/src/trust.c" "$C/credstore/src/store_crypt.c"

echo "== 凭据存储( credstore ) =="
run test_credstore /tmp/esp-pod-test_credstore -I "$C/credstore/include" $STUBS \
    "$C/credstore/test/test_credstore.c" \
    "$C/credstore/src/credstore.c" "$C/credstore/src/store_crypt.c"

echo "== 网页配网判定逻辑( app_prov_web/prov_logic.c; 用 cubecore 的 UTF-8 校验 ) =="
run test_prov_logic /tmp/esp-pod-test_prov_logic -I "$C/app_prov_web" -I "$C/cubecore/include" \
    "$C/app_prov_web/test/test_prov_logic.c" "$C/app_prov_web/prov_logic.c" "$C/cubecore/cube_util.c"

echo "== 网易云响应解析( app_ncm/ncm_resp.c; 用真的 cJSON ) =="
CJSON=firmware/managed_components/espressif__cjson/cJSON
if [ -f "$CJSON/cJSON.c" ]; then
    run test_ncm_resp /tmp/esp-pod-test_ncm_resp -I "$C/app_ncm/include" -I "$CJSON" -I "$C/cubecore/include" \
        "$C/app_ncm/test/test_ncm_resp.c" "$C/app_ncm/ncm_resp.c" "$C/cubecore/cube_util.c" "$CJSON/cJSON.c"
else
    echo "  SKIP: 没有托管组件目录 $CJSON(先构建一次固件再跑)"; FAIL=1
fi

echo "== 网易云登录态判定逻辑( app_session/session_logic.c ) =="
run test_session_logic /tmp/esp-pod-test_session_logic -I "$C/app_session" -I "$C/app_ncm/include" \
    "$C/app_session/test/test_session_logic.c" "$C/app_session/session_logic.c"

echo "== 播放器小图标( app_ui/ui_icons.c, 纯像素 ) =="
run test_icons /tmp/esp-pod-test_icons -I "$C/app_ui/ui" \
    "$C/app_ui/test/test_icons.c" "$C/app_ui/ui/ui_icons.c"

echo "== 带抖动的竖向渐变( app_ui/ui_dither.c: 16 位色屏上卡片底色不做抖动会是几条色带 ) =="
run test_dither /tmp/esp-pod-test_dither -I "$C/app_ui/ui" \
    "$C/app_ui/test/test_dither.c" "$C/app_ui/ui/ui_dither.c"

echo "== 界面文本小工具( app_ui/ui_text.c: 昵称按字符截断、时长格式化 ) =="
run test_text /tmp/esp-pod-test_text -I "$C/app_ui/ui" \
    "$C/app_ui/test/test_text.c" "$C/app_ui/ui/ui_text.c"

echo "== 左滑返回手势判定( app_ui/ui_gesture.c ) =="
run test_ui_gesture /tmp/esp-pod-test_ui_gesture -I "$C/app_ui/ui" \
    "$C/app_ui/test/test_ui_gesture.c" "$C/app_ui/ui/ui_gesture.c"

echo "== 歌词同步与 7 槽映射( app_ui/ui_lyric_sync.c ) =="
run test_ui_lyric_sync /tmp/esp-pod-test_ui_lyric_sync -I "$C/app_ui/ui" \
    "$C/app_ui/test/test_ui_lyric_sync.c" "$C/app_ui/ui/ui_lyric_sync.c"

echo "== 单曲页动画纯整数计算( app_ui/ui_anim_math.c ) =="
run test_ui_anim_math /tmp/esp-pod-test_ui_anim_math -I "$C/app_ui/ui" \
    "$C/app_ui/test/test_ui_anim_math.c" "$C/app_ui/ui/ui_anim_math.c"

echo "== 小工具: 清零 / 夹取 / UTF-8( cubecore/cube_util.c ) =="
run test_cube_util /tmp/esp-pod-test_cube_util -I "$C/cubecore/include" \
    "$C/cubecore/test/test_cube_util.c" "$C/cubecore/cube_util.c"

echo "== 重采样( cubecore/cube_resampler.c ) =="
run test_cube_resampler /tmp/esp-pod-test_cube_resampler -I "$C/cubecore/include" \
    "$C/cubecore/test/test_cube_resampler.c" "$C/cubecore/cube_resampler.c" -lm

echo "== 环形缓冲( cubecore/cube_ringbuf.c; FreeRTOS 是单线程桩, 只验数据通路 ) =="
run test_cube_ringbuf /tmp/esp-pod-test_cube_ringbuf -I "$C/cubecore/include" $STUBS \
    "$C/cubecore/test/test_cube_ringbuf.c" "$C/cubecore/cube_ringbuf.c" tools/host_stubs/freertos_stubs.c

echo "== 事件总线( cubecore/cube_event_bus.c; 同上 ) =="
run test_cube_event_bus /tmp/esp-pod-test_cube_event_bus -I "$C/cubecore/include" $STUBS \
    "$C/cubecore/test/test_cube_event_bus.c" "$C/cubecore/cube_event_bus.c" tools/host_stubs/freertos_stubs.c

echo "== PCM 增益斜坡( cubecore/cube_pcm.c ) =="
run test_cube_pcm /tmp/esp-pod-test_cube_pcm -I "$C/cubecore/include" \
    "$C/cubecore/test/test_cube_pcm.c" "$C/cubecore/cube_pcm.c"

echo "== 播放器判定逻辑( app_player/player_logic.c ) =="
run test_player_logic /tmp/esp-pod-test_player_logic -I "$C/app_player/include" -I "$C/app_ncm/include" \
    -I "$C/cubecore/include" \
    "$C/app_player/test/test_player_logic.c" "$C/app_player/player_logic.c" "$C/cubecore/cube_pcm.c"

echo "== 二维码编码库( qrcodegen, vendored ) =="
QRDIR=/tmp/esp-pod-qr
rm -rf "$QRDIR" && mkdir -p "$QRDIR"
# (自带 main 的程序要带一个输出目录参数, 不走 run)
if gcc -std=c11 -g -O1 $SAN -Wall -Wextra -Wno-unused-parameter -I "$C/qrcodegen" \
        -o /tmp/esp-pod-test_qrcodegen "$C/qrcodegen/test/test_qrcodegen.c" \
        "$C/qrcodegen/qrcodegen.c"; then
    /tmp/esp-pod-test_qrcodegen "$QRDIR" || FAIL=1
else
    echo "BUILD FAIL: test_qrcodegen"; FAIL=1
fi

echo "== 二维码位图 → 画布像素( app_ui/ui_qr_draw.c + cubecore/cube_qr.c ) =="
# 画出来的画布也存进 QRDIR, 下面的解码验证一起读回
if gcc -std=c11 -g -O1 $SAN -Wall -Wextra -Wno-unused-parameter -I "$C/app_ui/ui" \
        -I "$C/cubecore/include" -I "$C/qrcodegen" \
        -o /tmp/esp-pod-test_qr_draw "$C/app_ui/test/test_qr_draw.c" "$C/app_ui/ui/ui_qr_draw.c" \
        "$C/cubecore/cube_qr.c" "$C/qrcodegen/qrcodegen.c"; then
    /tmp/esp-pod-test_qr_draw "$QRDIR" || FAIL=1
else
    echo "BUILD FAIL: test_qr_draw"; FAIL=1
fi
# 结构检查通过后, 有解码器环境就做真正的解码验证(设 QR_DECODE_PY 指向带 OpenCV/zxing-cpp 的 python)
if [ -n "${QR_DECODE_PY:-}" ] && [ -x "$QR_DECODE_PY" ]; then
    "$QR_DECODE_PY" tools/qr_decode_check.py "$QRDIR" || FAIL=1
else
    echo "  SKIP 解码验证: 没设 QR_DECODE_PY(见 tools/qr_decode_check.py 头部; 结构检查已通过)"
fi

echo "== 分层依赖检查( DESIGN.md §4.1 ) =="
python3 tools/check_layers.py || FAIL=1

echo "== 内存预算 map 校验( docs/内存预算表; 需先构建 ) =="
python3 tools/mem_budget_check.py || FAIL=1

if [ "$FAIL" -eq 0 ]; then
    echo "host_tests: ALL PASS"
else
    echo "host_tests: FAILURES PRESENT"
fi
exit "$FAIL"
