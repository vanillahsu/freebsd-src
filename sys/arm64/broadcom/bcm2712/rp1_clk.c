/*-
 * SPDX-License-Identifier: ISC
 *
 * Copyright (c) 2025 Marcus Glocker <mglocker@openbsd.org>
 * Copyright (c) 2025 Mark Kettenis <kettenis@openbsd.org>
 *
 * Permission to use, copy, modify, and distribute this software for any
 * purpose with or without fee is hereby granted, provided that the above
 * copyright notice and this permission notice appear in all copies.
 *
 * THE SOFTWARE IS PROVIDED "AS IS" AND THE AUTHOR DISCLAIMS ALL WARRANTIES
 * WITH REGARD TO THIS SOFTWARE INCLUDING ALL IMPLIED WARRANTIES OF
 * MERCHANTABILITY AND FITNESS. IN NO EVENT SHALL THE AUTHOR BE LIABLE FOR
 * ANY SPECIAL, DIRECT, INDIRECT, OR CONSEQUENTIAL DAMAGES OR ANY DAMAGES
 * WHATSOEVER RESULTING FROM LOSS OF USE, DATA OR PROFITS, WHETHER IN AN
 * ACTION OF CONTRACT, NEGLIGENCE OR OTHER TORTIOUS ACTION, ARISING OUT OF
 * OR IN CONNECTION WITH THE USE OR PERFORMANCE OF THIS SOFTWARE.
 */

/*
 * Clock controller of the RP1 (Raspberry Pi 5).
 *
 * Only the clocks needed by supported peripherals are implemented.  The system
 * PLL is set up by the firmware and feeds the internal buses, hence it is
 * never changed here.  The audio PLL is only used for I2S and is set up here.
 *
 * Derived from the OpenBSD rpiclock(4) driver.
 */

#include <sys/param.h>
#include <sys/systm.h>
#include <sys/bus.h>
#include <sys/kernel.h>
#include <sys/lock.h>
#include <sys/malloc.h>
#include <sys/module.h>
#include <sys/mutex.h>
#include <sys/rman.h>

#include <machine/bus.h>
#include <machine/resource.h>

#include <dev/clk/clk.h>
#include <dev/clk/clk_fixed.h>
#include <dev/ofw/openfirm.h>
#include <dev/ofw/ofw_bus.h>
#include <dev/ofw/ofw_bus_subr.h>

#include <dt-bindings/clock/raspberrypi,rp1-clocks.h>

#include "clkdev_if.h"
#include "clknode_if.h"

/* Peripheral clocks. */
#define	CLK_CTRL_SRC_MASK		(0x1f << 0)
#define	 CLK_CTRL_SRC_AUX		(1 << 0)
#define	CLK_CTRL_AUXSRC_SHIFT		5
#define	CLK_CTRL_AUXSRC_MASK		(0x1f << CLK_CTRL_AUXSRC_SHIFT)
#define	CLK_CTRL_ENABLE			(1 << 11)

/* PLL registers, relative to the first one. */
#define	PLL_SYS				0x8000
#define	PLL_AUDIO			0xc000
#define	PLL_CS				0x00
#define	 PLL_CS_LOCK			(1U << 31)
#define	 PLL_CS_REFDIV_1		(1 << 0)
#define	PLL_PWR				0x04
#define	 PLL_PWR_DSMPD			(1 << 2)	/* No fraction */
#define	 PLL_PWR_ALL_PD			0x3f
#define	PLL_FBDIV_INT			0x08
#define	PLL_FBDIV_FRAC			0x0c
#define	 PLL_FBDIV_FRAC_BITS		24
#define	PLL_PRIM			0x10
#define	 PLL_PRIM_DIV1_SHIFT		16
#define	 PLL_PRIM_DIV2_SHIFT		12
#define	 PLL_PRIM_DIV_MASK		0x7
#define	 PLL_PRIM_DIV1(x)						\
	(((x) >> PLL_PRIM_DIV1_SHIFT) & PLL_PRIM_DIV_MASK)
#define	 PLL_PRIM_DIV2(x)						\
	(((x) >> PLL_PRIM_DIV2_SHIFT) & PLL_PRIM_DIV_MASK)
#define	PLL_SEC				0x14
#define	 PLL_SEC_RST			(1 << 16)
#define	 PLL_SEC_DIV_SHIFT		8
#define	 PLL_SEC_DIV_MASK		(0x1f << PLL_SEC_DIV_SHIFT)
#define	 PLL_SEC_DIV_MIN		8
#define	 PLL_SEC_DIV_MAX		19

/*
 * The audio PLL runs at a multiple of the bit clocks of either 48 kHz or
 * 44.1 kHz and the sample rates related to them.
 */
#define	PLL_AUDIO_FREQ_48000		1536000000UL
#define	PLL_AUDIO_FREQ_44100		1411200000UL
#define	PLL_AUDIO_PRI_DIV		25
#define	PLL_AUDIO_MAX			1600000000UL
#define	PLL_AUDIO_LOCK_TIMEOUT		100000	/* us */

