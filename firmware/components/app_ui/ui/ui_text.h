/*
 * ui_text.h —— 界面的文本小工具(纯 C, 不依赖 LVGL, 宿主可测)
 *
 * 2026-11-29 架构重构批次 G: 昵称截断原来在主页和登录页各写了一份(逻辑相同), 时长格式化在主页里;
 * 收到这里成为唯一的一份, 并带上宿主测试。
 */
#pragma once

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* 把 src 按字符边界截到最多 max_chars 个字(UTF-8, 一个汉字 / emoji 算一个), 还有没放下的就在末尾加省略号"…"(3 字节)。
 * out 至少放得下一个字符加省略号。遇到结尾不完整的多字节序列(被别人按字节截过)就停在那里, 不加省略号。
 * 缓冲放不下也算"还有没放下的"(同样加省略号)。src 为 NULL 按空串 */
void ui_text_cut(char *out, size_t cap, const char *src, int max_chars);

/* 时长 → "mm:ss"(不足一秒按一秒算: 一首 3 分 26 秒 5 的歌显示 03:27); 0 = 不知道, 写 "--:--" */
void ui_text_time(char *out, size_t cap, uint32_t ms);

#ifdef __cplusplus
}
#endif
