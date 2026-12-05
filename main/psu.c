#include <math.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include "esp_check.h"
#include "esp_log.h"

#include "app_config.h"
#include "psu.h"
#include "nvs.h"

#include "ttl_uart.h"

static const char *TAG = "psu";

/* 最近一次成功写入（且回读一致）的设定值，用于开启输出前的合理性判断 */
static int   s_tx_gpio = PSU_PIN_TX;
static int   s_rx_gpio = PSU_PIN_RX;
static bool  s_wiring_swapped = false;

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

/*
 * 写寄存器后立刻读回，实测会偶发"从站无应答"：电源收到写命令后需要一点时间
 * 应用新值，此时紧跟着来的读请求它不应答。表现就是设一次成功、下一次超时。
 * 所以写后留 PSU_WRITE_SETTLE_MS，并且回读失败重试几次。
 */
#define PSU_WRITE_SETTLE_MS   40
#define PSU_READBACK_TRIES     3
#define PSU_RETRY_GAP_MS      25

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

void psu_wiring(int *tx_gpio, int *rx_gpio)
{
    if (tx_gpio != NULL) *tx_gpio = s_tx_gpio;
    if (rx_gpio != NULL) *rx_gpio = s_rx_gpio;
}

bool psu_wiring_swapped(void)
{
    return s_wiring_swapped;
}

/* ======================= 链路参数（波特率 + 接法） =======================
 *
 * 踩过的坑：原来每次开机才扫一次，扫不到就用默认值一直跑。电源只要在那几百
 * 毫秒里没应答（比如刚上电、或外壳装好时电源抖了一下），设备就会带着
 * "9600 + 不翻转"的错配置跑到下次重启 —— 即使线接好了也不会自己恢复。
 *
 * 现在：
 *   1. 探测成功立刻把 {波特率, TX, RX} 存进 NVS
 *   2. 开机先用存下的参数试一次（几十毫秒），失败再全扫
 *   3. 通信故障持续 60 秒就重新扫一次（带退避），接好线能自愈
 */
#define PSU_NVS_NS        "psu_link"
#define PSU_NVS_KEY_BAUD  "baud"
#define PSU_NVS_KEY_TX    "tx"
#define PSU_NVS_KEY_RX    "rx"

static const uint32_t k_scan_bauds[] = {9600, 19200, 115200, 38400, 57600, 4800};

static void link_save(void)
{
    nvs_handle_t h;
    if (nvs_open(PSU_NVS_NS, NVS_READWRITE, &h) != ESP_OK) {
        return;
    }
    nvs_set_u32(h, PSU_NVS_KEY_BAUD, ttl_uart_baud());
    nvs_set_i32(h, PSU_NVS_KEY_TX, s_tx_gpio);
    nvs_set_i32(h, PSU_NVS_KEY_RX, s_rx_gpio);
    nvs_commit(h);
    nvs_close(h);
}

static bool link_load(uint32_t *baud, int *tx, int *rx)
{
    nvs_handle_t h;
    if (nvs_open(PSU_NVS_NS, NVS_READONLY, &h) != ESP_OK) {
        return false;
    }
    uint32_t b = 0;
    int32_t t = 0, r = 0;
    const bool ok = (nvs_get_u32(h, PSU_NVS_KEY_BAUD, &b) == ESP_OK) &&
                    (nvs_get_i32(h, PSU_NVS_KEY_TX, &t) == ESP_OK) &&
                    (nvs_get_i32(h, PSU_NVS_KEY_RX, &r) == ESP_OK);
    nvs_close(h);
    if (!ok) {
        return false;
    }
    *baud = b;
    *tx = (int)t;
    *rx = (int)r;
    return true;
}

/** 读型号寄存器，读通就算链路正常。 */
static bool probe_slave(void)
{
    uint16_t regs[2] = {0};
    modbus_fault_t fault = MODBUS_FAULT_NONE;
    return modbus_read_holding_registers(PSU_SLAVE_ADDRESS, PSU_REG_MODEL, 2, regs, &fault) == ESP_OK;
}

