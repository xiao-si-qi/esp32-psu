#include <math.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include "esp_check.h"
#include "esp_log.h"

#include "app_config.h"
#include "psu.h"
#include "ttl_uart.h"

static const char *TAG = "psu";

/* 最近一次成功写入（且回读一致）的设定值，用于开启输出前的合理性判断 */
static bool  s_have_setpoint = false;
static float s_expected_v = 0.0f;
static float s_expected_a = 0.0f;

float psu_raw_to_volts(uint16_t raw) { return (float)raw / 100.0f; }
float psu_raw_to_amps(uint16_t raw)  { return (float)raw / 1000.0f; }

float psu_raw_to_celsius(uint16_t raw, bool fahrenheit)
{
    /* 温度寄存器是 1 位小数；面板可选 ℃ / ℉（F-C 寄存器 0x0013）。
     * HA 的 temperature 实体按 ℃ 显示，所以 ℉ 要换算过来。 */
    float v = (float)raw / 10.0f;
    if (fahrenheit) {
        v = (v - 32.0f) * 5.0f / 9.0f;
    }
    return v;
}

uint16_t psu_volts_to_raw(float volts)
{
    if (volts < 0.0f) volts = 0.0f;
    float raw = volts * 100.0f;
    if (raw > 65535.0f) raw = 65535.0f;
    return (uint16_t)lroundf(raw);
}

uint16_t psu_amps_to_raw(float amps)
{
    if (amps < 0.0f) amps = 0.0f;
    float raw = amps * 1000.0f;
    if (raw > 65535.0f) raw = 65535.0f;
    return (uint16_t)lroundf(raw);
}

static float clampf(float v, float lo, float hi)
{
    if (v < lo) return lo;
    if (v > hi) return hi;
    return v;
}

const char *psu_protect_name(uint16_t code)
{
    switch (code) {
    case 0:  return "正常";
    case 1:  return "过压保护 OVP";
    case 2:  return "过流保护 OCP";
    case 3:  return "过功率保护 OPP";
    case 4:  return "低压保护 LVP";
    case 5:  return "超电量保护 OAH";
    case 6:  return "超时长保护 OHP";
    case 7:  return "过温保护 OTP";
    case 8:  return "过能量保护 OEP";
    case 9:  return "超电能保护 OWH";
    case 10: return "输入电流保护 ICP";
    default: return "未知保护";
    }
}

uint32_t psu_baud(void)
{
    return ttl_uart_baud();
}

esp_err_t psu_init(void)
{
    ESP_RETURN_ON_ERROR(ttl_uart_init(), TAG, "TTL 串口初始化失败");

    if (!PSU_BAUD_AUTOSCAN) {
        ESP_LOGI(TAG, "从站地址=%u, 波特率=%u", PSU_SLAVE_ADDRESS, (unsigned)PSU_BAUD_RATE);
        return ESP_OK;
    }

    /*
     * 文档没给默认波特率，只按 9600 举了帧间隔的例子。这里开机做一次扫描：
     * 能读通就锁定，省得现场为了波特率反复改固件。
     */
    static const uint32_t candidates[] = {9600, 19200, 115200, 38400, 57600, 4800};
    for (size_t i = 0; i < sizeof(candidates) / sizeof(candidates[0]); i++) {
        if (ttl_uart_set_baud(candidates[i]) != ESP_OK) {
            continue;
        }
        uint16_t regs[2] = {0};
        modbus_fault_t fault = MODBUS_FAULT_NONE;
        if (modbus_read_holding_registers(PSU_SLAVE_ADDRESS, PSU_REG_MODEL, 2, regs, &fault) == ESP_OK) {
            ESP_LOGI(TAG, "探测到波特率 %u（型号=0x%04X 版本=0x%04X）",
                     (unsigned)candidates[i], regs[0], regs[1]);
            goto found;
        }
        vTaskDelay(pdMS_TO_TICKS(50));
    }
    ESP_LOGW(TAG, "波特率扫描全部失败，回落到 %u —— 检查接线与从站地址", (unsigned)PSU_BAUD_RATE);
    (void)ttl_uart_set_baud(PSU_BAUD_RATE);
    return ESP_ERR_NOT_FOUND;

found:
    ESP_LOGI(TAG, "从站地址=%u 就绪", PSU_SLAVE_ADDRESS);
    return ESP_OK;
}

