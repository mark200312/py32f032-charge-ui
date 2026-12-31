#include "ui_draw.h" /* 提供公开绘图接口、颜色宏和图片资源描述符。 */
#include "lcd.h"     /* 提供屏幕尺寸和区域级阻塞 SPI 像素发送接口。 */
#include "debug_log.h" /* 统一日志总开关，仅记录队列和 SPI 异常。 */

/* 单个扫描线缓冲保存 320 个 RGB565 像素，共占用 640 字节。 */
#define UI_DRAW_LINE_PIXELS     LCD_LINE_BUFFER_PIXELS
/* 固定命令队列容纳整页最多约 25 个绘图操作，32 项可保留明确余量。 */
#define UI_DRAW_QUEUE_SIZE     32U
/* 最长提示“SHORT:NEXT  DOUBLE:OK”为 21 个字符，追加结束符共需 22 字节。 */
#define UI_DRAW_TEXT_CAPACITY  22U
/* 圆环使用 4096 个整数刻度表示完整一圈，避免 sin、cos 和浮点运算。 */
#define UI_RING_FULL_SCALE     4096U
/* 充电页背景最底部 RGB888 红色分量，对应深棕色。 */
#define UI_GRADIENT_BOTTOM_R   77UL
/* 充电页背景最底部 RGB888 绿色分量，对应深棕色。 */
#define UI_GRADIENT_BOTTOM_G   58UL
/* 充电页背景最底部 RGB888 蓝色分量，对应深棕色。 */
#define UI_GRADIENT_BOTTOM_B   50UL

/** 命令队列支持的操作类型；每种类型只解释自己需要的参数，避免通用 GUI 开销。 */
typedef enum
{
  UI_COMMAND_FILL_RECT = 0, /* 纯色矩形。 */
  UI_COMMAND_GRADIENT_RECT, /* 按绝对 Y 坐标计算的渐变矩形。 */
  UI_COMMAND_TEXT,          /* 5x7 ASCII 文本，字符串已复制到命令内部。 */
  UI_COMMAND_BITMAP_SCALED, /* 索引图片最近邻缩放或左侧部分展开。 */
  UI_COMMAND_BITMAP_REGION, /* 原尺寸源列区域绘制，可带整数亮度。 */
  UI_COMMAND_POWER_RING,    /* 整数近似功率圆环。 */
  UI_COMMAND_DETAIL_RING,   /* 详情页橙色整圈 + 白色功率弧（页面渐变背景）。 */
  UI_COMMAND_FILL_CIRCLE,   /* 实心圆，圆外用页面渐变背景。 */
  UI_COMMAND_GEAR_ICON,     /* 齿轮设置图标：6 半圆缺口空心描边轮廓 + 空心轴孔圆环。 */
  UI_COMMAND_ROUND_RECT,    /* 圆角矩形描边，框内外均用页面渐变背景。 */
  UI_COMMAND_ROUND_BAR,     /* 两端半圆的进度条。 */
  UI_COMMAND_ROUND_RECT_EDGE, /* 仅改写圆角矩形描边带，框内文字和背景完全不动。 */
  UI_COMMAND_DETAIL_ARC      /* 仅改写详情页白色功率弧带，圆心数字与橙色底环完全不动。 */
} UI_CommandType;

/** 一个绘图命令的完整值拷贝；入队后不再依赖调用者的局部变量或字符串。 */
typedef struct
{
  uint8_t type;                  /* UI_CommandType 操作类型。 */
  int16_t x;                     /* 矩形/文本/图片左上角 X，圆环命令中为圆心 X。 */
  int16_t y;                     /* 矩形/文本/图片左上角 Y，圆环命令中为圆心 Y。 */
  uint16_t width;                /* 输出宽度；圆环命令中保存外半径。 */
  uint16_t height;               /* 输出高度；圆环命令中保存内半径。 */
  uint16_t color1;               /* 填充色、前景色、活动色或圆环活动色。 */
  uint16_t color2;               /* 文本背景色或圆环/活动条轨道色。 */
  uint16_t color3;               /* 圆环孔外背景色，其他命令可不使用。 */
  uint16_t source_width;         /* 缩放源宽度或活动条动画相位。 */
  const UI_IndexedImage *image;  /* 只读索引图片描述符，资源位于静态 Flash。 */
  uint8_t scale;                 /* 文本放大分子，与 scale_div 组成 scale/scale_div 倍缩放。 */
  uint8_t scale_div;             /* 文本放大分母，1 为整数倍，2 配合 scale=3 实现 1.5 倍。 */
  uint8_t source_x;              /* 原尺寸图片源区域起始列。 */
  uint8_t option1;               /* 渐变文本标志、图片亮度、圆环百分比或活动标志。 */
  uint8_t flat_bg;               /* 非 0 时圆外/框内/环外使用纯黑背景，0 时使用页面渐变背景。 */
  char text[UI_DRAW_TEXT_CAPACITY]; /* 文本值拷贝，杜绝局部 text[] 生命周期问题。 */
} UI_DrawCommand;

/** 矩形经过屏幕边界裁剪后的闭区间坐标，x2/y2 仍属于可见区域。 */
typedef struct
{
  int16_t x1; /* 可见区域左上角 X。 */
  int16_t y1; /* 可见区域左上角 Y。 */
  int16_t x2; /* 可见区域右下角 X，包含该列。 */
  int16_t y2; /* 可见区域右下角 Y，包含该行。 */
} UI_ClippedRect;

/* 固定命令环形队列，全部静态分配，运行过程中不使用 malloc/free。 */
static UI_DrawCommand s_command_queue[UI_DRAW_QUEUE_SIZE];
/* 队头保存正在生成或下一个待生成的命令下标。 */
static uint8_t s_queue_head;
/* 队尾保存下一条新命令的写入下标。 */
static uint8_t s_queue_tail;
/* 当前队列项数，0 表示空，UI_DRAW_QUEUE_SIZE 表示满。 */
static uint8_t s_queue_count;
/* 非 0 表示队头命令已裁剪并保存了续绘位置。 */
static uint8_t s_command_active;
/* 当前命令实际可见区域，所有行生成均使用该裁剪结果。 */
static UI_ClippedRect s_active_area;
/* 当前命令下一条尚未生成的屏幕行，阻塞发送完成后递增。 */
static int16_t s_next_y;
/* 单行缓冲在阻塞发送返回前不会被改写，因此不需要第二块缓冲或忙状态。 */
static uint16_t s_line_buf[UI_DRAW_LINE_PIXELS];
/* 非 0 表示最近发生 SPI 错误，由 AppUI 取出后安排整页重绘。 */
static uint8_t s_render_error;

/**
 * @brief  将任意输入矩形裁剪到 320x170 可见屏幕。
 * @param  x,y 原始矩形左上角坐标。
 * @param  width,height 原始矩形尺寸。
 * @param  result 输出裁剪后的闭区间坐标。
 * @retval 1 表示至少一个像素可见，0 表示尺寸为 0 或完全位于屏幕外。
 */
static uint8_t UI_ClipRect(int16_t x, int16_t y, uint16_t width, uint16_t height,
                           UI_ClippedRect *result)
{
  int32_t x2; /* 使用 32 位计算右边界，避免负坐标加宽度时发生 16 位溢出。 */
  int32_t y2; /* 使用 32 位计算下边界，理由与 X 方向相同。 */

  /* 零宽或零高没有像素，按成功的空操作处理但不生成命令。 */
  if ((width == 0U) || (height == 0U)) return 0U;

  /* 原始右下坐标仍包含在矩形内，因此需要减一。 */
  x2 = (int32_t)x + width - 1;
  y2 = (int32_t)y + height - 1;
  /* 完全位于屏幕左侧、上侧、右侧或下侧时都无需绘制。 */
  if ((x2 < 0) || (y2 < 0) || (x >= LCD_WIDTH) || (y >= LCD_HEIGHT)) return 0U;

  /* 左上和右下分别限制到可见屏幕，后续 LCD 窗口设置不会收到越界坐标。 */
  if (x < 0) x = 0;
  if (y < 0) y = 0;
  if (x2 >= LCD_WIDTH) x2 = LCD_WIDTH - 1;
  if (y2 >= LCD_HEIGHT) y2 = LCD_HEIGHT - 1;

  /* 保存闭区间结果，绘图像素数由 x2-x1+1 和 y2-y1+1 得到。 */
  result->x1 = x;
  result->y1 = y;
  result->x2 = (int16_t)x2;
  result->y2 = (int16_t)y2;
  return 1U;
}

/* 4x4 Bayer 有序抖动矩阵：把 RGB565 量化误差打散到相邻像素，消除逐行色带。 */
static const uint8_t UI_Bayer4x4[16] =
{
   0U,  8U,  2U, 10U,
  12U,  4U, 14U,  6U,
   3U, 11U,  1U,  9U,
  15U,  7U, 13U,  5U
};

/*
 * 81x81 齿轮 4bit 透明度掩码（外轮廓半径 40 像素，圆心在第 40 行/列）：
 * 每字节高 4 位为左侧像素、低 4 位为右侧像素，15=完全橙色，0=透明露出背景。
 * 按参考 UI 的空心描边齿轮生成：外轮廓是半径 40 的圆盘，在正上、正下和四个斜向
 * 共 6 个位置各切掉一个半径约 10.5 的圆形缺口，形成 6 个圆滑的小半圆齿谷；
 * 橙色部分是该轮廓向内缩进 5.6 像素的等宽描边带，因此齿、齿谷和中心全部镂空，
 * 只保留半径 11.3~16.9 的空心轴孔圆环，整体与参考 UI 的空心齿轮一致。
 */
