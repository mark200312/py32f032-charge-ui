#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""把 PNG/JPG/BMP 图片转换成 PY32 工程直接使用的 4 位索引色 C 数组。

每张图片最多 16 色，两个像素打包为一个字节，数据保存在内部 Flash：
    - 高 4 位是该行偶数列像素的调色板索引。
    - 低 4 位是该行奇数列像素的调色板索引。
    - 奇数宽度图片的每行最后一个低 4 位填 0。
    - 有透明区域时索引 0 表示透明，其余颜色从索引 1 开始排列。
    - 没有透明区域时 transparent=0xFF，全部 16 个索引都可用于显示。

生成的头文件依赖工程现有的 ui_assets.h/UI_IndexedImage，生成的 C 文件需要加入
Keil 工程。图片数组和调色板均声明为 const，编译下载后位于内部 Flash，不需要
外部 P25Q64，也不需要运行时 PNG/JPG 解码器。

当前六张吉祥物的转换示例：
    python tools/pack_ui_assets.py "素材目录" \
        --crop 850,150,3550,2400 --size 48x40 \
        --transparent 000000 --tolerance 12 \
        -o Src/ui_indexed_assets.c -H Inc/ui_indexed_assets.h

常规、已经裁剪好的素材示例：
    python tools/pack_ui_assets.py assets --size 48x48 \
        -o Src/ui_indexed_assets.c -H Inc/ui_indexed_assets.h

