/*-
 * SPDX-License-Identifier: BSD-2-Clause
 *
 * Diagnostic and readout utility for Seeed reTerminal (CM4) onboard I2C1
 * sensors using FreeBSD /dev/iic1 (I2CRDWR).
 *
 * Supported sensors:
 *   - LTR-303ALS-01 ambient light sensor (0x29)
 *   - LIS3DHTR / LIS331DLH 3-axis accelerometer (0x19)
 */

#include <sys/types.h>
#include <sys/ioctl.h>

#include <stdint.h>

#include <dev/iicbus/iic.h>

#include <err.h>
#include <errno.h>
#include <fcntl.h>
#include <getopt.h>
#include <limits.h>
#include <signal.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#define	DEFAULT_I2C_DEV		"/dev/iic1"
#define	WATCH_DEFAULT_MS	500L
#define	WATCH_MIN_MS		50L

/* LTR-303ALS-01 (ambient light sensor) */
#define	LTR303_ADDR		0x29
#define	LTR303_ALS_CONTR	0x80
#define	LTR303_ALS_MEAS_RATE	0x85
#define	LTR303_PART_ID		0x86
#define	LTR303_MANUFAC_ID	0x87
#define	LTR303_ALS_DATA_CH1_0	0x88
#define	LTR303_ALS_STATUS	0x8c

#define	LTR303_CONTR_ACTIVE	0x01
#define	LTR303_STATUS_DATA_NEW	0x04
#define	LTR303_STATUS_INVALID	0x80
#define	LTR303_PART_ID_EXPECT	0xa0
#define	LTR303_MANUFAC_EXPECT	0x05

/* LIS3DHTR / LIS331DLH (3-axis accelerometer) */
#define	LIS_ADDR		0x19
#define	LIS_WHO_AM_I		0x0f
#define	LIS_CTRL_REG1		0x20
#define	LIS_CTRL_REG4		0x23
#define	LIS_OUT_X_L		0x28
#define	LIS_AUTO_INC		0x80

#define	LIS3DH_WHO_AM_I_VAL	0x33
#define	LIS331DLH_WHO_AM_I_VAL	0x32

#define	LIS3DH_CTRL1_NORMAL	0x57	/* 100 Hz, normal mode, X/Y/Z on */
#define	LIS331DLH_CTRL1_NORMAL	0x27	/* 50 Hz, normal mode, X/Y/Z on */

struct scan_entry {
	uint8_t		addr;
	const char	*desc;
};

static const struct scan_entry reterminal_i2c1_addrs[] = {
	{ 0x19, "LIS3DHTR / LIS331DLH accelerometer" },
	{ 0x20, "GPIO expander" },
	{ 0x29, "LTR-303ALS-01 ambient light sensor" },
	{ 0x45, "MCU / display controller" },
	{ 0x56, "Backlight / EEPROM" },
	{ 0x5d, "Goodix touchscreen (primary)" },
	{ 0x14, "Goodix touchscreen (alt)" },
};

static volatile sig_atomic_t stop;

static void
handle_signal(int sig)
{
	(void)sig;
	stop = 1;
}

static int
install_signal_handlers(void)
{
	struct sigaction sa;

	memset(&sa, 0, sizeof(sa));
	sa.sa_handler = handle_signal;
	sigemptyset(&sa.sa_mask);
	sa.sa_flags = 0;

	if (sigaction(SIGINT, &sa, NULL) == -1 ||
	    sigaction(SIGTERM, &sa, NULL) == -1)
		return (-1);
	return (0);
}

static void
sleep_ms(long ms)
{
	struct timespec ts;

	ts.tv_sec = ms / 1000L;
	ts.tv_nsec = (ms % 1000L) * 1000000L;
	(void)nanosleep(&ts, NULL);
}

static long
parse_watch_ms(const char *s)
{
	char *end = NULL;
	long val;

	errno = 0;
	val = strtol(s, &end, 10);
	if (errno != 0 || end == s || *end != '\0')
		errx(1, "invalid watch interval: %s", s);
	if (val < WATCH_MIN_MS)
		errx(1, "watch interval must be >= %ld ms", WATCH_MIN_MS);
	return (val);
}

struct ltr303_reading {
	uint16_t	ch0;
	uint16_t	ch1;
	double		gain;
	double		int_t;
	double		lux;
	uint8_t		status;
};

struct lis_reading {
	int16_t		rx;
	int16_t		ry;
	int16_t		rz;
	int		x_mg;
	int		y_mg;
	int		z_mg;
	const char	*name;
	const char	*orient;
};

