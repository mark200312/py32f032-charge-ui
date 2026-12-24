# PDO 电流计算完整链路说明

> 适用固件：Project_Charge_PY32F032（Puya PY32F032 裸机，Keil MDK）
> 涉及芯片：HY5334 ×2（芯片1=USB-C1；芯片2=USB-C2 走 PDO + USB-A1 走 Reg31）
> 关联文件：`Src/power_allocator.c`、`BSP/hy5534.c`、`Inc/power_allocator.h`、`BSP/hy5534.h`

---

## 1. 核心概念：软件到底控制了什么

在搞懂计算之前，先纠正一个最容易误解的点：

**软件写入寄存器的，不是"输出电流"，而是"这个 PDO 最多能给多少电流"的能力宣告。**

PD（USB Power Delivery）协议的协商流程是三方配合：

| 角色 | 做什么 | 对应本项目 |
|------|--------|-----------|
| 充电器（Source） | 广播 Source Capabilities：每档电压 + **最大电流上限** | 你的软件写 HY5334 寄存器 |
| 手机（Sink） | 收到广播后发 RDO 请求：选哪一档、要多少电流 | 手机自行决定，软件无权干预 |
| HY5334 硬件 | 在 PDO 上限内执行输出 | 硬件协议栈 |

所以实际输出电流满足：

```
实际输出 = min(手机请求的电流, PDO 宣告的电流上限, 负载实际需要的电流)
```

举例：你写了 20V/3.25A（65W），但手机只请求 20V/2A，实际就输出 20V/2A；手机若请求 20V/4A，会被你的上限钳在 3.25A。

> **结论：切换充电模式 = 改变每个 PDO 的"电流上限天花板"，电压档位不变，手机在天花板以下自由取电。**

---

## 2. 完整数据流总览

从用户选模式，到电流写进芯片，一共 5 步：

```
┌─────────────────────────────────────────────────────────────────────┐
│  ① 功率表（源头）   s_power_tables[模式][在位掩码] → 单位 mW         │
│        ↓                                                            │
│  ② 查表             PowerAllocator_Calculate() → C1/C2/A1 三路功率   │
│        ↓                                                            │
│  ③ 下发到芯片       C 口：WriteChip() 传功率；A1：Reg31 传功率     │
│        ↓                                                            │
│  ④ 5V 档选电流      HY5334_Set5VPowerLimit() → 离散档位选档          │
│        ↓                                                            │
│  ⑤ 高压档算电流     HY5334_SetPdoPowerLimit() → I=P/V，按10mA取整    │
│        ↓                                                            │
│     写入 HY5334 寄存器（C 口 PDO0/2/3/4/5；A1 写 Reg31[5:0]）        │
└─────────────────────────────────────────────────────────────────────┘
```

下面逐步详解。

---

## 3. 逐步详解

### 3.1 ① 功率表 —— 电流的源头

