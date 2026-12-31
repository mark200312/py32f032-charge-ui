#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""生成 PY32 工程中文语言包所需的 1 位二值位图资源（内部 Flash，中英双语运行时切换时始终编入）。

每条中文文案按目标槽位尺寸超采样渲染后二值化：
    - 位 0 透明，绘制时逐像素取页面渐变背景；
    - 位 1 为笔画，绘制时由 UI_DrawBitmapScaledGradientTint() 按调用者前景色着色；
    - 每行 (width+7)/8 字节，每字节从高位到低位对应从左到右 8 个像素。
      二值图只需 1 bit/像素，比原 4 bit/像素省 3/4 Flash，显示效果完全相同。

用法：
    python tools/gen_lang_cn_assets.py
    python tools/gen_lang_cn_assets.py --preview ../.screenshots/lang_cn_preview.png
"""

from __future__ import annotations

import argparse
from pathlib import Path

from PIL import Image, ImageDraw, ImageFont

ROOT = Path(__file__).resolve().parent.parent
FONT_CANDIDATES = [
    Path("C:/Windows/Fonts/msyh.ttc"),     # 微软雅黑常规：小字号笔画不粘连
    Path("C:/Windows/Fonts/Deng.ttf"),     # 等线
    Path("C:/Windows/Fonts/simhei.ttf"),   # 黑体
]

# (编号, C 标识符后缀, 中文文案, 目标宽度, 目标高度, 字间距像素)
# 尺寸按各页面槽位适配，与英文简短意译共用同一绘制位置；
# 字间距为最终分辨率下相邻两个汉字之间的空白像素，逐字排版，不改变字号。
ITEMS = [
    (0,  "CHARGE_TITLE",      "智能充电",       124, 24, 4),
    (1,  "MODE_HINT",         "双击选择",        76, 17, 3),
    (2,  "GEAR_HINT",         "长按两秒进入设置", 198, 22, 3),
    (3,  "OVERTEMP_TITLE",    "温度过高保护",    144, 26, 0),
    (4,  "OVERTEMP_WARNING",  "警告",            48, 16, 0),
    (5,  "OVERTEMP_CRITICAL", "严重",            48, 16, 0),
    (6,  "DETAIL_TIME",       "充电时长",        82, 17, 2),
    # 「分钟」与「充电时长」共用 17 高槽位与相同字号，保证同一水平线且字高一致。
    (7,  "DETAIL_MINUTE",     "分钟",            38, 17, 2),
    (8,  "DETAIL_NONE",       "无",              20, 16, 0),
    # 「总功率」对齐分组7设计稿底部标签，三字等宽排布，与放大后的橙点垂直居中。
    (9,  "TOTAL",             "总功率",          64, 20, 3),
    # 模式页每个四字模式拆成上下两行（每行两字），按设计稿精确复刻。
    (10, "MODE_CARE_L1",      "护机",            42, 20, 3),
    (11, "MODE_SMART_L1",     "智能",            42, 20, 3),
    (12, "MODE_PERF_L1",      "性能",            42, 20, 3),
    (13, "MODE_LINE2",        "模式",            42, 20, 3),
    # 设置主页上下两项（与子页「中文」「护机」等 20px 高选项同字号），第二项为语言切换入口。
    (14, "SETTINGS_CHARGE_MODE", "充电模式",     92, 20, 3),
    (15, "SETTINGS_LANGUAGE", "语言切换",        92, 20, 3),
    # 语言子页固定的「中文」选项标签（与 "English" 并列，不随界面语言变化）。
    (16, "SETTINGS_LANG_CN",  "中文",            46, 20, 2),
]

# 设置主页图标：直接取「分组 22」设计稿裁图（tools/design_icons/），按相同 1bit 格式编入，
# 保证四宫格与地球图标轮廓、圆角、线宽与设计稿完全一致，而非用圆角矩形近似。
ICON_SIZE = 28
ICON_SOURCES = [
    ("GRID",  "四宫格（充电模式）", ROOT / "tools" / "design_icons" / "settings_grid.png"),
    ("GLOBE", "地球（语言切换）",   ROOT / "tools" / "design_icons" / "settings_globe.png"),
]

# 英文充电主页标题：与中文「智能充电」共用 124x24 槽位与 (30,70) 起点，
# 用 Impact 窄体压入槽位，字高 20px 与中文 23px 接近，右侧 x>=188 留给吉祥物。
EN_TITLE_TEXT = "SMART CHARGE"
EN_TITLE_W, EN_TITLE_H = 124, 24
EN_TITLE_FONT = Path("C:/Windows/Fonts/impact.ttf")
EN_TITLE_INK_W, EN_TITLE_INK_H = 120, 20
EN_TITLE_INK_X, EN_TITLE_INK_Y = 2, 4  # 底边与中文墨迹底边 y=23 对齐

# 语言子页两列标签：中文「中文」与英文 "English" 同字体、同 24px 墨迹、同顶线，
# 明显大于顶部 12px 灰色提示，在 112x80 橙框内水平垂直居中。
LANG_OPT_SPECS = [
    ("LANG_OPT_CN", "中文",    76, 30),
    ("LANG_OPT_EN", "English", 96, 30),
]
LANG_OPT_INK_H = 24

# 模式页英文文案：与中文模式页用同一字体（msyh），但按视觉重量/占位缩放。
# 中文两字仅 42px 宽、18px 墨迹高，英文单词横向字母多，若同高会宽到贴住 86px 橙框；
# 改用 14px 墨迹高（顶部提示 12px），使 TURBO 约 60px 宽、框内留白与中文一致，
# 且垂直中心与中文墨迹保持同一水平线。
# (UI_LangId 编号, 后缀, 英文文案, 槽位宽, 槽位高, 目标墨迹高度)
EN_MODE_ITEMS = [
    (1,  "MODE_HINT",     "DOUBLE SELECT", 160, 17, 12),
    (10, "MODE_CARE_L1",  "ECO",            80, 20, 14),
    (11, "MODE_SMART_L1", "SMART",          80, 20, 14),
    (12, "MODE_PERF_L1",  "TURBO",          80, 20, 14),
    (13, "MODE_LINE2",    "MODE",           80, 20, 14),
]

def load_font() -> Path:
    for path in FONT_CANDIDATES:
        if path.is_file():
            return path
    raise SystemExit("未找到中文字体，请检查 Windows/Fonts 目录")


def render_mask(text: str, width: int, height: int, font_path: Path,
                spacing: int = 0, char_baseline_align: bool = False) -> bytes:
    """返回每像素 0/1 的二值位图，长度 width*height，行优先。

    spacing 为最终分辨率下相邻字符之间的空白像素；逐字排版可在不缩小字号的
    前提下拉开字距，仅扩大对应槽位宽度即可。
    char_baseline_align=True 时逐字按真实墨迹底边对齐（只下移，不越过最低字），
    用于修正「双击选择」的「双」等字形墨迹偏短、比同行汉字高出一截的问题
    （仅 BASELINE_ALIGN_IDS 中的文案启用）。
    """
    scale = 4
    big_w, big_h = width * scale, height * scale
    probe = ImageDraw.Draw(Image.new("L", (1, 1), 0))

    def measure(size: int):
        f = ImageFont.truetype(str(font_path), size)
        boxes = [probe.textbbox((0, 0), ch, font=f) for ch in text]
        glyph_h = max((b[3] - b[1]) for b in boxes) if boxes else 0
        total_w = sum((b[2] - b[0]) for b in boxes) + spacing * scale * max(0, len(text) - 1)
        return f, boxes, total_w, glyph_h

    # 先按高度定字号，再在必要时按宽度等比收紧，保证不溢出槽位。
    font_size = max(8, int(height * scale * 0.94))
    font, boxes, total_w, glyph_h = measure(font_size)
    if total_w > 0 and glyph_h > 0:
        fit = min((big_w - 2 * scale) / total_w, (big_h - 2 * scale) / glyph_h, 1.0)
        if fit < 1.0:
            font_size = max(8, int(font_size * fit))
            font, boxes, total_w, glyph_h = measure(font_size)

    mask = Image.new("L", (big_w, big_h), 0)
    draw = ImageDraw.Draw(mask)
    x = (big_w - total_w) // 2
    y = (big_h - glyph_h) // 2
    char_bottoms = []
    if char_baseline_align:
        # 逐字单独渲染取真实墨迹底边，取全行最低者作为统一基线。
        for ch, box in zip(text, boxes):
            tile = Image.new("L", ((box[2] - box[0]) + 10 * scale,
                                   (box[3] - box[1]) + 10 * scale), 0)
            ImageDraw.Draw(tile).text((0, -box[1]), ch, fill=255, font=font)
            ink_box = tile.point(lambda v: 255 if v > 128 else 0).getbbox()
            bottom = ink_box[3] if ink_box else (box[3] - box[1])
            char_bottoms.append(y + bottom)
        baseline = max(char_bottoms)
    for index, (ch, box) in enumerate(zip(text, boxes)):
        ch_y = (y + (baseline - char_bottoms[index])) if char_baseline_align else y
        draw.text((x - box[0], ch_y - box[1]), ch, fill=255, font=font)
        x += (box[2] - box[0]) + spacing * scale

    small = mask.resize((width, height), Image.Resampling.LANCZOS)
    # 阈值 112：保留细笔画同时不让边缘糊成一片。
    return bytes(1 if value >= 112 else 0 for value in small.get_flattened_data())


def render_icon_mask(path: Path, size: int) -> bytes:
    """从设计稿图标裁图提取 size×size 的 1 位二值蒙版，行优先。

    先按亮度阈值找白色线条包围盒，取居中正方形（含 3% 留白），
    再用 LANCZOS 缩放到目标尺寸并二值化，保留设计稿原始轮廓与圆角。
    """
    if not path.is_file():
        raise SystemExit("未找到设计稿图标裁图：%s" % path)
    gray = Image.open(path).convert("L")
    bright = gray.point(lambda v: 255 if v > 128 else 0)
    x0, y0, x1, y1 = bright.getbbox()
    side = max(x1 - x0, y1 - y0)
    pad = int(side * 0.03)
    cx, cy = (x0 + x1) // 2, (y0 + y1) // 2
    half = side // 2 + pad
    crop = gray.crop((cx - half, cy - half, cx + half, cy + half))
    small = crop.resize((size, size), Image.Resampling.LANCZOS)
    return bytes(1 if small.getpixel((x, y)) >= 120
                 else 0 for y in range(size) for x in range(size))


def render_en_title_mask() -> bytes:
    """生成与中文「智能充电」同槽位、同底线的英文标题 1bit 位图。

    用 Impact 窄体超采样后裁去四周空白，缩放到 120x20 再贴到 124x24 槽位
    (2,4) 处，使英文墨迹底边 y=23 与中文墨迹底边严格齐平，总宽不超过 124，
    不会侵入右侧吉祥物区域（x>=188）。
    """
    if not EN_TITLE_FONT.is_file():
        raise SystemExit("未找到英文窄体字体：%s" % EN_TITLE_FONT)
    scale = 4
    font = ImageFont.truetype(str(EN_TITLE_FONT), 22 * scale)
    probe = ImageDraw.Draw(Image.new("L", (1, 1), 0))
    box = probe.textbbox((0, 0), EN_TITLE_TEXT, font=font)
    big = Image.new("L", ((box[2] - box[0]) + 10 * scale, 28 * scale), 0)
    ImageDraw.Draw(big).text((0, -box[1]), EN_TITLE_TEXT, fill=255, font=font)
    tight = big.crop(big.point(lambda v: 255 if v > 128 else 0).getbbox())
    scaled = tight.resize((EN_TITLE_INK_W, EN_TITLE_INK_H), Image.Resampling.LANCZOS)
    canvas = Image.new("L", (EN_TITLE_W, EN_TITLE_H), 0)
    canvas.paste(scaled, (EN_TITLE_INK_X, EN_TITLE_INK_Y))
    return bytes(1 if canvas.getpixel((x, y)) >= 112 else 0
                 for y in range(EN_TITLE_H) for x in range(EN_TITLE_W))


def render_en_mode_mask(text: str, width: int, height: int, font_path: Path,
                        ink_h: int) -> bytes:
    """用中文同款字体生成英文模式页文案 1bit 点阵，按视觉重量缩小并垂直居中。

    中文两字宽 42px、墨迹高 18px，英文单词字母多，同高会宽到贴住 86px 橙框；
    本函数把英文缩到 ink_h 高（模式名 14px、顶部提示 12px），水平居中并让墨迹
    底线贴齐槽位末行（中文墨迹底线正是 y=height-2），保证中英同行字面在同一
    水平线上，同时保留宽松留白。
    """
    scale = 4
    font = ImageFont.truetype(str(font_path), 26 * scale)
    probe = ImageDraw.Draw(Image.new("L", (1, 1), 0))
    box = probe.textbbox((0, 0), text, font=font)
    big = Image.new("L", ((box[2] - box[0]) + 10 * scale,
                          (box[3] - box[1]) + 10 * scale), 0)
    ImageDraw.Draw(big).text((0, -box[1]), text, fill=255, font=font)
    tight = big.crop(big.point(lambda v: 255 if v > 128 else 0).getbbox())
    max_w = width - 4
    target_w = min(int(tight.width * ink_h / tight.height), max_w)
    scaled = tight.resize((target_w, ink_h), Image.Resampling.LANCZOS)
    canvas = Image.new("L", (width, height), 0)
    canvas.paste(scaled, ((width - target_w) // 2, height - 1 - ink_h))
    return bytes(1 if canvas.getpixel((x, y)) >= 112 else 0
                 for y in range(height) for x in range(width))


def render_fixed_ink_mask(text: str, width: int, height: int, font_path: Path,
                          ink_h: int, top: int | None = None) -> bytes:
    """用中文同款微软雅黑生成精确墨迹高度 ink_h 的 1bit 点阵。

    中英共用同一缩放与定位规则，top 指定时按该 Y 起点贴入，否则槽内垂直居中。
    """
    scale = 4
    font = ImageFont.truetype(str(font_path), 26 * scale)
    probe = ImageDraw.Draw(Image.new("L", (1, 1), 0))
    box = probe.textbbox((0, 0), text, font=font)
    big = Image.new("L", ((box[2] - box[0]) + 10 * scale,
                          (box[3] - box[1]) + 10 * scale), 0)
    ImageDraw.Draw(big).text((0, -box[1]), text, fill=255, font=font)
    tight = big.crop(big.point(lambda v: 255 if v > 128 else 0).getbbox())
    max_w = width - 4
    target_w = min(int(tight.width * ink_h / tight.height), max_w)
    scaled = tight.resize((target_w, ink_h), Image.Resampling.LANCZOS)
    canvas = Image.new("L", (width, height), 0)
    y = (height - ink_h) // 2 if top is None else top
    canvas.paste(scaled, ((width - target_w) // 2, y))
    return bytes(1 if canvas.getpixel((px, py)) >= 112 else 0
                 for py in range(height) for px in range(width))


def pack_rows(pixels: bytes, width: int, height: int) -> list[list[str]]:
    stride = (width + 7) // 8
    rows: list[list[str]] = []
    for y in range(height):
        # 每 8 个相邻像素合并为一个字节：bit7 为最左像素，bit0 为最右像素。
        merged = []
        for byte_index in range(stride):
            value = 0
            for bit in range(8):
                x = byte_index * 8 + bit
                if x < width and pixels[y * width + x]:
                    value |= 1 << (7 - bit)
            merged.append("0x%02X" % value)
        rows.append(merged)
    return rows


def emit_image(header_lines: list[str], source_lines: list[str],
               sym: str, text: str, pixels: bytes, width: int, height: int,
               comment: str) -> None:
    """把一幅 1bit 位图写成 C 常量并追加声明与数据行。"""
    rows = pack_rows(pixels, width, height)
    stride = (width + 7) // 8
    prefix = sym.replace("s_lang_cn_", "UI_LANG_CN_") \
                 .replace("s_ui_en_", "UI_EN_") \
                 .replace("s_ui_icon_", "UI_ICON_") \
                 .replace("s_ui_", "UI_")
    header_lines.append("extern const UI_IndexedImage %s;" % sym)
    header_lines.append("#define %s_WIDTH   %dU" % (prefix, width))
    header_lines.append("#define %s_HEIGHT  %dU" % (prefix, height))
    header_lines.append("#define %s_STRIDE  %dU" % (prefix, stride))
    header_lines.append("")
    source_lines.append("/* %s：%s (%dx%d) */" % (comment, text, width, height))
    source_lines.append("static const uint8_t %s_rows[%d][%d] =" % (sym, height, stride))
    source_lines.append("{")
    for row in rows:
        source_lines.append("  " + ",".join(row) + ",")
    source_lines.append("};")
    source_lines.append("")
    source_lines.append("const UI_IndexedImage %s =" % sym)
    source_lines.append("{")
    source_lines.append("  %dU, %dU, %dU, 0U," % (width, height, stride))
    source_lines.append("  (const char *)%s_rows," % sym)
    source_lines.append("  s_lang_cn_palette")
    source_lines.append("};")
    source_lines.append("")


def main() -> None:
    parser = argparse.ArgumentParser()
    parser.add_argument("--preview", type=str, default="",
                        help="可选：输出一张黑底白字预览图路径")
    args = parser.parse_args()

    font_path = load_font()
    header_lines = [
        "#ifndef __UI_LANG_CN_ASSETS_H",
        "#define __UI_LANG_CN_ASSETS_H",
        "",
        "#include \"ui_assets.h\"",
        "",
        "#ifdef __cplusplus",
        "extern \"C\" {",
        "#endif",
        "",
        "/* 本文件由 tools/gen_lang_cn_assets.py 自动生成，请勿手工修改。",
        " * 中文语言包位图与 UI_LangId 编号一一对应；中英双语同时编入以支持运行时切换。",
        " * 索引 0 透明（跟随页面渐变），索引 1 为笔画（由调用者指定前景色）。",
        " */",
        "",
    ]
    source_lines = [
        "#include \"ui_lang_cn_assets.h\"",
        "",
        "/* 本文件由 tools/gen_lang_cn_assets.py 自动生成，请勿手工修改。",
        " * 中文文案 1 位二值点阵（每字节 8 像素，bit7 靠左），共享 2 色调色板：",
        " * [0]=透明、[1]=前景着色占位；由绘图层 option1=3 按 1 位格式解包。",
        " */",
        "",
        "static const uint16_t s_lang_cn_palette[2] =",
        "{",
        "  0x0000U, /* 索引 0：透明，由绘图层替换为页面渐变背景。 */",
        "  0xFFFFU  /* 索引 1：笔画占位，实际颜色由 UI_DrawBitmapScaledGradientTint() 指定。 */",
        "};",
        "",
    ]

    preview_rows = []
    # 「双击选择」的「双」字形墨迹偏短，按墨迹底线逐字对齐，
    # 使其落到与同行其余汉字同一条水平线上。
    BASELINE_ALIGN_IDS = {"MODE_HINT"}
    for index, suffix, text, width, height, spacing in ITEMS:
        pixels = render_mask(text, width, height, font_path, spacing,
                             char_baseline_align=(suffix in BASELINE_ALIGN_IDS))
        emit_image(header_lines, source_lines, "s_lang_cn_%s" % suffix, text,
                   pixels, width, height, "%d: %s (%dx%d)" % (index, text, width, height))
        img = Image.new("RGB", (width, height), (28, 22, 20))
        for y in range(height):
            for x in range(width):
                if pixels[y * width + x]:
                    img.putpixel((x, y), (255, 255, 255))
        preview_rows.append((suffix, text, img))

    # 设置主页图标：由设计稿裁图二值化生成，与中文位图共用 1bit 透明/着色调色板
    header_lines += ["", "/* 设置主页图标（取自「分组 22」设计稿，1bit 二值点阵）。 */"]
    icon_bytes = 0
    for suffix, label, path in ICON_SOURCES:
        pixels = render_icon_mask(path, ICON_SIZE)
        icon_bytes += ((ICON_SIZE + 7) // 8) * ICON_SIZE
        emit_image(header_lines, source_lines, "s_ui_icon_%s" % suffix, label,
                   pixels, ICON_SIZE, ICON_SIZE, "设计稿图标：%s" % label)
        img = Image.new("RGB", (ICON_SIZE, ICON_SIZE), (28, 22, 20))
        for y in range(ICON_SIZE):
            for x in range(ICON_SIZE):
                if pixels[y * ICON_SIZE + x]:
                    img.putpixel((x, y), (255, 255, 255))
        preview_rows.append(("ICON_" + suffix, label, img))

    # 英文充电主页标题点阵：与中文标题同 124x24 槽位，共用调色板与绘制接口
    header_lines += ["", "/* 英文充电主页标题（与中文「智能充电」同槽位、同基线）。 */"]
    en_pixels = render_en_title_mask()
    emit_image(header_lines, source_lines, "s_ui_en_CHARGE_TITLE", EN_TITLE_TEXT,
               en_pixels, EN_TITLE_W, EN_TITLE_H,
               "英文充电主页标题：%s" % EN_TITLE_TEXT)
    icon_bytes += ((EN_TITLE_W + 7) // 8) * EN_TITLE_H
    en_img = Image.new("RGB", (EN_TITLE_W, EN_TITLE_H), (28, 22, 20))
    for y in range(EN_TITLE_H):
        for x in range(EN_TITLE_W):
            if en_pixels[y * EN_TITLE_W + x]:
                en_img.putpixel((x, y), (255, 255, 255))
    preview_rows.append(("EN_TITLE", EN_TITLE_TEXT, en_img))

    # 模式页英文文案点阵：与中文同字体，按视觉重量缩小墨水面积
    header_lines += ["", "/* 模式页英文文案（与中文同字体，按视觉重量缩放，覆盖 5x7 ASCII 放大绘制） */"]
    for index, suffix, text, width, height, ink_h in EN_MODE_ITEMS:
        pixels = render_en_mode_mask(text, width, height, font_path, ink_h)
        icon_bytes += ((width + 7) // 8) * height
        emit_image(header_lines, source_lines, "s_ui_en_%s" % suffix, text,
                   pixels, width, height,
                   "英文模式页 %d: %s (%dx%d, 墨迹高 %d)" % (index, text, width, height, ink_h))
        img = Image.new("RGB", (width, height), (28, 22, 20))
        for y in range(height):
            for x in range(width):
                if pixels[y * width + x]:
                    img.putpixel((x, y), (255, 255, 255))
        preview_rows.append(("EN_" + suffix, text, img))

    # 语言子页两列标签：中文「中文」与英文 "English" 同微软雅黑、同 18px 墨迹、同顶线，
    # 比顶部 12px 灰色提示稍大，在 112x80 橙框内居中。
    header_lines += ["", "/* 语言子页两列标签（「中文」/ English，同字号同水平线）。 */"]
    for suffix, text, width, height in LANG_OPT_SPECS:
        pixels = render_fixed_ink_mask(text, width, height, font_path, LANG_OPT_INK_H)
        icon_bytes += ((width + 7) // 8) * height
        emit_image(header_lines, source_lines, "s_ui_%s" % suffix, text,
                   pixels, width, height,
                   "语言子页 %s (%dx%d, 墨迹高 %d)" % (text, width, height, LANG_OPT_INK_H))
        img = Image.new("RGB", (width, height), (28, 22, 20))
        for y in range(height):
            for x in range(width):
                if pixels[y * width + x]:
                    img.putpixel((x, y), (255, 255, 255))
        preview_rows.append(("LANG_" + suffix, text, img))

    header_lines += [
        "",
        "#ifdef __cplusplus",
        "}",
        "#endif",
        "",
        "#endif /* __UI_LANG_CN_ASSETS_H */",
        "",
    ]
    source_lines += [""]

    (ROOT / "Inc" / "ui_lang_cn_assets.h").write_text(
        "\n".join(header_lines), encoding="utf-8", newline="\n")
    (ROOT / "Src" / "ui_lang_cn_assets.c").write_text(
        "\n".join(source_lines), encoding="utf-8", newline="\n")

    total_bytes = sum(((w + 7) // 8) * h for _, _, _, w, h, _ in ITEMS)
    print("生成 %d 条 1bit 中文位图（%d 字节）+ %d 枚图标 + 英文标题/模式/语言标签位图（共 %d 字节）" %
          (len(ITEMS), total_bytes, len(ICON_SOURCES), icon_bytes))

    if args.preview:
        preview = Image.new("RGB", (820, 40 + sum(img.height * 2 + 12 for _, _, img in preview_rows)), (24, 20, 18))
        draw = ImageDraw.Draw(preview)
        label_font = ImageFont.truetype(str(font_path), 12)
        y = 10
        for suffix, text, img in preview_rows:
            draw.text((8, y + 2), suffix, fill=(140, 140, 140), font=label_font)
            preview.paste(img, (190, y))
            img_2x = img.resize((img.width * 2, img.height * 2), Image.Resampling.NEAREST)
            preview.paste(img_2x, (420, y))
            y += max(img.height * 2, 20) + 12
        out = Path(args.preview)
        out.parent.mkdir(parents=True, exist_ok=True)
        preview.save(out)
        print("预览图：" + str(out))


if __name__ == "__main__":
    main()
