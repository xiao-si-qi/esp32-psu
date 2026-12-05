/**
 * @file psu.h
 * @brief 可调电源的寄存器封装：地址映射、量纲转换、设定值写入与回读校验。
 *
 * 上层（轮询 / MQTT / 网页）只跟物理量打交道（伏、安、瓦、摄氏度），
 * 寄存器原始值与缩放全部在这里消化。
 */
#ifndef PSU_H
#define PSU_H

#include <stdbool.h>
#include <stdint.h>

#include "esp_err.h"

#include "modbus_rtu.h"

typedef struct {
    float    v_set;        /* 电压设定 V */
    float    i_set;        /* 电流设定 A */
    float    v_out;        /* 输出电压 V */
    float    i_out;        /* 输出电流 A */
    float    power;        /* 输出功率 W */
    float    v_in;         /* 输入电压 V */
    uint32_t ah_mah;       /* 累计电量 mAh（32 位拼接） */
    uint32_t wh_mwh;       /* 累计电量 mWh（32 位拼接） */
    uint32_t out_seconds;  /* 本次输出时长（秒） */
    float    t_in;         /* 内部温度 °C */
    float    t_ex;         /* 外部温度 °C */
    bool     output_on;    /* ONOFF */
    bool     cc_mode;      /* CVCC：true=恒流(CC)，false=恒压(CV) */
    uint16_t protect;      /* 0=正常，1..10 见 psu_protect_name() */
    bool     key_locked;   /* 按键锁 */
    bool     fahrenheit;   /* F-C 寄存器：true 表示面板用 ℉（温度已换算成 ℃） */
    uint16_t model;        /* 型号寄存器原始值 */
    uint16_t fw_version;   /* 固件版本寄存器原始值 */
} psu_status_t;

/** @brief 初始化串口并探测波特率；读不通时按 PSU_BAUD_AUTOSCAN 自动尝试。 */
esp_err_t psu_init(void);

/** @brief 一次批量读取 0x0000~0x0012，换算成物理量。 */
esp_err_t psu_read_status(psu_status_t *out, modbus_fault_t *fault);

/** @brief 设定电压：clamp 到 [PSU_MIN_VOLTAGE, PSU_MAX_VOLTAGE] → 写 → 回读校验。 */
esp_err_t psu_set_voltage(float volts, modbus_fault_t *fault);

/** @brief 设定电流：clamp 到 [PSU_MIN_CURRENT, PSU_MAX_CURRENT] → 写 → 回读校验。 */
esp_err_t psu_set_current(float amps, modbus_fault_t *fault);

/**
 * @brief 开/关输出。
 *
 * 开启前会先回读 V-SET/I-SET 并校验不超上限 —— 避免"先开输出、再用旧设定值
 * 冲击负载"。回读失败或超限则拒绝开启。
 */
esp_err_t psu_set_output(bool on, modbus_fault_t *fault);

/** @brief 读单个寄存器（配置项用）。 */
esp_err_t psu_read_register(uint16_t reg, uint16_t *value, modbus_fault_t *fault);

/** @brief 写单个寄存器（配置项用，不做语义校验）。 */
esp_err_t psu_write_register(uint16_t reg, uint16_t value, modbus_fault_t *fault);

/** @brief 保护码 → 中文名。 */
const char *psu_protect_name(uint16_t code);

/* 量纲换算（供 web/mqtt 层复用） */
float    psu_raw_to_volts(uint16_t raw);
/* 温度是 1 位小数（÷10），且要按 F-C 寄存器决定是否从 ℉ 换成 ℃ */
float    psu_raw_to_celsius(uint16_t raw, bool fahrenheit);
float    psu_raw_to_amps(uint16_t raw);
uint16_t psu_volts_to_raw(float volts);
uint16_t psu_amps_to_raw(float amps);

/** @brief 探测到的波特率（诊断用）。 */
uint32_t psu_baud(void);

/** @brief 实际生效的 TX/RX（接反时自动纠正过，诊断用）。 */
void psu_wiring(int *tx_gpio, int *rx_gpio);

/** @brief 是否检测到 TX/RX 接反并自动纠正。 */
bool psu_wiring_swapped(void);

/** @brief 通信持续故障时重新探测波特率与接法（轮询任务调用）。 */
void psu_rescan(void);

#endif /* PSU_H */
