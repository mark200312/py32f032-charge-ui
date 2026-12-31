#ifndef __UI_ASSETS_H
#define __UI_ASSETS_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* 5x7 ASCII 字库的固定参数，每个字形按 5 列、每列低 7 位保存。 */
#define UI_ASSET_GLYPH_WIDTH 5U   /* 单个 ASCII 字形宽度，单位像素。 */
#define UI_ASSET_GLYPH_HEIGHT 7U  /* 单个 ASCII 字形高度，单位像素。 */

/* 48x40、4 位索引色吉祥物的固定参数；六帧数据已迁出内部 Flash，最终由外挂 P25Q64 提供。 */
#define UI_ASSET_MASCOT_WIDTH 48U       /* 每帧原始宽度，单位像素。 */
#define UI_ASSET_MASCOT_HEIGHT 40U      /* 每帧原始高度和行数。 */
#define UI_ASSET_MASCOT_STRIDE 24U      /* 每行 48 个像素，每像素 4 位，共 24 字节。 */
#define UI_ASSET_MASCOT_FRAME_COUNT 6U  /* 六个动作帧。 */

/* 新 MIRACLE HEART Logo 共用一张图片，图形和文字按源列区域分别绘制。 */
#define UI_ASSET_BOOT_LOGO_WIDTH       252U /* 整张 Logo 宽度；描述符为 uint8_t，不能超过 255。 */
#define UI_ASSET_BOOT_LOGO_HEIGHT      58U  /* 整张 Logo 高度，保持原图比例。 */
#define UI_ASSET_BOOT_LOGO_ICON_WIDTH  84U  /* 左侧图形区域宽度，包含图形右侧少量间隙。 */
#define UI_ASSET_BOOT_LOGO_TEXT_X      84U  /* 双行文字区域在源图片中的起始列。 */
#define UI_ASSET_BOOT_LOGO_TEXT_WIDTH  (UI_ASSET_BOOT_LOGO_WIDTH - \
                                        UI_ASSET_BOOT_LOGO_TEXT_X) /* 文字区域总宽度。 */

/* 充电主页黄色闪电与白色描边小火箭：从分组21设计稿裁切二值化，4 位索引打包。 */
#define UI_ASSET_CHARGE_BOLT_WIDTH    12U  /* 闪电宽度，单位像素。 */
#define UI_ASSET_CHARGE_BOLT_HEIGHT   16U  /* 闪电高度，单位像素。 */
#define UI_ASSET_CHARGE_BOLT_STRIDE   6U   /* 每行 12/2=6 字节。 */
#define UI_ASSET_CHARGE_ROCKET_WIDTH  16U  /* 火箭宽度，单位像素。 */
#define UI_ASSET_CHARGE_ROCKET_HEIGHT 16U  /* 火箭高度，单位像素。 */
#define UI_ASSET_CHARGE_ROCKET_STRIDE 8U   /* 每行 16/2=8 字节。 */

/* ======================== UI 文案语言包 ========================
 * UI_LANGUAGE 宏只决定上电默认语言（UI_LANG_EN 或 UI_LANG_CN），
 * 中英两套文案同时编入内部 Flash，运行时可通过 UI_LanguageSet() 实时切换：
 *   UI_LANG_EN：5x7 ASCII 字库 + 简短意译英文，不堆长词，保证各槽位放得下；
 *   UI_LANG_CN：中文点阵位图（ui_lang_cn_assets.c，内部 Flash，按槽位尺寸生成）。
 * 任何 UI_LangDraw*() 都按当前运行时语言绘制，切页整页重绘即可刷新全部文字。
 */
#define UI_LANG_EN  0U  /* 英文语言包。 */
#define UI_LANG_CN  1U  /* 中文语言包。 */

#ifndef UI_LANGUAGE
#define UI_LANGUAGE UI_LANG_CN
#endif

/** UI 文案编号；中文位图与英文简短意译在 ui_assets.c 中按编号一一对应。 */
typedef enum
{
  UI_LANG_CHARGE_TITLE = 0U,  /* 智能充电。 */
  UI_LANG_MODE_HINT,          /* 双击选择。 */
  UI_LANG_GEAR_HINT,          /* 长按两秒进入设置。 */
  UI_LANG_OVERTEMP_TITLE,     /* 温度过高保护。 */
  UI_LANG_OVERTEMP_WARNING,   /* 警告。 */
  UI_LANG_OVERTEMP_CRITICAL,  /* 严重。 */
  UI_LANG_DETAIL_TIME,        /* 充电时长。 */
  UI_LANG_DETAIL_MINUTE,      /* 分钟（单位）。 */
  UI_LANG_DETAIL_NONE,        /* 无。 */
  UI_LANG_TOTAL,              /* 总功率。 */
  UI_LANG_MODE_CARE_L1,       /* 护机（模式页第一行）。 */
  UI_LANG_MODE_SMART_L1,      /* 智能（模式页第一行）。 */
  UI_LANG_MODE_PERF_L1,       /* 性能（模式页第一行）。 */
  UI_LANG_MODE_LINE2,         /* 模式（模式页第二行，三列共用）。 */
  UI_LANG_SETTINGS_CHARGE_MODE, /* 充电模式（设置主页第一项）。 */
  UI_LANG_SETTINGS_LANGUAGE,  /* 语言切换（设置主页第二项）。 */
  UI_LANG_SETTINGS_LANG_CN,   /* 中文（语言子页固定选项标签）。 */
  UI_LANG_COUNT               /* 文案总数，仅用于数组长度与越界检查。 */
} UI_LangId;

