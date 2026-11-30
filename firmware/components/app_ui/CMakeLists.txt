# app_ui [L4 表现]: LVGL 页面(只依赖 ui_model.h 契约与 LVGL, DESIGN.md §4.1)
# ui/ 子树平台无关; 设备后端在 main/ui_port_*.c(L5), 显示句柄由 main 注入。
# 字库只带 18px 一张(全 GB2312 汉字区 + 假名 / 西里尔 / 符号 + ASCII, 位图约 2.2MB rodata)。
# 页面: ui_pages.c = 页面管理器 + 三级业务导航 + 手势 + 限时提示; ui_bar.c = 底部三按键栏;
# ui_page_*.c = 各页面(触摸测试 / 配网 / 联网状态 / 登录 / 推荐主页 / 播放列表 / 单曲播放);
# ui_qr_draw.c / ui_icons.c / ui_text.c / ui_gesture.c / ui_lyric_sync.c / ui_anim_math.c
# —— 这些纯 C 模块不依赖 LVGL, 均带宿主测试。ui_model.h 按功能分组(系统 / 网络 / 配网 / 登录 / 歌单 / 播放 / 歌词 / 提示)。
# 本组件不依赖任何 L0-L3 组件(check_layers.py 对 app_ui 单独执法)。
idf_component_register(
    SRCS "app_ui.c" "ui/ui_pages.c" "ui/ui_bar.c" "ui/ui_qr_draw.c" "ui/ui_page_touch.c"
         "ui/ui_page_prov.c" "ui/ui_page_net.c" "ui/ui_page_login.c" "ui/ui_page_home.c"
         "ui/ui_page_list.c" "ui/ui_page_player.c" "ui/ui_icons.c" "ui/ui_text.c"
         "ui/ui_gesture.c" "ui/ui_lyric_sync.c" "ui/ui_anim_math.c" "ui/ui_font_cjk18.c"
    INCLUDE_DIRS "include" "ui"
    PRIV_REQUIRES espressif__esp_lvgl_port lvgl__lvgl esp_common
)
