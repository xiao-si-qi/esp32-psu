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
| GPIO5 | RX（电源的 TX） | 交叉 |
| GPIO6 | TX（电源的 RX） | 交叉 |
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

## 现场实测参数（这台机器）

| 项 | 值 | 来源 |
|---|---|---|
| 波特率 | **115200** | 自动扫描命中（文档只按 9600 举例，实际不是） |
| 从站地址 | 1 | 出厂默认 |
| 型号寄存器 0x0016 | 0x3B06 | 实测 |
| 固件版本 0x0017 | 0x0006 | 实测 |
| 外部温度 | 未接时读 **8888**（→888.8℃） | 哨兵值，固件按越界报 null |
| 输入电压 | ≈19.6 V | 实测 |

接线**必须交叉**：`GPIO5(TX) → 电源 RX`、`GPIO6(RX) ← 电源 TX`、**共地**。

**接反了也能用**：启动时固件会先按配置接法扫一遍波特率，不通再把 TX/RX 对调
重扫；读通后把实际接法记下来。日志会明确提示：

```
W psu: 检测到 TX/RX 接反：配置是 TX=5 RX=6，实际可用的是 TX=6 RX=5，已自动纠正
I psu: 探测到波特率 115200（接法对调，型号=0x3B06 版本=0x0006）
```

`state` 里的 `wiring` / `wiring_swapped` 也如实反映（`"wiring":"TX6/RX5"`，
`"wiring_swapped":true`），现场不用拆线就能知道到底接成什么样。
代价是接反时启动多花约 3 秒。
接反时的现象是"所有波特率都无应答"，很容易误判成设备没上电。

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

## 固件更新（HA 的 update 实体）

设备通过 MQTT Discovery 注册一个标准的 HA `update` 实体（`device_class: firmware`）。

HA 的 update 实体**不会主动去查任何地方**，它只比较两个值：

```
已安装版本  <- state_topic + value_template      (state 里的 agent_fw)
最新版本    <- latest_version_topic + value_template
不同 => 提示"有可用更新"，点安装 => 向 command_topic 发 INSTALL
```

所以"最新版本是多少"必须有人喂给 HA。推荐做法是**让 HA 去查、设备只执行**：

```yaml
# configuration.yaml（或 packages/ 下单独一个文件）
rest:
  - resource: "https://api.github.com/repos/xiao-si-qi/esp32-psu/releases/latest"
    scan_interval: 21600              # 6 小时；GitHub 未认证限流 60 次/小时
    headers:
      Accept: "application/vnd.github+json"
      User-Agent: "home-assistant-psu-updater"
    sensor:
      - name: "PSU 最新固件"
        object_id: psu_latest_firmware
        unique_id: psu_latest_firmware
        icon: mdi:chip
        value_template: "{{ (value_json.tag_name | default('0.0.0')) | regex_replace('^v', '') }}"
        json_attributes:
          - assets

automation:
  - id: psu_push_latest_firmware
    alias: "可调电源：推送最新固件版本"
    mode: single
    triggers:
      - trigger: state
        entity_id: sensor.psu_latest_firmware
        not_to: [unknown, unavailable]
    actions:
      - variables:
          assets: "{{ state_attr('sensor.psu_latest_firmware', 'assets') or [] }}"
          bin: "{{ assets | selectattr('name', 'match', 'esp32-psu-.*\\.bin$') | list }}"
      - action: mqtt.publish
        data:
          topic: "switchyard/psu_001/update/in"
          retain: true
          payload: >-
            {{ {'latest': trigger.to_state.state,
                'url': (bin[0].browser_download_url if bin | count > 0 else '')} | to_json }}
```

`retain: true` 让设备离线期间错过的版本在重连时补收到。
设备收到后自行比对版本、更新 `switchyard/psu_001/update`，HA 的 update 实体随即变化。

### 也可以让设备自己查

`app_config.h` 里把 `APP_FW_SELF_CHECK` 置 1，设备会自己请求 GitHub API：

- 只读响应**前 1536 字节**找 `"tag_name"`，不完整解析 JSON
  （完整 releases JSON 带发布说明，几 KB，ESP32 上容易读到一半被截断）
- 不跟 `/releases/latest` 的重定向：`esp_http_client` 在 `disable_auto_redirect`
  下拿不到 `Location` 头（实测报"重定向缺少 Location 头"）

代价是每台设备都要独立访问 GitHub，国内网络下不一定通，所以默认关闭。

### 安装过程

点"安装"后设备走既有的 `ota_remote`：下载 → 写非活动分区 → 校验 →
切启动分区 → 重启。双分区，失败可回滚。

## 内网网页控制

浏览器打开 `http://<设备IP>/`，弹窗输入用户名密码即可（HTTP Basic）。

