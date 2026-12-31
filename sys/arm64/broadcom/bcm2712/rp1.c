/*-
 * SPDX-License-Identifier: ISC
 *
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
 * RP1, the south bridge of the Raspberry Pi 5.
 *
 * The RP1 is a PCIe device.  BAR 1 holds the registers of a number of on-chip
 * peripherals that are described by the device tree, below the node of the
 * PCIe controller.  They are attached here as if they were on a simplebus, so
 * that the regular FDT drivers can be used.  Their interrupts are delivered
 * as MSI-X messages, with a small interrupt controller in front of these.
 *
 * Interrupt handling derived from the OpenBSD rpone(4) driver.
 */

#include <sys/param.h>
#include <sys/systm.h>
#include <sys/bus.h>
#include <sys/kernel.h>
#include <sys/lock.h>
#include <sys/malloc.h>
#include <sys/module.h>
#include <sys/mutex.h>
#include <sys/proc.h>
#include <sys/rman.h>

#include <machine/bus.h>
#include <machine/intr.h>
#include <machine/resource.h>

#include <dev/fdt/simplebus.h>
#include <dev/ofw/openfirm.h>
#include <dev/ofw/ofw_bus.h>
#include <dev/ofw/ofw_bus_subr.h>
#include <dev/pci/pcireg.h>
#include <dev/pci/pcivar.h>

#include "pic_if.h"

#define	RP1_VENDOR_ID		0x1de4
#define	RP1_DEVICE_ID		0x0001

#define	RP1_PERIPH_BAR		PCIR_BAR(1)
#define	RP1_SRAM_BAR		PCIR_BAR(2)
#define	RP1_NIRQS		61

/* The peripherals are at this address on the internal bus. */
#define	RP1_PERIPH_BASE		0x40000000u

/* Offsets and first interrupt of the I2S controllers */
#define	RP1_I2S0_BASE		0xa0000
#define	RP1_I2S1_BASE		0xa4000
#define	RP1_I2S2_BASE		0xa8000
#define	RP1_I2S0_IRQ		14

#define	RP1_SYSINFO_CHIP_ID	0x000000

#define	RP1_MSIX_CFG(x)		(0x108008 + (x) * 4)
#define	RP1_MSIX_CFG_SET(x)	(RP1_MSIX_CFG(x) + 0x800)
#define	RP1_MSIX_CFG_CLR(x)	(RP1_MSIX_CFG(x) + 0xc00)
#define	 RP1_MSIX_CFG_ENABLE	(1 << 0)
#define	 RP1_MSIX_CFG_IACK	(1 << 2)
#define	 RP1_MSIX_CFG_IACK_EN	(1 << 3)

/* Interrupt types as used by the device tree. */
#define	RP1_IRQ_TYPE_EDGE_RISING 1
#define	RP1_IRQ_TYPE_LEVEL_HIGH	4

/* Order to attach the children in, providers first. */
enum {
	RP1_ORDER_FIXED_CLOCK,
	RP1_ORDER_CLOCKS,
	RP1_ORDER_GPIO,
	RP1_ORDER_OTHER
};

struct rp1_softc;

struct rp1_irqsrc {
	struct intr_irqsrc	isrc;
	struct rp1_softc	*sc;
	struct resource		*res;
	void			*cookie;
	u_int			irq;
	bool			level;
};

struct rp1_softc {
	device_t		dev;
	struct resource		*msix_res;
	struct resource		*pba_res;
	struct resource		*periph_res;
	struct resource		*sram_res;
	rman_res_t		periph_size;
	rman_res_t		sram_size;
	struct rman		mem_rman;
	phandle_t		intr_xref;
	struct rp1_irqsrc	irqs[RP1_NIRQS];
};

static int
rp1_probe(device_t dev)
{
	if (pci_get_vendor(dev) != RP1_VENDOR_ID ||
	    pci_get_device(dev) != RP1_DEVICE_ID)
		return (ENXIO);

	device_set_desc(dev, "Raspberry Pi RP1 south bridge");
	return (BUS_PROBE_DEFAULT);
}