#define UI_GEAR_MASK_SIZE    81U
#define UI_GEAR_MASK_STRIDE  41U
static const uint8_t s_gear_mask[UI_GEAR_MASK_SIZE][UI_GEAR_MASK_STRIDE] =
{
  {0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U}, /* 行 0 */
  {0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x59U, 0xD4U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x4DU, 0x95U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U}, /* 行 1 */
  {0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x04U, 0xAEU, 0xFFU, 0xFDU, 0x10U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x01U, 0xDFU, 0xFFU, 0xEAU, 0x40U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U}, /* 行 2 */
  {0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x07U, 0xDFU, 0xFFU, 0xFFU, 0xFFU, 0xD2U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x2DU, 0xFFU, 0xFFU, 0xFFU, 0xFDU, 0x70U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U}, /* 行 3 */
  {0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x07U, 0xEFU, 0xFFU, 0xFFU, 0xFFU, 0xFFU, 0xFEU, 0x50U, 0x00U, 0x00U, 0x00U, 0x00U, 0x05U, 0xEFU, 0xFFU, 0xFFU, 0xFFU, 0xFFU, 0xFEU, 0x70U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U}, /* 行 4 */
  {0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x05U, 0xDFU, 0xFFU, 0xFFU, 0xFFU, 0xFFU, 0xFFU, 0xFFU, 0xFBU, 0x51U, 0x00U, 0x00U, 0x15U, 0xBFU, 0xFFU, 0xFFU, 0xFFU, 0xFFU, 0xFFU, 0xFFU, 0xFDU, 0x50U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U}, /* 行 5 */
  {0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x02U, 0xBFU, 0xFFU, 0xFFU, 0xFFU, 0xFFU, 0xFFU, 0xFFU, 0xFFU, 0xFFU, 0xFFU, 0xDBU, 0xBDU, 0xFFU, 0xFFU, 0xFFU, 0xFFU, 0xFFU, 0xFFU, 0xFFU, 0xFFU, 0xFFU, 0xFBU, 0x20U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U}, /* 行 6 */
  {0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x5EU, 0xFFU, 0xFFU, 0xFFU, 0xFFU, 0xFEU, 0x9DU, 0xFFU, 0xFFU, 0xFFU, 0xFFU, 0xFFU, 0xFFU, 0xFFU, 0xFFU, 0xFFU, 0xFFU, 0xD9U, 0xEFU, 0xFFU, 0xFFU, 0xFFU, 0xFFU, 0xE5U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U}, /* 行 7 */
  {0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x09U, 0xFFU, 0xFFU, 0xFFU, 0xFFU, 0xFCU, 0x50U, 0x01U, 0xBFU, 0xFFU, 0xFFU, 0xFFU, 0xFFU, 0xFFU, 0xFFU, 0xFFU, 0xFFU, 0xFBU, 0x10U, 0x05U, 0xCFU, 0xFFU, 0xFFU, 0xFFU, 0xFFU, 0x90U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U}, /* 行 8 */
  {0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x01U, 0xCFU, 0xFFU, 0xFFU, 0xFFU, 0xFCU, 0x50U, 0x00U, 0x00U, 0x06U, 0xEFU, 0xFFU, 0xFFU, 0xFFU, 0xFFU, 0xFFU, 0xFFU, 0xFEU, 0x60U, 0x00U, 0x00U, 0x05U, 0xCFU, 0xFFU, 0xFFU, 0xFFU, 0xFCU, 0x10U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U}, /* 行 9 */
  {0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x2DU, 0xFFU, 0xFFU, 0xFFU, 0xFEU, 0x60U, 0x00U, 0x00U, 0x00U, 0x00U, 0x17U, 0xDFU, 0xFFU, 0xFFU, 0xFFU, 0xFFU, 0xFDU, 0x71U, 0x00U, 0x00U, 0x00U, 0x00U, 0x06U, 0xEFU, 0xFFU, 0xFFU, 0xFFU, 0xD2U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U}, /* 行 10 */
  {0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x02U, 0xEFU, 0xFFU, 0xFFU, 0xFFU, 0xA1U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x03U, 0x7AU, 0xBDU, 0xDBU, 0xA7U, 0x30U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x1AU, 0xFFU, 0xFFU, 0xFFU, 0xFEU, 0x20U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U}, /* 行 11 */
  {0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x1EU, 0xFFU, 0xFFU, 0xFFU, 0xE6U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x6EU, 0xFFU, 0xFFU, 0xFFU, 0xE1U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U}, /* 行 12 */
  {0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x0CU, 0xFFU, 0xFFU, 0xFDU, 0x30U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x03U, 0xDFU, 0xFFU, 0xFFU, 0xC0U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U}, /* 行 13 */
  {0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x06U, 0xFFU, 0xFFU, 0xF6U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x6FU, 0xFFU, 0xFFU, 0x60U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U}, /* 行 14 */
  {0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x02U, 0xFFU, 0xFFU, 0xF9U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x9FU, 0xFFU, 0xFFU, 0x20U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U}, /* 行 15 */
  {0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0xEFU, 0xFFU, 0xFBU, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0xBFU, 0xFFU, 0xFEU, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U}, /* 行 16 */
  {0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0xDFU, 0xFFU, 0xFBU, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0xBFU, 0xFFU, 0xFDU, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U}, /* 行 17 */
  {0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0xDFU, 0xFFU, 0xFBU, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0xBFU, 0xFFU, 0xFDU, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U}, /* 行 18 */
  {0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0xEFU, 0xFFU, 0xFAU, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0xAFU, 0xFFU, 0xFEU, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U}, /* 行 19 */
  {0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x02U, 0xFFU, 0xFFU, 0xF8U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x8FU, 0xFFU, 0xFFU, 0x20U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U}, /* 行 20 */
  {0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x07U, 0xFFU, 0xFFU, 0xF5U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x5FU, 0xFFU, 0xFFU, 0x70U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U}, /* 行 21 */
  {0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x0DU, 0xFFU, 0xFFU, 0xF2U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x2FU, 0xFFU, 0xFFU, 0xD0U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U}, /* 行 22 */
  {0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x7FU, 0xFFU, 0xFFU, 0xB0U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x04U, 0x8BU, 0xDDU, 0xDDU, 0xB8U, 0x40U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x0BU, 0xFFU, 0xFFU, 0xF7U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U}, /* 行 23 */
  {0x00U, 0x00U, 0x00U, 0x00U, 0x03U, 0xFFU, 0xFFU, 0xFFU, 0x50U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x29U, 0xEFU, 0xFFU, 0xFFU, 0xFFU, 0xFFU, 0xFEU, 0x92U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x05U, 0xFFU, 0xFFU, 0xFFU, 0x30U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U}, /* 行 24 */
  {0x00U, 0x00U, 0x00U, 0x00U, 0x3EU, 0xFFU, 0xFFU, 0xFDU, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x19U, 0xFFU, 0xFFU, 0xFFU, 0xFFU, 0xFFU, 0xFFU, 0xFFU, 0xFFU, 0x91U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0xDFU, 0xFFU, 0xFFU, 0xE3U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U}, /* 行 25 */
  {0x00U, 0x00U, 0x00U, 0x06U, 0xEFU, 0xFFU, 0xFFU, 0xF4U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x04U, 0xDFU, 0xFFU, 0xFFU, 0xFFU, 0xFFU, 0xFFU, 0xFFU, 0xFFU, 0xFFU, 0xFDU, 0x40U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x4FU, 0xFFU, 0xFFU, 0xFEU, 0x60U, 0x00U, 0x00U, 0x00U, 0x00U}, /* 行 26 */
  {0x00U, 0x00U, 0x15U, 0xCFU, 0xFFU, 0xFFU, 0xFFU, 0x90U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x6FU, 0xFFU, 0xFFU, 0xFFU, 0xFFU, 0xFFU, 0xFFU, 0xFFU, 0xFFU, 0xFFU, 0xFFU, 0xF6U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x09U, 0xFFU, 0xFFU, 0xFFU, 0xFCU, 0x51U, 0x00U, 0x00U, 0x00U}, /* 行 27 */
  {0x04U, 0xACU, 0xFFU, 0xFFU, 0xFFU, 0xFFU, 0xFBU, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x06U, 0xFFU, 0xFFU, 0xFFU, 0xFFU, 0xFFU, 0xCBU, 0xBCU, 0xFFU, 0xFFU, 0xFFU, 0xFFU, 0xFFU, 0x60U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0xBFU, 0xFFU, 0xFFU, 0xFFU, 0xFFU, 0xCAU, 0x40U, 0x00U}, /* 行 28 */
  {0x09U, 0xFFU, 0xFFU, 0xFFU, 0xFFU, 0xFFU, 0xB1U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x4FU, 0xFFU, 0xFFU, 0xFFU, 0xFAU, 0x40U, 0x00U, 0x00U, 0x04U, 0xAFU, 0xFFU, 0xFFU, 0xFFU, 0xF4U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x1BU, 0xFFU, 0xFFU, 0xFFU, 0xFFU, 0xFFU, 0x90U, 0x00U}, /* 行 29 */
  {0x0DU, 0xFFU, 0xFFU, 0xFFU, 0xFFU, 0xF9U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x01U, 0xDFU, 0xFFU, 0xFFU, 0xFBU, 0x20U, 0x00U, 0x00U, 0x00U, 0x00U, 0x02U, 0xBFU, 0xFFU, 0xFFU, 0xFDU, 0x10U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x9FU, 0xFFU, 0xFFU, 0xFFU, 0xFFU, 0xD0U, 0x00U}, /* 行 30 */
  {0x1FU, 0xFFU, 0xFFU, 0xFFU, 0xFEU, 0x50U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x09U, 0xFFU, 0xFFU, 0xFFU, 0x80U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x08U, 0xFFU, 0xFFU, 0xFFU, 0x90U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x05U, 0xEFU, 0xFFU, 0xFFU, 0xFFU, 0xF1U, 0x00U}, /* 行 31 */
  {0x4FU, 0xFFU, 0xFFU, 0xFDU, 0x70U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x2FU, 0xFFU, 0xFFU, 0xF8U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x8FU, 0xFFU, 0xFFU, 0xF2U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x07U, 0xDFU, 0xFFU, 0xFFU, 0xF4U, 0x00U}, /* 行 32 */
  {0x7FU, 0xFFU, 0xFFU, 0x50U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x9FU, 0xFFU, 0xFFU, 0xB0U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x0BU, 0xFFU, 0xFFU, 0xF9U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x05U, 0xFFU, 0xFFU, 0xF7U, 0x00U}, /* 行 33 */
  {0x9FU, 0xFFU, 0xFFU, 0x10U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0xEFU, 0xFFU, 0xFFU, 0x20U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x02U, 0xFFU, 0xFFU, 0xFEU, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x01U, 0xFFU, 0xFFU, 0xF9U, 0x00U}, /* 行 34 */
  {0xBFU, 0xFFU, 0xFEU, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x04U, 0xFFU, 0xFFU, 0xFAU, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0xAFU, 0xFFU, 0xFFU, 0x40U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0xEFU, 0xFFU, 0xFBU, 0x00U}, /* 行 35 */
  {0xDFU, 0xFFU, 0xFBU, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x08U, 0xFFU, 0xFFU, 0xF4U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x4FU, 0xFFU, 0xFFU, 0x80U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0xBFU, 0xFFU, 0xFDU, 0x00U}, /* 行 36 */
  {0xEFU, 0xFFU, 0xFAU, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x0BU, 0xFFU, 0xFFU, 0xF0U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x0FU, 0xFFU, 0xFFU, 0xB0U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0xAFU, 0xFFU, 0xFEU, 0x00U}, /* 行 37 */
  {0xFFU, 0xFFU, 0xF9U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x0DU, 0xFFU, 0xFFU, 0xC0U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x0CU, 0xFFU, 0xFFU, 0xD0U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x9FU, 0xFFU, 0xFFU, 0x00U}, /* 行 38 */
  {0xFFU, 0xFFU, 0xF9U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x0DU, 0xFFU, 0xFFU, 0xB0U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x0BU, 0xFFU, 0xFFU, 0xD0U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x9FU, 0xFFU, 0xFFU, 0x00U}, /* 行 39 */
  {0xFFU, 0xFFU, 0xF9U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x0DU, 0xFFU, 0xFFU, 0xB0U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x0BU, 0xFFU, 0xFFU, 0xD0U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x9FU, 0xFFU, 0xFFU, 0x00U}, /* 行 40 */
  {0xFFU, 0xFFU, 0xF9U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x0DU, 0xFFU, 0xFFU, 0xC0U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x0CU, 0xFFU, 0xFFU, 0xD0U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x9FU, 0xFFU, 0xFFU, 0x00U}, /* 行 41 */
  {0xEFU, 0xFFU, 0xFAU, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x0BU, 0xFFU, 0xFFU, 0xF0U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x0FU, 0xFFU, 0xFFU, 0xB0U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0xAFU, 0xFFU, 0xFEU, 0x00U}, /* 行 42 */
  {0xDFU, 0xFFU, 0xFBU, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x08U, 0xFFU, 0xFFU, 0xF4U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x4FU, 0xFFU, 0xFFU, 0x80U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0xBFU, 0xFFU, 0xFDU, 0x00U}, /* 行 43 */
  {0xBFU, 0xFFU, 0xFEU, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x04U, 0xFFU, 0xFFU, 0xFAU, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0xAFU, 0xFFU, 0xFFU, 0x40U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0xEFU, 0xFFU, 0xFBU, 0x00U}, /* 行 44 */
  {0x9FU, 0xFFU, 0xFFU, 0x10U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0xEFU, 0xFFU, 0xFFU, 0x20U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x02U, 0xFFU, 0xFFU, 0xFEU, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x01U, 0xFFU, 0xFFU, 0xF9U, 0x00U}, /* 行 45 */
  {0x7FU, 0xFFU, 0xFFU, 0x50U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x9FU, 0xFFU, 0xFFU, 0xB0U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x0BU, 0xFFU, 0xFFU, 0xF9U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x05U, 0xFFU, 0xFFU, 0xF7U, 0x00U}, /* 行 46 */
  {0x4FU, 0xFFU, 0xFFU, 0xFDU, 0x70U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x2FU, 0xFFU, 0xFFU, 0xF8U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x8FU, 0xFFU, 0xFFU, 0xF2U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x07U, 0xDFU, 0xFFU, 0xFFU, 0xF4U, 0x00U}, /* 行 47 */
  {0x1FU, 0xFFU, 0xFFU, 0xFFU, 0xFEU, 0x50U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x09U, 0xFFU, 0xFFU, 0xFFU, 0x80U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x08U, 0xFFU, 0xFFU, 0xFFU, 0x90U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x05U, 0xEFU, 0xFFU, 0xFFU, 0xFFU, 0xF1U, 0x00U}, /* 行 48 */
  {0x0DU, 0xFFU, 0xFFU, 0xFFU, 0xFFU, 0xF9U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x01U, 0xDFU, 0xFFU, 0xFFU, 0xFBU, 0x20U, 0x00U, 0x00U, 0x00U, 0x00U, 0x02U, 0xBFU, 0xFFU, 0xFFU, 0xFDU, 0x10U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x9FU, 0xFFU, 0xFFU, 0xFFU, 0xFFU, 0xD0U, 0x00U}, /* 行 49 */
  {0x09U, 0xFFU, 0xFFU, 0xFFU, 0xFFU, 0xFFU, 0xB1U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x4FU, 0xFFU, 0xFFU, 0xFFU, 0xFAU, 0x40U, 0x00U, 0x00U, 0x04U, 0xAFU, 0xFFU, 0xFFU, 0xFFU, 0xF4U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x1BU, 0xFFU, 0xFFU, 0xFFU, 0xFFU, 0xFFU, 0x90U, 0x00U}, /* 行 50 */
  {0x04U, 0xACU, 0xFFU, 0xFFU, 0xFFU, 0xFFU, 0xFBU, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x06U, 0xFFU, 0xFFU, 0xFFU, 0xFFU, 0xFFU, 0xCBU, 0xBCU, 0xFFU, 0xFFU, 0xFFU, 0xFFU, 0xFFU, 0x60U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0xBFU, 0xFFU, 0xFFU, 0xFFU, 0xFFU, 0xCAU, 0x40U, 0x00U}, /* 行 51 */
  {0x00U, 0x00U, 0x15U, 0xCFU, 0xFFU, 0xFFU, 0xFFU, 0x90U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x6FU, 0xFFU, 0xFFU, 0xFFU, 0xFFU, 0xFFU, 0xFFU, 0xFFU, 0xFFU, 0xFFU, 0xFFU, 0xF6U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x09U, 0xFFU, 0xFFU, 0xFFU, 0xFCU, 0x51U, 0x00U, 0x00U, 0x00U}, /* 行 52 */
  {0x00U, 0x00U, 0x00U, 0x06U, 0xEFU, 0xFFU, 0xFFU, 0xF4U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x04U, 0xDFU, 0xFFU, 0xFFU, 0xFFU, 0xFFU, 0xFFU, 0xFFU, 0xFFU, 0xFFU, 0xFDU, 0x40U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x4FU, 0xFFU, 0xFFU, 0xFEU, 0x60U, 0x00U, 0x00U, 0x00U, 0x00U}, /* 行 53 */
  {0x00U, 0x00U, 0x00U, 0x00U, 0x3EU, 0xFFU, 0xFFU, 0xFDU, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x19U, 0xFFU, 0xFFU, 0xFFU, 0xFFU, 0xFFU, 0xFFU, 0xFFU, 0xFFU, 0x91U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0xDFU, 0xFFU, 0xFFU, 0xE3U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U}, /* 行 54 */
  {0x00U, 0x00U, 0x00U, 0x00U, 0x03U, 0xFFU, 0xFFU, 0xFFU, 0x50U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x29U, 0xEFU, 0xFFU, 0xFFU, 0xFFU, 0xFFU, 0xFEU, 0x92U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x05U, 0xFFU, 0xFFU, 0xFFU, 0x30U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U}, /* 行 55 */
  {0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x7FU, 0xFFU, 0xFFU, 0xB0U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x04U, 0x8BU, 0xDDU, 0xDDU, 0xB8U, 0x40U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x0BU, 0xFFU, 0xFFU, 0xF7U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U}, /* 行 56 */
  {0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x0DU, 0xFFU, 0xFFU, 0xF2U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x2FU, 0xFFU, 0xFFU, 0xD0U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U}, /* 行 57 */
  {0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x07U, 0xFFU, 0xFFU, 0xF5U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x5FU, 0xFFU, 0xFFU, 0x70U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U}, /* 行 58 */
  {0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x02U, 0xFFU, 0xFFU, 0xF8U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x8FU, 0xFFU, 0xFFU, 0x20U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U}, /* 行 59 */
  {0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0xEFU, 0xFFU, 0xFAU, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0xAFU, 0xFFU, 0xFEU, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U}, /* 行 60 */
  {0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0xDFU, 0xFFU, 0xFBU, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0xBFU, 0xFFU, 0xFDU, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U}, /* 行 61 */
  {0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0xDFU, 0xFFU, 0xFBU, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0xBFU, 0xFFU, 0xFDU, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U}, /* 行 62 */
  {0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0xEFU, 0xFFU, 0xFBU, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0xBFU, 0xFFU, 0xFEU, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U}, /* 行 63 */
  {0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x02U, 0xFFU, 0xFFU, 0xF9U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x9FU, 0xFFU, 0xFFU, 0x20U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U}, /* 行 64 */
  {0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x06U, 0xFFU, 0xFFU, 0xF6U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x6FU, 0xFFU, 0xFFU, 0x60U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U}, /* 行 65 */
  {0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x0CU, 0xFFU, 0xFFU, 0xFDU, 0x30U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x03U, 0xDFU, 0xFFU, 0xFFU, 0xC0U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U}, /* 行 66 */
  {0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x1EU, 0xFFU, 0xFFU, 0xFFU, 0xE6U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x6EU, 0xFFU, 0xFFU, 0xFFU, 0xE1U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U}, /* 行 67 */
  {0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x02U, 0xEFU, 0xFFU, 0xFFU, 0xFFU, 0xA1U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x03U, 0x7AU, 0xBDU, 0xDBU, 0xA7U, 0x30U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x1AU, 0xFFU, 0xFFU, 0xFFU, 0xFEU, 0x20U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U}, /* 行 68 */
  {0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x2DU, 0xFFU, 0xFFU, 0xFFU, 0xFEU, 0x60U, 0x00U, 0x00U, 0x00U, 0x00U, 0x17U, 0xDFU, 0xFFU, 0xFFU, 0xFFU, 0xFFU, 0xFDU, 0x71U, 0x00U, 0x00U, 0x00U, 0x00U, 0x06U, 0xEFU, 0xFFU, 0xFFU, 0xFFU, 0xD2U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U}, /* 行 69 */
  {0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x01U, 0xCFU, 0xFFU, 0xFFU, 0xFFU, 0xFCU, 0x50U, 0x00U, 0x00U, 0x06U, 0xEFU, 0xFFU, 0xFFU, 0xFFU, 0xFFU, 0xFFU, 0xFFU, 0xFEU, 0x60U, 0x00U, 0x00U, 0x05U, 0xCFU, 0xFFU, 0xFFU, 0xFFU, 0xFCU, 0x10U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U}, /* 行 70 */
  {0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x09U, 0xFFU, 0xFFU, 0xFFU, 0xFFU, 0xFCU, 0x50U, 0x01U, 0xBFU, 0xFFU, 0xFFU, 0xFFU, 0xFFU, 0xFFU, 0xFFU, 0xFFU, 0xFFU, 0xFBU, 0x10U, 0x05U, 0xCFU, 0xFFU, 0xFFU, 0xFFU, 0xFFU, 0x90U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U}, /* 行 71 */
  {0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x5EU, 0xFFU, 0xFFU, 0xFFU, 0xFFU, 0xFEU, 0x9DU, 0xFFU, 0xFFU, 0xFFU, 0xFFU, 0xFFU, 0xFFU, 0xFFU, 0xFFU, 0xFFU, 0xFFU, 0xD9U, 0xEFU, 0xFFU, 0xFFU, 0xFFU, 0xFFU, 0xE5U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U}, /* 行 72 */
  {0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x02U, 0xBFU, 0xFFU, 0xFFU, 0xFFU, 0xFFU, 0xFFU, 0xFFU, 0xFFU, 0xFFU, 0xFFU, 0xDBU, 0xBDU, 0xFFU, 0xFFU, 0xFFU, 0xFFU, 0xFFU, 0xFFU, 0xFFU, 0xFFU, 0xFFU, 0xFBU, 0x20U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U}, /* 行 73 */
  {0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x05U, 0xDFU, 0xFFU, 0xFFU, 0xFFU, 0xFFU, 0xFFU, 0xFFU, 0xFBU, 0x51U, 0x00U, 0x00U, 0x15U, 0xBFU, 0xFFU, 0xFFU, 0xFFU, 0xFFU, 0xFFU, 0xFFU, 0xFDU, 0x50U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U}, /* 行 74 */
  {0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x07U, 0xEFU, 0xFFU, 0xFFU, 0xFFU, 0xFFU, 0xFEU, 0x50U, 0x00U, 0x00U, 0x00U, 0x00U, 0x05U, 0xEFU, 0xFFU, 0xFFU, 0xFFU, 0xFFU, 0xFEU, 0x70U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U}, /* 行 75 */
  {0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x07U, 0xDFU, 0xFFU, 0xFFU, 0xFFU, 0xD2U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x2DU, 0xFFU, 0xFFU, 0xFFU, 0xFDU, 0x70U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U}, /* 行 76 */
  {0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x04U, 0xAEU, 0xFFU, 0xFDU, 0x10U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x01U, 0xDFU, 0xFFU, 0xEAU, 0x40U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U}, /* 行 77 */
  {0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x59U, 0xD4U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x4DU, 0x95U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U}, /* 行 78 */
  {0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U}, /* 行 79 */
  {0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U} /* 行 80 */
};