struct rp1_clk_softc {
	device_t	dev;
	struct resource	*res;
	struct mtx	mtx;
	struct clkdom	*clkdom;
};

enum rp1_pll_type {
	RP1_PLL_TYPE_CORE,
	RP1_PLL_TYPE_PRI,
	RP1_PLL_TYPE_SEC
};

struct rp1_pll_def {
	struct clknode_init_def	clkdef;
	enum rp1_pll_type	type;
	bus_size_t		base;
};

struct rp1_pll_sc {
	enum rp1_pll_type	type;
	bus_size_t		base;
};

struct rp1_periph_def {
	struct clknode_init_def	clkdef;
	bus_size_t		ctrl;
	bus_size_t		div;
	bus_size_t		frac;	/* 0 if there is none */
	bus_size_t		sel;	/* Not 0 for glitchless muxes */
	uint32_t		div_max;
};

struct rp1_periph_sc {
	bus_size_t		ctrl;
	bus_size_t		div;
	bus_size_t		frac;
	bus_size_t		sel;
	uint32_t		div_max;
};

#define	RD4(clk, reg, val)						\
	CLKDEV_READ_4(clknode_get_device(clk), reg, val)
#define	WR4(clk, reg, val)						\
	CLKDEV_WRITE_4(clknode_get_device(clk), reg, val)
#define	DEVICE_LOCK(clk)						\
	CLKDEV_DEVICE_LOCK(clknode_get_device(clk))
#define	DEVICE_UNLOCK(clk)						\
	CLKDEV_DEVICE_UNLOCK(clknode_get_device(clk))

/* Check whether a frequency is within the tolerance given by the caller. */
static int
rp1_clk_check_freq(uint64_t want, uint64_t have, int flags)
{
	if (have < want && (flags & CLK_SET_ROUND_DOWN) == 0)
		return (ERANGE);
	if (have > want && (flags & CLK_SET_ROUND_UP) == 0)
		return (ERANGE);
	return (0);
}

/*
 * PLLs.
 */
static int
rp1_pll_init(struct clknode *clk, device_t dev)
{
	clknode_init_parent_idx(clk, 0);
	return (0);
}

static int
rp1_pll_recalc(struct clknode *clk, uint64_t *freq)
{
	struct rp1_pll_sc *sc;
	uint32_t div, frac, val;

	sc = clknode_get_softc(clk);
	switch (sc->type) {
	case RP1_PLL_TYPE_CORE:
		/* The firmware doesn't start the audio PLL. */
		RD4(clk, sc->base + PLL_CS, &val);
		if (sc->base == PLL_AUDIO && (val & PLL_CS_LOCK) == 0) {
			*freq = 0;
			return (0);
		}
		RD4(clk, sc->base + PLL_FBDIV_INT, &val);
		RD4(clk, sc->base + PLL_FBDIV_FRAC, &frac);
		*freq = (*freq * (((uint64_t)val << PLL_FBDIV_FRAC_BITS) +
		    frac) + (1 << (PLL_FBDIV_FRAC_BITS - 1))) >>
		    PLL_FBDIV_FRAC_BITS;
		return (0);
	case RP1_PLL_TYPE_PRI:
		RD4(clk, sc->base + PLL_PRIM, &val);
		div = PLL_PRIM_DIV1(val) * PLL_PRIM_DIV2(val);
		break;
	case RP1_PLL_TYPE_SEC:
		RD4(clk, sc->base + PLL_SEC, &val);
		div = (val & PLL_SEC_DIV_MASK) >> PLL_SEC_DIV_SHIFT;
		break;
	default:
		return (ENXIO);
	}
	*freq = div == 0 ? 0 : (*freq + div / 2) / div;
	return (0);
}

static int
rp1_pll_set_sec(struct clknode *clk, struct rp1_pll_sc *sc, uint64_t fin,
    uint64_t *fout, int flags)
{
	uint64_t freq;
	uint32_t div, val;
	int error;

	if (*fout == 0 || fin == 0)
		return (ERANGE);
	div = (fin + *fout / 2) / *fout;
	div = MIN(MAX(div, PLL_SEC_DIV_MIN), PLL_SEC_DIV_MAX);
	freq = (fin + div / 2) / div;
	error = rp1_clk_check_freq(*fout, freq, flags);
	if (error != 0)
		return (error);
	*fout = freq;
	if ((flags & CLK_SET_DRYRUN) != 0)
		return (0);

	DEVICE_LOCK(clk);
	RD4(clk, sc->base + PLL_SEC, &val);
	if ((val & PLL_SEC_DIV_MASK) >> PLL_SEC_DIV_SHIFT != div ||
	    (val & PLL_SEC_RST) != 0) {
		/* Hold the divider in reset for ten output cycles. */
		val &= ~(PLL_SEC_DIV_MASK | PLL_SEC_RST);
		val |= div << PLL_SEC_DIV_SHIFT;
		WR4(clk, sc->base + PLL_SEC, val | PLL_SEC_RST);
		DELAY(howmany(10 * 1000000, freq));
		WR4(clk, sc->base + PLL_SEC, val);
	}
	DEVICE_UNLOCK(clk);
	return (0);
}

