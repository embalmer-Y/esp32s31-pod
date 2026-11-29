# cubecore [L0 基础]: 公共基础设施(事件总线/环形缓冲/重采样/PCM 增益斜坡/PSRAM 懒分配/任务表/二维码打包; 无业务逻辑; 全层可用)
idf_component_register(
    SRCS "cube_event_bus.c" "cube_ringbuf.c" "cube_resampler.c" "cube_pcm.c" "cube_qr.c"
    INCLUDE_DIRS "include"
    PRIV_REQUIRES esp_common qrcodegen
)
