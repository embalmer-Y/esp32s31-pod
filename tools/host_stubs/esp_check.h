/* 宿主回归桩: esp_check.h(被测文件只是 include 它; 宏展开成不带检查的表达式) */
#pragma once
#define ESP_RETURN_ON_ERROR(x, tag, fmt, ...) do { esp_err_t err_ = (x); if (err_ != ESP_OK) return err_; } while (0)
#define ESP_RETURN_ON_FALSE(a, err, tag, fmt, ...) do { if (!(a)) return (err); } while (0)
#define ESP_GOTO_ON_ERROR(x, goto_tag, tag, fmt, ...) do { esp_err_t err_ = (x); if (err_ != ESP_OK) goto goto_tag; } while (0)
