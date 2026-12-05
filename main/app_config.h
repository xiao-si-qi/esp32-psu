/**
 * @file app_config.h
 * @brief 可调电源（Modbus RTU / TTL 串口）固件的全部编译期参数。
 *
 * 约定：业务代码不出现魔法数字，寄存器地址、缩放、限值都定义在这里。
 * 换型号 / 换量程时只改本文件。
 */
#ifndef APP_CONFIG_H
#define APP_CONFIG_H

/* ========================== 凭据（不进仓库） ========================== */
#if __has_include("secrets.h")
#include "secrets.h"
#endif

#ifndef APP_SECRET_WIFI_SSID
#define APP_SECRET_WIFI_SSID        "CHANGE_ME"
#define APP_SECRET_WIFI_PASSWORD    "CHANGE_ME"
#define APP_SECRET_MQTT_URI         "mqtt://mqtt.example.com:1883"
#define APP_SECRET_MQTT_USERNAME    "mqtt"
#define APP_SECRET_MQTT_PASSWORD    "CHANGE_ME"
#define APP_SECRET_OTA_BASE_URL     "https://ha.example.com"
#endif

/* ============================== 设备身份 ============================== */
#define APP_DEVICE_ID                "psu_001"   /* 参与主题与 unique_id，勿随意改 */
#define APP_DEVICE_NAME              "可调电源"
#define APP_DEVICE_MANUFACTURER      "Espressif"
#define APP_DEVICE_MODEL             "ESP32-C3 + Modbus PSU"

/* ============================== Wi-Fi ============================== */
#define APP_WIFI_SSID                APP_SECRET_WIFI_SSID
#define APP_WIFI_PASSWORD            APP_SECRET_WIFI_PASSWORD
#define APP_WIFI_RETRY_MAX           5
#define APP_WIFI_RETRY_BASE_MS       1000
#define APP_WIFI_RETRY_CAP_MS        10000

/* =============================== MQTT =============================== */
#define APP_MQTT_BROKER_URI          APP_SECRET_MQTT_URI
#define APP_MQTT_USERNAME            APP_SECRET_MQTT_USERNAME
#define APP_MQTT_PASSWORD            APP_SECRET_MQTT_PASSWORD
#define APP_MQTT_CLIENT_ID_PREFIX    "esp32_psu_"
#define APP_MQTT_KEEPALIVE_S         60

/* ============== 时间同步（MQTTS 证书校验的前提条件） ============== */
#define APP_SNTP_SERVER_PRIMARY      "ntp.aliyun.com"
#define APP_SNTP_SERVER_FALLBACK     "203.107.6.88"
#define APP_SNTP_SERVER_TERTIARY     "cn.pool.ntp.org"
#define APP_TIME_ZONE                "CST-8"
#define APP_TIME_MIN_VALID_EPOCH     1704067200L

/* ==================== switchyard 设备协议 ==================== */
#define APP_SY_DEVICE_ID             APP_DEVICE_ID
#define APP_SY_TOPIC_PREFIX          "switchyard/" APP_SY_DEVICE_ID
#define APP_SY_TOPIC_STATE           APP_SY_TOPIC_PREFIX "/state"
#define APP_SY_TOPIC_AVAILABILITY    APP_SY_TOPIC_PREFIX "/availability"
#define APP_SY_TOPIC_EVENT           APP_SY_TOPIC_PREFIX "/event"
#define APP_SY_TOPIC_CMD             APP_SY_TOPIC_PREFIX "/cmd"
#define APP_SY_TOPIC_META            APP_SY_TOPIC_PREFIX "/meta"
#define APP_SY_TOPIC_DIAG            APP_SY_TOPIC_PREFIX "/diag"
#define APP_SY_TOPIC_LOG             APP_SY_TOPIC_PREFIX "/log"
#define APP_SY_TOPIC_ACK             APP_SY_TOPIC_PREFIX "/ack"
#define APP_SY_TOPIC_UPDATE          APP_SY_TOPIC_PREFIX "/update"
/* 外部注入"最新版本"的入口：HA 自动化 / Switchyard 插件都能往里写
 *   {"latest":"0.2.1","url":"https://.../esp32-psu-0.2.1.bin"}
 * 这样"查 GitHub"这一步可以由 HA 一台机器统一完成，设备不再访问 GitHub。 */