/*
 * Device tree lookup.
 */

/*
 * Find the node holding the peripherals.  Depending on the origin of the
 * device tree this is either a child of the PCIe controller node, or further
 * down in a representation of the PCI hierarchy.  The name varies as well, so
 * look for the parent of the clock controller.
 */
static phandle_t
rp1_find_periph_node(phandle_t node)
{
	phandle_t child, found;

	for (child = OF_child(node); child > 0; child = OF_peer(child)) {
		if (ofw_bus_node_is_compatible(child,
		    "raspberrypi,rp1-clocks"))
			return (node);
		found = rp1_find_periph_node(child);
		if (found != 0)
			return (found);
	}
	return (0);
}

static phandle_t
rp1_find_node(device_t dev)
{
	devclass_t pci_devclass;
	device_t parent;
	phandle_t node;

	/* The closest ancestor with a node is a bridge or the controller. */
	pci_devclass = devclass_find("pci");
	for (parent = dev; parent != NULL; parent = device_get_parent(parent)) {
		/*
		 * Only bridges and functions have a node.  The host controller
		 * must not be asked about a bus, it expects a PCI device.
		 */
		if (device_get_devclass(parent) == pci_devclass)
			continue;
		node = ofw_bus_get_node(parent);
		if (node <= 0)
			continue;
		node = rp1_find_periph_node(node);
		if (node != 0)
			return (node);
		/* Do not leave the PCIe controller. */
		if (ofw_bus_is_compatible(parent, "brcm,bcm2712-pcie"))
			break;
	}
	return (0);
}

/* The node peripherals refer to as their interrupt controller. */
static phandle_t
rp1_find_intr_node(phandle_t node)
{
	for (; node > 0; node = OF_parent(node)) {
		if (OF_hasprop(node, "interrupt-controller"))
			return (node);
	}
	return (0);
}

/*
 * Peripherals.
 */
static int
rp1_child_mem(struct rp1_softc *sc, phandle_t node, struct resource_list *rl)
{
	struct simplebus_softc *sbus;
	pcell_t *reg;
	ssize_t nreg;
	uint64_t addr, size;
	u_int acells, i, j, rid, tuple;

	sbus = device_get_softc_class(sc->dev, &simplebus_driver);
	acells = sbus->acells;
	tuple = acells + sbus->scells;
	nreg = OF_getencprop_alloc_multi(node, "reg", sizeof(*reg),
	    (void **)&reg);
	if (nreg <= 0)
		return (0);
	if (tuple == 0 || nreg % tuple != 0) {
		OF_prop_free(reg);
		return (EINVAL);
	}

	for (i = 0, rid = 0; i < nreg; i += tuple, rid++) {
		addr = size = 0;
		for (j = 0; j < acells; j++)
			addr = addr << 32 | reg[i + j];
		for (; j < tuple; j++)
			size = size << 32 | reg[i + j];

		/* The upper half of the address depends on the device tree. */
		addr = (uint32_t)addr;
		if (addr < RP1_PERIPH_BASE || size == 0)
			continue;
		addr -= RP1_PERIPH_BASE;
		if (addr < sc->periph_size) {
			if (size > sc->periph_size - addr)
				continue;
		} else if (sc->sram_res != NULL &&
		    addr - sc->periph_size < sc->sram_size) {
			if (size > sc->sram_size - (addr - sc->periph_size))
				continue;
		} else {
			continue;
		}
		resource_list_add(rl, SYS_RES_MEMORY, rid, addr,
		    addr + size - 1, size);
	}
	OF_prop_free(reg);
	return (0);
}

/*
 * The device tree of the vendor doesn't have the interrupts of the I2S
 * controllers, as they are only used with DMA there.
 */
static void
rp1_child_i2s_intr(struct rp1_softc *sc, phandle_t node,
    struct resource_list *rl)
{
	struct resource_list_entry *rle;
	pcell_t intr[2];
	u_int irq;

