/*
 * player_decode.c —— 播放器的解码这一边(2026-11-29 架构重构批次 D 从 app_player.c 拆出;
 * 分工与共享的状态见 player_internal.h): 从环形缓冲取当前这一首的数据 → 一帧一帧解 MP3 →
 * 重采样到 48k → 淡入淡出 → 推混音器; 以及"还剩多久"的估计与结尾淡出的启停。全部只在播放器任务里跑。
 *
 * 喂数据给 minimp3 的规矩(2026-11-28 读源码 + 板上实测确认, 见 decode_some 里的说明): 帧头合法时, 要等
 * "整帧 + 下一帧帧头"都到齐再交给它。判定本身在 player_logic.c(player_frame_ready / player_seg_done),
 * 有宿主测试。
 */
#include "player_internal.h"

#include <inttypes.h>
#include <stdio.h>
#include <string.h>

#include "esp_log.h"
#include "esp_timer.h"

static const char *TAG = "player";

/* ==================== 解码 ==================== */

/* 解一帧 → 重采样 → 淡入淡出 → 推混音器。
 * *consumed = 这次吃掉的字节(帧前被当成垃圾跳过的也算, 文件位置才对得上); 0 = 数据不够, 什么都没动。
 * last: 这是这一首的最后一帧(结尾收一个短斜坡)。返回是否解出了声音 */
static bool decode_one(size_t *consumed, bool last)
{
    *consumed = 0;
    const uint8_t *start_p = s_st.pending;
    const int left_orig = (int)s_st.pending_len;
    uint64_t pos_before = s_st.dec_bytes;
    uint64_t frames_before = s_st.cum_frames;
    int reserv_before = MP3DebugReserv(s_st.dec);

    uint8_t *rp = (uint8_t *)start_p;           /* 垫片的接口不是 const 的(它只前移指针) */
    int left = left_orig;
    int64_t td0 = esp_timer_get_time();
    int rc = MP3Decode(s_st.dec, &rp, &left, s_st.pcm, 0);
    player_diag_note_decode(td0);
    size_t used = (size_t)(rp - start_p);
    if (used == 0) return false;                 /* 数据不够(或连帧头都还没看全): 等更多数据 */
    *consumed = used;
    s_st.dec_bytes = pos_before + used;

    if (rc != ERR_MP3_NONE) {
        /* 整段被跳过(帧前的垃圾), 或者这一帧解不出来(比特池对不上等): 记一笔诊断 */
        player_diag_note_bad(pos_before, start_p, left_orig, used, rc, reserv_before);
        return false;
    }

    MP3FrameInfo fi;
    MP3GetLastFrameInfo(s_st.dec, &fi);
    int ch = (fi.nChans == 1 || fi.nChans == 2) ? fi.nChans : 2;
    if (fi.outputSamps <= 0 || fi.samprate <= 0) return false;
    size_t in_frames = (size_t)fi.outputSamps / (size_t)ch;

    if (s_st.rs_rate != fi.samprate || s_st.rs_mono != (ch == 1)) {
        cube_resampler_init(&s_st.rs, (float)fi.samprate, (float)PL_RATE);
        s_st.rs_rate = fi.samprate;
        s_st.rs_mono = (ch == 1);
        s_st.rate_hz = fi.samprate;
        if (s_st.cum_frames == 0) {
            ESP_LOGI(TAG, "stream: %d Hz %d ch, %d kbps%s", fi.samprate, ch, fi.bitrateKbps,
                     fi.samprate == PL_RATE ? "" : " (linear-interp resampled)");
        }
    }
    size_t n = s_st.rs_mono
                   ? cube_resampler_process_mono_to_stereo(&s_st.rs, s_st.pcm, in_frames, s_st.rs_out,
                                                           PL_RS_OUT_FRAMES)
                   : cube_resampler_process_stereo(&s_st.rs, s_st.pcm, in_frames, s_st.rs_out,
                                                   PL_RS_OUT_FRAMES);
    if (n == 0) return false;
    if (n > PL_RS_OUT_FRAMES) n = PL_RS_OUT_FRAMES;

    if (s_st.first_frame == PLAYER_NO_POS) s_st.first_frame = pos_before;

    /* 增益 = 淡入 × 淡出(player_fade_gains), 位置是这一帧在歌里的序号 —— 不按写入的时刻: 一圈循环里可能
     * 一口气解几十帧, 它们播出的时候各不相同。在这一帧之内是一条斜坡(前后两帧首尾相接, 没有台阶) */
    int32_t g0, g1;
    player_fade_gains(&s_fade, frames_before, n, &g0, &g1);
    cube_pcm_ramp_gain(s_st.rs_out, n, g0, g1);
    if (last && n > 0) {
        size_t tail = (n < PL_FADE_TAIL_FRAMES) ? n : (size_t)PL_FADE_TAIL_FRAMES;
        cube_pcm_ramp_gain(s_st.rs_out + (n - tail) * 2, tail, g1, 0);   /* 最后一帧: 收一个短尾巴 */
    }

    player_anchors_push(&s_st.an, frames_before, pos_before);
    set_cum_frames(frames_before + n);
    int64_t tr0 = esp_timer_get_time();
    size_t bytes = n * 2 * sizeof(int16_t);
    size_t got = audio_mixer_source_write(s_src, s_st.rs_out, bytes, 0);
    player_diag_note_rs(tr0);
    if (got != bytes) {
        ESP_LOGW(TAG, "pcm: mixer had no room (%u of %u bytes dropped)", (unsigned)(bytes - got),
                 (unsigned)bytes);
    }
    if (!s_st.playing_sent) {
        /* 第一块 PCM 进了混音器: 告诉外界"播放中"(混音器还要攒够预填充才真的出声) */
        s_st.playing_sent = true;
        if (s_snap.state == CUBE_PLAYER_LOADING) publish(CUBE_PLAYER_PLAYING, CUBE_PLAYER_TOAST_NONE);
    }
    return true;
}


