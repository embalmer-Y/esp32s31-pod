# app_net [L2 服务]: WiFi 管理(DESIGN.md §5.1; 组件内的分工见 app_net_internal.h)
#   app_net.c        STA 连接: 初始化、事件处理、断线重连、SNTP、状态查询
#   app_net_creds.c  WiFi 凭据的持久化(自己的 NVS 键, 经 app_kv)
#   app_net_ap.c     配网窗口要用的: 热点开关、试连、提交 / 放弃、扫描
# (2026-11-29 架构重构批次 E: 原来都在一个 580 行的 app_net.c 里)
idf_component_register(
    SRCS "app_net.c" "app_net_creds.c" "app_net_ap.c"
    INCLUDE_DIRS "include"
    PRIV_REQUIRES pod_events cubecore app_kv esp_wifi esp_netif esp_event esp_timer
)
