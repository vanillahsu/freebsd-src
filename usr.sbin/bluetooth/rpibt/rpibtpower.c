/*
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
 * THIS SOFTWARE IS PROVIDED BY THE AUTHOR AND CONTRIBUTORS ``AS IS'' AND
 * ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE
 * IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR PURPOSE
 * ARE DISCLAIMED.  IN NO EVENT SHALL THE AUTHOR OR CONTRIBUTORS BE LIABLE
 * FOR ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL, EXEMPLARY, OR CONSEQUENTIAL
 * DAMAGES (INCLUDING, BUT NOT LIMITED TO, PROCUREMENT OF SUBSTITUTE GOODS
 * OR SERVICES; LOSS OF USE, DATA, OR PROFITS; OR BUSINESS INTERRUPTION)
 * HOWEVER CAUSED AND ON ANY THEORY OF LIABILITY, WHETHER IN CONTRACT, STRICT
 * LIABILITY, OR TORT (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY
 * OUT OF THE USE OF THIS SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF
 * SUCH DAMAGE.
 */

/*
 * rpibtpower: switch the power line of the on-board Bluetooth radio.
 *
 *   rpibtpower -f /dev/gpiocN -p pin -t tty [-w ms] on | cycle
 *   rpibtpower -f /dev/gpiocN -p pin off | status
 *
 * The line is active high (high = radio on).  On the Pi 5 it is pin 29 of
 * the "BCM2712 GPIO controller" gpio@7d508500.  Neither the controller nor
 * the pin has a default: the same numbers on another controller are other
 * lines, such as the power of the USB ports.
 *
 * Off is always the power line as an output driven low.
 *
 * -t names the radio's own tty, whose UART block owns the RTS pad.  The
 * radio (CYW43455) answers only if RTS is inactive while it powers up and
 * asserted afterwards, and closing the tty drops RTS, so the tty is kept
 * open for RTS_HOLD_MS more (docs/pi5.md).
 */

#include <sys/types.h>
#include <sys/ioctl.h>

#include <err.h>
#include <fcntl.h>
#include <libgpio.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sysexits.h>
#include <termios.h>
#include <unistd.h>

#include "btwait.h"

/* Wait, from docs/chip.md "Power low, then high"; the settle wait is -w (btwait.h). */
#define	POWER_LOW_MS		100	/* radio held in reset at least this long */

/*
 * The radio needs RTS asserted for a while after it powers up before it
 * tolerates losing it: 0 ms fails, 300 ms passes (docs/pi5.md).
 */
#define	RTS_HOLD_MS		500

/* What the command line asked for. */
struct options {
	const char	*device;	/* controller of the power line */
	long		pin;		/* power line pin on `device` */
	unsigned	settleMs;	/* -w: wait after the line goes high */
	const char	*tty;		/* -t: the radio's tty, or NULL */
};

/* Print the usage line and exit. */
static void
usage(void)
{

	fprintf(stderr, "usage: rpibtpower -f /dev/gpiocN -p pin -t tty "
	    "[-w ms] on|cycle\n"
	    "       rpibtpower -f /dev/gpiocN -p pin off|status\n");
	exit(EX_USAGE);
}

/* Parse a pin number: a decimal 0..4095; exits with a usage error otherwise. */
static long
parsePin(const char *text)
{
	char *end;
	long value;

	value = strtol(text, &end, 10);
	if (*text == '\0' || *end != '\0' || value < 0 || value > 4095)
		errx(EX_USAGE, "-p: not a pin number: %s", text);
	return (value);
}

/* Sleep for the given number of milliseconds. */
static void
sleepMs(unsigned ms)
{

	usleep(ms * 1000u);
}

/*
 * Drive the power line to a level or exit naming the stage.  The level is
 * preset together with the direction, so that the line does not start from
 * an old level; a controller without presets gets it from the second call.
 */
