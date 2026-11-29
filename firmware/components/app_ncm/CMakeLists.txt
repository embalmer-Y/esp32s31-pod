# app_ncm [L3 业务]: 网易云音乐客户端(登录接口 + 歌单 / 歌曲 / 取播放地址 + 歌单缓存与 ncm 任务)
#   ncm_http.c       HTTP 传输(两个域名里选、明文 / weapi 两种发法、官方客户端请求样式、收 Set-Cookie)
#   ncm_login_api.c  登录三接口(公开接口在 include/app_ncm.h)
#   ncm_lib_api.c    歌单的五个接口(组件私有)
#   ncm_library.c    歌单缓存 + ncm 任务 + 应答取地址(公开接口在 include/ncm_library.h)
#   ncm_probe.c      控制台的探测命令(纯调试)
#   ncm_resp.c       响应解析与请求侧的小规则(纯 C + cJSON, 宿主可测; test/ 有回归)
#   ncm_weapi.c      weapi 请求加密(AES + RSA)
# (2026-11-29 架构重构批次 C: 原来这些都在一个 1630 行的 app_ncm.c 里)
# 同步阻塞 API(任务上下文调用, 不得在事件循环/LVGL/混音任务里调); cJSON 来自 espressif/cjson 组件
idf_component_register(
    SRCS "ncm_http.c" "ncm_login_api.c" "ncm_lib_api.c" "ncm_library.c" "ncm_probe.c" "ncm_weapi.c" "ncm_resp.c"
    INCLUDE_DIRS "include"
    REQUIRES cubecore pod_events
    PRIV_REQUIRES app_kv esp_http_client esp-tls mbedtls espressif__cjson esp_timer freertos lwip
)
