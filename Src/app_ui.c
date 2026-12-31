#include "main.h"              /* HAL 类型、系统接口及工程公共声明。 */
#include "app_ui.h"            /* 本模块对外页面事件和端口更新接口。 */
#include "ui_draw.h"           /* 绘图命令入队、同步渲染接口和 RGB565 调色板。 */
#include "ui_lang_cn_assets.h" /* 中文点阵与设置主页设计稿图标（1bit 二值位图）。 */
#include "power_allocator.h"   /* 功率模式、功率计划及设置选择接口。 */
#include "ntc.h"               /* NTC 温度状态、阈值等级，用于全屏过温提示页。 */
#include "touch_key.h"         /* 读取长按起始时刻，判断按压是否真正发生在当前页面。 */

/*
 * 文件职责：直接绘图 UI 的应用层，不负责读取 HY5334 寄存器或执行 ADC 转换。
 *
 * 数据流：
 *   主循环提交 C/A 端口数据 -> AppUI_UpdateSnapshot() 保存显示快照
 *   -> 设置 s_dirty 脏标志 -> AppUI_Process() 按当前页面调用 AppUI_Drawxxx()
 *   -> UI_Drawxxx() 只生成并入队绘图命令，此时尚未向 LCD 发送像素
 *   -> 下一轮主循环的 UI_DrawProcess() 逐行生成像素，并阻塞 SPI 发送。
 *
 * s_dirty 的某个位被清除，只表示对应命令已全部被队列接受，不表示 LCD 已绘制完成。
 * 后续 UI_DrawProcess() 返回、UI_DrawIsIdle() 为真且没有 SPI 错误，才表示本批已实际绘制。
 *
 * 页面流程：上电图形淡入 -> 双行文字横向展开 -> 完整 Logo 停留
 *   -> 按最新端口状态进入空闲动画或真实数据充电页 -> 短按查看功率页、长按进设置主页
 *   -> 设置主页单击切换「充电模式/语言切换」、双击进对应子页
 *   -> 模式子页或语言子页双击确认后回空闲动画 -> 全部拔出后返回空闲动画。
 * 显示原则：不使用阻塞式秒级延时，不伪造手机型号或 SOC，动画只刷新对应控件。
 *           数值区无周期/定时刷新，只有量化后的显示内容真正变化才重绘对应局部区域；
 *           数值变化需连续多次采样稳定后才确认，插拔/协议等离散状态立即刷新。
 * 资源原则：不使用 LVGL、动态内存和浮点运算，适配 64KB Flash、8KB RAM。
 */

/* ======================== 页面与动画时间参数 ======================== */
/* 启动动画=150+900+1000=2050ms；完整 Logo 实际绘制完成后再独立停留 2200ms，总时长约 4.25s。 */
#define APP_UI_BOOT_BLACK_MS        150U   /* 上电后先保持纯黑背景的时间，单位 ms。 */
#define APP_UI_BOOT_ICON_FADE_MS    900U   /* 左侧图形由黑到原色的淡入时间，单位 ms（8 级亮度每级约 112ms）。 */
#define APP_UI_BOOT_TEXT_REVEAL_MS  1000U  /* 双行文字从左到右展开的时间，单位 ms。 */
#define APP_UI_BOOT_HOLD_MS         2200U  /* 完整 Logo 绘制完成后的停留时间，单位 ms。 */
#define APP_UI_BOOT_REFRESH_MS      40U    /* 动画相邻两次绘制的最小间隔，单位 ms。 */
#define APP_UI_BOOT_ICON_END_MS     (APP_UI_BOOT_BLACK_MS + \
                                     APP_UI_BOOT_ICON_FADE_MS) /* 图标淡入结束、文字展开的相对时刻。 */
#define APP_UI_BOOT_TEXT_END_MS     (APP_UI_BOOT_ICON_END_MS + \
                                     APP_UI_BOOT_TEXT_REVEAL_MS) /* 文字展开结束的相对时刻。 */
#define APP_UI_MASCOT_PERIOD_MS     180U   /* 吉祥物相邻两帧的切换间隔，单位 ms。 */
#define APP_UI_CHARGE_BAR_PERIOD_MS 500U   /* 充电主页进度条 1/4~4/4 每档停留时间，单位 ms。 */
#define APP_UI_CHARGE_BAR_STEPS     4U     /* 充电主页进度条循环档位数。 */
#define APP_UI_PREVIEW_LOG_MS       2000U  /* 仅串口预览日志的最小打印间隔，不参与屏幕刷新调度。 */
#define APP_UI_STABLE_SAMPLES       2U     /* 数值变化需连续多少次采样一致才上屏，抑制抖动且无固定刷新节拍。 */
#define APP_UI_FILTER_WEIGHT        8U     /* 指数滤波总权重：历史值占7/8，新采样占1/8。 */
#define APP_UI_FP_INVALID           0xFFFFFFFFUL /* 显示指纹未同步时的哨兵值。 */

/* 新启动 Logo 按 252x58 原始尺寸居中放在 320x170 屏幕上。 */
#define APP_UI_BOOT_LOGO_X          34     /* Logo 左上角 X 坐标：(320-252)/2。 */
#define APP_UI_BOOT_LOGO_Y          56     /* Logo 左上角 Y 坐标：(170-58)/2。 */

/* ======================== 局部刷新脏标志 ======================== */
#define APP_UI_DIRTY_FULL           (1U << 0)  /* 整页无效，需要重绘静态区域和全部控件。 */
#define APP_UI_DIRTY_DATA           (1U << 1)  /* 采样值或端口状态变化，需要重绘数据区域。 */
#define APP_UI_DIRTY_MASCOT         (1U << 2)  /* 动画帧变化，需要重绘吉祥物区域。 */
#define APP_UI_DIRTY_CHARGE_BAR     (1U << 3)  /* 充电进度条档位变化，需要重绘进度条与小火箭。 */
#define APP_UI_DIRTY_BOOT_LOGO      (1U << 4)  /* 图形亮度或文字可见宽度变化，需要局部重绘。 */
#define APP_UI_DIRTY_MODE_SEL       (1U << 5)  /* 模式页橙色选中框移动，只需重绘旧框和新框两个局部区域。 */
#define APP_UI_DIRTY_SETTINGS_SEL   (1U << 6)  /* 设置主页橙色选中框上下移动。 */
#define APP_UI_DIRTY_LANG_SEL       (1U << 7)  /* 语言子页橙色选中框左右移动。 */

/* 空闲体系子页面（齿轮页、模式页）无有效按键时的自动返回时间。 */
#define APP_UI_IDLE_SUBPAGE_TIMEOUT_MS   10000U /* 10秒无有效操作后返回空闲主页。 */
/* 齿轮页长按保护期：进入齿轮页后至少稳定释放该时间，长按才被认可。 */
#define APP_UI_GEAR_LONG_SETTLE_MS       250U   /* 屏蔽页面切换瞬间残留低电平/显示干扰造成的假长按。 */
/* 充电体系子页面（总功率页、详情页）无有效按键时的自动返回时间。 */
#define APP_UI_CHARGE_SUBPAGE_TIMEOUT_MS 10000U /* 10秒无有效操作后返回充电主页。 */

/** UI 页面状态；空闲体系和充电体系各自独立，插拔优先于按键页面。 */
typedef enum
{
  APP_UI_PAGE_BOOT = 0,  /* 上电启动页：图形淡入、双行文字展开并短暂停留。 */
  APP_UI_PAGE_IDLE,      /* 空闲动画主页：无设备时循环播放空闲动画。 */
  APP_UI_PAGE_GEAR,      /* 齿轮设置提示页：空闲页单击进入，长按2秒进入设置主页。 */
  APP_UI_PAGE_SETTINGS_MAIN, /* 设置主页：上下两项「充电模式/语言切换」，单击切换、双击进子页。 */
  APP_UI_PAGE_MODE,      /* 三模式选择页：单击切换，双击确认并返回空闲页。 */
  APP_UI_PAGE_LANGUAGE,  /* 语言子页：「中文/English」双列，单击切换、双击确认语言并回空闲页。 */
  APP_UI_PAGE_CHARGE,    /* 充电主页：设备插入时的默认页面。 */
  APP_UI_PAGE_POWER,     /* 总功率页：显示整机总功率和三路明细。 */
  APP_UI_PAGE_DETAIL,    /* 充电口详情页：单个端口的电压、电流、功率和协议。 */
  APP_UI_PAGE_OVERTEMP   /* 全屏过温提示页：NTC 温度超过警告阈值时强制覆盖显示。 */
} AppUI_Page;

/** UI 物理端口索引；C1/C2 来自两颗 HY5334，A1 来自主控 ADC 与混合口拆分。 */
typedef enum
{
  APP_UI_PORT_C1 = 0,      /* 芯片 1 的独立 C 口。 */
  APP_UI_PORT_C2,          /* 芯片 2 扣除 A 口数据后的 C 口。 */
  APP_UI_PORT_A1,          /* 芯片 2 上由主控 ADC 测量的 A 口。 */
  APP_UI_PORT_COUNT        /* 物理端口总数，仅用于数组长度和遍历。 */
} AppUI_PortIndex;

/** 单路充电端口在 UI 中的显示状态。 */
typedef enum
{
  APP_UI_PORT_IDLE = 0,  /* 未接入设备，显示 IDLE 或 --。 */
  APP_UI_PORT_ACTIVE,    /* 数据有效且设备已接入，显示实时测量值。 */
  APP_UI_PORT_ERROR      /* 读取失败或数据无效，显示 ERR。 */
} AppUI_PortStatus;

/** 一路端口的显示快照，与 HY5334 驱动解耦，仅在数据变化时触发刷新。 */
typedef struct
{
  uint32_t voltage_mv;            /* 最近一次有效电压，单位 mV。 */
  uint32_t current_ma;            /* 最近一次有效电流，单位 mA。 */
  uint32_t power_mw;              /* 最近一次有效功率，单位 mW。 */
  uint32_t requested_voltage_mv;  /* PD 请求电压，mV；仅 C1/C2 有独立请求。 */
  uint32_t requested_current_ma;  /* PD 请求电流，mA；仅 C1/C2 有独立请求。 */
  const char *protocol;           /* 协议名称只读指针，指向驱动层静态字符串。 */
  uint8_t requested_position;     /* 请求的 PDO 位置，0 表示无有效请求。 */
  uint8_t port_status_reg;        /* RegC1 原始值，仅用于详情页诊断显示。 */
  uint8_t status;                 /* AppUI_PortStatus 枚举值。 */
} AppUI_PortSnapshot;

/* ======================== UI 运行状态 ======================== */
static AppUI_PortSnapshot s_ports[APP_UI_PORT_COUNT]; /* C1、C2、A1 最新的独立显示快照。 */
static uint8_t s_ui_ready;           /* 0=LCD 未就绪并禁止绘图，1=允许刷新。 */
static uint8_t s_page;               /* 当前页面，取值为 AppUI_Page。 */
static uint8_t s_dirty;              /* APP_UI_DIRTY_xxx 按位组合，记录待生成命令的区域而非 LCD 硬件状态。 */
static uint8_t s_mascot_frame;       /* 当前吉祥物帧号，范围 0~5。 */
static uint8_t s_charge_bar_step;    /* 充电主页进度条当前档位，取值 1~4（1/4~4/4）。 */
static uint8_t s_boot_icon_level;    /* 左侧图形当前亮度等级，范围 0~8。 */
static uint16_t s_boot_text_width;   /* 双行文字当前可见源宽度，范围 0~168。 */
static uint32_t s_boot_start_tick;   /* 黑屏、图形淡入和文字展开共用的计时起点。 */
static uint32_t s_boot_hold_start_tick; /* 完整 Logo 实际绘制完成后的独立停留计时起点，0=尚未开始。 */
static uint32_t s_last_logo_tick;    /* 上一次更新 Logo 动画画面时的 HAL_GetTick()。 */
static uint32_t s_last_mascot_tick;  /* 上一次吉祥物换帧时的 HAL_GetTick()。 */
static uint32_t s_last_charge_bar_tick; /* 上一次充电进度条换档时的 HAL_GetTick()。 */
static PowerAllocator_Mode s_settings_mode; /* 模式页正在浏览、尚未确认的临时模式。 */
static uint8_t s_settings_drawn_mode;  /* 屏幕上橙色选中框当前所在模式，供局部移动时擦除旧框。 */
static uint8_t s_settings_item;        /* 设置主页临时选项：0=充电模式，1=语言切换。 */
static uint8_t s_settings_drawn_item;  /* 设置主页屏幕上橙色框当前所在项，供局部移动擦除。 */
static uint8_t s_language_sel;         /* 语言子页临时选项：UI_LANG_CN 或 UI_LANG_EN。 */
static uint8_t s_language_drawn_sel;   /* 语言子页屏幕上橙色框当前所在项，供局部移动擦除。 */
static uint8_t s_detail_port;        /* 详情页当前端口下标：0=C1，1=C2，2=A1。 */
static uint32_t s_timeout_tick;      /* 子页面最近一次生效操作的时间戳，用于超时自动返回。 */
static uint32_t s_filter_voltage_mv[APP_UI_PORT_COUNT]; /* 三口各自连续滤波的电压，不直接等于屏幕量化值。 */
static uint32_t s_filter_current_ma[APP_UI_PORT_COUNT]; /* 三口各自连续滤波的电流，仅用于显示。 */
static uint8_t s_filter_ready_mask;        /* 每一位表示对应端口是否已用首个有效样本初始化滤波值。 */
static AppUI_PortSnapshot s_pending_port[APP_UI_PORT_COUNT]; /* 待稳定确认的新显示快照。 */
static uint8_t s_pending_count[APP_UI_PORT_COUNT]; /* 候选快照连续出现的采样次数。 */
static uint32_t s_preview_tick[APP_UI_PORT_COUNT]; /* PORT=0 等无法进入ACTIVE时，串口预览的上次打印时间。 */
static uint32_t s_attach_tick[APP_UI_PORT_COUNT];  /* 各口本次进入 ACTIVE 的时刻，用于详情页充电时长。 */
static uint8_t s_attach_valid[APP_UI_PORT_COUNT];  /* 每一位表示对应端口是否已记录有效的插入时刻。 */
static uint8_t s_overtemp_return_page;  /* 进入过温页前所在页面，温度恢复后返回该页面。 */
static int16_t s_overtemp_last_deci;    /* 最近一次提交到过温页显示的温度，单位 0.1°C。 */
static uint8_t s_overtemp_last_level;   /* 最近一次提交到过温页显示的等级，见 NTC_Level。 */

/* 各页面已提交到 LCD 的显示内容指纹：即使 DATA 被置脏，也只重绘指纹变化的区域。 */
static uint32_t s_power_row_bar_fp[APP_UI_PORT_COUNT];  /* 总功率页每行进度条百分比指纹。 */
static uint32_t s_power_row_text_fp[APP_UI_PORT_COUNT]; /* 总功率页每行右侧功率文本指纹。 */
static uint32_t s_power_bottom_fp;                      /* 总功率页底部（已用/总预算）指纹。 */
static uint32_t s_detail_badge_fp;                /* 详情页左上端口徽标指纹（当前端口下标）。 */
static uint32_t s_detail_time_fp;                 /* 详情页右上充电时长分钟数指纹。 */
static uint32_t s_detail_budget_fp;               /* 详情页左下圆心最大功率预算指纹。 */
static uint32_t s_detail_arc_fp;                  /* 详情页左下白色实际功率弧百分比指纹。 */
static uint32_t s_detail_volt_fp;                 /* 详情页右下实际输出电压指纹（状态+0.1V）。 */
static uint32_t s_detail_current_fp;              /* 详情页右下实际输出电流指纹（状态+0.1A）。 */
static const char *s_detail_proto_text;           /* 详情页右下协议框已显示的协议文本指针。 */

/**
 * @brief  计算 C1、C2、A1 三个物理端口的总功率。
 * @param  无。
 * @retval 总功率，单位为 mW；无效或空闲端口的功率由更新逻辑保持为 0mW。
 */
static uint32_t AppUI_TotalPower(void)
{
  /* 三个快照保存的都是独立物理口功率，因此直接相加不会重复计算 A1。 */
  return s_ports[APP_UI_PORT_C1].power_mw +   /* 加入芯片 1 独立 C 口功率。 */
         s_ports[APP_UI_PORT_C2].power_mw +   /* 加入芯片 2 拆分后的 C 口功率。 */
         s_ports[APP_UI_PORT_A1].power_mw;    /* 加入主控 ADC 对应的 A 口功率。 */
}

/**
 * @brief  读取某个物理端口当前分到的功率预算。
 * @param  index 物理端口索引：0=C1，1=C2，2=A1。
 * @retval 该口预算功率，单位 mW；无效索引返回 0。
 * @note   预算来自功率分配计划快照，仅用于进度条和圆环的占比显示，不参与控制。
 */
static uint32_t AppUI_PortBudgetMw(uint8_t index)
{
  PowerAllocator_Plan plan; /* 当前生效的功率计划副本。 */

  /* 计划不存在时统一返回 0，调用方按空预算处理。 */
  PowerAllocator_GetPlan(&plan);
  switch (index)
  {
    case APP_UI_PORT_C1: return plan.c1_limit_mw; /* 芯片 1 C 口预算。 */
    case APP_UI_PORT_C2: return plan.c2_limit_mw; /* 芯片 2 C 口预算。 */
    case APP_UI_PORT_A1: return plan.a1_limit_mw; /* A 口预算。 */
    default:             return 0U;               /* 无效索引无预算。 */
  }
}

/**
 * @brief  计算某端口功率占其预算的百分比，用于进度条和圆环填充。
 * @param  index 物理端口索引：0=C1，1=C2，2=A1。
 * @retval 0~100 的整数百分比；预算为 0 或端口非 ACTIVE 时返回 0。
 */
static uint8_t AppUI_PortPercent(uint8_t index)
{
  uint32_t budget = AppUI_PortBudgetMw(index); /* 该口预算功率。 */
  uint32_t power;                              /* 该口当前功率。 */

  /* 端口不在充电状态时不显示任何填充。 */
  if (s_ports[index].status != APP_UI_PORT_ACTIVE) return 0U;
  /* 预算为 0 时无法计算占比，按空进度处理。 */
  if (budget == 0U) return 0U;

  power = s_ports[index].power_mw;
  /* 功率超出预算时限制为满格，避免进度条越界。 */
  if (power >= budget) return 100U;
  return (uint8_t)((power * 100U) / budget);
}

/**
 * @brief  判断整机是否存在正在充电的物理端口。
 * @param  无。
 * @retval 1 表示至少一路为 ACTIVE，0 表示三路均不处于充电状态。
 * @note   页面切换只使用该快照判断，不在 UI 内重复读取 HY5334 或 ADC。
 */
static uint8_t AppUI_IsCharging(void)
{
  uint8_t i; /* 物理端口数组下标。 */

  /* 顺序检查 C1、C2、A1 的最新状态快照。 */
  for (i = 0U; i < APP_UI_PORT_COUNT; i++)
  {
    /* 找到任意 ACTIVE 端口即可短路返回，无需继续扫描。 */
    if (s_ports[i].status == APP_UI_PORT_ACTIVE) return 1U;
  }
  return 0U; /* 扫描结束仍无 ACTIVE，表示整机当前不处于充电状态。 */
}

/**
 * @brief  比较两个端口显示快照的可见字段是否一致。
 * @param  a 第一个快照。
 * @param  b 第二个快照。
 * @retval 1 表示屏幕可见内容完全相同，0 表示至少有一个显示字段不同。
 * @note   RegC1 诊断寄存器不参与比较，避免不可见字节变化触发无意义刷新。
 */
