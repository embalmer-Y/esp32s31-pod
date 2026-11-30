/*
 * app_player.h —— 播放器(L3 云服务协议层; DESIGN.md §5.4)
 *
 * 能力: 从"我喜欢的音乐"的第 N 首开始, 按列表循环播放; 取地址 / 连 CDN / 解 MP3 / 重采样到 48k /
 * 推混音器都在播放器任务里做(栈在 PSRAM, 见 cubecore/cube_tasks.h)。
 *   - 播不了的歌(取不到地址 / 不是 MP3)如实跳过, 那一行在歌单里置灰; 连着跳太多首就停;
 *   - 暂停后再续播、读流断了之后, 都按文件字节位置接着来;
 *   - 当前歌还剩 5 秒时预取下一首(取地址 + 下载进同一个 8MB 环形缓冲), 放完直接接上, 同时淡出;
 *     每首歌出声时淡入(2026-11-29, 用户定);
 *   - 状态变化经事件总线 CUBE_EVT_PLAYER 发出(含给界面的 toast)。
 *
 * 控制接口可以在任何任务里调(只往命令队列里丢一条, 立刻返回)。判定逻辑在 player_logic.c(纯 C,
 * 宿主可测)。
 */
#pragma once

#include <stdbool.h>
#include <stdint.h>
#include <esp_err.h>
#include "ncm_library.h"           /* ncm_source_t: 在哪个歌单源里播 */

#include "pod_events.h"      /* 事件号与事件类型(词汇表); 总线 API 见 cube_event_bus.h */

