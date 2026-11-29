# main [L5 装配]: 只负责模块初始化顺序/失败域策略/启动流程/CLI/ui_port_esp 设备后端;
# 唯一可横跨全层(依赖规则见 DESIGN.md §4.1)
# keys.c = 按键的产品语义(全机只有这一处解释按键); 设置的保存在 L2 的 app_settings(2026-11-29 从这里搬走)
idf_component_register(
    SRCS "main.c" "flow.c" "cli.c" "ui_port_esp.c" "mem_budget.c" "sd_bench.c"
         "display_debug.c" "audio_test.c" "keys.c"
    INCLUDE_DIRS "."
    PRIV_REQUIRES
        cubecore boardcfg qrcodegen pod_events
        drv_display drv_audio drv_touch drv_board
        app_audio app_net app_prov_web app_ncm app_player app_session app_ui app_board app_storage credstore app_settings
        espressif__esp_lvgl_port
        nvs_flash esp_wifi esp_event esp_netif lwip esp_timer esp_driver_usb_serial_jtag
        esp_driver_gpio esp_http_client esp-tls
)
