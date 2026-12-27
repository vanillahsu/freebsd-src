/*-
 * SPDX-License-Identifier: BSD-2-Clause
 *
 * Copyright (c) 2026 The freebsd-rpi-bt authors
 *
 * Redistribution and use in source and binary forms, with or without
 * modification, are permitted provided that the following conditions
 * are met:
 * 1. Redistributions of source code must retain the above copyright
 *    notice, this list of conditions and the following disclaimer.
 * 2. Redistributions in binary form must reproduce the above copyright
 *    notice, this list of conditions and the following disclaimer in the
 *    documentation and/or other materials provided with the distribution.
 *
 * THIS SOFTWARE IS PROVIDED BY THE AUTHORS AND CONTRIBUTORS ``AS IS'' AND
 * ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE
 * IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR PURPOSE
 * ARE DISCLAIMED.  IN NO EVENT SHALL THE AUTHORS OR CONTRIBUTORS BE LIABLE
 * FOR ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL, EXEMPLARY, OR CONSEQUENTIAL
 * DAMAGES (INCLUDING, BUT NOT LIMITED TO, PROCUREMENT OF SUBSTITUTE GOODS
 * OR SERVICES; LOSS OF USE, DATA, OR PROFITS; OR BUSINESS INTERRUPTION)
 * HOWEVER CAUSED AND ON ANY THEORY OF LIABILITY, WHETHER IN CONTRACT, STRICT
 * LIABILITY, OR TORT (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY
 * OUT OF THE USE OF THIS SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF
 * SUCH DAMAGE.
 */

/*
 * What the tools ask the board: its serial number and the radio's address
 * from the device tree, and the baud clock of the UART.
 */

#ifndef BTBOARD_H
#define BTBOARD_H

#include <stddef.h>
#include <stdint.h>

#include "btaddr.h"

/* Speed the radio starts at; a higher one needs a UART baud clock. */
#define BT_START_SPEED	115200

/* The radio's node: a child of the UART it is wired to. */
#define BT_OFW_NODE	"/soc/serial@7d50c000/bluetooth"

/* Longest serial text btBoardSerial can return, with the NUL. */
#define BT_SERIAL_MAX	64

/* The board serial (hw.fdt.serial-number); 0, or -1 when there is none. */
int btBoardSerial(char *out, size_t outLen);

/*
 * The address the firmware gives the radio: local-bd-address of
 * BT_OFW_NODE, least significant byte first.  0, or -1 when the node or the
 * property is missing or holds a placeholder (btAddrIsDefault).
 */
int btBoardAddress(struct btAddr *a);

/*
 * The unit of a UART tty: 0 for /dev/cuau0 and /dev/ttyu0 (any directory,
 * "cuau0" alone too), 3 for cuau3; -1 for anything else.
 */
int btTtyUnit(const char *path);

/*
 * The baud clock of a tty, dev.uart.N.rclk; 0 and the value, or -1 when the
 * tty or the value is unknown.
 */
int btUartRclk(const char *path, unsigned long *rclk);

/* 1 if speed cannot be set because the UART has no baud clock (rclk 0). */
int btSpeedNeedsClock(uint32_t speed, unsigned long rclk);

#endif /* BTBOARD_H */