/* Program and start the audio PLL. */
static int
rp1_pll_set_core(struct clknode *clk, struct rp1_pll_sc *sc, uint64_t fin,
    uint64_t *fout, int flags)
{
	uint64_t diff, fbdiv, freq;
	uint32_t cs, fbfrac, fbint, frac, val;
	int i;

	/* The reference must not be faster than a sixteenth of the output. */
	if (fin == 0 || *fout < fin * 16 || *fout > PLL_AUDIO_MAX)
		return (ERANGE);
	fbdiv = ((*fout << PLL_FBDIV_FRAC_BITS) + fin / 2) / fin;
	fbint = fbdiv >> PLL_FBDIV_FRAC_BITS;
	fbfrac = fbdiv & ((1U << PLL_FBDIV_FRAC_BITS) - 1);
	freq = (fin * fbdiv + (1 << (PLL_FBDIV_FRAC_BITS - 1))) >>
	    PLL_FBDIV_FRAC_BITS;

	/* The fraction makes nearly every frequency off by a few Hz. */
	diff = freq > *fout ? freq - *fout : *fout - freq;
	if (diff > *fout / 1000000 &&
	    rp1_clk_check_freq(*fout, freq, flags) != 0)
		return (ERANGE);
	*fout = freq;
	if ((flags & CLK_SET_DRYRUN) != 0)
		return (0);

	DEVICE_LOCK(clk);
	RD4(clk, sc->base + PLL_CS, &cs);
	RD4(clk, sc->base + PLL_FBDIV_INT, &val);
	RD4(clk, sc->base + PLL_FBDIV_FRAC, &frac);
	if ((cs & PLL_CS_LOCK) != 0 && val == fbint && frac == fbfrac) {
		DEVICE_UNLOCK(clk);
		return (0);
	}
	WR4(clk, sc->base + PLL_PWR, PLL_PWR_ALL_PD);
	WR4(clk, sc->base + PLL_CS, PLL_CS_REFDIV_1);
	WR4(clk, sc->base + PLL_FBDIV_INT, fbint);
	WR4(clk, sc->base + PLL_FBDIV_FRAC, fbfrac);
	DELAY(1);
	WR4(clk, sc->base + PLL_PWR, fbfrac != 0 ? 0 : PLL_PWR_DSMPD);
	DEVICE_UNLOCK(clk);

	for (i = 0; i < PLL_AUDIO_LOCK_TIMEOUT; i += 10) {
		DELAY(10);
		RD4(clk, sc->base + PLL_CS, &cs);
		if ((cs & PLL_CS_LOCK) != 0)
			return (0);
	}
	device_printf(clknode_get_device(clk), "audio PLL doesn't lock\n");
	return (ETIMEDOUT);
}

/* Set the primary dividers of the audio PLL. */
static int
rp1_pll_set_pri(struct clknode *clk, struct rp1_pll_sc *sc, uint64_t fin,
    uint64_t *fout, int flags)
{
	uint64_t best, best_diff, diff, freq;
	uint32_t best1, best2, div1, div2, val;
	int error;

	if (fin == 0 || *fout == 0)
		return (ERANGE);
	best = best_diff = UINT64_MAX;
	best1 = best2 = 1;
	for (div1 = 1; div1 <= PLL_PRIM_DIV_MASK; div1++) {
		/* The first divider has to be the larger one. */
		for (div2 = 1; div2 <= div1; div2++) {
			freq = (fin + div1 * div2 / 2) / (div1 * div2);
			diff = freq > *fout ? freq - *fout : *fout - freq;
			if (diff < best_diff) {
				best = freq;
				best_diff = diff;
				best1 = div1;
				best2 = div2;
			}
		}
	}
	error = rp1_clk_check_freq(*fout, best, flags);
	if (error != 0)
		return (error);
	*fout = best;
	if ((flags & CLK_SET_DRYRUN) != 0)
		return (0);

	DEVICE_LOCK(clk);
	RD4(clk, sc->base + PLL_PRIM, &val);
	val &= ~(PLL_PRIM_DIV_MASK << PLL_PRIM_DIV1_SHIFT |
	    PLL_PRIM_DIV_MASK << PLL_PRIM_DIV2_SHIFT);
	val |= best1 << PLL_PRIM_DIV1_SHIFT | best2 << PLL_PRIM_DIV2_SHIFT;
	WR4(clk, sc->base + PLL_PRIM, val);
	DEVICE_UNLOCK(clk);
	return (0);
}