#define APP_SY_TOPIC_UPDATE_IN       APP_SY_TOPIC_PREFIX "/update/in"

#define APP_SY_HA_DISCOVERY_PREFIX   "homeassistant"
#define APP_SY_HA_NODE               "switchyard_" APP_SY_DEVICE_ID

/* HA 控制下行：<prefix>/ha/<对象>/set */
#define APP_SY_TOPIC_HA_CMD_WILD     APP_SY_TOPIC_PREFIX "/ha/+/set"
#define APP_SY_TOPIC_HA_CMD_PREFIX   APP_SY_TOPIC_PREFIX "/ha/"

#define APP_SY_TYPE                  "psu"
#define APP_SY_STATE_PERIOD_S        60      /* 定期全量上报兜底 */
#define APP_SY_HA_DISCOVERY_PERIOD_S 600
#define APP_SY_NVS_NAMESPACE         "switchyard"

#define APP_OTA_BASE_URL             APP_SECRET_OTA_BASE_URL
#define APP_OTA_CHECK_INTERVAL_S     1800

/* ======================= 固件更新检查（HA update 实体） =======================
 * 版本发现走 GitHub 的 /releases/latest 重定向，只读 Location 头取 tag，
 * 再按发布时的命名规则拼资源地址（release 里的文件名固定为
 * esp32-psu-<版本>.bin，发版脚本在 README 里）。
 */
#define APP_FW_REPO                  "xiao-si-qi/esp32-psu"
/* 用 API 而不是 /releases/latest 的重定向：
 * esp_http_client 在 disable_auto_redirect 下拿不到 Location 头（实测返回
 * "重定向缺少 Location 头"），而 API 是直接 200。
 * tag_name 在 JSON 开头几百字节内就会出现，只读前一小段就够，不必完整解析
 * —— 完整的 releases JSON 带发布说明，几 KB，ESP32 上容易读到一半被截断。 */
#define APP_FW_RELEASES_URL          "https://api.github.com/repos/" APP_FW_REPO "/releases/latest"
/* 注意：release 的 tag 是 v0.2.0（带 v），资源文件名是 esp32-psu-0.2.0.bin（不带 v）。
 * 两个 %s 分别吃"去 v 的版本号"，所以路径里要自己补上 v。 */
#define APP_FW_ASSET_URL_FMT         "https://github.com/" APP_FW_REPO "/releases/download/v%s/esp32-psu-%s.bin"
#define APP_FW_CHECK_INTERVAL_S      (6 * 3600)   /* 6 小时查一次，够用且不打扰 GitHub */

/*
 * 设备是否自己去查 GitHub。
 *   1 = 自查（默认关掉）：设备独立，但每台都要 TLS 访问一次 GitHub，
 *       国内网络下不一定通，而且多台设备会各自占内存。
 *   0 = 只接收外部注入（推荐）：由 HA 用 RESTful sensor 查 GitHub，
 *       再用自动化写 APP_SY_TOPIC_UPDATE_IN，设备只负责比对与安装。
 */
#define APP_FW_SELF_CHECK            0
#define APP_DIAG_MIN_INTERVAL_MS     60000

/* ====================== Modbus 寄存器映射 ======================
 * 文档：电源Modbus通讯协议 V2.1
 * 每个寄存器 16 位，“小数点”列的位数决定缩放。
 */
#define PSU_SLAVE_ADDRESS            1       /* 出厂默认 1，可用 0x0018 修改 */