static uint8_t AppUI_SnapshotDisplayEqual(const AppUI_PortSnapshot *a,
                                           const AppUI_PortSnapshot *b)
{
  if ((a->status != b->status) ||
      (a->voltage_mv != b->voltage_mv) ||
      (a->current_ma != b->current_ma) ||
      (a->power_mw != b->power_mw) ||
      (a->requested_voltage_mv != b->requested_voltage_mv) ||
      (a->requested_current_ma != b->requested_current_ma) ||
      (a->requested_position != b->requested_position) ||
      (a->protocol != b->protocol))
  {
    return 0U;
  }
  return 1U;
}

/**
 * @brief  读取详情页当前应显示的协议文本，无协议统一为 NONE。
 * @param  无；使用 s_detail_port 指向的端口快照。
 * @retval 只读协议字符串指针。
 */
static uint8_t AppUI_HasDetailProtocol(void)
{
  uint8_t index = s_detail_port;

  /* 端口下标异常或无协议内容时返回 0。 */
  if (index >= APP_UI_PORT_COUNT) return 0U;
  if ((s_ports[index].protocol == NULL) || (s_ports[index].protocol[0] == '\0')) return 0U;
  return 1U;
}

static const char *AppUI_DetailProtocolText(void)
{
  uint8_t index = s_detail_port;

  /* 端口下标异常时不访问快照数组。 */
  if (index >= APP_UI_PORT_COUNT) return "NONE";
  /* 无协议或空字符串统一返回 NONE 标识，避免误读成 MONE。 */
  if (AppUI_HasDetailProtocol() == 0U) return "NONE";
  return s_ports[index].protocol;
}

/**
 * @brief  计算总功率页某一行进度条填充百分比指纹。
 * @param  index 物理端口索引。
 * @retval 实际输出占该口预算的百分比；仅进度条变化时才刷新该行条形区。
 */
static uint32_t AppUI_PowerRowBarFingerprint(uint8_t index)
{
  return (uint32_t)AppUI_PortPercent(index);
}

/**
 * @brief  计算总功率页某一行右侧功率数值文本指纹。
 * @param  index 物理端口索引。
 * @retval 状态与显示精度量化功率的组合指纹；仅数值文本变化时才刷新该数字区。
 */
static uint32_t AppUI_PowerRowTextFingerprint(uint8_t index)
{
  uint32_t power = 0U;

  /* 非 ACTIVE 行显示 "--"，功率统一按 0 编码。 */
  if (s_ports[index].status == APP_UI_PORT_ACTIVE)
  {
    /* C 口显示整数 W，A1 显示 0.1W，与 AppUI_FormatDecimal() 的量化精度一致。 */
    power = s_ports[index].power_mw /
            ((index == APP_UI_PORT_A1) ? 100U : 1000U);
  }
  return ((uint32_t)s_ports[index].status << 24) | (power & 0xFFFFU);
}

/**
 * @brief  计算总功率页底部已用/总预算的显示指纹。
 * @param  无。
 * @retval 已用整数 W 与总预算整数 W 的组合指纹。
 */
static uint32_t AppUI_PowerBottomFingerprint(void)
{
  PowerAllocator_Plan plan;

  PowerAllocator_GetPlan(&plan);
  return ((AppUI_TotalPower() / 1000U) << 16) |
         ((plan.total_limit_mw / 1000U) & 0xFFFFU);
}

/**
 * @brief  计算详情页左上端口徽标指纹。
 * @param  无。
 * @retval 当前详情页端口下标。
 */
static uint32_t AppUI_DetailBadgeFingerprint(void)
{
  return (uint32_t)s_detail_port;
}

/**
 * @brief  计算详情页充电时长（分钟）指纹。
 * @param  无。
 * @retval 分钟数；端口非 ACTIVE 或插入时刻无效时返回 APP_UI_FP_INVALID（显示 --）。
 */
static uint32_t AppUI_DetailTimeFingerprint(void)
{
  uint8_t index = s_detail_port;

  /* 非 ACTIVE 或未记录插入时刻，显示 "--"。 */
  if ((index >= APP_UI_PORT_COUNT) ||
      (s_ports[index].status != APP_UI_PORT_ACTIVE) ||
      (s_attach_valid[index] == 0U))
  {
    return APP_UI_FP_INVALID;
  }
  return (HAL_GetTick() - s_attach_tick[index]) / 60000U; /* 无符号差值自然处理回绕。 */
}

/**
 * @brief  计算详情页左下圆心最大功率预算（整数 W）指纹。
 * @param  无。
 * @retval 当前聚焦端口的最大功率预算整数 W；仅预算变化时刷新圆心数字。
 */
static uint32_t AppUI_DetailBudgetFingerprint(void)
{
  return AppUI_PortBudgetMw(s_detail_port) / 1000U;
}

/**
 * @brief  计算详情页左下白色实际功率弧百分比指纹。
 * @param  无。
 * @retval 实际输出功率占该口最大功率的百分比；仅功率变化时刷新白色弧带。
 */
static uint32_t AppUI_DetailArcFingerprint(void)
{
  return (uint32_t)AppUI_PortPercent(s_detail_port);
}

/**
 * @brief  计算详情页右下实际输出电压指纹（状态 + 0.1V 量化值）。
 * @param  无。
 * @retval 状态与实测电压的组合指纹；仅电压变化时触发电压槽位单独重绘。
 */
static uint32_t AppUI_DetailVoltFingerprint(void)
{
  uint8_t index = s_detail_port;
  uint32_t fp = ((uint32_t)s_ports[index].status) << 16;

  /* 仅 ACTIVE 时显示实测输出电压，其余状态显示 "--"；与绘制函数保持一致。 */
  if (s_ports[index].status == APP_UI_PORT_ACTIVE)
  {
    fp |= ((s_ports[index].voltage_mv / 100U) & 0xFFFFU);
  }
  return fp;
}

/**
 * @brief  计算详情页右下实际输出电流指纹（状态 + 0.1A 量化值）。
 * @param  无。
 * @retval 状态与实测电流的组合指纹；仅电流变化时触发电流槽位单独重绘。
 */
static uint32_t AppUI_DetailCurrentFingerprint(void)
{
  uint8_t index = s_detail_port;
  uint32_t fp = ((uint32_t)s_ports[index].status) << 16;

  /* 仅 ACTIVE 时显示实测输出电流，其余状态清空该槽位；与绘制函数保持一致。 */
  if (s_ports[index].status == APP_UI_PORT_ACTIVE)
  {
    fp |= ((s_ports[index].current_ma / 100U) & 0xFFFFU);
  }
  return fp;
}

/**
 * @brief  把当前全部显示指纹同步为已绘制内容，供整页重绘后使用。
 * @param  无。
 * @retval 无。
 */
static void AppUI_SyncDisplayFingerprints(void)
{
  uint8_t i;

  for (i = 0U; i < APP_UI_PORT_COUNT; i++)
  {
    s_power_row_bar_fp[i] = AppUI_PowerRowBarFingerprint(i);
    s_power_row_text_fp[i] = AppUI_PowerRowTextFingerprint(i);
  }
  s_power_bottom_fp = AppUI_PowerBottomFingerprint();
  s_detail_badge_fp = AppUI_DetailBadgeFingerprint();
  s_detail_time_fp = AppUI_DetailTimeFingerprint();
  s_detail_budget_fp = AppUI_DetailBudgetFingerprint();
  s_detail_arc_fp = AppUI_DetailArcFingerprint();
  s_detail_volt_fp = AppUI_DetailVoltFingerprint();
  s_detail_current_fp = AppUI_DetailCurrentFingerprint();
  s_detail_proto_text = AppUI_DetailProtocolText();
}

/**
 * @brief  不使用浮点和 sprintf，将整数采样值转换为带小数的 ASCII 文本。
 * @param  output   至少 12 字节的输出缓冲，函数在末尾自动写入字符串结束符。
 * @param  value    原始整数值，例如电压 12345 表示 12345mV。
 * @param  unit     一个显示单位对应的原始值，例如 mV 转 V 时传入 1000。
 * @param  decimals 需要显示的小数位数，当前页面使用 1 或 2。
 * @param  suffix   追加的单位字符，例如 'V'、'A'、'W'；传 0 表示不追加。
 * @retval 无，转换结果直接写入 output。
 * @note   unit 必须大于 0，decimals 必须与 unit 的小数精度匹配，当前调用固定为 1000 和 1/2 位。
 *         小数采用直接截断而不是四舍五入；整数部分超过 9999 时限制为 9999。
 */
static void AppUI_FormatDecimal(char *output, uint32_t value, uint32_t unit,
                                uint8_t decimals, char suffix)
{
  uint32_t whole = value / unit;    /* 原始值换算后的整数部分。 */
  uint32_t remainder = value % unit; /* 尚未缩放的余数，用于生成小数位。 */
  uint32_t divisor = 1U;             /* 当前整数位的十进制权值。 */
  uint32_t fraction_divisor;         /* 当前小数位在余数中的十进制权值。 */
  uint8_t index = 0U;                /* 下一个写入 output 的字节位置。 */
  uint8_t i;                         /* 小数位循环计数。 */

  /* 限制整数部分最多四位，防止显示文本越过固定区域。 */
  if (whole > 9999U)
  {
    whole = 9999U;    /* 整数部分饱和到 9999。 */
    remainder = 0U;   /* 饱和后小数清零，避免拼接出误导性的余数。 */
  }

  /* 找到整数部分最高位的权值；1000U 上限同时防止权值无限增长。 */
  while ((divisor <= (whole / 10U)) && (divisor < 1000U)) divisor *= 10U;

  /* 从最高位到个位逐位输出，whole 为 0 时也会输出一个 '0'。 */
  while (divisor > 0U)
  {
    output[index++] = (char)('0' + ((whole / divisor) % 10U)); /* 写当前十进制数字。 */
    divisor /= 10U;                                            /* 移到下一位权值。 */
  }

  /* 仅在小数位数非零时添加小数点和余数数字。 */
  if (decimals > 0U)
  {
    output[index++] = '.';       /* 添加固定的小数点。 */
    fraction_divisor = unit / 10U; /* 第一位小数对应原始单位的十分之一。 */
    for (i = 0U; i < decimals; i++)
    {
      /* 逐位截取余数，不做四舍五入。 */
      output[index++] = (char)('0' + ((remainder / fraction_divisor) % 10U));
      fraction_divisor /= 10U; /* 继续处理下一位小数。 */
    }
  }
  if (suffix != 0) output[index++] = suffix; /* suffix 为 0 时不添加单位字符。 */
  output[index] = '\0';                       /* 始终以 C 字符串结束符收尾。 */
}

/**
 * @brief  获取模式页第一行两字名称对应的语言包文案编号。
 * @param  mode：护机、智能或性能模式。
 * @retval UI_LangId，英文为 ECO/SMART/TURBO，中文为护机/智能/性能位图。
 * @note   第二行三列共用 UI_LANG_MODE_LINE2（MODE / 模式），按设计稿不显示功率数字。
 */
static UI_LangId AppUI_ModeLine1LangId(PowerAllocator_Mode mode)
{
  switch (mode)
  {
    case POWER_ALLOCATOR_MODE_ECO:     return UI_LANG_MODE_CARE_L1;  /* 护机。 */
    case POWER_ALLOCATOR_MODE_BALANCE: return UI_LANG_MODE_SMART_L1; /* 智能。 */
    case POWER_ALLOCATOR_MODE_FULL:    return UI_LANG_MODE_PERF_L1;  /* 性能。 */
    default:                           return UI_LANG_MODE_SMART_L1;
  }
}

/**
 * @brief  分别提交左侧淡入图形和右侧正在展开的双行文字绘制命令。
 * @param  无。
 * @retval 1 表示本次所需命令均已入队或无需绘制，0 表示至少一条命令未入队。
 * @note   两个区域共用一张索引图片。文字展开阶段图标亮度保持 8 级，
 *         但每次调用仍会把该稳定亮度图标命令与文字命令一起入队。
 * @note   本函数不直接发送 SPI；实际逐行绘制由下一轮 UI_DrawProcess() 完成。
 */
static uint8_t AppUI_DrawBootLogo(void)
{
  const UI_IndexedImage *image = UI_AssetGetBootLogo(); /* Logo 资源静态只读，可安全被绘图命令引用。 */
  uint8_t accepted = 1U; /* 只有两个区域都成功入队才允许清除 BOOT_LOGO 脏标志。 */

  /* 亮度为 0 时保持黑色且无需命令；进入文字阶段后 8 级图标仍每次入队。 */
  if (s_boot_icon_level > 0U)
  {
    /* 图形始终在原位显示，仅通过 1~8 级调色板亮度完成淡入。 */
    accepted &= UI_DrawBitmapRegion(image, APP_UI_BOOT_LOGO_X, APP_UI_BOOT_LOGO_Y,
                                    0U, UI_ASSET_BOOT_LOGO_ICON_WIDTH,
                                    s_boot_icon_level, 0x0000U);
  }

  /* 可见宽度为 0 时不产生文字命令，非零时按当前宽度提交一条命令。 */
  if (s_boot_text_width > 0U)
  {
    /* 文字源区域逐列增加，两行使用同一可见宽度，因此同步展开。 */
    accepted &= UI_DrawBitmapRegion(image,
                                    (int16_t)(APP_UI_BOOT_LOGO_X + UI_ASSET_BOOT_LOGO_TEXT_X),
                                    APP_UI_BOOT_LOGO_Y, UI_ASSET_BOOT_LOGO_TEXT_X,
                                    (uint8_t)s_boot_text_width, 8U, 0x0000U);
  }

  return accepted; /* 当前没有可见区域时也返回 1，表示本次状态无需再排队。 */
}

/**
 * @brief  根据当前页面提交对应尺寸的吉祥物动画帧命令。
 * @param  无。
 * @retval 1 表示命令已接受或当前页无需吉祥物，0 表示命令未入队。
 * @note   空闲页按原始 48:40 比例显示为 192x160；充电页按 2 倍整数放大显示为 96x80。
 *         两页透明底均跟随页面渐变，无额外面板底板。
 *         返回成功仅表示命令已保存，实际像素在 UI_DrawProcess() 中发送。
 */
static uint8_t AppUI_DrawMascot(void)
{
  const UI_IndexedImage *image = UI_AssetGetMascot(s_mascot_frame); /* 帧资源位于外挂 Flash，入队和同步绘制期间保持不变。 */

  /* 外挂 Flash 动画尚未接入时资源为空，不产生任何绘制命令。 */
  if (image == NULL) return 1U;

  if (s_page == APP_UI_PAGE_IDLE)
  {
    /* 192x160 保持 6:5 比例，水平居中且屏幕上下各留 5 像素；透明底跟随页面渐变。 */
    return UI_DrawBitmapScaledGradient(image, 64, 5, 192U, 160U);
  }
  if (s_page == APP_UI_PAGE_CHARGE)
  {
    /* 分组21设计稿心宝位于右侧、进度条上方；96x80 为原始 48x40 的 2 倍整数放大。 */
    return UI_DrawBitmapScaledGradient(image, 188, 26, 96U, 80U);
  }

  return 1U; /* 其他页面没有吉祥物，视为无需排队的成功空操作。 */
}

/**
 * @brief  提交总功率页某一行的静态橙色端口徽标，仅在整页绘制时调用。
 * @param  row 自上而下的显示行号：0=C1，1=C2，2=A1。
 * @retval 1 表示命令已入队，0 表示行号越界或入队失败。
 */
static uint8_t AppUI_DrawChargeRowBadge(uint8_t row)
{
  static const uint8_t row_order[APP_UI_PORT_COUNT] = {
    APP_UI_PORT_C1, APP_UI_PORT_C2, APP_UI_PORT_A1 /* 自上而下：C1、C2、A1，对应设计稿 C1/A1/A2 三行。 */
  };
  static const char *const port_names[APP_UI_PORT_COUNT] = {"C1", "C2", "A1"}; /* 按快照下标索引的名称。 */
  static const int16_t row_cy[APP_UI_PORT_COUNT] = {24, 68, 112}; /* 三行圆心/条中心 Y，按设计稿 0.2 等比换算。 */
  uint8_t accepted = 1U;     /* 聚合入队结果。 */
  uint8_t index;             /* 本行对应的端口下标。 */
  int16_t cy;                /* 本行圆心 Y。 */
  const char *name;          /* 端口固定名称。 */

  /* 越界行号不访问查找表。 */
  if (row >= APP_UI_PORT_COUNT) return 0U;
  index = row_order[row];
  cy = row_cy[row];
  name = port_names[index];

  /* 实际橙色实心圆徽标：圆心 (31,cy)、半径 15，白色大号端口名。 */
  accepted &= UI_DrawFillCircle(31, cy, 15U, UI_COLOR_ORANGE);
  {
    uint16_t nw = UI_TextWidth(name, 2U); /* 2 倍字号，白色字母居中。 */
    accepted &= UI_DrawTextEx((int16_t)(31 - (nw / 2U)), (int16_t)(cy - 7),
                              name, 2U, 1U, UI_COLOR_WHITE, UI_COLOR_ORANGE);
  }
  return accepted;
}

/**
 * @brief  提交总功率页某一行的进度条，仅填充百分比变化时单独刷新。
 * @param  row 自上而下的显示行号：0=C1，1=C2，2=A1。
 * @retval 1 表示命令已入队，0 表示行号越界或入队失败。
 * @note   覆盖区 x=54..245，与左侧徽标（16..46）和右侧数字区（246..307）互不重叠。
 */
static uint8_t AppUI_DrawChargeRowBar(uint8_t row)
{
  static const uint8_t row_order[APP_UI_PORT_COUNT] = {
    APP_UI_PORT_C1, APP_UI_PORT_C2, APP_UI_PORT_A1
  };
  static const int16_t row_cy[APP_UI_PORT_COUNT] = {24, 68, 112};
  int16_t cy;            /* 本行进度条垂直中心。 */
  uint8_t percent;       /* 实际输出 / 该口最大功率。 */

  /* 越界行号不访问查找表。 */
  if (row >= APP_UI_PORT_COUNT) return 0U;
  cy = row_cy[row];
  percent = AppUI_PortPercent(row_order[row]);

  /* 只覆盖条形槽位，徽标和右侧数字一个字节都不改写。 */
  return (uint8_t)(UI_DrawGradientRect(54, (int16_t)(cy - 13), 192U, 26U) &
                   UI_DrawRoundBar(57, (int16_t)(cy - 10), 186U, 20U, percent,
                                   UI_COLOR_ORANGE, UI_COLOR_GRAY_TRACK));
}

/**
 * @brief  提交总功率页某一行右侧的实际功率数字，仅数值文本变化时单独刷新。
 * @param  row 自上而下的显示行号：0=C1，1=C2，2=A1。
 * @retval 1 表示命令已入队，0 表示行号越界或入队失败。
 * @note   覆盖区 x=246..307，与左侧进度条区（54..245）互不重叠；最长 5 字符数值从 248 起。
 */
static uint8_t AppUI_DrawChargeRowText(uint8_t row)
{
  static const uint8_t row_order[APP_UI_PORT_COUNT] = {
    APP_UI_PORT_C1, APP_UI_PORT_C2, APP_UI_PORT_A1
  };
  static const int16_t row_cy[APP_UI_PORT_COUNT] = {24, 68, 112};
  char text[12];             /* 局部格式化数组，入队时被复制。 */
  uint8_t accepted = 1U;     /* 聚合入队结果。 */
  uint8_t index;             /* 本行对应的端口下标。 */
  int16_t cy;                /* 本行文本垂直中心。 */

  /* 越界行号不访问查找表。 */
  if (row >= APP_UI_PORT_COUNT) return 0U;
  index = row_order[row];
  cy = row_cy[row];

  /* 最右侧显示各口实际充电功率：有输出就显示数值，无输出显示 --W（与分组7设计稿一致）。 */
  if (s_ports[index].status == APP_UI_PORT_ACTIVE)
  {
    /* A1 使用 100mW 量化，保留一位小数；C 口仍为整数 W。 */
    AppUI_FormatDecimal(text, s_ports[index].power_mw, 1000U,
                        (index == APP_UI_PORT_A1) ? 1U : 0U, 'W');
  }
  else
  {
    text[0] = '-'; text[1] = '-'; text[2] = 'W'; text[3] = '\0'; /* 无输出占位，保留 W 单位。 */
  }
  accepted &= UI_DrawGradientRect(246, (int16_t)(cy - 11), 62U, 22U);
  accepted &= UI_DrawTextGradientEx((int16_t)(306 - UI_TextWidth(text, 2U)),
                                    (int16_t)(cy - 7), text, 2U, 1U,
                                    UI_COLOR_WHITE);
  return accepted;
}