	if (!ofw_bus_node_is_compatible(node, "snps,designware-i2s"))
		return;
	rle = resource_list_find(rl, SYS_RES_MEMORY, 0);
	if (rle == NULL)
		return;
	switch (rle->start) {
	case RP1_I2S0_BASE:
	case RP1_I2S1_BASE:
	case RP1_I2S2_BASE:
		intr[0] = RP1_I2S0_IRQ + (rle->start - RP1_I2S0_BASE) /
		    (RP1_I2S1_BASE - RP1_I2S0_BASE);
		break;
	default:
		return;
	}
	intr[1] = RP1_IRQ_TYPE_LEVEL_HIGH;
	irq = ofw_bus_map_intr(sc->dev, sc->intr_xref, 2, intr);
	resource_list_add(rl, SYS_RES_IRQ, 0, irq, irq, 1);
}

static void
rp1_child_intr(struct rp1_softc *sc, phandle_t node, struct resource_list *rl)
{
	pcell_t *intr;
	ssize_t nintr;
	u_int i, irq, rid;

	/* Not one of our interrupts. */
	if (OF_hasprop(node, "interrupts-extended") ||
	    OF_hasprop(node, "interrupt-parent")) {
		ofw_bus_intr_to_rl(sc->dev, node, rl, NULL);
		return;
	}

	/*
	 * Don't search for the interrupt parent, which may give the one of the
	 * PCIe controller.
	 */
	nintr = OF_getencprop_alloc_multi(node, "interrupts", sizeof(*intr),
	    (void **)&intr);
	if (nintr <= 0) {
		rp1_child_i2s_intr(sc, node, rl);
		return;
	}
	for (i = 0, rid = 0; i + 1 < nintr; i += 2, rid++) {
		irq = ofw_bus_map_intr(sc->dev, sc->intr_xref, 2, &intr[i]);
		resource_list_add(rl, SYS_RES_IRQ, rid, irq, irq, 1);
	}
	OF_prop_free(intr);
}

/*
 * Expose child regions (such as shmem@ff00 for rp1_firmware) described under
 * an mmio-sram node when the dedicated SRAM BAR is available.  No hardware
 * registers are accessed here.
 */
static void
rp1_add_sram_children(struct rp1_softc *sc, phandle_t node)
{
	struct resource_list base_rl;
	struct resource_list_entry *rle;
	struct simplebus_devinfo *di;
	device_t child;
	phandle_t sub;
	pcell_t *reg;
	ssize_t nreg;
	uint64_t off, size;
	rman_res_t start;

	if (sc->sram_res == NULL)
		return;
	resource_list_init(&base_rl);
	if (rp1_child_mem(sc, node, &base_rl) != 0) {
		resource_list_free(&base_rl);
		return;
	}
	rle = resource_list_find(&base_rl, SYS_RES_MEMORY, 0);
	if (rle == NULL || rle->start < sc->periph_size) {
		resource_list_free(&base_rl);
		return;
	}

	for (sub = OF_child(node); sub > 0; sub = OF_peer(sub)) {
		nreg = OF_getencprop_alloc_multi(sub, "reg", sizeof(*reg),
		    (void **)&reg);
		if (nreg != 2) {
			if (nreg > 0)
				OF_prop_free(reg);
			continue;
		}
		off = reg[0];
		size = reg[1];
		OF_prop_free(reg);

		if (size == 0 || off > rle->count || size > rle->count - off)
			continue;
		start = rle->start + off;
		if (start - sc->periph_size >= sc->sram_size ||
		    size > sc->sram_size - (start - sc->periph_size))
			continue;

		di = malloc(sizeof(*di), M_DEVBUF, M_WAITOK | M_ZERO);
		if (ofw_bus_gen_setup_devinfo(&di->obdinfo, sub) != 0) {
			free(di, M_DEVBUF);
			continue;
		}
		resource_list_init(&di->rl);
		resource_list_add(&di->rl, SYS_RES_MEMORY, 0, start,
		    start + size - 1, size);

		child = device_add_child_ordered(sc->dev, RP1_ORDER_OTHER,
		    NULL, DEVICE_UNIT_ANY);
		if (child == NULL) {
			device_printf(sc->dev, "<%s>: cannot add sram child\n",
			    di->obdinfo.obd_name);
			resource_list_free(&di->rl);
			ofw_bus_gen_destroy_devinfo(&di->obdinfo);
			free(di, M_DEVBUF);
			continue;
		}
		device_set_ivars(child, di);
	}
	resource_list_free(&base_rl);
}

