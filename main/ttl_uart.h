/**
 * @file ttl_uart.h
 * @brief 3.3V TTL 串口收发（无方向控制脚，与 RS485 的区别只有这一点）。
 *
 * 只负责"字节进、字节出"；组帧、CRC、超时判定在 modbus_rtu 层。
 * 每次收发持锁，保证多任务下报文不交错。
 */
#ifndef TTL_UART_H
#define TTL_UART_H

#include <stddef.h>
#include <stdint.h>

#include "esp_err.h"

esp_err_t ttl_uart_init(void);

/**
 * @brief 一次一问一答：发 tx，收 rx。
 *
 * 首字节最多等 timeout_ms；后续字节按"字符间空闲"判定帧结束
 * （9600bps 下 3.5 字符 ≈ 4ms，取 5ms）。
 */
esp_err_t ttl_uart_exchange(const uint8_t *tx, size_t tx_len,
                            uint8_t *rx, size_t rx_capacity, size_t *rx_len,
                            uint32_t timeout_ms);

/**
 * @brief 运行时重新绑定 TX/RX 引脚。
 *
 * 用来在启动时自动纠正"TX/RX 接反"：先按配置接法试，读不通再把两个脚
 * 对调重试。UART 驱动允许运行时改脚，不需要重装驱动。
 */
esp_err_t ttl_uart_set_pins(int tx_gpio, int rx_gpio);

/** @brief 运行时改波特率（自动扫描用），会重配 UART 参数。 */
esp_err_t ttl_uart_set_baud(uint32_t baud);

/** @brief 当前波特率。 */
uint32_t ttl_uart_baud(void);

/** @brief 丢掉接收缓冲里可能残留的字节（切换波特率后必须调用）。 */
void ttl_uart_flush(void);

#endif /* TTL_UART_H */