/**
 * @brief  提交总功率页单行完整数据，用于整页绘制。
 * @param  row 自上而下的显示行号：0=C1，1=C2，2=A1。
 * @retval 1 表示该行命令均已入队，0 表示行号越界或入队失败。
 */
static uint8_t AppUI_DrawChargeRow(uint8_t row)
{
  uint8_t accepted = 1U; /* 聚合徽标、进度条和数字三个槽位。 */

  accepted &= AppUI_DrawChargeRowBadge(row);
  accepted &= AppUI_DrawChargeRowBar(row);
  accepted &= AppUI_DrawChargeRowText(row);
  return accepted;
}

/**
 * @brief  提交总功率页底部的静态分隔线、放大橙点与「总功率」标签，仅在整页绘制时调用。
 * @param  无。
 * @retval 1 表示命令均已入队，0 表示入队失败。
 */
static uint8_t AppUI_DrawChargeBottomStatic(void)
{
  uint8_t accepted = 1U; /* 聚合入队结果。 */

  accepted &= UI_DrawFillRect(13, 136, 294U, 2U, UI_COLOR_WHITE);          /* 白色分隔线。 */
  accepted &= UI_DrawFillCircle(20, 154, 7U, UI_COLOR_ORANGE);             /* 橙色圆点放大到直径 15，与总功率垂直居中。 */
  accepted &= UI_LangDraw(UI_LANG_TOTAL, 34, 144, 2U, 1U,                  /* 英文 TOTAL 2 倍 / 中文「总功率」64x20 位图。 */
                          UI_COLOR_GRAY_TEXT);
  return accepted;
}

/* 底部 3x7 1bit 陡峭斜杠：2 倍放大为 6x14，比 5x7 ASCII '/'（10x14）更贴近分组7设计稿斜率。 */
static const uint8_t s_bottom_slash_rows[7][1] =
{
  {0x20U}, /* ..# */
  {0x20U}, /* ..# */
  {0x40U}, /* .#. */
  {0x40U}, /* .#. */
  {0x40U}, /* .#. */
  {0x80U}, /* #.. */
  {0x80U}  /* #.. */
};
static const uint16_t s_bottom_slash_palette[2] =
{
  0x0000U, /* 索引 0：透明，取页面渐变背景。 */
  0xFFFFU  /* 索引 1：笔画占位，绘制时着前景色。 */
};
static const UI_IndexedImage s_bottom_slash =
{
  3U, 7U, 1U, 0U,
  (const char *)s_bottom_slash_rows,
  s_bottom_slash_palette
};
#define APP_UI_BOTTOM_SLASH_WIDTH  6U  /* 3x7 放大 2 倍后的斜杠宽。 */
#define APP_UI_BOTTOM_SLASH_HEIGHT 14U /* 与 2 倍 5x7 数字同高。 */
#define APP_UI_BOTTOM_SLASH_GAP    3U  /* 斜杠前后留白：紧密但不与数字粘连。 */

/**
 * @brief  提交总功率页底部已用/总预算数值，仅数值变化时单独刷新。
 * @param  无。
 * @retval 1 表示命令均已入队，0 表示入队失败。
 * @note   覆盖区 x=184..307 与左侧静态「总功率」（中文 34..98、英文 TOTAL 34..92）互不重叠；字号 2 倍与行内右侧数值一致。
 *         斜杠改用 3x7 陡峭 1bit 位图（6x14），前后各留 3px 空白，紧密且不粘连。
 */
static uint8_t AppUI_DrawChargeBottom(void)
{
  char total_used[8];        /* 已用总功率文本。 */
  char total_max[8];         /* 总预算文本。 */
  uint8_t accepted = 1U;     /* 聚合入队结果。 */
  uint16_t used_w;           /* 已用功率宽度。 */
  uint16_t max_w;            /* 总预算宽度。 */
  uint16_t full_w;           /* 三段加两侧留白的总宽。 */
  int16_t base_x;            /* 整串右对齐起点。 */
  int16_t slash_x;           /* 陡峭斜杠起点。 */
  int16_t max_x;             /* 总预算起点。 */
  PowerAllocator_Plan plan;  /* 读取总预算用于底部显示。 */

  PowerAllocator_GetPlan(&plan);                                           /* 取当前计划。 */
  AppUI_FormatDecimal(total_used, AppUI_TotalPower(), 1000U, 0U, 'W');     /* 已用功率。 */
  AppUI_FormatDecimal(total_max, plan.total_limit_mw, 1000U, 0U, 'W');     /* 总预算。 */

  used_w = UI_TextWidth(total_used, 2U);                 /* 已用功率宽度。 */
  max_w = UI_TextWidth(total_max, 2U);                   /* 总预算宽度。 */
  full_w = (uint16_t)(used_w + APP_UI_BOTTOM_SLASH_WIDTH + max_w +
                      (2U * APP_UI_BOTTOM_SLASH_GAP));   /* 含两侧留白的总宽。 */
  base_x = (int16_t)(306 - full_w);                      /* 整串右对齐起点。 */
  slash_x = (int16_t)(base_x + used_w + APP_UI_BOTTOM_SLASH_GAP);
  max_x = (int16_t)(slash_x + APP_UI_BOTTOM_SLASH_WIDTH + APP_UI_BOTTOM_SLASH_GAP);

  accepted &= UI_DrawGradientRect(184, 142, 124U, 24U); /* 覆盖最宽「100W / 100W」且不碰左侧「总功率」。 */
  accepted &= UI_DrawTextGradientEx(base_x, 147, total_used, 2U, 1U,
                                    UI_COLOR_WHITE);                       /* 已用功率：白色，2 倍字号。 */
  accepted &= UI_DrawBitmapScaledGradientTint(&s_bottom_slash, slash_x, 147,
                                              APP_UI_BOTTOM_SLASH_WIDTH,
                                              APP_UI_BOTTOM_SLASH_HEIGHT,
                                              UI_COLOR_GRAY_TEXT);          /* 陡峭斜杠：灰色，带渐变透明底。 */
  accepted &= UI_DrawTextGradientEx(max_x, 147, total_max, 2U, 1U,
                                    UI_COLOR_GRAY_TEXT);                   /* 总预算：灰色，与斜杠隔开。 */

  return accepted;
}

/**
 * @brief  提交总功率页整块数据区（三行明细 + 底部总功率），用于整页绘制。
 * @param  无。
 * @retval 1 表示整批数据命令均已入队，0 表示至少一条命令未入队。
 */
static uint8_t AppUI_DrawChargeData(void)
{
  uint8_t accepted = 1U; /* 聚合入队结果。 */
  uint8_t row;           /* 自上而下的行号。 */

  /* 遍历三行端口，再追加底部总功率行。 */
  for (row = 0U; row < APP_UI_PORT_COUNT; row++)
  {
    accepted &= AppUI_DrawChargeRow(row);
  }
  accepted &= AppUI_DrawChargeBottomStatic();
  accepted &= AppUI_DrawChargeBottom();
  return accepted;
}

/* 充电主页（分组21设计稿）进度条与小火箭的布局常量，整页与局部刷新共用。 */
#define APP_UI_CHARGE_BAR_X         28U   /* 进度条左边界。 */
#define APP_UI_CHARGE_BAR_Y         110U  /* 进度条上边界。 */
#define APP_UI_CHARGE_BAR_W         264U  /* 进度条总宽，264/4=66 像素每档。 */
#define APP_UI_CHARGE_BAR_H         18U   /* 进度条高度。 */
#define APP_UI_CHARGE_ROCKET_W      16U   /* 小火箭宽度。 */
#define APP_UI_CHARGE_ROCKET_H      16U   /* 小火箭高度。 */
#define APP_UI_CHARGE_ROCKET_PAD    6U    /* 小火箭距橙色段右端的内边距。 */

/**
 * @brief  提交充电主页静态标题：语言包标题与设计稿黄色闪电图标。
 * @param  无。
 * @retval 1 表示文字与闪电命令均已入队。
 * @note   中英标题共用 (30,70) 起点与 124x24 槽位：中文「智能充电」23px 高，
 *         英文 "SMART CHARGE" 为 Impact 窄体 20px 高、底边与中文齐平；
 *         黄色闪电固定 x=160（30+124+6），两种语言位置完全一致，右侧 x>=188 留给吉祥物。
 */
static uint8_t AppUI_DrawChargeTitle(void)
{
  uint8_t accepted = 1U; /* 聚合文字与图标的入队结果。 */

  accepted &= UI_LangDraw(UI_LANG_CHARGE_TITLE, 30, 70, 3U, 1U, UI_COLOR_TEXT);
  accepted &= UI_DrawBitmapScaledGradient(UI_AssetGetChargeBolt(), 160, 72,
                                           UI_ASSET_CHARGE_BOLT_WIDTH,
                                           UI_ASSET_CHARGE_BOLT_HEIGHT); /* 透明底跟随页面渐变。 */
  return accepted;
}

/**
 * @brief  提交充电主页 1/4~4/4 进度条与跟随移动的小火箭。
 * @param  无。
 * @retval 1 表示进度条与火箭命令均已入队，0 表示队列满。
 * @note   仅刷新进度条所在区域，标题、心宝与背景完全不动；
 *         火箭透明像素填橙色，与填充段无缝融合。
 */
static uint8_t AppUI_DrawChargeBar(void)
{
  uint8_t percent = (uint8_t)(s_charge_bar_step * (100U / APP_UI_CHARGE_BAR_STEPS)); /* 25/50/75/100。 */
  int16_t fill_w = (int16_t)((APP_UI_CHARGE_BAR_W * s_charge_bar_step) / APP_UI_CHARGE_BAR_STEPS);
  int16_t rocket_x = (int16_t)APP_UI_CHARGE_BAR_X + fill_w -
                     (int16_t)(APP_UI_CHARGE_ROCKET_W + APP_UI_CHARGE_ROCKET_PAD);
  int16_t rocket_y = (int16_t)(APP_UI_CHARGE_BAR_Y +
                               ((APP_UI_CHARGE_BAR_H - APP_UI_CHARGE_ROCKET_H) / 2U));
  uint8_t accepted = 1U; /* 聚合进度条与火箭的入队结果。 */

  accepted &= UI_DrawRoundBar(APP_UI_CHARGE_BAR_X, APP_UI_CHARGE_BAR_Y,
                              APP_UI_CHARGE_BAR_W, APP_UI_CHARGE_BAR_H,
                              percent, UI_COLOR_ORANGE, UI_COLOR_GRAY_TRACK);
  accepted &= UI_DrawBitmap(UI_AssetGetChargeRocket(), rocket_x, rocket_y, 1U,
                            UI_COLOR_ORANGE); /* 火箭内部透明像素恢复橙色填充。 */
  return accepted;
}

/**
 * @brief  按分组21设计稿提交充电主页命令：英文标题、心宝和循环进度条。
 * @param  无。
 * @retval 1 表示整批命令均已入队，0 表示至少一条命令未入队。
 * @note   本函数只入队，实际 SPI 发送由后续 UI_DrawProcess() 完成。
 */
static uint8_t AppUI_DrawChargeHome(void)
{
  uint8_t accepted = 1U; /* 聚合主页所有命令的入队结果。 */

  accepted &= AppUI_DrawChargeTitle(); /* 英文标题与黄色闪电。 */
  accepted &= AppUI_DrawMascot();      /* 心宝动画帧。 */
  accepted &= AppUI_DrawChargeBar();   /* 1/4~4/4 进度条与小火箭。 */
  return accepted;
}

/**
 * @brief  提交总功率页命令：三路端口功率明细（A1/C1/C2）与底部总功率。
 * @param  无。
 * @retval 1 表示整批命令均已入队，0 表示至少一条命令未入队。
 * @note   布局贴合设计稿：三行“徽标 + 进度条 + 功率”，底部一行为已用/总预算。
 */
static uint8_t AppUI_DrawTotalPowerPage(void)
{
  uint8_t accepted = 1U; /* 聚合总功率页所有命令的入队结果。 */

  accepted &= AppUI_DrawChargeData(); /* 三行端口明细和底部总功率。 */
  return accepted;
}

/* 模式页按设计稿横排三列，每列四字模式拆成上下两行（每行两字），不显示功率：
 * 三列中心 x=74/160/246，橙框 86x80 @y=64，两行文字 y=78 / y=109。
 * 整页绘制与橙色框局部移动共用同一组坐标，保证无接缝。 */
#define APP_UI_MODE_BOX_W        86U  /* 选中框宽度。 */
#define APP_UI_MODE_BOX_H        80U  /* 选中框高度。 */
#define APP_UI_MODE_BOX_Y        64U  /* 选中框顶部 Y。 */
#define APP_UI_MODE_BOX_RADIUS   16U  /* 选中框圆角半径。 */
#define APP_UI_MODE_BOX_LINE     3U   /* 选中框描边线宽。 */
#define APP_UI_MODE_LINE1_Y      78U  /* 第一行两字（护机/智能/性能）顶部 Y。 */
#define APP_UI_MODE_LINE2_Y      109U /* 第二行「模式」顶部 Y。 */

/**
 * @brief  计算第 index 个模式列的水平中心 X。
 * @param  index：模式枚举下标 0~2（护机、智能、性能）。
 * @retval 该列水平中心 X。
 */
static uint16_t AppUI_ModeCenterX(uint8_t index)
{
  static const uint16_t centers[POWER_ALLOCATOR_MODE_COUNT] = {74U, 160U, 246U};
  if (index >= POWER_ALLOCATOR_MODE_COUNT) return (uint16_t)(LCD_WIDTH / 2U);
  return centers[index];
}

/**
 * @brief  计算第 index 个模式选中框的左边 X 坐标。
 * @param  index：模式枚举下标 0~2。
 * @retval 选中框左上角 X。
 */
static uint16_t AppUI_ModeBoxX(uint8_t index)
{
  return (uint16_t)(AppUI_ModeCenterX(index) - (APP_UI_MODE_BOX_W / 2U));
}

/**
 * @brief  提交三档充电模式页命令：横向三个选项框，选中项用橙色圆角框突出。
 * @param  无。
 * @retval 1 表示全部命令已入队，0 表示至少一条命令未入队且必须保留整页脏标志。
 * @note   浏览只修改 s_settings_mode，双击确认前不会调用功率选择接口。
 *         本函数不直接操作 LCD，实际绘制留给后续 UI_DrawProcess()。
 */
static uint8_t AppUI_DrawSettings(void)
{
  uint8_t accepted = 1U; /* 聚合每个设置页命令的接收结果，任一失败都必须重试整页。 */
  uint8_t i;             /* 当前模式枚举下标。 */

  /* 顶部居中操作提示：中英均为同字体 17px 高 1bit 位图，按当前语言自动居中。 */
  accepted &= UI_LangDrawCentered(UI_LANG_MODE_HINT, (int16_t)(LCD_WIDTH / 2U), 23,
                                  2U, 1U, UI_COLOR_MUTED);

  /* 按设计稿横排三列：每列两行「护机/智能/性能」+「模式」，无功率数字。 */
  for (i = 0U; i < POWER_ALLOCATOR_MODE_COUNT; i++)
  {
    PowerAllocator_Mode mode = (PowerAllocator_Mode)i; /* 将循环下标还原为模式枚举。 */
    uint16_t center = AppUI_ModeCenterX(i);   /* 当前列水平中心。 */
    uint16_t bx = AppUI_ModeBoxX(i);          /* 当前列选中框左边 X。 */
    UI_LangId line1_id = AppUI_ModeLine1LangId(mode); /* 第一行两字名称编号。 */

    /* 仅当前临时选中的模式绘制橙色圆角选中框。 */
    if (mode == s_settings_mode)
    {
      accepted &= UI_DrawRoundRectOutline((int16_t)bx, (int16_t)APP_UI_MODE_BOX_Y,
                                          APP_UI_MODE_BOX_W, APP_UI_MODE_BOX_H,
                                          APP_UI_MODE_BOX_RADIUS, APP_UI_MODE_BOX_LINE,
                                          UI_COLOR_ORANGE);
    }
    /* 第一行两字与第二行「模式」：中英均用同款微软雅黑 1bit 点阵（墨迹 18px 高、起点 y=1），水平居中。 */
    accepted &= UI_LangDrawCentered(line1_id, (int16_t)center,
                                    (int16_t)APP_UI_MODE_LINE1_Y,
                                    5U, 2U, UI_COLOR_TEXT);
    accepted &= UI_LangDrawCentered(UI_LANG_MODE_LINE2, (int16_t)center,
                                    (int16_t)APP_UI_MODE_LINE2_Y,
                                    5U, 2U, UI_COLOR_TEXT);
  }

  /* 记录本批整页已画出的橙色框位置，后续单击只需局部移动，不再整屏重绘。 */
  s_settings_drawn_mode = (uint8_t)s_settings_mode;
  return accepted; /* 所有提示文字和模式框入队后才返回成功。 */
}

/**
 * @brief  只移动橙色选中框：旧框描边恢复渐变背景，新框描边刷橙色，显示内容一律不重绘。
 * @param  无。
 * @retval 1 表示无需重绘或命令全部入队成功，0 表示队列满需保留脏标志重试。
 * @note   UI_DrawRoundRectStroke() 按行分段只改写 3 像素宽描边带，框内文字、
 *         图标和背景一个字节都不动；渐变由绝对坐标计算，擦除后与整页背景逐像素一致。
 */
static uint8_t AppUI_DrawSettingsCursor(void)
{
  uint8_t accepted = 1U;  /* 聚合局部命令入队结果。 */
  uint8_t old_index;      /* 屏幕上当前橙色框所在模式下标。 */
  uint8_t new_index;      /* 本次单击后应高亮的模式下标。 */

  if (s_settings_drawn_mode == (uint8_t)s_settings_mode) return 1U; /* 位置未变，无需绘制。 */

  /* 尚未记录已绘制位置时退化为一次整页提交，保证状态一致。 */
  if (s_settings_drawn_mode >= POWER_ALLOCATOR_MODE_COUNT)
  {
    return AppUI_DrawSettings();
  }

  old_index = s_settings_drawn_mode;
  new_index = (uint8_t)s_settings_mode;

  /* 1) 旧框：仅把 3px 橙色描边恢复为页面渐变背景，不碰框内文字与底色。 */
  accepted &= UI_DrawRoundRectStroke((int16_t)AppUI_ModeBoxX(old_index),
                                     (int16_t)APP_UI_MODE_BOX_Y,
                                     APP_UI_MODE_BOX_W, APP_UI_MODE_BOX_H,
                                     APP_UI_MODE_BOX_RADIUS, APP_UI_MODE_BOX_LINE,
                                     0U, 1U);
  /* 2) 新框：仅把 3px 描边刷成橙色，不碰框内文字与底色。 */
  accepted &= UI_DrawRoundRectStroke((int16_t)AppUI_ModeBoxX(new_index),
                                     (int16_t)APP_UI_MODE_BOX_Y,
                                     APP_UI_MODE_BOX_W, APP_UI_MODE_BOX_H,
                                     APP_UI_MODE_BOX_RADIUS, APP_UI_MODE_BOX_LINE,
                                     UI_COLOR_ORANGE, 0U);

  /* 全部入队成功后才更新已绘制位置；失败时保留脏标志，下一轮按同样坐标幂等重试。 */
  if (accepted != 0U)
  {
    s_settings_drawn_mode = new_index;
  }
  return accepted;
}

