/**
 * @file web_server.h
 * @brief 内网控制网页：状态展示 + 设定电压电流 + 输出开关 + 改密码。
 *
 * 鉴权：HTTP Basic（用户名/密码存 NVS，默认 admin/admin）。
 * 定位是"防止同一局域网内误操作"，不是对抗性安全——
 * Basic 只是 base64，明文 HTTP 下可被嗅探。要抗嗅探得配 HTTPS。
 */
#ifndef WEB_SERVER_H
#define WEB_SERVER_H

#include "esp_err.h"

/** @brief 启动 HTTP 服务（80 端口）。 */
esp_err_t web_server_start(void);

#endif /* WEB_SERVER_H */
