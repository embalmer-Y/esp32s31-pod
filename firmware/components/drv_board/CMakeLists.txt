# drv_board [L1 驱动]: 板级系统外设(I2C0 系统总线 + PMIC/RTC 寄存器驱动 + 独立按键)
# axp2101.c / pcf85063.c 为 S31 Pod 专用的自写寄存器驱动(出处见各文件头与 docs/vendor-licenses.md);
# rtc_time.c 为纯 C 日历编解码(宿主可测)。esp-pod 不搬 IMU(QMI8658)。
idf_component_register(
    SRCS "drv_board.c" "axp2101.c" "pcf85063.c" "rtc_time.c"
    INCLUDE_DIRS "include"
    REQUIRES esp_driver_i2c           # i2c_master.h 已入公开头(触摸共总线)
    PRIV_REQUIRES boardcfg esp_driver_gpio
)
