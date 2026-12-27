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
 * Client interface of the 40-bit DMA channels of the BCM2712.
 */

#ifndef _BCM2712_DMA40_H_
#define	_BCM2712_DMA40_H_

struct bcm_dma40_chan;

/*
 * Called by the interrupt thread, without locks, after each period, or at the
 * end of a copy.  With error set the channel has been stopped and there are no
 * further calls.
 */
typedef void bcm_dma40_cb_t(void *arg, bool error);

/*
 * Get a free channel and a zeroed ring of nperiods * period bytes that it
 * copies to the register at the physical address dst, over and over again.
 * The specifier is the cell of the "dmas" property.  May sleep.
 */
int	bcm_dma40_alloc_cyclic(device_t dev, uint32_t spec, vm_paddr_t dst,
	    uint32_t period, u_int nperiods, bcm_dma40_cb_t *cb, void *arg,
	    struct bcm_dma40_chan **chp);
/*
 * Get a free channel that copies memory, up to maxblocks blocks at a time.  May
 * sleep.
 */
int	bcm_dma40_alloc_copy(device_t dev, u_int maxblocks, bcm_dma40_cb_t *cb,
	    void *arg, struct bcm_dma40_chan **chp);
/* Waits for a running callback.  May sleep. */
void	bcm_dma40_free(struct bcm_dma40_chan *ch);

void	*bcm_dma40_ring(struct bcm_dma40_chan *ch);
/* Has to be called after writing to the ring. */
void	bcm_dma40_sync(struct bcm_dma40_chan *ch);

/* Start at the beginning of the ring. */
void	bcm_dma40_start(struct bcm_dma40_chan *ch);
/* Doesn't wait for a running callback, so its locks may be held. */
void	bcm_dma40_stop(struct bcm_dma40_chan *ch);
/* Offset in the ring of what is read next, 0 if the channel is stopped. */
uint32_t bcm_dma40_position(struct bcm_dma40_chan *ch);

/*
 * A copy: reset, add all blocks, start.  The channel must not be running.  The
 * addresses are physical, and the caches are not looked at.  Adding fails if
 * there are too many blocks.
 */
void	bcm_dma40_copy_reset(struct bcm_dma40_chan *ch);
bool	bcm_dma40_copy_add(struct bcm_dma40_chan *ch, vm_paddr_t dst,
	    vm_paddr_t src, uint32_t len);
void	bcm_dma40_copy_start(struct bcm_dma40_chan *ch);

#endif /* !_BCM2712_DMA40_H_ */
