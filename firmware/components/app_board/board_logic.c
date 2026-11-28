/*
 * board_logic.c —— 板级服务纯逻辑实现(规则说明见 board_logic.h)
 */
#include "board_logic.h"

#include <string.h>

static uint16_t sat_add(uint16_t v, uint16_t d)
{
    return (v > 0xFFFFu - d) ? 0xFFFFu : (uint16_t)(v + d);
}

/* ==================== 按键 ==================== */
void board_key_init(board_key_t *k, uint16_t long_ms, bool raw_down0)
{
    memset(k, 0, sizeof(*k));
    k->long_ms = long_ms;
    k->raw_down = raw_down0 ? 1 : 0;
    k->stable_down = k->raw_down;
}

board_key_evt_t board_key_feed(board_key_t *k, bool raw_down, uint16_t dt_ms)
{
    uint8_t rd = raw_down ? 1 : 0;
    if (rd != k->raw_down) {
        k->raw_down = rd;                 /* 电平翻转: 重新计时 */
        k->raw_ms = 0;
    } else {
        k->raw_ms = sat_add(k->raw_ms, dt_ms);
    }

    /* 长按: 稳定按住期间计时, 到阈值发一次 */
    if (k->stable_down && !k->long_fired) {
        k->held_ms = sat_add(k->held_ms, dt_ms);
        if (k->held_ms >= k->long_ms) {
            k->long_fired = 1;
            return BOARD_KEY_EVT_LONG;
        }
    }

    /* 消抖: 新电平已稳定足够久才切换稳定态 */
    if (k->raw_down != k->stable_down && k->raw_ms >= BOARD_KEY_DEBOUNCE_MS) {
        k->stable_down = k->raw_down;
        if (k->stable_down) {
            k->held_ms = 0;
            k->long_fired = 0;
            return BOARD_KEY_EVT_DOWN;
        }
        return k->long_fired ? BOARD_KEY_EVT_UP : BOARD_KEY_EVT_CLICK;
    }
    return BOARD_KEY_EVT_NONE;
}