/** 读取上电后当前生效的界面语言，返回 UI_LANG_EN 或 UI_LANG_CN。 */
uint8_t UI_LanguageGet(void);

/** 切换当前界面语言；传入非法值时保持原语言不变。 */
void UI_LanguageSet(uint8_t language);

/** 通用图片描述符：默认 4 位索引色；中文点阵走 1 位二值（option1=3，stride=(width+7)/8）。 */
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
 * @retval 外挂 Flash 资源未接入前返回 NULL；接入后返回只读图像描述符。
 * @note   每帧为 48x40、4 位打包、16 色 RGB565；索引 0 使用调用者背景色。
 *         六帧资源已从内部 Flash 删除，此函数保留为外挂 P25Q64 接入点。
 */
const UI_IndexedImage *UI_AssetGetMascot(uint8_t frame);

/**
 * @brief  取得 MIRACLE HEART 上电启动 Logo。
 * @param  无。
 * @retval 指向 252x58、4 位索引色 Logo 描述符的只读指针。
 * @note   左侧图形和右侧双行文字共用资源，黑色背景使用透明索引。
 */
const UI_IndexedImage *UI_AssetGetBootLogo(void);

/**
 * @brief  取得当前语言包下文案的原始字符串（用于日志或指纹标识）。
 * @param  id 文案编号，取值为 UI_LangId。
 * @retval 指向只读文案字符串的指针；越界时返回空串。
 * @note   上屏绘制请统一使用 UI_LangDraw*()，中文由点阵位图绘制而非 ASCII 字库。
 */
const char *UI_LangText(UI_LangId id);

/**
 * @brief  取得当前语言包下文案的显示像素宽度，用于居中和右对齐。
 * @param  id 文案编号；scale/scale_div 为英文缩放分子/分母，中文模式忽略。
 * @retval 文案显示宽度，单位像素。
 */
uint16_t UI_LangWidth(UI_LangId id, uint8_t scale, uint8_t scale_div);

/**
 * @brief  取得当前语言包下文案的显示像素高度，用于垂直居中。
 * @param  id 文案编号；scale/scale_div 为英文缩放分子/分母，中文模式忽略。
 * @retval 文案显示高度，单位像素。
 */
uint16_t UI_LangHeight(UI_LangId id, uint8_t scale, uint8_t scale_div);

/**
 * @brief  按当前语言包入队一条文案：英文走 ASCII 渐变文本，中文走点阵位图着色绘制。
 * @param  id 文案编号；x,y 为左上角坐标；scale/scale_div 仅英文生效；foreground 为 RGB565 前景色。
 * @retval 1 表示命令已入队或无需绘制，0 表示队列满。
 */
uint8_t UI_LangDraw(UI_LangId id, int16_t x, int16_t y,
                    uint8_t scale, uint8_t scale_div, uint16_t foreground);

/** 按当前语言包入队水平居中文案，center_x 为水平中心。 */
uint8_t UI_LangDrawCentered(UI_LangId id, int16_t center_x, int16_t y,
                            uint8_t scale, uint8_t scale_div, uint16_t foreground);

/** 按当前语言包入队右对齐文案，right_x 为右边界（不含）。 */
uint8_t UI_LangDrawRight(UI_LangId id, int16_t right_x, int16_t y,
                         uint8_t scale, uint8_t scale_div, uint16_t foreground);

/**
 * @brief  取得充电主页标题旁的黄色闪电位图。
 * @retval 指向 12x16、4 位索引色图片的只读指针；索引 0 透明、2 黄色。
 * @note   标题通过 UI_LangDraw(UI_LANG_CHARGE_TITLE, ...) 获取，闪电图标按设计稿保留。
 */
const UI_IndexedImage *UI_AssetGetChargeBolt(void);

/**
 * @brief  取得充电主页进度条上的白色描边小火箭位图。
 * @retval 指向 16x16、4 位索引色图片的只读指针；索引 0 透明、1 白色。
 */
const UI_IndexedImage *UI_AssetGetChargeRocket(void);

#ifdef __cplusplus
}
#endif

#endif /* __UI_ASSETS_H */