#define PSU_REG_VSET                 0x0000  /* RW ÷100  V    电压设定 */
#define PSU_REG_ISET                 0x0001  /* RW ÷1000 A    电流设定 */
#define PSU_REG_VOUT                 0x0002  /* R  ÷100  V    输出电压 */
#define PSU_REG_IOUT                 0x0003  /* R  ÷1000 A    输出电流 */
#define PSU_REG_POWER                0x0004  /* R  ÷100  W    输出功率 */
#define PSU_REG_UIN                  0x0005  /* R  ÷100  V    输入电压 */
#define PSU_REG_AH_L                 0x0006  /* R  mAh  低 16 位 */
#define PSU_REG_AH_H                 0x0007  /* R  mAh  高 16 位 */
#define PSU_REG_WH_L                 0x0008  /* R  mWh  低 16 位 */
#define PSU_REG_WH_H                 0x0009  /* R  mWh  高 16 位 */
#define PSU_REG_OUT_H                0x000A  /* R  H   输出时长-时 */
#define PSU_REG_OUT_M                0x000B  /* R  M   输出时长-分 */
#define PSU_REG_OUT_S                0x000C  /* R  S   输出时长-秒 */
#define PSU_REG_T_IN                 0x000D  /* R  ÷10 °C 内部温度 */
#define PSU_REG_T_EX                 0x000E  /* R  ÷10 °C 外部温度 */
#define PSU_REG_LOCK                 0x000F  /* RW 0/1 按键锁 */
#define PSU_REG_PROTECT              0x0010  /* R  0~10 保护状态（文档写 RW，实测按只读处理） */
#define PSU_REG_CVCC                 0x0011  /* R  0=CV 1=CC */
#define PSU_REG_ONOFF                0x0012  /* RW 0/1 输出开关 */
#define PSU_REG_FC                   0x0013  /* RW 温标 */
#define PSU_REG_BLED                 0x0014  /* RW 0~5 背光 */
#define PSU_REG_SLEEP                0x0015  /* RW 息屏分钟 */
#define PSU_REG_MODEL                0x0016  /* R  型号 */
#define PSU_REG_VERSION              0x0017  /* R  固件版本 */
#define PSU_REG_SLAVE                0x0018  /* RW 从机地址 */
#define PSU_REG_BAUD                 0x0019  /* RW 波特率 */
#define PSU_REG_TIN_OFF              0x001A  /* RW ÷10 内部温度修正 */
#define PSU_REG_TEX_OFF              0x001B  /* RW ÷10 外部温度修正 */
#define PSU_REG_BUZZER               0x001C  /* RW 0/1 */
#define PSU_REG_EXTRACT              0x001D  /* RW 0~9 调出数据组 */
#define PSU_REG_DEVICE               0x001E  /* RW 设备状态 */

/* 保护 / 设置组（文档给出了明确地址，可放心使用） */
#define PSU_REG_S_VSET               0x0050  /* RW ÷100  V */
#define PSU_REG_S_ISET               0x0051  /* RW ÷1000 A */
#define PSU_REG_S_LVP                0x0052  /* RW ÷100  V   低压保护 */
#define PSU_REG_S_OVP                0x0053  /* RW ÷100  V   过压保护 */
#define PSU_REG_S_OCP                0x0054  /* RW ÷1000 A   过流保护 */
#define PSU_REG_S_OPP                0x0055  /* RW ÷10   W   过功率保护 */
#define PSU_REG_S_OHP_H              0x0056  /* RW H  最大输出时长-时 */
#define PSU_REG_S_OHP_M              0x0057  /* RW M  最大输出时长-分 */
#define PSU_REG_S_OAH_L              0x0058  /* RW mAh 低 */
#define PSU_REG_S_OAH_H              0x0059  /* RW mAh 高 */
#define PSU_REG_S_OWH_L              0x005A  /* RW 10mWh 低 */
#define PSU_REG_S_OWH_H              0x005B  /* RW 10mWh 高 */
#define PSU_REG_S_OTP                0x005C  /* RW ÷10 °C 过温保护 */
#define PSU_REG_S_INI                0x005D  /* RW 0/1 上电是否自动输出 */

/* 一次批量读取的范围：0x0000 ~ 0x0013（含），共 20 个寄存器。
 * 把 F-C（0x0013）也包含进来，这样每次轮询都知道温度单位是 ℃ 还是 ℉。 */
#define PSU_BULK_START               PSU_REG_VSET
#define PSU_BULK_COUNT               20

/* ============================ 量程与限值 ============================
 * 用来给 HA 的 number 实体做上下限，并在写入前再 clamp 一次。
 * 换机型号时改这里即可。
 */