/** 按给定参数试一次。 */
static bool try_link(uint32_t baud, int tx, int rx)
{
    if (ttl_uart_set_pins(tx, rx) != ESP_OK) {
        return false;
    }
    if (ttl_uart_set_baud(baud) != ESP_OK) {
        return false;
    }
    return probe_slave();
}

/** 全量扫描：两种接法 × 多个波特率。成功则记录并持久化。 */
static bool scan_full(void)
{
    static const struct {
        int tx, rx;
        const char *label;
    } k_wiring[] = {
        {PSU_PIN_TX, PSU_PIN_RX, "按配置"},
        {PSU_PIN_RX, PSU_PIN_TX, "对调"},
    };

    for (size_t w = 0; w < sizeof(k_wiring) / sizeof(k_wiring[0]); w++) {
        for (size_t i = 0; i < sizeof(k_scan_bauds) / sizeof(k_scan_bauds[0]); i++) {
            if (!try_link(k_scan_bauds[i], k_wiring[w].tx, k_wiring[w].rx)) {
                vTaskDelay(pdMS_TO_TICKS(20));
                continue;
            }
            s_tx_gpio = k_wiring[w].tx;
            s_rx_gpio = k_wiring[w].rx;
            s_wiring_swapped = (w == 1);
            if (s_wiring_swapped) {
                ESP_LOGW(TAG, "检测到 TX/RX 接反：配置是 TX=%d RX=%d，实际可用的是 TX=%d RX=%d，已自动纠正",
                         PSU_PIN_TX, PSU_PIN_RX, s_tx_gpio, s_rx_gpio);
            }
            uint16_t regs[2] = {0};
            modbus_fault_t fault = MODBUS_FAULT_NONE;
            modbus_read_holding_registers(PSU_SLAVE_ADDRESS, PSU_REG_MODEL, 2, regs, &fault);
            ESP_LOGI(TAG, "探测到波特率 %u（接法%s，型号=0x%04X 版本=0x%04X）",
                     (unsigned)k_scan_bauds[i], k_wiring[w].label, regs[0], regs[1]);
            link_save();
            return true;
        }
    }
    return false;
}

esp_err_t psu_init(void)
{
    ESP_RETURN_ON_ERROR(ttl_uart_init(), TAG, "TTL 串口初始化失败");

    if (!PSU_BAUD_AUTOSCAN) {
        ESP_LOGI(TAG, "从站地址=%u, 波特率=%u", PSU_SLAVE_ADDRESS, (unsigned)PSU_BAUD_RATE);
        return ESP_OK;
    }

    /* 1) 先用上次成功的参数，省掉每次开机几秒钟的扫描 */
    uint32_t baud = 0;
    int tx = 0, rx = 0;
    if (link_load(&baud, &tx, &rx) && try_link(baud, tx, rx)) {
        s_tx_gpio = tx;
        s_rx_gpio = rx;
        s_wiring_swapped = (tx != PSU_PIN_TX);
        ESP_LOGI(TAG, "沿用上次的链路参数：%u bps，TX=%d RX=%d",
                 (unsigned)baud, tx, rx);
        return ESP_OK;
    }

    /* 2) 没存过或存的不对了，全量扫描 */
    if (scan_full()) {
        return ESP_OK;
    }

    (void)ttl_uart_set_pins(PSU_PIN_TX, PSU_PIN_RX);
    (void)ttl_uart_set_baud(PSU_BAUD_RATE);
    s_tx_gpio = PSU_PIN_TX;
    s_rx_gpio = PSU_PIN_RX;
    s_wiring_swapped = false;
    ESP_LOGW(TAG, "波特率/接法扫描全部失败，回落到 %u / TX=%d RX=%d —— 检查接线与从站地址",
             (unsigned)PSU_BAUD_RATE, PSU_PIN_TX, PSU_PIN_RX);
    return ESP_ERR_NOT_FOUND;
}