/* 把环形缓冲里属于当前这一首的数据尽量解码, 直到混音器快满。返回是否解出了东西。
 * *seg_done: 这一首的数据到这儿都解完了(网络收完, 环里和 pending 里都不剩) */
bool decode_some(bool *seg_done)
{
    bool any = false;
    *seg_done = false;
    bool eof = s_cur.eof;                       /* 这一首网络收完了: 之后解完这些就没有了 */
    if (s_st.prebuf) {
        /* 起播前先攒一会儿: 网络快时 2 秒的音频 0.3 秒就到了, 几乎不拖慢起播; 网络慢时最多等 2 秒
         * (从收到第一个字节起算 —— 在那之前 t_first_byte 是 0, 不能拿来算"等了多久") */
        if (!eof && s_st.t_first_byte == 0) return false;
        size_t have = s_st.pending_len + cur_in_ring();
        int64_t waited_ms = (now_us() - s_st.t_first_byte) / 1000;
        if (!eof && have < PL_PREBUF_BYTES && waited_ms < PL_PREBUF_WAIT_MS) return false;
        s_st.prebuf = false;
    }
    for (;;) {
        size_t free = pcm_free();
        if (free < PL_FRAME_MAX_FRAMES * 4) break;
        if (!eof && free < PL_FRAME_MAX_FRAMES * 4 + 1024) break;
        /* pending 里的数据先补足 —— 只拿当前这一首的, 不越过段尾(段尾后面是预取的下一首) */
        if (s_st.pending_len < PL_PENDING_BYTES) {
            size_t can = cur_in_ring();
            if (can > PL_PENDING_BYTES - s_st.pending_len) can = PL_PENDING_BYTES - s_st.pending_len;
            if (can > 0) {
                size_t got = cube_ringbuf_read(s_st.ring, s_st.pending + s_st.pending_len, can);
                s_st.pending_len += got;
                s_st.rd_abs += got;
            }
        }
        if (s_st.pending_len < 4) break;

        /* minimp3 的脾气(它的 mp3dec_decode_frame, 2026-11-28 读源码 + 板上实测确认): 交进去的这一帧
         * 后面必须跟着下一帧的帧头(4 个字节), 否则它认为失步, 把整个解码器状态清零重同步 —— 比特池、
         * 滤波器组的重叠历史全丢: 那一帧从静音淡入, 后面靠比特池的帧整帧丢掉。网络一块一块地来, 缓冲
         * 见底时最后那半帧正好会触发它(实测每 16384 字节的读取边界一次, 听感是持续的杂音)。
         * 所以帧头合法时, 要等"整帧 + 下一帧帧头"都到齐再交给它。 */
        int left = (int)s_st.pending_len;
        int flen = player_mp3_frame_length(s_st.pending);
        bool last = false;
        player_frame_ready_t fr = player_frame_ready(flen, left, eof);
        if (fr == PLFR_WAIT) break;            /* 还没到齐: 等 */
        if (fr == PLFR_LAST) {
            /* 这一首到此为止: 把这一帧自己的帧头接在后面凑数, 让解码器照常走快路径 */
            if (left + 4 <= (int)PL_PENDING_BYTES) {
                memcpy(s_st.pending + left, s_st.pending, 4);
                s_st.pending_len = (size_t)left + 4;
            }
            last = true;
        }
        /* 帧头不合法(flen == 0, 比如 ID3 标签): 也交给它, 由它自己找下一帧(它找得准)。
         * 不在这里自己扫同步字: 宽松的同步字判断会把数据里一串 0xFF 当成帧头, 把前面的数据整段丢掉 */
        size_t consumed = 0;
        if (decode_one(&consumed, last)) any = true;
        if (consumed == 0) {
            if (s_st.pending_len >= PL_PENDING_BYTES) {
                /* 缓冲满了还是认不出一帧: 扔掉前半截, 别卡死 */
                ESP_LOGW(TAG, "decode: no frame in %u bytes, discarding half", (unsigned)s_st.pending_len);
                s_st.pending_len -= PL_PENDING_BYTES / 2;
                memmove(s_st.pending, s_st.pending + PL_PENDING_BYTES / 2, s_st.pending_len);
                continue;
            }
            break;                                       /* 等更多数据 */
        }
        s_st.pending_len -= consumed;
        memmove(s_st.pending, s_st.pending + consumed, s_st.pending_len);
    }
    /* 都解完了, 或者尾巴上只剩半帧 / 垃圾(这一轮什么都没解出来, 再等也等不来东西) */
    *seg_done = player_seg_done(s_cur.eof, cur_in_ring(), s_st.pending_len, any, pcm_free(),
                                PL_FRAME_MAX_FRAMES * 4);
    return any;
}