依赖：Python 3.10+、Pillow。可用 python -m pip install Pillow 安装。
"""

from __future__ import annotations

import argparse
import re
import sys
from dataclasses import dataclass
from pathlib import Path
from typing import Sequence

try:
    from PIL import Image, ImageChops
except ImportError as error:
    raise SystemExit(
        "缺少 Pillow，请先执行：python -m pip install Pillow"
    ) from error


SUPPORTED_SUFFIXES = {".png", ".jpg", ".jpeg", ".bmp"}
PALETTE_COLORS = 16
PALETTE_BYTES = PALETTE_COLORS * 2
DESCRIPTOR_BYTES = 12  # ARM32：4 个 uint8_t 加两个 32 位指针。


class AssetError(Exception):
    """输入图片或转换参数不符合内部 Flash 资源格式。"""


@dataclass
class IndexedAsset:
    """一张已经完成缩放、量化和 4 位打包的图片。"""

    name: str
    symbol: str
    source_size: tuple[int, int]
    width: int
    height: int
    stride: int
    transparent: int
    color_count: int
    palette: list[int]
    rows: bytes

    @property
    def flash_bytes(self) -> int:
        """估算该图片的像素、调色板和描述符所占的内部 Flash。"""
        return len(self.rows) + PALETTE_BYTES + DESCRIPTOR_BYTES


def make_symbol(path: Path, used_names: set[str]) -> tuple[str, str]:
    """把文件名变成合法 C 标识符，并兼容 xxx.png.png 这种重复后缀。"""
    stem = path.name
    while Path(stem).suffix.lower() in SUPPORTED_SUFFIXES:
        stem = Path(stem).stem
    normalized = re.sub(r"[^0-9A-Za-z_]+", "_", stem).strip("_").upper()
    if not normalized:
        raise AssetError(f"{path.name}：文件名中至少需要包含一个英文字母或数字")
    if normalized[0].isdigit():
        normalized = "IMG_" + normalized
    if normalized in used_names:
        raise AssetError(f"{path.name}：转换后的资源名称 {normalized} 与其他图片重复")
    used_names.add(normalized)
    return normalized, "UI_IMG_" + normalized


def parse_size(text: str) -> tuple[int, int]:
    """解析 WIDTHxHEIGHT；UI_IndexedImage 使用 uint8_t 保存宽高。"""
    match = re.fullmatch(r"(\d+)[xX](\d+)", text)
    if match is None:
        raise argparse.ArgumentTypeError("尺寸必须写成 48x40 这样的形式")
    width, height = (int(value) for value in match.groups())
    if not (1 <= width <= 255 and 1 <= height <= 255):
        raise argparse.ArgumentTypeError("图片宽度和高度都必须在 1~255 之间")
    return width, height


def parse_crop(text: str) -> tuple[int, int, int, int]:
    """解析 left,top,right,bottom 裁剪框，坐标遵循 Pillow 规则。"""
    try:
        left, top, right, bottom = (int(value) for value in text.split(","))
    except ValueError as error:
        raise argparse.ArgumentTypeError(
            "裁剪框必须写成 left,top,right,bottom，例如 850,150,3550,2400"
        ) from error
    if left < 0 or top < 0 or right <= left or bottom <= top:
        raise argparse.ArgumentTypeError("裁剪框坐标无效")
    return left, top, right, bottom


def parse_color(text: str) -> tuple[int, int, int]:
    """解析 RRGGBB 颜色，用于把纯色背景转换成透明区域。"""
    if re.fullmatch(r"[0-9A-Fa-f]{6}", text) is None:
        raise argparse.ArgumentTypeError("透明色必须是六位 RGB，例如 000000")
    return tuple(int(text[index:index + 2], 16) for index in (0, 2, 4))


def discover_images(input_dir: Path) -> list[Path]:
    """递归查找支持的图片，按小写路径排序，保证每次生成的数组顺序一致。"""
    if not input_dir.is_dir():
        raise AssetError(f"输入目录不存在：{input_dir}")
    paths = sorted(
        (path for path in input_dir.rglob("*")
         if path.is_file() and path.suffix.lower() in SUPPORTED_SUFFIXES),
        key=lambda path: str(path.relative_to(input_dir)).lower(),
    )
    if not paths:
        raise AssetError(f"{input_dir} 中没有 PNG/JPG/JPEG/BMP 图片")
    return paths


def apply_color_key(image: Image.Image, color: tuple[int, int, int],
                    tolerance: int) -> Image.Image:
    """把与指定颜色相近的像素 alpha 清零，不使用浮点或额外第三方库。"""
    red, green, blue, alpha = image.split()
    channel_masks = []
    for channel, target in zip((red, green, blue), color):
        low = max(0, target - tolerance)
        high = min(255, target + tolerance)
        channel_masks.append(channel.point(
            lambda value, low=low, high=high: 255 if low <= value <= high else 0
        ))
    mask = ImageChops.darker(ImageChops.darker(channel_masks[0], channel_masks[1]),
                             channel_masks[2])
    image.putalpha(ImageChops.subtract(alpha, mask))
    return image


def prepare_image(path: Path, crop: tuple[int, int, int, int] | None,
                  size: tuple[int, int] | None,
                  transparent_color: tuple[int, int, int] | None,
                  tolerance: int) -> tuple[Image.Image, tuple[int, int]]:
    """读取、裁剪并等比例缩放图片；目标画布不足时自动居中并补透明区域。"""
    with Image.open(path) as source:
        source_size = source.size
        image = source.convert("RGBA")

    if crop is not None:
        left, top, right, bottom = crop
        if right > image.width or bottom > image.height:
            raise AssetError(
                f"{path.name}：裁剪框 {crop} 超出原图尺寸 {image.width}x{image.height}"
            )
        image = image.crop(crop)

    if transparent_color is not None:
        image = apply_color_key(image, transparent_color, tolerance)

    if size is not None:
        image.thumbnail(size, Image.Resampling.LANCZOS)
        canvas = Image.new("RGBA", size, (0, 0, 0, 0))
        position = ((size[0] - image.width) // 2, (size[1] - image.height) // 2)
        canvas.paste(image, position, image)
        image = canvas

    if image.width > 255 or image.height > 255:
        raise AssetError(
            f"{path.name}：转换尺寸为 {image.width}x{image.height}，超过 255；"
            "请使用 --size 指定目标尺寸"
        )
    return image, source_size


def rgb565(red: int, green: int, blue: int) -> int:
    """将 8 位 RGB 通道转换为 ST7789/UI 使用的 RGB565 数值。"""
    return ((red >> 3) << 11) | ((green >> 2) << 5) | (blue >> 3)


def quantize_and_pack(image: Image.Image) -> tuple[list[int], int, int, bytes]:
    """量化为最多 16 色，重排透明索引，并将两个 4 位像素打包到一个字节。"""
    alpha = image.getchannel("A")
    alpha_data = alpha.tobytes()
    has_transparency = alpha.getextrema()[0] < 128

    # 半透明边缘先与黑色合成；透明像素最终仍由 alpha 强制映射到索引 0。
    rgb = Image.new("RGB", image.size, (0, 0, 0))
    rgb.paste(image, (0, 0), alpha)
    quantized = rgb.quantize(
        colors=PALETTE_COLORS,
        method=Image.Quantize.MEDIANCUT,
        dither=Image.Dither.NONE,
    )
    source_indices = quantized.tobytes()
    source_palette = quantized.getpalette()
    used_indices = sorted(set(source_indices))
    if not used_indices:
        raise AssetError("图片没有任何可量化像素")

    def palette_rgb(index: int) -> tuple[int, int, int]:
        return tuple(source_palette[index * 3:index * 3 + 3])

    if has_transparency:
        # 透明区域在合成时使用黑色，因此把最接近黑色的已用颜色移到索引 0。
        black_index = min(used_indices, key=lambda index: sum(palette_rgb(index)))
        ordered_indices = [black_index] + [
            index for index in used_indices if index != black_index
        ]
        transparent = 0
    else:
        ordered_indices = used_indices
        transparent = 0xFF  # 4 位像素永远不等于 0xFF，表示没有透明索引。

    index_map = {old: new for new, old in enumerate(ordered_indices)}
    palette = [0] * PALETTE_COLORS
    for new_index, old_index in enumerate(ordered_indices):
        palette[new_index] = rgb565(*palette_rgb(old_index))

    pixels = bytearray(len(source_indices))
    for position, old_index in enumerate(source_indices):
        if has_transparency and alpha_data[position] < 128:
            pixels[position] = 0
        else:
            pixels[position] = index_map[old_index]

    stride = (image.width + 1) // 2
    packed = bytearray(stride * image.height)
    for y in range(image.height):
        for x in range(0, image.width, 2):
            high = pixels[y * image.width + x]
            low = pixels[y * image.width + x + 1] if x + 1 < image.width else 0
            packed[y * stride + x // 2] = (high << 4) | low

    return palette, transparent, len(used_indices), bytes(packed)


def convert_asset(path: Path, args: argparse.Namespace,
                  used_names: set[str]) -> IndexedAsset:
    """完成单张图片的名称、尺寸、颜色及打包转换。"""
    name, symbol = make_symbol(path, used_names)
    image, source_size = prepare_image(
        path, args.crop, args.size, args.transparent, args.tolerance
    )
    palette, transparent, color_count, rows = quantize_and_pack(image)
    stride = (image.width + 1) // 2
    print(
        f"[OK] {path.name}: {source_size[0]}x{source_size[1]} -> "
        f"{image.width}x{image.height}, {color_count} colors, "
        f"{stride * image.height} pixel bytes"
    )
    return IndexedAsset(
        name=name,
        symbol=symbol,
        source_size=source_size,
        width=image.width,
        height=image.height,
        stride=stride,
        transparent=transparent,
        color_count=color_count,
        palette=palette,
        rows=rows,
    )


def format_palette(asset: IndexedAsset) -> str:
    """格式化 16 个 RGB565 调色板常量。"""
    lines = []
    for start in range(0, PALETTE_COLORS, 8):
        values = ", ".join(f"0x{value:04X}U" for value in asset.palette[start:start + 8])
        lines.append("  " + values)
    return ",\n".join(lines)


def format_rows(asset: IndexedAsset) -> str:
    """格式化 4 位打包数据，每行最多显示 12 个字节，便于人工核对。"""
    lines = []
    for start in range(0, len(asset.rows), 12):
        values = ", ".join(f"(char)0x{value:02X}" for value in asset.rows[start:start + 12])
        lines.append("  " + values)
    return ",\n".join(lines)


def generate_c(assets: Sequence[IndexedAsset]) -> str:
    """生成可直接加入 Keil/ARMCC 工程的内部 Flash 图片数组。"""
    blocks = []
    for asset in assets:
        blocks.append(f"""/* {asset.name}: {asset.width}x{asset.height}, {asset.color_count} colors. */