/* ======================== 设置主页与语言子页 ========================
 * 齿轮页长按 2 秒先进入设置主页（上下两项：充电模式 / 语言切换），
 * 单击上下切换，双击进入对应子页；语言子页左右两列「中文 / English」，
 * 双击确认后调用 UI_LanguageSet() 并回空闲动画页。
 * 两项与两列共用同一套橙色圆角框坐标，整页绘制与局部移动严格对齐。 */
#define APP_UI_SETTINGS_BOX_W      212U /* 设置主页选中框宽度，容纳中英两版文案与固定图标。 */
#define APP_UI_SETTINGS_BOX_H       48U /* 设置主页选中框高度。 */
#define APP_UI_SETTINGS_BOX_Y0      38U /* 第一项（充电模式）选中框顶部 Y。 */
#define APP_UI_SETTINGS_ITEM_STEP   56U /* 上下两项选中框的垂直间距。 */
#define APP_UI_SETTINGS_BOX_RADIUS  20U /* 设置主页选中框圆角半径。 */
#define APP_UI_SETTINGS_ICON_SIZE   28U /* 图标外接尺寸，两行严格一致。 */
#define APP_UI_SETTINGS_ICON_GAP    14U /* 图标与文案之间的留白。 */
#define APP_UI_SETTINGS_ICON_OFFSET 28U /* 图标距选中框左边的固定偏移，切语言不移动。 */
#define APP_UI_LANG_TEXT_CY        104U /* 语言子页两列文字的垂直中心，与 MODE 框中心一致。 */
/* 语言子页专用选中框：比模式页更宽以容纳 English，两列中心内移留出屏幕边距。 */
#define APP_UI_LANG_BOX_W          112U
#define APP_UI_LANG_BOX_RADIUS     20U

/**
 * @brief  计算设置主页第 item 项选中框左上角 Y。
 * @param  item：0=充电模式，1=语言切换。
 * @retval 选中框顶部 Y 坐标。
 */
static int16_t AppUI_SettingsBoxY(uint8_t item)
{
  return (int16_t)(APP_UI_SETTINGS_BOX_Y0 + (uint16_t)item * APP_UI_SETTINGS_ITEM_STEP);
}

/**
 * @brief  计算语言子页第 index 列的水平中心 X（左中文、右 English）。
 * @param  index：0=中文，1=English。
 * @retval 该列水平中心 X。
 */
static uint16_t AppUI_LangCenterX(uint8_t index)
{
  return (index == 0U) ? 96U : 224U;
}

/**
 * @brief  把语言枚举换算为语言子页的列号（0=左列中文，1=右列 English）。
 * @param  language：UI_LANG_CN 或 UI_LANG_EN。
 * @retval 列号 0 或 1。
 * @note   UI_LANG_EN=0、UI_LANG_CN=1 与左右列顺序相反，所有绘制与光标比较都经此转换，
 *         避免把列号直接传给 UI_LanguageSet() 导致选中文出英文、选英文出中文。
 */
static uint8_t AppUI_LangColumn(uint8_t language)
{
  return (language == UI_LANG_CN) ? 0U : 1U;
}

/**
 * @brief  提交设置主页整页命令：上下两项「充电模式 / 语言切换」，选中项橙色圆角框。
 * @param  无。
 * @retval 1 表示全部命令已入队，0 表示队列满需保留整页脏标志。
 * @note   两个图标直接取「分组 22」设计稿裁图的 1bit 点阵，尺寸同为 28x28，
 *         icon_x 固定在橙框左侧偏移 28 像素，icon_y 与各自文字垂直居中：
 *         上下两项图标严格对齐，中英文切换时图标坐标绝不动，只有文字宽度变化。
 */
static uint8_t AppUI_DrawSettingsMain(void)
{
  uint8_t accepted = 1U;
  uint8_t item;
  UI_LangId ids[2] = {UI_LANG_SETTINGS_CHARGE_MODE, UI_LANG_SETTINGS_LANGUAGE};
  int16_t box_x = (int16_t)((LCD_WIDTH - APP_UI_SETTINGS_BOX_W) / 2U);
  int16_t icon_x = (int16_t)(box_x + APP_UI_SETTINGS_ICON_OFFSET);
  int16_t text_x = (int16_t)(icon_x + APP_UI_SETTINGS_ICON_SIZE + APP_UI_SETTINGS_ICON_GAP);

  for (item = 0U; item < 2U; item++)
  {
    int16_t box_y = AppUI_SettingsBoxY(item);
    uint16_t text_h = UI_LangHeight(ids[item], 2U, 1U);
    int16_t icon_y = (int16_t)(box_y + ((APP_UI_SETTINGS_BOX_H - APP_UI_SETTINGS_ICON_SIZE) / 2U));
    int16_t text_y = (int16_t)(box_y + ((APP_UI_SETTINGS_BOX_H - (int16_t)text_h) / 2U));

    /* 橙色选中框只画当前项，随后绘制设计稿图标与文案。 */
    if (item == s_settings_item)
    {
      accepted &= UI_DrawRoundRectOutline(box_x, box_y, APP_UI_SETTINGS_BOX_W,
                                          APP_UI_SETTINGS_BOX_H,
                                          APP_UI_SETTINGS_BOX_RADIUS,
                                          APP_UI_MODE_BOX_LINE, UI_COLOR_ORANGE);
    }
    if (item == 0U)
    {
      accepted &= UI_DrawBitmapScaledGradientTint(&s_ui_icon_GRID, icon_x, icon_y,
                                                  APP_UI_SETTINGS_ICON_SIZE,
                                                  APP_UI_SETTINGS_ICON_SIZE,
                                                  UI_COLOR_TEXT);
    }
    else
    {
      accepted &= UI_DrawBitmapScaledGradientTint(&s_ui_icon_GLOBE, icon_x, icon_y,
                                                  APP_UI_SETTINGS_ICON_SIZE,
                                                  APP_UI_SETTINGS_ICON_SIZE,
                                                  UI_COLOR_TEXT);
    }
    accepted &= UI_LangDraw(ids[item], text_x, text_y, 2U, 1U, UI_COLOR_TEXT);
  }

  s_settings_drawn_item = s_settings_item;
  return accepted;
}

/**
 * @brief  只移动设置主页橙色选中框：旧框恢复渐变背景，新框刷橙色。
 * @param  无。
 * @retval 1 表示无需重绘或命令全部入队成功，0 表示队列满需重试。
 */
static uint8_t AppUI_DrawSettingsMainCursor(void)
{
  uint8_t accepted = 1U;
  int16_t box_x = (int16_t)((LCD_WIDTH - APP_UI_SETTINGS_BOX_W) / 2U);
  uint8_t old_item;
  uint8_t new_item;

  if (s_settings_drawn_item == s_settings_item) return 1U;
  if (s_settings_drawn_item >= 2U) return AppUI_DrawSettingsMain();

  old_item = s_settings_drawn_item;
  new_item = s_settings_item;
  accepted &= UI_DrawRoundRectStroke(box_x, AppUI_SettingsBoxY(old_item),
                                     APP_UI_SETTINGS_BOX_W, APP_UI_SETTINGS_BOX_H,
                                     APP_UI_SETTINGS_BOX_RADIUS, APP_UI_MODE_BOX_LINE,
                                     0U, 1U);
  accepted &= UI_DrawRoundRectStroke(box_x, AppUI_SettingsBoxY(new_item),
                                     APP_UI_SETTINGS_BOX_W, APP_UI_SETTINGS_BOX_H,
                                     APP_UI_SETTINGS_BOX_RADIUS, APP_UI_MODE_BOX_LINE,
                                     UI_COLOR_ORANGE, 0U);
  if (accepted != 0U)
  {
    s_settings_drawn_item = new_item;
  }
  return accepted;
}

/**
 * @brief  提交语言子页整页命令：居中「双击选择」提示 + 「中文 / English」双列，选中项橙色框。
 * @param  无。
 * @retval 1 表示全部命令已入队，0 表示队列满需保留整页脏标志。
 * @note   两列标签固定为「中文」和 "English"，不随当前界面语言改变；只有橙色框随选择移动。
 *         两列使用同款微软雅黑 1bit 点阵（同为 24px 墨迹高、y=3..26 同水平线），
 *         明显大于顶部 12px 灰色提示，在 112x80 橙框内水平垂直居中。
 */
static uint8_t AppUI_DrawLanguagePage(void)
{
  uint8_t accepted = 1U;
  uint8_t index;
  const UI_IndexedImage *const labels[2] = {&s_ui_LANG_OPT_CN, &s_ui_LANG_OPT_EN};

  /* 顶部灰色操作提示，与模式页位置、字号保持一致。 */
  accepted &= UI_LangDrawCentered(UI_LANG_MODE_HINT, (int16_t)(LCD_WIDTH / 2U), 23,
                                  2U, 1U, UI_COLOR_MUTED);

  for (index = 0U; index < 2U; index++)
  {
    uint16_t center = AppUI_LangCenterX(index);
    uint16_t bx = (uint16_t)(center - (APP_UI_LANG_BOX_W / 2U));
    const UI_IndexedImage *image = labels[index];

    if (AppUI_LangColumn(s_language_sel) == index)
    {
      accepted &= UI_DrawRoundRectOutline((int16_t)bx, (int16_t)APP_UI_MODE_BOX_Y,
                                          APP_UI_LANG_BOX_W, APP_UI_MODE_BOX_H,
                                          APP_UI_LANG_BOX_RADIUS, APP_UI_MODE_BOX_LINE,
                                          UI_COLOR_ORANGE);
    }
    accepted &= UI_DrawBitmapScaledGradientTint(image,
                                                (int16_t)(center - (image->width / 2U)),
                                                (int16_t)(APP_UI_LANG_TEXT_CY -
                                                          (image->height / 2U)),
                                                image->width, image->height,
                                                UI_COLOR_TEXT);
  }

  s_language_drawn_sel = s_language_sel;
  return accepted;
}

/**
 * @brief  只移动语言子页橙色选中框：旧框恢复渐变背景，新框刷橙色。
 * @param  无。
 * @retval 1 表示无需重绘或命令全部入队成功，0 表示队列满需重试。
 */
static uint8_t AppUI_DrawLanguageCursor(void)
{
  uint8_t accepted = 1U;
  uint8_t old_index;
  uint8_t new_index;

  if (s_language_drawn_sel == s_language_sel) return 1U;
  if (s_language_drawn_sel > UI_LANG_CN) return AppUI_DrawLanguagePage();

  old_index = AppUI_LangColumn(s_language_drawn_sel);
  new_index = AppUI_LangColumn(s_language_sel);
  accepted &= UI_DrawRoundRectStroke((int16_t)(AppUI_LangCenterX(old_index) -
                                               (APP_UI_LANG_BOX_W / 2U)),
                                     (int16_t)APP_UI_MODE_BOX_Y,
                                     APP_UI_LANG_BOX_W, APP_UI_MODE_BOX_H,
                                     APP_UI_LANG_BOX_RADIUS, APP_UI_MODE_BOX_LINE,
                                     0U, 1U);
  accepted &= UI_DrawRoundRectStroke((int16_t)(AppUI_LangCenterX(new_index) -
                                               (APP_UI_LANG_BOX_W / 2U)),
                                     (int16_t)APP_UI_MODE_BOX_Y,
                                     APP_UI_LANG_BOX_W, APP_UI_MODE_BOX_H,
                                     APP_UI_LANG_BOX_RADIUS, APP_UI_MODE_BOX_LINE,
                                     UI_COLOR_ORANGE, 0U);
  if (accepted != 0U)
  {
    s_language_drawn_sel = s_language_sel;
  }
  return accepted;
}

/**
 * @brief  提交齿轮设置提示页命令：代码绘制的齿轮图标 + 居中长按提示。
 * @param  无。
 * @retval 1 表示全部命令已入队，0 表示至少一条命令未入队。
 * @note   本页不响应单击和双击，只有长按2秒进入模式页；10秒无有效操作自动返回空闲页。
 * @note   齿轮按参考 UI 画成空心描边样式：6 个半圆缺口轮廓 + 空心轴孔圆环，无需图片素材；
 *         描边内外全部镂空露出页面渐变背景，整体尺寸约 80 像素，半圆缺口清晰可辨。
 */
static uint8_t AppUI_DrawGearPage(void)
{
  uint8_t accepted = 1U; /* 聚合齿轮图形和提示文字的入队结果。 */
  const int16_t cx = 160;/* 齿轮圆心 X，屏幕水平居中。 */
  const int16_t cy = 58; /* 齿轮圆心 Y，位于屏幕垂直居中位置偏上。 */
  /* 绘制参考 UI 风格的亮橙色空心描边齿轮，外轮廓半径 40，整体直径约 80 像素。 */
  accepted &= UI_DrawGearIcon(cx, cy, 40U, UI_COLOR_HEX(0xFF5A1F));

  /* 齿轮下方居中显示灰色长按提示：英文 2 倍 5x7 ASCII / 中文 198x22 位图。 */
  accepted &= UI_LangDrawCentered(UI_LANG_GEAR_HINT, (int16_t)(LCD_WIDTH / 2U), 110,
                                  2U, 1U, UI_COLOR_HEX(0x8C8C8C));
  return accepted; /* 调用者只在返回 1 时清除整页脏标志。 */
}

/**
 * @brief  提交过温页右侧温度数值和等级文字的绘制命令。
 * @param  无；使用进入过温页时保存的温度和等级。
 * @retval 1 表示全部命令已入队，0 表示至少一条命令未入队。
 * @note   文本尾部补空格到固定宽度，避免温度位数变化时右侧残留旧像素。
 */
static uint8_t AppUI_DrawOverTempValue(void)
{
  char text[12];                 /* 温度文本缓冲，UI 接口会立即复制内容。 */
  uint16_t value;                /* 温度绝对值，AppUI_FormatDecimal() 只接受无符号值。 */
  uint8_t index;                 /* 当前写入位置，用于负号和尾部补空格。 */
  UI_LangId level_id;            /* 等级文案编号：警告或严重。 */
  uint16_t level_color;          /* 等级文字和温度数值共用的强调色。 */
  uint8_t accepted = 1U;         /* 聚合温度与等级两条命令的入队结果。 */

  /* 负温度先写负号，再把绝对值格式化为一位小数并追加 C。 */
  value = (uint16_t)((s_overtemp_last_deci < 0) ? -s_overtemp_last_deci
                                                : s_overtemp_last_deci);
  index = 0U;
  if (s_overtemp_last_deci < 0) text[index++] = '-'; /* 保留零下温度的符号。 */
  AppUI_FormatDecimal(&text[index], (uint32_t)value, 10U, 1U, 'C'); /* 例如 62.5C。 */
  /* 移动到本次文本末尾，再补空格到固定宽度 8，覆盖上一次更长的文本区域。 */
  while (text[index] != '\0') index++;
  while (index < 8U) text[index++] = ' ';
  text[index] = '\0'; /* 以字符串结束符收尾。 */

  /* 60~75°C 用黄色警告，达到 75°C 后改用红色严重提示。 */
  level_id = (s_overtemp_last_level >= (uint8_t)NTC_LEVEL_PROTECT)
               ? UI_LANG_OVERTEMP_CRITICAL : UI_LANG_OVERTEMP_WARNING;
  level_color = (s_overtemp_last_level >= (uint8_t)NTC_LEVEL_PROTECT)
                  ? UI_COLOR_RED : UI_COLOR_YELLOW;

  /* 温度数值两倍字号，等级文字按当前语言绘制，均左对齐在标题下方。 */
  accepted &= UI_DrawTextGradient(134, 88, text, 2U, level_color);
  accepted &= UI_LangDraw(level_id, 134, 108, 1U, 1U, level_color);
  return accepted;
}

/**
 * @brief  提交全屏过温页内容：左侧温度计图标、标题和实时温度。
 * @param  无。
 * @retval 1 表示全部命令已入队，0 表示至少一条命令未入队。
 * @note   背景渐变已由 AppUI_DrawCurrentPage() 统一提交，本函数只画前景。
 * @note   温度计由圆角描边管身、内部水银柱和实心球部组成，无需图片素材。
 */
static uint8_t AppUI_DrawOverTemp(void)
{
  uint8_t accepted = 1U; /* 聚合图标、标题和温度区域的入队结果。 */

  /* 管身使用圆角描边，内部自动填充分页面渐变背景。 */
  accepted &= UI_DrawRoundRectOutline(58, 42, 20U, 56U, 10U, 4U, UI_COLOR_ORANGE);
  /* 水银柱填充在管身内部，从球部一直延伸到接近管口。 */
  accepted &= UI_DrawFillRect(64, 64, 8U, 44U, UI_COLOR_ORANGE);
  /* 球部为实心橙色圆，与管身底部重叠形成完整温度计。 */
  accepted &= UI_DrawFillCircle(68, 110, 14U, UI_COLOR_ORANGE);
  /* 右侧白色大字标题：英文 3 倍 / 中文 144x26 位图，位置固定 (134,54)。 */
  accepted &= UI_LangDraw(UI_LANG_OVERTEMP_TITLE, 134, 54, 3U, 1U, UI_COLOR_TEXT);
  /* 标题下方显示实时温度与等级。 */
  accepted &= AppUI_DrawOverTempValue();
  return accepted; /* 调用者只在返回 1 时清除整页脏标志。 */
}

/**
 * @brief  提交详情页左上橙色端口徽标。
 * @param  无；使用 s_detail_port 选择 C1、C2 或 A1。
 * @retval 1 表示命令已入队，0 表示端口越界或入队失败。
 */
static uint8_t AppUI_DrawDetailBadge(void)
{
  static const char *const port_names[APP_UI_PORT_COUNT] = {"C1", "C2", "A1"}; /* 端口固定名称。 */
  uint8_t accepted = 1U; /* 聚合入队结果。 */
  uint16_t nw;           /* 端口名文本宽度。 */

  /* 端口下标越界时不生成详情命令。 */
  if (s_detail_port >= APP_UI_PORT_COUNT) return 0U;

  /* 先用渐变背景覆盖徽标区域，便于切换端口时局部重绘。 */
  accepted &= UI_DrawGradientRect(26, 14, 54U, 54U);
  /* 左上圆形端口徽标：橙底白字，圆心 (53,41)、半径 23，对应设计稿 A1 圆。 */
  accepted &= UI_DrawDetailCircle(53, 41, 23U, UI_COLOR_ORANGE);
  nw = UI_TextWidthEx(port_names[s_detail_port], 5U, 2U); /* 2.5 倍字号，约 17px 高。 */
  accepted &= UI_DrawTextEx((int16_t)(53 - (nw / 2U)), 33, port_names[s_detail_port],
                            5U, 2U, UI_COLOR_WHITE, UI_COLOR_ORANGE);
  return accepted;
}

/**
 * @brief  提交详情页右上充电时长框的静态底板（白色圆角描边 + TIME + min）。
 * @param  无。
 * @retval 1 表示命令已入队，0 表示入队失败。
 * @note   仅在整页绘制时出现；分钟数变化时只调用 AppUI_DrawDetailTime() 刷新数字槽位，
 *         描边、时长标签和单位始终静止不动。
 *         所有文字底线统一对齐 y=48：中文 17px 点阵墨迹在槽内 y=1..15（绘制 y=33），
 *         英文 "TIME" / "MIN" 与数字均为 2 倍大写（14px 高，绘制 y=35），
 *         故中文标签与英文标签、数字三者字面底线完全齐平，数字不再偏上。
 *         单位固定左对齐到 263，数字右边界固定为 253（间距 10px，不再与单位挤在一起）。
 */
