/*
 * Optional UART console mirror on an SPI display.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef LINKR_DISPLAY_CONSOLE_H
#define LINKR_DISPLAY_CONSOLE_H

#include <stddef.h>
#include <stdint.h>

/** Copy bytes captured from the target UART into the display's text ring. */
void linkr_display_feed(const uint8_t *data, size_t len);

/** Current bridge UART rate, for the panel's status line. */
uint32_t linkr_display_uart_baudrate(void);

#endif /* LINKR_DISPLAY_CONSOLE_H */
