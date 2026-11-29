# app_prov_web [L2 服务]: SoftAP 网页配网(DESIGN.md §5.1)
#   prov_logic.c  窗口状态机、提交校验、文案、热点名净化、加密方式分类(纯 C, 宿主可测; test/ 有回归)
#   prov_web.c    窗口生命周期: 开热点、起网页服务、计时、发配网状态事件、关窗
#   prov_http.c   内置网页服务的四个地址(2026-11-29 架构重构批次 E 从 prov_web.c 拆出)
#   prov_page.c   手机上那个网页(内嵌的 HTML/CSS/JS)
idf_component_register(
    SRCS "prov_web.c" "prov_logic.c" "prov_page.c" "prov_http.c"
    INCLUDE_DIRS "include"
    PRIV_REQUIRES pod_events app_net cubecore esp_http_server esp_wifi esp_event esp_netif esp_hw_support
                   esp_timer lwip espressif__cjson freertos
)
