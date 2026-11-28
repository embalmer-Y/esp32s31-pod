# app_ncm [L3 应用]: 网易云音乐客户端(请求封装 + 歌单 / 歌曲 / 取播放地址 + 二维码登录三接口)
#   ncm_weapi.c  weapi 请求加密(AES + RSA)
#   ncm_resp.c   响应解析(纯 C + cJSON, 宿主可测; test/ 有回归)
#   app_ncm.c    HTTP 请求封装与各接口; 登录三接口默认走"明文 api + 官方客户端请求样式"
#                (设备 id 存在 NVS 的 "esp-pod" 命名空间里, 所以依赖 nvs_flash);
#                M3 起有一个常驻的 ncm 任务(PSRAM 栈)管歌单缓存、应答取地址请求
# 同步阻塞 API(任务上下文调用, 不得在事件循环/LVGL/混音任务里调); cJSON 来自 espressif/cjson 组件
idf_component_register(
    SRCS "app_ncm.c" "ncm_weapi.c" "ncm_resp.c"
    INCLUDE_DIRS "include"
    REQUIRES cubecore
    PRIV_REQUIRES esp_http_client esp-tls mbedtls espressif__cjson esp_timer nvs_flash freertos lwip
)