static void
rp1_add_child(struct rp1_softc *sc, phandle_t node)
{
	struct simplebus_devinfo *di;
	device_t child;
	int order;

	/* The shared SRAM lives on its own BAR (PCIR_BAR(2)). */
	if (ofw_bus_node_is_compatible(node, "mmio-sram")) {
		rp1_add_sram_children(sc, node);
		return;
	}
	if (!OF_hasprop(node, "compatible"))
		return;

	di = malloc(sizeof(*di), M_DEVBUF, M_WAITOK | M_ZERO);
	if (ofw_bus_gen_setup_devinfo(&di->obdinfo, node) != 0) {
		free(di, M_DEVBUF);
		return;
	}
	resource_list_init(&di->rl);
	if (rp1_child_mem(sc, node, &di->rl) != 0)
		device_printf(sc->dev, "<%s>: malformed reg property\n",
		    di->obdinfo.obd_name);
	rp1_child_intr(sc, node, &di->rl);

	if (ofw_bus_node_is_compatible(node, "fixed-clock"))
		order = RP1_ORDER_FIXED_CLOCK;
	else if (ofw_bus_node_is_compatible(node, "raspberrypi,rp1-clocks"))
		order = RP1_ORDER_CLOCKS;
	else if (ofw_bus_node_is_compatible(node, "raspberrypi,rp1-gpio"))
		order = RP1_ORDER_GPIO;
	else
		order = RP1_ORDER_OTHER;

	child = device_add_child_ordered(sc->dev, order, NULL,
	    DEVICE_UNIT_ANY);
	if (child == NULL) {
		device_printf(sc->dev, "<%s>: cannot add device\n",
		    di->obdinfo.obd_name);
		resource_list_free(&di->rl);
		ofw_bus_gen_destroy_devinfo(&di->obdinfo);
		free(di, M_DEVBUF);
		return;
	}
	device_set_ivars(child, di);
}

/*
 * Interrupt controller.
 */
static int
rp1_intr(void *arg)
{
	struct rp1_irqsrc *ri;

	ri = arg;
	if (intr_isrc_dispatch(&ri->isrc, curthread->td_intr_frame) != 0) {
		bus_write_4(ri->sc->periph_res, RP1_MSIX_CFG_CLR(ri->irq),
		    RP1_MSIX_CFG_ENABLE);
		device_printf(ri->sc->dev, "stray interrupt %u disabled\n",
		    ri->irq);
	}
	return (FILTER_HANDLED);
}

static void
rp1_pic_enable_intr(device_t dev, struct intr_irqsrc *isrc)
{
	struct rp1_irqsrc *ri;

	ri = (struct rp1_irqsrc *)isrc;
	bus_write_4(ri->sc->periph_res, RP1_MSIX_CFG_SET(ri->irq),
	    RP1_MSIX_CFG_ENABLE);
}

static void
rp1_pic_disable_intr(device_t dev, struct intr_irqsrc *isrc)
{
	struct rp1_irqsrc *ri;

	ri = (struct rp1_irqsrc *)isrc;
	bus_write_4(ri->sc->periph_res, RP1_MSIX_CFG_CLR(ri->irq),
	    RP1_MSIX_CFG_ENABLE);
}

/*
 * For level triggered interrupts the next message is only sent after the
 * previous one is acknowledged, hence there is no need to mask anything while
 * a handler is running.  If the interrupt is still asserted at that point a
 * new message is generated.
 */
