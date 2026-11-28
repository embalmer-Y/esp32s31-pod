/*
 * cube_tasks.h —— 全机任务参数单点登记表(L0)
 *
 * 规矩(DESIGN.md §4.2): 新增常驻任务先登记(本表 + docs/内存预算表), 再写创建代码。
 * 各组件创建任务一律引用本表宏, 调度关系改动只改这一处。
 *
 * 优先级全局序(高→低, 沿用 esp-cube 的实证序, 去掉语音/AI):
 *   mixer(20) > player(12) > ncm/cli(5) > LVGL(4) = board(4)
 * 音频实时 > 读流解码 > 网络请求/控制台 > UI 渲染。
 * board 的按键/电池事件在本任务栈上同步派发, 不得高于 UI。
 * 绑核: core0 = 音频实时/网络协议栈; core1 = 解码/渲染。
 *
 * 栈落点(S31 内部 SRAM 与 IRAM 共用 492KB, 每字节静态都挤占堆):
 *   内部静态(.bss) = mixer / board(实时或派发回调里会做 flash 写, 不能用 PSRAM 栈)
 *   RTCRAM 定置(.rtc.bss) = cli(非 DMA/非实时)
 *   内部动态(库创建) = taskLVGL
 *   PSRAM = player / ncm(M3 起用; 纯网络读/解析, 无 flash 写路径)
 * 大小都是"初值, 以实测高水位为准": M0 首板上板后用 CLI `tasks` 读高水位回填预算表。
 */
#pragma once

/* ---- 混音引擎(app_audio): 10ms 节拍源, 全机最高优先 ----
 * 骨架期沿用 esp-cube 的实证值 8192(该镜像在首板上稳定运行); DESIGN.md §4.2 的
 * 初值是 6KB —— 等 M0 实测高水位后再定是否收。 */
#define CUBE_TASK_MIXER_NAME   "mixer"
#define CUBE_TASK_MIXER_STACK  8192
#define CUBE_TASK_MIXER_PRIO   20
#define CUBE_TASK_MIXER_CORE   0

/* ---- 板级服务监测(app_board): 20ms 节拍 = 按键消抖 + PMU 中断 + 电池慢轮询 ----
 * 内部静态 4KB(首板实测高水位余 3204~3220B) */
#define CUBE_TASK_BOARD_NAME   "board"
#define CUBE_TASK_BOARD_STACK  4096
#define CUBE_TASK_BOARD_PRIO   4
#define CUBE_TASK_BOARD_CORE   1

/* ---- 串口 CLI(main/cli.c): USB 控制台, 排障通道 ----
 * 8KB: printf 族 + HTTPS/测试音等调用链。RTCRAM 定置(见 cli.c) */
#define CUBE_TASK_CLI_NAME   "cli"
#define CUBE_TASK_CLI_STACK  8192
#define CUBE_TASK_CLI_PRIO   5
#define CUBE_TASK_CLI_CORE   0

/* ---- SD 挂载(app_storage 的后台任务, 瞬态: 挂完即退, 栈随之释放) ----
 * 内部 RAM, 明确用 WithCaps 指定(不走"动态任务栈默认落点"): 挂载链路 = FATFS +
 * SDMMC 驱动。8KB 是保守初值 —— esp-cube 首板上只有"CLI 任务(8KB 栈)里同步挂载"
 * 走通过, 4096 的后台挂载任务在 Pod 上没跑过。任务退出前打印自己的栈高水位。 */
#define CUBE_TASK_SDMOUNT_NAME   "sdmount"
#define CUBE_TASK_SDMOUNT_STACK  8192
#define CUBE_TASK_SDMOUNT_PRIO   5

/* ---- 配网窗口(app_prov_web; 仅窗口期存活, 关窗即删) ----
 * 栈在内部 RAM: 关窗序列里有 WiFi 模式切换; CUBE_EVT_PROV 也在本栈上派发(不占事件任务
 * 那 2.3KB 的小栈)。6KB 沿用 esp-cube 配网窗口任务的实证值; 高水位见 docs/内存预算表 */
#define CUBE_TASK_PROV_NAME     "prov"
#define CUBE_TASK_PROV_STACK    6144
#define CUBE_TASK_PROV_PRIO     5

/* ---- LVGL 渲染(app_ui; esp_lvgl_port 内部创建, 栈 caps=INTERNAL|DMA) ----
 * 16KB(DESIGN.md §4.2; esp-cube 无表情配置同值) */
#define CUBE_TASK_LVGL_STACK   16384
#define CUBE_TASK_LVGL_PRIO    4
#define CUBE_TASK_LVGL_CORE    1

/* ---- 登录态(app_session; 常驻, 没事时阻塞在等事件上) ----
 * 栈在内部 RAM(必须): 本任务写 NVS —— 登录 cookie 经 credstore 落盘、首次开机生成设备密钥,
 * 闪存操作期间不能跑在 PSRAM 栈上(xTaskCreate 的栈在内部 RAM, 上板实测见 cli `tasks`)。
 * 8KB 是初值: 调用链 = HTTPS 请求 + 响应解析 + credstore(栈上有 1KB 的明文缓冲)。
 * 2026-11-28 登录实测: 扫码登录全程用掉约 4.7KB, 余约 3.5KB —— 够用; 要不要收由用户定。
 * 高水位用 cli `login` 读, 明细见 docs/内存预算表 */
#define CUBE_TASK_SESSION_NAME   "session"
#define CUBE_TASK_SESSION_STACK  8192
#define CUBE_TASK_SESSION_PRIO   5
#define CUBE_TASK_SESSION_CORE   1

/* ---- 播放器 / 网易云服务(M3 起用; 先登记, 届时按实测调) ---- */
/* 播放器 32KB(初值 16KB, 2026-11-28 上板后更正): minimp3 每解一帧都在调用任务的栈上放一个约 16KB 的
 * 工作区(mp3dec_scratch_t), 16KB 时第一次播放就只剩 540 字节。栈在 PSRAM, 不占内部 RAM */
#define CUBE_TASK_PLAYER_NAME   "player"
#define CUBE_TASK_PLAYER_STACK  32768
#define CUBE_TASK_PLAYER_PRIO   12
#define CUBE_TASK_PLAYER_CORE   1

#define CUBE_TASK_NCM_NAME      "ncm"
#define CUBE_TASK_NCM_STACK     12288
#define CUBE_TASK_NCM_PRIO      5
#define CUBE_TASK_NCM_CORE      1