/* 估计当前歌还剩多久; 该淡出就开始(解码位置进了最后 PL_FADE_MS: 这时写下去的帧播出时正好听感上还剩
 * PL_FADE_MS —— 前提是混音器里压着满满的 3 秒; 水位低的话淡出会晚一点开始、短一点, 不会提前)。
 * s_st.rem_dec_ms 永远是真实的估计; "假装算不出"的调试开关只拦住下面的决定 */
void progress_update(void)
{
    player_progress_t p = {
        .file_size = s_cur.url.size,
        .first_frame = s_st.first_frame,
        .dec_bytes = s_st.dec_bytes,
        .out_frames = s_st.cum_frames,
        .duration_ms = s_cur.duration_ms,
    };
    s_st.rem_dec_ms = player_remaining_ms(&p, (uint32_t)PL_RATE);
    s_st.song_end_frame = player_song_end_frame(s_st.cum_frames, s_st.rem_dec_ms, (uint32_t)PL_RATE);
    if (s_debug_nopredict) {
        /* 不预取的模式: 没有淡出可录, 还剩 PL_REC_LEAD_MS 时录 10 秒, 拿来当"没淡出"的参考 */
        player_diag_auto_rec(true, s_st.rem_dec_ms);
        return;
    }
    if (!player_in_lead_window(s_st.rem_dec_ms, PL_FADE_MS)) return;
    /* 斜坡铺在估计出来的结尾前 PL_FADEOUT_FRAMES 帧上, 每一圈按最新的估计挪; 数据没收完时下限 2%,
     * 收完了(结尾确定了)才降到 0 */
    bool first = !s_fade.out_on && s_st.song_end_frame >= PL_FADEOUT_FRAMES;
    player_fade_out(&s_fade, s_st.song_end_frame, PL_FADEOUT_FRAMES, s_cur.eof ? 0 : PL_FADE_FLOOR_Q15);
    if (!first) return;
    ESP_LOGI(TAG, "fade: 开始淡出(估计还剩 %" PRId64 " ms, %d ms 降到 0)", s_st.rem_dec_ms, PL_FADE_MS);
    player_diag_auto_rec(false, s_st.rem_dec_ms);
}