static int
rp1_pll_set_freq(struct clknode *clk, uint64_t fin, uint64_t *fout, int flags,
    int *stop)
{
	struct rp1_pll_sc *sc;
	uint64_t freq;
	int error;

	sc = clknode_get_softc(clk);
	*stop = 1;
	if (sc->type == RP1_PLL_TYPE_SEC)
		return (rp1_pll_set_sec(clk, sc, fin, fout, flags));
	if (sc->base == PLL_AUDIO) {
		if (sc->type == RP1_PLL_TYPE_CORE)
			return (rp1_pll_set_core(clk, sc, fin, fout, flags));
		return (rp1_pll_set_pri(clk, sc, fin, fout, flags));
	}

	/* Everything else is in use by the system, see above. */
	freq = fin;
	error = rp1_pll_recalc(clk, &freq);
	if (error == 0)
		error = rp1_clk_check_freq(*fout, freq, flags);
	if (error == 0)
		*fout = freq;
	return (error);
}

static int
rp1_pll_set_gate(struct clknode *clk, bool enable)
{
	struct rp1_pll_sc *sc;
	uint32_t val;

	/* Only the secondary divider has a reset, the rest is never stopped. */
	sc = clknode_get_softc(clk);
	if (sc->type != RP1_PLL_TYPE_SEC || !enable)
		return (0);

	DEVICE_LOCK(clk);
	RD4(clk, sc->base + PLL_SEC, &val);
	if ((val & PLL_SEC_RST) != 0)
		WR4(clk, sc->base + PLL_SEC, val & ~PLL_SEC_RST);
	DEVICE_UNLOCK(clk);
	return (0);
}

static clknode_method_t rp1_pll_methods[] = {
	CLKNODEMETHOD(clknode_init,		rp1_pll_init),
	CLKNODEMETHOD(clknode_recalc_freq,	rp1_pll_recalc),
	CLKNODEMETHOD(clknode_set_freq,		rp1_pll_set_freq),
	CLKNODEMETHOD(clknode_set_gate,		rp1_pll_set_gate),
	CLKNODEMETHOD_END
};
DEFINE_CLASS_1(rp1_pll_clknode, rp1_pll_clknode_class, rp1_pll_methods,
    sizeof(struct rp1_pll_sc), clknode_class);

/*
 * Peripheral clocks: a mux followed by a divider and a gate.
 */
static void
rp1_periph_write_mux(struct clknode *clk, struct rp1_periph_sc *sc, int idx)
{
	uint32_t ctrl, sel;
	int i;

	DEVICE_LOCK(clk);
	RD4(clk, sc->ctrl, &ctrl);
	if (sc->sel != 0) {
		ctrl &= ~CLK_CTRL_SRC_MASK;
		ctrl |= idx;
		WR4(clk, sc->ctrl, ctrl);
		for (i = 0; i < 100; i++) {
			RD4(clk, sc->sel, &sel);
			if (sel == (1U << idx))
				break;
			DELAY(1);
		}
	} else {
		/* This mux is not glitchless, stop the clock. */
		WR4(clk, sc->ctrl, ctrl & ~CLK_CTRL_ENABLE);
		DELAY(1);
		ctrl &= ~(CLK_CTRL_AUXSRC_MASK | CLK_CTRL_SRC_MASK);
		ctrl |= idx << CLK_CTRL_AUXSRC_SHIFT | CLK_CTRL_SRC_AUX;
		WR4(clk, sc->ctrl, ctrl & ~CLK_CTRL_ENABLE);
		DELAY(1);
		WR4(clk, sc->ctrl, ctrl);
	}
	DEVICE_UNLOCK(clk);
}

static int
rp1_periph_init(struct clknode *clk, device_t dev)
{
	struct rp1_periph_sc *sc;
	const char **parents;
	uint32_t val;
	int idx, n;

	sc = clknode_get_softc(clk);
	if (sc->sel != 0) {
		RD4(clk, sc->sel, &val);
		idx = ffs(val) - 1;
	} else {
		RD4(clk, sc->ctrl, &val);
		idx = (val & CLK_CTRL_AUXSRC_MASK) >> CLK_CTRL_AUXSRC_SHIFT;
	}

	/* Move away from sources that are not implemented. */
	parents = clknode_get_parent_names(clk);
	n = clknode_get_parents_num(clk);
	if (idx < 0 || idx >= n || parents[idx] == NULL) {
		for (idx = 0; parents[idx] == NULL; idx++)
			;
		rp1_periph_write_mux(clk, sc, idx);
	}
	clknode_init_parent_idx(clk, idx);
	return (0);
}

static int
rp1_periph_set_mux(struct clknode *clk, int idx)
{
	rp1_periph_write_mux(clk, clknode_get_softc(clk), idx);
	return (0);
}

static int
rp1_periph_set_gate(struct clknode *clk, bool enable)
{
	struct rp1_periph_sc *sc;
	uint32_t val;

	sc = clknode_get_softc(clk);

	/* The clocks of the internal buses always run. */
	if (sc->sel != 0)
		return (0);

	DEVICE_LOCK(clk);
	RD4(clk, sc->ctrl, &val);
	if (enable)
		val |= CLK_CTRL_ENABLE;
	else
		val &= ~CLK_CTRL_ENABLE;
	WR4(clk, sc->ctrl, val);
	DEVICE_UNLOCK(clk);
	return (0);
}

