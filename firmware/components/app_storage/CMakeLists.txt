# app_storage [L2 服务]: SD 卡存储服务(TF 卡槽 SDMMC 4-bit + FATFS; 开机即挂载, 无卡降级)
idf_component_register(
    SRCS "app_storage.c"
    INCLUDE_DIRS "include"
    PRIV_REQUIRES pod_events cubecore boardcfg sdmmc fatfs vfs esp_driver_gpio
)