static int
i2c_probe_addr(int fd, uint8_t addr)
{
	uint8_t dummy = 0;
	struct iic_msg msg = {
		.slave = (uint16_t)((addr << 1) | IIC_M_RD),
		.flags = IIC_M_RD,
		.len = 1,
		.buf = &dummy,
	};
	struct iic_rdwr_data data = {
		.msgs = &msg,
		.nmsgs = 1,
	};

	if (ioctl(fd, I2CRDWR, &data) == -1)
		return (-1);
	return (0);
}

static int
i2c_read_regs(int fd, uint8_t addr, uint8_t reg, uint8_t *buf, uint16_t len)
{
	struct iic_msg msgs[2] = {
		{
			.slave = (uint16_t)(addr << 1),
			.flags = IIC_M_WR,
			.len = 1,
			.buf = &reg,
		},
		{
			.slave = (uint16_t)((addr << 1) | IIC_M_RD),
			.flags = IIC_M_RD,
			.len = len,
			.buf = buf,
		},
	};
	struct iic_rdwr_data data = {
		.msgs = msgs,
		.nmsgs = 2,
	};

	if (ioctl(fd, I2CRDWR, &data) == -1)
		return (-1);
	return (0);
}

static int
i2c_write_reg(int fd, uint8_t addr, uint8_t reg, uint8_t val)
{
	uint8_t buf[2] = { reg, val };
	struct iic_msg msg = {
		.slave = (uint16_t)(addr << 1),
		.flags = IIC_M_WR,
		.len = sizeof(buf),
		.buf = buf,
	};
	struct iic_rdwr_data data = {
		.msgs = &msg,
		.nmsgs = 1,
	};

	if (ioctl(fd, I2CRDWR, &data) == -1)
		return (-1);
	return (0);
}

static double
ltr303_gain_factor(uint8_t contr)
{
	switch ((contr >> 2) & 0x07) {
	case 0:
		return (1.0);
	case 1:
		return (2.0);
	case 2:
		return (4.0);
	case 3:
		return (8.0);
	case 6:
		return (48.0);
	case 7:
		return (96.0);
	default:
		return (1.0);
	}
}

static double
ltr303_int_factor(uint8_t meas_rate)
{
	switch ((meas_rate >> 3) & 0x07) {
	case 0:
		return (1.0);	/* 100 ms */
	case 1:
		return (0.5);	/* 50 ms */
	case 2:
		return (2.0);	/* 200 ms */
	case 3:
		return (4.0);	/* 400 ms */
	case 4:
		return (1.5);	/* 150 ms */
	case 5:
		return (2.5);	/* 250 ms */
	case 6:
		return (3.0);	/* 300 ms */
	case 7:
		return (3.5);	/* 350 ms */
	default:
		return (1.0);
	}
}

static double
ltr303_calc_lux(uint16_t ch0, uint16_t ch1, double gain, double int_t)
{
	double sum = (double)ch0 + (double)ch1;
	double ratio, lux;

	if (sum <= 0.0)
		return (0.0);

	ratio = (double)ch1 / sum;
	if (ratio < 0.45)
		lux = (1.7743 * ch0 + 1.1059 * ch1) / (gain * int_t);
	else if (ratio < 0.64)
		lux = (4.2785 * ch0 - 1.9548 * ch1) / (gain * int_t);
	else if (ratio < 0.85)
		lux = (0.5926 * ch0 + 0.1185 * ch1) / (gain * int_t);
	else
		lux = 0.0;

	return (lux < 0.0 ? 0.0 : lux);
}