static void
rp1_pic_ack(struct rp1_irqsrc *ri)
{
	if (ri->level)
		bus_write_4(ri->sc->periph_res, RP1_MSIX_CFG_SET(ri->irq),
		    RP1_MSIX_CFG_IACK);
}

static void
rp1_pic_pre_ithread(device_t dev, struct intr_irqsrc *isrc)
{
}

static void
rp1_pic_post_ithread(device_t dev, struct intr_irqsrc *isrc)
{
	rp1_pic_ack((struct rp1_irqsrc *)isrc);
}

static void
rp1_pic_post_filter(device_t dev, struct intr_irqsrc *isrc)
{
	rp1_pic_ack((struct rp1_irqsrc *)isrc);
}

static int
rp1_pic_decode(struct intr_map_data *data, u_int *irqp, bool *levelp)
{
	struct intr_map_data_fdt *daf;

	if (data == NULL || data->type != INTR_MAP_DATA_FDT)
		return (ENOTSUP);
	daf = (struct intr_map_data_fdt *)data;
	if (daf->ncells != 2 || daf->cells[0] >= RP1_NIRQS)
		return (EINVAL);

	*irqp = daf->cells[0];
	switch (daf->cells[1]) {
	case RP1_IRQ_TYPE_LEVEL_HIGH:
		*levelp = true;
		break;
	case RP1_IRQ_TYPE_EDGE_RISING:
		*levelp = false;
		break;
	default:
		return (EINVAL);
	}
	return (0);
}

static int
rp1_pic_map_intr(device_t dev, struct intr_map_data *data,
    struct intr_irqsrc **isrcp)
{
	struct rp1_softc *sc;
	bool level;
	u_int irq;
	int error;

	sc = device_get_softc(dev);
	error = rp1_pic_decode(data, &irq, &level);
	if (error != 0)
		return (error);
	*isrcp = &sc->irqs[irq].isrc;
	return (0);
}

static int
rp1_pic_setup_intr(device_t dev, struct intr_irqsrc *isrc,
    struct resource *res, struct intr_map_data *data)
{
	struct rp1_irqsrc *ri;
	bool level;
	u_int irq;
	int error;

	ri = (struct rp1_irqsrc *)isrc;
	error = rp1_pic_decode(data, &irq, &level);
	if (error != 0)
		return (error);
	if (irq != ri->irq)
		return (EINVAL);
	if (isrc->isrc_handlers != 0)
		return (level == ri->level ? 0 : EINVAL);

	ri->level = level;
	bus_write_4(ri->sc->periph_res,
	    level ? RP1_MSIX_CFG_SET(irq) : RP1_MSIX_CFG_CLR(irq),
	    RP1_MSIX_CFG_IACK_EN);
	/* Get rid of a stale message that would block new ones. */
	rp1_pic_ack(ri);
	return (0);
}

static int
rp1_setup_msix(struct rp1_softc *sc)
{
	struct rp1_irqsrc *ri;
	int count, error, i, rid;

	count = RP1_NIRQS;
	error = pci_alloc_msix(sc->dev, &count);
	if (error != 0 || count != RP1_NIRQS) {
		device_printf(sc->dev, "cannot allocate %d MSI-X vectors\n",
		    RP1_NIRQS);
		return (error != 0 ? error : ENXIO);
	}

	for (i = 0; i < RP1_NIRQS; i++) {
		ri = &sc->irqs[i];
		ri->sc = sc;
		ri->irq = i;
		bus_write_4(sc->periph_res, RP1_MSIX_CFG_CLR(i),
		    RP1_MSIX_CFG_ENABLE);

		error = intr_isrc_register(&ri->isrc, sc->dev, 0, "%s,%d",
		    device_get_nameunit(sc->dev), i);
		if (error != 0) {
			/* Not registered, the cleanup looks at this. */
			ri->isrc.isrc_dev = NULL;
			return (error);
		}

		rid = i + 1;
		ri->res = bus_alloc_resource_any(sc->dev, SYS_RES_IRQ, &rid,
		    RF_ACTIVE);
		if (ri->res == NULL) {
			device_printf(sc->dev, "cannot allocate interrupt\n");
			return (ENXIO);
		}
		error = bus_setup_intr(sc->dev, ri->res,
		    INTR_TYPE_MISC | INTR_MPSAFE, rp1_intr, NULL, ri,
		    &ri->cookie);
		if (error != 0) {
			device_printf(sc->dev, "cannot set up interrupt\n");
			return (error);
		}
	}

	if (intr_pic_register(sc->dev, sc->intr_xref) == NULL) {
		device_printf(sc->dev,
		    "cannot register interrupt controller\n");
		return (ENXIO);
	}
	OF_device_register_xref(sc->intr_xref, sc->dev);
	return (0);
}

