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
 * THIS SOFTWARE IS PROVIDED BY AUTHOR AND CONTRIBUTORS ``AS IS'' AND
 * ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE
 * IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR PURPOSE
 * ARE DISCLAIMED.  IN NO EVENT SHALL AUTHOR OR CONTRIBUTORS BE LIABLE
 * FOR ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL, EXEMPLARY, OR CONSEQUENTIAL
 * DAMAGES (INCLUDING, BUT NOT LIMITED TO, PROCUREMENT OF SUBSTITUTE GOODS
 * OR SERVICES; LOSS OF USE, DATA, OR PROFITS; OR BUSINESS INTERRUPTION)
 * HOWEVER CAUSED AND ON ANY THEORY OF LIABILITY, WHETHER IN CONTRACT, STRICT
 * LIABILITY, OR TORT (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY
 * OUT OF THE USE OF THIS SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF
 * SUCH DAMAGE.
 */

/*
 * Virtual GICv2 backend for FreeBSD arm64 vmm/bhyve (e.g. Raspberry Pi 5
 * BCM2712 / ARM GIC-400).
 *
 * The distributor is emulated.  The guest uses the virtual CPU interface of the
 * host's GIC (GICV) as its CPU interface.  The registers that control it (GICH)
 * are memory mapped, so the kernel can access them without help from EL2.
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
#include <sys/smp.h>

#include <vm/vm.h>
#include <vm/vm_param.h>
#include <vm/pmap.h>
#include <vm/vm_extern.h>
#include <vm/vm_map.h>
#include <vm/vm_page.h>

#include <machine/bus.h>
#include <machine/intr.h>
#include <machine/vmm.h>
#include <machine/vmm_instruction_emul.h>

#include <arm/arm/gic.h>
#include <arm/arm/gic_common.h>

#include <arm64/vmm/hyp.h>
#include <arm64/vmm/arm64.h>
#include <arm64/vmm/vmm_handlers.h>

#include <dev/vmm/vmm_dev.h>
#include <dev/vmm/vmm_mem.h>
#include <dev/vmm/vmm_vm.h>

#include "vgic.h"
#include "vgic_internal.h"
#include "vgic_v2_reg.h"

#include "vgic_if.h"

#define	VGIC_V2_PRV_IRQS	32
#define	VGIC_V2_SPI_COUNT	(VGIC_V2_NIRQS - VGIC_V2_PRV_IRQS)

/* Smallest sizes of the guest's register ranges */
#define	VGIC_V2_DIST_SIZE	0x1000
#define	VGIC_V2_CPU_SIZE	0x2000
#define	VGIC_V2_CPU_MAP_SIZE	0x1000	/* The rest is emulated */

/* The security extensions are not implemented, all interrupts are group 0. */
#define	VGIC_V2_CTLR_ENABLE	(1U << 0)

MALLOC_DEFINE(M_VGIC_V2, "ARM VMM VGIC V2", "ARM VMM VGIC V2");

struct vgic_v2_softc {
	device_t		gic_dev;
	struct resource		*hyp_res;	/* GICH */
	struct resource		*vcpu_res;	/* GICV */
	struct resource		*maint_irq;
	void			*maint_ih;
	u_int			nr_lrs;
};

static inline uint32_t
gich_read(struct vgic_v2_softc *sc, bus_size_t reg)
{
	return (bus_read_4(sc->hyp_res, reg));
}

static inline void
gich_write(struct vgic_v2_softc *sc, bus_size_t reg, uint32_t val)
{
	bus_write_4(sc->hyp_res, reg, val);
}

static struct vgic_v2_irq *
vgic_v2_get_irq(struct hyp *hyp, struct hypctx *hypctx, uint32_t irqid)
{
	if (irqid < VGIC_V2_PRV_IRQS) {
		if (hypctx == NULL || hypctx->vgic_cpu->v2.private_irqs == NULL)
			return (NULL);
		return (&hypctx->vgic_cpu->v2.private_irqs[irqid]);
	}
	if (irqid < VGIC_V2_NIRQS)
		return (&hyp->vgic->v2.irqs[irqid - VGIC_V2_PRV_IRQS]);
	return (NULL);
}

static inline bool
vgic_v2_is_sgi(const struct vgic_v2_irq *irq)
{
	return (irq->irq <= GIC_LAST_SGI);
}

static inline bool
vgic_v2_is_level(const struct vgic_v2_irq *irq)
{
	return ((irq->config & VGIC_CONFIG_MASK) == VGIC_CONFIG_LEVEL);
}

static bool
vgic_v2_irq_pending(const struct vgic_v2_irq *irq)
{
	if (vgic_v2_is_sgi(irq))
		return (irq->sgi_sources != 0);
	return (irq->pending || (vgic_v2_is_level(irq) && irq->level));
}

/*
 * Put an interrupt on the queue of the right vCPU, or take it off, after its
 * state has changed.  Adds the vCPUs that have to look at their queue to
 * *notify; the caller passes this to vgic_v2_notify() after dropping the lock.
 */
static void
vgic_v2_update_irq(struct hyp *hyp, struct vgic_v2_irq *irq, uint32_t *notify)
{
	struct hypctx *hypctx;
	struct vgic_v2_cpu *cpu;
	bool wanted;

	mtx_assert(&hyp->vgic->v2.mtx, MA_OWNED);

	if (irq->in_lr) {
		/*
		 * The vCPU is running with this interrupt in a list register
		 * and will call this function again when it stops.  Make it
		 * stop now if it wouldn't notice the change otherwise: only
		 * the end of a level triggered interrupt leaves the guest.
		 */
		if (!irq->enabled || irq->clear_pending || irq->clear_active ||
		    (!vgic_v2_is_level(irq) && vgic_v2_irq_pending(irq)))
			*notify |= 1U << irq->queue_vcpu;
		return;
	}

	wanted = irq->active || (irq->enabled && vgic_v2_irq_pending(irq));

	/* An active interrupt stays where it has been acknowledged. */
	if (irq->queue_vcpu >= 0 && (!wanted ||
	    (!irq->active && irq->queue_vcpu != irq->target_vcpu))) {
		cpu = &hyp->ctx[irq->queue_vcpu]->vgic_cpu->v2;
		TAILQ_REMOVE(&cpu->queue, irq, queue);
		irq->queue_vcpu = -1;
	}
	if (!wanted)
		return;
	if (irq->queue_vcpu < 0) {
		if (irq->target_vcpu < 0)
			return;
		hypctx = hyp->ctx[irq->target_vcpu];
		if (hypctx == NULL || hypctx->vgic_cpu->v2.private_irqs == NULL)
			return;
		TAILQ_INSERT_TAIL(&hypctx->vgic_cpu->v2.queue, irq, queue);
		irq->queue_vcpu = irq->target_vcpu;
	}
	*notify |= 1U << irq->queue_vcpu;
}

static void
vgic_v2_notify(struct hyp *hyp, uint32_t notify)
{
	int i;

	mtx_assert(&hyp->vgic->v2.mtx, MA_NOTOWNED);
	while ((i = ffs(notify)) != 0) {
		notify &= ~(1U << (i - 1));
		vcpu_notify_event(hyp->ctx[i - 1]->vcpu);
	}
}

/*
 * Host device
 */
static int
vgic_v2_maint_filter(void *arg)
{
	/*
	 * The interrupt has done its job by leaving the guest, and leaving the
	 * guest has removed its cause, see vgic_v2_sync_hwstate().
	 */
	return (FILTER_HANDLED);
}

static int
vgic_v2_probe(device_t dev)
{
	if (gic_get_vgic(dev) == 0 || gic_get_hw_rev(dev) != 2)
		return (ENXIO);
	device_set_desc(dev, "Virtual GIC v2");
	return (BUS_PROBE_DEFAULT);
}

static void
vgic_v2_release_resources(struct vgic_v2_softc *sc)
{
	if (sc->maint_irq != NULL)
		bus_release_resource(sc->gic_dev, SYS_RES_IRQ, 0,
		    sc->maint_irq);
	if (sc->vcpu_res != NULL)
		bus_release_resource(sc->gic_dev, SYS_RES_MEMORY, 3,
		    sc->vcpu_res);
	if (sc->hyp_res != NULL)
		bus_release_resource(sc->gic_dev, SYS_RES_MEMORY, 2,
		    sc->hyp_res);
	sc->maint_irq = sc->vcpu_res = sc->hyp_res = NULL;
}

static int
vgic_v2_attach(device_t dev)
{
	struct vgic_v2_softc *sc;
	int error, rid;

	/*
	 * The resources belong to the GIC.  It cannot allocate the maintenance
	 * interrupt itself as that needs a registered interrupt controller.
	 */
	sc = device_get_softc(dev);
	sc->gic_dev = device_get_parent(dev);
	rid = 2;
	sc->hyp_res = bus_alloc_resource_any(sc->gic_dev, SYS_RES_MEMORY, &rid,
	    RF_ACTIVE);
	/* Only mapped into guests */
	rid = 3;
	sc->vcpu_res = bus_alloc_resource_any(sc->gic_dev, SYS_RES_MEMORY, &rid,
	    0);
	rid = 0;
	sc->maint_irq = bus_alloc_resource_any(sc->gic_dev, SYS_RES_IRQ, &rid,
	    RF_ACTIVE);
	if (sc->hyp_res == NULL || sc->vcpu_res == NULL ||
	    sc->maint_irq == NULL) {
		device_printf(dev, "could not allocate resources\n");
		error = ENXIO;
		goto fail;
	}

	sc->nr_lrs = MIN((gich_read(sc, GICH_VTR) & GICH_VTR_LISTREGS_MASK) + 1,
	    VGIC_V2_MAX_LRS);
	/* The underflow interrupt is always pending with one list register. */
	if (sc->nr_lrs < 2) {
		device_printf(dev, "not enough list registers\n");
		error = ENXIO;
		goto fail;
	}

	error = bus_setup_intr(sc->gic_dev, sc->maint_irq,
	    INTR_TYPE_MISC | INTR_MPSAFE, vgic_v2_maint_filter, NULL, sc,
	    &sc->maint_ih);
	if (error != 0) {
		device_printf(dev, "could not setup the maintenance "
		    "interrupt: %d\n", error);
		goto fail;
	}
	if (bootverbose)
		device_printf(dev, "%u list registers\n", sc->nr_lrs);

	vgic_dev = dev;
	return (0);

fail:
	vgic_v2_release_resources(sc);
	return (error);
}

static int
vgic_v2_detach(device_t dev)
{
	struct vgic_v2_softc *sc;
	int error;

	sc = device_get_softc(dev);
	error = bus_teardown_intr(sc->gic_dev, sc->maint_irq, sc->maint_ih);
	if (error != 0)
		return (error);
	if (vgic_dev == dev)
		vgic_dev = NULL;
	vgic_v2_release_resources(sc);
	return (0);
}

static void
vgic_v2_init_cpu(void *arg)
{
	struct vgic_v2_softc *sc = arg;

	/* These registers are banked. */
	gich_write(sc, GICH_HCR, 0);
	for (u_int i = 0; i < sc->nr_lrs; i++)
		gich_write(sc, GICH_LR(i), 0);
}

static void
vgic_v2_init(device_t dev)
{
	smp_rendezvous(NULL, vgic_v2_init_cpu, NULL, device_get_softc(dev));
}

static int
vgic_v2_get_version(device_t dev)
{
	return (2);
}

/*
 * VM and vCPU life cycle
 */
static void
vgic_v2_vminit(device_t dev, struct hyp *hyp)
{
	mtx_init(&hyp->vgic->v2.mtx, "vgic v2", NULL, MTX_SPIN);
}

static void
vgic_v2_vmcleanup(device_t dev, struct hyp *hyp)
{
	mtx_destroy(&hyp->vgic->v2.mtx);
}

static void
vgic_v2_init_irq(struct vgic_v2_irq *irq, uint32_t irqid, int vcpuid)
{
	irq->irq = irqid;
	irq->target_vcpu = vcpuid;
	irq->target_mask = 1U << vcpuid;
	irq->queue_vcpu = -1;
	/* SGIs cannot be disabled. */
	irq->enabled = irqid <= GIC_LAST_SGI;
	irq->config = irqid <= GIC_LAST_SGI ? VGIC_CONFIG_EDGE :
	    VGIC_CONFIG_LEVEL;
}

/*
 * Called when a vCPU is created and for all existing vCPUs after
 * vgic_v2_attach_to_vm().
 */
static void
vgic_v2_cpuinit(device_t dev, struct hypctx *hypctx)
{
	struct vgic_v2 *vgic = &hypctx->hyp->vgic->v2;
	struct vgic_v2_cpu *cpu = &hypctx->vgic_cpu->v2;
	struct vgic_v2_irq *irqs;
	int i;

	if (cpu->private_irqs != NULL)
		return;
	irqs = mallocarray(VGIC_V2_PRV_IRQS, sizeof(*irqs), M_VGIC_V2,
	    M_WAITOK | M_ZERO);
	for (i = 0; i < VGIC_V2_PRV_IRQS; i++)
		vgic_v2_init_irq(&irqs[i], i, vcpu_vcpuid(hypctx->vcpu));

	/* The guest enables its CPU interface with GICC_CTLR and GICC_PMR. */
	mtx_lock_spin(&vgic->mtx);
	TAILQ_INIT(&cpu->queue);
	cpu->gich_vmcr = 0;
	cpu->gich_apr = 0;
	cpu->lr_used = 0;
	cpu->private_irqs = irqs;
	mtx_unlock_spin(&vgic->mtx);
}

static void
vgic_v2_cpucleanup(device_t dev, struct hypctx *hypctx)
{
	/* This is NULL if there never was an attached vGIC. */
	free(hypctx->vgic_cpu->v2.private_irqs, M_VGIC_V2);
	hypctx->vgic_cpu->v2.private_irqs = NULL;
}

static int
vgic_v2_max_cpu_count(device_t dev, struct hyp *hyp)
{
	return (MIN(vm_get_maxcpus(hyp->vm), VGIC_V2_MAX_CPUS));
}

/*
 * Distributor registers
 */
static void
vgic_v2_dist_ctlr_read(struct hypctx *hypctx, u_int offset, uint64_t *rval,
    void *arg)
{
	*rval = hypctx->hyp->vgic->v2.gicd_ctlr;
}

static void
vgic_v2_dist_ctlr_write(struct hypctx *hypctx, u_int offset, u_int shift,
    u_int size, uint64_t wval, void *arg)
{
	struct hyp *hyp = hypctx->hyp;
	struct vgic_v2 *vgic = &hyp->vgic->v2;
	struct hypctx *target;
	uint32_t notify;
	int i;

	notify = 0;
	mtx_lock_spin(&vgic->mtx);
	vgic->gicd_ctlr = wval & VGIC_V2_CTLR_ENABLE;
	for (i = 0; i < vgic_v2_max_cpu_count(NULL, hyp); i++) {
		target = hyp->ctx[i];
		if (target != NULL &&
		    target->vgic_cpu->v2.private_irqs != NULL &&
		    !TAILQ_EMPTY(&target->vgic_cpu->v2.queue))
			notify |= 1U << i;
	}
	mtx_unlock_spin(&vgic->mtx);
	vgic_v2_notify(hyp, notify);
}

static void
vgic_v2_dist_typer_read(struct hypctx *hypctx, u_int offset, uint64_t *rval,
    void *arg)
{
	*rval = (howmany(VGIC_V2_NIRQS, 32) - 1) |
	    ((vgic_v2_max_cpu_count(NULL, hypctx->hyp) - 1) << 5);
}

static void
vgic_v2_dist_iidr_read(struct hypctx *hypctx, u_int offset, uint64_t *rval,
    void *arg)
{
	*rval = 0x0200043bU;	/* GIC-400 */
}

static void
vgic_v2_dist_pidr2_read(struct hypctx *hypctx, u_int offset, uint64_t *rval,
    void *arg)
{
	*rval = 0x2U << 4;	/* GICv2 */
}

/* Registers with one bit for each interrupt */
enum vgic_v2_bit {
	VGIC_V2_ENABLED,
	VGIC_V2_PENDING,
	VGIC_V2_ACTIVE,
};

/*
 * Interrupts in the list registers of other vCPUs may have changed their state
 * without us.  Let these vCPUs leave the guest once to find out.  They are
 * running on other CPUs with preemption disabled, so this doesn't take long.
 */
static void
vgic_v2_sync_others(struct hypctx *hypctx, uint32_t base)
{
	struct hyp *hyp = hypctx->hyp;
	struct vgic_v2 *vgic = &hyp->vgic->v2;
	struct vgic_v2_cpu *cpu;
	struct vgic_v2_irq *irq;
	uint32_t notify;
	u_int gen[VGIC_V2_MAX_CPUS];
	int i;

	/* The caller has left the guest, its list registers are empty. */
	if (base < VGIC_V2_PRV_IRQS)
		return;
	notify = 0;
	mtx_lock_spin(&vgic->mtx);
	for (i = 0; i < 32; i++) {
		irq = vgic_v2_get_irq(hyp, hypctx, base + i);
		if (irq != NULL && irq->in_lr) {
			cpu = &hyp->ctx[irq->queue_vcpu]->vgic_cpu->v2;
			gen[irq->queue_vcpu] = cpu->sync_gen;
			notify |= 1U << irq->queue_vcpu;
		}
	}
	mtx_unlock_spin(&vgic->mtx);
	vgic_v2_notify(hyp, notify);
	while ((i = ffs(notify)) != 0) {
		i--;
		cpu = &hyp->ctx[i]->vgic_cpu->v2;
		while (atomic_load_acq_int(&cpu->sync_gen) == gen[i])
			cpu_spinwait();
		notify &= ~(1U << i);
	}
}

static uint64_t
vgic_v2_dist_read_bits(struct hypctx *hypctx, u_int offset,
    enum vgic_v2_bit bit)
{
	struct vgic_v2 *vgic = &hypctx->hyp->vgic->v2;
	struct vgic_v2_irq *irq;
	uint32_t base, val;
	bool set;
	u_int i;

	/* There are 0x80 bytes for each of these registers. */
	base = (offset & 0x7f) * 8;
	val = 0;
	if (bit != VGIC_V2_ENABLED)
		vgic_v2_sync_others(hypctx, base);
	mtx_lock_spin(&vgic->mtx);
	for (i = 0; i < 32; i++) {
		irq = vgic_v2_get_irq(hypctx->hyp, hypctx, base + i);
		if (irq == NULL)
			continue;
		switch (bit) {
		case VGIC_V2_ENABLED:
			set = irq->enabled;
			break;
		case VGIC_V2_PENDING:
			/* It may be in a list register again already. */
			set = vgic_v2_irq_pending(irq) ||
			    (!vgic_v2_is_sgi(irq) && !vgic_v2_is_level(irq) &&
			    irq->in_lr && irq->lr_pending &&
			    !irq->clear_pending);
			break;
		case VGIC_V2_ACTIVE:
			set = irq->active;
			break;
		}
		if (set)
			val |= 1U << i;
	}
	mtx_unlock_spin(&vgic->mtx);
	return (val);
}

static void
vgic_v2_dist_write_bits(struct hypctx *hypctx, u_int offset, uint32_t wval,
    enum vgic_v2_bit bit, bool set)
{
	struct hyp *hyp = hypctx->hyp;
	struct vgic_v2 *vgic = &hyp->vgic->v2;
	struct vgic_v2_irq *irq;
	uint32_t base, notify;
	u_int i;

	base = (offset & 0x7f) * 8;
	notify = 0;
	mtx_lock_spin(&vgic->mtx);
	for (i = 0; i < 32; i++) {
		if ((wval & (1U << i)) == 0)
			continue;
		irq = vgic_v2_get_irq(hyp, hypctx, base + i);
		if (irq == NULL)
			continue;
		switch (bit) {
		case VGIC_V2_ENABLED:
			if (vgic_v2_is_sgi(irq))
				continue;
			irq->enabled = set;
			break;
		case VGIC_V2_PENDING:
			/* SGIs have GICD_SPENDSGIR and GICD_CPENDSGIR. */
			if (vgic_v2_is_sgi(irq))
				continue;
			irq->pending = set;
			irq->clear_pending = !set && irq->in_lr;
			/* Don't take this for what was put into the LR. */
			if (set)
				irq->lr_pending = false;
			break;
		case VGIC_V2_ACTIVE:
			/* The list register has the state of a running vCPU. */
			if (irq->in_lr) {
				irq->clear_active = !set;
			} else {
				irq->active = set;
				irq->active_source = 0;
			}
			break;
		}
		vgic_v2_update_irq(hyp, irq, &notify);
	}
	mtx_unlock_spin(&vgic->mtx);
	vgic_v2_notify(hyp, notify);
}

static void
vgic_v2_dist_enabler_read(struct hypctx *hypctx, u_int offset, uint64_t *rval,
    void *arg)
{
	*rval = vgic_v2_dist_read_bits(hypctx, offset, VGIC_V2_ENABLED);
}

static void
vgic_v2_dist_isenabler_write(struct hypctx *hypctx, u_int offset, u_int shift,
    u_int size, uint64_t wval, void *arg)
{
	vgic_v2_dist_write_bits(hypctx, offset, wval, VGIC_V2_ENABLED, true);
}

static void
vgic_v2_dist_icenabler_write(struct hypctx *hypctx, u_int offset, u_int shift,
    u_int size, uint64_t wval, void *arg)
{
	vgic_v2_dist_write_bits(hypctx, offset, wval, VGIC_V2_ENABLED, false);
}

static void
vgic_v2_dist_pendr_read(struct hypctx *hypctx, u_int offset, uint64_t *rval,
    void *arg)
{
	*rval = vgic_v2_dist_read_bits(hypctx, offset, VGIC_V2_PENDING);
}

static void
vgic_v2_dist_ispendr_write(struct hypctx *hypctx, u_int offset, u_int shift,
    u_int size, uint64_t wval, void *arg)
{
	vgic_v2_dist_write_bits(hypctx, offset, wval, VGIC_V2_PENDING, true);
}

static void
vgic_v2_dist_icpendr_write(struct hypctx *hypctx, u_int offset, u_int shift,
    u_int size, uint64_t wval, void *arg)
{
	vgic_v2_dist_write_bits(hypctx, offset, wval, VGIC_V2_PENDING, false);
}

static void
vgic_v2_dist_activer_read(struct hypctx *hypctx, u_int offset, uint64_t *rval,
    void *arg)
{
	*rval = vgic_v2_dist_read_bits(hypctx, offset, VGIC_V2_ACTIVE);
}

static void
vgic_v2_dist_isactiver_write(struct hypctx *hypctx, u_int offset, u_int shift,
    u_int size, uint64_t wval, void *arg)
{
	vgic_v2_dist_write_bits(hypctx, offset, wval, VGIC_V2_ACTIVE, true);
}

static void
vgic_v2_dist_icactiver_write(struct hypctx *hypctx, u_int offset, u_int shift,
    u_int size, uint64_t wval, void *arg)
{
	vgic_v2_dist_write_bits(hypctx, offset, wval, VGIC_V2_ACTIVE, false);
}

static void
vgic_v2_dist_icfgr_read(struct hypctx *hypctx, u_int offset, uint64_t *rval,
    void *arg)
{
	struct vgic_v2 *vgic = &hypctx->hyp->vgic->v2;
	struct vgic_v2_irq *irq;
	uint32_t base, val;
	u_int i;

	base = (offset - VGIC_V2_GICD_ICFGR) * 4;
	val = 0;
	mtx_lock_spin(&vgic->mtx);
	for (i = 0; i < 16; i++) {
		irq = vgic_v2_get_irq(hypctx->hyp, hypctx, base + i);
		if (irq != NULL)
			val |= (uint32_t)(irq->config & VGIC_CONFIG_MASK) <<
			    (i * 2);
	}
	mtx_unlock_spin(&vgic->mtx);
	*rval = val;
}

static void
vgic_v2_dist_icfgr_write(struct hypctx *hypctx, u_int offset, u_int shift,
    u_int size, uint64_t wval, void *arg)
{
	struct hyp *hyp = hypctx->hyp;
	struct vgic_v2 *vgic = &hyp->vgic->v2;
	struct vgic_v2_irq *irq;
	uint32_t base, notify;
	u_int i;

	base = (offset - VGIC_V2_GICD_ICFGR) * 4;
	/* The configuration of SGIs and PPIs is fixed. */
	if (base < VGIC_V2_PRV_IRQS)
		return;
	notify = 0;
	mtx_lock_spin(&vgic->mtx);
	for (i = 0; i < 16; i++) {
		irq = vgic_v2_get_irq(hyp, hypctx, base + i);
		if (irq == NULL)
			continue;
		irq->config = (wval >> (i * 2)) & VGIC_CONFIG_MASK;
		vgic_v2_update_irq(hyp, irq, &notify);
	}
	mtx_unlock_spin(&vgic->mtx);
	vgic_v2_notify(hyp, notify);
}

static void
vgic_v2_dist_prio_read(struct hypctx *hypctx, u_int offset, uint64_t *rval,
    void *arg)
{
	struct vgic_v2 *vgic = &hypctx->hyp->vgic->v2;
	struct vgic_v2_irq *irq;
	uint32_t base, val;
	u_int i;

	base = offset - VGIC_V2_GICD_IPRIORITYR;
	val = 0;
	mtx_lock_spin(&vgic->mtx);
	for (i = 0; i < 4; i++) {
		irq = vgic_v2_get_irq(hypctx->hyp, hypctx, base + i);
		if (irq != NULL)
			val |= (uint32_t)irq->priority << (i * 8);
	}
	mtx_unlock_spin(&vgic->mtx);
	*rval = val;
}

static void
vgic_v2_dist_prio_write(struct hypctx *hypctx, u_int offset, u_int shift,
    u_int size, uint64_t wval, void *arg)
{
	struct vgic_v2 *vgic = &hypctx->hyp->vgic->v2;
	struct vgic_v2_irq *irq;
	uint32_t base;
	u_int i;

	base = offset - VGIC_V2_GICD_IPRIORITYR + shift;
	mtx_lock_spin(&vgic->mtx);
	for (i = 0; i < size; i++) {
		irq = vgic_v2_get_irq(hypctx->hyp, hypctx, base + i);
		if (irq != NULL)
			/* A list register has five bits. */
			irq->priority = (wval >> (i * 8)) & 0xf8;
	}
	mtx_unlock_spin(&vgic->mtx);
}

static void
vgic_v2_dist_target_read(struct hypctx *hypctx, u_int offset, uint64_t *rval,
    void *arg)
{
	struct vgic_v2 *vgic = &hypctx->hyp->vgic->v2;
	struct vgic_v2_irq *irq;
	uint32_t base, val;
	u_int i;

	base = offset - VGIC_V2_GICD_ITARGETSR;
	val = 0;
	mtx_lock_spin(&vgic->mtx);
	for (i = 0; i < 4; i++) {
		/* The private ones always read as the current CPU. */
		irq = vgic_v2_get_irq(hypctx->hyp, hypctx, base + i);
		if (irq != NULL)
			val |= (uint32_t)irq->target_mask << (i * 8);
	}
	mtx_unlock_spin(&vgic->mtx);
	*rval = val;
}

static void
vgic_v2_dist_target_write(struct hypctx *hypctx, u_int offset, u_int shift,
    u_int size, uint64_t wval, void *arg)
{
	struct hyp *hyp = hypctx->hyp;
	struct vgic_v2 *vgic = &hyp->vgic->v2;
	struct vgic_v2_irq *irq;
	uint32_t base, notify;
	u_int i;

	base = offset - VGIC_V2_GICD_ITARGETSR + shift;
	if (base < VGIC_V2_PRV_IRQS)
		return;
	notify = 0;
	mtx_lock_spin(&vgic->mtx);
	for (i = 0; i < size; i++) {
		irq = vgic_v2_get_irq(hyp, hypctx, base + i);
		if (irq == NULL)
			continue;
		irq->target_mask = (wval >> (i * 8)) &
		    ((1U << vgic_v2_max_cpu_count(NULL, hyp)) - 1);
		/* Any of the targets may take it, always use the first one. */
		irq->target_vcpu = ffs(irq->target_mask) - 1;
		vgic_v2_update_irq(hyp, irq, &notify);
	}
	mtx_unlock_spin(&vgic->mtx);
	vgic_v2_notify(hyp, notify);
}

static void
vgic_v2_dist_sgir_write(struct hypctx *hypctx, u_int offset, u_int shift,
    u_int size, uint64_t wval, void *arg)
{
	struct hyp *hyp = hypctx->hyp;
	struct vgic_v2 *vgic = &hyp->vgic->v2;
	struct vgic_v2_irq *irq;
	uint32_t notify, targets;
	int i, self;

	self = vcpu_vcpuid(hypctx->vcpu);
	switch ((wval & VGIC_V2_SGIR_FILT_MASK) >> VGIC_V2_SGIR_FILT_SH) {
	case 0:
		targets = (wval & VGIC_V2_SGIR_LIST_MASK) >>
		    VGIC_V2_SGIR_LIST_SH;
		break;
	case 1:
		targets = ~(1U << self);
		break;
	case 2:
		targets = 1U << self;
		break;
	default:
		return;
	}

	notify = 0;
	mtx_lock_spin(&vgic->mtx);
	for (i = 0; i < vgic_v2_max_cpu_count(NULL, hyp); i++) {
		if ((targets & (1U << i)) == 0)
			continue;
		irq = vgic_v2_get_irq(hyp, hyp->ctx[i], wval & 0xf);
		if (irq == NULL)
			continue;
		irq->sgi_sources |= 1U << self;
		vgic_v2_update_irq(hyp, irq, &notify);
	}
	mtx_unlock_spin(&vgic->mtx);
	vgic_v2_notify(hyp, notify);
}

static void
vgic_v2_dist_pendsgir_read(struct hypctx *hypctx, u_int offset, uint64_t *rval,
    void *arg)
{
	struct vgic_v2 *vgic = &hypctx->hyp->vgic->v2;
	struct vgic_v2_irq *irq;
	uint32_t val;
	u_int i;

	val = 0;
	mtx_lock_spin(&vgic->mtx);
	for (i = 0; i < 4; i++) {
		irq = vgic_v2_get_irq(hypctx->hyp, hypctx, (offset & 0xc) + i);
		if (irq != NULL)
			val |= (uint32_t)irq->sgi_sources << (i * 8);
	}
	mtx_unlock_spin(&vgic->mtx);
	*rval = val;
}

static void
vgic_v2_dist_pendsgir_write(struct hypctx *hypctx, u_int offset, u_int shift,
    u_int size, uint64_t wval, bool set)
{
	struct hyp *hyp = hypctx->hyp;
	struct vgic_v2 *vgic = &hyp->vgic->v2;
	struct vgic_v2_irq *irq;
	uint32_t notify;
	uint8_t sources;
	u_int i;

	notify = 0;
	mtx_lock_spin(&vgic->mtx);
	for (i = 0; i < size; i++) {
		irq = vgic_v2_get_irq(hyp, hypctx, (offset & 0xc) + shift + i);
		if (irq == NULL)
			continue;
		sources = (wval >> (i * 8)) &
		    ((1U << vgic_v2_max_cpu_count(NULL, hyp)) - 1);
		if (set)
			irq->sgi_sources |= sources;
		else
			irq->sgi_sources &= ~sources;
		vgic_v2_update_irq(hyp, irq, &notify);
	}
	mtx_unlock_spin(&vgic->mtx);
	vgic_v2_notify(hyp, notify);
}

static void
vgic_v2_dist_cpendsgir_write(struct hypctx *hypctx, u_int offset, u_int shift,
    u_int size, uint64_t wval, void *arg)
{
	vgic_v2_dist_pendsgir_write(hypctx, offset, shift, size, wval, false);
}

static void
vgic_v2_dist_spendsgir_write(struct hypctx *hypctx, u_int offset, u_int shift,
    u_int size, uint64_t wval, void *arg)
{
	vgic_v2_dist_pendsgir_write(hypctx, offset, shift, size, wval, true);
}

static struct vgic_register vgic_v2_dist_regs[] = {
	VGIC_REGISTER(VGIC_V2_GICD_CTLR, 4, VGIC_32_BIT,
	    vgic_v2_dist_ctlr_read, vgic_v2_dist_ctlr_write),
	VGIC_REGISTER(VGIC_V2_GICD_TYPER, 4, VGIC_32_BIT,
	    vgic_v2_dist_typer_read, vgic_ignore_write),
	VGIC_REGISTER(VGIC_V2_GICD_IIDR, 4, VGIC_32_BIT,
	    vgic_v2_dist_iidr_read, vgic_ignore_write),
	VGIC_REGISTER_RANGE_RAZ_WI(VGIC_V2_GICD_IGROUPR,
	    VGIC_V2_GICD_IGROUPR + 0x20, 4, VGIC_32_BIT),
	VGIC_REGISTER_RANGE(VGIC_V2_GICD_ISENABLER,
	    VGIC_V2_GICD_ISENABLER + 0x20, 4, VGIC_32_BIT,
	    vgic_v2_dist_enabler_read, vgic_v2_dist_isenabler_write),
	VGIC_REGISTER_RANGE(VGIC_V2_GICD_ICENABLER,
	    VGIC_V2_GICD_ICENABLER + 0x20, 4, VGIC_32_BIT,
	    vgic_v2_dist_enabler_read, vgic_v2_dist_icenabler_write),
	VGIC_REGISTER_RANGE(VGIC_V2_GICD_ISPENDR,
	    VGIC_V2_GICD_ISPENDR + 0x20, 4, VGIC_32_BIT,
	    vgic_v2_dist_pendr_read, vgic_v2_dist_ispendr_write),
	VGIC_REGISTER_RANGE(VGIC_V2_GICD_ICPENDR,
	    VGIC_V2_GICD_ICPENDR + 0x20, 4, VGIC_32_BIT,
	    vgic_v2_dist_pendr_read, vgic_v2_dist_icpendr_write),
	VGIC_REGISTER_RANGE(VGIC_V2_GICD_ISACTIVER,
	    VGIC_V2_GICD_ISACTIVER + 0x20, 4, VGIC_32_BIT,
	    vgic_v2_dist_activer_read, vgic_v2_dist_isactiver_write),
	VGIC_REGISTER_RANGE(VGIC_V2_GICD_ICACTIVER,
	    VGIC_V2_GICD_ICACTIVER + 0x20, 4, VGIC_32_BIT,
	    vgic_v2_dist_activer_read, vgic_v2_dist_icactiver_write),
	VGIC_REGISTER_RANGE(VGIC_V2_GICD_IPRIORITYR,
	    VGIC_V2_GICD_IPRIORITYR + 0x100, 4, VGIC_8_BIT | VGIC_32_BIT,
	    vgic_v2_dist_prio_read, vgic_v2_dist_prio_write),
	VGIC_REGISTER_RANGE(VGIC_V2_GICD_ITARGETSR,
	    VGIC_V2_GICD_ITARGETSR + 0x100, 4, VGIC_8_BIT | VGIC_32_BIT,
	    vgic_v2_dist_target_read, vgic_v2_dist_target_write),
	VGIC_REGISTER_RANGE(VGIC_V2_GICD_ICFGR,
	    VGIC_V2_GICD_ICFGR + 0x40, 4, VGIC_32_BIT,
	    vgic_v2_dist_icfgr_read, vgic_v2_dist_icfgr_write),
	VGIC_REGISTER(VGIC_V2_GICD_SGIR, 4, VGIC_32_BIT,
	    vgic_zero_read, vgic_v2_dist_sgir_write),
	VGIC_REGISTER_RANGE(VGIC_V2_GICD_CPENDSGIR,
	    VGIC_V2_GICD_CPENDSGIR + 0x10, 4, VGIC_8_BIT | VGIC_32_BIT,
	    vgic_v2_dist_pendsgir_read, vgic_v2_dist_cpendsgir_write),
	VGIC_REGISTER_RANGE(VGIC_V2_GICD_SPENDSGIR,
	    VGIC_V2_GICD_SPENDSGIR + 0x10, 4, VGIC_8_BIT | VGIC_32_BIT,
	    vgic_v2_dist_pendsgir_read, vgic_v2_dist_spendsgir_write),
	VGIC_REGISTER(VGIC_V2_GICD_PIDR2, 4, VGIC_32_BIT,
	    vgic_v2_dist_pidr2_read, vgic_ignore_write),
};

static int
vgic_v2_dist_read(struct vcpu *vcpu, uint64_t fault_ipa, uint64_t *rval,
    int size, void *arg)
{
	struct hypctx *hypctx = vcpu_get_cookie(vcpu);
	struct vgic_v2 *vgic = &hypctx->hyp->vgic->v2;
	uint64_t reg;

	if (fault_ipa < vgic->dist_start || fault_ipa + size > vgic->dist_end)
		return (EINVAL);
	reg = fault_ipa - vgic->dist_start;
	if ((reg & (size - 1)) != 0) {
		*rval = 0;
		return (0);
	}
	if (!vgic_register_read(hypctx, vgic_v2_dist_regs,
	    nitems(vgic_v2_dist_regs), reg, size, rval, NULL))
		*rval = 0;
	return (0);
}

static int
vgic_v2_dist_write(struct vcpu *vcpu, uint64_t fault_ipa, uint64_t wval,
    int size, void *arg)
{
	struct hypctx *hypctx = vcpu_get_cookie(vcpu);
	struct vgic_v2 *vgic = &hypctx->hyp->vgic->v2;
	uint64_t reg;

	if (fault_ipa < vgic->dist_start || fault_ipa + size > vgic->dist_end)
		return (EINVAL);
	reg = fault_ipa - vgic->dist_start;
	if ((reg & (size - 1)) != 0)
		return (0);
	(void)vgic_register_write(hypctx, vgic_v2_dist_regs,
	    nitems(vgic_v2_dist_regs), reg, size, wval, NULL);
	return (0);
}

/*
 * The second page of the CPU interface only has GICC_DIR, which guests use with
 * GICC_CTLR.EOImode set.  It has to be emulated, as the hardware wouldn't tell
 * which interrupt was deactivated if that one isn't in a list register.
 */
static int
vgic_v2_cpu_read(struct vcpu *vcpu, uint64_t fault_ipa, uint64_t *rval,
    int size, void *arg)
{
	*rval = 0;
	return (0);
}

static int
vgic_v2_cpu_write(struct vcpu *vcpu, uint64_t fault_ipa, uint64_t wval,
    int size, void *arg)
{
	struct hypctx *hypctx = vcpu_get_cookie(vcpu);
	struct hyp *hyp = hypctx->hyp;
	struct vgic_v2 *vgic = &hyp->vgic->v2;
	struct vgic_v2_irq *irq;
	uint32_t notify;

	if (fault_ipa != vgic->cpu_start + VGIC_V2_GICC_DIR || size != 4 ||
	    (hypctx->vgic_cpu->v2.gich_vmcr & GICH_VMCR_EOIM) == 0)
		return (0);

	notify = 0;
	mtx_lock_spin(&vgic->mtx);
	irq = vgic_v2_get_irq(hyp, hypctx, wval & GICH_LR_VID_MASK);
	if (irq != NULL && (!vgic_v2_is_sgi(irq) ||
	    irq->active_source == ((wval >> GICH_LR_CPUID_SH) & 0x7))) {
		if (irq->in_lr)
			irq->clear_active = true;
		else
			irq->active = false;
		vgic_v2_update_irq(hyp, irq, &notify);
	}
	mtx_unlock_spin(&vgic->mtx);
	vgic_v2_notify(hyp, notify);
	return (0);
}

static void
vgic_v2_unmap_gicv(struct hyp *hyp)
{
	struct vgic_v2 *vgic = &hyp->vgic->v2;

	if (vgic->cpu_end > vgic->cpu_start)
		pmap_remove(vmspace_pmap(vm_vmspace(hyp->vm)), vgic->cpu_start,
		    vgic->cpu_end);
	vgic->cpu_end = vgic->cpu_start = 0;
}

/*
 * Map the virtual CPU interface of the host's GIC as the CPU interface of the
 * guest.  Its registers are banked and only have the state loaded by
 * vgic_v2_flush_hwstate().
 */
static int
vgic_v2_map_gicv(struct vgic_v2_softc *sc, struct hyp *hyp, uint64_t gpa)
{
	struct vgic_v2 *vgic = &hyp->vgic->v2;
	pmap_t pmap = vmspace_pmap(vm_vmspace(hyp->vm));
	vm_page_t m;
	vm_paddr_t pa;
	vm_size_t off;
	int rv;

	pa = rman_get_start(sc->vcpu_res);
	vgic->cpu_start = vgic->cpu_end = gpa;
	for (off = 0; off < VGIC_V2_CPU_MAP_SIZE; off += PAGE_SIZE) {
		/* The page is only needed to describe the mapping. */
		m = vm_page_getfake(pa + off, VM_MEMATTR_DEVICE);
		rv = pmap_enter(pmap, gpa + off, m,
		    VM_PROT_READ | VM_PROT_WRITE,
		    VM_PROT_READ | VM_PROT_WRITE | PMAP_ENTER_WIRED, 0);
		vm_page_putfake(m);
		if (rv != KERN_SUCCESS) {
			vgic_v2_unmap_gicv(hyp);
			return (ENOMEM);
		}
		vgic->cpu_end = gpa + off + PAGE_SIZE;
	}
	return (0);
}

static int
vgic_v2_attach_to_vm(device_t dev, struct hyp *hyp, struct vm_vgic_descr *descr)
{
	struct vgic_v2_softc *sc = device_get_softc(dev);
	struct vgic_v2 *vgic = &hyp->vgic->v2;
	struct vgic_v2_irq *irqs;
	uint64_t cpu, dist;
	int error, i;

	if (descr->ver.version != 2)
		return (EINVAL);
	if (hyp->vgic_attached)
		return (EBUSY);

	cpu = descr->v2_regs.cpu_start;
	dist = descr->v2_regs.dist_start;
	if (!__is_aligned(dist, VGIC_V2_DIST_SIZE) ||
	    !__is_aligned(cpu, PAGE_SIZE) ||
	    descr->v2_regs.dist_size != VGIC_V2_DIST_SIZE ||
	    descr->v2_regs.cpu_size != VGIC_V2_CPU_SIZE ||
	    dist >= VM_MAXUSER_ADDRESS - VGIC_V2_DIST_SIZE ||
	    cpu >= VM_MAXUSER_ADDRESS - VGIC_V2_CPU_SIZE ||
	    (dist < cpu + VGIC_V2_CPU_SIZE && cpu < dist + VGIC_V2_DIST_SIZE))
		return (EINVAL);

	/*
	 * Only whole pages can be mapped.  This excludes kernels with 16k
	 * pages, where a page would have other registers of the GIC, too.
	 */
	if (VGIC_V2_CPU_MAP_SIZE % PAGE_SIZE != 0 ||
	    !__is_aligned(rman_get_start(sc->vcpu_res), PAGE_SIZE) ||
	    rman_get_size(sc->vcpu_res) < VGIC_V2_CPU_MAP_SIZE) {
		device_printf(dev, "cannot map GICV at %#jx to a guest\n",
		    (uintmax_t)rman_get_start(sc->vcpu_res));
		return (ENXIO);
	}

	error = vgic_v2_map_gicv(sc, hyp, cpu);
	if (error != 0)
		return (error);

	irqs = mallocarray(VGIC_V2_SPI_COUNT, sizeof(*irqs), M_VGIC_V2,
	    M_WAITOK | M_ZERO);
	for (i = 0; i < VGIC_V2_SPI_COUNT; i++)
		vgic_v2_init_irq(&irqs[i], VGIC_V2_PRV_IRQS + i, 0);

	vgic->dist_start = dist;
	vgic->dist_end = dist + VGIC_V2_DIST_SIZE;
	vgic->gicd_ctlr = 0;
	hyp->vgic->vgic_ver = 2;

	mtx_lock_spin(&vgic->mtx);
	vgic->irqs = irqs;
	vgic->attached = true;
	mtx_unlock_spin(&vgic->mtx);

	vm_register_inst_handler(hyp->vm, dist, VGIC_V2_DIST_SIZE,
	    vgic_v2_dist_read, vgic_v2_dist_write);
	vm_register_inst_handler(hyp->vm, cpu + VGIC_V2_CPU_MAP_SIZE,
	    VGIC_V2_CPU_SIZE - VGIC_V2_CPU_MAP_SIZE, vgic_v2_cpu_read,
	    vgic_v2_cpu_write);
	hyp->vgic_attached = true;
	return (0);
}

/* No vCPU runs any more, but interrupts may still be injected. */
static void
vgic_v2_detach_from_vm(device_t dev, struct hyp *hyp)
{
	struct vgic_v2 *vgic = &hyp->vgic->v2;
	struct vgic_v2_irq *irqs;
	int i;

	if (!hyp->vgic_attached)
		return;
	hyp->vgic_attached = false;

	mtx_lock_spin(&vgic->mtx);
	vgic->attached = false;
	irqs = vgic->irqs;
	vgic->irqs = NULL;
	/* The queues have interrupts that are freed below. */
	for (i = 0; i < vgic_v2_max_cpu_count(dev, hyp); i++) {
		if (hyp->ctx[i] != NULL)
			TAILQ_INIT(&hyp->ctx[i]->vgic_cpu->v2.queue);
	}
	mtx_unlock_spin(&vgic->mtx);

	free(irqs, M_VGIC_V2);
	vgic_v2_unmap_gicv(hyp);
}

static bool
vgic_v2_has_pending_irq(device_t dev, struct hypctx *hypctx)
{
	struct vgic_v2 *vgic = &hypctx->hyp->vgic->v2;
	struct vgic_v2_cpu *cpu = &hypctx->vgic_cpu->v2;
	struct vgic_v2_irq *irq;
	bool pending;

	pending = false;
	mtx_lock_spin(&vgic->mtx);
	if (vgic->attached && cpu->private_irqs != NULL &&
	    (vgic->gicd_ctlr & VGIC_V2_CTLR_ENABLE) != 0) {
		TAILQ_FOREACH(irq, &cpu->queue, queue) {
			if (irq->enabled && !irq->active &&
			    vgic_v2_irq_pending(irq)) {
				pending = true;
				break;
			}
		}
	}
	mtx_unlock_spin(&vgic->mtx);
	return (pending);
}

static int
vgic_v2_inject_irq(device_t dev, struct hyp *hyp, int vcpuid, uint32_t irqid,
    bool level)
{
	struct vgic_v2 *vgic = &hyp->vgic->v2;
	struct vgic_v2_irq *irq;
	struct hypctx *hypctx;
	uint32_t notify;
	int error;

	/* SGIs only come from the guest. */
	if (irqid <= GIC_LAST_SGI)
		return (EINVAL);
	hypctx = NULL;
	if (irqid < VGIC_V2_PRV_IRQS) {
		if (vcpuid < 0 || vcpuid >= vgic_v2_max_cpu_count(dev, hyp))
			return (EINVAL);
		hypctx = hyp->ctx[vcpuid];
	}

	error = 0;
	notify = 0;
	mtx_lock_spin(&vgic->mtx);
	if (!vgic->attached) {
		error = ENODEV;
		goto out;
	}
	irq = vgic_v2_get_irq(hyp, hypctx, irqid);
	if (irq == NULL) {
		error = EINVAL;
		goto out;
	}
	if (vgic_v2_is_level(irq)) {
		if (irq->level == level)
			goto out;
		irq->level = level;
	} else {
		if (!level)
			goto out;
		irq->pending = true;
	}
	vgic_v2_update_irq(hyp, irq, &notify);
out:
	mtx_unlock_spin(&vgic->mtx);
	vgic_v2_notify(hyp, notify);
	return (error);
}

static int
vgic_v2_inject_msi(device_t dev, struct hyp *hyp, uint64_t msg, uint64_t addr)
{
	/* There is no GICv2m frame. */
	return (EINVAL);
}

/*
 * Guest entry and exit.  Both are called with interrupts disabled on the CPU
 * that runs the guest.
 */

/* Find the most important interrupt that is not in a list register yet. */
static struct vgic_v2_irq *
vgic_v2_next_irq(struct vgic_v2 *vgic, struct vgic_v2_cpu *cpu)
{
	struct vgic_v2_irq *best, *irq;
	bool dir;

	dir = (cpu->gich_vmcr & GICH_VMCR_EOIM) != 0;

	best = NULL;
	TAILQ_FOREACH(irq, &cpu->queue, queue) {
		if (irq->in_lr)
			continue;
		if (!irq->active &&
		    (vgic->gicd_ctlr & VGIC_V2_CTLR_ENABLE) == 0)
			continue;
		/*
		 * The active ones without a list register are less important
		 * than all others, so the guest ends them last.  They are
		 * counted by GICH_HCR.EOICount.
		 *
		 * With GICC_CTLR.EOImode set, active ones may no longer block
		 * others.  They don't need a list register, see
		 * vgic_v2_cpu_write().
		 */
		if (dir && best != NULL && irq->active != best->active) {
			if (best->active)
				best = irq;
			continue;
		}
		if (best == NULL || irq->priority < best->priority ||
		    (irq->priority == best->priority && irq->active &&
		    !best->active))
			best = irq;
	}
	return (best);
}

static uint32_t
vgic_v2_make_lr(struct vgic_v2_irq *irq)
{
	uint32_t lr;
	int source;

	lr = irq->irq | ((uint32_t)(irq->priority >> 3) << GICH_LR_PRIO_SH);
	if (irq->active)
		lr |= GICH_LR_STATE_ACTIVE;

	/* GICH_LR_EOI leaves the guest at the end of the interrupt. */
	if (vgic_v2_is_sgi(irq)) {
		if (irq->active) {
			source = irq->active_source;
		} else {
			source = ffs(irq->sgi_sources) - 1;
			irq->sgi_sources &= ~(1U << source);
			lr |= GICH_LR_STATE_PENDING;
		}
		lr |= (uint32_t)source << GICH_LR_CPUID_SH;
		/* The same SGI of another vCPU is next. */
		if (irq->sgi_sources != 0)
			lr |= GICH_LR_EOI;
	} else if (vgic_v2_is_level(irq)) {
		/* The line may still be high at the end. */
		irq->lr_pending = !irq->active;
		if (irq->lr_pending)
			lr |= GICH_LR_STATE_PENDING;
		lr |= GICH_LR_EOI;
	} else {
		irq->lr_pending = irq->enabled && irq->pending;
		if (irq->lr_pending) {
			irq->pending = false;
			lr |= GICH_LR_STATE_PENDING;
		}
	}
	return (lr);
}

static void
vgic_v2_flush_hwstate(device_t dev, struct hypctx *hypctx)
{
	struct vgic_v2_softc *sc = device_get_softc(dev);
	struct vgic_v2 *vgic = &hypctx->hyp->vgic->v2;
	struct vgic_v2_cpu *cpu = &hypctx->vgic_cpu->v2;
	struct vgic_v2_irq *irq;
	uint32_t hcr, lr;
	bool pending;

	if (!hypctx->hyp->vgic_attached || cpu->private_irqs == NULL)
		return;

	KASSERT(cpu->lr_used == 0, ("%s: list registers in use", __func__));
	hcr = GICH_HCR_EN;
	pending = false;
	mtx_lock_spin(&vgic->mtx);
	while ((irq = vgic_v2_next_irq(vgic, cpu)) != NULL) {
		if (cpu->lr_used == sc->nr_lrs) {
			/*
			 * Come back when there is space.  The "no pending"
			 * interrupt must not be enabled if it would stop the
			 * guest immediately.
			 */
			hcr |= GICH_HCR_UIE;
			if ((cpu->gich_vmcr & GICH_VMCR_EOIM) == 0)
				hcr |= GICH_HCR_LRENPIE;
			if (pending)
				hcr |= GICH_HCR_NPIE;
			break;
		}
		lr = vgic_v2_make_lr(irq);
		/* Active and pending doesn't count for GICH_MISR.NP. */
		if ((lr & (GICH_LR_STATE_PENDING | GICH_LR_STATE_ACTIVE)) ==
		    GICH_LR_STATE_PENDING)
			pending = true;
		irq->in_lr = true;
		irq->clear_pending = irq->clear_active = false;
		gich_write(sc, GICH_LR(cpu->lr_used), lr);
		cpu->lr_irq[cpu->lr_used++] = irq;
	}
	mtx_unlock_spin(&vgic->mtx);

	gich_write(sc, GICH_VMCR, cpu->gich_vmcr);
	gich_write(sc, GICH_APR, cpu->gich_apr);
	gich_write(sc, GICH_HCR, hcr);
	dsb(sy);
}

static void
vgic_v2_sync_irq(struct vgic_v2_irq *irq, uint32_t lr)
{
	bool pending;
	int source;

	pending = (lr & GICH_LR_STATE_PENDING) != 0;
	irq->active = (lr & GICH_LR_STATE_ACTIVE) != 0 && !irq->clear_active;
	if (vgic_v2_is_sgi(irq)) {
		source = (lr & GICH_LR_CPUID_MASK) >> GICH_LR_CPUID_SH;
		if (pending)
			irq->sgi_sources |= 1U << source;
		if (irq->active)
			irq->active_source = source;
	} else if (vgic_v2_is_level(irq)) {
		/* Taken by the guest, only the line can keep it pending. */
		if (irq->lr_pending && !pending)
			irq->pending = false;
	} else if (pending && !irq->clear_pending) {
		irq->pending = true;
	}
	irq->in_lr = irq->clear_pending = irq->clear_active = false;
}

static void
vgic_v2_sync_hwstate(device_t dev, struct hypctx *hypctx)
{
	struct vgic_v2_softc *sc = device_get_softc(dev);
	struct hyp *hyp = hypctx->hyp;
	struct vgic_v2 *vgic = &hyp->vgic->v2;
	struct vgic_v2_cpu *cpu = &hypctx->vgic_cpu->v2;
	struct vgic_v2_irq *best, *irq;
	uint32_t eoicount, lr, notify;
	u_int i;

	if (!hyp->vgic_attached || cpu->private_irqs == NULL)
		return;

	cpu->gich_vmcr = gich_read(sc, GICH_VMCR);
	cpu->gich_apr = gich_read(sc, GICH_APR);
	eoicount = (gich_read(sc, GICH_HCR) & GICH_HCR_EOICOUNT_MASK) >>
	    GICH_HCR_EOICOUNT_SH;
	if ((cpu->gich_vmcr & GICH_VMCR_EOIM) != 0)
		eoicount = 0;

	notify = 0;
	if (cpu->lr_used != 0 || eoicount != 0) {
		mtx_lock_spin(&vgic->mtx);
		/*
		 * These interrupts were active without a list register.  See
		 * vgic_v2_next_irq() for their order.
		 */
		for (; eoicount > 0; eoicount--) {
			best = NULL;
			TAILQ_FOREACH(irq, &cpu->queue, queue) {
				if (irq->active && !irq->in_lr &&
				    (best == NULL ||
				    irq->priority < best->priority))
					best = irq;
			}
			if (best == NULL)
				break;
			best->active = false;
			vgic_v2_update_irq(hyp, best, &notify);
		}
		for (i = 0; i < cpu->lr_used; i++) {
			lr = gich_read(sc, GICH_LR(i));
			gich_write(sc, GICH_LR(i), 0);
			irq = cpu->lr_irq[i];
			vgic_v2_sync_irq(irq, lr);
			vgic_v2_update_irq(hyp, irq, &notify);
		}
		cpu->lr_used = 0;
		atomic_store_rel_int(&cpu->sync_gen, cpu->sync_gen + 1);
		mtx_unlock_spin(&vgic->mtx);
	}

	/* This also ends the maintenance interrupt. */
	gich_write(sc, GICH_HCR, 0);
	dsb(sy);

	/* The current vCPU looks at its queue anyway. */
	vgic_v2_notify(hyp, notify & ~(1U << vcpu_vcpuid(hypctx->vcpu)));
}

static device_method_t vgic_v2_methods[] = {
	/* Device interface */
	DEVMETHOD(device_probe,		vgic_v2_probe),
	DEVMETHOD(device_attach,	vgic_v2_attach),
	DEVMETHOD(device_detach,	vgic_v2_detach),

	/* VGIC interface */
	DEVMETHOD(vgic_init,		vgic_v2_init),
	DEVMETHOD(vgic_attach_to_vm,	vgic_v2_attach_to_vm),
	DEVMETHOD(vgic_detach_from_vm,	vgic_v2_detach_from_vm),
	DEVMETHOD(vgic_vminit,		vgic_v2_vminit),
	DEVMETHOD(vgic_cpuinit,		vgic_v2_cpuinit),
	DEVMETHOD(vgic_cpucleanup,	vgic_v2_cpucleanup),
	DEVMETHOD(vgic_vmcleanup,	vgic_v2_vmcleanup),
	DEVMETHOD(vgic_max_cpu_count,	vgic_v2_max_cpu_count),
	DEVMETHOD(vgic_has_pending_irq,	vgic_v2_has_pending_irq),
	DEVMETHOD(vgic_inject_irq,	vgic_v2_inject_irq),
	DEVMETHOD(vgic_inject_msi,	vgic_v2_inject_msi),
	DEVMETHOD(vgic_flush_hwstate,	vgic_v2_flush_hwstate),
	DEVMETHOD(vgic_sync_hwstate,	vgic_v2_sync_hwstate),
	DEVMETHOD(vgic_get_version,	vgic_v2_get_version),

	DEVMETHOD_END
};

DEFINE_CLASS_0(vgic, vgic_v2_driver, vgic_v2_methods,
    sizeof(struct vgic_v2_softc));
DRIVER_MODULE(vgic_v2, gic, vgic_v2_driver, 0, 0);
