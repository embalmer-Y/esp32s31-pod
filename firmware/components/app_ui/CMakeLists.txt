# app_ui [L4 表现]: LVGL 页面(只依赖 ui_model.h 契约与 LVGL, DESIGN.md §4.1)
# ui/ 子树平台无关; 设备后端在 main/ui_port_*.c(L5), 显示句柄由 main 注入。
# 字库只带 18px 一张(全 GB2312 汉字区 + 假名 / 西里尔 / 符号 + ASCII, 位图约 2.2MB rodata)。
# 页面: ui_pages.c = 页面管理器 + 共用工具(胶囊按钮…); ui_page_*.c = 各页面
# (触摸测试 / 配网 / 联网状态 / 登录 / 主页); ui_qr_draw.c = 二维码位图 → 画布像素,
# ui_icons.c = 播放器小图标, ui_text.c = 文本小工具(昵称按字符截断、时长格式化)
# —— 这三个不依赖 LVGL, 宿主可测。ui_model.h 的字段按功能分组(系统 / 网络 / 配网 / 登录 / 歌单 / 播放 / 提示)。
# 本组件不依赖任何 L0-L3 组件(check_layers.py 对 app_ui 单独执法)。
idf_component_register(
    SRCS "app_ui.c" "ui/ui_pages.c" "ui/ui_qr_draw.c" "ui/ui_page_touch.c" "ui/ui_page_prov.c"
         "ui/ui_page_net.c" "ui/ui_page_login.c" "ui/ui_page_home.c" "ui/ui_icons.c" "ui/ui_text.c"
         "ui/ui_font_cjk18.c"
    INCLUDE_DIRS "include" "ui"
    PRIV_REQUIRES espressif__esp_lvgl_port lvgl__lvgl esp_common
)