static uint8_t AppUI_DrawDetailTimeFrame(void)
{
  uint8_t accepted = 1U; /* 聚合入队结果。 */
  /* 中文点阵墨迹自带 1px 上留白，ASCII 2 倍字模顶格，按语言补偿 2px 使底线同为 y=48。 */
  int16_t text_y = (UI_LanguageGet() == UI_LANG_CN) ? 33 : 35;

  accepted &= UI_DrawGradientRect(108, 15, 202U, 52U);
  accepted &= UI_DrawDetailRoundRect(111, 18, 196U, 46U, 23U, 2U, UI_COLOR_WHITE);
  accepted &= UI_LangDraw(UI_LANG_DETAIL_TIME, 118, text_y, 2U, 1U, UI_COLOR_WHITE);
  accepted &= UI_LangDraw(UI_LANG_DETAIL_MINUTE, 263, text_y, 2U, 1U, UI_COLOR_WHITE);
  return accepted;
}

/**
 * @brief  提交详情页右上充电时长分钟数字，仅分钟数或插入状态变化时单独刷新。
 * @param  无；使用 s_detail_port 指向的端口快照。
 * @retval 1 表示命令已入队，0 表示端口越界或入队失败。
 * @note   覆盖区 (204,28,55,24) 位于描边框内部，与标签「充电时长」（118..200）和
 *         「分钟」单位（263..299）均不重叠；数字右对齐到 253，与单位留 10px 间距，
 *         位数变化时单位不动。
 */
static uint8_t AppUI_DrawDetailTime(void)
{
  uint8_t accepted = 1U;          /* 聚合入队结果。 */
  char num[8];                    /* 充电时长分钟数文本。 */
  int16_t right_x = 253;          /* 数字右边界固定，与单位左侧留 10px 间距。 */

  /* 端口下标越界时不生成详情命令。 */
  if (s_detail_port >= APP_UI_PORT_COUNT) return 0U;

  /* 只覆盖分钟数字槽位，白色描边、时长标签与单位一个字节都不改写。 */
  accepted &= UI_DrawGradientRect(204, 28, 55U, 24U);
  if ((s_ports[s_detail_port].status == APP_UI_PORT_ACTIVE) &&
      (s_attach_valid[s_detail_port] != 0U))
  {
    uint32_t elapsed = HAL_GetTick() - s_attach_tick[s_detail_port]; /* 无符号差值自然处理回绕。 */
    AppUI_FormatDecimal(num, elapsed / 60000U, 1U, 0U, 0); /* 分钟数（不附单位）。 */
  }
  else
  {
    num[0] = '-'; num[1] = '-'; num[2] = '\0'; /* 非充电占位。 */
  }
  /* y=35 使 2 倍数字墨迹底边落在 y=48，与中文「充电时长」「分钟」及英文 TIME/MIN 同水平线。 */
  accepted &= UI_DrawTextGradientEx((int16_t)(right_x - UI_TextWidth(num, 2U)), 35, num,
                                    2U, 1U, UI_COLOR_WHITE);
  return accepted;
}

/**
 * @brief  提交详情页左下圆心最大功率预算数字，仅预算变化时单独刷新。
 * @param  无；使用 s_detail_port 指向的端口快照。
 * @retval 1 表示命令已入队，0 表示端口越界或入队失败。
 * @note   覆盖区 (25,102,56,20) 完全落在圆环中心孔（半径 30）内，不触碰橙色底环与白色弧带。
 */
static uint8_t AppUI_DrawDetailBudgetText(void)
{
  uint8_t accepted = 1U;          /* 聚合入队结果。 */
  uint32_t budget_mw;             /* 该口可输出的最大功率预算，mW。 */
  char text[16];                  /* 格式化暂存，UI 接口会立即复制内容。 */
  uint16_t nw;                    /* 文本宽度暂存。 */

  /* 端口下标越界时不生成详情命令。 */
  if (s_detail_port >= APP_UI_PORT_COUNT) return 0U;
  budget_mw = AppUI_PortBudgetMw(s_detail_port); /* 该口最大可输出功率（预算）。 */

  if (budget_mw != 0U)
  {
    AppUI_FormatDecimal(text, budget_mw, 1000U, 0U, 'W'); /* 最大功率，整数 W。 */
  }
  else
  {
    text[0] = '-'; text[1] = '-'; text[2] = '\0'; /* 预算未生效时的占位。 */
  }
  nw = UI_TextWidthEx(text, 5U, 2U); /* 2.5 倍字号，对应设计稿 30W 的大小。 */
  accepted &= UI_DrawGradientRect(25, 102, 56U, 20U);
  accepted &= UI_DrawTextGradientEx((int16_t)(53 - (nw / 2U)), 104, text,
                                    5U, 2U, UI_COLOR_WHITE);
  return accepted;
}

/**
 * @brief  提交详情页左下白色实际功率弧带，仅功率变化时单独刷新。
 * @param  无；使用 s_detail_port 指向的端口快照。
 * @retval 1 表示命令已入队，0 表示端口越界或入队失败。
 * @note   使用 UI_DrawDetailArc 按行分段只改写弧带像素，圆心数字和橙色底环完全不动。
 */
static uint8_t AppUI_DrawDetailArc(void)
{
  /* 端口下标越界时不生成详情命令。 */
  if (s_detail_port >= APP_UI_PORT_COUNT) return 0U;

  return UI_DrawDetailArc(53, 112, 41U, AppUI_PortPercent(s_detail_port),
                          UI_COLOR_ORANGE, UI_COLOR_WHITE);
}

/**
 * @brief  提交详情页左下功率圆环整页绘制：橙色底环 + 白色实际功率弧 + 圆心预算数字。
 * @param  无；使用 s_detail_port 指向的端口快照。
 * @retval 1 表示命令已入队，0 表示端口越界或入队失败。
 * @note   整页时用单次窗口画完圆环；后续功率/预算变化各自走独立槽位刷新。
 */
static uint8_t AppUI_DrawDetailRing(void)
{
  uint8_t accepted = 1U;          /* 聚合入队结果。 */

  /* 端口下标越界时不生成详情命令。 */
  if (s_detail_port >= APP_UI_PORT_COUNT) return 0U;

  /* 覆盖圆环外接区域（外半径 41），与上下左右分区互不重叠。 */
  accepted &= UI_DrawGradientRect(8, 67, 90U, 90U);
  accepted &= UI_DrawDetailRing(53, 112, 41U, 30U, AppUI_PortPercent(s_detail_port),
                                UI_COLOR_ORANGE, UI_COLOR_WHITE);
  accepted &= AppUI_DrawDetailBudgetText();
  return accepted;
}

/**
 * @brief  提交详情页右下协议框的描边底板，仅在整页绘制时调用。
 * @param  无。
 * @retval 1 表示命令已入队，0 表示入队失败。
 * @note   数值刷新只覆盖框内的三个互不重叠文本槽位，不触碰此处描边。
 */
static uint8_t AppUI_DrawDetailProtoFrame(void)
{
  uint8_t accepted = 1U; /* 聚合入队结果。 */

  accepted &= UI_DrawGradientRect(108, 103, 202U, 52U);
  accepted &= UI_DrawDetailRoundRect(111, 106, 196U, 46U, 23U, 2U, UI_COLOR_WHITE);
  return accepted;
}

/**
 * @brief  提交详情页右下协议名槽位（无协议显示 NONE）。
 * @param  无。
 * @retval 1 表示命令已入队，0 表示入队失败。
 * @note   仅覆盖 x=120..171 的渐变背景，与电压/电流槽位 x=172..298 互不重叠。
 *         无协议时中文「无」/ 英文 "NONE" 使用 52x22 统一槽位，
 *         绘制 y=118 即字面 y=122..135，与 PPS/QC 及右侧电压电流 2 倍数字严格同水平线。
 */
static uint8_t AppUI_DrawDetailProtoText(void)
{
  uint8_t accepted = 1U; /* 聚合入队结果。 */

  accepted &= UI_DrawGradientRect(120, 118, 52U, 22U);
  if (AppUI_HasDetailProtocol() != 0U)
  {
    /* 协议名为 PPS/QC 等通用缩写，两种语言一致，字面 y=122..135。 */
    accepted &= UI_DrawTextGradientEx(123, 122, AppUI_DetailProtocolText(),
                                      2U, 1U, UI_COLOR_WHITE);
  }
  else
  {
    /* 无协议时按语言显示 "NONE" 或中文「无」位图，字面同为 y=122..135。 */
    accepted &= UI_LangDraw(UI_LANG_DETAIL_NONE, 123, 118, 2U, 1U, UI_COLOR_WHITE);
  }
  return accepted;
}

/**
 * @brief  提交详情页右下实际输出电压/电流组合槽位（0.1V / 0.1A），两数间始终保持固定留白。
 * @param  无；使用 s_detail_port 指向的端口快照。
 * @retval 1 表示命令已入队，0 表示端口越界或入队失败。
 * @note   仅覆盖 x=172..297 的渐变背景，与协议槽位 x=120..171 互不重叠；
 *         两数按整体右对齐 x=295 排版，中间固定留 12px。电压由 5.2V 增到 18.0V/20.0V 时
 *         电压整体左移，电流仍贴右边界，二者始终不挤在一起；
 *         若出现超宽组合（超过槽宽 120px）则两数同步降为 3/2 倍字号，保证绝不重叠。
 */
#define APP_UI_DETAIL_VI_X      172U  /* 电压+电流组合槽左边界，紧贴协议槽右侧。 */
#define APP_UI_DETAIL_VI_WIDTH  126U  /* 组合槽宽度，覆盖 172..297。 */
#define APP_UI_DETAIL_VI_RIGHT  295U  /* 电流右对齐边界，距圆角描边内侧留 10px。 */
#define APP_UI_DETAIL_VI_GAP    12U   /* 电压与电流之间固定留白，像素。 */

static uint8_t AppUI_DrawDetailVI(void)
{
  const AppUI_PortSnapshot *port; /* 当前聚焦端口的显示快照。 */
  uint8_t accepted = 1U;          /* 聚合入队结果。 */
  uint8_t scale = 2U;             /* 字号放大分子，超宽时降为 3/2 倍。 */
  uint8_t scale_div = 1U;         /* 字号分母。 */
  uint16_t gap = APP_UI_DETAIL_VI_GAP; /* 两数固定留白。 */
  uint16_t vw;                    /* 电压文本宽度。 */
  uint16_t aw;                    /* 电流文本宽度，非 ACTIVE 时为 0。 */
  uint16_t pair_w;                /* 两数加留白的总宽。 */
  int16_t text_x;                 /* 电压起点。 */
  int16_t current_x;              /* 电流起点。 */
  int16_t text_y;                 /* 按字号垂直居中于 122..135 槽。 */
  char vtext[12];                 /* 电压文本。 */
  char atext[12];                 /* 电流文本。 */

  /* 端口下标越界时不生成详情命令。 */
  if (s_detail_port >= APP_UI_PORT_COUNT) return 0U;
  port = &s_ports[s_detail_port];

  if (port->status == APP_UI_PORT_ACTIVE)
  {
    /* 三路统一显示实测输出电压/电流（0.1V / 0.1A），不使用 PD 请求值。 */
    AppUI_FormatDecimal(vtext, port->voltage_mv, 1000U, 1U, 'V');
    AppUI_FormatDecimal(atext, port->current_ma, 1000U, 1U, 'A');
  }
  else
  {
    vtext[0] = '-'; vtext[1] = '-'; vtext[2] = '\0';
    atext[0] = '\0';
  }

  vw = UI_TextWidthEx(vtext, scale, scale_div);
  aw = UI_TextWidthEx(atext, scale, scale_div);
  pair_w = (uint16_t)(vw + aw + gap);
  /* 极端超宽时同步缩小两数字号，仍保证留 8px 且不出槽。 */
  if ((pair_w > 120U) && (scale_div == 1U))
  {
    scale = 3U;
    scale_div = 2U;
    gap = 8U;
    vw = UI_TextWidthEx(vtext, scale, scale_div);
    aw = UI_TextWidthEx(atext, scale, scale_div);
    pair_w = (uint16_t)(vw + aw + gap);
  }
  current_x = (int16_t)(APP_UI_DETAIL_VI_RIGHT - aw);
  text_x = (int16_t)(current_x - (int16_t)gap - (int16_t)vw);
  text_y = (int16_t)(122U + ((14U - (7U * scale) / scale_div) / 2U));

  accepted &= UI_DrawGradientRect(APP_UI_DETAIL_VI_X, 118,
                                  APP_UI_DETAIL_VI_WIDTH, 22U);
  accepted &= UI_DrawTextGradientEx(text_x, text_y, vtext, scale, scale_div, UI_COLOR_WHITE);
  if (atext[0] != '\0')
  {
    accepted &= UI_DrawTextGradientEx(current_x, text_y, atext, scale, scale_div, UI_COLOR_WHITE);
  }
  return accepted;
}

/**
 * @brief  提交单个物理端口的充电详情页完整命令，严格对齐「分组 10」设计稿。
 * @param  无；使用 s_detail_port 选择 C1、C2 或 A1。
 * @retval 1 表示全部命令已入队，0 表示当前不是详情视图或入队失败。
 * @note   布局按设计稿 1800x1044 等比缩放至 320x170：左上橙色圆徽标 + 右上充电时长框，
 *         左下橙色整圈圆环（内嵌白色实际功率弧、圆心显示该口最大功率）+ 右下协议框。
 *         整页绘制时按分区调用，后续局部刷新只重绘指纹变化的单个数值槽位。
 */
static uint8_t AppUI_DrawChargeDetail(void)
{
  uint8_t accepted = 1U; /* 聚合各分区的入队结果。 */

  accepted &= AppUI_DrawDetailBadge();
  accepted &= AppUI_DrawDetailTimeFrame();
  accepted &= AppUI_DrawDetailTime();
  accepted &= AppUI_DrawDetailRing();
  accepted &= AppUI_DrawDetailProtoFrame();
  accepted &= AppUI_DrawDetailProtoText();
  accepted &= AppUI_DrawDetailVI();
  return accepted;
}

/**
 * @brief  页面切换或首次初始化时提交一次完整页面绘制批次。
 * @param  无。
 * @retval 1 表示整页命令全部被接受，0 表示至少一个命令未能入队。
 * @note   仅开机 Logo 动画页使用纯黑，其余页面统一使用黑色到深棕色渐变。
 *         这里只形成队列命令；调用者清除脏标志后，LCD 仍可能尚未开始绘制。
 */
static uint8_t AppUI_DrawCurrentPage(void)
{
  uint8_t accepted = 1U; /* 背景和页面控件共同组成一个不可静默丢弃的整页批次。 */

  /* 仅开机 Logo 动画页保留纯黑背景；其余页面统一使用同一套黑到深棕渐变背景。 */
  if (s_page == APP_UI_PAGE_BOOT)
  {
    accepted &= UI_DrawFillRect(0, 0, LCD_WIDTH, LCD_HEIGHT, 0x0000U);
  }
  else
  {
    accepted &= UI_DrawGradientRect(0, 0, LCD_WIDTH, LCD_HEIGHT);
  }

  /* 背景之后再按页面类型追加控件命令，保持最终绘制层次。 */
  switch ((AppUI_Page)s_page)
  {
    case APP_UI_PAGE_BOOT:
      /* 在黑屏背景后提交当前亮度和宽度的 Logo。 */
      accepted &= AppUI_DrawBootLogo();
      break;

    case APP_UI_PAGE_IDLE:
      /* 192x160 动画距离屏幕上下边缘仅 5 像素，不再叠加标题和底部文字。 */
      accepted &= AppUI_DrawMascot();
      break;

    case APP_UI_PAGE_GEAR:
      /* 齿轮提示页：图标预留，只显示长按说明。 */
      accepted &= AppUI_DrawGearPage();
      break;

    case APP_UI_PAGE_SETTINGS_MAIN:
      /* 设置主页：上下两项「充电模式/语言切换」，按临时选择高亮。 */
      accepted &= AppUI_DrawSettingsMain();
      break;

    case APP_UI_PAGE_MODE:
      /* 模式页按当前临时选择生成高亮选项。 */
      accepted &= AppUI_DrawSettings();
      break;

    case APP_UI_PAGE_LANGUAGE:
      /* 语言子页：「中文/English」两列，按临时选择高亮。 */
      accepted &= AppUI_DrawLanguagePage();
      break;

    case APP_UI_PAGE_CHARGE:
      /* 充电主页：英文标题、闪电、心宝和 1/4~4/4 循环进度条。 */
      accepted &= AppUI_DrawChargeHome();
      break;

    case APP_UI_PAGE_POWER:
      /* 总功率页：总功率大字和三路明细。 */
      accepted &= AppUI_DrawTotalPowerPage();
      break;

    case APP_UI_PAGE_DETAIL:
      /* 充电口详情页：单个端口的完整信息。 */
      accepted &= AppUI_DrawChargeDetail();
      break;

    case APP_UI_PAGE_OVERTEMP:
      /* 过温页：在渐变背景上绘制温度计图标、标题和实时温度。 */
      accepted &= AppUI_DrawOverTemp();
      break;

    default:
      /* 异常页面编号不访问其他控件，只保留已经入队的清屏背景。 */
      break;
  }

  return accepted; /* 调用者仅在返回 1 时清除 FULL 和其他已经覆盖的脏标志。 */
}

/**
 * @brief  初始化 LCD、启动状态、端口快照和动画计时，并提交首次全屏绘制命令。
 * @param  无。
 * @retval 无。
 * @note   由 System_Init() 统一调用；LCD 初始化失败时禁止后续绘图。
 */