static const uint16_t s_{asset.name.lower()}_palette[{PALETTE_COLORS}] =
{{
{format_palette(asset)}
}};

/* Two 4-bit pixels per byte; row stride = {asset.stride} bytes. */
static const char s_{asset.name.lower()}_rows[] =
{{
{format_rows(asset)}
}};
""")

    descriptors = []
    for asset in assets:
        descriptors.append(
            f"  {{{asset.width}U, {asset.height}U, {asset.stride}U, "
            f"0x{asset.transparent:02X}U, s_{asset.name.lower()}_rows, "
            f"s_{asset.name.lower()}_palette}}"
        )

    return f"""/* Auto-generated by tools/pack_ui_assets.py. Do not edit manually. */
#include "ui_indexed_assets.h"

{chr(10).join(blocks)}
/* All descriptors and pixel arrays are const and therefore stored in internal Flash. */
const UI_IndexedImage g_ui_indexed_assets[UI_INDEXED_ASSET_COUNT] =
{{
{",\n".join(descriptors)}
}};
"""


def generate_h(assets: Sequence[IndexedAsset]) -> str:
    """生成资源枚举和图片描述符数组声明，应用层通过 UI_IMG_xxx 使用图片。"""
    enum_lines = [
        f"  {asset.symbol} = {index},  /* {asset.width}x{asset.height}, "
        f"{len(asset.rows)} pixel bytes. */"
        for index, asset in enumerate(assets)
    ]
    return f"""/* Auto-generated by tools/pack_ui_assets.py. Do not edit manually. */
