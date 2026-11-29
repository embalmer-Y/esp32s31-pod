# app_player [L3 业务]: 播放器(DESIGN.md §5.4)。一个任务(栈在 PSRAM)、一个状态机, 按谁管哪一段分文件
# (2026-11-29 架构重构批次 D; 内部约定见 player_internal.h):
#   app_player.c       任务、命令、主循环、一首歌的流程、对外接口
#   player_stream.c    网络这一边: 环形缓冲与每首歌一段、连 CDN、读数据、取地址、预取下一首
#   player_decode.c    解码这一边: 解 MP3 → 重采样 → 淡入淡出 → 推混音器; 还剩多久的估计
#   player_diag.c      诊断统计与排障开关
#   player_logic.c     纯判定(宿主可测; test/ 有回归)
# 任务不碰闪存(登录 cookie 由 app_ncm 的任务代取), 见 cubecore/cube_tasks.h
idf_component_register(
    SRCS "app_player.c" "player_stream.c" "player_decode.c" "player_diag.c" "player_logic.c"
    INCLUDE_DIRS "include"
    REQUIRES cubecore pod_events
    PRIV_REQUIRES app_ncm app_audio minimp3 esp_http_client esp-tls freertos esp_timer
)