static int
rp1_periph_recalc(struct clknode *clk, uint64_t *freq)
{
	struct rp1_periph_sc *sc;
	uint64_t div;
	uint32_t val;

	sc = clknode_get_softc(clk);
	RD4(clk, sc->div, &val);
	div = (uint64_t)val << 32;
	if (sc->frac != 0) {
		RD4(clk, sc->frac, &val);
		div |= val;
	}
	/* The hardware has 16 bits of fraction, at the top of the register. */
	div >>= 16;
	*freq = div == 0 ? 0 : (*freq << 16) / div;
	return (0);
}

static int
rp1_periph_set_freq(struct clknode *clk, uint64_t fin, uint64_t *fout,
    int flags, int *stop)
{
	struct rp1_periph_sc *sc;
	struct clknode *parent;
	const char **parents;
	uint64_t best, best_diff, diff, div, freq, pfreq;
	uint32_t best_div, best_frac, frac, old_div;
	int best_idx, cur, error, i, idx, n;

	sc = clknode_get_softc(clk);
	*stop = 1;
	if (*fout == 0)
		return (ERANGE);

	parents = clknode_get_parent_names(clk);
	n = clknode_get_parents_num(clk);
	cur = clknode_get_parent_idx(clk);
	best = 0;
	best_diff = UINT64_MAX;
	best_div = 0;
	best_frac = 0;
	best_idx = cur;

	/* Start with the current parent, which wins if it is good enough. */
	for (i = 0; i < n; i++) {
		idx = (cur + i) % n;
		if (parents[idx] == NULL)
			continue;
		parent = clknode_find_by_name(parents[idx]);
		if (parent == NULL || clknode_get_freq(parent, &pfreq) != 0 ||
		    pfreq == 0)
			continue;
		if (sc->frac != 0) {
			/* 16-bit fractional divider stored in bits [31:16]. */
			uint64_t max_q16 = ((uint64_t)sc->div_max << 16) |
			    0xffff;
			uint64_t div_q16;

			/* Round to the nearest one, but obey the caller. */
			div_q16 = pfreq << 16;
			if (CLK_SET_ROUND(flags) == CLK_SET_ROUND_DOWN)
				div_q16 = howmany(div_q16, *fout);
			else if (CLK_SET_ROUND(flags) == CLK_SET_ROUND_UP)
				div_q16 /= *fout;
			else
				div_q16 = (div_q16 + *fout / 2) / *fout;
			if (div_q16 < (1ULL << 16))
				div_q16 = 1ULL << 16;
			else if (div_q16 > max_q16)
				div_q16 = max_q16;
			div = div_q16 >> 16;
			frac = div_q16 & 0xffff;
			freq = (pfreq << 16) / div_q16;
		} else {
			div = MIN(howmany(pfreq, *fout), sc->div_max);
			frac = 0;
			freq = pfreq / div;
		}
		diff = freq > *fout ? freq - *fout : *fout - freq;
		if (diff < best_diff) {
			best = freq;
			best_diff = diff;
			best_div = div;
			best_frac = frac;
			best_idx = idx;
		}
	}
	if (best_div == 0)
		return (ERANGE);
	error = rp1_clk_check_freq(*fout, best, flags);
	if (error != 0)
		return (error);
	*fout = best;
	if ((flags & CLK_SET_DRYRUN) != 0)
		return (0);

	/*
	 * When changing the parent use the larger one of both dividers in the
	 * meantime, so that the clock doesn't run too fast.
	 */
	if (best_idx != cur) {
		DEVICE_LOCK(clk);
		RD4(clk, sc->div, &old_div);
		if (old_div < best_div)
			WR4(clk, sc->div, best_div);
		DEVICE_UNLOCK(clk);
		error = clknode_set_parent_by_idx(clk, best_idx);
		if (error != 0)
			return (error);
	}
	DEVICE_LOCK(clk);
	WR4(clk, sc->div, best_div);
	if (sc->frac != 0)
		WR4(clk, sc->frac, best_frac << 16);
	DEVICE_UNLOCK(clk);
	return (0);
}

/*
 * The I2S clock is the bit clock of the bus.  Its divider has no fraction, so
 * the audio PLL has to run at a multiple of it.
 */
