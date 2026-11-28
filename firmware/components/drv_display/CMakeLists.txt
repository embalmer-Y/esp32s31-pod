# drv_display [L1 驱动]: CO5300 AMOLED 显示封装(QSPI, S31 Pod 内置屏; 板级常量在 boardcfg)
idf_component_register(
    SRCS "drv_display_qspi.c"
    INCLUDE_DIRS "include"
    PRIV_REQUIRES boardcfg esp_lcd espressif__esp_lcd_co5300 esp_driver_gpio esp_timer
)
