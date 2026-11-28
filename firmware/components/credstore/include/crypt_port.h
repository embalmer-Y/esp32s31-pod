/*
 * crypt_port.h —— EPSCV2 密码学端口声明(mbedtls/PSA 实现; 目标构建)
 *
 * 宿主测试用同名的非密码学桩替换它(只验流程与失败语义)。
 */
#pragma once

#include "store_crypt.h"

#ifdef __cplusplus
extern "C" {
#endif

/* PSA Crypto 端口(GCM-256 加解密 / HKDF-SHA256 / esp_random); 返回静态存储期的单例 */
const sc_port_t *crypt_port_psa(void);

#ifdef __cplusplus
}
#endif