/* 渐变行缓存：同一屏幕行只计算一次基准量化值和余数，避免逐像素软件除法拖慢整页刷新。 */
static int16_t  s_grad_cache_y = -1; /* 已缓存的屏幕行号，-1 表示尚未计算。 */
static uint8_t  s_grad_r_base;       /* 当前行红色 5 位基准值。 */
static uint8_t  s_grad_g_base;       /* 当前行绿色 6 位基准值。 */
static uint8_t  s_grad_b_base;       /* 当前行蓝色 5 位基准值。 */
static uint16_t s_grad_r_frac32;     /* 当前行红色量化余数 ×32，用于 Bayer 阈值比较。 */
static uint16_t s_grad_g_frac32;     /* 当前行绿色量化余数 ×32。 */
static uint16_t s_grad_b_frac32;     /* 当前行蓝色量化余数 ×32。 */

/**
 * @brief  计算并缓存指定屏幕行的渐变量化基准值和余数。
 * @param  y 屏幕纵坐标，越界时自动限制到首行或末行。
 * @retval 无。
 * @note   每行只做 3 次除法和取模，后续同一行的像素只做比较和位运算，
 *         解决逐像素 6 次除法导致进入齿轮页刷新很慢的问题。
 */
static void UI_GradientPrepareRow(int16_t y)
{
  uint32_t red;   /* 当前行插值后的 8 位红色分量。 */
  uint32_t green; /* 当前行插值后的 8 位绿色分量。 */
  uint32_t blue;  /* 当前行插值后的 8 位蓝色分量。 */
  uint32_t value; /* 分量乘以量化级数后的临时值。 */

  /* 限制坐标可让负坐标文本和超底矩形安全复用同一渐变函数。 */
  if (y < 0) y = 0;
  if (y >= LCD_HEIGHT) y = LCD_HEIGHT - 1;
  if (y == s_grad_cache_y) return; /* 同一行直接复用缓存。 */
  s_grad_cache_y = y;

  /* 三个通道分别线性插值，整数除法只在本行首次取色时执行。 */
  red   = (UI_GRADIENT_BOTTOM_R * (uint32_t)y) / (LCD_HEIGHT - 1U);
  green = (UI_GRADIENT_BOTTOM_G * (uint32_t)y) / (LCD_HEIGHT - 1U);
  blue  = (UI_GRADIENT_BOTTOM_B * (uint32_t)y) / (LCD_HEIGHT - 1U);

  /* 预计算每个通道的基准量化值与余数，余数放大 32 倍供有序抖动比较。 */
  value = red * 31U;
  s_grad_r_base = (uint8_t)(value / 255U);
  s_grad_r_frac32 = (uint16_t)((value % 255U) * 32U);
  value = green * 63U;
  s_grad_g_base = (uint8_t)(value / 255U);
  s_grad_g_frac32 = (uint16_t)((value % 255U) * 32U);
  value = blue * 31U;
  s_grad_b_base = (uint8_t)(value / 255U);
  s_grad_b_frac32 = (uint16_t)((value % 255U) * 32U);
}

/**
 * @brief  按 0~15 透明度混合前景色与背景色（RGB565）。
 * @param  background 背景色。
 * @param  foreground 前景色。
 * @param  alpha 透明度，0=完全背景，15=完全前景。
 * @retval 混合后的 RGB565 颜色。
 */
static uint16_t UI_BlendColor565(uint16_t background, uint16_t foreground, uint8_t alpha)
{
  uint32_t br, bg, bb; /* 背景 R5/G6/B5 分量。 */
  uint32_t fr, fg, fb; /* 前景 R5/G6/B5 分量。 */
  uint32_t r, g, b;    /* 混合结果分量。 */

  if (alpha == 0U) return background;
  if (alpha >= 15U) return foreground;

  br = (background >> 11) & 0x1FU; bg = (background >> 5) & 0x3FU; bb = background & 0x1FU;
  fr = (foreground >> 11) & 0x1FU; fg = (foreground >> 5) & 0x3FU; fb = foreground & 0x1FU;
  r = (br * (15U - alpha) + fr * alpha + 7U) / 15U;
  g = (bg * (15U - alpha) + fg * alpha + 7U) / 15U;
  b = (bb * (15U - alpha) + fb * alpha + 7U) / 15U;
  return (uint16_t)((r << 11) | (g << 5) | b);
}

/**
 * @brief  计算充电页指定屏幕坐标的渐变背景颜色（带 4x4 Bayer 抖动）。
 * @param  x 屏幕横坐标，用于选择抖动矩阵列。
 * @param  y 屏幕纵坐标，越界时自动限制到首行或末行。
 * @retval 从纯黑过渡到深棕色的 RGB565 颜色。
 * @note   使用行缓存和阈值比较代替逐像素除法，既保留平滑抖动效果又保证整页刷新速度。
 */
static uint16_t UI_GradientColorAt(int16_t x, int16_t y)
{
  uint8_t  threshold; /* 当前像素在 Bayer 矩阵中的阈值。 */
  uint16_t dither;    /* 阈值放大后的比较量，等效于 (threshold + 0.5)/16 个 LSB。 */
  uint32_t r5;        /* 抖动后的 5 位红色分量。 */
  uint32_t g6;        /* 抖动后的 6 位绿色分量。 */
  uint32_t b5;        /* 抖动后的 5 位蓝色分量。 */

  if (x < 0) x = 0;               /* 负坐标裁到屏幕最左列。 */
  UI_GradientPrepareRow(y);       /* 确保当前行基准值和余数已缓存。 */

  /* 取当前像素的 Bayer 阈值并换算成无偏的 0.5 LSB 半步比较量。 */
  threshold = UI_Bayer4x4[((uint32_t)(y & 3) << 2) | (uint32_t)(x & 3)];
  dither = (uint16_t)(((uint32_t)threshold * 2U + 1U) * 255U);

  /* 余数加抖动阈值越过 1 个量化步长时进位，实现相邻像素交替取色消除色带。 */
  r5 = (uint32_t)s_grad_r_base + (((uint32_t)s_grad_r_frac32 + dither) >= (32U * 255U));
  g6 = (uint32_t)s_grad_g_base + (((uint32_t)s_grad_g_frac32 + dither) >= (32U * 255U));
  b5 = (uint32_t)s_grad_b_base + (((uint32_t)s_grad_b_frac32 + dither) >= (32U * 255U));

  /* 防御性限幅，避免边界行出现超出通道位宽的进位。 */
  if (r5 > 31U) r5 = 31U;
  if (g6 > 63U) g6 = 63U;
  if (b5 > 31U) b5 = 31U;

  /* 组合成 RGB565 返回。 */
  return (uint16_t)((r5 << 11) | (g6 << 5) | b5);
}

/**
 * @brief  按命令背景模式取像素背景色：详情页为纯黑，其余页面为抖动渐变。
 * @param  x,y 屏幕绝对坐标。
 * @param  flat_bg 非 0 表示纯黑背景，0 表示页面渐变背景。
 * @retval 对应背景的 RGB565 颜色。
 */
static uint16_t UI_BackgroundColorAt(int16_t x, int16_t y, uint8_t flat_bg)
{
  return (flat_bg != 0U) ? 0x0000U : UI_GradientColorAt(x, y);
}

/**
 * @brief  按 0~8 的整数等级缩放 RGB565 颜色。
 * @param  color 原始 RGB565 颜色。
 * @param  brightness 亮度等级，0 为黑色，8 及以上为原色。
 * @retval 调整后的 RGB565 颜色。
 */
static uint16_t UI_FadeColor(uint16_t color, uint8_t brightness)
{
  uint16_t red;   /* 缩放后的 5 位红色通道。 */
  uint16_t green; /* 缩放后的 6 位绿色通道。 */
  uint16_t blue;  /* 缩放后的 5 位蓝色通道。 */

  /* 两个端点直接返回，既节省计算也保证最高亮度与素材原色一致。 */
  if (brightness >= 8U) return color;
  if (brightness == 0U) return 0x0000U;

  /* 分通道乘亮度，避免直接缩放组合值导致相邻颜色通道串色。 */
  red = (uint16_t)((((color >> 11) & 0x1FU) * brightness) / 8U);
  green = (uint16_t)((((color >> 5) & 0x3FU) * brightness) / 8U);
  blue = (uint16_t)(((color & 0x1FU) * brightness) / 8U);
  return (uint16_t)((red << 11) | (green << 5) | blue);
}

