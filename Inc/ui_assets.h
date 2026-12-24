#ifndef __UI_ASSETS_H
#define __UI_ASSETS_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* 5x7 ASCII 字库的固定参数，每个字形按 5 列、每列低 7 位保存。 */
#define UI_ASSET_GLYPH_WIDTH 5U   /* 单个 ASCII 字形宽度，单位像素。 */
#define UI_ASSET_GLYPH_HEIGHT 7U  /* 单个 ASCII 字形高度，单位像素。 */

/* 48x40、4 位索引色吉祥物的固定参数；显示时可按整数倍放大。 */
#define UI_ASSET_MASCOT_WIDTH 48U       /* 每帧原始宽度，单位像素。 */
#define UI_ASSET_MASCOT_HEIGHT 40U      /* 每帧原始高度和行数。 */
#define UI_ASSET_MASCOT_STRIDE 24U      /* 每行 48 个像素，每像素 4 位，共 24 字节。 */
#define UI_ASSET_MASCOT_FRAME_COUNT 6U  /* 由六张独立 PNG 转换得到的六个动作。 */

/* 新 MIRACLE HEART Logo 共用一张图片，图形和文字按源列区域分别绘制。 */
#define UI_ASSET_BOOT_LOGO_WIDTH       252U /* 整张 Logo 宽度；描述符为 uint8_t，不能超过 255。 */
#define UI_ASSET_BOOT_LOGO_HEIGHT      58U  /* 整张 Logo 高度，保持原图比例。 */
#define UI_ASSET_BOOT_LOGO_ICON_WIDTH  84U  /* 左侧图形区域宽度，包含图形右侧少量间隙。 */
#define UI_ASSET_BOOT_LOGO_TEXT_X      84U  /* 双行文字区域在源图片中的起始列。 */
#define UI_ASSET_BOOT_LOGO_TEXT_WIDTH  (UI_ASSET_BOOT_LOGO_WIDTH - \
                                        UI_ASSET_BOOT_LOGO_TEXT_X) /* 文字区域总宽度。 */

/** 通用 4 位索引图片的描述符，绘图层据此把索引映射为 RGB565 颜色。 */
typedef struct
{
  uint8_t width;              /* 图片原始宽度，单位像素，允许范围 1~255。 */
  uint8_t height;             /* 图片原始高度，单位像素，允许范围 1~255。 */
  uint8_t stride;             /* rows 每行字节数，等于 (width+1)/2。 */
  uint8_t transparent;        /* 透明调色板索引；0xFF 表示所有像素均不透明。 */
  const char *rows;           /* 4 位打包数据：高 4 位为左像素，低 4 位为右像素。 */
  const uint16_t *palette;    /* 16 项 RGB565 调色板，4 位索引号作为数组下标。 */
} UI_IndexedImage;

/**
 * @brief  取得一个 ASCII 字符的 5 列字形数据。
 * @param  c 字符编码，有效范围为 32~126。
 * @retval 指向 5 个只读字节的指针；每字节 bit0 对应最上行。
 * @note   非可打印 ASCII 字符安全回退为空格字形。
 */
const uint8_t *UI_AssetGetGlyph(char c);

/**
 * @brief  取得六帧吉祥物图片：挥手、爱心、眨眼、游戏、电脑和休息动作。
 * @param  frame 帧序号，有效范围 0~5。
 * @retval 指向只读图像描述符的指针；越界时回退为第 0 帧。
 * @note   每帧为 48x40、4 位打包、16 色 RGB565；索引 0 使用调用者背景色。
 */
const UI_IndexedImage *UI_AssetGetMascot(uint8_t frame);

/**
 * @brief  取得 MIRACLE HEART 上电启动 Logo。
 * @param  无。
 * @retval 指向 252x58、4 位索引色 Logo 描述符的只读指针。
 * @note   左侧图形和右侧双行文字共用资源，黑色背景使用透明索引。
 */
const UI_IndexedImage *UI_AssetGetBootLogo(void);

#ifdef __cplusplus
}
#endif

#endif /* __UI_ASSETS_H */
