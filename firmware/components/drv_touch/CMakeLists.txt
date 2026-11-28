# drv_touch [L1 驱动]: CST820 in-cell 触摸(S31 Pod 内置屏)
# vendor 驱动 esp_lcd_touch_cst820.c 来自 kodediy/esp_lcd_touch_cst820 v1.0.1
# (Apache-2.0, 见同目录 license.txt); esp_lcd_touch 组件经 registry 拉取
idf_component_register(
    SRCS "drv_touch.c" "esp_lcd_touch_cst820.c"
    INCLUDE_DIRS "include"
    PRIV_REQUIRES boardcfg esp_lcd_touch esp_driver_i2c
)
