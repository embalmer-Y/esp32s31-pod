/* 位图数据用 .incbin 嵌进镜像(由 tools/gen_lv_font.py --bin 生成, 勿手改)
 * 位图在 flash 里, 不占 RAM; .incbin 只是把它原样搬进镜像, 不改一个字节。
 * .incbin 的相对路径由构建系统的 -I(组件的 ui 目录)解析。 */
    .section .rodata
    .global _binary_ui_font_cjk18_bin_start
    .global _binary_ui_font_cjk18_bin_end
    .balign 4
_binary_ui_font_cjk18_bin_start:
    .incbin "ui_font_cjk18.bin"
_binary_ui_font_cjk18_bin_end:
    .balign 4
