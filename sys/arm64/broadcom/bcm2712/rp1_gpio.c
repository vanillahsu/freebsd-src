/*-
 * SPDX-License-Identifier: BSD-2-Clause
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
 * GPIO and pin controller of the RP1 (Raspberry Pi 5).
 */

#include <sys/param.h>
#include <sys/systm.h>
#include <sys/bus.h>
#include <sys/gpio.h>
#include <sys/kernel.h>
#include <sys/lock.h>
#include <sys/module.h>
#include <sys/mutex.h>
#include <sys/proc.h>
#include <sys/rman.h>

#include <machine/bus.h>
#include <machine/intr.h>
#include <machine/resource.h>

#include <dev/gpio/gpiobusvar.h>
#include <dev/ofw/openfirm.h>
#include <dev/ofw/ofw_bus.h>
#include <dev/ofw/ofw_bus_subr.h>
#include <dev/fdt/fdt_pinctrl.h>

#include "fdt_pinctrl_if.h"
#include "gpio_if.h"
#include "pic_if.h"

#define	RP1_NPINS		54
#define	RP1_NFUNCS		9

/* IO bank registers, a pair per pin. */
#define	GPIO_CTRL(pin)		((pin) * 8 + 4)
#define	 GPIO_CTRL_FUNCSEL_MASK	0x1f
#define	 GPIO_CTRL_FUNCSEL_GPIO	5
#define	 GPIO_CTRL_OUTOVER_MASK	(3 << 12)	/* 0: from peripheral */
#define	 GPIO_CTRL_OEOVER_MASK	(3 << 14)	/* 0: from peripheral */
#define	 GPIO_CTRL_IRQ_FALLING	(1 << 20)
#define	 GPIO_CTRL_IRQ_RISING	(1 << 21)
#define	 GPIO_CTRL_IRQ_LOW	(1 << 22)
#define	 GPIO_CTRL_IRQ_HIGH	(1 << 23)
#define	 GPIO_CTRL_IRQ_MASK	(0xff << 20)	/* Incl. filtered events */
#define	 GPIO_CTRL_IRQRESET	(1 << 28)	/* Clear latched events */
#define	IO_INTE			0x011c		/* To the host, per bank */
#define	IO_INTS			0x0124
#define	IO_SET			0x2000		/* Atomic access aliases */
#define	IO_CLR			0x3000

/* Registered IO, a bit per pin. */
#define	RIO_OUT			0x0000
#define	RIO_OE			0x0004
#define	RIO_IN			0x0008
#define	RIO_XOR			0x1000		/* Atomic access aliases */
#define	RIO_SET			0x2000
#define	RIO_CLR			0x3000

/* Pads, a register per pin. */
#define	PADS_PIN(pin)		(4 + (pin) * 4)
#define	 PADS_SLEW_FAST		(1 << 0)
#define	 PADS_SCHMITT		(1 << 1)
#define	 PADS_PULL_DOWN		(1 << 2)
#define	 PADS_PULL_UP		(1 << 3)
#define	 PADS_DRIVE_MASK	(3 << 4)
#define	 PADS_DRIVE_2MA		(0 << 4)
#define	 PADS_DRIVE_4MA		(1 << 4)
#define	 PADS_DRIVE_8MA		(2 << 4)
#define	 PADS_DRIVE_12MA	(3 << 4)
#define	 PADS_IN_ENABLE		(1 << 6)
#define	 PADS_OUT_DISABLE	(1 << 7)

/* The banks are at the same offsets of all three register ranges. */
#define	RP1_BANK_SIZE		0x4000

#define	RP1_INTR_CAPS							\
    (GPIO_INTR_LEVEL_LOW | GPIO_INTR_LEVEL_HIGH |			\
    GPIO_INTR_EDGE_RISING | GPIO_INTR_EDGE_FALLING |			\
    GPIO_INTR_EDGE_BOTH)
#define	RP1_GPIO_CAPS							\
    (GPIO_PIN_INPUT | GPIO_PIN_OUTPUT | GPIO_PIN_PULLUP |		\
    GPIO_PIN_PULLDOWN | GPIO_PIN_PRESET_LOW | GPIO_PIN_PRESET_HIGH |	\
    RP1_INTR_CAPS)

enum {
	RP1_RES_IO,
	RP1_RES_RIO,
	RP1_RES_PADS,
	RP1_NRES
};

static struct resource_spec rp1_gpio_spec[] = {
	{ SYS_RES_MEMORY,	RP1_RES_IO,	RF_ACTIVE },
	{ SYS_RES_MEMORY,	RP1_RES_RIO,	RF_ACTIVE },
	{ SYS_RES_MEMORY,	RP1_RES_PADS,	RF_ACTIVE },
	{ -1, 0 }
};

static const struct rp1_gpio_bank {
	u_int	start;
	u_int	npins;
} rp1_banks[] = {
	{ 0,	28 },
	{ 28,	6 },
	{ 34,	20 },
};

struct rp1_gpio_irqsrc {
	struct intr_irqsrc	isrc;
	u_int			pin;
	uint32_t		mode;
};

struct rp1_gpio_bank_intr {
	struct rp1_gpio_softc	*sc;
	u_int			bank;
};