/*
 * Undo a partial attach.  The interrupt sources cannot be deregistered while
 * the softc goes away otherwise.
 */
static void
rp1_teardown_msix(struct rp1_softc *sc)
{
	struct rp1_irqsrc *ri;
	int i;

	for (i = 0; i < RP1_NIRQS; i++) {
		ri = &sc->irqs[i];
		if (ri->cookie != NULL)
			bus_teardown_intr(sc->dev, ri->res, ri->cookie);
		if (ri->res != NULL)
			bus_release_resource(sc->dev, SYS_RES_IRQ, i + 1,
			    ri->res);
		if (ri->isrc.isrc_dev != NULL)
			intr_isrc_deregister(&ri->isrc);
	}
	pci_release_msi(sc->dev);
}

/*
 * Device interface.
 */
static int
rp1_attach(device_t dev)
{
	struct rp1_softc *sc;
	phandle_t child, intr_node, node;
	int error, rid;

	sc = device_get_softc(dev);
	sc->dev = dev;

	node = rp1_find_node(dev);
	if (node == 0) {
		device_printf(dev, "peripherals not found in device tree\n");
		return (ENXIO);
	}
	intr_node = rp1_find_intr_node(node);
	if (intr_node == 0) {
		device_printf(dev, "no interrupt controller node\n");
		return (ENXIO);
	}
	sc->intr_xref = OF_xref_from_node(intr_node);
	simplebus_init(dev, node);

	pci_enable_busmaster(dev);

	/* The MSI-X table has to be mapped to allocate vectors. */
	rid = pci_msix_table_bar(dev);
	if (rid == -1 || rid == RP1_PERIPH_BAR) {
		device_printf(dev, "unexpected MSI-X table location\n");
		error = ENXIO;
		goto fail;
	}
	sc->msix_res = bus_alloc_resource_any(dev, SYS_RES_MEMORY, &rid,
	    RF_ACTIVE);
	rid = pci_msix_pba_bar(dev);
	if (rid != pci_msix_table_bar(dev) && rid != RP1_PERIPH_BAR)
		sc->pba_res = bus_alloc_resource_any(dev, SYS_RES_MEMORY, &rid,
		    RF_ACTIVE);
	rid = RP1_PERIPH_BAR;
	sc->periph_res = bus_alloc_resource_any(dev, SYS_RES_MEMORY, &rid,
	    RF_ACTIVE);
	if (sc->msix_res == NULL || sc->periph_res == NULL) {
		device_printf(dev, "cannot allocate memory resources\n");
		error = ENXIO;
		goto fail;
	}
	sc->periph_size = rman_get_size(sc->periph_res);

	/* Optional shared SRAM BAR, mapped right after BAR 1 in mem_rman. */
	rid = RP1_SRAM_BAR;
	if (rid != pci_msix_table_bar(dev) && rid != pci_msix_pba_bar(dev)) {
		sc->sram_res = bus_alloc_resource_any(dev, SYS_RES_MEMORY,
		    &rid, RF_ACTIVE);
		if (sc->sram_res != NULL)
			sc->sram_size = rman_get_size(sc->sram_res);
	}
	device_printf(dev, "chip id 0x%08x\n",
	    bus_read_4(sc->periph_res, RP1_SYSINFO_CHIP_ID));

	/* Peripherals are allocated by their offset into the BAR. */
	sc->mem_rman.rm_type = RMAN_ARRAY;
	sc->mem_rman.rm_descr = "RP1 peripherals";
	error = rman_init(&sc->mem_rman);
	if (error != 0)
		goto fail;
	error = rman_manage_region(&sc->mem_rman, 0, sc->periph_size - 1);
	if (error != 0)
		goto fail_rman;
	if (sc->sram_res != NULL) {
		error = rman_manage_region(&sc->mem_rman, sc->periph_size,
		    sc->periph_size + sc->sram_size - 1);
		if (error != 0)
			goto fail_rman;
	}

	error = rp1_setup_msix(sc);
	if (error != 0)
		goto fail_msix;

	for (child = OF_child(node); child > 0; child = OF_peer(child))
		rp1_add_child(sc, child);
	bus_attach_children(dev);
	return (0);

fail_msix:
	rp1_teardown_msix(sc);
fail_rman:
	rman_fini(&sc->mem_rman);
fail:
	if (sc->sram_res != NULL)
		bus_release_resource(dev, SYS_RES_MEMORY, RP1_SRAM_BAR,
		    sc->sram_res);
	if (sc->periph_res != NULL)
		bus_release_resource(dev, SYS_RES_MEMORY, RP1_PERIPH_BAR,
		    sc->periph_res);
	if (sc->pba_res != NULL)
		bus_release_resource(dev, SYS_RES_MEMORY,
		    pci_msix_pba_bar(dev), sc->pba_res);
	if (sc->msix_res != NULL)
		bus_release_resource(dev, SYS_RES_MEMORY,
		    pci_msix_table_bar(dev), sc->msix_res);
	pci_disable_busmaster(dev);
	return (error);
}

