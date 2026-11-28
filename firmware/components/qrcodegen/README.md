# qrcodegen —— QR Code generator（vendored 第三方库）

- **来源**：Project Nayuki, *QR Code generator library*（C 版）
  https://github.com/nayuki/QR-Code-generator ，`c/qrcodegen.c` + `c/qrcodegen.h`
- **版本**：上游提交 `9a217d443937f60cc56c1458c39a211d7f2d3af5`（2026-11-03）
- **许可**：MIT（Copyright (c) Project Nayuki）—— 全文见同目录 `LICENSE`；两个源文件头部的许可声明原样保留
- **改动**：无。`qrcodegen.c` / `qrcodegen.h` 与上游逐字节一致（引入时核对过），**不要手改**；
  需要新功能就升上游版本并重新核对

用途：把一段文本编码成二维码的模块矩阵（DESIGN.md §3.2：配网页的二维码、M2 登录页的二维码）。
只做纯计算，无依赖（只包含标准头文件），调用方自己提供缓冲区。引入前做过审查（只含 `assert` /
`memcpy` / `memmove` / `memset` / `strlen` 外部调用，无全局可变状态）—— 记录见 `docs/vendor-licenses.md`。

用法（完整 API 见 `qrcodegen.h`）：

```c
#include "qrcodegen.h"

uint8_t qrcode[qrcodegen_BUFFER_LEN_FOR_VERSION(10)];   /* 模块矩阵 */
uint8_t temp[qrcodegen_BUFFER_LEN_FOR_VERSION(10)];     /* 生成期间的临时缓冲 */
bool ok = qrcodegen_encodeText(text, temp, qrcode, qrcodegen_Ecc_MEDIUM, 1, 10,
                               qrcodegen_Mask_AUTO, true);
int n = qrcodegen_getSize(qrcode);                       /* 边长(模块数): 21, 25, 29 … */
bool black = qrcodegen_getModule(qrcode, x, y);          /* (x, y) 处是不是黑模块 */
```

栈：两个缓冲各约 0.5KB（版本 10 以内）加函数内几百字节，在 ≥4KB 的任务栈上调用即可。
`assert` 失败会中止程序——它是库内部的不变量检查，正常输入不会触发。