static int
rp1_i2s_set_freq(struct clknode *clk, uint64_t fin, uint64_t *fout, int flags,
    int *stop)
{
	struct rp1_periph_sc *sc;
	struct clknode *core, *pri;
	uint64_t fcore, fpri, freq;
	uint32_t div;
	int error, idx;

	/* The smallest bit clocks are those of 8 kHz and 11.025 kHz. */
	if (*fout != 0 && *fout % (8000 * 32) == 0)
		fcore = PLL_AUDIO_FREQ_48000;
	else if (*fout != 0 && *fout % (11025 * 32) == 0)
		fcore = PLL_AUDIO_FREQ_44100;
	else
		return (rp1_periph_set_freq(clk, fin, fout, flags, stop));

	*stop = 1;
	sc = clknode_get_softc(clk);
	fpri = fcore / PLL_AUDIO_PRI_DIV;
	div = (fpri + *fout / 2) / *fout;
	div = MIN(MAX(div, 1), sc->div_max);
	freq = fpri / div;
	error = rp1_clk_check_freq(*fout, freq, flags);
	if (error != 0)
		return (error);
	*fout = freq;
	if ((flags & CLK_SET_DRYRUN) != 0)
		return (0);

	core = clknode_find_by_name("rp1_pll_audio_core");
	pri = clknode_find_by_name("rp1_pll_audio");
	idx = 1;
	KASSERT(strcmp(clknode_get_parent_names(clk)[idx],
	    "rp1_pll_audio") == 0, ("%s: wrong parent", __func__));
	if (core == NULL || pri == NULL)
		return (ENXIO);
	/* Other users of the PLL make this fail. */
	error = clknode_set_freq(core, fcore, CLK_SET_ROUND_ANY, 1);
	if (error == 0)
		error = clknode_set_freq(pri, fpri, CLK_SET_ROUND_ANY, 1);
	if (error != 0)
		return (error);
	DEVICE_LOCK(clk);
	WR4(clk, sc->div, div);
	DEVICE_UNLOCK(clk);
	return (clknode_set_parent_by_idx(clk, idx));
}

static clknode_method_t rp1_periph_methods[] = {
	CLKNODEMETHOD(clknode_init,		rp1_periph_init),
	CLKNODEMETHOD(clknode_set_gate,		rp1_periph_set_gate),
	CLKNODEMETHOD(clknode_set_mux,		rp1_periph_set_mux),
	CLKNODEMETHOD(clknode_recalc_freq,	rp1_periph_recalc),
	CLKNODEMETHOD(clknode_set_freq,		rp1_periph_set_freq),
	CLKNODEMETHOD_END
};
DEFINE_CLASS_1(rp1_periph_clknode, rp1_periph_clknode_class,
    rp1_periph_methods, sizeof(struct rp1_periph_sc), clknode_class);

static clknode_method_t rp1_i2s_methods[] = {
	CLKNODEMETHOD(clknode_set_freq,		rp1_i2s_set_freq),
	CLKNODEMETHOD_END
};
DEFINE_CLASS_1(rp1_i2s_clknode, rp1_i2s_clknode_class, rp1_i2s_methods,
    sizeof(struct rp1_periph_sc), rp1_periph_clknode_class);

/*
 * Clock tree.  The first parent of the system PLL is filled in when attaching.
 */
#define	RP1_XOSC	"rp1_xosc"

static const char *sys_core_parents[] = { "rp1_pll_sys_core" };
static const char *audio_core_parents[] = { "rp1_pll_audio_core" };
static const char *pll_sys_parents[] = { "rp1_pll_sys" };
static const char *clk_sys_parents[] = { RP1_XOSC, NULL, "rp1_pll_sys" };
static const char *clk_uart_parents[] = { "rp1_pll_sys_pri_ph", NULL, RP1_XOSC };
static const char *clk_eth_parents[] = { "rp1_pll_sys_sec", "rp1_pll_sys" };
static const char *clk_pwm_parents[] = { NULL, NULL, RP1_XOSC };
static const char *clk_i2s_parents[] = {
	RP1_XOSC, "rp1_pll_audio", "rp1_pll_audio_sec"
};
static const char *xosc_parents[] = { RP1_XOSC };

#define	RP1_PLL_BASE(_id, _name, _parents, _type, _base) {		\
	.clkdef = {							\
		.id = (_id),						\
		.name = (_name),					\
		.parent_names = (_parents),				\
		.parent_cnt = nitems(_parents),				\
		.flags = CLK_NODE_STATIC_STRINGS,			\
	},								\
	.type = (_type),						\
	.base = (_base),						\
}

#define	RP1_PLL(_id, _name, _parents, _type)				\
	RP1_PLL_BASE(_id, _name, _parents, _type, PLL_SYS)

static const struct rp1_pll_def rp1_plls[] = {
	RP1_PLL(RP1_PLL_SYS_CORE, "rp1_pll_sys_core", xosc_parents,
	    RP1_PLL_TYPE_CORE),
	RP1_PLL(RP1_PLL_SYS, "rp1_pll_sys", sys_core_parents,
	    RP1_PLL_TYPE_PRI),
	RP1_PLL(RP1_PLL_SYS_SEC, "rp1_pll_sys_sec", sys_core_parents,
	    RP1_PLL_TYPE_SEC),
	RP1_PLL_BASE(RP1_PLL_AUDIO_CORE, "rp1_pll_audio_core", xosc_parents,
	    RP1_PLL_TYPE_CORE, PLL_AUDIO),
	RP1_PLL_BASE(RP1_PLL_AUDIO, "rp1_pll_audio", audio_core_parents,
	    RP1_PLL_TYPE_PRI, PLL_AUDIO),
	RP1_PLL_BASE(RP1_PLL_AUDIO_SEC, "rp1_pll_audio_sec",
	    audio_core_parents, RP1_PLL_TYPE_SEC, PLL_AUDIO),
};