文件：[power_allocator.c L29-L75](file:///d:/PUYA_MCU_Project/Project_Charge_PY32F032/MDK-ARM/Src/power_allocator.c#L29-L75)

```c
static const PowerAllocator_Limits s_power_tables
  [POWER_ALLOCATOR_MODE_COUNT][POWER_ALLOCATOR_COMBINATION_COUNT] = { ... };
```

- **第一维**：充电模式（0=节能、1=均衡、2=全速）
- **第二维**：三口在位掩码（0~7，共 8 种组合）
- **单位**：全部是 **mW（毫瓦）**，例如 `65000U` = 65.000W
- **列顺序**：每个 `{c1, c2, a1}` 依次是 C1口、C2口、A1口 的功率上限

掩码 → 组合的对应关系：

| 掩码 | 二进制 | 组合 | 掩码 | 二进制 | 组合 |
|------|--------|------|------|--------|------|
| 0 | 000 | 无端口 | 4 | 100 | A1 |
| 1 | 001 | C1 | 5 | 101 | C1+A1 |
| 2 | 010 | C2 | 6 | 110 | C2+A1 |
| 3 | 011 | C1+C2 | 7 | 111 | C1+C2+A1 |

三种模式的单 C 口上限：**节能 25W / 均衡 45W / 全速 65W**。多口时按 C1 优先策略拆分，且每个 C 口预算不低于 7.5W（5V PDO0 最低离散档 1.5A）。

> 这张表里存的是"功率"，不是"电流"。电流是下游用 `I = P / V` 算出来的。

---

### 3.2 ② 查表 —— 把模式+掩码映射成功率

文件：[power_allocator.c L91-L117](file:///d:/PUYA_MCU_Project/Project_Charge_PY32F032/MDK-ARM/Src/power_allocator.c#L91-L117)

`PowerAllocator_Calculate(mode, attached_mask, plan)` 做的事：

1. 模式越界 → 兜底用全速模式
2. 掩码只保留 C1/C2/A1 三个有效位
3. `limits = &s_power_tables[mode][attached_mask]` —— 直接定位到那一行
4. 把三路功率上限抄进 `plan`

输出结构 `PowerAllocator_Plan`：
- `c1_limit_mw` → 给芯片1（C1 口），写 PDO 电流上限
- `c2_limit_mw` → 给芯片2 的 C2 口，写 PDO 电流上限
- `a1_limit_mw` → 给芯片2 的 A1 口，写 Reg31 QC 功率上限（不并入 PDO）
- `total_limit_mw` → 仅日志显示，不参与计算

---

### 3.3 ③ 下发到芯片 —— 电压写死，只传功率

文件：[power_allocator.c L214-L256](file:///d:/PUYA_MCU_Project/Project_Charge_PY32F032/MDK-ARM/Src/power_allocator.c#L214-L256)

`PowerAllocator_WriteChip(chip, output_mode, power_mw)` 是功率到电流的转换入口：

```c
static const uint16_t pdo_voltages_mv[4]    = {9000U, 12000U, 15000U, 20000U};  // 电压写死
static const uint16_t pdo_current_cap_ma[4] = {3000U, 3000U, 3000U, 3250U};     // 各档电流硬上限
...
status = HY5334_DisablePps(chip);                      // 第1步：清出厂 PPS（第4步按预算重新配置）
status = HY5334_Set5VPowerLimit(chip, output_mode, power_mw, &written_ma);  // 第2步：5V 档
// 写成功后缓存该档"广播能力 CAP"：电压 5000mV、电流 = written_ma（驱动实际选中的离散档）
for (i = 0; i < 4; i++)
{
    rail_power_mw = pdo_voltages_mv[i] * pdo_current_cap_ma[i] / 1000;  // 本档上限功率
    if (rail_power_mw > power_mw) rail_power_mw = power_mw;             // 取两者较小值
    HY5334_SetPdoPowerLimit(chip, i+2, pdo_voltages_mv[i], rail_power_mw, 10, &written_ma);
    // 写成功后缓存该档 CAP（电压固定、电流 = 驱动实际写入的取整值），供日志对照手机 REQ
}
// 第4步：按本 C 口预算配置两套 PPS APDO（见 3.7），与固定 PDO 共用同一份预算
status = PowerAllocator_ConfigPps(chip, power_mw);
```

关键点：
- **`pdo_voltages_mv[]` 是写死的常量**，三种模式完全相同 → 电压不变
- **`pdo_current_cap_ma[]` 是各档电流硬上限**：9V/12V/15V 为 3A，20V 为 3.25A
- 实际下发功率 = `min(功率预算, 电压 × 该档电流上限)` → 既随模式变化，又不会超出该档物理上限
- **为什么必须封顶**：若把整机 65W 直接套到 9V 档，会算出 `65000/9000 = 7.22A`，超过 PD 固定 PDO 的 5A 上限，属协议非法值，手机可能拒绝或异常请求
- 每颗芯片发 5 个固定 PDO：PDO0(5V) + PDO2(9V) + PDO3(12V) + PDO4(15V) + PDO5(20V)
- PDO6/PDO7 由 `DisablePps` 清零后，再由 `ConfigPps` 写回两套预算受限的 PPS APDO（见 3.7）

---

### 3.4 ④ 5V 档电流 —— 离散档位选档

文件：[hy5534.c L643-L694](file:///d:/PUYA_MCU_Project/Project_Charge_PY32F032/MDK-ARM/BSP/hy5534.c#L643-L694)

5V PDO0 **不支持连续电流**，只能从芯片预定义的离散档位里挑：

```c
static const uint16_t current_levels_ma[] = {
    1500U, 2000U, 2400U, 3000U, 3500U, 4000U, 4500U, 5000U
};  // 1.5A / 2A / 2.4A / 3A / 3.5A / 4A / 4.5A / 5A
```

计算分两步：

**第1步：由功率反算最大允许电流**

```c
max_current_ma = ((uint64_t)max_power_mw * 1000ULL) / 5000ULL;
```

公式：`I(mA) = P(mW) × 1000 / V(mV)`，5V 档 V=5000mV。

- 用 `uint64_t` 中间量，防止 `max_power_mw × 1000` 在 32 位下溢出（65000×1000=6.5×10⁷，32 位尚可，但留余量）。
- 例：P=65000mW → I = 65000×1000/5000 = **13000mA**

**第2步：选不超过该电流的最大离散档**

```c
level_count = (mode == SINGLE_PORT) ? 8U : 4U;   // 单口8档，混合口4档
for (i = 0; i < level_count; i++)
    if (current_levels_ma[i] <= max_current_ma)
        selected_current_ma = current_levels_ma[i];  // 覆盖式更新，留下最大可用档
```

- 单口模式：8 档全可用（最高 5A）
- 混合端口/混合芯片：只允许前 4 档（最高 3A），防止总线共享时单路过流
- 例：算出 13000mA，单口 → 选中 5000mA（5A，最高档）；混合口 → 选中 3000mA（3A）

**边界**：若 `selected_current_ma == 0`，说明功率太小连 1.5A 都达不到（P < 7.5W），返回 RANGE 错误。

最终把选中的档位交给 `HY5334_Set5VCurrentLimit()` 写入 **Reg37**。

---

### 3.5 ⑤ 高压档电流 —— 连续计算 + 步进取整

文件：[hy5534.c L711-L822](file:///d:/PUYA_MCU_Project/Project_Charge_PY32F032/MDK-ARM/BSP/hy5534.c#L711-L822)

PDO2~PDO5（9/12/15/20V）支持连续电流，按手册 **FPDO = 10mA/LSB**。

#### 3.5.1 电压计算（向下取整到 100mV）

```c
voltage_limit_mv = (max_voltage_mv / 100U) * 100U;   // 先整除100再乘回 → 向下取整
voltage_value    = (uint8_t)(voltage_limit_mv / 100U); // 换算成寄存器码
```

- 电压字段 8 位、100mV/bit，最大 255 → 25.5V
- 例：20000mV → 20000/100×100 = 20000mV，码值 = 200；无损失
- 若传入 20050mV → 取整为 20000mV（丢弃不足 100mV 的零头）

#### 3.5.2 电流计算（核心公式 I=P/V）

```c
requested_current_ma = ((uint64_t)max_power_mw * 1000ULL) / (uint64_t)voltage_limit_mv;
```

公式：`I(mA) = P(mW) × 1000 / V(mV)`

- 例：P=65000mW, V=20000mV → I = 65000×1000/20000 = **3250mA**（3.25A）
- 例：P=20000mW, V=20000mV → I = 20000×1000/20000 = **1000mA**（1.00A）

#### 3.5.3 步进取整（向下，绝不超预算）

```c
current_code = current_limit_ma / current_step_ma;   // step=10mA（FPDO）
```

整数除法 = **向下取整**，保证宣告电流绝不超过功率预算。

- 例：3250mA / 10 = **325**（码值），对应 3250mA 整，无损失
- 例：若算出 3256mA → 3256/10 = 325 → 实际宣告 3250mA（丢弃 6mA，不向上补）

范围检查：电流字段 10 位，最大 `0x3FF = 1023`，10mA 步长下对应最大 **10.23A**。

#### 3.5.4 10 位电流码拆分写寄存器

```c
current_reg      = 0x3B + (pdo - 2);   // 低8位寄存器
current_high_reg = 0x3A;               // 高2位寄存器（4个PDO共用）
high_shift       = (5 - pdo) * 2;      // 高2位在Reg3A中的位置
current_low      = current_code & 0xFF;        // bit7:0
current_high     = (current_code >> 8) & 0x03; // bit9:8
```

寄存器地址映射：

| PDO | 电压 | 电流低8位 | 电压寄存器 | 高2位(在Reg3A) |
|-----|------|-----------|-----------|----------------|
| PDO2 | 9V | Reg3B | Reg41 | bit[7:6] |
| PDO3 | 12V | Reg3C | Reg42 | bit[5:4] |
| PDO4 | 15V | Reg3D | Reg43 | bit[3:2] |
| PDO5 | 20V | Reg3E | Reg44 | bit[1:0] |

> Reg3A 的位分配以 HY5334 手册为准；若上板实测不符，需调整 `high_shift` 的计算。

#### 3.5.5 写寄存器顺序（防临时超限广播）

```
1. 写 current_reg = 0          ← 先把电流压到0
2. 读-改-写 Reg3A（高2位）     ← 不破坏其他PDO的高位
3. 写 voltage_reg = voltage    ← 更新电压
4. 写 current_reg = current_low ← 最后恢复目标电流
```

**为什么先清电流？** 如果先改电压再改电流，中间瞬间芯片会用"旧电流 + 新电压"广播，可能临时超出功率预算（比如旧电流5A配新电压20V=100W）。先清电流再恢复，避免这个瞬态。

---

### 3.6 ⑥ A1 口功率 —— Reg31 QC/DPDM

文件：[hy5534.c](file:///d:/PUYA_MCU_Project/Project_Charge_PY32F032/MDK-ARM/BSP/hy5534.c) `HY5334_SetQcPowerLimit()`

A1 是 USB-A 口，没有 CC 线，不做 PD 协商，因此不能靠 PDO 限流；它的功率上限写在 **Reg31[5:0] 的 power_qc 字段**：

```c
code = (max_power_mw + 512U) / 1024U;   // 1.024W/LSB，四舍五入
if (code < 1U)  code = 1U;              // 钳位到 1~63
if (code > 63U) code = 63U;
```

- 每 LSB = **1.024W**，6 位字段 0~63，对应 0~64.512W
- 例：22500mW → **22 码 ≈ 22.528W**（21 码只有 21.504W，取 22 更贴近 22.5W）
- 例：18000mW → **18 码 ≈ 18.432W**
- 写之前先读回 Reg31，仅替换 bit5:0，**保留 bit7:6**
- **仅 A1 在位时不写 PDO**：5V 预算为 0 会让 `Set5VPowerLimit()` 返回 RANGE，导致整组配置失败
- A1 拔出后**不主动恢复 Reg31**：A 口无设备时残留功率上限不影响任何输出
- 手册只明确该字段约束 QC 协议；FCP/SCP/AFC 是否同样受限需上板实测

> C2 与 A1 **各管各的**：C2 的 PDO 只按 C2 预算配置，A1 的 Reg31 只按 A1 预算配置，不把两路预算相加后写进 PDO。

### 3.7 ⑦ PPS —— 两套 APDO，共用端口预算

文件：[power_allocator.c](file:///d:/PUYA_MCU_Project/Project_Charge_PY32F032/MDK-ARM/Src/power_allocator.c) `PowerAllocator_ConfigPps()` → [hy5534.c](file:///d:/PUYA_MCU_Project/Project_Charge_PY32F032/MDK-ARM/BSP/hy5534.c) `HY5334_ConfigPps()`

PPS 与固定 PDO 的本质区别：**APDO 广播的是一个电压范围 + 一个固定电流上限**，而不是某个固定电压。因此要保证任意请求电压都不突破端口预算，电流必须按**该路最高电压**计算：

```c
I = (budget_mw * 1000U) / V_max_mv;   // mW→mA 补 1000 倍
I = (I / 50U) * 50U;                  // 50mA/LSB，向下取整，绝不超预算
if (I > 3000U) I = 3000U;             // 无 E-Marker，3A 保守封顶
if (I < 500U)  I = 0U;                // 低于 0.5A 直接禁用该路
```

本项目每 C 口广播**两套重叠的 APDO**（共用 3.3V 下限，由 Reg55 bit6 全局配置）：

| APDO | 电压范围 | 电流计算基准 | 作用 |
|---|---|---|---|
| PDO6 | 3.3 ~ 11V | `I = P/11V` | 低压段给更大电流，恢复低电压功率 |
| PDO7 | 3.3 ~ 21V | `I = P/21V` | 覆盖高压段，保证不超预算 |

典型预算算出的结果：

| 端口预算 | APDO6 (3.3–11V) | APDO7 (3.3–21V) |
|---:|---|---|
| 65W | 3.00A（33W） | 3.00A（63W） |
| 45W | 3.00A（33W） | 2.10A（44.1W） |
| 27W | 2.45A（26.95W） | 1.25A（26.25W） |
| 10W | 0.90A（9.9W） | 禁用 |
| 5W | 禁用 | 禁用（仅固定 PDO） |

要点：
- 两套 APDO **同时广播**，手机自己选；同一时刻只建立一个 PPS 合约，不会叠加功率
- PPS 与固定 PDO **共用同一份端口预算**，功率分配表、模式切换、C2/A1 分支均不变
- 低电压段可用功率自然降低（9V 时走 11V 那条路最多约 2.45A），这是"不超预算"的必然代价
- 写顺序：清 Reg72 类型位 → 写电压(Reg45/46) → 电流高位(Reg47) → 电流低位(Reg3F/40) → Reg55 下限 → 最后置类型位，避免配置过程中广播不完整 APDO
- **不做恒功率闭环**：不按手机实时请求电压动态重算 APDO 并重新协商，避免触发 PDO resend 的复杂性
- **待实测风险**：Reg72[5:0] 的逐位对应关系手册未明确，当前按 `PDO2→bit0 … PDO7→bit5` 实现，首次上板需用 PD 分析仪确认 PPS 广播位置

---

## 4. 三种模式对比实例

以 **单 C 口（C1）插入** 为例，看三种模式下每个 PDO 的电流上限差异。
（各档先按 3A/3A/3A/3.25A 封顶，再按 10mA/LSB 向下取整）

### 全速模式（65W）

| PDO | 电压 | 预算算出 I=P/V | 电流上限 | 最终宣告(取小) | 寄存器码值 |
|-----|------|---------------|---------|---------------|-----------|
| PDO0 | 5V | 13000mA | 5A（离散档） | 5A | Reg37 选 5A 档 |
| PDO2 | 9V | 7222mA | 3A | **3.000A** | 300 |
| PDO3 | 12V | 5416mA | 3A | **3.000A** | 300 |
| PDO4 | 15V | 4333mA | 3A | **3.000A** | 300 |
| PDO5 | 20V | 3250mA | 3.25A | **3.250A** | 325 |

### 均衡模式（45W）

| PDO | 电压 | 预算算出 I=P/V | 电流上限 | 最终宣告(取小) | 寄存器码值 |
|-----|------|---------------|---------|---------------|-----------|
| PDO0 | 5V | 9000mA | 5A（离散档） | 5A | Reg37 选 5A 档 |
| PDO2 | 9V | 5000mA | 3A | **3.000A** | 300 |
| PDO3 | 12V | 3750mA | 3A | **3.000A** | 300 |
| PDO4 | 15V | 3000mA | 3A | 3.000A | 300 |
| PDO5 | 20V | 2250mA | 3.25A | 2.250A | 225 |

### 节能模式（25W）

| PDO | 电压 | 预算算出 I=P/V | 电流上限 | 最终宣告(取小) | 寄存器码值 |
|-----|------|---------------|---------|---------------|-----------|
| PDO0 | 5V | 5000mA | 5A（离散档） | 5A | Reg37 选 5A 档 |
| PDO2 | 9V | 2777mA | 3A | 2.770A | 277 |
| PDO3 | 12V | 2083mA | 3A | 2.080A | 208 |
| PDO4 | 15V | 1666mA | 3A | 1.660A | 166 |
| PDO5 | 20V | 1250mA | 3.25A | 1.250A | 125 |

> **三种模式电压列完全一样，只有电流列不同** —— 这就是"电压不变、电流变"的直观体现。
> **低压档（9/12/15V）被 3A 上限封顶**，所以全速和均衡在这三档看起来相同；真正体现模式差异的是 **20V 档**（3.25A / 2.25A / 1.25A）。
> 实际手机取电时，还会被手机自身的 RDO 请求进一步限制。

### 典型日志对照（CAP 与 REQ 并列）

成功日志新增 `CAP=` 字段（充电器广播上限），与 `REQ=`（手机请求）并列打印，协议约束始终满足 `REQ ≤ CAP`：

- 全速单口、手机在 9V 档取电：`... CAP=9.000V/3.000A REQ=9.000V/1.820A ...`
  - `CAP=3.000A`：软件对 9V PDO 宣告的电流上限（已按 3A 封顶）
  - `REQ=1.820A`：手机本次 RDO 实际请求的电流
  - 实际输出 = min(REQ, 负载需求)，被 CAP 钳制
- 若未加每档封顶（历史 bug）：`CAP=9.000V/7.220A`，手机会原样 `REQ=9.000V/7.220A`，超出 PD 固定 PDO 的 5A 上限 → 非法

---

## 5. 日志字段：CAP（广播上限）与 REQ（手机请求）的分层

调试 PD 电流时，日志里最容易混淆的两个字段必须区分清楚——它们来自协议栈的**不同层**：

| 字段 | 含义 | 谁决定 | 数据来源 |
|------|------|--------|---------|
| `CAP=` | 该 PDO 的**充电器广播能力上限**（电压/电流天花板） | 本软件写入 HY5334 寄存器 | 软件缓存（写成功后回填） |
| `REQ=` | 手机本次 RDO **实际请求**的电压/电流 | 手机自行决定，软件无权干预 | 读 RegC7~CA（电压 20mV/LSB、电流 10mA/LSB） |

协议层约束：**手机请求的电流不得超过被请求 PDO 的宣告上限**，即正常情况下恒有 `REQ ≤ CAP`。据此可快速定位异常：

- `REQ` 异常大 → 先看 `CAP`：
  - `CAP` 也大 → 问题在**宣告侧**（软件算错/没封顶，如历史的 9V/7.22A），手机只是把上限原样请求。
  - `CAP` 合法而 `REQ` 更大 → 协议违规或解码异常，需查报文。
- 实际输出电流比 `REQ` 小 → 通常是**负载需求不足**（如电池接近满充），与宣告无关。

### 5.1 CAP 是怎么缓存与读取的

`PowerAllocator_WriteChip()` 每成功写入一个 PDO，就把该档的（电压、实际写入电流）缓存进静态数组；**仅在写成功时更新**，保证缓存 = 芯片真实广播状态，中途失败不会污染：

```c
// power_allocator.c
static uint32_t s_advertised_voltage_mv[HY5334_CHIP_COUNT][8]; // [chip][pdo]，下标 6/7 存 PPS APDO
static uint32_t s_advertised_current_ma[HY5334_CHIP_COUNT][8];
static uint8_t  s_advertised_valid[HY5334_CHIP_COUNT][8];      // 1=该档曾写成功，值可信
```

日志读取时通过 `RegCB` 的请求位置（手册 1 基编号 PDO1~PDO7：1=5V、2=9V、3=12V、4=15V、5=20V，6/7 为 PPS APDO）映射到缓存下标：

```c
uint8_t PowerAllocator_GetAdvertisedCap(HY5334_Chip chip, uint8_t pdo_position,
                                        uint32_t *voltage_mv, uint32_t *current_ma);
```

位置映射规则：
- `pdo_position == 1` → 5V 档（缓存下标 0，电压固定 5000mV）
- `pdo_position` 为 2~5 → 直接作为缓存下标（9/12/15/20V，位置号与下标一致）
- `pdo_position` 为 6/7 → PPS APDO（缓存下标 6/7，电压字段存的是该 APDO 电压上限；valid=0 表示该路被禁用，仍返回 0）
- `0`（无有效请求）、其他越界值 → 返回 0（无效），日志打印 `CAP=0.000V/0.000A`

> **上板核对点**：若 5V 请求时 `CAP` 显示 `0.000V/0.000A`，请确认 RegCB 对 5V 上报的是 `position=1` 还是 `0`。若为 0，需在 `GetAdvertisedCap` 中把 `0` 也映射到 5V 档（当前按手册 PDO1~PDO7 设计，0 视为无请求）。

---

## 6. 关键设计约束

1. **150ms 配置窗口**：HY5334 手册要求 MP 拉高后 150ms 内完成 PDO 修改，超时 I2C 不可用。所有寄存器写都在 MP 事件路径里完成，不在周期采样里主动写。
2. **向下取整原则**：所有电流换算都是向下取整（整数除法），**绝不向上超出功率预算**。宁可少宣告一点，也不冒超额风险。
3. **各档电流硬上限**：9V/12V/15V 封顶 3A、20V 封顶 3.25A。原因是 PD 固定 PDO 电流最大 5A，且超过 3A 需要 5A E-Marker 线缆；本机不识别线缆，按 3A 保守宣告。不封顶会出现 9V/7.22A、12V/5.42A 等非法值。
4. **PPS 启用但预算受限**：每 C 口广播两套 APDO（3.3–11V / 3.3–21V），电流按"预算 ÷ 该路最高电压"算并向下取整到 50mA、3A 封顶；保证任意请求电压不突破端口预算，低电压段功率自然降低。低于 0.5A 的一路禁用。
5. **不主动重协商**：写寄存器只改变后续广播的能力上限，已建立的 PD 合约不会立即变更；要立即生效需触发 RegA0[6] PDO resend（目前未实现，待硬件验证）。

---

## 7. 一句话总结

```
功率表(mW) ──查表──> 每路功率预算 ──I=P/V──> 每档电流上限 ──向下取整──> 写入 HY5334 寄存器
                                              ↑
                                   电压写死不变，只有这一步随模式变化
```

软件控制的是**每个 PDO 的最大电流宣告（能力天花板）**，三种模式的区别就是这个天花板的高低；实际输出多少电流，最终由手机的 RDO 请求和负载决定，硬件在天花板内执行。