static void
setPower(const struct options *o, gpio_handle_t handle, int high)
{
	gpio_config_t cfg;

	memset(&cfg, 0, sizeof(cfg));
	cfg.g_pin = (gpio_pin_t)o->pin;
	cfg.g_flags = GPIO_PIN_OUTPUT |
	    (high ? GPIO_PIN_PRESET_HIGH : GPIO_PIN_PRESET_LOW);
	if (gpio_pin_set_flags(handle, &cfg) < 0 ||
	    gpio_pin_set(handle, cfg.g_pin, high ? GPIO_VALUE_HIGH :
	    GPIO_VALUE_LOW) < 0)
		err(EX_IOERR, "stage power %s: pin %ld on %s",
		    high ? "high" : "low", o->pin, o->device);
}

/* Assert or clear RTS on the open tty, or exit. */
static void
setRts(const struct options *o, int fd, int assert)
{
	int bits = TIOCM_RTS;

	if (ioctl(fd, assert ? TIOCMBIS : TIOCMBIC, &bits) < 0)
		err(EX_IOERR, "stage rts line on %s", o->tty);
}

/*
 * Power the radio: RTS inactive, the line high, the settle wait, RTS
 * asserted and held.
 */
static void
powerOn(const struct options *o, gpio_handle_t handle)
{
	int fd;

	fd = open(o->tty, O_RDWR | O_NONBLOCK | O_NOCTTY);
	if (fd < 0)
		err(EX_IOERR, "stage rts line: open %s", o->tty);
	setRts(o, fd, 0);
	setPower(o, handle, 1);
	sleepMs(o->settleMs);
	setRts(o, fd, 1);
	sleepMs(RTS_HOLD_MS);
	close(fd);
}

/*
 * Print the level of the power line, 0 or 1.  Returns 0 when the pin is an
 * output, 1 with a warning when it is not: the radio's state is then
 * undefined.
 */
static int
powerStatus(const struct options *o, gpio_handle_t handle)
{
	gpio_config_t cfg;
	gpio_value_t value;

	memset(&cfg, 0, sizeof(cfg));
	cfg.g_pin = (gpio_pin_t)o->pin;
	if (gpio_pin_config(handle, &cfg) < 0 ||
	    (value = gpio_pin_get(handle, cfg.g_pin)) == GPIO_VALUE_INVALID)
		err(EX_IOERR, "stage status: pin %ld on %s", o->pin,
		    o->device);
	printf("%d\n", value == GPIO_VALUE_HIGH ? 1 : 0);
	if ((cfg.g_flags & GPIO_PIN_OUTPUT) != 0)
		return (0);
	fflush(stdout);
	warnx("pin %ld on %s is not an output: radio state undefined; "
	    "\"off\" drives it low", o->pin, o->device);
	return (1);
}

int
main(int argc, char **argv)
{
	struct options o = { NULL, -1, BT_WAIT_POWER_MS, NULL };
	gpio_handle_t handle;
	const char *cmd;
	int ch, cycle, off, rc, status;

	while ((ch = getopt(argc, argv, "f:p:t:w:")) != -1) {
		switch (ch) {
		case 'f':
			o.device = optarg;
			break;
		case 'p':
			o.pin = parsePin(optarg);
			break;
		case 't':
			o.tty = optarg;
			break;
		case 'w':
			if (btParseWaitMs(optarg, &o.settleMs) != 0)
				errx(EX_USAGE, "bad wait '%s': 0 to %u ms",
				    optarg, (unsigned)BT_WAIT_MAX_MS);
			break;
		default:
			usage();
		}
	}
	argc -= optind;
	argv += optind;
	if (o.device == NULL || o.pin < 0 || argc != 1)
		usage();
	cmd = argv[0];
	cycle = strcmp(cmd, "cycle") == 0;
	off = strcmp(cmd, "off") == 0;
	status = strcmp(cmd, "status") == 0;
	if (!off && !status && ((!cycle && strcmp(cmd, "on") != 0) ||
	    o.tty == NULL))
		usage();

	handle = gpio_open_device(o.device);
	if (handle == GPIO_INVALID_HANDLE)
		err(EX_OSERR, "stage open: %s", o.device);
	rc = 0;
	if (status)
		rc = powerStatus(&o, handle);
	else {
		if (off || cycle)
			setPower(&o, handle, 0);
		if (cycle)
			sleepMs(POWER_LOW_MS);
		if (!off)
			powerOn(&o, handle);
	}
	gpio_close(handle);
	return (rc);
}
