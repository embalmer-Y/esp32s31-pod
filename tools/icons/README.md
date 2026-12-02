# 界面图标用的子集字体

界面上的图标一律取自现成图标库, 不手画。两个家族分工(用户 2026-12-01 看过四套候选的对比图后定: "镂空简约图标我觉得就挺好的"):

| 家族 | 用在 | 子集字体 | 许可 |
|---|---|---|---|
| **Lucide** 1.84.0(线宽 / 镂空) | 底栏: 上一首 / 播放 / 暂停 / 下一首; 主页卡片上的箭头 | `lucide/Lucide.subset.ttf`(5 个字形, 1,808 字节) | ISC, `lucide/LICENSE` |
| **Phosphor Icons** 2.1.2(实心) | 主页徽章: 红心 / 柱状图; 日期无效时的日历(Lucide 没有实心版) | `phosphor/Phosphor-Fill.subset.ttf`(3 个字形), 连同 `phosphor/LICENSE` | MIT |

`tools/gen_icons.py` 把子集字体渲染成 LVGL 的 A8 位图(`firmware/components/app_ui/ui/ui_img_icons.c` / `.h`, 自生成, 要提交)。
加图标、换图标的做法见 `tools/gen_icons.py` 头部; 许可说明见 `docs/vendor-licenses.md` §11。

## 码点与出处

Lucide(npm 包 `lucide-static` 1.84.0, https://lucide.dev/ , 名字 → 码点在包里的 `font/codepoints.json`):
skip-back `e15f`、skip-forward `e160`、play `e13c`、pause `e12e`、chevron-right `e06f`。
上游 `font/lucide.ttf` sha256 = `caafe0b95511aaeda5a3ac4e386439a922820ccd0b579499b9af3196cb79d5a2`。

Phosphor(npm 包 `@phosphor-icons/web` 2.1.2, https://phosphoricons.com/ , 名字 → 码点在包里 `src/fill/style.css`):
heart `e2a8`、chart-bar `e150`、calendar-blank `e10a`。
上游 `src/fill/Phosphor-Fill.ttf` sha256 = `a53f5d2630cab5e3b7536ecb9d69d71519a2190298c22b1f8d770dd37bc2940a`。

## 重新生成子集字体(fontTools 的 `pyftsubset`; 本机环境见 `docs/字库调研.md`)

```
# Phosphor(实心)
pyftsubset src/fill/Phosphor-Fill.ttf --unicodes="E2A8,E150,E10A" \
    --output-file=phosphor/Phosphor-Fill.subset.ttf --name-IDs='*' --name-languages='*' \
    --layout-features='' --no-hinting --notdef-outline

# Lucide(线宽): 它的 GSUB 表 fontTools 解析不了, 先把 GSUB / GPOS / GDEF 三张表原样剥掉再子集化
#   (python: from fontTools.ttLib import TTFont; f = TTFont(src); [f.reader.tables.pop(t) for t in ("GSUB","GPOS","GDEF") if t in f.reader.tables]; f.save(tmp))
pyftsubset <剥掉排版表的那份>.ttf --unicodes="E15F,E160,E13C,E12E,E06F" \
    --output-file=lucide/Lucide.subset.ttf --name-IDs='*' --name-languages='*' \
    --layout-features='' --no-hinting --notdef-outline
```

`--unicodes` 要写上子集里原有的全部码点 + 新码点(子集是重新生成的, 不是追加的)。