#ifdef __cplusplus
extern "C" {
#endif

/* 创建播放器任务和它的混音器音源(要在 audio_mixer_start 之后调) */
esp_err_t app_player_start(void);

/* 从"我喜欢的音乐"的第 index 首开始播(正在播就切过去)。歌单没载入好 / 序号越界返回错误 */
esp_err_t app_player_play(int32_t index);
/* 从某个歌单源(ncm_source_t)的第 index 首开始播; 之后的上一首 / 下一首都在这个源里走(2026-11-30) */
esp_err_t app_player_play_ex(ncm_source_t src, int32_t index);
/* 播放中 → 暂停; 暂停中 → 续播; 其他状态不做任何事 */
void app_player_toggle(void);
void app_player_next(void);        /* 下一首(列表循环); 没在播不做任何事 */
void app_player_prev(void);        /* 上一首: 这首播了超过 3 秒回到开头, 否则列表里的上一首 */
void app_player_stop(void);        /* 停止 */

cube_player_state_t app_player_state(void);
ncm_source_t app_player_source(void);   /* 当前这首在哪个歌单源里 */
int32_t app_player_index(void);    /* 当前这首的序号(在 app_player_source() 那个源里); 没在播 = -1 */
uint32_t app_player_position_ms(void);   /* 当前这首播到第几毫秒(暂停时也准; 没在播 = 0) */
uint32_t app_player_duration_ms(void);   /* 当前这首多长(来自歌曲详情; 没在播 / 不知道 = 0) */
unsigned app_player_stack_high_water(void);   /* 播放器任务的栈高水位(没动过 = 0xFFFFFFFF) */

/* 诊断(2026-11-28 用户听出"杂音"后加的): 数字音频流这一段有没有毛病 */
typedef struct {
    uint32_t underruns;         /* 开机以来, 出声期间混音器断粮的累计次数(一次 = 一声卡顿) */
    uint32_t bad_frames;        /* 这一首先, 解码时认不出、被整帧跳过的帧数(一帧 24~26 毫秒的空缺) */
    uint8_t  bad_pos_n;         /* bad_pos 里记了几处 */
    uint64_t bad_pos[8];        /* 前 8 处在文件里的字节位置: 都在开头 / 结尾(标签数据)无妨, 散在中间就是毛病 */
    uint32_t rx_bytes;          /* 这一首先从网络收了多少字节 */
    uint64_t dec_bytes;         /* 解码器现在在文件的第几个字节 */
    int32_t  rate_hz;           /* 码流的采样率(0 = 还没解出来) */
    uint32_t mixer_ms;          /* 混音器里这首歌还压着多少毫秒的 PCM(满 = 3000) */
    uint32_t ring_bytes;        /* 网络环形缓冲里一共有多少字节没解(当前歌的 + 预取的下一首的) */
    uint32_t ring_cur_bytes;    /* 其中属于当前歌的 */
    uint32_t reads, read_min, read_max;   /* 这一首先做了几次网络读取, 一次读多少 */
    bool     resampled;         /* 是否做了重采样(44.1k → 48k 用的是线性插值) */
    /* 预取与淡出(2026-11-29) */
    int32_t  rem_ms;            /* 估计当前歌的解码位置离结尾还剩多久(-1 = 算不出来) */
    int32_t  fade_q15;          /* 结尾淡出现在的增益(32767 = 没在淡) */
    uint64_t file_size;         /* 取地址响应里这一首的文件大小(0 = 服务器没给) */
    uint8_t  pf_state;          /* 预取下一首到哪一步: 0 没有 / 1 取地址 / 2 地址到手 / 3 下载中 / 4 收完 */
    int32_t  pf_index;          /* 预取盯的是第几首(-1 = 没有) */
    uint32_t pf_rx;             /* 预取的那首已经收了多少字节 */
} app_player_diag_t;
void app_player_diag(app_player_diag_t *out);
/* 预取状态的中文短词(没有 / 取地址 / 地址到手 / 下载中 / 收完): 给控制台显示用 —— 文案只在播放器组件里有这一份
 * (2026-11-29 之前控制台自己另抄过一张一样的表) */
const char *app_player_pf_word(unsigned st);

/* 排障: 一首歌开头收到的压缩数据留一份(APP_PLAYER_GRAB_BYTES 字节, PSRAM), 传回电脑上用同一份解码器
 * 代码复现问题用。2026-11-28 排查"杂音"时加的。2026-11-29 起要先 `play grab on`: 打开之后每一首开始下载时
 * 留一份(之前是第一次播放就常驻这 96KB, 每首都留) */
#define APP_PLAYER_GRAB_BYTES   (96 * 1024)
/* 排障: 前 N 次"认不出的帧"的现场, 一行一条文字(给控制台) */
#define APP_PLAYER_BAD_EVT_MAX   12
typedef struct {
    uint64_t pos; uint32_t file_pos; int32_t rc; uint32_t consumed; int32_t frame_bytes;
    int32_t reserv_before; int32_t reserv_after; uint32_t pending_len; uint32_t ring_used;
    uint8_t hdr[4]; uint8_t next[4];
} app_player_bad_evt_t;
int app_player_bad_events(app_player_bad_evt_t *out, int max);
const uint8_t *app_player_grab_data(void);      /* NULL = 没打开 / 还没有 / 内存不够 */
size_t app_player_grab_len(void);

/* 控制台排障: 让播放器走某条不常走的路(结果看日志) */
enum {
    APP_PLAYER_DEBUG_DROP = 1,       /* 下一圈循环假装读流断了, 走一遍"续播"的路 */
    APP_PLAYER_DEBUG_NO_PREDICT = 2, /* arg ≠ 0: 假装算不出还剩多久(没有预取、没有长淡出的那条路) */
    APP_PLAYER_DEBUG_FADE_REC = 3,   /* arg ≠ 0: 每次淡出开始时自动录 10 秒混音器的输出(用 `rec get` 取) */
    APP_PLAYER_DEBUG_GRAB = 4,       /* arg ≠ 0: 打开排障抓取(之后每一首开始下载时留下开头的 96KB; 用 pgrab 取) */
};
void app_player_debug(int cmd, int32_t arg);

#ifdef __cplusplus
}
#endif
