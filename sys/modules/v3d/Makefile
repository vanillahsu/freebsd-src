# GPU of the BCM2712 (Raspberry Pi 5).  The kernel needs SOC_BRCM_BCM2712.

.PATH:	${SRCTOP}/sys/arm64/broadcom/bcm2712

KMOD=	v3d
SRCS=	v3d.c v3d_dmabuf.c v3d_sync.c
SRCS+=	bus_if.h device_if.h ofw_bus_if.h

# For rpi_kms
EXPORT_SYMS=	v3d_dmabuf_create v3d_dmabuf_file_create v3d_dmabuf_file_get \
		v3d_dmabuf_get_fence v3d_dmabuf_idle v3d_dmabuf_npages \
		v3d_dmabuf_object v3d_dmabuf_put v3d_dmabuf_ref \
		v3d_fence_put v3d_fence_wait \
		v3d_handle_alloc v3d_handle_find v3d_handle_remove \
		v3d_handles_free v3d_mem_alloc

.include <bsd.kmod.mk>
