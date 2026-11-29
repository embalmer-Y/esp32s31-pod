/*
 * cube_util.h —— 小工具(纯 C, 宿主可测): 安全清零、夹取、UTF-8 的三个基本操作
 *
 * 这些事原来散在各处各写一份(wipe 4 个名字、清零循环 4 处、UTF-8 截断 5 处、夹取 9 处 ……
 * 见 docs/开发台账.md 批次"架构重构"§2), 2026-11-29 收到这里。
 *
 * 注意(DESIGN.md §4.1): app_ui 不依赖 cubecore —— 界面层自己的文本工具在 app_ui 里。
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* 清零敏感内存(密码、cookie)。经 volatile 逐字节写, 防止被编译器当成死代码删掉 */
void cube_wipe(void *p, size_t n);

/* 夹到 [lo, hi] */
static inline int cube_clamp(int v, int lo, int hi)
{
    return v < lo ? lo : v > hi ? hi : v;
}

/* 从 p 起是不是一段合法且完整的 UTF-8 序列: 返回字节数(1 ~ 4);
 * 非法(续字节打头、0xF8 以上、过长编码、代理区、超出 0x10FFFF)或不完整(left 不够)返回 0 */
int cube_utf8_seq_len(const char *p, size_t left);

/* 拷贝字符串到 dst(容量 cap, 含结尾的 0)。放不下时按字符边界截断, 不会把一个多字节字符切成两半。
 * src 可空。返回写入的字节数(不含结尾的 0)。cap 为 0 时什么都不写 */
size_t cube_utf8_copy(char *dst, size_t cap, const char *src);

#ifdef __cplusplus
}
#endif
