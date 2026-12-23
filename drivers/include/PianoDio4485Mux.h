// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include <stdint.h>
#include <stdbool.h>
#ifdef __cplusplus
extern "C" {
#endif
/* Thread-safe DIO4485 (FSA4480 @ 0x42, i2c@a8c000 / gpio44-45) DP Alt-Mode & USB-C switch control.
 * orientation: 0=unknown/normal, 1=CC1(normal), 2=CC2(reverse).
 * Safe by default: if piano-dp-mux=1 is not enabled or SC8541 pump session is active, refuses with -EBUSY/-EPERM.
 * Returns 0 on success (including unchanged state short-circuit), negative errno on I2C/lock failure (rolling back to USB-only 0x04=0x98, 0x05=0x18). */
int piano_dio4485_set_dp_mode(bool dp, bool usb, uint8_t orientation);
#ifdef __cplusplus
}
#endif
