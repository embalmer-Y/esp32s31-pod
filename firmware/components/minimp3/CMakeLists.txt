# minimp3 [L0, vendored 第三方库, CC0 公有领域]: MP3 解码(lieff/minimp3)+ helix 兼容垫片
# 原样搬自 esp-cube(2026-11-28); 垫片是 esp-cube 自写的适配层, 符号前缀 espcube_mp3dec_*
# 是为了避开 esp_audio_codec 内嵌副本 —— esp-pod 不引入那个库, 前缀保留(不改已验证代码)
idf_component_register(SRCS "mp3dec_shim.c" INCLUDE_DIRS "include")