struct rp1_gpio_softc {
	device_t		dev;
	device_t		busdev;
	struct resource		*res[RP1_NRES];
	struct mtx		mtx;

	bool			has_intr;
	struct resource		*irq_res[nitems(rp1_banks)];
	void			*cookie[nitems(rp1_banks)];
	struct rp1_gpio_bank_intr bank_intr[nitems(rp1_banks)];
	struct rp1_gpio_irqsrc	irqs[RP1_NPINS];
};

/* Functions by the value of the function select field. */
static const char *rp1_funcs[RP1_NPINS][RP1_NFUNCS] = {
	[0] = { "spi0", "dpi", "uart1", "i2c0", NULL, "gpio", "proc_rio",
	    "pio", "spi2" },
	[1] = { "spi0", "dpi", "uart1", "i2c0", NULL, "gpio", "proc_rio",
	    "pio", "spi2" },
	[2] = { "spi0", "dpi", "uart1", "i2c1", "ir", "gpio", "proc_rio",
	    "pio", "spi2" },
	[3] = { "spi0", "dpi", "uart1", "i2c1", "ir", "gpio", "proc_rio",
	    "pio", "spi2" },
	[4] = { "gpclk0", "dpi", "uart2", "i2c2", "ri0", "gpio", "proc_rio",
	    "pio", "spi3" },
	[5] = { "gpclk1", "dpi", "uart2", "i2c2", "dtr0", "gpio", "proc_rio",
	    "pio", "spi3" },
	[6] = { "gpclk2", "dpi", "uart2", "i2c3", "dcd0", "gpio", "proc_rio",
	    "pio", "spi3" },
	[7] = { "spi0", "dpi", "uart2", "i2c3", "dsr0", "gpio", "proc_rio",
	    "pio", "spi3" },
	[8] = { "spi0", "dpi", "uart3", "i2c0", NULL, "gpio", "proc_rio",
	    "pio", "spi4" },
	[9] = { "spi0", "dpi", "uart3", "i2c0", NULL, "gpio", "proc_rio",
	    "pio", "spi4" },
	[10] = { "spi0", "dpi", "uart3", "i2c1", NULL, "gpio", "proc_rio",
	    "pio", "spi4" },
	[11] = { "spi0", "dpi", "uart3", "i2c1", NULL, "gpio", "proc_rio",
	    "pio", "spi4" },
	[12] = { "pwm0", "dpi", "uart4", "i2c2", "aaud", "gpio", "proc_rio",
	    "pio", "spi5" },
	[13] = { "pwm0", "dpi", "uart4", "i2c2", "aaud", "gpio", "proc_rio",
	    "pio", "spi5" },
	[14] = { "pwm0", "dpi", "uart4", "i2c3", "uart0", "gpio", "proc_rio",
	    "pio", "spi5" },
	[15] = { "pwm0", "dpi", "uart4", "i2c3", "uart0", "gpio", "proc_rio",
	    "pio", "spi5" },
	[16] = { "spi1", "dpi", "dsi0_te_ext", NULL, "uart0", "gpio",
	    "proc_rio", "pio", NULL },
	[17] = { "spi1", "dpi", "dsi1_te_ext", NULL, "uart0", "gpio",
	    "proc_rio", "pio", NULL },
	[18] = { "spi1", "dpi", "i2s0", "pwm0", "i2s1", "gpio", "proc_rio",
	    "pio", "gpclk1" },
	[19] = { "spi1", "dpi", "i2s0", "pwm0", "i2s1", "gpio", "proc_rio",
	    "pio", NULL },
	[20] = { "spi1", "dpi", "i2s0", "gpclk0", "i2s1", "gpio", "proc_rio",
	    "pio", NULL },
	[21] = { "spi1", "dpi", "i2s0", "gpclk1", "i2s1", "gpio", "proc_rio",
	    "pio", NULL },
	[22] = { "sd0", "dpi", "i2s0", "i2c3", "i2s1", "gpio", "proc_rio",
	    "pio", NULL },
	[23] = { "sd0", "dpi", "i2s0", "i2c3", "i2s1", "gpio", "proc_rio",
	    "pio", NULL },
	[24] = { "sd0", "dpi", "i2s0", NULL, "i2s1", "gpio", "proc_rio", "pio",
	    "spi2" },
	[25] = { "sd0", "dpi", "i2s0", "mic", "i2s1", "gpio", "proc_rio",
	    "pio", "spi3" },
	[26] = { "sd0", "dpi", "i2s0", "mic", "i2s1", "gpio", "proc_rio",
	    "pio", "spi5" },
	[27] = { "sd0", "dpi", "i2s0", "mic", "i2s1", "gpio", "proc_rio",
	    "pio", "spi1" },
	[28] = { "sd1", "i2c4", "i2s2", "spi6", "vbus0", "gpio", "proc_rio",
	    NULL, NULL },
	[29] = { "sd1", "i2c4", "i2s2", "spi6", "vbus0", "gpio", "proc_rio",
	    NULL, NULL },
	[30] = { "sd1", "i2c5", "i2s2", "spi6", "uart5", "gpio", "proc_rio",
	    NULL, NULL },
	[31] = { "sd1", "i2c5", "i2s2", "spi6", "uart5", "gpio", "proc_rio",
	    NULL, NULL },
	[32] = { "sd1", "gpclk3", "i2s2", "spi6", "uart5", "gpio", "proc_rio",
	    NULL, NULL },
	[33] = { "sd1", "gpclk4", "i2s2", "spi6", "uart5", "gpio", "proc_rio",
	    NULL, NULL },
	[34] = { "pwm1", "gpclk3", "vbus0", "i2c4", "mic", "gpio", "proc_rio",
	    NULL, NULL },
	[35] = { "spi8", "pwm1", "vbus0", "i2c4", "mic", "gpio", "proc_rio",
	    NULL, NULL },
	[36] = { "spi8", "uart5", "pcie_clkreq_n", "i2c5", "mic", "gpio",
	    "proc_rio", NULL, NULL },
	[37] = { "spi8", "uart5", "mic", "i2c5", "pcie_clkreq_n", "gpio",
	    "proc_rio", NULL, NULL },
	[38] = { "spi8", "uart5", "mic", "i2c6", "aaud", "gpio", "proc_rio",
	    "dsi0_te_ext", NULL },
	[39] = { "spi8", "uart5", "mic", "i2c6", "aaud", "gpio", "proc_rio",
	    "dsi1_te_ext", NULL },
	[40] = { "pwm1", "uart5", "i2c4", "spi6", "aaud", "gpio", "proc_rio",
	    NULL, NULL },
	[41] = { "pwm1", "uart5", "i2c4", "spi6", "aaud", "gpio", "proc_rio",
	    NULL, NULL },
	[42] = { "gpclk5", "uart5", "vbus1", "spi6", "i2s2", "gpio",
	    "proc_rio", NULL, NULL },
	[43] = { "gpclk4", "uart5", "vbus1", "spi6", "i2s2", "gpio",
	    "proc_rio", NULL, NULL },
	[44] = { "gpclk5", "i2c5", "pwm1", "spi6", "i2s2", "gpio", "proc_rio",
	    NULL, NULL },
	[45] = { "pwm1", "i2c5", "spi7", "spi6", "i2s2", "gpio", "proc_rio",
	    NULL, NULL },
	[46] = { "gpclk3", "i2c4", "spi7", "mic", "i2s2", "gpio", "proc_rio",
	    "dsi0_te_ext", NULL },
	[47] = { "gpclk5", "i2c4", "spi7", "mic", "i2s2", "gpio", "proc_rio",
	    "dsi1_te_ext", NULL },
	[48] = { "pwm1", "pcie_clkreq_n", "spi7", "mic", "uart5", "gpio",
	    "proc_rio", NULL, NULL },
	[49] = { "spi8", "spi7", "i2c5", "aaud", "uart5", "gpio", "proc_rio",
	    NULL, NULL },
	[50] = { "spi8", "spi7", "i2c5", "aaud", "vbus2", "gpio", "proc_rio",
	    NULL, NULL },
	[51] = { "spi8", "spi7", "i2c6", "aaud", "vbus2", "gpio", "proc_rio",
	    NULL, NULL },
	[52] = { "spi8", NULL, "i2c6", "aaud", "vbus3", "gpio", "proc_rio",
	    NULL, NULL },
	[53] = { "spi8", "spi7", NULL, "pcie_clkreq_n", "vbus3", "gpio",
	    "proc_rio", NULL, NULL },
};

