# drv_audio [L1 驱动]: 音频后端封装(S31 Pod: I2S1 发送 + CS43131 DAC, 耳机直出)
# cs43131.c 为自写的 DAC 寄存器驱动(出处见文件头与 docs/vendor-licenses.md)
idf_component_register(
    SRCS "drv_audio.c" "cs43131.c"
    INCLUDE_DIRS "include"
    PRIV_REQUIRES boardcfg esp_driver_i2s esp_driver_i2c esp_driver_gpio
)
