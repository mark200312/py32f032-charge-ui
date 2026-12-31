#ifndef __UI_DRAW_H
#define __UI_DRAW_H

#ifdef __cplusplus
extern "C" {
#endif

#include <stdint.h>  /* 固定宽度坐标、颜色和队列状态类型。 */
#include "ui_assets.h" /* 只读索引图片和内置 5x7 字库接口。 */

/* 将 0xRRGGBB 颜色转换为 ST7789 使用的 RGB565。 */
#define UI_COLOR_HEX(rgb) \
  ((uint16_t)(((((uint32_t)(rgb) >> 19) & 0x1FU) << 11) | \
              ((((uint32_t)(rgb) >> 10) & 0x3FU) << 5) | \
              (((uint32_t)(rgb) >> 3) & 0x1FU)))

/* 页面统一调色板，颜色参数均为已经转换好的 RGB565 数据。 */
#define UI_COLOR_BG        UI_COLOR_HEX(0x071426) /* 通用深色背景。 */
#define UI_COLOR_PANEL     UI_COLOR_HEX(0x102D46) /* 卡片和吉祥物面板。 */
#define UI_COLOR_TRACK     UI_COLOR_HEX(0x26384A) /* 静止轨道。 */
#define UI_COLOR_TEXT      UI_COLOR_HEX(0xF4F8FC) /* 主要文字。 */
#define UI_COLOR_WHITE     0xFFFFU                /* 纯白，详情页设计稿文字与功率弧。 */
#define UI_COLOR_GRAY_TRACK UI_COLOR_HEX(0x636363) /* 分组7设计稿功率条灰色底轨（99,99,99）。 */
#define UI_COLOR_GRAY_TEXT  UI_COLOR_HEX(0xB3B3B3) /* 分组7设计稿底部次要文字（179,179,179）。 */
#define UI_COLOR_MUTED     UI_COLOR_HEX(0x7E96AC) /* 次要文字和空闲状态。 */
#define UI_COLOR_CYAN      UI_COLOR_HEX(0x39E7FF) /* 电压和强调信息。 */
#define UI_COLOR_GREEN     UI_COLOR_HEX(0x35E59A) /* 充电和活动状态。 */
#define UI_COLOR_YELLOW    UI_COLOR_HEX(0xFFD34D) /* 功率和当前选项。 */
#define UI_COLOR_RED       UI_COLOR_HEX(0xFF667A) /* 错误状态。 */
#define UI_COLOR_ORANGE    UI_COLOR_HEX(0xE85827) /* 设计稿主强调色：齿轮、端口徽标、进度条和圆环。 */

/**
 * @brief  初始化固定命令队列、单行阻塞缓冲和错误状态。
 * @param  无。
 * @retval 无。
 * @note   在 LCD_Init() 成功后调用一次，不重复初始化 SPI 或 LCD 硬件。
 */
void UI_DrawInit(void);

/**
 * @brief  按队列顺序同步绘制全部命令，每个区域使用连续阻塞 SPI 发送。
 * @param  无。
 * @retval 无。
 * @note   返回时本批像素已全部发送完成，主循环其他任务会在绘制期间等待。
 */
void UI_DrawProcess(void);

/**
 * @brief  查询同步命令队列是否全部完成。
 * @param  无。
 * @retval 1 表示空闲，0 表示仍有命令等待处理。
 */
uint8_t UI_DrawIsIdle(void);

/**
 * @brief  取出并清除一次 SPI 错误事件。
 * @param  无。
 * @retval 1 表示需要整页恢复，0 表示没有新错误。
 */
uint8_t UI_DrawTakeError(void);

/**
 * @brief  入队一个自动裁剪的纯色矩形。
 * @param  x,y 矩形左上角坐标。
 * @param  width,height 矩形尺寸，0 表示空操作。
 * @param  color RGB565 填充颜色。
 * @retval 1 表示命令已接受，0 表示队列满，调用者必须保留脏标志。
 */
uint8_t UI_DrawFillRect(int16_t x, int16_t y, uint16_t width, uint16_t height,
                        uint16_t color);

/**
 * @brief  入队与整页连续的黑色到深棕色渐变矩形。
 * @param  x,y 矩形左上角坐标。
 * @param  width,height 矩形尺寸。
 * @retval 1 表示命令已接受，0 表示队列满。
 */
uint8_t UI_DrawGradientRect(int16_t x, int16_t y, uint16_t width, uint16_t height);

/**
 * @brief  计算单行 ASCII 文本的实际显示宽度。
 * @param  text 以结束符结尾的字符串。
 * @param  scale 整数放大倍数，必须大于 0。
 * @retval 文本像素宽度；空字符串、空指针或 scale=0 返回 0。
 */
uint16_t UI_TextWidth(const char *text, uint8_t scale);

/**
 * @brief  计算单行 ASCII 文本按 scale/scale_div 缩放后的实际显示宽度。
 * @param  text 以结束符结尾的字符串。
 * @param  scale 放大分子，必须大于 0。
 * @param  scale_div 放大分母，必须大于 0；3/2 表示 1.5 倍字号。
 * @retval 文本像素宽度；空字符串、空指针或无效缩放返回 0。
 */
uint16_t UI_TextWidthEx(const char *text, uint8_t scale, uint8_t scale_div);

/**
 * @brief  入队纯色背景文本，字符串会被复制到静态命令项。
 * @param  x,y 文本左上角坐标。
 * @param  text ASCII 字符串，可来自调用者的局部数组。
 * @param  scale 整数放大倍数。
 * @param  foreground 字符笔画颜色。
 * @param  background 文本区域背景色。
 * @retval 1 表示命令已接受，0 表示队列满。
 */
uint8_t UI_DrawText(int16_t x, int16_t y, const char *text, uint8_t scale,
                    uint16_t foreground, uint16_t background);

/**
 * @brief  入队纯色背景、支持 scale/scale_div 分数倍缩放的文本。
 * @retval 1 表示命令已接受，0 表示队列满。
 */
uint8_t UI_DrawTextEx(int16_t x, int16_t y, const char *text, uint8_t scale,
                      uint8_t scale_div, uint16_t foreground, uint16_t background);

/**
 * @brief  入队渐变背景文本，字符串会被复制到静态命令项。
 * @retval 1 表示命令已接受，0 表示队列满。
 */
uint8_t UI_DrawTextGradient(int16_t x, int16_t y, const char *text,
                            uint8_t scale, uint16_t foreground);

/**
 * @brief  入队按 scale/scale_div 缩放的渐变背景文本，支持 3/2 等分数倍字号。
 * @retval 1 表示命令已接受，0 表示队列满。
 */
uint8_t UI_DrawTextGradientEx(int16_t x, int16_t y, const char *text,
                              uint8_t scale, uint8_t scale_div, uint16_t foreground);

/**
 * @brief  入队以指定横坐标为中心的单行文本。
 * @retval 1 表示命令已接受，0 表示队列满。
 */
uint8_t UI_DrawTextCenter(int16_t center_x, int16_t y, const char *text,
                          uint8_t scale, uint16_t foreground, uint16_t background);

/**
 * @brief  入队原尺寸索引图片源列区域，可按 0~8 级调整亮度。
 * @param  image 只读图片描述符。
 * @param  x,y 目标区域左上角坐标。
 * @param  source_x 源图片起始列。
 * @param  source_width 源区域宽度。
 * @param  brightness 整数亮度等级。
 * @param  background 透明索引替换色。
 * @retval 1 表示命令已接受，0 表示队列满。
 */
uint8_t UI_DrawBitmapRegion(const UI_IndexedImage *image, int16_t x, int16_t y,
                            uint8_t source_x, uint8_t source_width,
                            uint8_t brightness, uint16_t background);

/**
 * @brief  入队从图片左侧开始的部分显示，支持整数倍最近邻放大。
 * @retval 1 表示命令已接受，0 表示队列满。
 */
uint8_t UI_DrawBitmapPartial(const UI_IndexedImage *image, int16_t x, int16_t y,
                             uint8_t scale, uint16_t source_width,
                             uint16_t background);

/**
 * @brief  入队完整 4 位索引图片的整数倍绘制。
 * @retval 1 表示命令已接受，0 表示队列满。
 */
uint8_t UI_DrawBitmap(const UI_IndexedImage *image, int16_t x, int16_t y,
                      uint8_t scale, uint16_t background);

/**
 * @brief  入队完整索引图片到指定目标尺寸的最近邻缩放。
 * @retval 1 表示命令已接受，0 表示队列满。
 */
uint8_t UI_DrawBitmapScaled(const UI_IndexedImage *image, int16_t x, int16_t y,
                            uint16_t output_width, uint16_t output_height,
                            uint16_t background);

/**
 * @brief  入队缩放索引图，透明像素逐像素填充页面渐变背景（空闲页心宝动画用）。
 * @retval 1 表示接受，0 表示队列满。
 */
uint8_t UI_DrawBitmapScaledGradient(const UI_IndexedImage *image, int16_t x, int16_t y,
                                    uint16_t output_width, uint16_t output_height);

/**
 * @brief  入队缩放 1 位二值图，透明位取页面渐变背景，笔画位统一按指定前景色着色。
 * @param  foreground 非透明像素的 RGB565 前景色（中文位图按语言/等级着色用）。
 * @note   每字节 8 像素（bit7 最左），stride=(width+7)/8，仅用于中文点阵文案。
 * @retval 1 表示接受，0 表示队列满。
 */
uint8_t UI_DrawBitmapScaledGradientTint(const UI_IndexedImage *image, int16_t x, int16_t y,
                                        uint16_t output_width, uint16_t output_height,
                                        uint16_t foreground);

/**
 * @brief  入队从顶部开始顺时针增长的百分比功率圆环。
 * @retval 1 表示命令已接受，0 表示队列满。
 */
uint8_t UI_DrawPowerRing(int16_t center_x, int16_t center_y,
                         uint16_t outer_radius, uint16_t inner_radius,
                         uint8_t percent, uint16_t active_color,
                         uint16_t track_color, uint16_t background);

/**
 * @brief  入队一个实心圆（端口圆形徽标、齿轮主体与齿），圆形外像素使用页面渐变背景。
 * @param  center_x,center_y 圆心坐标。
 * @param  radius 半径，0 表示空操作。
 * @param  color RGB565 填充颜色。
 * @retval 1 表示命令已接受，0 表示队列满。
 */
uint8_t UI_DrawFillCircle(int16_t center_x, int16_t center_y, uint16_t radius,
                          uint16_t color);

/**
 * @brief  入队代码绘制的齿轮设置图标，镂空处自动使用页面渐变背景。
 * @param  center_x,center_y 齿轮圆心坐标。
 * @param  radius 外轮廓半径，推荐 40 像素（整体直径约 80 像素）。
 * @param  color RGB565 线条颜色。
 * @retval 1 表示命令已接受，0 表示队列满或参数无效。
 */
uint8_t UI_DrawGearIcon(int16_t center_x, int16_t center_y, uint16_t radius,
                        uint16_t color);

/**
 * @brief  入队一个圆角矩形描边（模式选中框、详情信息框），框外和框内均使用页面渐变背景。
 * @param  x,y 左上角坐标。
 * @param  width,height 外轮廓尺寸。
 * @param  radius 圆角半径，超过短边一半时自动限制。
 * @param  thickness 描边线宽，至少为 1。
 * @param  color RGB565 线条颜色。
 * @retval 1 表示命令已接受，0 表示队列满。
 */
uint8_t UI_DrawRoundRectOutline(int16_t x, int16_t y, uint16_t width,
                                uint16_t height, uint16_t radius,
                                uint16_t thickness, uint16_t color);

/**
 * @brief  入队"仅描边带"圆角矩形：只改写描边像素，不重绘框内文字与背景。
 * @param  x,y 左上角坐标。
 * @param  width,height 外轮廓尺寸。
 * @param  radius 圆角半径。
 * @param  thickness 描边线宽，至少为 1。
 * @param  color 描边色（restore_gradient=0 时生效）。
 * @param  restore_gradient 非 0 时描边带逐像素恢复页面渐变背景，用于擦除旧选中框。
 * @retval 1 表示命令已接受，0 表示队列满。
 * @note   与 UI_DrawRoundRectOutline() 使用同一圆角矩形判据，旧框擦除与新框绘制
 *         逐像素对齐；渲染时按行分段开窗，只发送描边带像素。
 */
uint8_t UI_DrawRoundRectStroke(int16_t x, int16_t y, uint16_t width,
                               uint16_t height, uint16_t radius,
                               uint16_t thickness, uint16_t color,
                               uint8_t restore_gradient);

/**
 * @brief  入队一条两端为半圆的进度条（总功率页每路功率占比）。
 * @param  x,y 左上角坐标。
 * @param  width,height 整条轨道尺寸。
 * @param  percent 填充百分比 0~100，超过 100 自动限幅。
 * @param  fill_color 已填充段颜色。
 * @param  track_color 未填充轨道颜色。
 * @retval 1 表示命令已接受，0 表示队列满。
 */
uint8_t UI_DrawRoundBar(int16_t x, int16_t y, uint16_t width, uint16_t height,
                        uint8_t percent, uint16_t fill_color, uint16_t track_color);

/**
 * @brief  入队功率圆环，环外与中心孔使用页面渐变背景（替代纯色背景版本）。
 * @param  参数含义同 UI_DrawPowerRing，仅背景改为逐行渐变。
 * @retval 1 表示命令已接受，0 表示队列满。
 */
uint8_t UI_DrawPowerRingGradient(int16_t center_x, int16_t center_y,
                                 uint16_t outer_radius, uint16_t inner_radius,
                                 uint8_t percent, uint16_t active_color,
                                 uint16_t track_color);

/**
 * @brief  入队详情页实心圆（端口徽标），圆外使用页面渐变背景。
 * @retval 1 表示命令已接受，0 表示队列满。
 */
uint8_t UI_DrawDetailCircle(int16_t center_x, int16_t center_y,
                            uint16_t radius, uint16_t color);

/**
 * @brief  入队详情页圆角矩形描边（信息框），框内外使用页面渐变背景。
 * @retval 1 表示命令已接受，0 表示队列满。
 */
uint8_t UI_DrawDetailRoundRect(int16_t x, int16_t y, uint16_t width,
                               uint16_t height, uint16_t radius,
                               uint16_t thickness, uint16_t color);

/**
 * @brief  入队详情页功率圆环：整圈橙色底 + 3 点钟顺时针的白色功率弧（满量程 210 度）。
 * @retval 1 表示命令已接受，0 表示队列满。
 */
uint8_t UI_DrawDetailRing(int16_t center_x, int16_t center_y,
                          uint16_t outer_radius, uint16_t inner_radius,
                          uint8_t percent, uint16_t ring_color,
                          uint16_t arc_color);

/**
 * @brief  入队详情页仅白色功率弧带刷新：弧带外像素（圆心数字、橙色底环、背景）完全不动。
 * @param  center_x,center_y 圆环圆心屏幕坐标。
 * @param  outer_radius      橙色底环外半径，白色弧带为 (outer_radius-8)..(outer_radius-4)。
 * @param  percent           实际输出功率占比 0..100，决定 3 点钟顺时针弧长（满量程 210 度）。
 * @param  ring_color        弧带中未点亮部分恢复的橙色底环颜色。
 * @param  arc_color         点亮的白色弧颜色。
 * @retval 1 表示命令已接受，0 表示队列满。
 */
uint8_t UI_DrawDetailArc(int16_t center_x, int16_t center_y,
                         uint16_t outer_radius, uint8_t percent,
                         uint16_t ring_color, uint16_t arc_color);

#ifdef __cplusplus
}
#endif

#endif /* __UI_DRAW_H */