/* Pin groups as used by the device tree of the mainline Linux kernel. */
static const struct rp1_gpio_group {
	const char	*name;
	u_int		first;
	u_int		npins;
} rp1_groups[] = {
	{ "vbus1",	42, 2 },
	{ "i2c4_2",	40, 2 },
	{ "i2c6_0",	38, 2 },
};

/* Convert a pin to its bank and the number within the bank. */
static bus_size_t
rp1_gpio_bank(u_int pin, u_int *bpin)
{
	int i;

	for (i = 0; i < nitems(rp1_banks) - 1; i++) {
		if (pin < rp1_banks[i].start + rp1_banks[i].npins)
			break;
	}
	*bpin = pin - rp1_banks[i].start;
	return (i * RP1_BANK_SIZE);
}

static void
rp1_gpio_rio_write(struct rp1_gpio_softc *sc, u_int pin, bus_size_t reg)
{
	bus_size_t bank;
	u_int bpin;

	bank = rp1_gpio_bank(pin, &bpin);
	bus_write_4(sc->res[RP1_RES_RIO], bank + reg, 1U << bpin);
}

static bool
rp1_gpio_rio_read(struct rp1_gpio_softc *sc, u_int pin, bus_size_t reg)
{
	bus_size_t bank;
	u_int bpin;

	bank = rp1_gpio_bank(pin, &bpin);
	return ((bus_read_4(sc->res[RP1_RES_RIO], bank + reg) &
	    (1U << bpin)) != 0);
}

static void
rp1_gpio_pad_modify(struct rp1_gpio_softc *sc, u_int pin, uint32_t clr,
    uint32_t set)
{
	bus_size_t bank;
	uint32_t val;
	u_int bpin;

	mtx_assert(&sc->mtx, MA_OWNED);
	bank = rp1_gpio_bank(pin, &bpin);
	val = bus_read_4(sc->res[RP1_RES_PADS], bank + PADS_PIN(bpin));
	val = (val & ~clr) | set;
	bus_write_4(sc->res[RP1_RES_PADS], bank + PADS_PIN(bpin), val);
}