/* An interrupt controller cannot be deregistered. */
static int
rp1_detach(device_t dev)
{
	return (EBUSY);
}

/*
 * Bus interface.
 */
static struct rman *
rp1_get_rman(device_t dev, int type, u_int flags)
{
	struct rp1_softc *sc;

	sc = device_get_softc(dev);
	return (type == SYS_RES_MEMORY ? &sc->mem_rman : NULL);
}

static struct resource *
rp1_alloc_resource(device_t dev, device_t child, int type, int rid,
    rman_res_t start, rman_res_t end, rman_res_t count, u_int flags)
{
	struct resource_list_entry *rle;
	struct simplebus_devinfo *di;

	if (RMAN_IS_DEFAULT_RANGE(start, end)) {
		if (device_get_parent(child) != dev ||
		    (di = device_get_ivars(child)) == NULL)
			return (NULL);
		rle = resource_list_find(&di->rl, type, rid);
		if (rle == NULL)
			return (NULL);
		start = rle->start;
		end = rle->end;
		count = rle->count;
	}

	if (type == SYS_RES_MEMORY)
		return (bus_generic_rman_alloc_resource(dev, child, type, rid,
		    start, end, count, flags));
	return (bus_generic_alloc_resource(dev, child, type, rid, start, end,
	    count, flags));
}

static int
rp1_release_resource(device_t dev, device_t child, struct resource *r)
{
	if (rman_get_type(r) == SYS_RES_MEMORY)
		return (bus_generic_rman_release_resource(dev, child, r));
	return (bus_generic_release_resource(dev, child, r));
}

static int
rp1_adjust_resource(device_t dev, device_t child, struct resource *r,
    rman_res_t start, rman_res_t end)
{
	if (rman_get_type(r) == SYS_RES_MEMORY)
		return (bus_generic_rman_adjust_resource(dev, child, r, start,
		    end));
	return (bus_generic_adjust_resource(dev, child, r, start, end));
}

static int
rp1_activate_resource(device_t dev, device_t child, struct resource *r)
{
	if (rman_get_type(r) == SYS_RES_MEMORY)
		return (bus_generic_rman_activate_resource(dev, child, r));
	return (bus_generic_activate_resource(dev, child, r));
}

