# esp32-psu — 可调电源的 Web / Home Assistant 桥接

把一台 **Modbus RTU（TTL 串口）可调电源**接进 Home Assistant：读电压电流功率、
远程设定电压/电流、开关输出，并把保护事件推到 HA 自动化。

- **目标芯片**：ESP32-C3（与水表同款，已验证 Modbus + MQTT + TLS）
- **串口**：3.3V TTL，8N1，直连（无需 RS485 收发器）
- **协议**：Modbus RTU，从站功能码 `0x03/0x06/0x10`（见文末寄存器表）
- **固件版本**：0.1.0

## 它做什么

| 方向 | 内容 |
|---|---|
| 采集 | 输出电压 / 电流 / 功率 / 输入电压 / 累计 Ah·Wh / 内外部温度 / 输出时长 / CV-CC 状态 / 保护码 |
| 控制 | 设定电压、设定电流、输出开关（**开之前会回读设定值并校验上限**） |
| 告警 | 保护触发（OVP/OCP/OPP/LVP/OAH/OHP/OTP/OEP/OWH/ICP）立刻上报 + 事件 |
| 自注册 | 设备自己发 MQTT Discovery，HA 里自动出现设备与实体，不经过 Switchyard 插件 |
| OTA | 通过 Switchyard 加载项上传固件并下发 URL，双分区可回滚 |

## 为什么默认用 mqtts

这台设备走**公网**连 broker。明文 MQTT 会把 broker 账号、所有设定命令
（电压/电流/开关输出）都暴露在链路上，等于把电源的控制权公开。

```
mqtts://ha.xiaosiqi.cn:8883      ← 默认，证书用系统根证书包校验
mqtt://10.10.1.40:1883           ← 仅当 broker 就在同一局域网时才可改回
```

TLS 握手前会先做 SNTP 对时 —— ESP32 上电时间是 1970 年，此时任何证书都会被
判为"尚未生效"，不改时间握手必失败。

## 快速开始

### 1. 准备 secrets.h

```bash
cp main/secrets.h.example main/secrets.h
# 填 WiFi、MQTT 账号；MQTT_URI 保持 mqtts://
```

`secrets.h` 已在 `.gitignore` 里，不会进仓库。

### 2. 编译烧录

需要 ESP-IDF v6.1。

```bash
. $IDF_PATH/export.sh
idf.py set-target esp32c3      # 首次
idf.py build
idf.py -p /dev/ttyUSB0 flash monitor
```

### 3. 接线（3.3V TTL）

| ESP32-C3 | 电源侧 | 说明 |
|---|---|---|
| GPIO4 | RX（电源的 TX） | 交叉 |
| GPIO5 | TX（电源的 RX） | 交叉 |
| GND | GND | **必须共地** |

> 若电源侧是 5V TTL，必须加电平转换（如 TXS0108）或分压，**不能直连**。
> 电源内部有高压回路时建议加光耦/磁隔离。

### 4. 波特率与从站地址

文档没给默认波特率。固件启动时会自动在
`9600 / 19200 / 115200 / 38400 / 57600 / 4800` 之间探测，读通道即锁定，
日志里会打印：

```
[psu] 探测到波特率 9600（型号=0x1234 版本=0x0102）
```

探测失败说明接线/供电/从站地址有问题，串口上不会有任何应答。默认从站地址 `1`
（`PSU_SLAVE_ADDRESS`，可用寄存器 `0x0018` 改）。

## HA 里的实体

| 类型 | 实体 |
|---|---|
| sensor | 输出电压、输出电流、输出功率、输入电压、累计电量(Ah)、累计电能(Wh)、本次输出时长、内部温度、外部温度、工作模式(CV/CC)、保护状态 |
| sensor（诊断） | 桥接固件、WiFi 信号、运行时长、IP 地址 |
| binary_sensor | 在线、通信故障、保护触发 |
| switch | **输出**（`switchyard/psu_001/ha/output/set`） |
| number | **电压设定**（0–30 V，步进 0.01）、**电流设定**（0–10 A，步进 0.001） |

