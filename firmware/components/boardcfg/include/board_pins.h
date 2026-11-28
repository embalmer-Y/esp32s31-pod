/*
 * board_pins.h —— 板级引脚与常量入口(全项目唯一登记处)
 *
 * esp-pod 只支持一块板: 鱼鹰 OSPTEK FAKE POD NANO PRO(ESP32-S31)。板级事实
 * 全在 board_pins_s31_pod.h; 消费方只 include 本头。
 * (沿袭 esp-cube 的 boardcfg 做法: 新接一块板 = 加一个 board_pins_<板>.h 并在这里分派。)
 */
#pragma once

#include "sdkconfig.h"
#include "driver/gpio.h"

#include "board_pins_s31_pod.h"