static int
rp1_deactivate_resource(device_t dev, device_t child, struct resource *r)
{
	if (rman_get_type(r) == SYS_RES_MEMORY)
		return (bus_generic_rman_deactivate_resource(dev, child, r));
	return (bus_generic_deactivate_resource(dev, child, r));
}

static int
rp1_map_resource(device_t dev, device_t child, struct resource *r,
    struct resource_map_request *argsp, struct resource_map *map)
{
	struct resource_map_request args;
	struct rp1_softc *sc;
	rman_res_t length, start;
	int error;

	if (rman_get_type(r) != SYS_RES_MEMORY)
		return (bus_generic_map_resource(dev, child, r, argsp, map));

	/* Resources must be active to be mapped. */
	if ((rman_get_flags(r) & RF_ACTIVE) == 0)
		return (ENXIO);

	resource_init_map_request(&args);
	error = resource_validate_map_request(r, argsp, &args, &start,
	    &length);
	if (error != 0)
		return (error);

	sc = device_get_softc(dev);
	if (start < sc->periph_size) {
		if (length > sc->periph_size - start)
			return (EINVAL);
		args.offset = start;
		args.length = length;
		return (bus_map_resource(dev, sc->periph_res, &args, map));
	}
	if (sc->sram_res != NULL &&
	    start - sc->periph_size < sc->sram_size &&
	    length <= sc->sram_size - (start - sc->periph_size)) {
		args.offset = start - sc->periph_size;
		args.length = length;
		return (bus_map_resource(dev, sc->sram_res, &args, map));
	}
	return (EINVAL);
}

static int
rp1_unmap_resource(device_t dev, device_t child, struct resource *r,
    struct resource_map *map)
{
	struct rp1_softc *sc;

	if (rman_get_type(r) != SYS_RES_MEMORY)
		return (bus_generic_unmap_resource(dev, child, r, map));

	sc = device_get_softc(dev);
	if (sc->sram_res != NULL && rman_get_start(r) >= sc->periph_size)
		return (bus_unmap_resource(dev, sc->sram_res, map));
	return (bus_unmap_resource(dev, sc->periph_res, map));
}

static device_method_t rp1_methods[] = {
	/* Device interface */
	DEVMETHOD(device_probe,		rp1_probe),
	DEVMETHOD(device_attach,	rp1_attach),
	DEVMETHOD(device_detach,	rp1_detach),

	/* Bus interface */
	DEVMETHOD(bus_get_rman,		rp1_get_rman),
	DEVMETHOD(bus_alloc_resource,	rp1_alloc_resource),
	DEVMETHOD(bus_release_resource,	rp1_release_resource),
	DEVMETHOD(bus_adjust_resource,	rp1_adjust_resource),
	DEVMETHOD(bus_activate_resource, rp1_activate_resource),
	DEVMETHOD(bus_deactivate_resource, rp1_deactivate_resource),
	DEVMETHOD(bus_map_resource,	rp1_map_resource),
	DEVMETHOD(bus_unmap_resource,	rp1_unmap_resource),

	/* Interrupt controller interface */
	DEVMETHOD(pic_enable_intr,	rp1_pic_enable_intr),
	DEVMETHOD(pic_disable_intr,	rp1_pic_disable_intr),
	DEVMETHOD(pic_map_intr,		rp1_pic_map_intr),
	DEVMETHOD(pic_setup_intr,	rp1_pic_setup_intr),
	DEVMETHOD(pic_pre_ithread,	rp1_pic_pre_ithread),
	DEVMETHOD(pic_post_ithread,	rp1_pic_post_ithread),
	DEVMETHOD(pic_post_filter,	rp1_pic_post_filter),

	DEVMETHOD_END
};

DEFINE_CLASS_1(rp1, rp1_driver, rp1_methods, sizeof(struct rp1_softc),
    simplebus_driver);
DRIVER_MODULE(rp1, pci, rp1_driver, 0, 0);
MODULE_DEPEND(rp1, pci, 1, 1, 1);