/**
 * @brief  用八分圆近似计算像素相对圆心的顺时针整数角度。
 * @param  dx 像素 X 减圆心 X。
 * @param  dy 像素 Y 减圆心 Y，屏幕 Y 轴向下。
 * @retval 0~4095 的角度刻度，顶部为 0，右侧为 1024。
 */
static uint16_t UI_RingPosition(int32_t dx, int32_t dy)
{
  int32_t ax = (dx >= 0) ? dx : -dx; /* X 距离绝对值用于当前八分圆比例计算。 */
  int32_t ay = (dy >= 0) ? dy : -dy; /* Y 距离绝对值用于当前八分圆比例计算。 */

  /* 第一象限上方到右侧，根据长边选择不会溢出的比例方向。 */
  if ((dx >= 0) && (dy < 0))
  {
    if (ay >= ax) return (uint16_t)((ax * 512) / ay);
    return (uint16_t)(1024 - (ay * 512) / ax);
  }
  /* 右下区域从 1024 增长到 2048。 */
  if ((dx >= 0) && (dy >= 0))
  {
    if (ax >= ay) return (uint16_t)(1024 + (ay * 512) / ax);
    return (uint16_t)(2048 - (ax * 512) / ay);
  }
  /* 左下区域从 2048 增长到 3072。 */
  if ((dx < 0) && (dy > 0))
  {
    if (ay >= ax) return (uint16_t)(2048 + (ax * 512) / ay);
    return (uint16_t)(3072 - (ay * 512) / ax);
  }

  /* 左上区域从 3072 增长到一圈的 4096。 */
  if (ax >= ay) return (uint16_t)(3072 + (ay * 512) / ax);
  return (uint16_t)(4096 - (ax * 512) / ay);
}

/**
 * @brief  判断一个像素是否落在圆角矩形内部（含边界），用于圆角描边和胶囊进度条。
 * @param  px,py 待判定像素的屏幕坐标。
 * @param  x,y,width,height 外接矩形。
 * @param  radius 圆角半径，超过短边一半时按短边一半处理。
 * @retval 1 表示在内部，0 表示在外部。
 * @note   采用“把点夹取到内缩核心矩形，再判距角圆心是否超过半径”的整数算法，无浮点和开方。
 */
static uint8_t UI_RoundRectInside(int32_t px, int32_t py, int32_t x, int32_t y,
                                  int32_t width, int32_t height, int32_t radius)
{
  int32_t core_left;   /* 圆角核心区左边界，左侧圆角圆心所在的 X。 */
  int32_t core_right;  /* 圆角核心区右边界，右侧圆角圆心所在的 X。 */
  int32_t core_top;    /* 圆角核心区上边界，上方圆角圆心所在的 Y。 */
  int32_t core_bottom; /* 圆角核心区下边界，下方圆角圆心所在的 Y。 */
  int32_t limit;       /* 半径允许的最大值 = 短边一半。 */
  int32_t dx;          /* 像素到最近角圆心的 X 距离。 */
  int32_t dy;          /* 像素到最近角圆心的 Y 距离。 */

  /* 空矩形没有任何内部像素。 */
  if ((width <= 0) || (height <= 0)) return 0;
  /* 外接矩形之外直接判定为外部，避免后续夹取出现非法区间。 */
  if ((px < x) || (py < y) || (px >= (x + width)) || (py >= (y + height))) return 0;
  /* 无圆角退化为普通矩形。 */
  if (radius <= 0) return 1;

  /* 半径不得超过短边一半，保证核心区不会左右（上下）翻转。 */
  limit = (width < height ? width : height) / 2;
  if (radius > limit) radius = limit;
  if (radius <= 0) return 1;

  core_left = x + radius;           /* 左侧圆角圆心 X。 */
  core_right = x + width - 1 - radius; /* 右侧圆角圆心 X。 */
  core_top = y + radius;            /* 上方圆角圆心 Y。 */
  core_bottom = y + height - 1 - radius; /* 下方圆角圆心 Y。 */
  /* 夹取核心区间，极端小矩形时保证右/下边界不小于左/上边界。 */
  if (core_right < core_left) core_right = core_left;
  if (core_bottom < core_top) core_bottom = core_top;

  /* 把像素坐标夹取到核心矩形，得到最近的圆角圆心。 */
  dx = px;
  if (dx < core_left) dx = core_left;
  else if (dx > core_right) dx = core_right;
  dy = py;
  if (dy < core_top) dy = core_top;
  else if (dy > core_bottom) dy = core_bottom;

  /* 像素到最近角圆心的距离不超过半径即视为在圆角内部。 */
  dx = px - dx;
  dy = py - dy;
  return (uint8_t)(((dx * dx + dy * dy) <= (radius * radius)) ? 1U : 0U);
}

/**
 * @brief  计算 5x7 ASCII 文本按 scale/scale_div 放大后的像素宽度。
 * @param  text 以结束符结尾的字符串。
 * @param  scale 放大分子，必须大于 0。
 * @param  scale_div 放大分母，必须大于 0；1 为整数倍，2 配合 scale=3 实现 1.5 倍。
 * @retval 文本总宽度；无效参数或空字符串返回 0。
 */
uint16_t UI_TextWidthEx(const char *text, uint8_t scale, uint8_t scale_div)
{
  uint16_t length = 0U; /* 字符数量，不包含末尾结束符。 */

  /* 空指针和零倍缩放没有可绘制内容。 */
  if ((text == NULL) || (scale == 0U) || (scale_div == 0U)) return 0U;
  /* 直接扫描字符串；本函数只在入队或居中计算时执行，不访问显示硬件。 */
  while (text[length] != '\0') length++;
  if (length == 0U) return 0U;

  /* 每个字符增加一个间隔列，最后一个字符后不多留间隔。 */
  return (uint16_t)(((length * (UI_ASSET_GLYPH_WIDTH + 1U) - 1U) * scale) / scale_div);
}

/**
 * @brief  计算 5x7 ASCII 文本整数倍放大后的像素宽度。
 * @param  text 以结束符结尾的字符串。
 * @param  scale 整数放大倍数，必须大于 0。
 * @retval 文本总宽度；无效参数或空字符串返回 0。
 */
uint16_t UI_TextWidth(const char *text, uint8_t scale)
{
  return UI_TextWidthEx(text, scale, 1U);
}

/**
 * @brief  清空队列和所有渲染进度，但不修改错误标志。
 * @param  无。
 * @retval 无。
 * @note   阻塞发送全部结束后调用，单行缓冲立即可用于下一批页面。
 */
static void UI_ResetRenderer(void)
{
  /* 队列下标和计数归零，后续新命令从第 0 项重新写入。 */
  s_queue_head = 0U;
  s_queue_tail = 0U;
  s_queue_count = 0U;
  /* 没有命令保留裁剪和扫描线进度。 */
  s_command_active = 0U;
  s_next_y = 0;
}

/**
 * @brief  在总线空闲后终止当前批次并记录需要整页恢复的错误。
 * @param  无。
 * @retval 无。
 */
static void UI_AbortRenderer(void)
{
  /* 放弃未执行命令，防止残缺旧页面继续覆盖后续新页面。 */
  UI_ResetRenderer();
  /* 错误由 AppUI 读取，随后设置 FULL 脏标志重绘最新页面。 */
  s_render_error = 1U;
}

/**
 * @brief  初始化固定命令队列和同步阻塞绘图状态。
 * @param  无。
 * @retval 无。
 */
void UI_DrawInit(void)
{
  /* 上电或 LCD 初始化后没有遗留命令和缓冲占用。 */
  UI_ResetRenderer();
  /* 清除历史错误，允许第一帧正常入队。 */
  s_render_error = 0U;
  /* 队列和 640 字节行缓冲均为静态分配，初始化只输出一次容量信息。 */
  APP_LOG_INFO("[DRAW] init ok, queue=%u line=640B\r\n",
               (unsigned int)UI_DRAW_QUEUE_SIZE);
}

/**
 * @brief  读取并清除一次渲染错误通知。
 * @param  无。
 * @retval 1 表示曾发生 SPI 错误，0 表示没有新错误。
 */
uint8_t UI_DrawTakeError(void)
{
  uint8_t error = s_render_error; /* 先保存事件，再清零，保证同一错误只报告一次。 */

  s_render_error = 0U;
  return error;
}

/**
 * @brief  判断同步命令队列是否全部处理完成。
 * @param  无。
 * @retval 1 表示可提交新页面，0 表示仍有旧命令。
 */
uint8_t UI_DrawIsIdle(void)
{
  /* 阻塞发送不会留下硬件占用，只需检查队列和当前命令状态。 */
  return ((s_queue_count == 0U) && (s_command_active == 0U)) ? 1U : 0U;
}

/**
 * @brief  把一个完整命令值拷贝加入固定队列。
 * @param  command 已填写好的命令描述符。
 * @retval 1 表示接受，0 表示队列已满，调用者必须保留脏标志稍后重试。
 */
static uint8_t UI_QueuePush(const UI_DrawCommand *command)
{
  /* 满队列不覆盖旧命令，否则显示顺序和缓冲区窗口都会失去对应关系。 */
  if (s_queue_count >= UI_DRAW_QUEUE_SIZE)
  {
    /* 队列满属于可恢复背压，保留脏标志后由下一轮重试。 */
    APP_LOG_ERROR("[DRAW] queue full, type=%u count=%u\r\n",
                  (unsigned int)command->type, (unsigned int)s_queue_count);
    return 0U;
  }

  /* 结构体赋值同时复制文本和全部参数，调用返回后局部变量即可失效。 */
  s_command_queue[s_queue_tail] = *command;
  /* 环形推进队尾，到达数组末尾后回到第 0 项。 */
  s_queue_tail++;
  if (s_queue_tail >= UI_DRAW_QUEUE_SIZE) s_queue_tail = 0U;
  s_queue_count++;
  return 1U;
}

/**
 * @brief  队头命令的所有扫描行均已生成后，释放该队列项。
 * @param  无。
 * @retval 无。
 * @note   当前命令所有行均阻塞发送完成后才释放该队列项。
 */
static void UI_QueuePop(void)
{
  /* 防御空队列调用，正常状态机只在计数大于 0 时进入。 */
  if (s_queue_count == 0U) return;

  /* 环形推进队头并减少一项。 */
  s_queue_head++;
  if (s_queue_head >= UI_DRAW_QUEUE_SIZE) s_queue_head = 0U;
  s_queue_count--;
  /* 下一条命令需要重新裁剪和从首行开始。 */
  s_command_active = 0U;
}

/**
 * @brief  将输入字符串复制到命令内部，并始终写入结束符。
 * @param  destination 至少 UI_DRAW_TEXT_CAPACITY 字节的目标数组。
 * @param  source 调用者提供的字符串，可以是即将失效的局部数组。
 * @retval 无。
 */
static void UI_CopyText(char *destination, const char *source)
{
  uint8_t i = 0U; /* 已复制字符数，最多保留容量减一个字符。 */

  /* 过长文本安全截断，当前所有页面字符串均能完整放入 22 字节。 */
  while ((source[i] != '\0') && (i < (UI_DRAW_TEXT_CAPACITY - 1U)))
  {
    destination[i] = source[i];
    i++;
  }
  destination[i] = '\0';
}

/**
 * @brief  入队一个纯色或渐变矩形。
 * @param  type 只能选择 FILL_RECT 或 GRADIENT_RECT。
 * @param  x,y,width,height 矩形位置和尺寸。
 * @param  color 纯色模式的 RGB565 颜色，渐变模式忽略。
 * @retval 1 表示命令已接受或无需绘制，0 表示队列满。
 */
static uint8_t UI_EnqueueRect(UI_CommandType type, int16_t x, int16_t y,
                              uint16_t width, uint16_t height, uint16_t color)
{
  UI_DrawCommand command = {0}; /* 清零可让未使用字段也具有确定值，便于结构体复制。 */

  /* 空矩形不消耗队列项，按已成功处理返回。 */
  if ((width == 0U) || (height == 0U)) return 1U;

  /* 保存矩形命令需要的全部参数，具体裁剪推迟到渲染阶段。 */
  command.type = (uint8_t)type;
  command.x = x;
  command.y = y;
  command.width = width;
  command.height = height;
  command.color1 = color;
  return UI_QueuePush(&command);
}

/**
 * @brief  入队一个充电页渐变矩形。
 * @retval 1 表示接受，0 表示队列满。
 */
uint8_t UI_DrawGradientRect(int16_t x, int16_t y, uint16_t width, uint16_t height)
{
  /* 渐变颜色由每行的绝对 Y 坐标计算，命令本身无需保存颜色。 */
  return UI_EnqueueRect(UI_COMMAND_GRADIENT_RECT, x, y, width, height, 0U);
}

/**
 * @brief  入队一个纯色矩形。
 * @retval 1 表示接受，0 表示队列满。
 */
uint8_t UI_DrawFillRect(int16_t x, int16_t y, uint16_t width, uint16_t height,
                        uint16_t color)
{
  /* 纯色值随命令复制，渲染时不再需要调用者上下文。 */
  return UI_EnqueueRect(UI_COMMAND_FILL_RECT, x, y, width, height, color);
}

/**
 * @brief  入队纯色或渐变背景文本。
 * @param  scale_div 放大分母，1 为整数倍，2 配合 scale=3 实现 1.5 倍。
 * @param  gradient_background 非 0 时逐行使用渐变背景，0 时使用 background。
 * @retval 1 表示接受，0 表示队列满。
 */
