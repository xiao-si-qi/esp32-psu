#ifndef POLLER_H
#define POLLER_H
#include "esp_err.h"
/** @brief 启动 Modbus 轮询任务。 */
esp_err_t poller_start(void);

/** @brief 立刻读一次并更新 app_state（控制命令执行后调用，避免上报旧状态）。 */
void poller_refresh_now(void);
#endif