static u_int
rp1_gpio_get_func(struct rp1_gpio_softc *sc, u_int pin)
{
	bus_size_t bank;
	u_int bpin;

	bank = rp1_gpio_bank(pin, &bpin);
	return (bus_read_4(sc->res[RP1_RES_IO], bank + GPIO_CTRL(bpin)) &
	    GPIO_CTRL_FUNCSEL_MASK);
}

static void
rp1_gpio_set_func(struct rp1_gpio_softc *sc, u_int pin, u_int func)
{
	bus_size_t bank;
	uint32_t val;
	u_int bpin;

	mtx_assert(&sc->mtx, MA_OWNED);
	rp1_gpio_pad_modify(sc, pin, PADS_OUT_DISABLE, PADS_IN_ENABLE);

	bank = rp1_gpio_bank(pin, &bpin);
	val = bus_read_4(sc->res[RP1_RES_IO], bank + GPIO_CTRL(bpin));
	val &= ~(GPIO_CTRL_FUNCSEL_MASK | GPIO_CTRL_OUTOVER_MASK |
	    GPIO_CTRL_OEOVER_MASK);
	val |= func;
	bus_write_4(sc->res[RP1_RES_IO], bank + GPIO_CTRL(bpin), val);
}

/*
 * GPIO interface.
 */
static device_t
rp1_gpio_get_bus(device_t dev)
{
	struct rp1_gpio_softc *sc;

	sc = device_get_softc(dev);
	return (sc->busdev);
}

static int
rp1_gpio_pin_max(device_t dev, int *maxpin)
{
	*maxpin = RP1_NPINS - 1;
	return (0);
}

static int
rp1_gpio_pin_getcaps(device_t dev, uint32_t pin, uint32_t *caps)
{
	struct rp1_gpio_softc *sc;

	if (pin >= RP1_NPINS)
		return (EINVAL);
	sc = device_get_softc(dev);
	*caps = RP1_GPIO_CAPS;
	if (!sc->has_intr)
		*caps &= ~RP1_INTR_CAPS;
	return (0);
}

static int
rp1_gpio_pin_getname(device_t dev, uint32_t pin, char *name)
{
	if (pin >= RP1_NPINS)
		return (EINVAL);
	snprintf(name, GPIOMAXNAME, "gpio%u", pin);
	return (0);
}

static int
rp1_gpio_pin_getflags(device_t dev, uint32_t pin, uint32_t *flags)
{
	struct rp1_gpio_softc *sc;
	bus_size_t bank;
	uint32_t val;
	u_int bpin;

	if (pin >= RP1_NPINS)
		return (EINVAL);

	sc = device_get_softc(dev);
	*flags = 0;
	mtx_lock_spin(&sc->mtx);
	/* Neither input nor output if the pin has another function. */
	if (rp1_gpio_get_func(sc, pin) == GPIO_CTRL_FUNCSEL_GPIO)
		*flags |= rp1_gpio_rio_read(sc, pin, RIO_OE) ?
		    GPIO_PIN_OUTPUT : GPIO_PIN_INPUT;
	bank = rp1_gpio_bank(pin, &bpin);
	val = bus_read_4(sc->res[RP1_RES_PADS], bank + PADS_PIN(bpin));
	if ((val & PADS_PULL_UP) != 0)
		*flags |= GPIO_PIN_PULLUP;
	if ((val & PADS_PULL_DOWN) != 0)
		*flags |= GPIO_PIN_PULLDOWN;
	mtx_unlock_spin(&sc->mtx);
	return (0);
}

static int
rp1_gpio_pin_setflags(device_t dev, uint32_t pin, uint32_t flags)
{
	struct rp1_gpio_softc *sc;
	uint32_t pull;

	if (pin >= RP1_NPINS || (flags & ~RP1_GPIO_CAPS) != 0)
		return (EINVAL);
	if ((flags & (GPIO_PIN_INPUT | GPIO_PIN_OUTPUT)) ==
	    (GPIO_PIN_INPUT | GPIO_PIN_OUTPUT))
		return (EINVAL);
	if ((flags & (GPIO_PIN_PULLUP | GPIO_PIN_PULLDOWN)) ==
	    (GPIO_PIN_PULLUP | GPIO_PIN_PULLDOWN))
		return (EINVAL);

	pull = 0;
	if ((flags & GPIO_PIN_PULLUP) != 0)
		pull = PADS_PULL_UP;
	else if ((flags & GPIO_PIN_PULLDOWN) != 0)
		pull = PADS_PULL_DOWN;

	sc = device_get_softc(dev);
	mtx_lock_spin(&sc->mtx);
	rp1_gpio_pad_modify(sc, pin, PADS_PULL_UP | PADS_PULL_DOWN, pull);
	if ((flags & GPIO_PIN_OUTPUT) != 0) {
		/* Set the level first to avoid glitches. */
		if ((flags & GPIO_PIN_PRESET_HIGH) != 0)
			rp1_gpio_rio_write(sc, pin, RIO_OUT + RIO_SET);
		else if ((flags & GPIO_PIN_PRESET_LOW) != 0)
			rp1_gpio_rio_write(sc, pin, RIO_OUT + RIO_CLR);
		rp1_gpio_rio_write(sc, pin, RIO_OE + RIO_SET);
		rp1_gpio_set_func(sc, pin, GPIO_CTRL_FUNCSEL_GPIO);
	} else if ((flags & GPIO_PIN_INPUT) != 0) {
		rp1_gpio_rio_write(sc, pin, RIO_OE + RIO_CLR);
		rp1_gpio_set_func(sc, pin, GPIO_CTRL_FUNCSEL_GPIO);
	}
	mtx_unlock_spin(&sc->mtx);
	return (0);
}