#ifndef __UI_INDEXED_ASSETS_H
#define __UI_INDEXED_ASSETS_H

#include "ui_assets.h"

#ifdef __cplusplus
extern "C" {{
#endif

#define UI_INDEXED_ASSET_COUNT {len(assets)}U

typedef enum
{{
{chr(10).join(enum_lines)}
}} UI_ImageId;

extern const UI_IndexedImage g_ui_indexed_assets[UI_INDEXED_ASSET_COUNT];

#ifdef __cplusplus
}}
#endif

#endif /* __UI_INDEXED_ASSETS_H */
"""


def parse_args(argv: Sequence[str] | None) -> argparse.Namespace:
    """定义内部 Flash 图片转换命令行参数。"""
    parser = argparse.ArgumentParser(
        description="将图片转换为 UI_IndexedImage 使用的 4 位、16 色内部 Flash C 数组"
    )
    parser.add_argument("input_dir", type=Path, help="图片目录，递归读取支持的图片")
    parser.add_argument("-o", "--output", type=Path, default=Path("ui_indexed_assets.c"),
                        help="输出 C 文件，默认 ui_indexed_assets.c")
    parser.add_argument("-H", "--header", type=Path, default=Path("ui_indexed_assets.h"),
                        help="输出头文件，默认 ui_indexed_assets.h")
    parser.add_argument("--size", type=parse_size,
                        help="目标画布 WIDTHxHEIGHT，例如 48x40；保持比例并居中")
    parser.add_argument("--crop", type=parse_crop,
                        help="所有图片共用的裁剪框 left,top,right,bottom")
    parser.add_argument("--transparent", type=parse_color,
                        help="需要转成透明的背景色 RRGGBB，例如 000000")
    parser.add_argument("--tolerance", type=int, default=0,
                        help="透明背景色每通道容差 0~255，默认 0")
    parser.add_argument("--max-bytes", type=int, default=32768,
                        help="资源估算占用上限，默认 32768 字节")
    args = parser.parse_args(argv)
    if not 0 <= args.tolerance <= 255:
        parser.error("--tolerance 必须在 0~255 之间")
    if args.max_bytes <= 0:
        parser.error("--max-bytes 必须大于 0")
    return args


def main(argv: Sequence[str] | None = None) -> int:
    """转换全部图片，检查内部 Flash 预算并写入 C/H 两个文件。"""
    args = parse_args(argv)
    try:
        paths = discover_images(args.input_dir)
        used_names: set[str] = set()
        assets = [convert_asset(path, args, used_names) for path in paths]
        total_bytes = sum(asset.flash_bytes for asset in assets)
        if total_bytes > args.max_bytes:
            raise AssetError(
                f"资源估算占用 {total_bytes} 字节，超过 --max-bytes={args.max_bytes}"
            )

        args.output.parent.mkdir(parents=True, exist_ok=True)
        args.header.parent.mkdir(parents=True, exist_ok=True)
        args.output.write_text(generate_c(assets), encoding="ascii", newline="\n")
        args.header.write_text(generate_h(assets), encoding="ascii", newline="\n")
    except (AssetError, OSError) as error:
        print(f"[ERROR] {error}", file=sys.stderr)
        return 1

    print(f"[DONE] {len(assets)} assets, estimated internal Flash: {total_bytes} bytes")
    print(f"C file: {args.output.resolve()}")
    print(f"Header: {args.header.resolve()}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
