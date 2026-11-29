# app_settings [L2 服务]: 音量 / 亮度的保存(延迟落盘在 esp_timer 任务上做); NVS 读写走 app_kv
idf_component_register(
    SRCS "app_settings.c"
    INCLUDE_DIRS "include"
    PRIV_REQUIRES app_kv cubecore esp_timer freertos
)