static int
rp1_gpio_pin_get(device_t dev, uint32_t pin, unsigned int *val)
{
	if (pin >= RP1_NPINS)
		return (EINVAL);
	*val = rp1_gpio_rio_read(device_get_softc(dev), pin, RIO_IN);
	return (0);
}

static int
rp1_gpio_pin_set(device_t dev, uint32_t pin, unsigned int val)
{
	if (pin >= RP1_NPINS)
		return (EINVAL);
	rp1_gpio_rio_write(device_get_softc(dev), pin,
	    RIO_OUT + (val != 0 ? RIO_SET : RIO_CLR));
	return (0);
}

static int
rp1_gpio_pin_toggle(device_t dev, uint32_t pin)
{
	if (pin >= RP1_NPINS)
		return (EINVAL);
	rp1_gpio_rio_write(device_get_softc(dev), pin, RIO_OUT + RIO_XOR);
	return (0);
}

/*
 * Interrupt controller interface.
 */
static void
rp1_gpio_ctrl_write(struct rp1_gpio_softc *sc, u_int pin, bus_size_t alias,
    uint32_t val)
{
	bus_size_t bank;
	u_int bpin;

	bank = rp1_gpio_bank(pin, &bpin);
	bus_write_4(sc->res[RP1_RES_IO], bank + GPIO_CTRL(bpin) + alias, val);
}

static int
rp1_gpio_intr(void *arg)
{
	struct rp1_gpio_bank_intr *bi;
	struct rp1_gpio_irqsrc *gi;
	struct rp1_gpio_softc *sc;
	uint32_t status;

	bi = arg;
	sc = bi->sc;
	status = bus_read_4(sc->res[RP1_RES_IO],
	    bi->bank * RP1_BANK_SIZE + IO_INTS);
	status &= (1U << rp1_banks[bi->bank].npins) - 1;
	if (status == 0)
		return (FILTER_STRAY);

	while (status != 0) {
		gi = &sc->irqs[rp1_banks[bi->bank].start + ffs(status) - 1];
		status &= status - 1;

		/* Don't lose edges that arrive from here on. */
		rp1_gpio_ctrl_write(sc, gi->pin, IO_SET, GPIO_CTRL_IRQRESET);
		if (intr_isrc_dispatch(&gi->isrc,
		    curthread->td_intr_frame) != 0) {
			PIC_DISABLE_INTR(sc->dev, &gi->isrc);
			device_printf(sc->dev,
			    "stray interrupt %u disabled\n", gi->pin);
		}
	}
	return (FILTER_HANDLED);
}

static void
rp1_gpio_pic_enable_intr(device_t dev, struct intr_irqsrc *isrc)
{
	struct rp1_gpio_softc *sc;
	bus_size_t bank;
	u_int bpin;

	sc = device_get_softc(dev);
	bank = rp1_gpio_bank(((struct rp1_gpio_irqsrc *)isrc)->pin, &bpin);
	bus_write_4(sc->res[RP1_RES_IO], bank + IO_INTE + IO_SET, 1U << bpin);
}

static void
rp1_gpio_pic_disable_intr(device_t dev, struct intr_irqsrc *isrc)
{
	struct rp1_gpio_softc *sc;
	bus_size_t bank;
	u_int bpin;

	sc = device_get_softc(dev);
	bank = rp1_gpio_bank(((struct rp1_gpio_irqsrc *)isrc)->pin, &bpin);
	bus_write_4(sc->res[RP1_RES_IO], bank + IO_INTE + IO_CLR, 1U << bpin);
}

static void
rp1_gpio_pic_pre_ithread(device_t dev, struct intr_irqsrc *isrc)
{
	if ((((struct rp1_gpio_irqsrc *)isrc)->mode &
	    GPIO_INTR_EDGE_MASK) == 0)
		rp1_gpio_pic_disable_intr(dev, isrc);
}

static void
rp1_gpio_pic_post_ithread(device_t dev, struct intr_irqsrc *isrc)
{
	struct rp1_gpio_irqsrc *gi;

	gi = (struct rp1_gpio_irqsrc *)isrc;
	if ((gi->mode & GPIO_INTR_EDGE_MASK) == 0) {
		rp1_gpio_ctrl_write(device_get_softc(dev), gi->pin, IO_SET,
		    GPIO_CTRL_IRQRESET);
		rp1_gpio_pic_enable_intr(dev, isrc);
	}
}

static void
rp1_gpio_pic_post_filter(device_t dev, struct intr_irqsrc *isrc)
{
	struct rp1_gpio_irqsrc *gi;

	gi = (struct rp1_gpio_irqsrc *)isrc;
	if ((gi->mode & GPIO_INTR_EDGE_MASK) == 0)
		rp1_gpio_ctrl_write(device_get_softc(dev), gi->pin, IO_SET,
		    GPIO_CTRL_IRQRESET);
}

