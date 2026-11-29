/*
 * session_store.h —— 登录 cookie 的存取(组件私有; 2026-11-29 架构重构批次 E 从 app_session.c 拆出)
 *
 * 只在登录态任务里调: 这里读写 NVS(经 credstore 的加密容器), 要求内部 RAM 的栈。
 * 拆出来是为了让 app_session.c 只剩"状态机的执行", 存储的细节(信任区、容器、版本冲突时重写)集中在一处。
 * 接口是原来的四个静态函数换了名字, 函数体没变。
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/* 初始化(在登录态任务里调一次): 信任区 + 凭据容器。失败只打日志, 之后所有的存取都报"不行" */
void session_store_init(void);

/* 存储里那条登录态的版本号: 0 = 没有(或解不开); 跟着 load / save / delete 更新 */
int session_store_version(void);

bool session_store_ready(void);

/* 读出 cookie 到 out。0 = 读到; 1 = 没有(或已经解不开); -1 = 读取出错 */
int session_store_cookie_load(char *out, size_t cap);

bool session_store_cookie_save(const char *cookie);
bool session_store_cookie_delete(void);

#ifdef __cplusplus
}
#endif
