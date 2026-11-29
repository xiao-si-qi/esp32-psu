/**
 * @file leds.h
 * @brief 指示灯的唯一所有者：状态灯（心跳/故障）+ MQTT 活动灯。
 *
 * GPIO 只由本模块操作；MQTT 侧通过 leds_notify_mqtt_activity() 上报
 * “有收发”这一事件即可，不直接碰引脚。
 */
#ifndef LEDS_H
#define LEDS_H

#include "esp_err.h"

esp_err_t leds_init(void);
esp_err_t leds_start(void);

/** @brief 上报一次 MQTT 收发活动（点亮活动灯 LED_MQTT_ACTIVITY_MS）。 */
void leds_notify_mqtt_activity(void);

#endif /* LEDS_H */
