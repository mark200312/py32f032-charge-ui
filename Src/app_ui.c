#include "main.h"              /* HAL 类型、系统接口及工程公共声明。 */
#include "app_ui.h"            /* 本模块对外页面事件和端口更新接口。 */
#include "ui_draw.h"           /* 绘图命令入队、同步渲染接口和 RGB565 调色板。 */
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
 *   -> 按最新端口状态进入空闲动画或真实数据充电页 -> 短按查看功率页、长按设置模式
 *   -> 双击确认所选模式 -> 全部拔出后返回空闲动画。
 * 显示原则：不使用阻塞式秒级延时，不伪造手机型号或 SOC，动画只刷新对应控件。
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
#define APP_UI_ACTIVITY_PERIOD_MS   60U    /* 充电活动条的位置刷新间隔，单位 ms。 */
#define APP_UI_ACTIVITY_STEP        4U     /* 每次刷新增加到活动条相位的步进值。 */
#define APP_UI_DISPLAY_REFRESH_MS   2000U  /* 稳定数值区的最小刷新间隔，不影响动画和状态切换。 */
#define APP_UI_FILTER_WEIGHT        8U     /* 指数滤波总权重：历史值占7/8，新采样占1/8。 */

/* 新启动 Logo 按 252x58 原始尺寸居中放在 320x170 屏幕上。 */
#define APP_UI_BOOT_LOGO_X          34     /* Logo 左上角 X 坐标：(320-252)/2。 */
#define APP_UI_BOOT_LOGO_Y          56     /* Logo 左上角 Y 坐标：(170-58)/2。 */

/* ======================== 局部刷新脏标志 ======================== */
#define APP_UI_DIRTY_FULL           (1U << 0)  /* 整页无效，需要重绘静态区域和全部控件。 */
#define APP_UI_DIRTY_DATA           (1U << 1)  /* 采样值或端口状态变化，需要重绘数据区域。 */
#define APP_UI_DIRTY_MASCOT         (1U << 2)  /* 动画帧变化，需要重绘吉祥物区域。 */
#define APP_UI_DIRTY_ACTIVITY       (1U << 3)  /* 活动相位变化，需要重绘底部活动条。 */
#define APP_UI_DIRTY_BOOT_LOGO      (1U << 4)  /* 图形亮度或文字可见宽度变化，需要局部重绘。 */
#define APP_UI_DIRTY_MODE_SEL       (1U << 5)  /* 模式页橙色选中框移动，只需重绘旧框和新框两个局部区域。 */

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
  APP_UI_PAGE_GEAR,      /* 齿轮设置提示页：空闲页单击进入，长按2秒进入模式页。 */
  APP_UI_PAGE_MODE,      /* 三模式选择页：单击切换，双击确认并返回空闲页。 */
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
static uint16_t s_activity_phase;    /* 活动条动画相位，不代表 SOC。 */
static uint8_t s_boot_icon_level;    /* 左侧图形当前亮度等级，范围 0~8。 */
static uint16_t s_boot_text_width;   /* 双行文字当前可见源宽度，范围 0~168。 */
static uint32_t s_boot_start_tick;   /* 黑屏、图形淡入和文字展开共用的计时起点。 */
static uint32_t s_boot_hold_start_tick; /* 完整 Logo 实际绘制完成后的独立停留计时起点，0=尚未开始。 */
static uint32_t s_last_logo_tick;    /* 上一次更新 Logo 动画画面时的 HAL_GetTick()。 */
static uint32_t s_last_mascot_tick;  /* 上一次吉祥物换帧时的 HAL_GetTick()。 */
static uint32_t s_last_activity_tick;/* 上一次活动条更新时的 HAL_GetTick()。 */
static PowerAllocator_Mode s_settings_mode; /* 模式页正在浏览、尚未确认的临时模式。 */
static uint8_t s_settings_drawn_mode;  /* 屏幕上橙色选中框当前所在模式，供局部移动时擦除旧框。 */
static uint8_t s_detail_port;        /* 详情页当前端口下标：0=C1，1=C2，2=A1。 */
static uint32_t s_timeout_tick;      /* 子页面最近一次生效操作的时间戳，用于超时自动返回。 */
static uint32_t s_filter_voltage_mv[APP_UI_PORT_COUNT]; /* 三口各自连续滤波的电压，不直接等于屏幕量化值。 */
static uint32_t s_filter_current_ma[APP_UI_PORT_COUNT]; /* 三口各自连续滤波的电流，仅用于显示。 */
static uint8_t s_filter_ready_mask;        /* 每一位表示对应端口是否已用首个有效样本初始化滤波值。 */
static uint32_t s_display_tick[APP_UI_PORT_COUNT]; /* 各口最近一次实际改变显示数值或状态的时间。 */
static uint32_t s_preview_tick[APP_UI_PORT_COUNT]; /* PORT=0 等无法进入ACTIVE时，串口预览的上次打印时间。 */
static uint32_t s_attach_tick[APP_UI_PORT_COUNT];  /* 各口本次进入 ACTIVE 的时刻，用于详情页充电时长。 */
static uint8_t s_attach_valid[APP_UI_PORT_COUNT];  /* 每一位表示对应端口是否已记录有效的插入时刻。 */
static uint8_t s_overtemp_return_page;  /* 进入过温页前所在页面，温度恢复后返回该页面。 */
static int16_t s_overtemp_last_deci;    /* 最近一次提交到过温页显示的温度，单位 0.1°C。 */
static uint8_t s_overtemp_last_level;   /* 最近一次提交到过温页显示的等级，见 NTC_Level。 */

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
 * @brief  获取模式页工具用的短名称（不含功率），用于横向三框第一行。
 * @param  mode：节能、均衡或全速模式。
 * @retval 只读短名称字符串；无效编号返回 "----"。
 */