void AppUI_Init(void)
{
  uint8_t i;    /* 初始化端口快照数组的循环下标。 */
  uint32_t now; /* LCD 初始化成功后各动画共用的当前系统 tick。 */

  s_ui_ready = 0U;                       /* 初始化完成前禁止 Process 和按键绘图。 */
  s_page = APP_UI_PAGE_BOOT;             /* 每次系统启动都从启动 Logo 页开始。 */
  s_mascot_frame = 0U;                   /* 吉祥物从第 0 帧开始。 */
  s_charge_bar_step = 1U;                /* 充电进度条从 1/4 档开始循环。 */
  s_boot_icon_level = 0U; /* 首次全屏绘制保持纯黑，150ms 后再开始图形淡入。 */
  s_boot_text_width = 0U;                /* 初始不显示 Logo 文字。 */
  s_settings_mode = POWER_ALLOCATOR_MODE_FULL; /* 模式页临时选项初始化为性能模式。 */
  s_settings_drawn_mode = 0xFFU;        /* 尚未绘制模式页，橙色框位置未知，等待整页提交时同步。 */
  s_settings_item = 0U;                 /* 设置主页默认选中第一项「充电模式」。 */
  s_settings_drawn_item = 0xFFU;        /* 尚未绘制设置主页，等待整页提交时同步。 */
  s_language_sel = UI_LanguageGet();    /* 语言子页默认选中上电语言。 */
  s_language_drawn_sel = 0xFFU;         /* 尚未绘制语言子页，等待整页提交时同步。 */
  s_detail_port = 0U;                    /* 详情页默认从 C1 开始。 */
  s_timeout_tick = 0U;                   /* 进入子页面时会重新写入当前 tick。 */
  s_overtemp_return_page = APP_UI_PAGE_IDLE; /* 过温页恢复后默认返回空闲页。 */
  s_overtemp_last_deci = 0;              /* 尚未显示过温度。 */
  s_overtemp_last_level = (uint8_t)NTC_LEVEL_NORMAL; /* 初始温度等级为正常。 */
  s_dirty = APP_UI_DIRTY_FULL;           /* 请求首次整页黑屏和当前 Logo 状态入队。 */

  /* 所有显示指纹先置为未同步哨兵，首次整页绘制成功后才同步为当前值。 */
  s_power_bottom_fp = APP_UI_FP_INVALID;
  s_power_row_bar_fp[APP_UI_PORT_C1] = APP_UI_FP_INVALID;
  s_power_row_bar_fp[APP_UI_PORT_C2] = APP_UI_FP_INVALID;
  s_power_row_bar_fp[APP_UI_PORT_A1] = APP_UI_FP_INVALID;
  s_power_row_text_fp[APP_UI_PORT_C1] = APP_UI_FP_INVALID;
  s_power_row_text_fp[APP_UI_PORT_C2] = APP_UI_FP_INVALID;
  s_power_row_text_fp[APP_UI_PORT_A1] = APP_UI_FP_INVALID;
  s_detail_badge_fp = APP_UI_FP_INVALID;
  s_detail_time_fp = APP_UI_FP_INVALID;
  s_detail_budget_fp = APP_UI_FP_INVALID;
  s_detail_arc_fp = APP_UI_FP_INVALID;
  s_detail_volt_fp = APP_UI_FP_INVALID;
  s_detail_current_fp = APP_UI_FP_INVALID;
  s_detail_proto_text = NULL;

  /* 上电时没有有效采样，三个端口统一清零并置为空闲。 */
  for (i = 0U; i < APP_UI_PORT_COUNT; i++)
  {
    s_pending_count[i] = 0U;                 /* 清除待稳定确认计数。 */
    s_pending_port[i].status = APP_UI_PORT_IDLE; /* 候选快照初始为空闲。 */
    s_pending_port[i].voltage_mv = 0U;
    s_pending_port[i].current_ma = 0U;
    s_pending_port[i].power_mw = 0U;
    s_pending_port[i].requested_voltage_mv = 0U;
    s_pending_port[i].requested_current_ma = 0U;
    s_pending_port[i].protocol = NULL;
    s_pending_port[i].requested_position = 0U;
    s_pending_port[i].port_status_reg = 0U;
    s_ports[i].voltage_mv = 0U;              /* 清除电压快照。 */
    s_ports[i].current_ma = 0U;              /* 清除电流快照。 */
    s_ports[i].power_mw = 0U;                /* 清除功率快照。 */
    s_ports[i].requested_voltage_mv = 0U;    /* 清除 PD 请求电压。 */
    s_ports[i].requested_current_ma = 0U;    /* 清除 PD 请求电流。 */
    s_ports[i].protocol = NULL;              /* 无有效协议时保持空指针，详情页显示 --。 */
    s_ports[i].requested_position = 0U;      /* 无请求 PDO 位置。 */
    s_ports[i].port_status_reg = 0U;         /* RegC1 诊断值清零。 */
    s_ports[i].status = APP_UI_PORT_IDLE;    /* 初始按未接入处理。 */
  }

  /* 硬件初始化失败时保持 s_ui_ready=0，避免后续访问不可用的 LCD。 */
  if (LCD_Init() != HAL_OK)
  {
    APP_LOG_ERROR("[UI] LCD init failed, UI stopped\r\n"); /* 输出固定英文错误日志。 */
    return; /* 提前退出，不初始化绘图队列，也不提交首屏命令。 */
  }

  /* LCD 硬件可用后再清空命令队列和单行缓冲绘制状态，避免首次页面残留旧状态。 */
  UI_DrawInit();

  now = HAL_GetTick();                /* 读取所有启动计时器共用的基准时间。 */
  s_boot_start_tick = now;            /* 启动动画从该时刻计算相对 elapsed。 */
  s_boot_hold_start_tick = 0U; /* 等完整 Logo 真正绘制完成后再开始停留计时。 */
  s_last_logo_tick = now;             /* Logo 刷新间隔从初始化时刻起算。 */
  s_last_mascot_tick = now;           /* 防止后续首次换帧使用未初始化时间。 */
  s_last_charge_bar_tick = now;         /* 进度条换档使用同一时间基准。 */
  s_ui_ready = 1U;                    /* 至此才允许状态机生成绘图命令。 */
  /* LCD 和绘图队列均已就绪，首屏固定从 BOOT 页开始。 */
  APP_LOG_INFO("[UI] init ok, page=BOOT\r\n");
  AppUI_Process();                    /* 首轮仅提交 FULL 首屏命令；下一轮才实际 SPI 绘制。 */
}

/**
 * @brief  对一路有效采样执行与LCD完全相同的滤波和量化。
 * @param  index：已验证的物理端口索引。
 * @param  data：有效且MP在位的原始采样。
 * @param  result：输出量化后的ACTIVE快照，仅供显示或串口预览使用。
 * @retval 1=得到有效显示数值；0=输入无效。
 * @note   本函数不改变端口状态和业务数据，可被正常显示及无屏幕预览共同复用。
 */
static uint8_t AppUI_FilterDisplaySample(uint8_t index, const HY5334_Data *data,
                                         AppUI_PortSnapshot *result)
{
  uint8_t filter_mask = (uint8_t)(1U << index); /* 当前端口的滤波初始化位。 */

  if ((data == NULL) || (data->valid == 0U) || (data->attached == 0U))
  {
    return 0U;
  }

  /* 首个有效样本直接作为滤波初值，避免插入后从0缓慢爬升。 */
  if ((s_filter_ready_mask & filter_mask) == 0U)
  {
    s_filter_voltage_mv[index] = data->voltage_mv;
    s_filter_current_ma[index] = data->current_ma;
    s_filter_ready_mask |= filter_mask;
  }
  else
  {
    /* 历史结果占7/8，新样本占1/8；加4用于整数除法四舍五入。 */
    s_filter_voltage_mv[index] =
      ((s_filter_voltage_mv[index] * 7U) + data->voltage_mv + 4U) /
      APP_UI_FILTER_WEIGHT;
    s_filter_current_ma[index] =
      ((s_filter_current_ma[index] * 7U) + data->current_ma + 4U) /
      APP_UI_FILTER_WEIGHT;
  }

  result->status = APP_UI_PORT_ACTIVE;
  /* 与LCD保持一致：V/I量化到0.1，P由滤波V/I计算后按端口分别量化。 */
  result->voltage_mv = ((s_filter_voltage_mv[index] + 50U) / 100U) * 100U;
  result->current_ma = ((s_filter_current_ma[index] + 50U) / 100U) * 100U;
  result->power_mw = (s_filter_voltage_mv[index] *
                      s_filter_current_ma[index]) / 1000U;
  if (index == APP_UI_PORT_A1)
  {
    /* A1 需要显示一位小数（如 22.5W），按 100mW 步进四舍五入量化。 */
    result->power_mw = ((result->power_mw + 50U) / 100U) * 100U;
  }
  else
  {
    /* C1/C2 保持原有整数 W 显示，按 1000mW 步进量化。 */
    result->power_mw = ((result->power_mw + 500U) / 1000U) * 1000U;
  }
  return 1U;
}

/**
 * @brief  将物理端口采样转换为平滑、量化后的 LCD 显示快照。
 * @param  index  AppUI_PortIndex 物理端口索引。
 * @param  data   拆分后的端口数据，可为 NULL；仅有效且已接入时采用数值。
 * @param  status 本次读取或 ADC 拆分状态，用于区分未接入、有效和错误。
 * @retval 无。
 * @note   屏幕数值无固定刷新周期：量化显示值变化时需连续稳定 APP_UI_STABLE_SAMPLES 次才上屏；
 *         插入、拔出、错误、协议等离散状态立即刷新，数值完全不变时绝不重绘。
 *         PORT=0但电气采样有效时，每2秒输出[UI] preview，仅用于串口调试，不改变真实端口状态。
 */
static void AppUI_UpdateSnapshot(uint8_t index, const HY5334_Data *data,
                                 HY5334_Status status)
{
  AppUI_PortSnapshot updated; /* 先构造完整新快照，再与旧快照一次性比较和替换。 */
  AppUI_PortSnapshot filtered;/* 保存滤波量化结果，也可用于PORT=0时的纯串口预览。 */
  uint8_t numeric_valid = 0U; /* 1=本次存在有效电气采样，不要求PORT解码必须有效。 */
  uint8_t filter_mask;        /* 当前端口在滤波初始化掩码中的位。 */
  uint8_t discrete_changed;   /* 1=状态/协议/请求档位等离散字段变化，需立即刷新。 */
  uint32_t now;               /* 本次状态、时长与预览日志共用的系统毫秒值。 */

  /* 忽略越界端口，防止写入滤波数组和显示数组之外。 */
  if (index >= APP_UI_PORT_COUNT) return;
  filter_mask = (uint8_t)(1U << index);
  now = HAL_GetTick();

  updated.voltage_mv = 0U;                 /* 非有效状态不保留旧电压。 */
  updated.current_ma = 0U;                 /* 非有效状态不保留旧电流。 */
  updated.power_mw = 0U;                   /* 非有效状态不保留旧功率。 */
  updated.requested_voltage_mv = 0U;       /* 非有效状态不保留旧 PD 请求电压。 */
  updated.requested_current_ma = 0U;       /* 非有效状态不保留旧 PD 请求电流。 */
  updated.protocol = NULL;                 /* 非有效状态不显示旧协议名称。 */
  updated.requested_position = 0U;         /* 非有效状态不显示旧请求 PDO 位置。 */
  updated.port_status_reg = 0U;            /* 非有效状态不显示旧 RegC1 诊断值。 */
  updated.status = APP_UI_PORT_ERROR;      /* 非空闲且非有效数据时按错误显示。 */

  /* 驱动明确报告未接入时显示 IDLE。 */
  if (status == HY5334_STATUS_NOT_ATTACHED)
  {
    updated.status = APP_UI_PORT_IDLE;
  }
  /* 读取成功且MP在位时先计算显示数值；PORT=0仍可用于无屏幕串口预览。 */
  else if ((status == HY5334_STATUS_OK) && (data != NULL) &&
           (data->valid != 0U) && (data->attached != 0U))
  {
    numeric_valid = AppUI_FilterDisplaySample(index, data, &filtered);
    if (numeric_valid != 0U)
    {
      /* 详情页需要协议、请求值和 PDO 位置，这里随快照一起保存，避免重读 I2C。
         A1 与 C2 共用 RegC3/RegC6：A 口必须过滤掉 C 口 PD/UFCS 位，只显示 DPDM 协议。 */
      filtered.requested_voltage_mv = data->requested_voltage_mv;
      filtered.requested_current_ma = data->requested_current_ma;
      filtered.protocol = (index == APP_UI_PORT_A1) ? HY5334_DPDMProtocolText(data)
                                                    : HY5334_ProtocolText(data);
      filtered.requested_position = data->requested_position;
      filtered.port_status_reg = data->port_status_reg;
    }
    /* 只有端口解码有效时才让真实LCD进入ACTIVE，预览不篡改原状态判断。 */
    if (data->port_attach == HY5334_PORT_NONE)
    {
      updated.status = APP_UI_PORT_IDLE;
    }
    else if (numeric_valid != 0U)
    {
      updated = filtered;
    }
  }

  /* 无有效电气采样时清除旧滤波；PORT=0但有有效采样时保留滤波供连续预览。 */
  if (numeric_valid == 0U)
  {
    s_filter_ready_mask &= (uint8_t)~filter_mask;
  }

  /* 当前采样无法进入真实ACTIVE画面时，每2秒打印一次同算法的显示预览（仅串口日志）。 */
  if ((numeric_valid != 0U) && (updated.status != APP_UI_PORT_ACTIVE) &&
      ((now - s_preview_tick[index]) >= APP_UI_PREVIEW_LOG_MS))
  {
    s_preview_tick[index] = now;
    APP_LOG_INFO("[UI] preview %c%u V=%lu.%luV I=%lu.%luA P=%luW\r\n",
                 (index == APP_UI_PORT_A1) ? 'A' : 'C',
                 (unsigned int)((index == APP_UI_PORT_C2) ? 2U : 1U),
                 (unsigned long)(filtered.voltage_mv / 1000U),
                 (unsigned long)((filtered.voltage_mv % 1000U) / 100U),
                 (unsigned long)(filtered.current_ma / 1000U),
                 (unsigned long)((filtered.current_ma % 1000U) / 100U),
                 (unsigned long)(filtered.power_mw / 1000U));
  }

  /* 屏幕可见字段与当前显示完全一致时保持原画面，不产生任何刷新。 */
  if (AppUI_SnapshotDisplayEqual(&updated, &s_ports[index]) != 0U)
  {
    s_pending_count[index] = 0U;
    return;
  }

  /* 离散状态（插入/拔出/错误/协议/请求档位）变化立即上屏；
     纯数值变化需连续稳定 APP_UI_STABLE_SAMPLES 次采样一致，避免小幅抖动引起反复刷屏。
     这里没有固定刷新周期：数值稳定且等于当前显示时不会触发刷新。 */
  discrete_changed = ((updated.status != s_ports[index].status) ||
                      (updated.protocol != s_ports[index].protocol) ||
                      (updated.requested_position != s_ports[index].requested_position)) ?
                     1U : 0U;
  if (discrete_changed == 0U)
  {
    /* 候选与本次采样不同则重新计数，相同则累加连续一致次数。 */
    if (AppUI_SnapshotDisplayEqual(&updated, &s_pending_port[index]) == 0U)
    {
      s_pending_port[index] = updated;
      s_pending_count[index] = 1U;
    }
    else if (s_pending_count[index] < APP_UI_STABLE_SAMPLES)
    {
      s_pending_count[index] = (uint8_t)(s_pending_count[index] + 1U);
    }
    /* 未达到稳定次数，或候选已回到当前显示值，均不刷新。 */
    if ((s_pending_count[index] < APP_UI_STABLE_SAMPLES) ||
        (AppUI_SnapshotDisplayEqual(&s_pending_port[index], &s_ports[index]) != 0U))
    {
      return;
    }
  }
  s_pending_count[index] = 0U;

  /* 记录或清除本口充电时长起点：进入 ACTIVE 开始计时，离开 ACTIVE 清零。 */
  if (updated.status == APP_UI_PORT_ACTIVE)
  {
    /* 从非 ACTIVE 变为 ACTIVE 时才重置起点，避免充电中每次刷新都清零。 */
    if (s_ports[index].status != APP_UI_PORT_ACTIVE)
    {
      s_attach_tick[index] = now;  /* 记录本次插入时刻。 */
      s_attach_valid[index] = 1U;  /* 标记时长有效。 */
    }
  }
  else
  {
    s_attach_valid[index] = 0U;    /* 端口拔出或异常，时长不再显示。 */
  }

  s_ports[index] = updated;          /* 用一次结构体赋值替换完整显示快照。 */
  s_dirty |= APP_UI_DIRTY_DATA;      /* 仅请求 UI 重绘，不修改原始采样和业务数据。 */

  /* 打印的就是屏幕量化后的同一组数值，便于直接对照串口与LCD。 */
  if (updated.status == APP_UI_PORT_ACTIVE)
  {
    APP_LOG_INFO("[UI] display %c%u V=%lu.%luV I=%lu.%luA P=%luW TOTAL=%luW\r\n",
                 (index == APP_UI_PORT_A1) ? 'A' : 'C',
                 (unsigned int)((index == APP_UI_PORT_C2) ? 2U : 1U),
                 (unsigned long)(updated.voltage_mv / 1000U),
                 (unsigned long)((updated.voltage_mv % 1000U) / 100U),
                 (unsigned long)(updated.current_ma / 1000U),
                 (unsigned long)((updated.current_ma % 1000U) / 100U),
                 (unsigned long)(updated.power_mw / 1000U),
                 (unsigned long)(AppUI_TotalPower() / 1000U));
  }
  else
  {
    APP_LOG_INFO("[UI] display %c%u state=%s TOTAL=%luW\r\n",
                 (index == APP_UI_PORT_A1) ? 'A' : 'C',
                 (unsigned int)((index == APP_UI_PORT_C2) ? 2U : 1U),
                 (updated.status == APP_UI_PORT_IDLE) ? "IDLE" : "ERR",
                 (unsigned long)(AppUI_TotalPower() / 1000U));
  }
}

/**
 * @brief  更新一颗 HY5334 对应的 C 口快照。
 * @param  chip   HY5334_CHIP_1 对应 C1，HY5334_CHIP_2 对应拆分后的 C2。
 * @param  data   独立 C 口数据；混合芯片应先由主循环扣除 A 口电气量。
 * @param  status 芯片读取或混合口拆分状态。
 * @retval 无。
 */
void AppUI_UpdatePort(HY5334_Chip chip, const HY5334_Data *data,
                      HY5334_Status status)
{
  /* 芯片编号与 C1/C2 的 UI 下标一致，先拒绝无效编号。 */
  if ((uint8_t)chip >= HY5334_CHIP_COUNT) return;
  AppUI_UpdateSnapshot((uint8_t)chip, data, status); /* 复用统一快照更新及 DATA 置脏逻辑。 */
}

/**
 * @brief  更新主控 ADC 对应的 A1 物理端口快照。
 * @param  data   混合口拆分后的 A 口电压、电流和功率，可为 NULL。
 * @param  status NOT_ATTACHED 显示空闲，OK 显示有效数据，其他状态显示错误。
 * @retval 无。
 */
void AppUI_UpdateAPort(const HY5334_Data *data, HY5334_Status status)
{
  /* A1 固定使用第三个 UI 快照，不经过 HY5334 芯片下标映射。 */
  AppUI_UpdateSnapshot(APP_UI_PORT_A1, data, status);
}

/**
 * @brief  充电口详情页的固定浏览顺序：A1 → C1 → C2。
 * @note   只影响详情页单击循环顺序，不改变快照下标（下标仍为 C1=0、C2=1、A1=2）。
 */
static const uint8_t s_detail_order[APP_UI_PORT_COUNT] = {
  APP_UI_PORT_A1, APP_UI_PORT_C1, APP_UI_PORT_C2
};

/**
 * @brief  按 A1→C1→C2 顺序查找第一个正在充电的端口。
 * @retval 端口下标；没有任何端口在充电时返回 0xFF。
 */
static uint8_t AppUI_FirstChargingPort(void)
{
  uint8_t i; /* 浏览顺序下标。 */

  /* 顺序扫描，返回第一个 ACTIVE 的端口。 */
  for (i = 0U; i < APP_UI_PORT_COUNT; i++)
  {
    uint8_t port = s_detail_order[i]; /* 当前顺序位对应的端口下标。 */
    if (s_ports[port].status == APP_UI_PORT_ACTIVE) return port; /* 命中第一个在充电的口。 */
  }
  return 0xFF; /* 全部端口都不在充电。 */
}

/**
 * @brief  按 A1→C1→C2 顺序查找 current 之后（不含 current）第一个正在充电的端口。
 * @param  current 当前详情页端口下标。
 * @retval 下一个在充电的端口下标；current 之后已无在充电端口时返回 0xFF。
 * @note   若 current 不在浏览顺序中（例如刚拔出的异常态），从顺序头部重新查找。
 */
static uint8_t AppUI_NextChargingPort(uint8_t current)
{
  uint8_t i;                                /* 浏览顺序下标。 */
  uint8_t start = 0U;                       /* 开始查找的顺序位置。 */
  uint8_t current_pos = APP_UI_PORT_COUNT;  /* current 在顺序中的位置，默认未找到。 */

  /* 先定位 current 在浏览顺序中的位置。 */
  for (i = 0U; i < APP_UI_PORT_COUNT; i++)
  {
    if (s_detail_order[i] == current)
    {
      current_pos = i;
      break;
    }
  }
  /* 有定位则从其后继续，否则从头部开始查找。 */
  if (current_pos < APP_UI_PORT_COUNT) start = (uint8_t)(current_pos + 1U);

  /* 从 start 起找下一个 ACTIVE 端口。 */
  for (i = start; i < APP_UI_PORT_COUNT; i++)
  {
    uint8_t port = s_detail_order[i]; /* 当前顺序位对应的端口下标。 */
    if (s_ports[port].status == APP_UI_PORT_ACTIVE) return port; /* 命中下一个在充电的口。 */
  }
  return 0xFF; /* current 之后没有在充电的口。 */
}