esp_err_t psu_read_status(psu_status_t *out, modbus_fault_t *fault)
{
    ESP_RETURN_ON_FALSE(out != NULL, ESP_ERR_INVALID_ARG, TAG, "输出指针为空");

    uint16_t r[PSU_BULK_COUNT] = {0};
    const esp_err_t err = modbus_read_holding_registers(PSU_SLAVE_ADDRESS, PSU_BULK_START,
                                                        PSU_BULK_COUNT, r, fault);
    if (err != ESP_OK) {
        return err;
    }

    out->v_set   = psu_raw_to_volts(r[PSU_REG_VSET]);
    out->i_set   = psu_raw_to_amps(r[PSU_REG_ISET]);
    out->v_out   = psu_raw_to_volts(r[PSU_REG_VOUT]);
    out->i_out   = psu_raw_to_amps(r[PSU_REG_IOUT]);
    out->power   = psu_raw_to_volts(r[PSU_REG_POWER]);   /* 同为 2 位小数，÷100 */
    out->v_in    = psu_raw_to_volts(r[PSU_REG_UIN]);

    /* AH / WH 都是"低 16 位在前、高 16 位在后" */
    out->ah_mah  = ((uint32_t)r[PSU_REG_AH_H] << 16) | (uint32_t)r[PSU_REG_AH_L];
    out->wh_mwh  = ((uint32_t)r[PSU_REG_WH_H] << 16) | (uint32_t)r[PSU_REG_WH_L];

    out->out_seconds = (uint32_t)r[PSU_REG_OUT_H] * 3600UL
                     + (uint32_t)r[PSU_REG_OUT_M] * 60UL
                     + (uint32_t)r[PSU_REG_OUT_S];

    /* 温度：1 位小数，且要按 F-C 判断单位 —— 早先误用了 ÷100 的电压换算式，
     * 结果内部温度显示成 2.68 ℃。 */
    out->fahrenheit = (r[PSU_REG_FC] != 0);
    out->t_in    = psu_raw_to_celsius(r[PSU_REG_T_IN], out->fahrenheit);
    out->t_ex    = psu_raw_to_celsius(r[PSU_REG_T_EX], out->fahrenheit);
    out->key_locked = (r[PSU_REG_LOCK] != 0);
    out->protect = r[PSU_REG_PROTECT];
    out->cc_mode = (r[PSU_REG_CVCC] != 0);
    out->output_on = (r[PSU_REG_ONOFF] != 0);

    return ESP_OK;
}

esp_err_t psu_set_voltage(float volts, modbus_fault_t *fault)
{
    const float v = clampf(volts, PSU_MIN_VOLTAGE, PSU_MAX_VOLTAGE);
    if (fabsf(v - volts) > 0.0001f) {
        ESP_LOGW(TAG, "电压设定 %.3f V 超出 [%.1f, %.1f]，已限制为 %.3f V",
                 volts, PSU_MIN_VOLTAGE, PSU_MAX_VOLTAGE, v);
    }
    const uint16_t raw = psu_volts_to_raw(v);

    esp_err_t err = modbus_write_single_register(PSU_SLAVE_ADDRESS, PSU_REG_VSET, raw, fault);
    if (err != ESP_OK) {
        return err;
    }

    /* 回读校验：写进去和读回来必须一致，否则上层不能认为"设定成功" */
    uint16_t back = 0;
    err = modbus_read_holding_registers(PSU_SLAVE_ADDRESS, PSU_REG_VSET, 1, &back, fault);
    if (err != ESP_OK) {
        return err;
    }
    if (back != raw) {
        ESP_LOGE(TAG, "电压回读不一致: 写入 0x%04X, 读回 0x%04X", raw, back);
        if (fault != NULL) *fault = MODBUS_FAULT_BAD_FRAME;
        return ESP_ERR_INVALID_STATE;
    }

    s_expected_v = psu_raw_to_volts(back);
    s_have_setpoint = true;
    ESP_LOGI(TAG, "电压设定 %.2f V（寄存器 0x%04X，回读一致）", s_expected_v, back);
    return ESP_OK;
}

