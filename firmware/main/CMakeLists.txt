# main [L5 装配]: 只负责模块初始化顺序/失败域策略; 唯一可横跨全层(依赖规则见 DESIGN.md §4.1)。
#   main.c                      初始化顺序与失败域
#   shell.c                     应用控制器: 显示哪一页、按键语义(全机只有这一处解释按键)
#   ui_port_model/ctl/display/touch.c   ui_model.h 的设备后端(内部约定 ui_port_internal.h)
#   cli.c + cli_board/net/service/capture.c + cli_xfer.c   控制台: 内核与命令表(内部约定 cli_internal.h)
#   mem_budget.c  sd_bench.c  display_debug.c  audio_test.c   排障工具
# 设置的保存在 L2 的 app_settings(2026-11-29 从这里搬走)
idf_component_register(
    SRCS "main.c" "shell.c"
         "ui_port_model.c" "ui_port_ctl.c" "ui_port_display.c" "ui_port_touch.c"
         "cli.c" "cli_xfer.c" "cli_board.c" "cli_net.c" "cli_service.c" "cli_capture.c"
         "mem_budget.c" "sd_bench.c" "display_debug.c" "audio_test.c"
    INCLUDE_DIRS "."
    PRIV_REQUIRES
        cubecore boardcfg qrcodegen pod_events
        drv_display drv_audio drv_touch drv_board
        app_audio app_net app_prov_web app_ncm app_player app_session app_ui app_board app_storage credstore app_settings
        espressif__esp_lvgl_port
        nvs_flash esp_wifi esp_event esp_netif lwip esp_timer esp_driver_usb_serial_jtag
        esp_driver_gpio esp_http_client esp-tls
)