static struct clk_fixed_def rp1_pll_sys_pri_ph = {
	.clkdef = {
		.id = RP1_PLL_SYS_PRI_PH,
		.name = "rp1_pll_sys_pri_ph",
		.parent_names = pll_sys_parents,
		.parent_cnt = nitems(pll_sys_parents),
		.flags = CLK_NODE_STATIC_STRINGS,
	},
	.mult = 1,
	.div = 2,
};

#define	RP1_PERIPH(_id, _name, _parents, _base, _frac, _sel, _max) {	\
	.clkdef = {							\
		.id = (_id),						\
		.name = (_name),					\
		.parent_names = (_parents),				\
		.parent_cnt = nitems(_parents),				\
		.flags = CLK_NODE_STATIC_STRINGS,			\
	},								\
	.ctrl = (_base),						\
	.div = (_base) + 0x4,						\
	.frac = (_frac),						\
	.sel = (_sel),							\
	.div_max = (_max),						\
}

static const struct rp1_periph_def rp1_periphs[] = {
	RP1_PERIPH(RP1_CLK_SYS, "rp1_clk_sys", clk_sys_parents,
	    0x014, 0, 0x020, 0xffffff),
	RP1_PERIPH(RP1_CLK_SLOW_SYS, "rp1_clk_slow_sys", xosc_parents,
	    0x024, 0, 0x030, 0xff),
	RP1_PERIPH(RP1_CLK_UART, "rp1_clk_uart", clk_uart_parents,
	    0x054, 0, 0, 0xff),
	RP1_PERIPH(RP1_CLK_ETH, "rp1_clk_eth", clk_eth_parents,
	    0x064, 0, 0, 0xff),
	RP1_PERIPH(RP1_CLK_PWM0, "rp1_clk_pwm0", clk_pwm_parents,
	    0x074, 0x07c, 0, 0xffff),
	RP1_PERIPH(RP1_CLK_PWM1, "rp1_clk_pwm1", clk_pwm_parents,
	    0x084, 0x08c, 0, 0xffff),
	RP1_PERIPH(RP1_CLK_I2S, "rp1_clk_i2s", clk_i2s_parents,
	    0x0b4, 0, 0, 0xff),
	RP1_PERIPH(RP1_CLK_MIPI0_CFG, "rp1_clk_mipi0_cfg", xosc_parents,
	    0x0c4, 0, 0, 0xff),
	RP1_PERIPH(RP1_CLK_MIPI1_CFG, "rp1_clk_mipi1_cfg", xosc_parents,
	    0x0d4, 0, 0, 0xff),
	RP1_PERIPH(RP1_CLK_ETH_TSU, "rp1_clk_eth_tsu", xosc_parents,
	    0x134, 0, 0, 0xff),
	RP1_PERIPH(RP1_CLK_ADC, "rp1_clk_adc", xosc_parents,
	    0x144, 0, 0, 0xff),
	RP1_PERIPH(RP1_CLK_SDIO_TIMER, "rp1_clk_sdio_timer", xosc_parents,
	    0x154, 0, 0, 0xff),
	RP1_PERIPH(RP1_CLK_SDIO_ALT_SRC, "rp1_clk_sdio_alt_src",
	    pll_sys_parents, 0x164, 0, 0, 0xff),
};

static int
rp1_clk_probe(device_t dev)
{
	if (!ofw_bus_status_okay(dev))
		return (ENXIO);
	if (!ofw_bus_is_compatible(dev, "raspberrypi,rp1-clocks"))
		return (ENXIO);

	device_set_desc(dev, "RP1 clock controller");
	return (BUS_PROBE_DEFAULT);
}