static int
read_ltr303(int fd, bool probe_only, bool quiet, struct ltr303_reading *out)
{
	uint8_t part_id = 0, man_id = 0, contr = 0, meas_rate = 0, status = 0;
	uint8_t raw[4];
	int i;

	if (i2c_read_regs(fd, LTR303_ADDR, LTR303_PART_ID, &part_id, 1) == -1) {
		if (!quiet)
			printf("LTR-303ALS-01 (0x%02x): not responding (%s)\n",
			    LTR303_ADDR, strerror(errno));
		return (-1);
	}
	if (i2c_read_regs(fd, LTR303_ADDR, LTR303_MANUFAC_ID, &man_id, 1) == -1 ||
	    i2c_read_regs(fd, LTR303_ADDR, LTR303_ALS_CONTR, &contr, 1) == -1) {
		if (!quiet)
			printf("LTR-303ALS-01 (0x%02x): read failed (%s)\n",
			    LTR303_ADDR, strerror(errno));
		return (-1);
	}

	if (probe_only) {
		printf("LTR-303ALS-01 (0x%02x): PART_ID=0x%02x%s MANUFAC_ID=0x%02x%s ALS_CONTR=0x%02x (%s)\n",
		    LTR303_ADDR,
		    part_id, part_id == LTR303_PART_ID_EXPECT ? "" : " (unexpected)",
		    man_id, man_id == LTR303_MANUFAC_EXPECT ? "" : " (unexpected)",
		    contr, (contr & LTR303_CONTR_ACTIVE) ? "active" : "standby");
		return (0);
	}

	/* Enable active mode if not already active. */
	if ((contr & LTR303_CONTR_ACTIVE) == 0) {
		if (i2c_write_reg(fd, LTR303_ADDR, LTR303_ALS_CONTR,
		    LTR303_CONTR_ACTIVE) == -1) {
			if (!quiet)
				printf("LTR-303ALS-01 (0x%02x): enable failed (%s)\n",
				    LTR303_ADDR, strerror(errno));
			return (-1);
		}
		contr = LTR303_CONTR_ACTIVE;
		/* Wait for first integration cycle (up to ~600 ms). */
		for (i = 0; i < 12; i++) {
			usleep(50000);
			if (i2c_read_regs(fd, LTR303_ADDR, LTR303_ALS_STATUS,
			    &status, 1) == 0 &&
			    (status & LTR303_STATUS_DATA_NEW) != 0)
				break;
		}
	}

	if (i2c_read_regs(fd, LTR303_ADDR, LTR303_ALS_MEAS_RATE, &meas_rate, 1) == -1)
		meas_rate = 0x03;	/* Datasheet default: 100 ms / 500 ms */
	(void)i2c_read_regs(fd, LTR303_ADDR, LTR303_ALS_STATUS, &status, 1);

	if (i2c_read_regs(fd, LTR303_ADDR, LTR303_ALS_DATA_CH1_0, raw,
	    sizeof(raw)) == -1) {
		if (!quiet)
			printf("LTR-303ALS-01 (0x%02x): data read failed (%s)\n",
			    LTR303_ADDR, strerror(errno));
		return (-1);
	}

	out->ch1 = (uint16_t)(raw[0] | ((uint16_t)raw[1] << 8));
	out->ch0 = (uint16_t)(raw[2] | ((uint16_t)raw[3] << 8));
	out->gain = ltr303_gain_factor(contr);
	out->int_t = ltr303_int_factor(meas_rate);
	out->lux = ltr303_calc_lux(out->ch0, out->ch1, out->gain, out->int_t);
	out->status = status;

	if (!quiet)
		printf("LTR-303ALS-01 (0x%02x): CH0=%u CH1=%u gain=%.0fx int=%.1fx lux=%.2f%s\n",
		    LTR303_ADDR, out->ch0, out->ch1, out->gain, out->int_t,
		    out->lux,
		    (out->status & LTR303_STATUS_INVALID) ? " [invalid]" : "");
	return (0);
}

static int
lis_scale_mg(int16_t raw, uint8_t who_am_i, uint8_t ctrl4)
{
	uint8_t fs = (ctrl4 >> 4) & 0x03;
	bool hr = (ctrl4 & 0x08) != 0;
	int shift, mg_per_lsb;

	if (who_am_i == LIS331DLH_WHO_AM_I_VAL) {
		/* LIS331DLH: 12-bit left-justified */
		shift = 4;
		switch (fs) {
		case 0:
			mg_per_lsb = 1;		/* +-2g */
			break;
		case 1:
			mg_per_lsb = 2;		/* +-4g */
			break;
		default:
			mg_per_lsb = 4;		/* +-8g */
			break;
		}
	} else if (hr) {
		/* LIS3DH high-resolution mode: 12-bit left-justified */
		shift = 4;
		switch (fs) {
		case 0:
			mg_per_lsb = 1;		/* +-2g */
			break;
		case 1:
			mg_per_lsb = 2;		/* +-4g */
			break;
		case 2:
			mg_per_lsb = 4;		/* +-8g */
			break;
		default:
			mg_per_lsb = 12;	/* +-16g */
			break;
		}
	} else {
		/* LIS3DH normal mode: 10-bit left-justified */
		shift = 6;
		switch (fs) {
		case 0:
			mg_per_lsb = 4;		/* +-2g */
			break;
		case 1:
			mg_per_lsb = 8;		/* +-4g */
			break;
		case 2:
			mg_per_lsb = 16;	/* +-8g */
			break;
		default:
			mg_per_lsb = 48;	/* +-16g */
			break;
		}
	}

	return ((raw >> shift) * mg_per_lsb);
}

