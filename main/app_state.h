/**
 * @file app_state.h
 * @brief 全局状态中枢：所有跨任务共享的电源状态收敛到这里。
 *
 * 读：app_state_snapshot() 一次取一致快照；写：各 setter 内部加锁。
 * 任何模块不得再自行定义跨任务共享的全局变量。
 */
#ifndef APP_STATE_H
#define APP_STATE_H

#include <stdbool.h>
#include <stdint.h>

#include "esp_err.h"

typedef struct {
    /* 网络 */
    bool  wifi_connected;
    bool  mqtt_connected;
    char  ip_addr[16];
    int   rssi_dbm;

    /* 通信 */
    bool     comm_fail;          /* Modbus 连续失败 */
    uint16_t comm_fail_count;
    bool     psu_present;        /* 是否读到过合法应答 */

    /* 设定值（来自寄存器回读，不是本地缓存） */
    float v_set;
    float i_set;

    /* 实测输出 */
    float v_out;
    float i_out;
    float power;
    float v_in;

    /* 累计电量 */
    uint32_t ah_mah;             /* 32 位拼接后，单位 mAh */
    uint32_t wh_mwh;             /* 单位 mWh */
    uint32_t out_seconds;        /* 本次输出时长（H*3600+M*60+S） */

    /* 温度 */
    float t_in;
    float t_ex;

    /* 状态位 */
    bool     output_on;          /* ONOFF */
    bool     cc_mode;            /* CVCC：false=CV, true=CC */
    uint16_t protect;            /* 0=正常，1..10 见文档 */
    bool     key_locked;         /* LOCK */

    char last_event[32];
} app_state_t;

esp_err_t app_state_init(void);
void      app_state_snapshot(app_state_t *out);

void app_state_set_wifi(bool connected);
void app_state_set_ip(const char *ip_addr);
void app_state_set_mqtt(bool connected);
void app_state_set_rssi(int rssi_dbm);
void app_state_set_comm_fail(bool failed, uint16_t count);
void app_state_set_present(bool present);
void app_state_set_last_event(const char *event);

/** @brief 一次写入一批 Modbus 读到的原始量（已换算成物理量）。 */
typedef struct {
    float    v_set;
    float    i_set;
    float    v_out;
    float    i_out;
    float    power;
    float    v_in;
    uint32_t ah_mah;
    uint32_t wh_mwh;
    uint32_t out_seconds;
    float    t_in;
    float    t_ex;
    bool     output_on;
    bool     cc_mode;
    uint16_t protect;
} app_state_psu_t;

void app_state_set_psu(const app_state_psu_t *psu);

/**
 * @brief 只更新输出开关。
 *
 * 控制命令写入后立刻回读确认，结果直接落在这里，避免"上报的还是上一轮旧值"。
 */
void app_state_set_output(bool on);

/** @brief 只更新设定值（回读确认过的）。 */
void app_state_set_setpoints(float v_set, float i_set);

/* 便捷访问器（内部同样加锁） */
bool app_state_wifi_connected(void);
bool app_state_mqtt_connected(void);
bool app_state_comm_failed(void);
bool app_state_output_on(void);

#endif /* APP_STATE_H */