| 项 | 说明 |
|---|---|
| 默认凭据 | `admin` / `admin` —— **首次使用请改掉** |
| 改密码 | 页面底部"修改密码"，存在 NVS |
| 显示 | 输出电压/电流/功率/输入电压/内外部温度/累计 Ah·Wh/输出时长/CV-CC/保护状态 |
| 控制 | 设定电压、设定电流、输出开关 |
| 诊断 | 堆内存、最近日志 |

接口（同样需要 Basic 认证）：

| 方法 | 路径 | 说明 |
|---|---|---|
| GET | `/api/status` | 全部状态 + 量程 |
| POST | `/api/control` | `{"vset":9.5}` / `{"iset":1.5}` / `{"output":true}`，可组合 |
| GET | `/api/diag` | 堆内存与日志 |
| POST | `/api/password` | `{"username":"x","password":"y"}` |

命令行也能直接用：

```bash
curl -u admin:admin http://192.168.1.88/api/status
curl -u admin:admin -H 'Content-Type: application/json' \
     -d '{"vset":9.5,"output":true}' http://192.168.1.88/api/control
```

网页和 MQTT 走的是**同一套** `psu_*` 接口：写入前 clamp、写入后回读校验，
所以页面上的值一定来自寄存器，不是本地缓存的期望值。

> 安全边界：HTTP 明文 + Basic（base64），同一局域网内可被嗅探。定位是
> "防止误操作"。要抗嗅探需要 HTTPS + 证书，工作量大得多。

## 手动更新（与 HA 的 update 实体并存）

除了 HA 里点"安装"，还有三条手动路径：

| 方式 | 用法 |
|---|---|
| HA update 实体 | 点"安装"，发 `INSTALL` 到 `<prefix>/ha/update/set` |
| MQTT 命令 | `{"cmd":"fw_check"}` 立即查一次版本；`{"cmd":"fw_install"}` 安装已知最新版 |
| 指定固件地址 | `{"cmd":"ota","url":"https://.../esp32-psu-x.y.z.bin","version":"x.y.z"}` |

```bash
mosquitto_pub -h ha.xiaosiqi.cn -u USER -P PASS \
  -t 'switchyard/psu_001/cmd' -m '{"cmd":"fw_check"}'
```

版本信息统一发布在 `switchyard/psu_001/update`（retained），HA 的 update 实体读它。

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

## 板载指示灯（GPIO8，低电平点亮）

这块 Pro Mini 只有一颗灯（GPIO8，`HIGH`=灭），用它表达连接状态：

| 图案 | 含义 |
|---|---|
| **快闪 5 Hz** | 没连上 Wi-Fi（找不到网络 / 密码错） |
| **慢闪 1 Hz** | Wi-Fi 好了，但 MQTT 连不上（broker 挂了 / 账号错 / TLS 失败） |
| **常亮** | Wi-Fi + MQTT 都就绪 |
| **双短闪**（每秒两下） | 网络正常，但 Modbus 通信故障（电源没接 / 地址错 / 波特率错） |

把 Modbus 故障也编码进来，是因为现场最容易出"网通了、电源没通"，
这时候若还常亮会被误判成一切正常。

## 与 Switchyard 的关系

设备自己发 HA Discovery，**插件不在实体注册路径上**——插件挂了也不影响 HA 的
实体与自动化。插件只负责台账展示、固件分发（OTA）、日志抓取。

协议细节见 [switchyard/docs/PROTOCOL.md](https://github.com/xiao-si-qi/switchyard/blob/main/docs/PROTOCOL.md)。

## 已知待办

- [x] 现场联调：波特率 115200、从站地址 1，写入/开关/限幅全部实测通过
- [x] 内网网页控制（HTTP Basic，设定值/输出/诊断）
- [ ] 网页里配置 WiFi / MQTT（现在仍需编译期 `secrets.h`）
- [x] TX/RX 接反自动纠正（启动时两种接法各扫一遍）
- [x] HA 的固件更新实体（update），支持 HA 侧查 GitHub
- [ ] 保护阈值（OVP/OCP/OTP）暴露为 HA number 实体
- [ ] 确认 `0x0050` 保护组是否可写（文档给了地址，未实测）

## 踩过的坑

**新增头文件不会触发重编。** 首次编译时 `secrets.h` 还不存在，之后的增量编译
不会重编那些 `#include "app_config.h"` 的文件；更麻烦的是 **ccache 直接模式**
按"主文件 + 已知头文件 mtime/size"做哈希，新增头文件不在依赖清单里，会直接
命中旧缓存。`idf.py fullclean` 只删 build 目录，**不动全局 ccache**。

现象是：`secrets.h` 里明明写了 SSID，设备却打印 `CHANGE_ME`。
可靠的排查方式是比对**烧进去的镜像内容**而不是看构建日志：

```bash
python -c "b=open('build/psu_bridge.bin','rb').read(); print(b.count(b'mqtts://ha.xiaosiqi.cn:8883'))"
ccache -C    # 确认是缓存问题后再清
```

## 许可

MIT