static int
rp1_gpio_pic_decode(struct intr_map_data *data, u_int *pinp, uint32_t *modep)
{
	struct intr_map_data_fdt *daf;
	struct intr_map_data_gpio *dag;
	uint32_t mode;
	u_int pin;

	if (data == NULL)
		return (ENOTSUP);
	switch (data->type) {
	case INTR_MAP_DATA_FDT:
		daf = (struct intr_map_data_fdt *)data;
		if (daf->ncells != 2)
			return (EINVAL);
		pin = daf->cells[0];
		switch (daf->cells[1]) {
		case 1:
			mode = GPIO_INTR_EDGE_RISING;
			break;
		case 2:
			mode = GPIO_INTR_EDGE_FALLING;
			break;
		case 3:
			mode = GPIO_INTR_EDGE_BOTH;
			break;
		case 4:
			mode = GPIO_INTR_LEVEL_HIGH;
			break;
		case 8:
			mode = GPIO_INTR_LEVEL_LOW;
			break;
		default:
			return (EINVAL);
		}
		break;
	case INTR_MAP_DATA_GPIO:
		dag = (struct intr_map_data_gpio *)data;
		pin = dag->gpio_pin_num;
		mode = dag->gpio_intr_mode;
		if (mode == 0 || !powerof2(mode) ||
		    (mode & ~RP1_INTR_CAPS) != 0)
			return (EINVAL);
		break;
	default:
		return (ENOTSUP);
	}
	if (pin >= RP1_NPINS)
		return (EINVAL);
	*pinp = pin;
	*modep = mode;
	return (0);
}

static int
rp1_gpio_pic_map_intr(device_t dev, struct intr_map_data *data,
    struct intr_irqsrc **isrcp)
{
	struct rp1_gpio_softc *sc;
	uint32_t mode;
	u_int pin;
	int error;

	sc = device_get_softc(dev);
	error = rp1_gpio_pic_decode(data, &pin, &mode);
	if (error == 0)
		*isrcp = &sc->irqs[pin].isrc;
	return (error);
}

static int
rp1_gpio_pic_setup_intr(device_t dev, struct intr_irqsrc *isrc,
    struct resource *res, struct intr_map_data *data)
{
	struct rp1_gpio_softc *sc;
	struct rp1_gpio_irqsrc *gi;
	uint32_t events, mode;
	u_int pin;
	int error;

	sc = device_get_softc(dev);
	gi = (struct rp1_gpio_irqsrc *)isrc;
	error = rp1_gpio_pic_decode(data, &pin, &mode);
	if (error != 0)
		return (error);
	if (pin != gi->pin)
		return (EINVAL);
	if (isrc->isrc_handlers != 0)
		return (mode == gi->mode ? 0 : EINVAL);

	switch (mode) {
	case GPIO_INTR_EDGE_RISING:
		events = GPIO_CTRL_IRQ_RISING;
		break;
	case GPIO_INTR_EDGE_FALLING:
		events = GPIO_CTRL_IRQ_FALLING;
		break;
	case GPIO_INTR_EDGE_BOTH:
		events = GPIO_CTRL_IRQ_RISING | GPIO_CTRL_IRQ_FALLING;
		break;
	case GPIO_INTR_LEVEL_HIGH:
		events = GPIO_CTRL_IRQ_HIGH;
		break;
	default:
		events = GPIO_CTRL_IRQ_LOW;
		break;
	}

	gi->mode = mode;
	mtx_lock_spin(&sc->mtx);
	rp1_gpio_rio_write(sc, pin, RIO_OE + RIO_CLR);
	rp1_gpio_set_func(sc, pin, GPIO_CTRL_FUNCSEL_GPIO);
	rp1_gpio_ctrl_write(sc, pin, IO_CLR, GPIO_CTRL_IRQ_MASK);
	rp1_gpio_ctrl_write(sc, pin, IO_SET, GPIO_CTRL_IRQRESET);
	rp1_gpio_ctrl_write(sc, pin, IO_SET, events);
	mtx_unlock_spin(&sc->mtx);
	return (0);
}