static uint8_t UI_DrawTextInternal(int16_t x, int16_t y, const char *text,
                                   uint8_t scale, uint8_t scale_div,
                                   uint16_t foreground, uint16_t background,
                                   uint8_t gradient_background)
{
  UI_DrawCommand command = {0}; /* 文本命令包含自己的字符数组，初始清零保证末尾稳定。 */

  /* 无效文本不消耗队列项，和原同步接口一样直接忽略。 */
  if ((text == NULL) || (text[0] == '\0') || (scale == 0U) || (scale_div == 0U)) return 1U;

  /* 保存位置、字体倍数和两种颜色。 */
  command.type = UI_COMMAND_TEXT;
  command.x = x;
  command.y = y;
  command.scale = scale;
  command.scale_div = scale_div;
  command.color1 = foreground;
  command.color2 = background;
  command.option1 = gradient_background;
  /* 关键生命周期处理：局部 text[] 的内容现在被复制进静态队列项。 */
  UI_CopyText(command.text, text);
  return UI_QueuePush(&command);
}

/**
 * @brief  入队纯色背景文本。
 * @retval 1 表示接受，0 表示队列满。
 */
uint8_t UI_DrawText(int16_t x, int16_t y, const char *text, uint8_t scale,
                    uint16_t foreground, uint16_t background)
{
  return UI_DrawTextInternal(x, y, text, scale, 1U, foreground, background, 0U);
}

/**
 * @brief  入队纯色背景、支持分数倍缩放的文本。
 * @retval 1 表示接受，0 表示队列满。
 */
uint8_t UI_DrawTextEx(int16_t x, int16_t y, const char *text, uint8_t scale,
                      uint8_t scale_div, uint16_t foreground, uint16_t background)
{
  return UI_DrawTextInternal(x, y, text, scale, scale_div, foreground, background, 0U);
}

/**
 * @brief  入队按 scale/scale_div 缩放的渐变背景文本，支持 3/2 等分数倍字号。
 * @retval 1 表示接受，0 表示队列满。
 */
uint8_t UI_DrawTextGradientEx(int16_t x, int16_t y, const char *text,
                              uint8_t scale, uint8_t scale_div, uint16_t foreground)
{
  return UI_DrawTextInternal(x, y, text, scale, scale_div, foreground, 0U, 1U);
}

/**
 * @brief  入队渐变背景文本。
 * @retval 1 表示接受，0 表示队列满。
 */
uint8_t UI_DrawTextGradient(int16_t x, int16_t y, const char *text,
                            uint8_t scale, uint16_t foreground)
{
  return UI_DrawTextGradientEx(x, y, text, scale, 1U, foreground);
}

/**
 * @brief  入队水平居中的单行文本。
 * @retval 1 表示接受，0 表示队列满。
 */
uint8_t UI_DrawTextCenter(int16_t center_x, int16_t y, const char *text,
                          uint8_t scale, uint16_t foreground, uint16_t background)
{
  uint16_t width = UI_TextWidth(text, scale); /* 居中只依赖入队时的字符串内容。 */

  /* 复用普通文本接口，复制后的文本与原局部变量不再有关。 */
  return UI_DrawText((int16_t)(center_x - (int16_t)(width / 2U)), y, text,
                     scale, foreground, background);
}

/**
 * @brief  入队索引图片的最近邻缩放或左侧部分显示命令。
 * @param  source_width 从源图左侧参与映射的列数。
 * @param  output_width,height 目标显示尺寸。
 * @retval 1 表示接受，0 表示队列满。
 */
static uint8_t UI_DrawBitmapScaledPartial(const UI_IndexedImage *image,
                                          int16_t x, int16_t y,
                                          uint16_t source_width,
                                          uint16_t output_width,
                                          uint16_t output_height,
                                          uint16_t background, uint8_t gradient_bg,
                                          uint16_t foreground)
{
  UI_DrawCommand command = {0}; /* 命令保存只读图片指针和全部缩放参数。 */

  /* 图片描述符、像素、调色板或尺寸无效时按空操作处理。 */
  if ((image == NULL) || (image->rows == NULL) || (image->palette == NULL) ||
      (source_width == 0U) || (output_width == 0U) || (output_height == 0U)) return 1U;
  /* 源宽度不能超过图片实际宽度，避免后续读取相邻行或其他资源。 */
  if (source_width > image->width) source_width = image->width;

  command.type = UI_COMMAND_BITMAP_SCALED;
  command.image = image;
  command.x = x;
  command.y = y;
  command.width = output_width;
  command.height = output_height;
  command.source_width = source_width;
  command.color1 = background;
  command.color2 = foreground;  /* option1>=2 时作为非透明笔画的统一前景色。 */
  command.option1 = gradient_bg; /* 0=纯色背景，1=渐变背景，2=4bit渐变+着色，3=1bit渐变+着色。 */
  return UI_QueuePush(&command);
}

/**
 * @brief  入队原尺寸源列区域绘制命令。
 * @param  source_x 源图片起始列。
 * @param  source_width 本次源区域宽度。
 * @param  brightness 0~8 整数亮度。
 * @retval 1 表示接受，0 表示队列满。
 */
uint8_t UI_DrawBitmapRegion(const UI_IndexedImage *image, int16_t x, int16_t y,
                            uint8_t source_x, uint8_t source_width,
                            uint8_t brightness, uint16_t background)
{
  UI_DrawCommand command = {0}; /* 原尺寸命令不需要缩放倍数字段。 */

  /* 拒绝空资源和越过源图右边界的起点。 */
  if ((image == NULL) || (image->rows == NULL) || (image->palette == NULL) ||
      (source_width == 0U) || (source_x >= image->width)) return 1U;
  /* 宽度过大时只保留源图右边界内的列。 */
  if (source_width > (image->width - source_x))
  {
    source_width = (uint8_t)(image->width - source_x);
  }

  command.type = UI_COMMAND_BITMAP_REGION;
  command.image = image;
  command.x = x;
  command.y = y;
  command.width = source_width;
  command.height = image->height;
  command.source_x = source_x;
  command.option1 = brightness;
  command.color1 = background;
  return UI_QueuePush(&command);
}

/**
 * @brief  入队从图片左侧开始的部分显示，并支持整数倍最近邻放大。
 * @retval 1 表示接受，0 表示队列满。
 */
uint8_t UI_DrawBitmapPartial(const UI_IndexedImage *image, int16_t x, int16_t y,
                             uint8_t scale, uint16_t source_width,
                             uint16_t background)
{
  /* 空图片或零倍缩放不生成命令。 */
  if ((image == NULL) || (scale == 0U)) return 1U;
  /* 源宽度限幅后再计算目标宽度，保持与原同步实现一致。 */
  if (source_width > image->width) source_width = image->width;
  return UI_DrawBitmapScaledPartial(image, x, y, source_width,
                                    (uint16_t)(source_width * scale),
                                    (uint16_t)(image->height * scale), background, 0U, 0U);
}

/**
 * @brief  入队完整图片的任意目标尺寸最近邻缩放。
 * @retval 1 表示接受，0 表示队列满。
 */
uint8_t UI_DrawBitmapScaled(const UI_IndexedImage *image, int16_t x, int16_t y,
                            uint16_t output_width, uint16_t output_height,
                            uint16_t background)
{
  if (image == NULL) return 1U;
  return UI_DrawBitmapScaledPartial(image, x, y, image->width,
                                    output_width, output_height, background, 0U, 0U);
}

/**
 * @brief  入队缩放索引图，透明像素逐像素取页面渐变背景（空闲页心宝动画用）。
 * @retval 1 表示接受，0 表示队列满。
 */
uint8_t UI_DrawBitmapScaledGradient(const UI_IndexedImage *image, int16_t x, int16_t y,
                                    uint16_t output_width, uint16_t output_height)
{
  if (image == NULL) return 1U;
  return UI_DrawBitmapScaledPartial(image, x, y, image->width,
                                    output_width, output_height, 0U, 1U, 0U);
}

/**
 * @brief  入队缩放索引图，透明像素取页面渐变背景，非透明笔画统一按前景色着色。
 * @retval 1 表示接受，0 表示队列满。
 */
uint8_t UI_DrawBitmapScaledGradientTint(const UI_IndexedImage *image, int16_t x, int16_t y,
                                        uint16_t output_width, uint16_t output_height,
                                        uint16_t foreground)
{
  if (image == NULL) return 1U;
  /* option1=3 表示 1 位二值位图（每字节 8 像素，中文点阵专用），
   * 透明位取渐变背景、笔画位统一用 foreground 着色。 */
  return UI_DrawBitmapScaledPartial(image, x, y, image->width,
                                    output_width, output_height, 0U, 3U, foreground);
}

/**
 * @brief  入队一张完整索引图片的整数倍绘制。
 * @retval 1 表示接受，0 表示队列满。
 */
uint8_t UI_DrawBitmap(const UI_IndexedImage *image, int16_t x, int16_t y,
                      uint8_t scale, uint16_t background)
{
  if (image == NULL) return 1U;
  return UI_DrawBitmapPartial(image, x, y, scale, image->width, background);
}

/**
 * @brief  入队整数近似功率圆环。
 * @retval 1 表示接受，0 表示队列满。
 */
uint8_t UI_DrawPowerRing(int16_t center_x, int16_t center_y,
                         uint16_t outer_radius, uint16_t inner_radius,
                         uint8_t percent, uint16_t active_color,
                         uint16_t track_color, uint16_t background)
{
  UI_DrawCommand command = {0}; /* 圆环所有颜色和半径均按值保存。 */

  /* 半径关系无效时没有可绘制环带。 */
  if ((outer_radius == 0U) || (inner_radius >= outer_radius)) return 1U;
  /* 百分比在入队时限幅，渲染阶段不再依赖外部状态。 */
  if (percent > 100U) percent = 100U;

  command.type = UI_COMMAND_POWER_RING;
  command.x = center_x;
  command.y = center_y;
  command.width = outer_radius;
  command.height = inner_radius;
  command.option1 = percent;
  command.color1 = active_color;
  command.color2 = track_color;
  command.color3 = background;
  return UI_QueuePush(&command);
}

/**
 * @brief  入队实心圆，圆形外像素使用页面渐变背景。
 * @retval 1 表示接受，0 表示队列满。
 */
uint8_t UI_DrawFillCircle(int16_t center_x, int16_t center_y, uint16_t radius,
                          uint16_t color)
{
  UI_DrawCommand command = {0}; /* 圆只依赖圆心、半径和填充色。 */

  /* 零半径没有可绘制像素。 */
  if (radius == 0U) return 1U;

  command.type = UI_COMMAND_FILL_CIRCLE;
  command.x = center_x;
  command.y = center_y;
  command.width = radius;
  command.color1 = color;
  return UI_QueuePush(&command);
}

/**
 * @brief  入队一个代码绘制的空心齿轮图标（6 个半圆缺口描边轮廓 + 空心轴孔圆环）。
 * @param  center_x,center_y 齿轮圆心屏幕坐标。
 * @param  radius 齿轮外轮廓半径，建议 40（整体直径约 80 像素）。
 * @param  color RGB565 齿轮橙色线条颜色。
 * @retval 1 表示命令已接受，0 表示队列满或半径无效。
 * @note   渲染时读取 81x81 齿轮透明度掩码，按 alpha 把橙色与抖动渐变背景混合，
 *         描边带内外和轴孔全部镂空露出背景，形状与参考 UI 的空心描边齿轮一致。
 */
uint8_t UI_DrawGearIcon(int16_t center_x, int16_t center_y, uint16_t radius,
                        uint16_t color)
{
  UI_DrawCommand command = {0}; /* 齿轮命令只保存圆心、外半径和颜色。 */

  /* 半径过小无法形成有效齿轮。 */
  if (radius < 8U) return 1U;

  command.type = UI_COMMAND_GEAR_ICON;
  command.x = center_x;
  command.y = center_y;
  command.width = radius;
  command.color1 = color;
  return UI_QueuePush(&command);
}

/**
 * @brief  入队圆角矩形描边，框内外均使用页面渐变背景。
 * @retval 1 表示接受，0 表示队列满。
 */
uint8_t UI_DrawRoundRectOutline(int16_t x, int16_t y, uint16_t width,
                                uint16_t height, uint16_t radius,
                                uint16_t thickness, uint16_t color)
{
  UI_DrawCommand command = {0}; /* 位置、圆角、线宽和颜色均按值保存。 */

  /* 空尺寸不消耗队列项。 */
  if ((width == 0U) || (height == 0U)) return 1U;
  /* 线宽至少 1 像素，避免生成空描边。 */
  if (thickness == 0U) thickness = 1U;

  command.type = UI_COMMAND_ROUND_RECT;
  command.x = x;
  command.y = y;
  command.width = width;
  command.height = height;
  command.color1 = color;
  command.source_x = (uint8_t)((radius > 255U) ? 255U : radius);      /* 圆角半径复用 source_x 保存。 */
  command.option1 = (uint8_t)((thickness > 255U) ? 255U : thickness); /* 线宽复用 option1 保存。 */
  return UI_QueuePush(&command);
}

/**
 * @brief  入队"仅描边带"圆角矩形：只改写描边像素，绝不覆盖框内文字与背景。
 * @param  x,y 左上角坐标。
 * @param  width,height 外轮廓尺寸。
 * @param  radius 圆角半径。
 * @param  thickness 描边线宽，至少为 1。
 * @param  color 描边色（restore_gradient=0 时生效）。
 * @param  restore_gradient 非 0 时描边带逐像素恢复页面渐变背景，用于擦除旧选中框。
 * @retval 1 表示命令已接受，0 表示队列满。
 * @note   与 UI_DrawRoundRectOutline() 使用完全相同的 UI_RoundRectInside() 判据，
 *         因此旧框恢复与新框绘制逐像素对齐，不会留下毛刺或残边。
 */