static const char *
lis_orientation(int x_mg, int y_mg, int z_mg)
{
	int ax = abs(x_mg);
	int ay = abs(y_mg);
	int az = abs(z_mg);

	if (az >= ax && az >= ay)
		return (z_mg >= 0 ? "flat-up" : "flat-down");
	if (ay >= ax)
		return (y_mg >= 0 ? "portrait" : "portrait-inverted");
	return (x_mg >= 0 ? "landscape" : "landscape-inverted");
}

static int
read_lis(int fd, bool probe_only, bool quiet, struct lis_reading *out)
{
	uint8_t who_am_i = 0, ctrl1 = 0, ctrl4 = 0;
	uint8_t raw[6];
	uint8_t enable_val;

	if (i2c_read_regs(fd, LIS_ADDR, LIS_WHO_AM_I, &who_am_i, 1) == -1) {
		if (!quiet)
			printf("LIS3xx (0x%02x): not responding (%s)\n",
			    LIS_ADDR, strerror(errno));
		return (-1);
	}

	if (who_am_i == LIS3DH_WHO_AM_I_VAL) {
		out->name = "LIS3DHTR";
		enable_val = LIS3DH_CTRL1_NORMAL;
	} else if (who_am_i == LIS331DLH_WHO_AM_I_VAL) {
		out->name = "LIS331DLH";
		enable_val = LIS331DLH_CTRL1_NORMAL;
	} else {
		out->name = "LIS3xx (unknown)";
		enable_val = LIS3DH_CTRL1_NORMAL;
	}

	if (i2c_read_regs(fd, LIS_ADDR, LIS_CTRL_REG1, &ctrl1, 1) == -1) {
		if (!quiet)
			printf("%s (0x%02x): CTRL_REG1 read failed (%s)\n",
			    out->name, LIS_ADDR, strerror(errno));
		return (-1);
	}

	if (probe_only) {
		printf("%s (0x%02x): WHO_AM_I=0x%02x CTRL_REG1=0x%02x\n",
		    out->name, LIS_ADDR, who_am_i, ctrl1);
		return (0);
	}

	/* Ensure active mode (PM/ODR != 0) and X/Y/Z axes enabled. */
	if ((ctrl1 & 0x07) != 0x07 ||
	    (ctrl1 & (who_am_i == LIS331DLH_WHO_AM_I_VAL ? 0xe0 : 0xf0)) == 0) {
		if (i2c_write_reg(fd, LIS_ADDR, LIS_CTRL_REG1,
		    enable_val) == -1) {
			if (!quiet)
				printf("%s (0x%02x): enable failed (%s)\n",
				    out->name, LIS_ADDR, strerror(errno));
			return (-1);
		}
		usleep(20000);
	}

	if (i2c_read_regs(fd, LIS_ADDR, LIS_CTRL_REG4, &ctrl4, 1) == -1)
		ctrl4 = 0;

	if (i2c_read_regs(fd, LIS_ADDR, (uint8_t)(LIS_OUT_X_L | LIS_AUTO_INC),
	    raw, sizeof(raw)) == -1) {
		if (!quiet)
			printf("%s (0x%02x): data read failed (%s)\n",
			    out->name, LIS_ADDR, strerror(errno));
		return (-1);
	}

	out->rx = (int16_t)(raw[0] | ((uint16_t)raw[1] << 8));
	out->ry = (int16_t)(raw[2] | ((uint16_t)raw[3] << 8));
	out->rz = (int16_t)(raw[4] | ((uint16_t)raw[5] << 8));

	out->x_mg = lis_scale_mg(out->rx, who_am_i, ctrl4);
	out->y_mg = lis_scale_mg(out->ry, who_am_i, ctrl4);
	out->z_mg = lis_scale_mg(out->rz, who_am_i, ctrl4);
	out->orient = lis_orientation(out->x_mg, out->y_mg, out->z_mg);

	if (!quiet)
		printf("%s (0x%02x): raw=(%d, %d, %d) mg=(%d, %d, %d) orientation=%s\n",
		    out->name, LIS_ADDR, out->rx, out->ry, out->rz,
		    out->x_mg, out->y_mg, out->z_mg, out->orient);
	return (0);
}

static int
read_sensors(int fd, bool probe_only, bool quiet)
{
	struct ltr303_reading ltr;
	struct lis_reading lis;
	int ltr_rc, lis_rc;

	memset(&ltr, 0, sizeof(ltr));
	memset(&lis, 0, sizeof(lis));

	ltr_rc = read_ltr303(fd, probe_only, quiet, &ltr);
	lis_rc = read_lis(fd, probe_only, quiet, &lis);

	if (quiet && !probe_only) {
		if (ltr_rc == 0)
			printf("lux=%.2f", ltr.lux);
		else
			printf("lux=NA");

		if (lis_rc == 0)
			printf(" ax_mg=%d ay_mg=%d az_mg=%d orient=%s\n",
			    lis.x_mg, lis.y_mg, lis.z_mg, lis.orient);
		else
			printf(" ax_mg=NA ay_mg=NA az_mg=NA orient=unknown\n");
	}

	fflush(stdout);
	return ((ltr_rc != 0 || lis_rc != 0) ? 1 : 0);
}