/* GPIO works without interrupts, so problems here are not fatal. */
static void
rp1_gpio_setup_intr(struct rp1_gpio_softc *sc)
{
	phandle_t xref;
	int error, i, rid;

	for (i = 0; i < nitems(rp1_banks); i++) {
		rid = i;
		sc->irq_res[i] = bus_alloc_resource_any(sc->dev, SYS_RES_IRQ,
		    &rid, RF_ACTIVE);
		if (sc->irq_res[i] == NULL) {
			device_printf(sc->dev, "no interrupts\n");
			goto fail;
		}
		bus_write_4(sc->res[RP1_RES_IO],
		    i * RP1_BANK_SIZE + IO_INTE + IO_CLR, 0xffffffff);
	}
	for (i = 0; i < RP1_NPINS; i++) {
		sc->irqs[i].pin = i;
		error = intr_isrc_register(&sc->irqs[i].isrc, sc->dev, 0,
		    "%s,%d", device_get_nameunit(sc->dev), i);
		if (error != 0) {
			/* Not registered, see below. */
			sc->irqs[i].isrc.isrc_dev = NULL;
			goto fail;
		}
	}
	for (i = 0; i < nitems(rp1_banks); i++) {
		sc->bank_intr[i].sc = sc;
		sc->bank_intr[i].bank = i;
		error = bus_setup_intr(sc->dev, sc->irq_res[i],
		    INTR_TYPE_MISC | INTR_MPSAFE, rp1_gpio_intr, NULL,
		    &sc->bank_intr[i], &sc->cookie[i]);
		if (error != 0) {
			device_printf(sc->dev, "cannot set up interrupt\n");
			goto fail;
		}
	}
	xref = OF_xref_from_node(ofw_bus_get_node(sc->dev));
	if (intr_pic_register(sc->dev, xref) != NULL) {
		sc->has_intr = true;
		return;
	}
	device_printf(sc->dev, "cannot register interrupt controller\n");

fail:
	for (i = 0; i < nitems(rp1_banks); i++) {
		if (sc->cookie[i] != NULL)
			bus_teardown_intr(sc->dev, sc->irq_res[i],
			    sc->cookie[i]);
		if (sc->irq_res[i] != NULL)
			bus_release_resource(sc->dev, SYS_RES_IRQ, i,
			    sc->irq_res[i]);
	}
	for (i = 0; i < RP1_NPINS; i++) {
		if (sc->irqs[i].isrc.isrc_dev != NULL)
			intr_isrc_deregister(&sc->irqs[i].isrc);
	}
}

/*
 * Pin configuration.
 */
static int
rp1_gpio_find_func(u_int pin, const char *name)
{
	int i;

	for (i = 0; i < RP1_NFUNCS; i++) {
		if (rp1_funcs[pin][i] != NULL &&
		    strcmp(rp1_funcs[pin][i], name) == 0)
			return (i);
	}
	return (-1);
}

static void
rp1_gpio_configure_pin(struct rp1_gpio_softc *sc, phandle_t node, u_int pin,
    const char *function)
{
	uint32_t clr, set;
	pcell_t val;
	int func;

	func = -1;
	if (function != NULL) {
		func = rp1_gpio_find_func(pin, function);
		if (func == -1) {
			device_printf(sc->dev,
			    "gpio%u does not have function %s\n", pin,
			    function);
			return;
		}
	}

	clr = set = 0;
	if (OF_hasprop(node, "bias-disable"))
		clr |= PADS_PULL_UP | PADS_PULL_DOWN;
	if (OF_hasprop(node, "bias-pull-up")) {
		clr |= PADS_PULL_DOWN;
		set |= PADS_PULL_UP;
	}
	if (OF_hasprop(node, "bias-pull-down")) {
		clr |= PADS_PULL_UP;
		set |= PADS_PULL_DOWN;
	}
	if (OF_hasprop(node, "input-schmitt-enable"))
		set |= PADS_SCHMITT;
	if (OF_hasprop(node, "input-schmitt-disable"))
		clr |= PADS_SCHMITT;
	if (OF_getencprop(node, "slew-rate", &val, sizeof(val)) > 0) {
		if (val != 0)
			set |= PADS_SLEW_FAST;
		else
			clr |= PADS_SLEW_FAST;
	}
	if (OF_getencprop(node, "drive-strength", &val, sizeof(val)) > 0) {
		clr |= PADS_DRIVE_MASK;
		if (val >= 12)
			set |= PADS_DRIVE_12MA;
		else if (val >= 8)
			set |= PADS_DRIVE_8MA;
		else if (val >= 4)
			set |= PADS_DRIVE_4MA;
		else
			set |= PADS_DRIVE_2MA;
	}

	mtx_lock_spin(&sc->mtx);
	rp1_gpio_pad_modify(sc, pin, clr, set);
	if (OF_hasprop(node, "output-high")) {
		rp1_gpio_rio_write(sc, pin, RIO_OUT + RIO_SET);
		rp1_gpio_rio_write(sc, pin, RIO_OE + RIO_SET);
	} else if (OF_hasprop(node, "output-low")) {
		rp1_gpio_rio_write(sc, pin, RIO_OUT + RIO_CLR);
		rp1_gpio_rio_write(sc, pin, RIO_OE + RIO_SET);
	}
	if (func != -1)
		rp1_gpio_set_func(sc, pin, func);
	mtx_unlock_spin(&sc->mtx);
}

static void
rp1_gpio_configure_node(struct rp1_gpio_softc *sc, phandle_t node)
{
	const char **names;
	char *end, *function;
	u_long pin;
	u_int i, j;
	int n;

	function = NULL;
	OF_getprop_alloc(node, "function", (void **)&function);

	n = ofw_bus_string_list_to_array(node, "pins", &names);
	if (n > 0) {
		for (i = 0; i < n; i++) {
			pin = RP1_NPINS;
			end = NULL;
			if (strncmp(names[i], "gpio", 4) == 0)
				pin = strtoul(names[i] + 4, &end, 10);
			if (pin >= RP1_NPINS || end == names[i] + 4 ||
			    *end != '\0') {
				device_printf(sc->dev, "unknown pin %s\n",
				    names[i]);
				continue;
			}
			rp1_gpio_configure_pin(sc, node, pin, function);
		}
		OF_prop_free(names);
	}

	n = ofw_bus_string_list_to_array(node, "groups", &names);
	if (n > 0) {
		for (i = 0; i < n; i++) {
			for (j = 0; j < nitems(rp1_groups); j++) {
				if (strcmp(names[i], rp1_groups[j].name) == 0)
					break;
			}
			if (j == nitems(rp1_groups)) {
				device_printf(sc->dev, "unknown group %s\n",
				    names[i]);
				continue;
			}
			for (pin = 0; pin < rp1_groups[j].npins; pin++)
				rp1_gpio_configure_pin(sc, node,
				    rp1_groups[j].first + pin, function);
		}
		OF_prop_free(names);
	}

	if (function != NULL)
		OF_prop_free(function);
}