uint8_t UI_DrawRoundRectStroke(int16_t x, int16_t y, uint16_t width,
                               uint16_t height, uint16_t radius,
                               uint16_t thickness, uint16_t color,
                               uint8_t restore_gradient)
{
  UI_DrawCommand command = {0}; /* 位置、圆角、线宽和颜色均按值保存。 */

  /* 空尺寸不消耗队列项。 */
  if ((width == 0U) || (height == 0U)) return 1U;
  /* 线宽至少 1 像素，避免生成空描边。 */
  if (thickness == 0U) thickness = 1U;

  command.type = UI_COMMAND_ROUND_RECT_EDGE;
  command.x = x;
  command.y = y;
  command.width = width;
  command.height = height;
  command.color1 = color;
  command.color2 = (uint16_t)((restore_gradient != 0U) ? 1U : 0U);
  command.source_x = (uint8_t)((radius > 255U) ? 255U : radius);      /* 圆角半径复用 source_x。 */
  command.option1 = (uint8_t)((thickness > 255U) ? 255U : thickness); /* 线宽复用 option1。 */
  return UI_QueuePush(&command);
}

/**
 * @brief  入队两端半圆的进度条，轨道外像素使用页面渐变背景。
 * @retval 1 表示接受，0 表示队列满。
 */
uint8_t UI_DrawRoundBar(int16_t x, int16_t y, uint16_t width, uint16_t height,
                        uint8_t percent, uint16_t fill_color, uint16_t track_color)
{
  UI_DrawCommand command = {0}; /* 进度百分比在入队时限幅，渲染阶段不再依赖外部状态。 */

  /* 空尺寸不消耗队列项。 */
  if ((width == 0U) || (height == 0U)) return 1U;
  /* 百分比限制在 0~100，防止填充段超出轨道。 */
  if (percent > 100U) percent = 100U;

  command.type = UI_COMMAND_ROUND_BAR;
  command.x = x;
  command.y = y;
  command.width = width;
  command.height = height;
  command.color1 = fill_color;
  command.color2 = track_color;
  command.option1 = percent;
  return UI_QueuePush(&command);
}

/**
 * @brief  入队功率圆环，环外与中心孔改用页面渐变背景。
 * @retval 1 表示接受，0 表示队列满。
 */
uint8_t UI_DrawPowerRingGradient(int16_t center_x, int16_t center_y,
                                 uint16_t outer_radius, uint16_t inner_radius,
                                 uint8_t percent, uint16_t active_color,
                                 uint16_t track_color)
{
  UI_DrawCommand command = {0}; /* 复用圆环渲染，仅把背景切换为逐行渐变。 */

  /* 半径关系无效时没有可绘制环带。 */
  if ((outer_radius == 0U) || (inner_radius >= outer_radius)) return 1U;
  /* 百分比在入队时限幅。 */
  if (percent > 100U) percent = 100U;

  command.type = UI_COMMAND_POWER_RING;
  command.x = center_x;
  command.y = center_y;
  command.width = outer_radius;
  command.height = inner_radius;
  command.option1 = percent;
  command.color1 = active_color;
  command.color2 = track_color;
  command.source_x = 1U; /* 非 0：渲染时环外与中心孔使用页面渐变背景。 */
  return UI_QueuePush(&command);
}

/**
 * @brief  入队详情页实心圆（端口徽标），圆外使用页面渐变背景。
 * @retval 1 表示命令已接受，0 表示队列满。
 */
uint8_t UI_DrawDetailCircle(int16_t center_x, int16_t center_y,
                            uint16_t radius, uint16_t color)
{
  UI_DrawCommand command = {0};

  if (radius == 0U) return 1U;
  command.type = UI_COMMAND_FILL_CIRCLE;
  command.x = center_x;
  command.y = center_y;
  command.width = radius;
  command.color1 = color;
  command.flat_bg = 0U; /* 页面统一渐变背景。 */
  return UI_QueuePush(&command);
}

/**
 * @brief  入队详情页圆角矩形描边（充电时长框、协议框），框内外使用页面渐变背景。
 * @retval 1 表示命令已接受，0 表示队列满。
 */
uint8_t UI_DrawDetailRoundRect(int16_t x, int16_t y, uint16_t width,
                               uint16_t height, uint16_t radius,
                               uint16_t thickness, uint16_t color)
{
  UI_DrawCommand command = {0};

  if ((width == 0U) || (height == 0U)) return 1U;
  if (thickness == 0U) thickness = 1U;
  command.type = UI_COMMAND_ROUND_RECT;
  command.x = x;
  command.y = y;
  command.width = width;
  command.height = height;
  command.color1 = color;
  command.source_x = (uint8_t)((radius > 255U) ? 255U : radius);
  command.option1 = (uint8_t)((thickness > 255U) ? 255U : thickness);
  command.flat_bg = 0U;
  return UI_QueuePush(&command);
}

/**
 * @brief  入队详情页功率圆环：整圈橙色底 + 从 3 点钟顺时针增长的白色功率弧。
 * @param  percent 实际输出功率占该口最大功率的百分比，0~100。
 * @param  ring_color 整圈橙色底颜色。
 * @param  arc_color  白色功率弧颜色。
 * @retval 1 表示命令已接受，0 表示队列满。
 * @note   白色弧满量程 210 度，与「分组 10」设计稿一致；环外与中心孔使用页面渐变背景。
 */
uint8_t UI_DrawDetailRing(int16_t center_x, int16_t center_y,
                          uint16_t outer_radius, uint16_t inner_radius,
                          uint8_t percent, uint16_t ring_color,
                          uint16_t arc_color)
{
  UI_DrawCommand command = {0};

  if ((outer_radius == 0U) || (inner_radius >= outer_radius)) return 1U;
  if (percent > 100U) percent = 100U;
  command.type = UI_COMMAND_DETAIL_RING;
  command.x = center_x;
  command.y = center_y;
  command.width = outer_radius;
  command.height = inner_radius;
  command.color1 = ring_color;
  command.color2 = arc_color;
  command.option1 = percent;
  command.flat_bg = 0U;
  return UI_QueuePush(&command);
}

/**
 * @brief  入队详情页仅白色功率弧带刷新命令：只改写弧带像素，圆心数字与橙色底环完全不动。
 * @param  center_x,center_y 圆环圆心屏幕坐标。
 * @param  outer_radius      橙色底环外半径，白色弧带为 (outer_radius-8)..(outer_radius-4)。
 * @param  percent           实际输出功率占比 0..100，决定 3 点钟顺时针弧长（满量程 210 度）。
 * @param  ring_color        弧带中未点亮部分恢复的橙色底环颜色。
 * @param  arc_color         点亮的白色弧颜色。
 * @retval 1 表示命令已接受，0 表示队列满。
 */
uint8_t UI_DrawDetailArc(int16_t center_x, int16_t center_y,
                         uint16_t outer_radius, uint8_t percent,
                         uint16_t ring_color, uint16_t arc_color)
{
  UI_DrawCommand command = {0};

  if ((outer_radius < 9U) || (percent > 100U)) return 1U;
  command.type = UI_COMMAND_DETAIL_ARC;
  command.x = center_x;
  command.y = center_y;
  command.width = outer_radius;
  command.option1 = percent;
  command.color1 = ring_color;
  command.color2 = arc_color;
  return UI_QueuePush(&command);
}

/**
 * @brief  判断屏幕像素是否落在圆角矩形描边带内，判据与 UI_COMMAND_ROUND_RECT 完全一致。
 * @param  px,py 屏幕绝对坐标。
 * @param  command 仅描边带命令，参数保存在通用字段中。
 * @retval 1 命中描边带，0 位于框外或框内。
 */
static uint8_t UI_RoundRectEdgePixel(int32_t px, int32_t py,
                                     const UI_DrawCommand *command)
{
  int32_t thickness = (int32_t)command->option1; /* 描边线宽。 */
  int32_t radius = (int32_t)command->source_x;   /* 外轮廓圆角半径。 */
  int32_t inner_radius = (radius > thickness) ? (radius - thickness) : 0; /* 内缩圆角。 */
  int32_t inner_width = (int32_t)command->width - thickness * 2;  /* 内缩矩形宽。 */
  int32_t inner_height = (int32_t)command->height - thickness * 2;/* 内缩矩形高。 */
  uint8_t inside_inner = 0U; /* 是否命中内缩区域。 */

  /* 先落在外轮廓内，再排除内缩区域，剩下的一圈就是描边带。 */
  if (UI_RoundRectInside(px, py, command->x, command->y, (int32_t)command->width,
                         (int32_t)command->height, radius) == 0U)
  {
    return 0U;
  }
  if ((inner_width > 0) && (inner_height > 0))
  {
    inside_inner = UI_RoundRectInside(px, py, command->x + thickness,
                                      command->y + thickness, inner_width,
                                      inner_height, inner_radius);
  }
  return (inside_inner == 0U) ? 1U : 0U;
}

/**
 * @brief  按行分段发送圆角矩形描边带，非描边像素一个字节都不改写。
 * @param  command 当前队头仅描边带命令。
 * @retval HAL_OK 表示全部描边像素发送完成，其他值表示 SPI/窗口错误。
 * @note   每行描边带通常只有左右两段，因此每段各自开一个单行窗口；
 *         这样文字、图标和渐变背景完全保留，不会因整块重绘产生闪烁。
 */
static HAL_StatusTypeDef UI_DrawRoundRectEdgeCommand(const UI_DrawCommand *command)
{
  uint8_t restore_bg = (command->color2 != 0U) ? 1U : 0U; /* 非 0 时恢复页面渐变背景。 */

  /* 逐行推进到裁剪区域末尾，s_next_y 由 UI_PrepareCommand() 初始化。 */
  while (s_next_y <= s_active_area.y2)
  {
    int16_t py = s_next_y;       /* 当前屏幕行。 */
    int32_t px = s_active_area.x1; /* 当前行扫描列。 */

    while (px <= s_active_area.x2)
    {
      int32_t seg_start;      /* 当前连续描边段起点 X。 */
      uint16_t seg_len;       /* 当前连续描边段像素数。 */
      HAL_StatusTypeDef status; /* 开窗与像素发送结果。 */

      /* 跳过非描边像素，不触碰框内文字与背景。 */
      while (px <= s_active_area.x2)
      {
        if (UI_RoundRectEdgePixel(px, py, command) != 0U) break;
        px++;
      }
      if (px > s_active_area.x2) break; /* 本行已无描边像素。 */

      /* 收集本行一段连续描边像素到行缓冲，段宽不超过选项框宽度，远小于缓冲容量。 */
      seg_start = px;
      seg_len = 0U;
      while ((px <= s_active_area.x2) &&
             (UI_RoundRectEdgePixel(px, py, command) != 0U))
      {
        s_line_buf[seg_len] = (restore_bg != 0U) ?
          UI_GradientColorAt((int16_t)px, py) : command->color1;
        seg_len++;
        px++;
      }

      /* 只为这一段描边开单行窗口，发送后立即释放 CS。 */
      status = lcd_draw_area_begin((uint16_t)seg_start, (uint16_t)py,
                                   (uint16_t)(px - 1), (uint16_t)py);
      if (status != HAL_OK) return status;
      status = lcd_write_pixels_blocking(s_line_buf, seg_len);
      lcd_draw_area_end();
      if (status != HAL_OK) return status;
    }
    s_next_y++;
  }
  return HAL_OK;
}

/**
 * @brief  判断像素是否属于详情页白色功率弧带，并返回该像素应写的颜色。
 * @param  px,py    屏幕绝对坐标。
 * @param  command  当前队头仅弧带命令。
 * @param  color    命中的像素颜色输出（白色弧或橙色底环）。
 * @retval 1 表示像素落在弧带内需要改写，0 表示弧带外必须保持原样。
 * @note   几何判据与 UI_COMMAND_DETAIL_RING 的白色弧完全一致，保证局部刷新无接缝。
 */
static uint8_t UI_DetailArcPixelColor(int32_t px, int32_t py,
                                      const UI_DrawCommand *command,
                                      uint16_t *color)
{
  int32_t dx = px - command->x;
  int32_t dy = py - command->y;
  uint32_t distance_squared = (uint32_t)(dx * dx + dy * dy);
  uint32_t arc_outer = command->width - 4U;
  uint32_t arc_inner = command->width - 8U;
  uint32_t arc_threshold;

  if ((distance_squared > (arc_outer * arc_outer)) ||
      (distance_squared < (arc_inner * arc_inner)))
  {
    return 0U; /* 弧带外一个字节都不改写。 */
  }

  /* 满量程 210 度 = 4096 * 210 / 360 = 2390，与整圈绘制保持同一算法。 */
  arc_threshold = ((uint32_t)command->option1 * 2390U) / 100U;
  if (arc_threshold > 0U)
  {
    uint32_t pos = UI_RingPosition(dx, dy); /* 0=12点，顺时针 0~4095。 */
    uint32_t rel = (pos >= 1024U) ? (pos - 1024U) : (pos + 4096U - 1024U); /* 0=3点。 */
    if (rel < arc_threshold)
    {
      *color = command->color2; /* 点亮：白色实际功率弧。 */
      return 1U;
    }
  }
  *color = command->color1; /* 熄灭：恢复橙色底环色。 */
  return 1U;
}

/**
 * @brief  按行分段发送详情页功率弧带，非弧带像素一个字节都不改写。
 * @param  command 当前队头仅弧带命令。
 * @retval HAL_OK 表示全部弧带像素发送完成，其他值表示 SPI/窗口错误。
 * @note   圆心最大功率数字、橙色底环其余区域与渐变背景完全保留，不会因功率变化整圈重绘。
 */