/**
 * @brief  处理单键短按、双击和长按映射来的页面事件。
 * @param  event：NEXT 单击、SELECT 双击、SETTINGS 长按。
 * @retval 无。
 * @note   空闲体系：空闲页单击进齿轮页；齿轮页长按满2秒进设置主页；
 *         设置主页单击上下切换「充电模式/语言切换」、双击进对应子页；
 *         模式页单击切换三模式、双击确认保存并回空闲页；
 *         语言子页单击切换「中文/English」、双击确认并回空闲页；长按均屏蔽。
 * @note   齿轮页长按必须开始于进入齿轮页 250ms 保护期之后，避免页面切换瞬间
 *         的残留低电平或显示干扰被误判为主动长按。
 *         充电体系循环：充电主页单击进总功率页；总功率页单击进第一个在充电的口详情；
 *         详情页单击只跳到下一个在充电的口（按 A1→C1→C2，跳过未充电口），
 *         全部在充电口浏览完后再单击回到充电主页。
 * @note   屏蔽的事件不产生任何响应，也不重置子页面超时；只有生效动作才刷新计时。
 * @note   本函数只改变页面、临时模式和对应脏标志（模式页单击为 MODE_SEL 局部脏标志）；命令提交由 AppUI_Process() 处理。
 */
void AppUI_HandleEvent(AppUI_Event event)
{
  uint32_t now; /* 生效动作统一使用的时间戳，用于重置子页面超时。 */

  /* LCD 未就绪时不处理任何手势，避免访问尚未初始化的页面状态。 */
  if (s_ui_ready == 0U)
  {
    return;
  }
  now = HAL_GetTick();

  switch ((AppUI_Page)s_page)
  {
    case APP_UI_PAGE_IDLE:
      /* 空闲动画主页：单击进入齿轮设置提示页。 */
      if (event == APP_UI_EVENT_NEXT)
      {
        s_page = APP_UI_PAGE_GEAR;     /* 进入齿轮提示页。 */
        s_timeout_tick = now;          /* 子页面从进入时刻开始计时。 */
        s_dirty |= APP_UI_DIRTY_FULL;  /* 整页覆盖空闲动画。 */
        APP_LOG_INFO("[UI] key=SHORT page=GEAR\r\n");
      }
      /* 双击和长按在空闲页屏蔽，不做任何响应。 */
      break;

    case APP_UI_PAGE_GEAR:
      /* 齿轮页只有长按满2秒生效；单击和双击屏蔽且不重置计时。 */
      if (event == APP_UI_EVENT_SETTINGS)
      {
        uint32_t press_tick = BSP_TouchKey_GetPressStartTick(); /* 本次长按实际开始的时刻。 */
        /* 只认可进入齿轮页保护期之后才新开始的按压，过滤切换瞬间的残留低电平。 */
        if ((int32_t)(press_tick - s_timeout_tick) >= (int32_t)APP_UI_GEAR_LONG_SETTLE_MS)
        {
          s_settings_item = 0U;         /* 设置主页默认选中第一项「充电模式」。 */
          s_page = APP_UI_PAGE_SETTINGS_MAIN;
          s_timeout_tick = now;         /* 进入设置主页重新开始计时。 */
          s_dirty |= APP_UI_DIRTY_FULL;
          APP_LOG_INFO("[UI] key=LONG page=SETTINGS_MAIN\r\n");
        }
        else
        {
          /* 按压早于保护期，说明不是齿轮页上主动发起的长按，保持齿轮页并等待超时。 */
          APP_LOG_INFO("[UI] key=LONG ignored in GEAR, start_delta=%ldms\r\n",
                       (long)(press_tick - s_timeout_tick));
        }
      }
      break;

    case APP_UI_PAGE_SETTINGS_MAIN:
      /* 设置主页：单击上下切换「充电模式/语言切换」，双击进入对应子页。 */
      if (event == APP_UI_EVENT_NEXT)
      {
        s_settings_item ^= 1U;        /* 在两项之间往返切换。 */
        s_timeout_tick = now;         /* 有效操作重置子页面超时计时。 */
        s_dirty |= APP_UI_DIRTY_SETTINGS_SEL; /* 仅上下移动橙色选中框。 */
        APP_LOG_INFO("[UI] key=SHORT settings_item=%u\r\n",
                     (unsigned int)s_settings_item);
      }
      else if (event == APP_UI_EVENT_SELECT)
      {
        s_timeout_tick = now;
        s_dirty |= APP_UI_DIRTY_FULL;
        if (s_settings_item == 0U)
        {
          s_settings_mode = PowerAllocator_GetSelectedMode(); /* 从已保存模式开始浏览。 */
          s_page = APP_UI_PAGE_MODE;
          APP_LOG_INFO("[UI] key=DOUBLE page=MODE selected=%u\r\n",
                       (unsigned int)s_settings_mode);
        }
        else
        {
          s_language_sel = UI_LanguageGet(); /* 从当前生效语言开始浏览。 */
          s_page = APP_UI_PAGE_LANGUAGE;
          APP_LOG_INFO("[UI] key=DOUBLE page=LANGUAGE lang=%u\r\n",
                       (unsigned int)s_language_sel);
        }
      }
      /* 长按在设置主页屏蔽，不做任何响应。 */
      break;

    case APP_UI_PAGE_MODE:
      if (event == APP_UI_EVENT_NEXT)
      {
        /* 单击循环三种模式，确认前只改临时选项，不写芯片。 */
        s_settings_mode = (PowerAllocator_Mode)
          (((uint8_t)s_settings_mode + 1U) % POWER_ALLOCATOR_MODE_COUNT);
        s_timeout_tick = now;          /* 有效操作重置子页面超时计时。 */
        s_dirty |= APP_UI_DIRTY_MODE_SEL; /* 只移动橙色选中框，不整屏重绘。 */
        APP_LOG_INFO("[UI] key=SHORT browse_mode=%u\r\n",
                     (unsigned int)s_settings_mode);
      }
      else if (event == APP_UI_EVENT_SELECT)
      {
        /* 双击确认：只保存到RAM，PDO 在下次真实插入的 MP 事件中下发。 */
        (void)PowerAllocator_SelectMode(s_settings_mode);
        s_page = APP_UI_PAGE_IDLE;     /* 保存后立即回到空闲动画主页。 */
        s_mascot_frame = 0U;
        s_last_mascot_tick = now;
        s_dirty |= APP_UI_DIRTY_FULL;
        APP_LOG_INFO("[UI] key=DOUBLE mode=%u active=%u pending=%u page=IDLE\r\n",
                     (unsigned int)PowerAllocator_GetSelectedMode(),
                     (unsigned int)PowerAllocator_GetActiveMode(),
                     (unsigned int)PowerAllocator_IsModePending());
      }
      /* 长按在模式页屏蔽，不做任何响应。 */
      break;

    case APP_UI_PAGE_LANGUAGE:
      /* 语言子页：单击切换「中文/English」，双击确认语言并回空闲动画页。 */
      if (event == APP_UI_EVENT_NEXT)
      {
        s_language_sel ^= 1U;         /* 0=UI_LANG_EN(English)，1=UI_LANG_CN(中文)。 */
        s_timeout_tick = now;         /* 有效操作重置子页面超时计时。 */
        s_dirty |= APP_UI_DIRTY_LANG_SEL; /* 仅左右移动橙色选中框。 */
        APP_LOG_INFO("[UI] key=SHORT lang_sel=%u\r\n", (unsigned int)s_language_sel);
      }
      else if (event == APP_UI_EVENT_SELECT)
      {
        UI_LanguageSet(s_language_sel); /* 运行时切换整套界面语言。 */
        s_page = APP_UI_PAGE_IDLE;      /* 确认后跳回空闲动画页。 */
        s_mascot_frame = 0U;
        s_last_mascot_tick = now;
        s_dirty |= APP_UI_DIRTY_FULL;   /* 整页重绘，确保后续页面按新语言显示。 */
        APP_LOG_INFO("[UI] key=DOUBLE lang=%u page=IDLE\r\n",
                     (unsigned int)UI_LanguageGet());
      }
      /* 长按在语言子页屏蔽，不做任何响应。 */
      break;

    case APP_UI_PAGE_CHARGE:
      /* 充电主页：单击进入总功率页。 */
      if (event == APP_UI_EVENT_NEXT)
      {
        s_page = APP_UI_PAGE_POWER;
        s_timeout_tick = now;
        s_dirty |= APP_UI_DIRTY_FULL;
        APP_LOG_INFO("[UI] key=SHORT page=TOTAL_POWER\r\n");
      }
      break;

    case APP_UI_PAGE_POWER:
      /* 总功率页：单击进入第一个正在充电的口详情；若无充电口则回充电主页。 */
      if (event == APP_UI_EVENT_NEXT)
      {
        uint8_t first = AppUI_FirstChargingPort(); /* 按 A1→C1→C2 取第一个在充电口。 */
        if (first != 0xFF)
        {
          s_timeout_tick = now;            /* 进入详情页，重置子页超时。 */
          s_dirty |= APP_UI_DIRTY_FULL;    /* 整页覆盖总功率页。 */
          s_detail_port = first;           /* 记录本轮详情起始端口。 */
          s_page = APP_UI_PAGE_DETAIL;
          APP_LOG_INFO("[UI] key=SHORT page=DETAIL port=%u\r\n",
                       (unsigned int)(first + 1U));
        }
        /* 无充电口即设备已全部拔出，页面会由“全部拔出”逻辑切回空闲页，无需在此处理。 */
      }
      break;

    case APP_UI_PAGE_DETAIL:
      /* 详情页：单击只跳到下一个在充电的口；全部浏览完则回到充电主页。 */
      if (event == APP_UI_EVENT_NEXT)
      {
        uint8_t next = AppUI_NextChargingPort(s_detail_port); /* 下一个在充电的口。 */
        s_timeout_tick = now;
        s_dirty |= APP_UI_DIRTY_FULL; /* 整页覆盖，避免上一端口文字残留。 */
        if (next != 0xFF)
        {
          s_detail_port = next;            /* 前进到下一个在充电的口。 */
          APP_LOG_INFO("[UI] key=SHORT page=DETAIL port=%u\r\n",
                       (unsigned int)(next + 1U));
        }
        else
        {
          /* 已浏览完所有在充电口，回到充电主页完成循环。 */
          s_page = APP_UI_PAGE_CHARGE;
          APP_LOG_INFO("[UI] key=SHORT page=CHARGE detail_done\r\n");
        }
      }
      break;

    case APP_UI_PAGE_BOOT:
    default:
      /* 启动页和未知页面不响应按键。 */
      break;
  }
}

/**
 * @brief  UI 主状态机，按时间调度启动动画、插拔切换和局部刷新。
 * @param  无。
 * @retval 无。
 * @note   启动页不被插拔事件打断；完整 Logo 显示并停留后才按最新状态跳转。
 *         后续全部拔出只回空闲页，不重播 Logo。
 * @note   每轮先用 UI_DrawProcess() 阻塞绘制上一轮入队命令，再推进状态和动画；
 *         本轮后半段只把脏区域转换为新命令，留待下一轮开头实际发送 SPI。
 */
