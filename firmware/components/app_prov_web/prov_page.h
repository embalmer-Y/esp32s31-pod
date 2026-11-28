/*
 * prov_page.h —— 配网页(内嵌 HTML; 见 prov_page.c)
 */
#pragma once

#ifdef __cplusplus
extern "C" {
#endif

/* GET / 返回的整页 HTML(含 CSS/JS), NUL 结尾 */
extern const char prov_web_html[];

#ifdef __cplusplus
}
#endif