量程写在 `app_config.h` 的 `PSU_MAX_VOLTAGE` / `PSU_MAX_CURRENT`，
同时会写进 HA discovery 的 `min/max/step`，改一处即可。

### 安全设计

- 设定值**写入前 clamp** 到上限，写入后**回读校验**，不一致就报错不认账
- 打开输出前**先回读 V-SET/I-SET**：超上限直接拒绝，并写一条 `diag`
- 保护触发立刻发 MQTT 事件（不等下一轮轮询）

## 寄存器表（协议 V2.1）

| 地址 | 名称 | R/W | 换算 | 单位 |
|---|---|---|---|---|
| 0x0000 | V-SET 电压设定 | RW | ÷100 | V |
| 0x0001 | I-SET 电流设定 | RW | **÷1000** | A |
| 0x0002 | VOUT 输出电压 | R | ÷100 | V |
| 0x0003 | IOUT 输出电流 | R | ÷1000 | A |
| 0x0004 | POWER 功率 | R | ÷100 | W |
| 0x0005 | UIN 输入电压 | R | ÷100 | V |
| 0x0006/07 | AH 低/高 16 位 | R | 拼 32 位 | mAh |
| 0x0008/09 | WH 低/高 16 位 | R | 拼 32 位 | mWh |
| 0x000A/B/C | 输出时长 H/M/S | R | 1 | — |
| 0x000D/0E | 内/外部温度 | R | ÷10 | °C |
| 0x0010 | PROTECT 保护码 | R | 0–10 | — |
| 0x0011 | CVCC | R | 0=CV 1=CC | — |
| 0x0012 | ONOFF 输出开关 | RW | 0/1 | — |
| 0x0016/17 | 型号 / 固件版本 | R | — | — |
| 0x0018/19 | 从站地址 / 波特率 | RW | — | — |
| 0x0050–5D | 保护组：OVP/OCP/OPP/OTP/LVP、最大时长与电量、上电输出开关 | RW | 见各地址 | — |

### 文档里有两处坑（已按实测理解处理）

1. **示例 3 的"电流 15.00 A"是笔误**：报文 `0x05DC = 1500`，而 I-SET 是 3 位小数
   → 实际 1.500 A。示例 1 里 `IOUT=0x05DC` 也明确写着 1.500 A。
   **寄存器单位是 mA。**
2. **M0–M9 数据组地址自相矛盾**：公式写 `0x20 + n*0x10`，举例却写
   `M3 = 0x50 + 3*0x10 = 0x80`；而 `0x0030–0x0034` 又被 WiFi 寄存器占用。
   本固件**不使用数据组**，只用 `0x0000/0x0001/0x0012` 与 `0x0050` 段。

## 状态灯

| 现象 | 含义 |
|---|---|
| 常亮 | 一切正常 |
| 慢闪（1 Hz） | Wi-Fi 未连接 |
| 快闪（4 Hz） | Modbus 通信故障（未接电源 / 地址错 / 波特率错） |

## 与 Switchyard 的关系

设备自己发 HA Discovery，**插件不在实体注册路径上**——插件挂了也不影响 HA 的
实体与自动化。插件只负责台账展示、固件分发（OTA）、日志抓取。

协议细节见 [switchyard/docs/PROTOCOL.md](https://github.com/xiao-si-qi/switchyard/blob/main/docs/PROTOCOL.md)。

## 已知待办

- [ ] 网页配置界面（WiFi / MQTT / 设定值），初期先用 `secrets.h` 编译烧录
- [ ] 保护阈值（OVP/OCP/OTP）暴露为 HA number 实体
- [ ] 现场联调：确认波特率、从站地址、`0x0050` 段是否可写

## 许可

MIT