static HAL_StatusTypeDef UI_DrawDetailArcCommand(const UI_DrawCommand *command)
{
  /* 逐行推进到裁剪区域末尾，s_next_y 由 UI_PrepareCommand() 初始化。 */
  while (s_next_y <= s_active_area.y2)
  {
    int16_t py = s_next_y;          /* 当前屏幕行。 */
    int32_t px = s_active_area.x1;  /* 当前行扫描列。 */

    while (px <= s_active_area.x2)
    {
      int32_t seg_start;            /* 当前连续弧带段起点 X。 */
      uint16_t seg_len;             /* 当前连续弧带段像素数。 */
      uint16_t color = 0U;          /* 本段像素颜色（同一段内连续变化时分多段）。 */
      HAL_StatusTypeDef status;     /* 开窗与像素发送结果。 */

      /* 跳过弧带外像素，圆心数字与橙色环其余部分完全不动。 */
      while (px <= s_active_area.x2)
      {
        if (UI_DetailArcPixelColor(px, py, command, &color) != 0U) break;
        px++;
      }
      if (px > s_active_area.x2) break; /* 本行已无弧带像素。 */

      /* 收集同色连续弧带段；弧带每行最多 2 段，宽度远小于行缓冲容量。 */
      seg_start = px;
      seg_len = 0U;
      while ((px <= s_active_area.x2) &&
             (UI_DetailArcPixelColor(px, py, command, &color) != 0U) &&
             (seg_len == 0U || color == s_line_buf[seg_len - 1U]))
      {
        s_line_buf[seg_len] = color;
        seg_len++;
        px++;
      }

      /* 只为这一段弧带开单行窗口，发送后立即释放 CS。 */
      status = lcd_draw_area_begin((uint16_t)seg_start, (uint16_t)py,
                                   (uint16_t)(px - 1), (uint16_t)py);
      if (status != HAL_OK) return status;
      status = lcd_write_pixels_blocking(s_line_buf, seg_len);
      lcd_draw_area_end();
      if (status != HAL_OK) return status;
    }
    s_next_y++;
  }
  return HAL_OK;
}

/**
 * @brief  为队头命令计算可见区域并初始化续绘行号。
 * @param  无。
 * @retval 1 表示命令已可逐行生成，0 表示无效或完全不可见，可直接出队。
 */
static uint8_t UI_PrepareCommand(void)
{
  const UI_DrawCommand *command = &s_command_queue[s_queue_head]; /* 队头在处理完成前保持稳定。 */
  uint8_t visible = 0U; /* UI_ClipRect 的统一返回值。 */

  /* 根据命令类型得到原始矩形，再统一裁剪到屏幕。 */
  switch ((UI_CommandType)command->type)
  {
    case UI_COMMAND_FILL_RECT:
    case UI_COMMAND_GRADIENT_RECT:
      /* 这两类命令直接保存输出矩形。 */
      visible = UI_ClipRect(command->x, command->y, command->width,
                            command->height, &s_active_area);
      break;

    case UI_COMMAND_TEXT:
      /* 文本尺寸由入队时复制的字符串和缩放分子/分母重新计算。 */
      visible = UI_ClipRect(command->x, command->y,
                            UI_TextWidthEx(command->text, command->scale, command->scale_div),
                            (uint16_t)((UI_ASSET_GLYPH_HEIGHT * command->scale) / command->scale_div),
                            &s_active_area);
      break;

    case UI_COMMAND_BITMAP_SCALED:
      /* 缩放命令使用目标输出尺寸裁剪，源行和源列在每像素映射时计算。 */
      if ((command->image != NULL) && (command->image->rows != NULL) &&
          (command->image->palette != NULL) && (command->source_width > 0U))
      {
        visible = UI_ClipRect(command->x, command->y, command->width,
                              command->height, &s_active_area);
      }
      break;

    case UI_COMMAND_BITMAP_REGION:
      /* 原尺寸区域的输出宽高就是源区域宽高。 */
      if ((command->image != NULL) && (command->image->rows != NULL) &&
          (command->image->palette != NULL))
      {
        visible = UI_ClipRect(command->x, command->y, command->width,
                              command->height, &s_active_area);
      }
      break;

    case UI_COMMAND_DETAIL_RING:
    case UI_COMMAND_POWER_RING:
      /* 圆环外接正方形边长为 2*外半径+1，裁剪后仍保留圆心参数。 */
      visible = UI_ClipRect((int16_t)(command->x - command->width),
                            (int16_t)(command->y - command->width),
                            (uint16_t)(command->width * 2U + 1U),
                            (uint16_t)(command->width * 2U + 1U),
                            &s_active_area);
      break;

    case UI_COMMAND_DETAIL_ARC:
      /* 仅弧带外接正方形，白色弧外半径 = 外半径 - 4。 */
      visible = UI_ClipRect((int16_t)(command->x - (command->width - 4U)),
                            (int16_t)(command->y - (command->width - 4U)),
                            (uint16_t)((command->width - 4U) * 2U + 1U),
                            (uint16_t)((command->width - 4U) * 2U + 1U),
                            &s_active_area);
      break;

    case UI_COMMAND_FILL_CIRCLE:
      /* 实心圆外接正方形边长同为 2*半径+1。 */
      visible = UI_ClipRect((int16_t)(command->x - command->width),
                            (int16_t)(command->y - command->width),
                            (uint16_t)(command->width * 2U + 1U),
                            (uint16_t)(command->width * 2U + 1U),
                            &s_active_area);
      break;

    case UI_COMMAND_GEAR_ICON:
      /* 齿轮外接正方形边长为 2*外轮廓半径+1。 */
      visible = UI_ClipRect((int16_t)(command->x - command->width),
                            (int16_t)(command->y - command->width),
                            (uint16_t)(command->width * 2U + 1U),
                            (uint16_t)(command->width * 2U + 1U),
                            &s_active_area);
      break;

    case UI_COMMAND_ROUND_RECT:
    case UI_COMMAND_ROUND_RECT_EDGE:
    case UI_COMMAND_ROUND_BAR:
      /* 圆角矩形、仅描边带和胶囊进度条直接按外接矩形裁剪。 */
      visible = UI_ClipRect(command->x, command->y, command->width,
                            command->height, &s_active_area);
      break;

    default:
      /* 未知命令不访问任何参数，直接由调用者出队以恢复状态机。 */
      visible = 0U;
      break;
  }

  /* 可见命令从裁剪后的第一条行开始，后续每次只推进一行。 */
  if (visible != 0U)
  {
    s_next_y = s_active_area.y1;
    s_command_active = 1U;
    return 1U;
  }
  return 0U;
}

/**
 * @brief  为当前命令生成一条扫描线到指定静态缓冲。
 * @param  command 当前队头命令。
 * @param  buffer 至少 LCD_WIDTH 个 uint16_t 的空闲行缓冲。
 * @retval 无。
 */
