# ADC 双通道采样与混合口数据拆分实施计划

## 一、任务摘要

在现有 PY32F032 工程中实现 A 口电流采样驱动及混合充电芯片的数据拆分接口：

- 按用户最终确认的原理图连接关系编写：**PA9=CSPX、PA10=CSNX**。
- CSPX 与 CSNX 之间的采样电阻为 **RS2=15mΩ**。
- 使用主控 ADC 分别采集 CSPX、CSNX 的单端电压，通过软件求差得到采样电阻压差，再计算 A 口电流。
- A 口输出电压不由这两个 ADC 通道直接测得，而由调用者传入；通常使用混合 HY5334 通过 I²C 读取的 `voltage_mv`。
- 对同时连接 C 口和 A 口的 HY5334，使用其总线数据减去 A 口数据，得到 C 口电流和功率。
- 本次只交付驱动和拆分接口，**不修改主循环、LCD UI 和现有 HY5334 读取逻辑**。

## 二、当前工程状态

1. [adc.c](file:///d:/PUYA_MCU_Project/Project_Charge_PY32F032/MDK-ARM/BSP/adc.c) 和 [adc.h](file:///d:/PUYA_MCU_Project/Project_Charge_PY32F032/MDK-ARM/BSP/adc.h) 已存在但为空，且已经加入 Keil 工程，无需新增文件或重复修改工程配置。
2. [py32f032_hal_conf.h](file:///d:/PUYA_MCU_Project/Project_Charge_PY32F032/MDK-ARM/Inc/py32f032_hal_conf.h) 中尚未启用 `HAL_ADC_MODULE_ENABLED`。
3. 工程已经包含 ADC HAL 驱动，支持 12 位转换、规则组扫描、轮询读取和 ADC 校准。
4. [hy5534.h](file:///d:/PUYA_MCU_Project/Project_Charge_PY32F032/MDK-ARM/BSP/hy5534.h) 中的 `HY5334_Data` 已提供 `voltage_mv`、`current_ma`、`power_mw` 等字段，单位分别为 mV、mA、mW，可直接作为拆分接口的数据载体。
5. 当前 `main.c` 将每颗 HY5334 数据直接交给 UI；本次不改变这条运行链路，新接口由后续调用者接入。

## 三、具体修改

### 1. 启用 ADC HAL 模块

修改 `Inc/py32f032_hal_conf.h`：

- 启用 `HAL_ADC_MODULE_ENABLED`，确保 ADC HAL 声明和实现有效参与编译。
- 不修改其他 HAL 模块开关和系统时钟配置。

### 2. 在 `BSP/adc.h` 定义公共类型和接口

定义带详细中文注释的状态枚举：

```c
typedef enum
{
  BSP_ADC_STATUS_OK = 0,
  BSP_ADC_STATUS_INVALID_PARAM,
  BSP_ADC_STATUS_NOT_INITIALIZED,
  BSP_ADC_STATUS_BUSY,
  BSP_ADC_STATUS_TIMEOUT,
  BSP_ADC_STATUS_ERROR,
  BSP_ADC_STATUS_INVALID_DATA
} BSP_ADC_Status;
```

定义采样结果结构体：

```c
typedef struct
{
  uint16_t cspx_avg;    /* 16 次 CSPX 原始码平均值 */
  uint16_t csnx_avg;    /* 16 次 CSNX 原始码平均值 */
  uint32_t shunt_uv;    /* CSPX-CSNX 差分电压，单位 uV */
  uint32_t current_ma;  /* 按 15mΩ 计算的 A 口电流，单位 mA */
} BSP_ADC_Sample;
```

公开以下接口：

```c
BSP_ADC_Status BSP_ADC_Init(void);
BSP_ADC_Status BSP_ADC_ReadA(BSP_ADC_Sample *sample);
BSP_ADC_Status BSP_ADC_SplitMixedPort(const HY5334_Data *bus_data,
                                      uint32_t a_current_ma,
                                      uint32_t a_voltage_mv,
                                      HY5334_Data *a_data,
                                      HY5334_Data *c_data);
```

接口职责：

- `BSP_ADC_Init()`：配置 GPIO、ADC、两个规则通道并完成校准。
- `BSP_ADC_ReadA()`：完成成对采样、平均、差分电压和 A 口电流换算；不虚构 A 口输出电压。
- `BSP_ADC_SplitMixedPort()`：计算 A 口功率，并从混合 HY5334 总线数据中拆出 C 口数据。

所有宏、枚举值、结构体字段、函数参数、返回值和关键算法均添加中文注释。

### 3. 在 `BSP/adc.c` 实现 ADC 初始化

使用文件内静态 `ADC_HandleTypeDef` 和初始化标志，不使用动态内存。

GPIO 和时钟直接在 `BSP_ADC_Init()` 内配置，不修改 `py32f032_hal_msp.c`：

- 使能 GPIOA 和 ADC 外设时钟。
- PA9 配置为模拟输入，对应 `ADC_CHANNEL_9`，采集 CSPX。
- PA10 配置为模拟输入，对应 `ADC_CHANNEL_10`，采集 CSNX。
- 两个引脚均不使用上下拉，避免影响小信号采样。

ADC 参数确定为：

- PCLK 同步时钟 4 分频。
- 12 位分辨率、数据右对齐。
- 开启扫描，规则序列包含 2 个通道。
- Rank1=CSPX/ADC_CHANNEL_9，Rank2=CSNX/ADC_CHANNEL_10。
- 每个通道采样时间使用 247.5 ADC 周期，降低源阻抗和微小差分信号对采样稳定性的影响。
- 软件触发、单次转换、非连续模式，不使用 DMA 和中断。
- 每个通道转换结束均产生 EOC，便于轮询依次读取两个 Rank。

初始化后，在 ADC 禁止且首次转换前调用 16 次校准接口，并检查 OFFSUC、CAPSUC 成功标志。初始化或校准失败时清除初始化标志并返回对应错误；重复初始化时直接返回成功。

### 4. 实现 16 次成对采样与电流换算

`BSP_ADC_ReadA()` 的执行流程：

1. 检查输出指针和初始化状态，并先将输出结构清零。
2. 连续执行 16 轮采样；每轮启动一次规则序列，依次轮询读取 CSPX 和 CSNX，然后停止 ADC。
3. 分别累加两个通道的原始码；每轮发生 HAL Busy、Timeout 或 Error 时停止本次采样并返回映射后的状态。
4. 使用四舍五入计算两个通道平均码，供调试和调用者检查。
5. 先对 16 次原始码总和求差，再统一换算，减少逐次整数除法造成的精度损失。
6. 若 `CSPX总和 <= CSNX总和`，认为没有正向电流，将差分电压和电流钳位为 0，避免无符号下溢。

固定参数：

- ADC 满量程码：4095。
- 参考电压：3.0V，即 3,000,000uV（主控 VCCA 实际供电为 3.0V）。
- 采样次数：16。
- 采样电阻：15mΩ。

设 `D=max(CSPX原始码总和-CSNX原始码总和, 0)`，使用 `uint64_t` 中间运算和四舍五入：

```text
Vshunt(uV) = D × 3,000,000 / (4095 × 16)
I(mA)      = D × 3,000,000 / (4095 × 16 × 15)
```

电流直接由原始码差计算，避免先转换成微伏再除电阻造成二次舍入。实现中不使用浮点，最终结果仍保存为 `uint32_t`。

注释中明确：12 位 ADC 在 3.0V 参考下，单码约 0.733mV，对 15mΩ 电阻对应约 48.8mA；16 次平均只能降低随机噪声，不能消除 ADC 失调、参考电压偏差和采样电阻误差。

### 5. 实现 A 口功率及混合口 C/A 数据拆分

`BSP_ADC_SplitMixedPort()` 按以下规则实现：

- 检查 `bus_data`、`a_data`、`c_data` 非空，`a_data != c_data`，且 `bus_data->valid` 有效。
- 先使用局部临时结构保存结果，全部计算成功后一次性写回，允许 `bus_data` 与任一输出结构别名，失败时不留下半更新数据。
- A 口电压使用参数 `a_voltage_mv`，电流使用 `a_current_ma`：

```text
A功率(mW) = A电压(mV) × A电流(mA) / 1000
```

功率乘法使用 `uint64_t` 中间值；若结果超出 `uint32_t`，返回 `BSP_ADC_STATUS_INVALID_DATA`。

- C 口结果先完整复制混合 HY5334 总线快照，然后只覆盖电气数据：

```text
C电压(mV) = 总线电压(mV)
C电流(mA) = max(总线电流(mA) - A电流(mA), 0)
C功率(mW) = max(总线功率(mW) - A功率(mW), 0)
```

减法均先比较再计算，避免无符号下溢。按用户要求，C 口功率直接做差，不用 C 电压乘 C 电流重新计算。

数据来源说明写入函数注释：

- C 口保留的协议、PD 请求、状态和原始寄存器仍来自混合 HY5334 总线，不能视为 C 口独立测得。
- A 口结果只填写有效的电压、电流、功率及结果有效标志；协议、PD 请求和 HY5334 原始寄存器保持清零，不伪造来源。
- 本接口不根据电流大小推断 A 口插拔状态，也不修改现有 MP 判断逻辑。

典型调用顺序如下，仅作为接口注释，不主动接入 `main.c`：

```c
BSP_ADC_Sample sample;
HY5334_Data a_data;
HY5334_Data c_data;

if (BSP_ADC_ReadA(&sample) == BSP_ADC_STATUS_OK)
{
  (void)BSP_ADC_SplitMixedPort(&mixed_bus_data,
                               sample.current_ma,
                               mixed_bus_data.voltage_mv,
                               &a_data,
                               &c_data);
}
```

## 四、明确不修改的内容

- 不修改 `Src/main.c`，暂不自动初始化或周期调用 ADC。
- 不修改 `Src/app_ui.c`、`Inc/app_ui.h`，暂不扩展三物理端口 UI。
- 不修改 `BSP/hy5534.c/h` 的寄存器读取、MP 和协议逻辑。
- 不修改 `Project.uvprojx`，因为 ADC 源文件和 BSP 文件已经加入工程。
- 不增加 DMA、中断、动态内存、浮点运算或额外抽象层。

## 五、验证方案

1. 使用现有 Keil ARMCC 工程全量编译，确认 0 Errors，并检查是否出现新增 Warning。
2. 查看 map 文件，记录修改后的 Flash、RAM 占用，确认仍满足 64KB Flash、8KB RAM 限制。
3. 核对数值边界：两通道相等时结果为 0；CSPX 小于 CSNX 时不发生负电流或无符号下溢；平均 1 个 ADC 码对应约 806uV、54mA。
4. 核对拆分示例：总线为 9000mV、2000mA、18000mW，A 口为 9000mV、500mA，则 A 功率为 4500mW，C 口为 9000mV、1500mA、13500mW。
5. 核对 A 口电流或功率大于总线值时，C 口对应结果钳位为 0；空指针、无效总线和输出别名场景符合接口约定。
6. 编译通过后，实机验证需在调试环境临时调用接口：分别测试空载、仅 A 口负载、仅混合 C 口负载和 C/A 同时负载，并将 A 口电流与串联电流表对比。实机精度校准和主循环接入不属于本次修改范围。
