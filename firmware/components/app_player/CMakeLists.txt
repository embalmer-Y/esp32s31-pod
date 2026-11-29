# app_player [L3 应用]: 播放器(DESIGN.md §5.4)
#   player_logic.c  判定逻辑(纯 C, 宿主可测; test/ 有回归)
#   app_player.c    播放器任务(栈在 PSRAM): 取地址 → 连 CDN → 解 MP3 → 重采样 → 推混音器
# 任务不碰闪存(登录 cookie 由 app_ncm 的任务代取), 见 cubecore/cube_tasks.h
idf_component_register(
    SRCS "app_player.c" "player_logic.c"
    INCLUDE_DIRS "include"
    REQUIRES cubecore pod_events
    PRIV_REQUIRES app_ncm app_audio minimp3 esp_http_client esp-tls freertos esp_timer
)
