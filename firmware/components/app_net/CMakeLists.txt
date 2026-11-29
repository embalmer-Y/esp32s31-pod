# app_net [L2 服务]: WiFi STA 管理(连接/指数退避重连/状态事件) + SNTP 校时
idf_component_register(
    SRCS "app_net.c"
    INCLUDE_DIRS "include"
    PRIV_REQUIRES pod_events cubecore esp_wifi esp_netif esp_event app_kv esp_timer
)
