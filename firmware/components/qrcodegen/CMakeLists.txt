# qrcodegen [L0, vendored 第三方库, MIT]: QR Code 编码器(Project Nayuki), 原样拷贝, 无依赖
# 公开头就一个 qrcodegen.h(与源文件同目录, 所以 INCLUDE_DIRS 为 ".")
idf_component_register(SRCS "qrcodegen.c" INCLUDE_DIRS ".")