esp_err_t psu_set_current(float amps, modbus_fault_t *fault)
{
    const float a = clampf(amps, PSU_MIN_CURRENT, PSU_MAX_CURRENT);
    if (fabsf(a - amps) > 0.0001f) {
        ESP_LOGW(TAG, "电流设定 %.3f A 超出 [%.2f, %.1f]，已限制为 %.3f A",
                 amps, PSU_MIN_CURRENT, PSU_MAX_CURRENT, a);
    }
    const uint16_t raw = psu_amps_to_raw(a);

    esp_err_t err = modbus_write_single_register(PSU_SLAVE_ADDRESS, PSU_REG_ISET, raw, fault);
    if (err != ESP_OK) {
        return err;
    }

    uint16_t back = 0;
    err = modbus_read_holding_registers(PSU_SLAVE_ADDRESS, PSU_REG_ISET, 1, &back, fault);
    if (err != ESP_OK) {
        return err;
    }
    if (back != raw) {
        ESP_LOGE(TAG, "电流回读不一致: 写入 0x%04X, 读回 0x%04X", raw, back);
        if (fault != NULL) *fault = MODBUS_FAULT_BAD_FRAME;
        return ESP_ERR_INVALID_STATE;
    }

    s_expected_a = psu_raw_to_amps(back);
    s_have_setpoint = true;
    ESP_LOGI(TAG, "电流设定 %.3f A（寄存器 0x%04X，回读一致）", s_expected_a, back);
    return ESP_OK;
}

esp_err_t psu_set_output(bool on, modbus_fault_t *fault)
{
    if (on) {
        /*
         * 开输出前先确认"当前设定值"是可接受的：
         * 既有可能是本机刚写的，也可能是电源面板上/上次运行留下的。
         * 不回读就开，等于用一个未知的电压电流去冲击负载。
         */
        uint16_t regs[2] = {0};
        const esp_err_t err = modbus_read_holding_registers(PSU_SLAVE_ADDRESS, PSU_REG_VSET, 2,
                                                            regs, fault);
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "开启输出前回读设定值失败，拒绝开启");
            return err;
        }
        const float v = psu_raw_to_volts(regs[0]);
        const float a = psu_raw_to_amps(regs[1]);

        if (v > PSU_MAX_VOLTAGE + 0.001f || a > PSU_MAX_CURRENT + 0.001f) {
            ESP_LOGE(TAG, "当前设定 %.2f V / %.3f A 超出本机上限 %.1f V / %.1f A，拒绝开启输出",
                     v, a, PSU_MAX_VOLTAGE, PSU_MAX_CURRENT);
            if (fault != NULL) *fault = MODBUS_FAULT_EXCEPTION;
            return ESP_ERR_INVALID_STATE;
        }
        if (s_have_setpoint && (fabsf(v - s_expected_v) > 0.02f || fabsf(a - s_expected_a) > 0.002f)) {
            ESP_LOGW(TAG, "回读设定值与最近一次写入不同（%.2fV/%.3fA vs %.2fV/%.3fA），"
                          "可能是面板改过，按回读值开输出", v, a, s_expected_v, s_expected_a);
        }
        ESP_LOGW(TAG, "开启输出：%.2f V / %.3f A（上限 %.1f V / %.1f A）",
                 v, a, PSU_MAX_VOLTAGE, PSU_MAX_CURRENT);
    } else {
        ESP_LOGI(TAG, "关闭输出");
    }

    return modbus_write_single_register(PSU_SLAVE_ADDRESS, PSU_REG_ONOFF, on ? 1 : 0, fault);
}

esp_err_t psu_read_register(uint16_t reg, uint16_t *value, modbus_fault_t *fault)
{
    ESP_RETURN_ON_FALSE(value != NULL, ESP_ERR_INVALID_ARG, TAG, "输出指针为空");
    return modbus_read_holding_registers(PSU_SLAVE_ADDRESS, reg, 1, value, fault);
}

esp_err_t psu_write_register(uint16_t reg, uint16_t value, modbus_fault_t *fault)
{
    return modbus_write_single_register(PSU_SLAVE_ADDRESS, reg, value, fault);
}
