#ifndef POLLER_H
#define POLLER_H
#include "esp_err.h"
/** @brief 启动 Modbus 轮询任务。 */
esp_err_t poller_start(void);
#endif
