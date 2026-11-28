/*
 * cube_qr.c —— 文本 → 二维码 → 模块位图(契约见 include/cube_qr.h)
 *
 * qrcodegen 是 vendored 的第三方库(MIT, components/qrcodegen); 这里只在它外面薄薄包一层。
 * 编码用的两个临时缓冲在栈上(各约 80 字节)。
 */
#include "cube_qr.h"

#include <string.h>
#include "qrcodegen.h"

bool cube_qr_encode(const char *text, uint8_t *bits, size_t cap, uint8_t *out_size)
{
    if (out_size != NULL) *out_size = 0;
    if (bits == NULL || cap == 0 || text == NULL) return false;
    memset(bits, 0, cap);

    uint8_t qr[qrcodegen_BUFFER_LEN_FOR_VERSION(10)];
    uint8_t tmp[qrcodegen_BUFFER_LEN_FOR_VERSION(10)];
    if (!qrcodegen_encodeText(text, tmp, qr, qrcodegen_Ecc_MEDIUM, 1, 10,
                              qrcodegen_Mask_AUTO, true)) {
        return false;
    }
    int n = qrcodegen_getSize(qr);
    if (n <= 0 || (size_t)(n * n + 7) / 8 > cap) return false;
    for (int y = 0; y < n; y++) {
        for (int x = 0; x < n; x++) {
            if (qrcodegen_getModule(qr, x, y)) {
                int i = y * n + x;
                bits[i >> 3] |= (uint8_t)(0x80u >> (i & 7));
            }
        }
    }
    *out_size = (uint8_t)n;
    return true;
}
