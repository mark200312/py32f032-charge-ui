#ifndef __BSP_HY5534_H
#define __BSP_HY5534_H

#ifdef __cplusplus
extern "C" {
#endif


/*
 * 两颗 HY5334 的设备选择编号。
 * 芯片 1 通过 IIC_BUS_1(PF1/PF0) 通信，芯片 2 通过 IIC_BUS_2(PB7/PB8) 通信；
 * 两颗器件的 7 位 I2C 地址都是 0x5A，使用不同总线区分。
 */
typedef enum
{
  HY5334_CHIP_1 = 0, /* 第一颗芯片，对应第一路 I2C 和原理图 MP1。 */
  HY5334_CHIP_2,     /* 第二颗芯片，对应第二路 I2C 和原理图 MP2。 */
  HY5334_CHIP_COUNT  /* 芯片总数，仅用于数组长度和遍历终止条件。 */
} HY5334_Chip;

/* MP 引脚变化事件位；可由主循环通过 HY5334_GetAndClearMPEvents() 读取。 */
#define HY5334_MP_EVENT_1 (1U << 0)
#define HY5334_MP_EVENT_2 (1U << 1)

/* 所有公开驱动函数统一使用的执行结果。 */
typedef enum
{
  HY5334_STATUS_OK = 0,       /* 成功；输出参数包含有效结果。 */
  HY5334_STATUS_NOT_ATTACHED, /* MP 为低，无插入事件且禁止 I2C；本次没有访问芯片寄存器。 */
  HY5334_STATUS_INVALID_PARAM,/* 传入空指针、无效芯片编号、模式或不支持的寄存器。 */
  HY5334_STATUS_NOT_INITIALIZED,/* 尚未成功调用 HY5334_Init()。 */
  HY5334_STATUS_IIC_NACK,     /* 从机未应答，常见原因是接线、上拉或芯片供电异常。 */
  HY5334_STATUS_IIC_TIMEOUT,  /* I2C 等待 SCL 拉高超时。 */
  HY5334_STATUS_IIC_ERROR,    /* I2C 层返回其他错误。 */
  HY5334_STATUS_RANGE         /* 数值超出芯片字段范围或不是手册支持的档位。 */
} HY5334_Status;

/* RegC3 协议状态寄存器的掩码；对应位为 1 表示检测到/进入该协议。 */
#define HY5334_PROTOCOL_UFCS       (1U << 2) /* UFCS 协议状态位。 */
#define HY5334_PROTOCOL_PD         (1U << 3) /* USB Power Delivery 协议状态位。 */
#define HY5334_PROTOCOL_FCP        (1U << 4) /* FCP/SCP/AFC 协议状态位。 */
#define HY5334_PROTOCOL_QC         (1U << 5) /* QC2.0/QC3.0/QC3+ 协议状态位。 */
#define HY5334_PROTOCOL_PE2        (1U << 6) /* PE2.0 协议状态位。 */
#define HY5334_PROTOCOL_PE1        (1U << 7) /* PE1.0 协议状态位。 */

/* 从 RegC6 原始值中提取 QC 类型编号；结果对应下方 HY5334_QCMode。 */
#define HY5334_QC_MODE(reg_value)  (((reg_value) >> 5) & 0x07U)
/* 从 RegC6 原始值中提取 FCP/SCP/AFC 类型编号；结果对应 HY5334_FCPMode。 */
#define HY5334_FCP_MODE(reg_value) (((reg_value) >> 2) & 0x07U)

/* HY5334_QC_MODE() 返回值的含义，依据手册 RegC6[7:5] 定义。 */
typedef enum
{
  HY5334_QC_2_0_5V = 0,      /* QC2.0，5V 档。 */
  HY5334_QC_2_0_9V,          /* QC2.0，9V 档。 */
  HY5334_QC_2_0_12V,         /* QC2.0，12V 档。 */
  HY5334_QC_2_0_20V,         /* QC2.0，20V 档。 */
  HY5334_QC_3_0,              /* QC3.0。 */
  HY5334_QC_3_PLUS,            /* QC3+。 */
  HY5334_QC_MODE_RESERVED_6,  /* 手册保留编码 6。 */
  HY5334_QC_MODE_RESERVED_7   /* 手册保留编码 7。 */
} HY5334_QCMode;

/* HY5334_FCP_MODE() 返回值的含义，依据手册 RegC6[4:2] 定义。 */
typedef enum
{
  HY5334_FCP_5V = 0,      /* FCP 5V。 */
  HY5334_FCP_9V,          /* FCP 9V。 */
  HY5334_FCP_12V,         /* FCP 12V。 */
  HY5334_SCP,             /* SCP。 */
  HY5334_AFC_9V,          /* AFC 9V。 */
  HY5334_AFC_5V,          /* AFC 5V。 */
  HY5334_AFC_12V,         /* AFC 12V。 */
  HY5334_FCP_MODE_RESERVED/* 手册保留编码。 */
} HY5334_FCPMode;

/* 配置 PD 5V PDO0 电流限制时，指定当前产品的端口组合方式。 */
typedef enum
{
  HY5334_OUTPUT_SINGLE_PORT = 0, /* 单口输出；使用 Reg37[3:1]，支持 1.5～5A 档位。 */
  HY5334_OUTPUT_MIXED_PORT,      /* 同一芯片的多口混合输出；使用 Reg37[5:4]，支持 1.5～3A 档位。 */
  HY5334_OUTPUT_MIXED_CHIP       /* 两颗芯片混合输出；使用 Reg37[7:6]，支持 1.5～3A 档位。 */
} HY5334_OutputMode;

/* 解码后的端口组合掩码；原始在位信息来自RegC1，不再直接截取Reg73低两位。 */
#define HY5334_DEVICE_PORT_MASK      0x03U
#define HY5334_DEVICE_PORT_C_MASK    0x01U /* 解码结果bit0：C口在线。 */
#define HY5334_DEVICE_PORT_A_MASK    0x02U /* 解码结果bit1：A口在线。 */

/* 判断解码后的端口状态是否包含 C 口或 A 口；输入通常取 HY5334_Data.port_attach。 */
#define HY5334_PORT_HAS_C(state)     (((state) & HY5334_DEVICE_PORT_C_MASK) != 0U)
#define HY5334_PORT_HAS_A(state)     (((state) & HY5334_DEVICE_PORT_A_MASK) != 0U)

/* 四种通用端口组合；具体芯片连接哪些物理端口由硬件设计决定。 */
typedef enum
{
  HY5334_PORT_NONE = 0,                 /* 00：当前没有端口报告设备在位。 */
  HY5334_PORT_C = HY5334_DEVICE_PORT_C_MASK, /* 01：仅 C 口设备在位。 */
  HY5334_PORT_A = HY5334_DEVICE_PORT_A_MASK, /* 10：仅 A 口设备在位。 */
  HY5334_PORT_A_AND_C = HY5334_DEVICE_PORT_MASK /* 11：A 口和 C 口设备同时在位。 */
} HY5334_PortAttach;

#define HY5334_REGISTER_COUNT      256U /* 8 位寄存器地址空间大小，地址范围 0x00～0xFF。 */
#define HY5334_REGISTER_BITMAP_SIZE (HY5334_REGISTER_COUNT / 8U) /* 每个位对应一个寄存器的有效标记字节数。 */

/*
 * 一颗芯片的寄存器快照。
 * 驱动只读取手册列出的可读寄存器；未列出的地址不访问，value 不能视为有效。
 * 使用 HY5334_IsRegisterValid() 检查某地址是否已成功读取，再读取 value[reg]。
 */
typedef struct
{
  uint8_t value[HY5334_REGISTER_COUNT]; /* 寄存器原始值；例如 0xC3 的值为 value[0xC3]。 */
  uint8_t valid[HY5334_REGISTER_BITMAP_SIZE]; /* 有效位图；第 reg 位为 1 表示 value[reg] 读取成功。 */
} HY5334_RegisterMap;

/* 统一的端口检测结果；MP为高时读取Reg73原始状态，并由RegC1解码A/C在线状态。 */
typedef struct
{
  uint8_t mp_attached;        /* MP电平：1=存在插入事件且允许I2C，0=禁止访问；不区分具体端口。 */
  uint8_t valid;              /* 1=Reg73和RegC1均读取成功，原始值及port_attach有效。 */
  uint8_t device_status_reg;  /* Reg73原始值，仅用于诊断，不再用其低两位判断在线端口。 */
  uint8_t port_status_reg;    /* RegC1原始值：包含dfp_lock、USBA和USBA1在线状态。 */
  uint8_t port_attach;        /* 由RegC1解码得到的HY5334_PortAttach组合。 */
} HY5334_PortState;

/* HY5334_ReadData() 解码后的实时采样结果；所有电压、电流和功率单位均为毫伏/毫安/毫瓦。 */
typedef struct
{
  uint8_t attached;                 /* MP 硬件事件电平：1=存在插入事件且允许 I2C，0=禁止访问；不区分 A/C 口。 */
  uint8_t valid;                    /* 完整快照有效标志：1=所有所需寄存器读取成功，0=不可使用测量结果。 */
  uint8_t device_status_reg;        /* Reg73原始值，用于诊断；端口在线状态以RegC1解码为准。 */
  uint8_t port_attach;              /* 由RegC1的dfp_lock、USBA/USBA1字段解码出的端口组合。 */
  uint8_t port_status_reg;          /* RegC1 原始值；包括 C1/A1 端口 PD/ATTACH/轻载等状态位。 */
  uint8_t protocol_status_reg;      /* RegC3 原始值；用 HY5334_PROTOCOL_* 掩码判断协议状态。 */
  uint8_t protocol_detail_reg;      /* RegC6 原始值；用 HY5334_QC_MODE()/HY5334_FCP_MODE() 解码类型。 */
  uint16_t adc_current_raw;         /* RegB0 与 RegB2[1] 组合的 9 位电流 ADC 原始码。 */
  uint16_t adc_voltage_raw;         /* RegB1 与 RegB2[0] 组合的 9 位电压 ADC 原始码。 */
  uint8_t current_offset_raw;       /* Reg5D 原始零点偏移；计算实际电流时从 ADC 码中扣除。 */
  uint32_t voltage_mv;              /* 实测输出电压，mV；每个电压 ADC 码对应 50mV。 */
  uint32_t current_ma;              /* 零点校准后的实测输出电流，mA；每个电流 ADC 码对应 20mA。 */
  uint32_t power_mw;                /* 估算输出功率，mW；使用 voltage_mv * current_ma / 1000 计算。 */
  uint32_t requested_voltage_mv;    /* PD 请求电压，mV；由 RegC7/C8 组合，每码 20mV。 */
  uint32_t requested_current_ma;    /* PD 请求电流，mA；由 RegC9/CA 组合，每码 10mA。 */
  uint8_t requested_position;       /* RegCB 原始请求 PDO 位置；手册定义 PDO1～PDO7。 */
} HY5334_Data;

/*
 * @brief 初始化 HY5334 驱动和两路 I2C。
 * @details 配置 GPIOA 的 MP1/MP2(PA2/PA3) 为输入，并依次初始化 IIC_BUS_1、
 *          IIC_BUS_2，同时启用两路 MP 引脚的双边沿外部中断。
 *          必须在 HAL_Init() 和系统时钟配置之后调用一次。
 * @return HY5334_STATUS_OK 表示初始化完成；否则返回对应的 I2C 错误状态。
 */
HY5334_Status HY5334_Init(void);

/*
 * @brief 取出并清除当前待处理的 MP1/MP2 引脚变化事件。
 * @return HY5334_MP_EVENT_1 和/或 HY5334_MP_EVENT_2；无待处理事件时返回 0。
 * @note 可在主循环中调用；不要在中断服务函数中调用。
 */
uint8_t HY5334_GetAndClearMPEvents(void);

/*
 * @brief 统一检测任意已配置芯片的端口在位状态。
 * @param chip 芯片编号；底层根据编号自动选择对应 I2C 总线和 MP 引脚。
 * @param state 输出检测状态，不能为 NULL；函数进入时先清零。
 * @return HY5334_STATUS_OK 表示 Reg73 和 RegC1 读取、端口解码成功；
 *         HY5334_STATUS_NOT_ATTACHED 表示 MP 为低，本次未访问 I2C；
 *         其他返回值表示参数、初始化或 I2C 错误。
 * @note 执行顺序：检查编号和初始化 -> 检查MP -> 读取Reg73 -> 读取并解码RegC1。
 * @note MP 高只能说明存在插入事件，不能区分端口；A/C/双口状态统一从 state->port_attach 获取。
 * @note 上层无需针对芯片 1、芯片 2 编写不同判断分支，新增芯片时只需扩展底层总线和 MP 映射。
 */
HY5334_Status HY5334_ReadPortState(HY5334_Chip chip, HY5334_PortState *state);

/*
 * @brief 读取一颗芯片的测量、协议和 PD 请求数据。
 * @param chip 要读取的芯片编号 HY5334_CHIP_1 或 HY5334_CHIP_2。
 * @param data 输出结构体指针；成功时填入电压、电流、功率、协议状态等字段。
 *             函数进入时会清空结构体；只有返回 OK 且 data->valid 为 1 时结果有效。
 * @return HY5334_STATUS_OK 表示采样完成；其他返回值表示未初始化、未接入或 I2C 失败。
 * @note 该函数读取多组寄存器，不是原子快照；建议在主循环周期调用，不要放在中断中。
 */
HY5334_Status HY5334_ReadData(HY5334_Chip chip, HY5334_Data *data);

/*
 * @brief 将 RegC3 协议状态和 RegC6 协议细节解码为只读协议名称。
 * @param data 已完成读取的 HY5334 数据快照；函数只读，不访问硬件。
 * @return 指向静态只读字符串的指针，例如 "PD"、"QC3.0"、"FCP"；
 *         未检测到已定义协议时返回 "NONE"；data 为 NULL 时同样返回 "NONE"。
 * @note 该函数不占用静态 RAM，返回值可直接保存或打印，不参与充电业务判断。
 */
const char *HY5334_ProtocolText(const HY5334_Data *data);

/*
 * @brief 仅解码 A 口可用的 DPDM 类协议（QC、FCP/SCP/AFC、PE）。
 * @param data 已完成读取的 HY5334 数据快照；函数只读，不访问硬件。
 * @return 指向静态只读字符串的指针，例如 "QC3.0"、"FCP"、"SCP"；
 *         未检测到 DPDM 协议时返回 "NONE"；data 为 NULL 时同样返回 "NONE"。
 * @note 忽略 RegC3 的 pd_lock/ufcs_lock：A、C 同插时这两位可能来自 C 口协商，
 *       直接使用 HY5334_ProtocolText() 会把 A 口误报为 PD/UFCS。
 * @note 优先级为 QC → FCP/SCP/AFC → PE，与完整解码函数保持相对顺序一致。
 */
const char *HY5334_DPDMProtocolText(const HY5334_Data *data);

/*
 * @brief 读取指定地址的单个原始寄存器。
 * @param chip 要访问的芯片编号。
 * @param reg 8 位寄存器地址；调用者应确认该地址可读且读取不会触发特殊副作用。
 * @param value 输出寄存器原始值的指针，不能为 NULL。
 * @return HY5334_STATUS_OK 表示读取成功；未接入、未初始化和总线错误会返回对应状态。
 */
HY5334_Status HY5334_ReadRegister(HY5334_Chip chip, uint8_t reg,
                                  uint8_t *value);

/*
 * @brief 批量读取 HY5334 寄存器手册列出的全部可读寄存器。
 * @param chip 要访问的芯片编号。
 * @param map 输出寄存器值和有效位图的结构体指针，不能为 NULL。
 * @return 全部寄存器读取成功返回 HY5334_STATUS_OK；遇到错误立即停止并返回错误码。
 * @note map 在开始时清零；若中途失败，已完成的寄存器仍保留且可通过
 *       HY5334_IsRegisterValid() 检查，失败及未访问的寄存器有效位为 0。
 * @note 不会遍历 0x00～0xFF 全部地址，只访问手册明确列出的可读地址区间。
 */
HY5334_Status HY5334_ReadAllRegisters(HY5334_Chip chip,
                                      HY5334_RegisterMap *map);

/*
 * @brief 检查寄存器快照中的某个地址是否读取成功。
 * @param map HY5334_ReadAllRegisters() 填写的寄存器快照。
 * @param reg 要检查的 8 位寄存器地址。
 * @return 1=该寄存器有效，可读取 map->value[reg]；0=快照为空或该寄存器未成功读取。
 */
uint8_t HY5334_IsRegisterValid(const HY5334_RegisterMap *map, uint8_t reg);

/*
 * @brief 写入手册明确允许配置的寄存器。
 * @param chip 要访问的芯片编号。
 * @param reg 仅允许 0x37、PDO 配置区 0x3A～0x47 或 PDO 类型寄存器 0x72；其他地址将被拒绝。
 * @param value 要写入的 8 位原始值；字段含义和合法值由芯片手册定义。
 * @return HY5334_STATUS_OK 表示从机应答写入；否则返回参数、接入或 I2C 错误。
 * @warning 本函数不会自动保留寄存器中其他位；修改单个位域前应先读原值并掩码合并。
 * @warning PDO 配置需遵守手册规定的 MP 拉高后 150ms 时间窗。
 */
HY5334_Status HY5334_WriteRegister(HY5334_Chip chip, uint8_t reg,
                                   uint8_t value);

/*
 * @brief 旧版配置寄存器写接口，供已有业务代码兼容使用。
 * @param chip 芯片编号；reg 仅允许 0x37、0x3A～0x47 或 0x72；value 为待写原始值。
 * @return 与 HY5334_WriteRegister() 相同。
 * @note 新代码建议直接使用 HY5334_WriteRegister()，并优先使用下面的限功率接口。
 */
HY5334_Status HY5334_WriteConfigRegister(HY5334_Chip chip, uint8_t reg,
                                         uint8_t value);

/*
 * @brief 请求芯片重新广播当前 PDO 能力（RegA0 bit6 pdo_resend）。
 * @param chip 要操作的芯片编号。
 * @return HY5334_STATUS_OK 表示重发位已写入；未接入/未初始化/I2C 错误返回对应状态。
 * @note  bit6 只重发 Source_Capabilities，不拉低 VBUS，不会断充；发送完成后自动清零。
 * @note  仅应在 PDO/APDO 寄存器全部写完后调用，确保手机读到的是完整的新能力。
 * @note  无设备接入时返回 NOT_ATTACHED，调用者应将其视为"无需重发"而非故障。
 */
HY5334_Status HY5334_RequestPdoResend(HY5334_Chip chip);

/*
 * @brief 关闭 PDO2～PDO7 的 PPS 类型，并清除 PDO6/PDO7 的广播电流。
 * @param chip 要配置的芯片编号。
 * @return 全部配置写入成功返回 HY5334_STATUS_OK，否则返回首个错误。
 * @note 固定 PDO2～PDO5 应在调用本函数后按 10mA/LSB 配置；PDO6/PDO7 的
 *       10 位电流均被清零，Reg47 和 Reg72 的其他位保持不变。
 * @note 只影响后续能力广播，不主动重新协商当前 PD 合约。
 * @warning 必须在 MP 拉高后的 150ms 内完成调用，禁止在中断中执行。
 */
HY5334_Status HY5334_DisablePps(HY5334_Chip chip);

/*
 * @brief 配置 PDO6/PDO7 两个 PPS APDO，两路共用 3.3V 电压下限。
 * @param chip 要配置的芯片编号。
 * @param pdo6_max_mv PDO6 的 PPS 电压上限，mV；范围 3300～21000，按 100mV 向下取整。
 * @param pdo6_current_ma PDO6 的 PPS 电流上限，mA；0=禁用该 APDO，否则 500～5000。
 * @param pdo7_max_mv PDO7 的 PPS 电压上限，mV；范围 3300～21000，按 100mV 向下取整。
 * @param pdo7_current_ma PDO7 的 PPS 电流上限，mA；0=禁用该 APDO，否则 500～5000。
 * @return HY5334_STATUS_OK 表示全部写入成功；参数、接入或 I2C 错误返回对应状态。
 * @note 电流按 50mA 向下取整，保证任何 PPS 请求电压都不超过上层给出的功率预算。
 * @note 两路同时启用时要求 pdo6_max_mv <= pdo7_max_mv，PPS APDO 需按最大电压升序广播。
 * @note 只修改 PDO6/PDO7 相关寄存器，不改固定 PDO2～PDO5，也不主动重新协商当前合约。
 * @warning 必须在 MP 拉高后的 150ms 内调用，禁止在中断中执行。
 * @warning Reg72[5:0] 的逐位对应关系手册未明确，当前按 PDO2→bit0 … PDO7→bit5 实现，
 *          首次上板必须用 PD 分析仪确认实际广播的 PPS 位置。
 */
HY5334_Status HY5334_ConfigPps(HY5334_Chip chip,
                               uint16_t pdo6_max_mv, uint16_t pdo6_current_ma,
                               uint16_t pdo7_max_mv, uint16_t pdo7_current_ma);

/*
 * @brief 配置 PD PDO2～PDO5 的电压上限和功率上限。
 * @param chip 要配置的芯片编号。
 * @param pdo PDO 编号，只支持 2、3、4、5。
 * @param max_voltage_mv 目标 PDO 电压上限，mV；按 100mV 向下取整，寄存器最大 25.5V。
 * @param max_power_mw 目标输出功率上限，mW；驱动以 P/V 算出电流并向下取整。
 * @param current_step_ma 电流配置步进，仅支持 10mA 或 50mA，须与当前 PDO/协议类型对应。
 * @param written_current_ma 可选出参；非 NULL 时返回实际写入的电流（已按步进取整，单位 mA）。
 *        这是"充电器广播的 PDO 电流上限"，仅在返回 OK 时有效，便于上层缓存对照手机请求。
 * @return HY5334_STATUS_OK 表示配置写入完成；字段越界返回 RANGE，其他错误见状态枚举。
 * @note 为避免更新配置时短暂保留旧电流，函数会先把该 PDO 电流写 0，再更新电流高位、
 *       电压和电流低位。若 I2C 中途失败，PDO 可能处于部分更新状态，业务应检查返回值。
 * @warning 必须在对应 MP 信号拉高后的 150ms 内完成 PDO 修改，请在检测到插入后立即调用。
 * @warning 该函数写入的是 PDO 广播参数上限，不会主动改变当前已经协商完成的输出电压/电流。
 */
HY5334_Status HY5334_SetPdoPowerLimit(HY5334_Chip chip, uint8_t pdo,
                                      uint32_t max_voltage_mv,
                                      uint32_t max_power_mw,
                                      uint16_t current_step_ma,
                                      uint32_t *written_current_ma);

/*
 * @brief 设置 PD 5V PDO0 的离散电流上限。
 * @param chip 要配置的芯片编号。
 * @param mode 端口组合模式：单口、同芯片混合端口或两芯片混合输出。
 * @param max_current_ma 目标电流，只能使用手册档位：
 *        单口为 1500/2000/2400/3000/3500/4000/4500/5000mA；
 *        混合端口和混合芯片为 1500/2000/2400/3000mA。
 * @return HY5334_STATUS_OK 表示寄存器更新成功；不支持的档位返回 RANGE。
 * @note 函数先读取 Reg37，再只改 mode 对应的位域，保留其余位。配置的是 5V PDO0 的
 *       能力档，不代表实时测量电流，也不一定立即改变当前协商结果。
 * @warning 配置必须符合系统实际端口组合和总功率预算，避免同时启用多路后超过电源能力。
 */
HY5334_Status HY5334_Set5VCurrentLimit(HY5334_Chip chip,
                                       HY5334_OutputMode mode,
                                       uint16_t max_current_ma);

/*
 * @brief 按功率上限自动选择 PD 5V PDO0 可用电流档位。
 * @param chip 要配置的芯片编号。
 * @param mode 端口组合模式，决定可选择的最大档位。
 * @param max_power_mw 5V 输出功率上限，mW；驱动选择不超过此值的最大支持档。
 * @param written_current_ma 可选出参；非 NULL 时返回实际选中的离散电流档（单位 mA）。
 *        这是"充电器广播的 5V PDO 电流上限"，仅在返回 OK 时有效。
 * @return HY5334_STATUS_OK 表示选档并写入成功；若低于最小档位则返回 RANGE。
 * @note 单口档位最大 5A；混合端口/混合芯片档位最大 3A。实际选中的档位是离散值，
 *       例如上限 10W 时，5V 电流上限选择不超过 2A 的档位。
 */
HY5334_Status HY5334_Set5VPowerLimit(HY5334_Chip chip,
                                     HY5334_OutputMode mode,
                                     uint32_t max_power_mw,
                                     uint32_t *written_current_ma);

/*
 * @brief 配置 Reg31 中的 QC/DPDM 协议功率上限（power_qc 字段）。
 * @param chip 要配置的芯片编号。
 * @param max_power_mw 目标功率上限，mW；按 1.024W/LSB 四舍五入换算成 6 位码值。
 * @return HY5334_STATUS_OK 表示配置成功；其他值表示参数、初始化、接入或 I2C 错误。
 * @note 码值会被钳位到 1～63（约 1.024W～64.512W），0 不用于业务配置。
 *       例：22500mW → 22 码 ≈ 22.528W。
 * @note 手册明确该字段作用于 QC 协议；FCP/SCP/AFC 是否同样生效需上板实测。
 * @warning 只改变后续协议广播的功率上限，不主动重新协商已完成的快充合约。
 */
HY5334_Status HY5334_SetQcPowerLimit(HY5334_Chip chip, uint32_t max_power_mw);

#ifdef __cplusplus
}
#endif

#endif