#define PSU_MAX_VOLTAGE              30.0f   /* V */
#define PSU_MAX_CURRENT              10.0f   /* A */
#define PSU_MIN_VOLTAGE              0.0f
#define PSU_MIN_CURRENT              0.0f
/*
 * 步进必须是 double 字面量（不要写 0.01f / 0.001f）。
 *
 * 这两个值会原样写进 HA discovery 的 step，HA 前端按
 * "min + n*step" 生成有效值网格来校验输入框。float 字面量转成
 * double 后是 0.0010000000474974513，900 步 = 0.9000000427，
 * 于是用户输入 0.9 会被判定为"无效值"，并提示最接近的两个值。
 * 用 double 才是 0.001。
 */
#define PSU_VOLTAGE_STEP             0.01    /* 寄存器 1LSB = 10mV */
#define PSU_CURRENT_STEP             0.001   /* 寄存器 1LSB = 1mA */

/* 保护阈值可设范围（给 HA 的 config 实体用） */
#define PSU_OVP_MAX                  32.0f
#define PSU_OCP_MAX                  11.0f
#define PSU_OTP_MAX                  100.0f

/* =============================== 串口 ===============================
 * 电源侧是 3.3V TTL（8N1，无校验），直连 ESP32-C3。
 * 文档未给默认波特率，示例按 9600 描述帧间隔，先按 9600 跑；
 * 对不上时用 PSU_BAUD_AUTOSCAN 在 9600/19200/115200 之间试。
 */
#define PSU_UART_PORT                UART_NUM_1
/*
 * 接在右排相邻的两个脚上（GPIO4/GPIO5 分列左右两排，接线要跨整块板）：
 *   GPIO5 输出 → 电源 RX
 *   GPIO6 输入 ← 电源 TX
 * 两者都不是 strapping 脚；注意 GPIO8 已被板载 LED 占用、GPIO9 是 BOOT 脚。
 */
#define PSU_PIN_TX                   6
#define PSU_PIN_RX                   5
#define PSU_BAUD_RATE                115200
/* 接线已焊接固定（ESP32 GPIO6 -> 电源 RX，GPIO5 <- 电源 TX），
 * 不再做开机扫描：少 3 秒启动时间，也不会再出现"探测失败就带着错配置跑"。 */
#define PSU_BAUD_AUTOSCAN            0

#define PSU_UART_RX_RING             1024
#define PSU_UART_TX_RING             512
#define PSU_UART_FIRST_BYTE_MS       300
#define PSU_UART_INTER_BYTE_MS       5       /* 9600bps 下 3.5 字符 ≈ 4ms */

/* ============================ 轮询与上报 ============================ */
#define PSU_POLL_PERIOD_MS           2000    /* Modbus 轮询周期 */
#define PSU_PUBLISH_MIN_INTERVAL_MS  2000    /* 变化上报的最小间隔 */
#define PSU_FORCE_PUBLISH_MS         60000   /* 无变化也至少这么长时间上报一次 */
#define PSU_COMM_FAIL_THRESHOLD      3       /* 连续失败 N 次判定通信故障 */

/* 变化判定阈值：避免末位抖动导致刷屏 */
#define PSU_EPS_VOLTAGE              0.02f
#define PSU_EPS_CURRENT              0.002f
#define PSU_EPS_POWER                0.05f
#define PSU_EPS_TEMP                 0.2f

/* ========================= 引脚（ESP32-C3 Pro Mini） =========================
 * 板载 LED 在 GPIO8，低电平点亮（HIGH=灭）。一块板只有这一颗灯，
 * 所以用它同时表达 Wi-Fi 与 MQTT 的连接状态（图案见 leds.c）。
 *
 * GPIO8 是 strapping 脚（启动时高=正常 SPI 启动），板上的 LED 电路本来就把它
 * 拉高，所以开机不受影响；固件在 app_main 之后才接管这个脚。
 */
#define PIN_STATUS_LED               8
#define LED_ON_LEVEL                 0      /* 低电平点亮 */
#define LED_OFF_LEVEL                1

/* ============================ 任务参数 ============================ */
#define TASK_STACK_LEDS              2560
#define TASK_PRIO_LEDS               2
#define TASK_STACK_POLLER            4096
#define TASK_PRIO_POLLER             4
#define TASK_STACK_MQTT_SUPERVISOR   3072
#define TASK_PRIO_MQTT_SUPERVISOR    6

#define LED_TICK_MS                  50
#define LED_MQTT_ACTIVITY_MS         100

#endif /* APP_CONFIG_H */
