/**
 * @file mqtt_manager.h
 * @brief MQTT 连接、Home Assistant 自动发现与状态上报。
 *
 * 同时支持明文 mqtt:// 与加密 mqtts://，传输方式由配置的 URI 决定：
 *   - mqtt://   直接连接
 *   - mqtts://  先等 SNTP 对时完成（否则证书校验必失败），再建立 TLS
 *
 * 分工（与 switchyard v0.3 一致）：
 *   - HA 实体由**设备自己**发 MQTT Discovery，插件不在实体注册路径上
 *   - HA 能表达的控制走 <prefix>/ha/<对象>/set
 *   - 只有插件独有的能力（固件分发、取日志）走 <prefix>/cmd
 */
#ifndef MQTT_MANAGER_H
#define MQTT_MANAGER_H

#include <stdbool.h>

#include "esp_err.h"

/** @brief 在 main 中调用一次：创建连接监督任务（不发起连接）。 */
esp_err_t mqtt_manager_init(void);

/** @brief 请求建立连接（幂等）。Wi-Fi 拿到 IP 后调用。 */
esp_err_t mqtt_manager_start(void);

/** @brief 重新载入配置并重连（改完 mqtt_settings 后调用）。 */
esp_err_t mqtt_manager_restart(void);

/** @brief 全量上报一次状态（连接建立、或命令要求时调用）。 */
void mqtt_publish_status(void);

/**
 * @brief 状态有变化时上报（轮询任务每次读完后调用）。
 *
 * 内部按 PSU_PUBLISH_MIN_INTERVAL_MS 限流，并保证无变化时每
 * PSU_FORCE_PUBLISH_MS 也至少发一次（HA 用来判断在线/刷新）。
 */
void mqtt_publish_status_if_changed(void);

/** @brief 上报一条事件（非 retained）。 */
void mqtt_publish_event(const char *event);

/** @brief 上报一条错误摘要（retained，1 条/分钟限流）。 */
void mqtt_publish_diag(const char *text);

/**
 * @brief 发布固件版本信息（retained），供 HA 的 update 实体读取。
 *
 * 由 fw_update 模块构造 JSON 后调用；内容形如
 *   {"installed":"0.1.6","latest":"0.1.7","url":"...","available":true}
 */
void mqtt_publish_fw_update(const char *json);

#endif /* MQTT_MANAGER_H */