static void
do_scan(int fd, const char *dev)
{
	size_t i, found = 0;

	printf("Scanning %s for reTerminal I2C1 devices (read-only probe):\n", dev);
	for (i = 0; i < sizeof(reterminal_i2c1_addrs) /
	    sizeof(reterminal_i2c1_addrs[0]); i++) {
		const struct scan_entry *e = &reterminal_i2c1_addrs[i];
		if (i2c_probe_addr(fd, e->addr) == 0) {
			printf("  0x%02x: PRESENT  - %s\n", e->addr, e->desc);
			found++;
		} else {
			printf("  0x%02x: absent   - %s (%s)\n",
			    e->addr, e->desc, strerror(errno));
		}
	}
	printf("Scan complete: %zu/%zu device(s) responded.\n", found,
	    sizeof(reterminal_i2c1_addrs) / sizeof(reterminal_i2c1_addrs[0]));
}

static void
usage(const char *prog)
{
	fprintf(stderr,
	    "usage: %s [-d device] [-q] [--once | --probe | --scan | --watch [ms]]\n"
	    "  -d, --device <path>  I2C device node (default: %s)\n"
	    "  -q, --quiet          Single-line machine-readable output\n"
	    "      --once           Enable sensors, read once, and exit (default)\n"
	    "      --probe          Read ID/status registers without modifying sensors\n"
	    "      --scan           Probe known reTerminal I2C1 addresses (read-only)\n"
	    "      --watch [ms]     Continuously poll sensors (default: %ld ms, min: %ld ms)\n"
	    "  -h, --help           Show this help\n",
	    prog, DEFAULT_I2C_DEV, WATCH_DEFAULT_MS, WATCH_MIN_MS);
}

int
main(int argc, char *argv[])
{
	static const struct option longopts[] = {
		{ "device", required_argument, NULL, 'd' },
		{ "quiet",  no_argument,       NULL, 'q' },
		{ "once",   no_argument,       NULL, 'o' },
		{ "probe",  no_argument,       NULL, 'p' },
		{ "scan",   no_argument,       NULL, 's' },
		{ "watch",  optional_argument, NULL, 'w' },
		{ "help",   no_argument,       NULL, 'h' },
		{ NULL,     0,                 NULL, 0 },
	};
	const char *dev = DEFAULT_I2C_DEV;
	bool probe_only = false;
	bool scan_only = false;
	bool watch = false;
	bool quiet = false;
	long watch_ms = WATCH_DEFAULT_MS;
	int ch, fd, rc = 0;

	while ((ch = getopt_long(argc, argv, "d:hq", longopts, NULL)) != -1) {
		switch (ch) {
		case 'd':
			dev = optarg;
			break;
		case 'q':
			quiet = true;
			break;
		case 'o':
			probe_only = false;
			scan_only = false;
			watch = false;
			break;
		case 'p':
			probe_only = true;
			scan_only = false;
			watch = false;
			break;
		case 's':
			scan_only = true;
			watch = false;
			break;
		case 'w':
			watch = true;
			probe_only = false;
			scan_only = false;
			if (optarg != NULL) {
				watch_ms = parse_watch_ms(optarg);
			} else if (optind < argc && argv[optind][0] != '-') {
				watch_ms = parse_watch_ms(argv[optind]);
				optind++;
			} else {
				watch_ms = WATCH_DEFAULT_MS;
			}
			break;
		case 'h':
			usage(argv[0]);
			return (0);
		default:
			usage(argv[0]);
			return (1);
		}
	}

	if (optind != argc) {
		usage(argv[0]);
		return (1);
	}

	fd = open(dev, O_RDWR);
	if (fd == -1)
		err(1, "open %s", dev);

	if (scan_only) {
		do_scan(fd, dev);
	} else if (watch) {
		if (install_signal_handlers() == -1) {
			close(fd);
			err(1, "sigaction");
		}
		while (!stop) {
			(void)read_sensors(fd, false, quiet);
			if (stop)
				break;
			sleep_ms(watch_ms);
		}
	} else {
		rc = read_sensors(fd, probe_only, quiet);
	}

	close(fd);
	return (rc);
}
