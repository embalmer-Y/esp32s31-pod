# app_prov_web [L2 服务]: 网页配网(热点上的 HTTP 服务 + 窗口生命周期; 判定逻辑 prov_logic.c 纯 C 可宿主测试)
# 只依赖同层的 app_net(热点开关/试连/扫描)与 cubecore 事件总线
idf_component_register(
    SRCS "prov_web.c" "prov_logic.c" "prov_page.c"
    INCLUDE_DIRS "include"
    PRIV_REQUIRES pod_events app_net cubecore esp_http_server esp_wifi esp_event esp_netif esp_hw_support
                   esp_timer lwip espressif__cjson freertos
)
