/*
 * ncm_probe.h —— 控制台的探测命令(组件私有; 说明见 ncm_probe.c)
 */
#pragma once

#include <stddef.h>
#include <stdint.h>

#include "ncm_library.h"        /* ncm_deps_t */

#ifdef __cplusplus
extern "C" {
#endif

/* step: 0 全部 / 1 歌单列表 / 2 歌单详情(两种 n) / 3 歌曲详情 / 4 取址 / 5 喜欢列表 / 6 两种拿法的顺序对比。
 * first_ids / n_first: 库里前几首的 id(步骤 3、4 用; 调用方是歌单的主人)。在 ncm 任务里调 */
void ncm_probe_run(int step, const ncm_deps_t *deps, const uint64_t *first_ids, size_t n_first);

#ifdef __cplusplus
}
#endif