static void UI_GenerateLine(const UI_DrawCommand *command, uint16_t *buffer)
{
  uint16_t draw_width = (uint16_t)(s_active_area.x2 - s_active_area.x1 + 1); /* 本行有效像素数。 */
  uint16_t column; /* 当前屏幕行内的像素下标。 */
  uint16_t i;      /* 渐变抖动 4 像素周期计算下标。 */

  /* 每种控件只生成当前一行，避免等待整页或整块区域完成。 */
  switch ((UI_CommandType)command->type)
  {
    case UI_COMMAND_FILL_RECT:
      /* 纯色矩形当前行的所有像素都使用同一个 RGB565 值。 */
      for (column = 0U; column < draw_width; column++) buffer[column] = command->color1;
      break;

    case UI_COMMAND_GRADIENT_RECT:
    {
      uint16_t pattern[4]; /* Bayer 4x4 抖动按列周期 4 重复，每行只需计算 4 个颜色。 */
      uint16_t phase;      /* 当前裁剪区起始 X 的抖动相位，保证局部刷新与整页一致。 */

      for (i = 0U; i < 4U; i++)
      {
        pattern[i] = UI_GradientColorAt((int16_t)i, s_next_y);
      }
      phase = (uint16_t)((uint32_t)s_active_area.x1 & 3U);
      for (column = 0U; column < draw_width; column++)
      {
        buffer[column] = pattern[(phase + column) & 3U];
      }
      break;
    }

    case UI_COMMAND_TEXT:
    {
      uint16_t source_y = (uint16_t)(s_next_y - command->y); /* 当前行在放大文本中的 Y。 */
      uint16_t glyph_width = (uint16_t)((UI_ASSET_GLYPH_WIDTH * command->scale) /
                                        command->scale_div); /* 单个字形的目标宽度。 */
      uint16_t glyph_height = (uint16_t)((UI_ASSET_GLYPH_HEIGHT * command->scale) /
                                         command->scale_div); /* 单个字形的目标高度。 */
      uint16_t cell_width = (uint16_t)(((UI_ASSET_GLYPH_WIDTH + 1U) * command->scale) /
                                       command->scale_div); /* 含间隔列的字符单元宽度。 */

      for (column = 0U; column < draw_width; column++)
      {
        int16_t screen_x = (int16_t)(s_active_area.x1 + column); /* 当前像素屏幕 X。 */
        uint16_t source_x = (uint16_t)(screen_x - command->x); /* 相对文本起点的 X。 */
        uint16_t char_index = (uint16_t)(source_x / cell_width); /* 字符下标。 */
        uint16_t cell_x = (uint16_t)(source_x % cell_width); /* 字符及间隔内 X。 */
        /* 渐变背景逐像素取色，与整页背景保持同一抖动规律。 */
        uint16_t color = (command->option1 != 0U) ?
                         UI_GradientColorAt(screen_x, s_next_y) : command->color2;

        /* 字符间隔列不查字库，直接保留背景色；字形内按最近邻映射到 5x7 字模。 */
        if (cell_x < glyph_width)
        {
          const uint8_t *glyph = UI_AssetGetGlyph(command->text[char_index]);
          uint8_t glyph_x = (uint8_t)((cell_x * UI_ASSET_GLYPH_WIDTH) / glyph_width);
          uint8_t glyph_y = (uint8_t)((source_y * UI_ASSET_GLYPH_HEIGHT) / glyph_height);
          if ((glyph[glyph_x] & (uint8_t)(1U << glyph_y)) != 0U) color = command->color1;
        }
        buffer[column] = color;
      }
      break;
    }

    case UI_COMMAND_BITMAP_SCALED:
    {
      const UI_IndexedImage *image = command->image; /* 资源始终为静态只读描述符。 */
      uint16_t source_y = (uint16_t)(((uint32_t)(s_next_y - command->y) * image->height) /
                                     command->height);
      const uint8_t *source_row = (const uint8_t *)&image->rows[source_y * image->stride]; /* 每行只计算一次源行首地址。 */
      /* 首列保留一次精确除法，后续列用余数累加得到完全相同的最近邻映射。 */
      uint32_t source_numerator = (uint32_t)(s_active_area.x1 - command->x) *
                                  command->source_width;
      uint16_t source_x = (uint16_t)(source_numerator / command->width);
      uint16_t source_fraction = (uint16_t)(source_numerator -
                                            (uint32_t)source_x * command->width);

      for (column = 0U; column < draw_width; column++)
      {
        uint8_t index;
        /* option1=3 时按 1 位二值解包（bit7 为最左像素），其余按 4 位索引解包。 */
        if (command->option1 == 3U)
        {
          uint8_t bits = source_row[source_x >> 3]; /* 每字节 8 像素，直接读当前源行。 */
          index = (uint8_t)((bits >> (7U - (source_x & 7U))) & 1U);
        }
        else
        {
          uint8_t packed = source_row[source_x >> 1]; /* 4 位索引：每字节 2 像素。 */
          index = ((source_x & 1U) == 0U) ?
                  (uint8_t)(packed >> 4) : (uint8_t)(packed & 0x0FU);
        }
        /* option1 非 0 时透明像素按屏幕坐标取页面渐变背景，否则用纯色背景；
         * option1>=2 时非透明笔画统一使用 color2 前景色，便于中文位图复用灰度/警示色。 */
        uint16_t background = (command->option1 != 0U) ?
                              UI_GradientColorAt((int16_t)(s_active_area.x1 + column),
                                                 s_next_y) : command->color1;
        buffer[column] = (index == image->transparent) ?
                         background : ((command->option1 >= 2U) ?
                                       command->color2 : image->palette[index]);

        /* floor((x+1)*源宽/目标宽) 等价于累加源宽后按目标宽进位，无逐像素除法。 */
        source_fraction += command->source_width;
        while (source_fraction >= command->width)
        {
          source_fraction -= command->width;
          source_x++;
        }
      }
      break;
    }

    case UI_COMMAND_BITMAP_REGION:
    {
      const UI_IndexedImage *image = command->image;
      uint16_t source_y = (uint16_t)(s_next_y - command->y); /* 原尺寸时屏幕行直接对应源行。 */

      for (column = 0U; column < draw_width; column++)
      {
        uint16_t source_column = (uint16_t)(command->source_x + s_active_area.x1 +
                                            column - command->x);
        uint8_t packed = (uint8_t)image->rows[source_y * image->stride +
                                             (source_column >> 1)];
        uint8_t index = ((source_column & 1U) == 0U) ?
                        (uint8_t)(packed >> 4) : (uint8_t)(packed & 0x0FU);
        buffer[column] = (index == image->transparent) ? command->color1 :
                         UI_FadeColor(image->palette[index], command->option1);
      }
      break;
    }

    case UI_COMMAND_POWER_RING:
    {
      int32_t dy = (int32_t)s_next_y - command->y; /* 当前行相对圆心的 Y。 */
      uint32_t outer_squared = (uint32_t)command->width * command->width;
      uint32_t inner_squared = (uint32_t)command->height * command->height;
      uint32_t threshold = ((uint32_t)command->option1 * UI_RING_FULL_SCALE) / 100U;

      for (column = 0U; column < draw_width; column++)
      {
        int32_t px = (int32_t)s_active_area.x1 + column;
        int32_t dx = px - command->x;
        uint32_t distance_squared = (uint32_t)(dx * dx + dy * dy);
        /* flat_bg 非 0 时环外与中心孔用纯黑；否则按 source_x 选渐变或纯色背景。 */
        uint16_t color = (command->flat_bg != 0U) ? 0x0000U :
                         ((command->source_x != 0U) ?
                          UI_GradientColorAt((int16_t)px, s_next_y) : command->color3);

        /* 半径平方筛选环带，再按整数角度决定活动色或轨道色。 */
        if ((distance_squared <= outer_squared) && (distance_squared >= inner_squared))
        {
          color = command->color2;
          if ((command->option1 == 100U) ||
              ((command->option1 > 0U) &&
               (((dx == 0) && (dy == 0)) ||
                (UI_RingPosition(dx, dy) < threshold))))
          {
            color = command->color1;
          }
        }
        buffer[column] = color;
      }
      break;
    }

    case UI_COMMAND_DETAIL_RING:
    {
      /* 详情页功率圆环：整圈橙色底 + 嵌在环带中央的白色功率弧，环外与中心孔为页面渐变背景。
       * 白色弧起点为 3 点钟方向（UI_RingPosition 的 1024），顺时针最多 210 度：
       * 与「分组 10」设计稿一致，弧长正比于本口实际输出功率 / 最大功率。 */
      int32_t dy = (int32_t)s_next_y - command->y; /* 当前行相对圆心的 Y。 */
      uint32_t outer = command->width;             /* 橙色外半径。 */
      uint32_t inner = command->height;            /* 橙色内半径（中心孔）。 */
      uint32_t outer_squared;                      /* 橙色外半径平方。 */
      uint32_t inner_squared;                      /* 橙色内半径平方。 */
      uint32_t arc_outer_squared;                  /* 白色弧外半径平方。 */
      uint32_t arc_inner_squared;                  /* 白色弧内半径平方。 */
      uint32_t arc_threshold;                      /* 百分比对应的白色弧角度阈值。 */

      if (outer < 9U) outer = 9U;                  /* 保证白色弧带宽至少 1 像素。 */
      if (inner >= outer) inner = outer - 1U;
      outer_squared = outer * outer;
      inner_squared = inner * inner;
      arc_outer_squared = (outer - 4U) * (outer - 4U);
      arc_inner_squared = (outer - 8U) * (outer - 8U);
      /* 满量程 210 度 = 4096 * 210 / 360 = 2390。 */
      arc_threshold = ((uint32_t)command->option1 * 2390U) / 100U;

      for (column = 0U; column < draw_width; column++)
      {
        int32_t px = (int32_t)s_active_area.x1 + column;
        int32_t dx = px - command->x;
        uint32_t distance_squared = (uint32_t)(dx * dx + dy * dy);
        uint16_t color = UI_BackgroundColorAt((int16_t)px, s_next_y,
                                              command->flat_bg); /* 环外与中心孔跟随页面背景。 */

        /* 先画整圈橙色环带。 */
        if ((distance_squared <= outer_squared) && (distance_squared >= inner_squared))
        {
          color = command->color1;
        }
        /* 再按实际功率比例叠加白色功率弧。 */
        if ((distance_squared <= arc_outer_squared) &&
            (distance_squared >= arc_inner_squared) &&
            (arc_threshold > 0U))
        {
          uint32_t pos = UI_RingPosition(dx, dy); /* 0=12点，顺时针 0~4095。 */
          uint32_t rel = (pos >= 1024U) ? (pos - 1024U) : (pos + 4096U - 1024U); /* 0=3点。 */
          if (rel < arc_threshold)
          {
            color = command->color2;
          }
        }
        buffer[column] = color;
      }
      break;
    }

    case UI_COMMAND_FILL_CIRCLE:
    {
      int32_t dy = (int32_t)s_next_y - command->y; /* 当前行相对圆心的 Y。 */
      int32_t radius = (int32_t)command->width;    /* 半径由入队时的 width 保存。 */
      uint32_t radius_squared = (uint32_t)(radius * radius); /* 预先算好半径平方。 */

      for (column = 0U; column < draw_width; column++)
      {
        int32_t px = (int32_t)s_active_area.x1 + column;
        int32_t dx = px - command->x;
        uint16_t color = UI_BackgroundColorAt((int16_t)px, s_next_y,
                                              command->flat_bg); /* 圆外背景。 */
        if ((uint32_t)(dx * dx + dy * dy) <= radius_squared) color = command->color1;
        buffer[column] = color;
      }
      break;
    }

    case UI_COMMAND_GEAR_ICON:
    {
      /*
       * 使用 81x81 齿轮透明度掩码渲染：掩码按参考 UI 的“6 个半圆缺口等宽空心描边
       * 轮廓 + 空心轴孔圆环”生成，边缘带 4bit 透明度抗锯齿，橙色与抖动渐变背景平滑混合。
       */
      int32_t radius = (int32_t)command->width;       /* 输出外轮廓半径。 */
      int32_t side = radius * 2 + 1;                  /* 输出外接正方形边长。 */
      int32_t origin_x = (int32_t)command->x - radius;/* 输出区域左上角 X。 */
      int32_t origin_y = (int32_t)command->y - radius;/* 输出区域左上角 Y。 */
      int32_t rel_y = (int32_t)s_next_y - origin_y;   /* 当前行在输出区域内的行号。 */
      int32_t src_y;                                  /* 映射到 81x81 掩码的源行。 */

      if (side == (int32_t)UI_GEAR_MASK_SIZE)
      {
        src_y = rel_y; /* 半径为 40 时与掩码 1:1 对应，无需缩放。 */
      }
      else
      {
        src_y = (rel_y * (int32_t)(UI_GEAR_MASK_SIZE - 1U)) / (side - 1);
      }
      if (src_y < 0) src_y = 0;
      if (src_y >= (int32_t)UI_GEAR_MASK_SIZE) src_y = (int32_t)UI_GEAR_MASK_SIZE - 1;

      for (column = 0U; column < draw_width; column++)
      {
        int32_t px = (int32_t)s_active_area.x1 + column;
        int32_t rel_x = px - origin_x;
        int32_t src_x;      /* 映射到 81x81 掩码的源列。 */
        uint8_t packed;     /* 掩码字节，高 4 位左像素、低 4 位右像素。 */
        uint8_t alpha;      /* 当前像素橙色透明度 0~15。 */
        uint16_t background;/* 当前像素抖动渐变背景。 */

        if (side == (int32_t)UI_GEAR_MASK_SIZE)
        {
          src_x = rel_x;
        }
        else
        {
          src_x = (rel_x * (int32_t)(UI_GEAR_MASK_SIZE - 1U)) / (side - 1);
        }
        if (src_x < 0) src_x = 0;
        if (src_x >= (int32_t)UI_GEAR_MASK_SIZE) src_x = (int32_t)UI_GEAR_MASK_SIZE - 1;

        packed = s_gear_mask[src_y][src_x >> 1];
        alpha = ((src_x & 1) != 0) ? (uint8_t)(packed & 0x0FU) : (uint8_t)(packed >> 4);
        background = UI_GradientColorAt((int16_t)px, s_next_y);
        buffer[column] = UI_BlendColor565(background, command->color1, alpha);
      }
      break;
    }

    case UI_COMMAND_ROUND_RECT:
    {
      int32_t thickness = (int32_t)command->option1; /* 描边线宽。 */
      int32_t radius = (int32_t)command->source_x;   /* 外轮廓圆角半径。 */
      int32_t inner_radius = (radius > thickness) ? (radius - thickness) : 0; /* 内缩轮廓圆角。 */
      int32_t inner_width = (int32_t)command->width - thickness * 2;  /* 内缩矩形宽。 */
      int32_t inner_height = (int32_t)command->height - thickness * 2; /* 内缩矩形高。 */

      for (column = 0U; column < draw_width; column++)
      {
        int32_t px = (int32_t)s_active_area.x1 + column;
        int32_t py = (int32_t)s_next_y;
        uint16_t color = UI_BackgroundColorAt((int16_t)px, s_next_y,
                                              command->flat_bg); /* 框外和框内背景。 */

        /* 先落在外轮廓内，再排除内缩区域，剩下的一圈就是描边带。 */
        if (UI_RoundRectInside(px, py, command->x, command->y, (int32_t)command->width,
                               (int32_t)command->height, radius) != 0U)
        {
          uint8_t inside_inner = 0U; /* 内缩区域是否命中；矩形过窄时视为无内缩区。 */
          if ((inner_width > 0) && (inner_height > 0))
          {
            inside_inner = UI_RoundRectInside(px, py, command->x + thickness,
                                              command->y + thickness, inner_width,
                                              inner_height, inner_radius);
          }
          if (inside_inner == 0U) color = command->color1;
        }
        buffer[column] = color;
      }
      break;
    }

    case UI_COMMAND_ROUND_BAR:
    {
      int32_t radius = (int32_t)command->height / 2; /* 端头半径 = 高度一半，形成胶囊。 */
      int32_t fill_width = ((int32_t)command->width * (int32_t)command->option1) / 100; /* 填充段长度。 */
      int32_t py = (int32_t)s_next_y;

      /* 有填充时至少保留一个圆形端头，且不超过整条轨道。 */
      if (fill_width > 0)
      {
        if (fill_width < (int32_t)command->height) fill_width = (int32_t)command->height;
        if (fill_width > (int32_t)command->width) fill_width = (int32_t)command->width;
      }

      for (column = 0U; column < draw_width; column++)
      {
        int32_t px = (int32_t)s_active_area.x1 + column;
        uint16_t color = UI_GradientColorAt((int16_t)px, s_next_y); /* 轨道外逐像素渐变背景。 */

        if ((fill_width > 0) &&
            (UI_RoundRectInside(px, py, command->x, command->y, fill_width,
                                (int32_t)command->height, radius) != 0U))
        {
          color = command->color1; /* 填充段。 */
        }
        else if (UI_RoundRectInside(px, py, command->x, command->y, (int32_t)command->width,
                                    (int32_t)command->height, radius) != 0U)
        {
          color = command->color2; /* 未填充轨道。 */
        }
        buffer[column] = color;
      }
      break;
    }

    default:
      /* 未知命令理论上在准备阶段已出队；防御性填黑避免输出未初始化 RAM。 */
      for (column = 0U; column < draw_width; column++) buffer[column] = 0x0000U;
      break;
  }
}

/**
 * @brief  按队列顺序同步绘制全部命令。
 * @param  无。
 * @retval 无。
 * @note   每个区域只设置一次窗口；单行阻塞发送返回后才复用同一个 640 字节缓冲。
 */
void UI_DrawProcess(void)
{
  /* 一次调用排空当前批次，避免在区域之间额外插入主循环延时。 */
  while (s_queue_count > 0U)
  {
    const UI_DrawCommand *command = &s_command_queue[s_queue_head]; /* 当前命令在出队前保持有效。 */
    uint16_t draw_width; /* 当前裁剪区域的每行像素数。 */
    HAL_StatusTypeDef status; /* 检查窗口和每次阻塞 SPI 的发送结果。 */

    /* 新命令先计算可见区域；完全不可见的命令直接出队。 */
    if ((s_command_active == 0U) && (UI_PrepareCommand() == 0U))
    {
      UI_QueuePop();
      continue;
    }

    /* 仅描边带/功率弧带命令按行分段开窗，只改写带内像素，其他区域完全不动。 */
    if ((command->type == UI_COMMAND_ROUND_RECT_EDGE) ||
        (command->type == UI_COMMAND_DETAIL_ARC))
    {
      status = (command->type == UI_COMMAND_ROUND_RECT_EDGE) ?
               UI_DrawRoundRectEdgeCommand(command) : UI_DrawDetailArcCommand(command);
      if (status != HAL_OK)
      {
        APP_LOG_ERROR("[DRAW] edge failed, type=%u row=%d hal=%u\r\n",
                      (unsigned int)command->type, (int)s_next_y,
                      (unsigned int)status);
        UI_AbortRenderer();
        return;
      }
      UI_QueuePop();
      continue;
    }

    draw_width = (uint16_t)(s_active_area.x2 - s_active_area.x1 + 1);
    /* 整个区域只发送一次 CASET、RASET 和 RAMWR。 */
    status = lcd_draw_area_begin((uint16_t)s_active_area.x1,
                                 (uint16_t)s_active_area.y1,
                                 (uint16_t)s_active_area.x2,
                                 (uint16_t)s_active_area.y2);
    if (status != HAL_OK)
    {
      /* 区域窗口失败时记录命令类型、坐标和 HAL 状态，再放弃旧批次。 */
      APP_LOG_ERROR("[DRAW] area failed, type=%u x=%d y=%d hal=%u\r\n",
                    (unsigned int)command->type, (int)s_active_area.x1,
                    (int)s_active_area.y1, (unsigned int)status);
      UI_AbortRenderer();
      return;
    }

    /* 逐行生成并阻塞发送；函数返回前行缓冲绝不会被下一行覆盖。 渲染-绘制-发送循环，直到所有行都发送完成。 */
    while (s_next_y <= s_active_area.y2)
    {
      UI_GenerateLine(command, s_line_buf);
      status = lcd_write_pixels_blocking(s_line_buf, draw_width);
      if (status != HAL_OK) break; /* 发送失败时先结束会话，再统一上报错误。 */
      s_next_y++;
    }

    /* 无论成功还是失败都释放 CS，防止 LCD 一直保持选中。 */
    lcd_draw_area_end();
    if (status != HAL_OK)
    {
      /* 每个区域最多打印一次 SPI 错误，不在正常逐行发送路径输出日志。 */
      APP_LOG_ERROR("[DRAW] pixels failed, type=%u row=%d width=%u hal=%u\r\n",
                    (unsigned int)command->type, (int)s_next_y,
                    (unsigned int)draw_width, (unsigned int)status);
      /* 放弃旧批次，由 AppUI 根据最新状态重新整页绘制。 */
      UI_AbortRenderer();
      return;
    }

    /* 当前区域全部发送完成后才释放命令并处理下一个区域。 */
    UI_QueuePop();
  }

  /* 队列已空，下一次 UI_DrawProcess() 不需要执行任何屏幕操作。 */
  s_command_active = 0U;
}
