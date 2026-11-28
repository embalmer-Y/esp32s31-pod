# app_board [L2 服务]: 板级服务监测(按键/电源) + RTC 时间桥(S31 Pod 专用)
# board_logic.c 为纯 C 判定逻辑(无 IDF 依赖, 宿主可测); 公开头带 cube_event_bus.h
# 故 cubecore 为公开依赖
idf_component_register(
    SRCS "app_board.c" "board_logic.c"
    INCLUDE_DIRS "include"
    REQUIRES cubecore
    PRIV_REQUIRES boardcfg drv_board esp_driver_gpio
)