void AppUI_Process(void)
{
  uint32_t now;      /* 本轮统一使用的系统毫秒 tick，避免同一轮时间基准漂移。 */
  uint32_t fp;       /* 局部刷新时与已显示指纹比较的临时值。 */
  uint8_t charging;  /* 本轮启动动画和页面切换共用的 ACTIVE 快照判断结果。 */
  uint8_t row;       /* 总功率页逐行比较的行号。 */
  uint8_t all_ok;    /* 本轮局部绘制命令是否全部入队成功。 */
  NTC_State ntc;     /* 本轮 NTC 温度状态副本，用于过温页进入、刷新和退出判断。 */

  /* LCD 初始化失败或尚未完成时，既不推进动画，也不访问绘图队列。 */
  if (s_ui_ready == 0U) return;

  /* 同步绘制上一批命令；逐行生成像素并阻塞 SPI，返回时本批已完成或已因错误终止。 */
  UI_DrawProcess();

  /* SPI 异常会废弃旧渲染队列；这里保留最新页面并安排一次整页恢复。 */
  if (UI_DrawTakeError() != 0U)
  {
    s_dirty |= APP_UI_DIRTY_FULL; /* 旧批次已不可靠，请求用最新状态重新提交整页。 */
    APP_LOG_ERROR("[UI] SPI render failed, full refresh requested\r\n"); /* 报告本次 SPI 渲染错误。 */
  }

  now = HAL_GetTick();            /* 在完成上一轮绘制后采样本轮时间。 */
  charging = AppUI_IsCharging();  /* 只读端口快照，判断是否有充电端口激活。 */
  ntc = NTC_GetState();           /* 只读温度状态副本，不在 UI 内触发 ADC 采样。 */

  /* 启动页始终完整播放，插拔设备只更新后台快照，不能提前打断 Logo。 */
  if (s_page == APP_UI_PAGE_BOOT)
  {
    uint32_t elapsed = now - s_boot_start_tick; /* 无符号差值可自然处理 HAL tick 回绕。 */

    /* 时间段一：启动后的纯黑等待阶段，不推进图标或文字状态。 */
    if (elapsed < APP_UI_BOOT_BLACK_MS)
    {
      /* 前 150ms 保持纯黑，避免 LCD 上电后立即出现高亮画面。 */
    }
    /* 时间段二：只按 elapsed 计算图标亮度，文字宽度仍保持为 0。 */
    else if (elapsed < APP_UI_BOOT_ICON_END_MS)
    {
      /* 图形阶段：900ms 内分成 8 个亮度等级，每 40ms 最多刷新一次。 */
      if ((now - s_last_logo_tick) >= APP_UI_BOOT_REFRESH_MS)
      {
        uint8_t icon_level = (uint8_t)(((elapsed - APP_UI_BOOT_BLACK_MS) * 8U) /
                                      APP_UI_BOOT_ICON_FADE_MS); /* 时间线性映射到 0~7 级，末级稍后补齐。 */
        s_last_logo_tick = now; /* 即使亮度未变化也记录检查时刻，维持刷新节流。 */
        /* 只有目标亮度与已记录状态不同，才产生新的 Logo 局部刷新请求。 */
        if (icon_level != s_boot_icon_level)
        {
          s_boot_icon_level = icon_level;          /* 保存供 DrawBootLogo 入队的新亮度。 */
          s_dirty |= APP_UI_DIRTY_BOOT_LOGO;       /* 只置脏，稍后才会生成图片命令。 */
        }
      }
    }
    else
    {
      /* 时间段三：文字展开及最终停留；图标保持原色并随 Logo 命令一起提交。 */
      /* 进入文字阶段时先强制补齐图形最后一级亮度，避免漏掉最终画面。 */
      if (s_boot_icon_level < 8U)
      {
        s_boot_icon_level = 8U;                    /* 保存稳定的原色亮度等级。 */
        s_dirty |= APP_UI_DIRTY_BOOT_LOGO;         /* 安排补齐图标，同时提交当前文字区域。 */
      }

      /* 展开时间尚未结束时，按刷新周期增加文字可见源宽度。 */
      if (elapsed < APP_UI_BOOT_TEXT_END_MS)
      {
        /* 文字阶段：1000ms 内同时展开 MIRACLE 和 HEART 两行的可见列。 */
        if ((now - s_last_logo_tick) >= APP_UI_BOOT_REFRESH_MS)
        {
          uint16_t text_width =
            (uint16_t)(((elapsed - APP_UI_BOOT_ICON_END_MS) *
                        UI_ASSET_BOOT_LOGO_TEXT_WIDTH) /
                       APP_UI_BOOT_TEXT_REVEAL_MS); /* 展开时间线性映射为源图可见列数。 */
          s_last_logo_tick = now; /* 记录本次文字刷新节流的检查时刻。 */
          /* 已进入展开区间但整数计算仍为 0 时，至少显示第一列。 */
          if ((text_width == 0U) && (elapsed > APP_UI_BOOT_ICON_END_MS))
          {
            text_width = 1U;
          }
          /* 可见宽度真正变化才置脏，避免重复提交相同 Logo 画面。 */
          if (text_width != s_boot_text_width)
          {
            s_boot_text_width = text_width;        /* 保存供 DrawBootLogo 使用的新宽度。 */
            s_dirty |= APP_UI_DIRTY_BOOT_LOGO;     /* 后续入队会同时包含 8 级稳定图标。 */
          }
        }
      }
      else
      {
        /* 时间段四：展开时间已到，但最终画面未入队、未绘制前不能开始停留。 */
        /* 展开结束后先补齐最后一列，不能仅用时间到点代替最终画面已经显示。 */
        if (s_boot_text_width < UI_ASSET_BOOT_LOGO_TEXT_WIDTH)
        {
          s_boot_text_width = UI_ASSET_BOOT_LOGO_TEXT_WIDTH; /* 强制覆盖到文字源图全宽。 */
          s_dirty |= APP_UI_DIRTY_BOOT_LOGO;                 /* 请求提交包含末列的最终 Logo。 */
        }

        /* 三个条件共同保证：最终宽度已设置、命令已被接受、队列已实际绘制完成。 */
        if ((s_boot_text_width == UI_ASSET_BOOT_LOGO_TEXT_WIDTH) &&
            ((s_dirty & (APP_UI_DIRTY_FULL | APP_UI_DIRTY_BOOT_LOGO)) == 0U) &&
            (UI_DrawIsIdle() != 0U))
        {
          /* 首次确认完整 Logo 已显示时只记录起点，不立即切换页面。 */
          if (s_boot_hold_start_tick == 0U)
          {
            s_boot_hold_start_tick = now; /* 以最终画面真正显示完成的时刻作为停留起点。 */
          }
          /* 后续轮次达到 2200ms 才退出启动页。 */
          else if ((now - s_boot_hold_start_tick) >= APP_UI_BOOT_HOLD_MS)
          {
            /* 停留结束后才读取最新充电状态，决定进入空闲页还是充电页。 */
            s_page = (charging != 0U) ? APP_UI_PAGE_CHARGE : APP_UI_PAGE_IDLE; /* 按最新快照选择目标页。 */
            s_mascot_frame = 0U;          /* 新页面从吉祥物第 0 帧开始。 */
            s_charge_bar_step = 1U;       /* 新充电页进度条从 1/4 档开始。 */
            s_last_mascot_tick = now;     /* 以页面切换时刻重新计算换帧间隔。 */
            s_last_charge_bar_tick = now; /* 以页面切换时刻重新计算换档间隔。 */
            s_dirty |= APP_UI_DIRTY_FULL; /* 请求本轮后半段提交目标页整页命令。 */
            /* 启动 Logo 完整停留结束，记录实际进入的 IDLE 或 CHARGE 页。 */
            APP_LOG_INFO("[UI] boot done, page=%u\r\n", (unsigned int)s_page);
          }
        }
      }
    }
  }
  /* 已在过温页：温度恢复或传感器失效时退出，否则只刷新温度数值。 */
  else if (s_page == APP_UI_PAGE_OVERTEMP)
  {
    /* 回滞由 NTC 模块处理，这里只判断是否回到 NORMAL 或采样失效。 */
    if ((ntc.valid == 0U) || (ntc.level == (uint8_t)NTC_LEVEL_NORMAL))
    {
      uint8_t target = s_overtemp_return_page; /* 进入过温页前的页面。 */
      /* 返回页必须与当前插拔状态一致，避免回到已经失效的页面。 */
      if ((target == APP_UI_PAGE_CHARGE) || (target == APP_UI_PAGE_POWER) ||
          (target == APP_UI_PAGE_DETAIL))
      {
        if (charging == 0U) target = APP_UI_PAGE_IDLE; /* 已全部拔出则回空闲页。 */
      }
      else if ((target == APP_UI_PAGE_IDLE) || (target == APP_UI_PAGE_GEAR) ||
               (target == APP_UI_PAGE_SETTINGS_MAIN) ||
               (target == APP_UI_PAGE_MODE) || (target == APP_UI_PAGE_LANGUAGE))
      {
        if (charging != 0U) target = APP_UI_PAGE_CHARGE; /* 充电中则回充电主页。 */
      }
      else
      {
        target = (charging != 0U) ? APP_UI_PAGE_CHARGE : APP_UI_PAGE_IDLE;
      }
      s_page = target;               /* 恢复到与当前状态兼容的原页面。 */
      s_mascot_frame = 0U;           /* 动画从第 0 帧重新开始。 */
      s_charge_bar_step = 1U;        /* 进度条从 1/4 档重新开始。 */
      s_last_mascot_tick = now;      /* 重置吉祥物换帧计时。 */
      s_last_charge_bar_tick = now;  /* 重置进度条换档计时。 */
      s_timeout_tick = now;          /* 重新计算子页面自动返回时间。 */
      s_dirty |= APP_UI_DIRTY_FULL;  /* 整页覆盖过温页。 */
      APP_LOG_INFO("[UI] overtemp exit, page=%u\r\n", (unsigned int)s_page);
    }
    /* 温度或等级与已显示值不同时，只安排数值区域局部刷新。 */
    else if ((ntc.temp_deci_c != s_overtemp_last_deci) ||
             (ntc.level != s_overtemp_last_level))
    {
      s_overtemp_last_deci = ntc.temp_deci_c;  /* 保存新温度供绘图使用。 */
      s_overtemp_last_level = ntc.level;       /* 保存新等级决定文字颜色。 */
      s_dirty |= APP_UI_DIRTY_DATA;            /* 仅重绘温度与等级文本。 */
    }
  }
  /* 温度有效且达到警告阈值时，从任意非启动页强制进入过温页。 */
  else if ((ntc.valid != 0U) && (ntc.level >= (uint8_t)NTC_LEVEL_WARN))
  {
    s_overtemp_return_page = s_page;          /* 记录当前页面用于恢复。 */
    s_overtemp_last_deci = ntc.temp_deci_c;   /* 保存本次温度供绘图使用。 */
    s_overtemp_last_level = ntc.level;        /* 保存本次等级决定文字颜色。 */
    s_page = APP_UI_PAGE_OVERTEMP;            /* 强制切换到全屏过温提示页。 */
    s_dirty |= APP_UI_DIRTY_FULL;             /* 整页覆盖当前画面。 */
    APP_LOG_INFO("[UI] overtemp enter, level=%u\r\n", (unsigned int)ntc.level);
  }
  /* 空闲体系检测到 ACTIVE 时自动进入充电主页。 */
  else if ((charging != 0U) &&
           ((s_page == APP_UI_PAGE_IDLE) || (s_page == APP_UI_PAGE_GEAR) ||
            (s_page == APP_UI_PAGE_SETTINGS_MAIN) ||
            (s_page == APP_UI_PAGE_MODE) || (s_page == APP_UI_PAGE_LANGUAGE)))
  {
    /* 设备插入优先于设置流程：未确认的临时模式直接丢弃。 */
    s_page = APP_UI_PAGE_CHARGE;      /* 进入充电默认主页。 */
    s_charge_bar_step = 1U;           /* 进度条从 1/4 档开始。 */
    s_last_mascot_tick = now;         /* 重置吉祥物计时。 */
    s_last_charge_bar_tick = now;     /* 重置进度条换档计时。 */
    s_dirty |= APP_UI_DIRTY_FULL;     /* 整页覆盖当前空闲体系页面。 */
    APP_LOG_INFO("[UI] attach detected, page=CHARGE\r\n");
  }
  /* 充电体系任何页面全部拔出时立即返回空闲动画主页。 */
  else if ((charging == 0U) &&
           ((s_page == APP_UI_PAGE_CHARGE) || (s_page == APP_UI_PAGE_POWER) ||
            (s_page == APP_UI_PAGE_DETAIL)))
  {
    /* 充电主页、总功率页、详情页全部统一回到空闲动画。 */
    s_page = APP_UI_PAGE_IDLE;        /* 切换到空闲动画页。 */
    s_mascot_frame = 0U;              /* 空闲动画从第 0 帧开始。 */
    s_charge_bar_step = 1U;           /* 进度条复位，等待下次进入充电页。 */
    s_last_mascot_tick = now;         /* 重置空闲动画换帧计时。 */
    s_dirty |= APP_UI_DIRTY_FULL;     /* 安排完整空闲页覆盖旧页面。 */
    APP_LOG_INFO("[UI] all detached, page=IDLE\r\n");
  }
  /* 空闲体系子页面10秒无有效操作自动返回空闲主页；屏蔽按键不刷新计时。 */
  else if (((s_page == APP_UI_PAGE_GEAR) ||
            (s_page == APP_UI_PAGE_SETTINGS_MAIN) ||
            (s_page == APP_UI_PAGE_MODE) ||
            (s_page == APP_UI_PAGE_LANGUAGE)) &&
           ((now - s_timeout_tick) >= APP_UI_IDLE_SUBPAGE_TIMEOUT_MS))
  {
    s_page = APP_UI_PAGE_IDLE;     /* 空闲体系子页面超时回到空闲动画。 */
    s_mascot_frame = 0U;           /* 空闲动画从第 0 帧重新开始。 */
    s_last_mascot_tick = now;      /* 重置空闲动画换帧计时。 */
    s_dirty |= APP_UI_DIRTY_FULL;  /* 整页重绘。 */
    APP_LOG_INFO("[UI] idle-sub timeout 10s, page=%u\r\n", (unsigned int)s_page);
  }
  /* 【临时停用】充电体系子页面（总功率页/详情页）10秒无操作自动返回充电主页：
     当前正在修改充电详情页各页面，先停掉自动跳转，页面只靠单击循环切换
     （CHARGE → POWER → DETAIL → 下一个在充电口 → CHARGE）。
     详情页改完后把下面 #if 0 / #endif 去掉即可恢复原超时逻辑。 */
#if 0
  else if (((s_page == APP_UI_PAGE_POWER) || (s_page == APP_UI_PAGE_DETAIL)) &&
           ((now - s_timeout_tick) >= APP_UI_CHARGE_SUBPAGE_TIMEOUT_MS))
  {
    s_page = APP_UI_PAGE_CHARGE;   /* 充电体系子页面超时回到充电主页。 */
    s_last_mascot_tick = now;      /* 重置吉祥物计时。 */
    s_last_charge_bar_tick = now;    /* 重置进度条换档计时。 */
    s_dirty |= APP_UI_DIRTY_FULL;  /* 整页重绘。 */
    APP_LOG_INFO("[UI] charge-sub timeout 10s, page=%u\r\n", (unsigned int)s_page);
  }
#endif

  /* 吉祥物在空闲主页和充电主页推进；总功率页和详情页不播放动画。 */
  if (((s_page == APP_UI_PAGE_IDLE) || (s_page == APP_UI_PAGE_CHARGE)) &&
      ((now - s_last_mascot_tick) >= APP_UI_MASCOT_PERIOD_MS))
  {
    s_last_mascot_tick = now; /* 记录本次换帧时刻。 */
    s_mascot_frame = (uint8_t)((s_mascot_frame + 1U) % UI_ASSET_MASCOT_FRAME_COUNT); /* 帧号循环递增。 */
    s_dirty |= APP_UI_DIRTY_MASCOT; /* 仅记录局部刷新请求，本轮稍后才会入队。 */
  }

  /* 充电进度条只在充电主页循环 1/4->2/4->3/4->4/4，进入子页面后停止推进。 */
  if ((s_page == APP_UI_PAGE_CHARGE) &&
      ((now - s_last_charge_bar_tick) >= APP_UI_CHARGE_BAR_PERIOD_MS))
  {
    s_last_charge_bar_tick = now; /* 记录本次换档时刻。 */
    s_charge_bar_step = (uint8_t)((s_charge_bar_step % APP_UI_CHARGE_BAR_STEPS) + 1U); /* 1..4 循环。 */
    s_dirty |= APP_UI_DIRTY_CHARGE_BAR; /* 请求提交最新档位，尚不代表已经绘制。 */
  }

  /* 详情页充电时长只在分钟数真正变化时请求局部重绘，不产生固定周期刷新。 */
  if ((s_page == APP_UI_PAGE_DETAIL) &&
      (AppUI_DetailTimeFingerprint() != s_detail_time_fp))
  {
    s_dirty |= APP_UI_DIRTY_DATA; /* 仅置脏，下面的分区指纹会把它限制为分钟数字槽位局部刷新。 */
  }

  /* 上一批命令若仍在渲染，就只保留刚更新的快照和脏标志，本轮不再追加命令。 */
  if (UI_DrawIsIdle() == 0U) return; /* 队列非空闲时立即返回，等待下一轮主循环继续处理。 */

  /* FULL 优先级最高：先提交整页背景和全部控件，避免局部新数据画到旧页面上。 */
  if ((s_dirty & APP_UI_DIRTY_FULL) != 0U)
  {
    /* 这里只生成整页命令并写入环形队列，不在此函数内直接发送 SPI。 */
    if (AppUI_DrawCurrentPage() != 0U)
    {
      /* 整页命令全部入队成功后才清脏；动态文本已复制，图片仍引用只读素材。 */
      /* 清零只表示本批命令已被队列接受，不表示 LCD 已完成实际绘制。 */
      s_dirty = 0U;
      /* 整页已包含当前全部内容，同步显示指纹，避免后续把未变化的区域重复重绘。 */
      AppUI_SyncDisplayFingerprints();
    }
    /* 无论成功还是失败都先返回；失败时 FULL 会保留，下一轮继续重试。 */
    return;
  }

  /* 没有整页任务时，根据当前页面把各自的局部脏标志转换为绘图命令。 */
  switch ((AppUI_Page)s_page)
  {
    /* 启动页只处理 Logo 的图标亮度和文字展开宽度。 */
    case APP_UI_PAGE_BOOT:
      /* 有 Logo 脏标志且当前 Logo 命令全部入队成功，才进入清除脏标志的分支。 */
      if (((s_dirty & APP_UI_DIRTY_BOOT_LOGO) != 0U) &&
          (AppUI_DrawBootLogo() != 0U))
      {
        /* 仅清除已成功入队的 Logo 脏标志，其他页面的脏位保持不变。 */
        /* 清脏不等于绘制完成，图标和文字像素仍在队列中等待下一轮处理。 */
        s_dirty &= (uint8_t)~APP_UI_DIRTY_BOOT_LOGO;
      }
      /* Logo 命令已提交或本轮无需提交，结束启动页分支。 */
      break;

    /* 空闲页只需要根据帧号局部重绘吉祥物。 */
    case APP_UI_PAGE_IDLE:
      /* 有吉祥物脏标志且图片命令入队成功，才允许清除该脏标志。 */
      if (((s_dirty & APP_UI_DIRTY_MASCOT) != 0U) &&
          (AppUI_DrawMascot() != 0U))
      {
        /* 只清除吉祥物脏标志；真正的像素发送留给下一轮 UI_DrawProcess()。 */
        s_dirty &= (uint8_t)~APP_UI_DIRTY_MASCOT;
      }
      /* 空闲页没有其他局部控件，直接结束分支。 */
      break;

    /* 充电主页只重绘心宝帧和 1/4~4/4 进度条两个动态区域，其余保持静止。 */
    case APP_UI_PAGE_CHARGE:
      /* 充电主页不显示采样数值，DATA 脏位直接丢弃。 */
      s_dirty &= (uint8_t)~APP_UI_DIRTY_DATA;
      /* 吉祥物帧变化且命令入队成功后，清除对应的 MASCOT 脏标志。 */
      if (((s_dirty & APP_UI_DIRTY_MASCOT) != 0U) &&
          (AppUI_DrawMascot() != 0U))
      {
        s_dirty &= (uint8_t)~APP_UI_DIRTY_MASCOT;
      }
      /* 进度条档位变化且命令入队成功后，清除 CHARGE_BAR 脏标志。 */
      if (((s_dirty & APP_UI_DIRTY_CHARGE_BAR) != 0U) &&
          (AppUI_DrawChargeBar() != 0U))
      {
        s_dirty &= (uint8_t)~APP_UI_DIRTY_CHARGE_BAR;
      }
      break;

    /* 总功率页按槽位比较指纹：徽标、橙点与「总功率」静态不动，只刷变化的进度条或数字。 */
    case APP_UI_PAGE_POWER:
      if ((s_dirty & APP_UI_DIRTY_DATA) != 0U)
      {
        all_ok = 1U;
        for (row = 0U; row < APP_UI_PORT_COUNT; row++)
        {
          /* 该行进度条：仅填充百分比变化时局部刷新。 */
          fp = AppUI_PowerRowBarFingerprint(row);
          if (fp != s_power_row_bar_fp[row])
          {
            if (AppUI_DrawChargeRowBar(row) != 0U)
            {
              s_power_row_bar_fp[row] = fp;
            }
            else
            {
              all_ok = 0U; /* 队列满时保留 DATA 脏位，下一轮继续。 */
            }
          }
          /* 该行右侧功率数字：仅显示文本变化时局部刷新。 */
          fp = AppUI_PowerRowTextFingerprint(row);
          if (fp != s_power_row_text_fp[row])
          {
            if (AppUI_DrawChargeRowText(row) != 0U)
            {
              s_power_row_text_fp[row] = fp;
            }
            else
            {
              all_ok = 0U;
            }
          }
        }
        /* 底部已用/总预算数字：仅任一数值变化时局部刷新。 */
        fp = AppUI_PowerBottomFingerprint();
        if (fp != s_power_bottom_fp)
        {
          if (AppUI_DrawChargeBottom() != 0U)
          {
            s_power_bottom_fp = fp;
          }
          else
          {
            all_ok = 0U;
          }
        }
        if (all_ok != 0U) s_dirty &= (uint8_t)~APP_UI_DIRTY_DATA;
      }
      /* 总功率页不播放动画，丢弃对应脏位。 */
      s_dirty &= (uint8_t)~(APP_UI_DIRTY_MASCOT | APP_UI_DIRTY_CHARGE_BAR);
      break;

    /* 详情页四个分区各自比较指纹，只重绘真正变化的区域。 */
    case APP_UI_PAGE_DETAIL:
      if ((s_dirty & APP_UI_DIRTY_DATA) != 0U)
      {
        all_ok = 1U;
        /* 左上端口徽标：仅切换查看端口时变化。 */
        fp = AppUI_DetailBadgeFingerprint();
        if (fp != s_detail_badge_fp)
        {
          if (AppUI_DrawDetailBadge() != 0U) s_detail_badge_fp = fp;
          else all_ok = 0U;
        }
        /* 右上充电时长：仅分钟数变化时刷新数字槽位，描边/TIME/min 保持静止。 */
        fp = AppUI_DetailTimeFingerprint();
        if (fp != s_detail_time_fp)
        {
          if (AppUI_DrawDetailTime() != 0U) s_detail_time_fp = fp;
          else all_ok = 0U;
        }
        /* 左下圆环拆为圆心预算数字与白色实际功率弧：只刷新变化的一项。 */
        fp = AppUI_DetailBudgetFingerprint();
        if (fp != s_detail_budget_fp)
        {
          if (AppUI_DrawDetailBudgetText() != 0U) s_detail_budget_fp = fp;
          else all_ok = 0U;
        }
        fp = AppUI_DetailArcFingerprint();
        if (fp != s_detail_arc_fp)
        {
          if (AppUI_DrawDetailArc() != 0U) s_detail_arc_fp = fp;
          else all_ok = 0U;
        }
        /* 右下协议框拆为协议名、电压+电流组合槽：任一数值变化才刷对应槽位，
         * 组合槽两数始终按固定 12px 留白重排，避免大电压时与电流挤在一起。 */
        if (AppUI_DetailProtocolText() != s_detail_proto_text)
        {
          if (AppUI_DrawDetailProtoText() != 0U)
          {
            s_detail_proto_text = AppUI_DetailProtocolText();
          }
          else all_ok = 0U;
        }
        {
          uint32_t volt_fp = AppUI_DetailVoltFingerprint();
          uint32_t current_fp = AppUI_DetailCurrentFingerprint();
          if ((volt_fp != s_detail_volt_fp) || (current_fp != s_detail_current_fp))
          {
            if (AppUI_DrawDetailVI() != 0U)
            {
              s_detail_volt_fp = volt_fp;
              s_detail_current_fp = current_fp;
            }
            else all_ok = 0U;
          }
        }
        if (all_ok != 0U) s_dirty &= (uint8_t)~APP_UI_DIRTY_DATA;
      }
      /* 详情页不播放动画，丢弃对应脏位。 */
      s_dirty &= (uint8_t)~(APP_UI_DIRTY_MASCOT | APP_UI_DIRTY_CHARGE_BAR);
      break;

    /* 齿轮页静态文字不刷新；设置主页与两个子页单击只局部移动橙色框，不整屏全刷。 */
    case APP_UI_PAGE_GEAR:
      break;

    case APP_UI_PAGE_SETTINGS_MAIN:
      if (((s_dirty & APP_UI_DIRTY_SETTINGS_SEL) != 0U) &&
          (AppUI_DrawSettingsMainCursor() != 0U))
      {
        s_dirty &= (uint8_t)~APP_UI_DIRTY_SETTINGS_SEL;
      }
      s_dirty &= (uint8_t)~(APP_UI_DIRTY_MASCOT | APP_UI_DIRTY_CHARGE_BAR);
      break;

    case APP_UI_PAGE_MODE:
      if (((s_dirty & APP_UI_DIRTY_MODE_SEL) != 0U) &&
          (AppUI_DrawSettingsCursor() != 0U))
      {
        /* 仅清除已入队的局部选中框脏标志；实际像素在下一轮 UI_DrawProcess() 发送。 */
        s_dirty &= (uint8_t)~APP_UI_DIRTY_MODE_SEL;
      }
      /* 模式页不播放吉祥物和进度条，丢弃对应脏位。 */
      s_dirty &= (uint8_t)~(APP_UI_DIRTY_MASCOT | APP_UI_DIRTY_CHARGE_BAR);
      break;

    case APP_UI_PAGE_LANGUAGE:
      if (((s_dirty & APP_UI_DIRTY_LANG_SEL) != 0U) &&
          (AppUI_DrawLanguageCursor() != 0U))
      {
        s_dirty &= (uint8_t)~APP_UI_DIRTY_LANG_SEL;
      }
      s_dirty &= (uint8_t)~(APP_UI_DIRTY_MASCOT | APP_UI_DIRTY_CHARGE_BAR);
      break;

    /* 过温页只刷新温度数值和等级文字，温度计图标和标题保持不动。 */
    case APP_UI_PAGE_OVERTEMP:
      if (((s_dirty & APP_UI_DIRTY_DATA) != 0U) &&
          (AppUI_DrawOverTempValue() != 0U))
      {
        s_dirty &= (uint8_t)~APP_UI_DIRTY_DATA; /* 命令入队成功后才清除数据脏标志。 */
      }
      /* 过温页不播放吉祥物和进度条，丢弃对应脏位。 */
      s_dirty &= (uint8_t)~(APP_UI_DIRTY_MASCOT | APP_UI_DIRTY_CHARGE_BAR);
      break;

    /* 页面枚举损坏时安排一次空闲页整页恢复，不在异常分支直接绘图。 */
    default:
      /* 把非法页面值恢复为确定的空闲页。 */
      APP_LOG_ERROR("[UI] invalid page=%u, recover to IDLE\r\n", (unsigned int)s_page);
      s_page = APP_UI_PAGE_IDLE;
      /* 重置吉祥物计时，避免恢复后立即出现不连续的换帧。 */
      s_last_mascot_tick = now;
      /* 设置 FULL 脏标志，下一轮按完整空闲页重新入队。 */
      s_dirty |= APP_UI_DIRTY_FULL;
      /* 异常恢复任务已经记录，结束默认分支。 */
      break;
  }
}
