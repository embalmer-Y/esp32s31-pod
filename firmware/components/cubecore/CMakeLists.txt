# cubecore [L0 基础]: 公共基础设施(事件总线内核/环形缓冲/重采样/PCM 增益斜坡/PSRAM 懒分配/任务表/二维码打包/小工具; 无业务逻辑; 全层可用)
# 事件号与事件类型不在这里: 在 pod_events 组件(2026-11-29 架构重构批次 B)
idf_component_register(
    SRCS "cube_event_bus.c" "cube_ringbuf.c" "cube_resampler.c" "cube_pcm.c" "cube_qr.c" "cube_util.c"
    INCLUDE_DIRS "include"
    PRIV_REQUIRES esp_common qrcodegen
)
