# app_audio [L2 服务]: 音频引擎(混音器: 多音源拉取式混音 + 预填充抖动缓冲 + 音量曲线)
idf_component_register(
    SRCS "audio_mixer.c"
    INCLUDE_DIRS "include"
    PRIV_REQUIRES pod_events cubecore drv_audio esp_common freertos
)
