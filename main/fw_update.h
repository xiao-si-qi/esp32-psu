/**
 * @file fw_update.h
 * @brief 固件版本检查：给 HA 的 update 实体提供"最新版本"和"下载地址"。
 *
 * 与 ota_remote 的分工：
 *   fw_update  —— 只查版本，不发版（查到就上报，等用户点"安装"）
 *   ota_remote —— 真正下载、写入非活动分区、切启动分区并重启
 *
 * 版本发现走 GitHub 的 `/releases/latest` 重定向：
 *   GET https://github.com/<repo>/releases/latest
 *   -> 302 Location: https://github.com/<repo>/releases/tag/v0.1.6
 * 从 Location 末段取 tag，再按命名规则拼资源地址。
 * 比解析 releases API 的 JSON 省得多——那份 JSON 带发布说明，动辄几 KB，
 * ESP32 上很容易读到一半被截断，反而拿不到 assets 里的下载链接。
 */
#ifndef FW_UPDATE_H
#define FW_UPDATE_H

#include <stdbool.h>

#include "esp_err.h"

/** @brief 启动版本检查任务（先等网络与 SNTP，之后按间隔周期性检查）。 */
esp_err_t fw_update_start(void);

/** @brief 立即检查一次（供 MQTT 命令或网页触发）。 */
void fw_update_check_now(void);

/** @brief 已知的最新版本号（未检查过时等于当前版本）。 */
const char *fw_update_latest(void);

/** @brief 最新版本的下载地址（无新版本时为空串）。 */
const char *fw_update_url(void);

/** @brief 是否存在比当前更新的版本。 */
bool fw_update_available(void);

/**
 * @brief 由外部告知"最新版本"（HA 自动化 / Switchyard 插件注入）。
 *
 * @param latest 最新版本号，如 "0.2.1"
 * @param url    对应固件地址；为空时按命名规则自动拼
 */
void fw_update_set_latest(const char *latest, const char *url);

/** @brief 把当前已知的版本信息重新发布一次（MQTT 重连后补发）。 */
void fw_update_publish_state(void);

#endif /* FW_UPDATE_H */
