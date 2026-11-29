/*
 * cubecore.h —— esp-pod 公共基础设施总头文件
 *
 * 设计原则(DESIGN.md §4.1):
 *   1. 本层不含任何业务逻辑, 只提供跨模块复用的基础能力;
 *   2. 跨模块通信一律走事件总线(cube_event_bus), 下层不认识上层。
 * (搬自 esp-cube; 去掉 FFT —— esp-pod 不做频谱可视化; 加入二维码打包 cube_qr、PCM 增益斜坡 cube_pcm、
 *  限频日志 cube_log、小工具 cube_util。2026-11-29: 事件号与事件类型搬到 pod_events 组件, 本层回到不含业务。)
 */
#pragma once

#include "cube_event_bus.h"
#include "cube_log.h"
#include "cube_pcm.h"
#include "cube_psram.h"
#include "cube_qr.h"
#include "cube_resampler.h"
#include "cube_ringbuf.h"
#include "cube_tasks.h"
#include "cube_util.h"