static int
rp1_gpio_configure_pins(device_t dev, phandle_t cfgxref)
{
	struct rp1_gpio_softc *sc;
	phandle_t child, node;

	sc = device_get_softc(dev);
	node = OF_node_from_xref(cfgxref);

	/* The pins are either in the node itself or in children of it. */
	rp1_gpio_configure_node(sc, node);
	for (child = OF_child(node); child > 0; child = OF_peer(child))
		rp1_gpio_configure_node(sc, child);
	return (0);
}

static phandle_t
rp1_gpio_get_node(device_t bus, device_t dev)
{
	/* gpiobus shares our node. */
	return (ofw_bus_get_node(bus));
}

static int
rp1_gpio_probe(device_t dev)
{
	if (!ofw_bus_status_okay(dev))
		return (ENXIO);
	if (!ofw_bus_is_compatible(dev, "raspberrypi,rp1-gpio"))
		return (ENXIO);

	device_set_desc(dev, "RP1 GPIO controller");
	return (BUS_PROBE_DEFAULT);
}

static int
rp1_gpio_attach(device_t dev)
{
	struct rp1_gpio_softc *sc;

	sc = device_get_softc(dev);
	sc->dev = dev;

	if (bus_alloc_resources(dev, rp1_gpio_spec, sc->res) != 0) {
		device_printf(dev, "cannot allocate resources\n");
		return (ENXIO);
	}
	mtx_init(&sc->mtx, device_get_nameunit(dev), "rp1 gpio", MTX_SPIN);

	fdt_pinctrl_register(dev, NULL);
	fdt_pinctrl_configure_tree(dev);
	rp1_gpio_setup_intr(sc);

	OF_device_register_xref(OF_xref_from_node(ofw_bus_get_node(dev)), dev);
	sc->busdev = gpiobus_add_bus(dev);
	if (sc->busdev == NULL)
		device_printf(dev, "cannot attach gpiobus\n");
	bus_attach_children(dev);
	return (0);
}

static device_method_t rp1_gpio_methods[] = {
	/* Device interface */
	DEVMETHOD(device_probe,		rp1_gpio_probe),
	DEVMETHOD(device_attach,	rp1_gpio_attach),

	/* Bus interface */
	DEVMETHOD(bus_setup_intr,	bus_generic_setup_intr),
	DEVMETHOD(bus_teardown_intr,	bus_generic_teardown_intr),

	/* GPIO protocol */
	DEVMETHOD(gpio_get_bus,		rp1_gpio_get_bus),
	DEVMETHOD(gpio_pin_max,		rp1_gpio_pin_max),
	DEVMETHOD(gpio_pin_getname,	rp1_gpio_pin_getname),
	DEVMETHOD(gpio_pin_getflags,	rp1_gpio_pin_getflags),
	DEVMETHOD(gpio_pin_getcaps,	rp1_gpio_pin_getcaps),
	DEVMETHOD(gpio_pin_setflags,	rp1_gpio_pin_setflags),
	DEVMETHOD(gpio_pin_get,		rp1_gpio_pin_get),
	DEVMETHOD(gpio_pin_set,		rp1_gpio_pin_set),
	DEVMETHOD(gpio_pin_toggle,	rp1_gpio_pin_toggle),

	/* Interrupt controller interface */
	DEVMETHOD(pic_enable_intr,	rp1_gpio_pic_enable_intr),
	DEVMETHOD(pic_disable_intr,	rp1_gpio_pic_disable_intr),
	DEVMETHOD(pic_map_intr,		rp1_gpio_pic_map_intr),
	DEVMETHOD(pic_setup_intr,	rp1_gpio_pic_setup_intr),
	DEVMETHOD(pic_pre_ithread,	rp1_gpio_pic_pre_ithread),
	DEVMETHOD(pic_post_ithread,	rp1_gpio_pic_post_ithread),
	DEVMETHOD(pic_post_filter,	rp1_gpio_pic_post_filter),

	/* ofw_bus interface */
	DEVMETHOD(ofw_bus_get_node,	rp1_gpio_get_node),

	/* fdt_pinctrl interface */
	DEVMETHOD(fdt_pinctrl_configure, rp1_gpio_configure_pins),

	DEVMETHOD_END
};

DEFINE_CLASS_0(gpio, rp1_gpio_driver, rp1_gpio_methods,
    sizeof(struct rp1_gpio_softc));
EARLY_DRIVER_MODULE(rp1_gpio, simplebus, rp1_gpio_driver, 0, 0,
    BUS_PASS_INTERRUPT + BUS_PASS_ORDER_LATE);