static const char *AppUI_ModeName(PowerAllocator_Mode mode)
{
  switch (mode)
  {
    case POWER_ALLOCATOR_MODE_ECO:     return "ECO";   /* 养护模式。 */
    case POWER_ALLOCATOR_MODE_BALANCE: return "SMART"; /* 智能模式。 */
    case POWER_ALLOCATOR_MODE_FULL:    return "TURBO"; /* 性能模式。 */
    default:                           return "----";  /* 未知模式占位。 */
  }
}

/**
 * @brief  获取模式页工具用的功率档位文本，用于横向三框第二行。
 * @param  mode：节能、均衡或全速模式。
 * @retval 只读功率字符串；无效编号返回 "--W"。
 */
static const char *AppUI_ModeWatts(PowerAllocator_Mode mode)
{
  switch (mode)
  {
    case POWER_ALLOCATOR_MODE_ECO:     return "25W";  /* 单口节能上限。 */
    case POWER_ALLOCATOR_MODE_BALANCE: return "45W";  /* 单口均衡上限。 */
    case POWER_ALLOCATOR_MODE_FULL:    return "65W";  /* 单口全速上限。 */
    default:                           return "--W";  /* 未知模式占位。 */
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
 * @note   空闲页按原始 48:40 比例显示为 192x160；充电页显示为 108x90。
 *         返回成功仅表示命令已保存，实际像素在 UI_DrawProcess() 中发送。
 */
static uint8_t AppUI_DrawMascot(void)
{
  const UI_IndexedImage *image = UI_AssetGetMascot(s_mascot_frame); /* 帧资源位于 Flash，入队和同步绘制期间保持不变。 */

  if (s_page == APP_UI_PAGE_IDLE)
  {
    /* 192x160 保持 6:5 比例，水平居中且屏幕上下各留 5 像素。 */
    return UI_DrawBitmapScaled(image, 64, 5, 192U, 160U, 0x0000U);
  }
  if (s_page == APP_UI_PAGE_CHARGE)
  {
    /* 108x90 同样保持 6:5 比例，并在 108x96 面板内垂直居中。 */
    return UI_DrawBitmapScaled(image, 204, 23, 108U, 90U, UI_COLOR_PANEL);
  }

  return 1U; /* 其他页面没有吉祥物，视为无需排队的成功空操作。 */
}

/**
 * @brief  提交充电主页的整机总功率大字命令。
 * @param  无。
 * @retval 1 表示背景和文字命令均已入队。
 * @note   先覆盖数值区域再绘制文字，局部刷新时不会残留更长旧数字。
 *         总功率显示为整数 W，隐藏无意义的小幅波动。
 */
static uint8_t AppUI_DrawTotalPower(void)
{
  char text[12];        /* 格式化暂存，UI 接口会立即复制内容。 */
  uint8_t accepted = 1U;/* 聚合背景和文字命令的入队结果。 */

  accepted &= UI_DrawGradientRect(12, 58, 184, 26); /* 总功率文字底层背景。 */
  AppUI_FormatDecimal(text, AppUI_TotalPower(), 1000U, 0U, 'W'); /* 整数 W。 */
  accepted &= UI_DrawTextGradient(12, 60, text, 3U, UI_COLOR_YELLOW); /* 三倍字号。 */
  return accepted;
}

/**
 * @brief  提交总功率页三路明细：自上而下顺序 A1、C1、C2，含徽标、进度条和功率值。
 * @param  无。
 * @retval 1 表示整批数据命令均已入队，0 表示至少一条命令未入队。
 * @note   进度条填充比例 = 该口功率 ÷ 该口预算；无设备行显示 --W 或 ERR。
 *         底部再输出分隔线与“已用总功率/总预算”。
 */
static uint8_t AppUI_DrawChargeData(void)
{
  static const uint8_t row_order[APP_UI_PORT_COUNT] = {
    APP_UI_PORT_A1, APP_UI_PORT_C1, APP_UI_PORT_C2 /* 自上而下的显示顺序。 */
  };
  static const char *const port_names[APP_UI_PORT_COUNT] = {"C1", "C2", "A1"}; /* 按快照下标索引的名称。 */
  char text[12];             /* 局部格式化数组，入队时被复制。 */
  char total_used[8];        /* 已用总功率文本。 */
  char total_max[8];         /* 总预算文本。 */
  uint8_t accepted = 1U;     /* 聚合入队结果。 */
  uint8_t row;               /* 自上而下的行号。 */
  PowerAllocator_Plan plan;  /* 读取总预算用于底部显示。 */

  /* 遍历三行端口，每行画徽标、进度条和功率值。 */
  for (row = 0U; row < APP_UI_PORT_COUNT; row++)
  {
    uint8_t index = row_order[row];               /* 本行对应的端口下标。 */
    int16_t row_y = (int16_t)(30 + (row * 46));   /* 行顶部 Y：30/76/122，避免末行压到分隔线。 */
    int16_t badge_cy = (int16_t)(row_y + 7);      /* 徽标圆心与进度条垂直居中。 */
    uint8_t percent = AppUI_PortPercent(index);   /* 本行进度百分比。 */
    const char *name = port_names[index];         /* 端口固定名称。 */

    /* 圆形端口徽标：橙底白字。 */
    accepted &= UI_DrawFillCircle(32, badge_cy, 16U, UI_COLOR_ORANGE);
    {
      uint16_t nw = UI_TextWidth(name, 1U); /* 徽标文字宽度。 */
      accepted &= UI_DrawText((int16_t)(32 - (nw / 2U)), (int16_t)(badge_cy - 3),
                              name, 1U, UI_COLOR_TEXT, UI_COLOR_ORANGE);
    }

    /* 圆角进度条：橙色填充 + 灰色轨道。 */
    accepted &= UI_DrawRoundBar(58, row_y, 156U, 14U, percent,
                                UI_COLOR_ORANGE, UI_COLOR_TRACK);

    /* 右侧功率值：在线时 C1/C2 显示整数 W，A1 显示一位小数 W；错误显示 ERR，空闲显示 --W。 */
    if (s_ports[index].status == APP_UI_PORT_ACTIVE)
    {
      /* A1 使用 100mW 量化，必须保留一位小数才能显示 22.5W；C 口仍为整数。 */
      AppUI_FormatDecimal(text, s_ports[index].power_mw, 1000U,
                          (index == APP_UI_PORT_A1) ? 1U : 0U, 'W');
      accepted &= UI_DrawTextGradient(226, (int16_t)(row_y - 1), text, 2U, UI_COLOR_TEXT);
    }
    else
    {
      accepted &= UI_DrawTextGradient(226, (int16_t)(row_y - 1),
                                      (s_ports[index].status == APP_UI_PORT_ERROR) ? "ERR" : "--W",
                                      2U, UI_COLOR_MUTED);
    }
  }

  /* 底部总功率行：分隔线 + 橙点 + TOTAL + 已用/总预算。 */
  PowerAllocator_GetPlan(&plan);                                           /* 取当前计划。 */
  AppUI_FormatDecimal(total_used, AppUI_TotalPower(), 1000U, 0U, 'W');     /* 已用功率。 */
  AppUI_FormatDecimal(total_max, plan.total_limit_mw, 1000U, 0U, 'W');     /* 总预算。 */

  accepted &= UI_DrawFillRect(14, 146, 292, 2U, UI_COLOR_TRACK);           /* 分隔线。 */
  accepted &= UI_DrawFillCircle(22, 157, 5U, UI_COLOR_ORANGE);             /* 橙色圆点。 */
  accepted &= UI_DrawTextGradient(34, 152, "TOTAL", 1U, UI_COLOR_MUTED);   /* 总功率标签。 */
  accepted &= UI_DrawTextGradient(190, 150, total_used, 2U, UI_COLOR_TEXT);/* 已用功率。 */
  {
    uint16_t used_w = UI_TextWidth(total_used, 2U);            /* 已用文本宽度。 */
    int16_t slash_x = (int16_t)(190 + used_w + 2);             /* 斜杠位置。 */
    accepted &= UI_DrawTextGradient(slash_x, 150, "/", 2U, UI_COLOR_MUTED); /* 分隔斜杠。 */
    accepted &= UI_DrawTextGradient((int16_t)(slash_x + 16), 150, total_max, 2U, UI_COLOR_MUTED); /* 总预算。 */
  }

  return accepted; /* 返回整批入队结果，实际 SPI 绘制由后续 UI_DrawProcess() 同步执行。 */
}

/**
 * @brief  将当前活动相位提交为充电页底部活动条绘制命令。
 * @param  无。
 * @retval 1 表示命令已接受，0 表示队列未接受该命令。
 * @note   色块循环只表达充电活动，不表示手机 SOC 或充电百分比；
 *         本函数只入队，下一轮 UI_DrawProcess() 才生成并发送像素。
 */
static uint8_t AppUI_DrawActivity(void)
{
  /* 相位按值复制进命令，后续动画递增不会影响已经排队的这一帧。 */
  return UI_DrawActivityBar(12, 150, 296, 10, s_activity_phase, 1U,
                            UI_COLOR_GREEN, UI_COLOR_TRACK);
}

/**
 * @brief  提交充电主页命令：品牌、充电标题、整机总功率、吉祥物和活动条。
 * @param  无。
 * @retval 1 表示整批命令均已入队，0 表示至少一条命令未入队。
 * @note   充电主页只显示整机总功率；各口明细在总功率页和详情页查看。
 *         本函数只入队，实际 SPI 发送由后续 UI_DrawProcess() 完成。
 */
static uint8_t AppUI_DrawChargeHome(void)
{
  uint8_t accepted = 1U; /* 聚合主页所有命令的入队结果。 */

  accepted &= UI_DrawTextGradient(12, 10, "MIRACLE HEART", 1U, UI_COLOR_MUTED); /* 品牌文字。 */
  accepted &= UI_DrawTextGradient(12, 28, "FAST CHARGING", 2U, UI_COLOR_TEXT);  /* 页面标题。 */
  accepted &= UI_DrawTextGradient(12, 49, "TOTAL POWER", 1U, UI_COLOR_MUTED);   /* 总功率标签。 */
  accepted &= UI_DrawFillRect(204, 20, 108, 96, UI_COLOR_PANEL);                /* 吉祥物底板。 */
  accepted &= UI_DrawTextGradient(12, 136, "CHARGE ACTIVITY", 1U, UI_COLOR_MUTED); /* 活动条标签。 */
  accepted &= AppUI_DrawTotalPower(); /* 三倍字号总功率。 */
  accepted &= AppUI_DrawMascot();     /* 充电页吉祥物动画帧。 */
  accepted &= AppUI_DrawActivity();   /* 底部活动条。 */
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

/* 模式页三个横向选项框的统一几何参数：整页绘制与橙色框局部移动共用，保证无接缝。 */
#define APP_UI_MODE_BOX_W        92U  /* 单个模式框宽度。 */
#define APP_UI_MODE_BOX_H        96U  /* 单个模式框高度。 */
#define APP_UI_MODE_BOX_Y        46U  /* 模式框顶部 Y。 */
#define APP_UI_MODE_BOX_GAP      9U   /* 相邻模式框间距。 */
#define APP_UI_MODE_BOX_START_X  14U  /* 第一个模式框左边 X。 */
#define APP_UI_MODE_BOX_RADIUS   16U  /* 选中框圆角半径。 */
#define APP_UI_MODE_BOX_LINE     3U   /* 选中框描边线宽。 */
#define APP_UI_MODE_NAME_Y_OFF   28U  /* 第一行名称相对框顶的偏移。 */
#define APP_UI_MODE_WATT_Y_OFF   62U  /* 第二行功率相对框顶的偏移。 */

/**
 * @brief  计算第 index 个模式框的左边 X 坐标。
 * @param  index：模式枚举下标 0~2。
 * @retval 该选项框左上角 X。
 */
static uint16_t AppUI_ModeBoxX(uint8_t index)
{
  return (uint16_t)(APP_UI_MODE_BOX_START_X +
                    ((uint16_t)index * (APP_UI_MODE_BOX_W + APP_UI_MODE_BOX_GAP)));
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

  /* 顶部居中操作提示：1.5 倍字号（介于 1 倍标签与 2 倍模式文字之间），位置下移。 */
  {
    const char *hint = "DOUBLE:SWITCH"; /* 双击切换提示。 */
    uint16_t hw = UI_TextWidthEx(hint, 3U, 2U); /* 3/2 倍字号宽度，用于水平居中。 */
    accepted &= UI_DrawTextGradientEx((int16_t)((LCD_WIDTH - hw) / 2U), 22,
                                      hint, 3U, 2U, UI_COLOR_MUTED);
  }

  /* 按功率分配器枚举顺序横向排列三个模式框。 */
  for (i = 0U; i < POWER_ALLOCATOR_MODE_COUNT; i++)
  {
    PowerAllocator_Mode mode = (PowerAllocator_Mode)i; /* 将循环下标还原为模式枚举。 */
    uint16_t bx = AppUI_ModeBoxX(i);          /* 当前框左边 X。 */
    uint16_t center = (uint16_t)(bx + (APP_UI_MODE_BOX_W / 2U)); /* 当前框水平中心。 */
    const char *name = AppUI_ModeName(mode);  /* 第一行短名称。 */
    const char *watt = AppUI_ModeWatts(mode); /* 第二行功率。 */
    uint16_t nw = UI_TextWidth(name, 2U);     /* 名称像素宽度。 */
    uint16_t ww = UI_TextWidth(watt, 2U);     /* 功率像素宽度。 */

    /* 仅当前临时选中的模式绘制橙色圆角选中框。 */
    if (mode == s_settings_mode)
    {
      accepted &= UI_DrawRoundRectOutline((int16_t)bx, (int16_t)APP_UI_MODE_BOX_Y,
                                          APP_UI_MODE_BOX_W, APP_UI_MODE_BOX_H,
                                          APP_UI_MODE_BOX_RADIUS, APP_UI_MODE_BOX_LINE,
                                          UI_COLOR_ORANGE);
    }
    /* 名称与功率两行文字水平居中，未选中项无边框。 */
    accepted &= UI_DrawTextGradient((int16_t)(center - (nw / 2U)),
                                    (int16_t)(APP_UI_MODE_BOX_Y + APP_UI_MODE_NAME_Y_OFF),
                                    name, 2U, UI_COLOR_TEXT);
    accepted &= UI_DrawTextGradient((int16_t)(center - (ww / 2U)),
                                    (int16_t)(APP_UI_MODE_BOX_Y + APP_UI_MODE_WATT_Y_OFF),
                                    watt, 2U, UI_COLOR_MUTED);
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
  uint16_t tw;           /* 提示文字像素宽度，用于水平居中。 */

  /* 绘制参考 UI 风格的亮橙色空心描边齿轮，外轮廓半径 40，整体直径约 80 像素。 */
  accepted &= UI_DrawGearIcon(cx, cy, 40U, UI_COLOR_HEX(0xFF5A1F));

  /* 齿轮下方居中显示灰色英文长按提示（与参考 UI 的灰色说明文字一致）。 */
  tw = UI_TextWidth("HOLD 2S TO SETTINGS", 2U);
  accepted &= UI_DrawTextGradient((int16_t)((LCD_WIDTH - tw) / 2U), 112,
                                  "HOLD 2S TO SETTINGS", 2U, UI_COLOR_HEX(0x8C8C8C));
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
  const char *level_text;        /* 等级文字：警告或严重。 */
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
  level_text = (s_overtemp_last_level >= (uint8_t)NTC_LEVEL_PROTECT)
                 ? "CRITICAL" : "WARNING";
  level_color = (s_overtemp_last_level >= (uint8_t)NTC_LEVEL_PROTECT)
                  ? UI_COLOR_RED : UI_COLOR_YELLOW;

  /* 温度数值两倍字号，等级文字一倍字号，均左对齐在标题下方。 */
  accepted &= UI_DrawTextGradient(134, 88, text, 2U, level_color);
  accepted &= UI_DrawTextGradient(134, 112, level_text, 1U, level_color);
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
  /* 右侧白色大字标题；字库仅 ASCII，用英文替代设计稿中文。 */
  accepted &= UI_DrawTextGradient(134, 56, "OVER TEMP", 3U, UI_COLOR_TEXT);
  /* 标题下方显示实时温度与等级。 */
  accepted &= AppUI_DrawOverTempValue();
  return accepted; /* 调用者只在返回 1 时清除整页脏标志。 */
}

/**
 * @brief  提交充电页单个物理端口的详情命令：徽标 + 充电时长框 + 功率圆环 + 协议框。
 * @param  无；使用 s_detail_port 选择 C1、C2 或 A1。
 * @retval 1 表示全部命令已入队，0 表示当前不是详情视图或入队失败。
 * @note   每次重绘都整块重画，避免新旧文本长度不同留下残影。
 * @note   A1 没有 PD 请求：协议框显示 DPDM 解码结果（QC/FCP/SCP/AFC/PE），数值区域保持 --。
 */
static uint8_t AppUI_DrawChargeDetail(void)
{
  static const char *const port_names[APP_UI_PORT_COUNT] = {"C1", "C2", "A1"}; /* 端口固定名称。 */
  const AppUI_PortSnapshot *port; /* 当前聚焦端口的显示快照。 */
  uint8_t index;                  /* 端口快照下标。 */
  uint8_t accepted = 1U;          /* 聚合所有命令的入队结果。 */
  uint8_t percent;                /* 圆环填充百分比。 */
  char text[16];                  /* 格式化暂存，UI 接口会立即复制内容。 */
  char vtext[12];                 /* 请求电压文本。 */
  char atext[12];                 /* 请求电流文本。 */
  char num[8];                    /* 充电时长分钟数文本。 */
  uint8_t have_time;              /* 是否存在有效充电时长。 */
  int16_t ring_cx = 46;           /* 圆环圆心 X。 */
  int16_t ring_cy = 120;          /* 圆环圆心 Y。 */

  /* 端口下标越界时不生成详情命令。 */
  if (s_detail_port >= APP_UI_PORT_COUNT)
  {
    return 0U;
  }
  index = s_detail_port; /* 0=C1，1=C2，2=A1。 */
  port = &s_ports[index];
  percent = AppUI_PortPercent(index); /* 功率占预算的比例。 */

  /* 左上圆形端口徽标：橙底白字。 */
  accepted &= UI_DrawFillCircle(40, 38, 24U, UI_COLOR_ORANGE);
  {
    uint16_t nw = UI_TextWidth(port_names[index], 2U); /* 徽标文字宽度。 */
    accepted &= UI_DrawText((int16_t)(40 - (nw / 2U)), 31, port_names[index], 2U,
                            UI_COLOR_TEXT, UI_COLOR_ORANGE);
  }

  /* 右上充电时长框（白色圆角描边）。 */
  accepted &= UI_DrawRoundRectOutline(96, 14, 212U, 46U, 23U, 2U, UI_COLOR_TEXT);
  accepted &= UI_DrawTextGradient(110, 30, "TIME", 1U, UI_COLOR_MUTED);
  have_time = 0U;
  /* 仅在线且已记录插入时刻时显示真实时长，否则显示 --。 */
  if ((port->status == APP_UI_PORT_ACTIVE) && (s_attach_valid[index] != 0U))
  {
    uint32_t elapsed = HAL_GetTick() - s_attach_tick[index]; /* 无符号差值自然处理回绕。 */
    have_time = 1U;
    AppUI_FormatDecimal(num, elapsed / 60000U, 1U, 0U, 0); /* 分钟数（无单位）。 */
    accepted &= UI_DrawTextGradient(198, 24, num, 2U, UI_COLOR_TEXT);
    {
      uint16_t nw = UI_TextWidth(num, 2U); /* 数字宽度，用于紧接单位。 */
      accepted &= UI_DrawTextGradient((int16_t)(198 + nw + 4), 30, "min", 1U, UI_COLOR_MUTED);
    }
  }
  if (have_time == 0U)
  {
    accepted &= UI_DrawTextGradient(198, 24, "--", 2U, UI_COLOR_MUTED);
  }

  /* 左下功率圆环，中心显示当前功率。 */
  accepted &= UI_DrawPowerRingGradient(ring_cx, ring_cy, 40U, 31U, percent,
                                       UI_COLOR_ORANGE, UI_COLOR_TRACK);
  if (port->status == APP_UI_PORT_ACTIVE)
  {
    /* A1 使用 100mW 量化，保留一位小数；C1/C2 仍显示整数 W。 */
    AppUI_FormatDecimal(text, port->power_mw, 1000U,
                        (index == APP_UI_PORT_A1) ? 1U : 0U, 'W');
  }
  else
  {
    text[0] = '-'; text[1] = '-'; text[2] = '\0'; /* 非在线端口占位。 */
  }
  {
    uint16_t tw = UI_TextWidth(text, 2U); /* 功率文本宽度。 */
    accepted &= UI_DrawTextGradient((int16_t)(ring_cx - (tw / 2U)),
                                    (int16_t)(ring_cy - 7), text, 2U,
                                    (port->status == APP_UI_PORT_ACTIVE) ? UI_COLOR_TEXT : UI_COLOR_MUTED);
  }

  /* 右下协议框（白色圆角描边），显示协议与请求电压/电流。 */
  accepted &= UI_DrawRoundRectOutline(96, 80, 212U, 54U, 27U, 2U, UI_COLOR_TEXT);
  if (port->status == APP_UI_PORT_ACTIVE)
  {
    const char *proto = (port->protocol != NULL) ? port->protocol : "NONE"; /* 协议名称。 */
    accepted &= UI_DrawTextGradient(110, 96, proto, 2U, UI_COLOR_CYAN);
    if (index != APP_UI_PORT_A1)
    {
      /* C1/C2：显示 PD 协商得到的请求电压和电流。 */
      AppUI_FormatDecimal(vtext, port->requested_voltage_mv, 1000U, 1U, 'V'); /* 请求电压。 */
      AppUI_FormatDecimal(atext, port->requested_current_ma, 1000U, 1U, 'A'); /* 请求电流。 */
      accepted &= UI_DrawTextGradient(158, 96, vtext, 2U, UI_COLOR_TEXT);
      {
        uint16_t vw = UI_TextWidth(vtext, 2U); /* 电压文本宽度。 */
        accepted &= UI_DrawTextGradient((int16_t)(158 + vw + 8), 96, atext, 2U, UI_COLOR_TEXT);
      }
    }
    else
    {
      /* A1：只有 DPDM 协议，没有 PD 请求值，数值区域保持 -- 不伪造数据。 */
      accepted &= UI_DrawTextGradient(158, 96, "--", 2U, UI_COLOR_MUTED);
    }
  }
  else
  {
    /* 非在线端口没有有效的协议和协商数据：错误显示 ERROR，空闲显示 ---- 和 --。 */
    const char *proto = (port->status == APP_UI_PORT_ERROR) ? "ERROR" : "----";
    accepted &= UI_DrawTextGradient(110, 96, proto, 2U, UI_COLOR_MUTED);
    accepted &= UI_DrawTextGradient(158, 96, "--", 2U, UI_COLOR_MUTED);
  }

  return accepted; /* 返回整批入队结果，实际 SPI 绘制由 UI_DrawProcess() 完成。 */
}

/**
 * @brief  页面切换或首次初始化时提交一次完整页面绘制批次。
 * @param  无。
 * @retval 1 表示整页命令全部被接受，0 表示至少一个命令未能入队。
 * @note   启动页和空闲页使用纯黑，充电相关页面使用黑色到深棕色渐变。
 *         这里只形成队列命令；调用者清除脏标志后，LCD 仍可能尚未开始绘制。
 */
static uint8_t AppUI_DrawCurrentPage(void)
{
  uint8_t accepted = 1U; /* 背景和页面控件共同组成一个不可静默丢弃的整页批次。 */

  /* 齿轮页、模式页、充电相关页面和过温页共用黑色到深棕色渐变背景。 */
  if ((s_page == APP_UI_PAGE_GEAR) || (s_page == APP_UI_PAGE_MODE) ||
      (s_page == APP_UI_PAGE_CHARGE) || (s_page == APP_UI_PAGE_POWER) ||
      (s_page == APP_UI_PAGE_DETAIL) || (s_page == APP_UI_PAGE_OVERTEMP))
  {
    accepted &= UI_DrawGradientRect(0, 0, LCD_WIDTH, LCD_HEIGHT);
  }
  else
  {
    /* 启动页与空闲页以纯黑命令覆盖整屏，清除上一页面内容。 */
    accepted &= UI_DrawFillRect(0, 0, LCD_WIDTH, LCD_HEIGHT, 0x0000U);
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

    case APP_UI_PAGE_MODE:
      /* 模式页按当前临时选择生成高亮选项。 */
      accepted &= AppUI_DrawSettings();
      break;

    case APP_UI_PAGE_CHARGE:
      /* 充电主页：总功率、吉祥物和活动条。 */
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
  s_activity_phase = 0U;                 /* 活动条相位归零。 */
  s_boot_icon_level = 0U; /* 首次全屏绘制保持纯黑，150ms 后再开始图形淡入。 */
  s_boot_text_width = 0U;                /* 初始不显示 Logo 文字。 */
  s_settings_mode = POWER_ALLOCATOR_MODE_FULL; /* 模式页临时选项初始化为性能模式。 */
  s_settings_drawn_mode = 0xFFU;        /* 尚未绘制模式页，橙色框位置未知，等待整页提交时同步。 */
  s_detail_port = 0U;                    /* 详情页默认从 C1 开始。 */
  s_timeout_tick = 0U;                   /* 进入子页面时会重新写入当前 tick。 */
  s_overtemp_return_page = APP_UI_PAGE_IDLE; /* 过温页恢复后默认返回空闲页。 */
  s_overtemp_last_deci = 0;              /* 尚未显示过温度。 */
  s_overtemp_last_level = (uint8_t)NTC_LEVEL_NORMAL; /* 初始温度等级为正常。 */
  s_dirty = APP_UI_DIRTY_FULL;           /* 请求首次整页黑屏和当前 Logo 状态入队。 */

  /* 上电时没有有效采样，三个端口统一清零并置为空闲。 */
  for (i = 0U; i < APP_UI_PORT_COUNT; i++)
  {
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
  s_last_activity_tick = now;         /* 活动条使用同一时间基准。 */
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
 * @note   ACTIVE 数值最多每2秒更新一次；插入、拔出和错误状态立即更新。
 *         PORT=0但电气采样有效时，每2秒输出[UI] preview，不改变真实端口状态。
 */
static void AppUI_UpdateSnapshot(uint8_t index, const HY5334_Data *data,
                                 HY5334_Status status)
{
  AppUI_PortSnapshot updated; /* 先构造完整新快照，再与旧快照一次性比较和替换。 */
  AppUI_PortSnapshot filtered;/* 保存滤波量化结果，也可用于PORT=0时的纯串口预览。 */
  uint8_t numeric_valid = 0U; /* 1=本次存在有效电气采样，不要求PORT解码必须有效。 */
  uint8_t filter_mask;        /* 当前端口在滤波初始化掩码中的位。 */
  uint32_t now;               /* 本次状态与显示时间判断共用的系统毫秒值。 */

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

  /* 当前采样无法进入真实ACTIVE画面时，每2秒打印一次同算法的显示预览。 */
  if ((numeric_valid != 0U) && (updated.status != APP_UI_PORT_ACTIVE) &&
      ((now - s_preview_tick[index]) >= APP_UI_DISPLAY_REFRESH_MS))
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

  /* 量化值、协议和状态均未变化时保持原画面，也不重复输出显示日志。 */
  if ((updated.voltage_mv == s_ports[index].voltage_mv) &&
      (updated.current_ma == s_ports[index].current_ma) &&
      (updated.power_mw == s_ports[index].power_mw) &&
      (updated.requested_voltage_mv == s_ports[index].requested_voltage_mv) &&
      (updated.requested_current_ma == s_ports[index].requested_current_ma) &&
      (updated.requested_position == s_ports[index].requested_position) &&
      (updated.protocol == s_ports[index].protocol) &&
      (updated.status == s_ports[index].status))
  {
    return;
  }

  /* ACTIVE 的数值变化受2秒死区限制；状态变化绕过该限制并立即显示。 */
  if ((updated.status == APP_UI_PORT_ACTIVE) &&
      (s_ports[index].status == APP_UI_PORT_ACTIVE) &&
      ((now - s_display_tick[index]) < APP_UI_DISPLAY_REFRESH_MS))
  {
    return;
  }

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
  s_display_tick[index] = now;       /* 记录本次实际显示变化的时间。 */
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
 * @note   空闲体系：空闲页单击进齿轮页；齿轮页长按满2秒进模式页；
 *         模式页单击切换、双击确认并保存、长按屏蔽。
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
          s_settings_mode = PowerAllocator_GetSelectedMode(); /* 从已保存模式开始浏览。 */
          s_page = APP_UI_PAGE_MODE;
          s_timeout_tick = now;          /* 进入模式页重新开始计时。 */
          s_dirty |= APP_UI_DIRTY_FULL;
          APP_LOG_INFO("[UI] key=LONG page=MODE selected=%u\r\n",
                       (unsigned int)s_settings_mode);
        }
        else
        {
          /* 按压早于保护期，说明不是齿轮页上主动发起的长按，保持齿轮页并等待超时。 */
          APP_LOG_INFO("[UI] key=LONG ignored in GEAR, start_delta=%ldms\r\n",
                       (long)(press_tick - s_timeout_tick));
        }
      }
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
  uint8_t charging;  /* 本轮启动动画和页面切换共用的 ACTIVE 快照判断结果。 */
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
            s_activity_phase = 0U;        /* 新充电页活动条从初始相位开始。 */
            s_last_mascot_tick = now;     /* 以页面切换时刻重新计算换帧间隔。 */
            s_last_activity_tick = now;   /* 以页面切换时刻重新计算活动条间隔。 */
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
               (target == APP_UI_PAGE_MODE))
      {
        if (charging != 0U) target = APP_UI_PAGE_CHARGE; /* 充电中则回充电主页。 */
      }
      else
      {
        target = (charging != 0U) ? APP_UI_PAGE_CHARGE : APP_UI_PAGE_IDLE;
      }
      s_page = target;               /* 恢复到与当前状态兼容的原页面。 */
      s_mascot_frame = 0U;           /* 动画从第 0 帧重新开始。 */
      s_activity_phase = 0U;         /* 活动条相位复位。 */
      s_last_mascot_tick = now;      /* 重置吉祥物换帧计时。 */
      s_last_activity_tick = now;    /* 重置活动条计时。 */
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
            (s_page == APP_UI_PAGE_MODE)))
  {
    /* 设备插入优先于设置流程：未确认的临时模式直接丢弃。 */
    s_page = APP_UI_PAGE_CHARGE;      /* 进入充电默认主页。 */
    s_activity_phase = 0U;            /* 活动条从初始相位开始。 */
    s_last_mascot_tick = now;         /* 重置吉祥物计时。 */
    s_last_activity_tick = now;       /* 重置活动条计时。 */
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
    s_activity_phase = 0U;            /* 清除不再显示的活动相位。 */
    s_last_mascot_tick = now;         /* 重置空闲动画换帧计时。 */
    s_dirty |= APP_UI_DIRTY_FULL;     /* 安排完整空闲页覆盖旧页面。 */
    APP_LOG_INFO("[UI] all detached, page=IDLE\r\n");
  }
  /* 空闲体系子页面10秒无有效操作自动返回空闲主页；屏蔽按键不刷新计时。 */
  else if (((s_page == APP_UI_PAGE_GEAR) || (s_page == APP_UI_PAGE_MODE)) &&
           ((now - s_timeout_tick) >= APP_UI_IDLE_SUBPAGE_TIMEOUT_MS))
  {
    s_page = APP_UI_PAGE_IDLE;     /* 空闲体系子页面超时回到空闲动画。 */
    s_mascot_frame = 0U;           /* 空闲动画从第 0 帧重新开始。 */
    s_last_mascot_tick = now;      /* 重置空闲动画换帧计时。 */
    s_dirty |= APP_UI_DIRTY_FULL;  /* 整页重绘。 */
    APP_LOG_INFO("[UI] idle-sub timeout 10s, page=%u\r\n", (unsigned int)s_page);
  }
  /* 充电体系子页面10秒无有效操作自动返回充电主页；屏蔽按键不刷新计时。 */
  else if (((s_page == APP_UI_PAGE_POWER) || (s_page == APP_UI_PAGE_DETAIL)) &&
           ((now - s_timeout_tick) >= APP_UI_CHARGE_SUBPAGE_TIMEOUT_MS))
  {
    s_page = APP_UI_PAGE_CHARGE;   /* 充电体系子页面超时回到充电主页。 */
    s_last_mascot_tick = now;      /* 重置吉祥物计时。 */
    s_last_activity_tick = now;    /* 重置活动条计时。 */
    s_dirty |= APP_UI_DIRTY_FULL;  /* 整页重绘。 */
    APP_LOG_INFO("[UI] charge-sub timeout 10s, page=%u\r\n", (unsigned int)s_page);
  }

  /* 吉祥物在空闲主页和充电主页推进；总功率页和详情页不播放动画。 */
  if (((s_page == APP_UI_PAGE_IDLE) || (s_page == APP_UI_PAGE_CHARGE)) &&
      ((now - s_last_mascot_tick) >= APP_UI_MASCOT_PERIOD_MS))
  {
    s_last_mascot_tick = now; /* 记录本次换帧时刻。 */
    s_mascot_frame = (uint8_t)((s_mascot_frame + 1U) % UI_ASSET_MASCOT_FRAME_COUNT); /* 帧号循环递增。 */
    s_dirty |= APP_UI_DIRTY_MASCOT; /* 仅记录局部刷新请求，本轮稍后才会入队。 */
  }

  /* 活动条只在充电主页运行，进入总功率页或详情页后不再推进。 */
  if ((s_page == APP_UI_PAGE_CHARGE) &&
      ((now - s_last_activity_tick) >= APP_UI_ACTIVITY_PERIOD_MS))
  {
    s_last_activity_tick = now; /* 记录本次活动相位推进时刻。 */
    s_activity_phase = (uint16_t)(s_activity_phase + APP_UI_ACTIVITY_STEP); /* 相位自然按 16 位回绕。 */
    s_dirty |= APP_UI_DIRTY_ACTIVITY; /* 请求提交最新相位，尚不代表已经绘制。 */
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

    /* 充电主页只重绘总功率、吉祥物和活动条三个动态区域。 */
    case APP_UI_PAGE_CHARGE:
      /* 数据变化时只覆盖总功率大字区域，静态标签保持不变。 */
      if (((s_dirty & APP_UI_DIRTY_DATA) != 0U) &&
          (AppUI_DrawTotalPower() != 0U))
      {
        /* 清 DATA 仅表示命令已入队，实际 SPI 绘制在下一轮进行。 */
        s_dirty &= (uint8_t)~APP_UI_DIRTY_DATA;
      }
      /* 吉祥物帧变化且命令入队成功后，清除对应的 MASCOT 脏标志。 */
      if (((s_dirty & APP_UI_DIRTY_MASCOT) != 0U) &&
          (AppUI_DrawMascot() != 0U))
      {
        s_dirty &= (uint8_t)~APP_UI_DIRTY_MASCOT;
      }
      /* 活动条相位变化且命令入队成功后，清除 ACTIVITY 脏标志。 */
      if (((s_dirty & APP_UI_DIRTY_ACTIVITY) != 0U) &&
          (AppUI_DrawActivity() != 0U))
      {
        s_dirty &= (uint8_t)~APP_UI_DIRTY_ACTIVITY;
      }
      break;

    /* 总功率页数据变化时重绘总功率和三路明细，静态标题保持不变。 */
    case APP_UI_PAGE_POWER:
      if (((s_dirty & APP_UI_DIRTY_DATA) != 0U) &&
          (AppUI_DrawChargeData() != 0U))
      {
        s_dirty &= (uint8_t)~APP_UI_DIRTY_DATA;
      }
      /* 总功率页不播放动画，丢弃对应脏位。 */
      s_dirty &= (uint8_t)~(APP_UI_DIRTY_MASCOT | APP_UI_DIRTY_ACTIVITY);
      break;

    /* 充电口详情页只重绘数值、协议和状态区域。 */
    case APP_UI_PAGE_DETAIL:
      if (((s_dirty & APP_UI_DIRTY_DATA) != 0U) &&
          (AppUI_DrawChargeDetail() != 0U))
      {
        s_dirty &= (uint8_t)~APP_UI_DIRTY_DATA;
      }
      /* 详情页不播放动画，丢弃对应脏位。 */
      s_dirty &= (uint8_t)~(APP_UI_DIRTY_MASCOT | APP_UI_DIRTY_ACTIVITY);
      break;

    /* 齿轮页静态文字不刷新；模式页单击只局部移动橙色框，不整屏全刷。 */
    case APP_UI_PAGE_GEAR:
      break;

    case APP_UI_PAGE_MODE:
      if (((s_dirty & APP_UI_DIRTY_MODE_SEL) != 0U) &&
          (AppUI_DrawSettingsCursor() != 0U))
      {
        /* 仅清除已入队的局部选中框脏标志；实际像素在下一轮 UI_DrawProcess() 发送。 */
        s_dirty &= (uint8_t)~APP_UI_DIRTY_MODE_SEL;
      }
      /* 模式页不播放吉祥物和活动条，丢弃对应脏位。 */
      s_dirty &= (uint8_t)~(APP_UI_DIRTY_MASCOT | APP_UI_DIRTY_ACTIVITY);
      break;

    /* 过温页只刷新温度数值和等级文字，温度计图标和标题保持不动。 */
    case APP_UI_PAGE_OVERTEMP:
      if (((s_dirty & APP_UI_DIRTY_DATA) != 0U) &&
          (AppUI_DrawOverTempValue() != 0U))
      {
        s_dirty &= (uint8_t)~APP_UI_DIRTY_DATA; /* 命令入队成功后才清除数据脏标志。 */
      }
      /* 过温页不播放吉祥物和活动条，丢弃对应脏位。 */
      s_dirty &= (uint8_t)~(APP_UI_DIRTY_MASCOT | APP_UI_DIRTY_ACTIVITY);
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
