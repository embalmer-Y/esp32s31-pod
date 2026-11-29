# app_session [L3 业务]: 网易云登录态(二维码登录的判定与执行、登录 cookie 经 credstore 落盘)
#   session_logic.c   判定逻辑(纯 C, 宿主可测; test/ 有回归)
#   app_session.c     登录态任务、事件 CUBE_EVT_LOGIN、登录二维码生成、对外接口
#   session_store.c   登录 cookie 的存取(credstore 加密容器; 2026-11-29 架构重构批次 E 从 app_session.c 拆出)
# 任务栈在内部 RAM(要写 NVS), 见 cubecore/cube_tasks.h
idf_component_register(
    SRCS "app_session.c" "session_logic.c" "session_store.c"
    INCLUDE_DIRS "include"
    PRIV_REQUIRES pod_events cubecore credstore app_ncm app_net esp_netif freertos esp_timer heap
)
