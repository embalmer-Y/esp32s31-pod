# app_session [L3 应用]: 网易云登录态(二维码登录的判定与执行、登录 cookie 经 credstore 落盘)
#   session_logic.c  判定逻辑(纯 C, 宿主可测; test/ 有回归)
#   app_session.c    登录态任务、事件 CUBE_EVT_LOGIN、credstore 访问、登录二维码生成
# 任务栈在内部 RAM(要写 NVS), 见 cubecore/cube_tasks.h
idf_component_register(
    SRCS "app_session.c" "session_logic.c"
    INCLUDE_DIRS "include"
    PRIV_REQUIRES pod_events cubecore credstore app_ncm app_net esp_netif freertos esp_timer heap
)