static int
rp1_clk_register(struct rp1_clk_softc *sc)
{
	struct clk_fixed_def xosc;
	struct clknode *clknode;
	struct rp1_periph_sc *periph;
	struct rp1_pll_sc *pll;
	uint64_t freq;
	clk_t clk;
	int error, i;

	/*
	 * The name of the oscillator differs between device trees.  It cannot
	 * be stopped or changed, so use a copy with a name known here.
	 */
	error = clk_get_by_ofw_index(sc->dev, 0, 0, &clk);
	if (error != 0) {
		device_printf(sc->dev, "cannot get the oscillator clock\n");
		return (error);
	}
	error = clk_get_freq(clk, &freq);
	clk_release(clk);
	if (error != 0)
		return (error);

	memset(&xosc, 0, sizeof(xosc));
	xosc.clkdef.id = -1;
	xosc.clkdef.name = RP1_XOSC;
	xosc.clkdef.flags = CLK_NODE_STATIC_STRINGS;
	xosc.freq = freq;
	error = clknode_fixed_register(sc->clkdom, &xosc);
	if (error != 0)
		return (error);

	for (i = 0; i < nitems(rp1_plls); i++) {
		clknode = clknode_create(sc->clkdom, &rp1_pll_clknode_class,
		    &rp1_plls[i].clkdef);
		if (clknode == NULL)
			return (ENXIO);
		pll = clknode_get_softc(clknode);
		pll->type = rp1_plls[i].type;
		pll->base = rp1_plls[i].base;
		clknode_register(sc->clkdom, clknode);
	}
	error = clknode_fixed_register(sc->clkdom, &rp1_pll_sys_pri_ph);
	if (error != 0)
		return (error);

	for (i = 0; i < nitems(rp1_periphs); i++) {
		clknode = clknode_create(sc->clkdom,
		    rp1_periphs[i].clkdef.id == RP1_CLK_I2S ?
		    &rp1_i2s_clknode_class : &rp1_periph_clknode_class,
		    &rp1_periphs[i].clkdef);
		if (clknode == NULL)
			return (ENXIO);
		periph = clknode_get_softc(clknode);
		periph->ctrl = rp1_periphs[i].ctrl;
		periph->div = rp1_periphs[i].div;
		periph->frac = rp1_periphs[i].frac;
		periph->sel = rp1_periphs[i].sel;
		periph->div_max = rp1_periphs[i].div_max;
		clknode_register(sc->clkdom, clknode);
	}
	return (0);
}

static int
rp1_clk_attach(device_t dev)
{
	struct rp1_clk_softc *sc;
	int error, i, rid;

	sc = device_get_softc(dev);
	sc->dev = dev;

	rid = 0;
	sc->res = bus_alloc_resource_any(dev, SYS_RES_MEMORY, &rid, RF_ACTIVE);
	if (sc->res == NULL) {
		device_printf(dev, "cannot allocate memory resource\n");
		return (ENXIO);
	}
	mtx_init(&sc->mtx, device_get_nameunit(dev), NULL, MTX_DEF);

	if ((bus_read_4(sc->res, PLL_SYS + PLL_CS) & PLL_CS_LOCK) == 0)
		device_printf(dev, "warning: system PLL is not locked\n");

	sc->clkdom = clkdom_create(dev);
	error = rp1_clk_register(sc);
	if (error == 0)
		error = clkdom_finit(sc->clkdom);
	if (error != 0) {
		/* Clocks cannot be deregistered, leave everything around. */
		device_printf(dev, "cannot register clocks: %d\n", error);
		return (0);
	}
	if (bootverbose) {
		clkdom_dump(sc->clkdom);
		for (i = 0; i < nitems(rp1_periphs); i++)
			device_printf(dev, "%s: ctrl 0x%08x, div 0x%08x\n",
			    rp1_periphs[i].clkdef.name,
			    bus_read_4(sc->res, rp1_periphs[i].ctrl),
			    bus_read_4(sc->res, rp1_periphs[i].div));
	}

	clk_set_assigned(dev, ofw_bus_get_node(dev));
	return (0);
}

static int
rp1_clk_write_4(device_t dev, bus_addr_t addr, uint32_t val)
{
	struct rp1_clk_softc *sc;

	sc = device_get_softc(dev);
	bus_write_4(sc->res, addr, val);
	return (0);
}

static int
rp1_clk_read_4(device_t dev, bus_addr_t addr, uint32_t *val)
{
	struct rp1_clk_softc *sc;

	sc = device_get_softc(dev);
	*val = bus_read_4(sc->res, addr);
	return (0);
}

static void
rp1_clk_device_lock(device_t dev)
{
	struct rp1_clk_softc *sc;

	sc = device_get_softc(dev);
	mtx_lock(&sc->mtx);
}

static void
rp1_clk_device_unlock(device_t dev)
{
	struct rp1_clk_softc *sc;

	sc = device_get_softc(dev);
	mtx_unlock(&sc->mtx);
}

static device_method_t rp1_clk_methods[] = {
	/* Device interface */
	DEVMETHOD(device_probe,		rp1_clk_probe),
	DEVMETHOD(device_attach,	rp1_clk_attach),

	/* clkdev interface */
	DEVMETHOD(clkdev_write_4,	rp1_clk_write_4),
	DEVMETHOD(clkdev_read_4,	rp1_clk_read_4),
	DEVMETHOD(clkdev_device_lock,	rp1_clk_device_lock),
	DEVMETHOD(clkdev_device_unlock,	rp1_clk_device_unlock),

	DEVMETHOD_END
};

DEFINE_CLASS_0(rp1_clk, rp1_clk_driver, rp1_clk_methods,
    sizeof(struct rp1_clk_softc));
EARLY_DRIVER_MODULE(rp1_clk, simplebus, rp1_clk_driver, 0, 0,
    BUS_PASS_BUS + BUS_PASS_ORDER_MIDDLE);
