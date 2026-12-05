/**
 * @file leds.h
 * @brief 板载 LED（GPIO8，低电平点亮）的状态指示。
 *
 * 板子只有一颗灯，所以用闪烁图案表达 Wi-Fi / MQTT 的连接状态，
 * 图案定义见 leds.c 顶部注释。
 */
#ifndef LEDS_H
#define LEDS_H

#include "esp_err.h"

esp_err_t leds_init(void);
esp_err_t leds_start(void);

/** @brief 保留接口：单灯方案下不再单独指示 MQTT 收发活动。 */
void leds_notify_mqtt_activity(void);

#endif /* LEDS_H */
