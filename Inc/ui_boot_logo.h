/*
 * 新上电 Logo 资源声明。
 * 像素数据由 tools/pack_ui_assets.py 生成；本头文件描述资源数量和访问数组。
 * 图形与双行文字共用同一张图片，启动动画通过源列范围分别绘制，不重复存储。
 */
#ifndef __UI_BOOT_LOGO_H
#define __UI_BOOT_LOGO_H

#include "ui_assets.h"

#ifdef __cplusplus
extern "C" {
#endif

#define UI_BOOT_LOGO_ASSET_COUNT 1U /* 当前只保存一张完整 Logo，图形和文字不拆成两份资源。 */

/** 启动 Logo 资源编号；新增图片时才需要扩展此枚举。 */
typedef enum
{
  UI_IMG_BOOT_LOGO = 0,  /* 252x58、4 位索引色，像素数据为 7308 字节。 */
} UI_BootLogoImageId;

/* 只读描述符数组，由 ui_boot_logo.c 定义并保存在内部 Flash。 */
extern const UI_IndexedImage g_ui_boot_logo_assets[UI_BOOT_LOGO_ASSET_COUNT];

#ifdef __cplusplus
}
#endif

#endif /* __UI_BOOT_LOGO_H */