/** 通信故障时重新探测（轮询任务调用）。 */
void psu_rescan(void)
{
    ESP_LOGW(TAG, "通信持续故障，重新探测波特率与接法");
    if (scan_full()) {
        return;
    }
    /* 仍然失败：退回配置值，别把总线留在某个奇怪的波特率上 */
    (void)ttl_uart_set_pins(PSU_PIN_TX, PSU_PIN_RX);
    (void)ttl_uart_set_baud(PSU_BAUD_RATE);
    s_tx_gpio = PSU_PIN_TX;
    s_rx_gpio = PSU_PIN_RX;
    s_wiring_swapped = false;
    ESP_LOGW(TAG, "重新探测仍失败");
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

/**
 * @brief 写后回读，带 settle 与重试。
 *
 * 电源应用新设定需要时间，紧跟的读请求可能不应答；重试能吸收掉这种偶发。
 */
static esp_err_t readback_with_retry(uint16_t reg, uint16_t *value, modbus_fault_t *fault)
{
    modbus_fault_t last_fault = MODBUS_FAULT_NONE;
    for (int attempt = 0; attempt < PSU_READBACK_TRIES; attempt++) {
        vTaskDelay(pdMS_TO_TICKS(PSU_WRITE_SETTLE_MS));
        modbus_fault_t f = MODBUS_FAULT_NONE;
        if (modbus_read_holding_registers(PSU_SLAVE_ADDRESS, reg, 1, value, &f) == ESP_OK) {
            return ESP_OK;
        }
        last_fault = f;
        ESP_LOGW(TAG, "回读 0x%04X 第 %d 次失败: %s", reg, attempt + 1, modbus_fault_name(f));
        vTaskDelay(pdMS_TO_TICKS(PSU_RETRY_GAP_MS));
    }
    if (fault != NULL) {
        *fault = last_fault;
    }
    return ESP_FAIL;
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
        ESP_LOGW(TAG, "写电压失败（%s），重试一次", modbus_fault_name(fault ? *fault : MODBUS_FAULT_NONE));
        vTaskDelay(pdMS_TO_TICKS(PSU_RETRY_GAP_MS));
        err = modbus_write_single_register(PSU_SLAVE_ADDRESS, PSU_REG_VSET, raw, fault);
        if (err != ESP_OK) {
            return err;
        }
    }

    /* 回读校验：写进去和读回来必须一致，否则上层不能认为"设定成功" */
    uint16_t back = 0;
    err = readback_with_retry(PSU_REG_VSET, &back, fault);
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
        ESP_LOGW(TAG, "写电流失败（%s），重试一次", modbus_fault_name(fault ? *fault : MODBUS_FAULT_NONE));
        vTaskDelay(pdMS_TO_TICKS(PSU_RETRY_GAP_MS));
        err = modbus_write_single_register(PSU_SLAVE_ADDRESS, PSU_REG_ISET, raw, fault);
        if (err != ESP_OK) {
            return err;
        }
    }

    uint16_t back = 0;
    err = readback_with_retry(PSU_REG_ISET, &back, fault);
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

    const uint16_t want = on ? 1 : 0;
    esp_err_t err = modbus_write_single_register(PSU_SLAVE_ADDRESS, PSU_REG_ONOFF, want, fault);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "写输出开关失败（%s），重试一次", modbus_fault_name(fault ? *fault : MODBUS_FAULT_NONE));
        vTaskDelay(pdMS_TO_TICKS(PSU_RETRY_GAP_MS));
        err = modbus_write_single_register(PSU_SLAVE_ADDRESS, PSU_REG_ONOFF, want, fault);
        if (err != ESP_OK) {
            return err;
        }
    }

    /*
     * 单独回读 ONOFF 确认。
     *
     * 不依赖下一轮整体轮询：整体读 20 个寄存器时电源可能正忙而超时，那样
     * app_state 里还是旧值，上报出去 HA 的开关就会"先跳到新状态、又被旧值拉回"。
     * 这里只读 1 个寄存器，快且稳。
     */
    uint16_t back = 0;
    err = readback_with_retry(PSU_REG_ONOFF, &back, fault);
    if (err != ESP_OK) {
        return err;
    }
    if (back != want) {
        ESP_LOGE(TAG, "输出开关回读不一致: 写入 %u, 读回 %u", want, back);
        if (fault != NULL) *fault = MODBUS_FAULT_BAD_FRAME;
        return ESP_ERR_INVALID_STATE;
    }
    return ESP_OK;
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
