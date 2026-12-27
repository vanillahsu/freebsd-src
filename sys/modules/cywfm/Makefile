# On-board Wi-Fi (CYW43455) of the Raspberry Pi, see sys/dev/cywfm/README.

.PATH: ${SRCTOP}/sys/dev/cywfm

KMOD=	cywfm
SRCS=	cywfm.c cywfm_ap.c cywfm_apcfg.c cywfm_apdata.c cywfm_apdfs.c
SRCS+=	cywfm_apdfsprep.c cywfm_apfollow.c cywfm_apif.c cywfm_apjoin.c
SRCS+=	cywfm_apkick.c cywfm_aplive.c cywfm_apsta.c cywfm_aptry.c
SRCS+=	cywfm_assoc.c cywfm_backplane.c cywfm_bcdc.c cywfm_board.c
SRCS+=	cywfm_btc.c cywfm_bus.c cywfm_card.c cywfm_cardhost.c
SRCS+=	cywfm_cardintr.c cywfm_cardpins.c cywfm_cccr.c cywfm_chip.c
SRCS+=	cywfm_cm3.c cywfm_core.c cywfm_cores.c cywfm_country.c cywfm_cr4.c
SRCS+=	cywfm_ctl.c cywfm_ctlvar.c cywfm_data.c cywfm_datapath.c cywfm_diag.c
SRCS+=	cywfm_download.c cywfm_eapol.c cywfm_erom.c cywfm_event.c
SRCS+=	cywfm_events.c cywfm_evhandlers.c cywfm_fault.c cywfm_fcguard.c
SRCS+=	cywfm_fcstall.c cywfm_firmware.c cywfm_frame.c cywfm_fw.c
SRCS+=	cywfm_fwget.c cywfm_fwinit.c cywfm_fwprobe.c cywfm_gio.c
SRCS+=	cywfm_giogpio.c cywfm_glom.c cywfm_glomrx.c cywfm_guard.c
SRCS+=	cywfm_host.c cywfm_hs.c cywfm_hsbus.c cywfm_hshost.c cywfm_iface.c
SRCS+=	cywfm_ifacefw.c cywfm_ifacerule.c cywfm_ifnet.c cywfm_ifstate.c
SRCS+=	cywfm_intr.c cywfm_io.c cywfm_ioblock.c cywfm_irq.c cywfm_irqfix.c
SRCS+=	cywfm_joindiag.c cywfm_keygroup.c cywfm_keys.c cywfm_link.c
SRCS+=	cywfm_macaddr.c cywfm_macrule.c cywfm_mcast.c cywfm_mic.c
SRCS+=	cywfm_mmcbr.c cywfm_mon.c cywfm_monframe.c cywfm_monhdr.c
SRCS+=	cywfm_monprobe.c cywfm_monrtap.c cywfm_monvap.c cywfm_offload.c
SRCS+=	cywfm_offloadfw.c cywfm_pins.c cywfm_poll.c cywfm_power.c
SRCS+=	cywfm_recover.c cywfm_rxseq.c cywfm_sae.c cywfm_scan.c cywfm_sdio.c
SRCS+=	cywfm_sdpcm.c cywfm_sdpcmseq.c cywfm_seqring.c cywfm_sleep.c
SRCS+=	cywfm_sleepbus.c cywfm_srcap.c cywfm_srsetup.c cywfm_start.c
SRCS+=	cywfm_state.c cywfm_warm.c cywfm_wide.c cywfm_widechan.c cywfm_wlan.c
SRCS+=	cywfm_wlap.c cywfm_wlapcfg.c cywfm_wlapgate.c cywfm_wlaplive.c
SRCS+=	cywfm_wlapsec.c cywfm_wlapsta.c cywfm_wlburst.c cywfm_wlcc.c
SRCS+=	cywfm_wlchan.c cywfm_wldfs.c cywfm_wlgate.c cywfm_wlif.c
SRCS+=	cywfm_wlifmap.c cywfm_wlkey.c cywfm_wllink.c cywfm_wlmvap.c
SRCS+=	cywfm_wlofl.c cywfm_wlon.c cywfm_wlonrule.c cywfm_wlreqie.c
SRCS+=	cywfm_wlsae.c cywfm_wlscan.c cywfm_wlstate.c rpi_board.c rpi_detect.c
SRCS+=	rpi_version.c
SRCS+=	bus_if.h device_if.h gpio_if.h mmcbr_if.h ofw_bus_if.h opt_mmccam.h
SRCS+=	sdhci_if.h opt_platform.h

CFLAGS+=	-DRPI_VERSION=\"1.0.0-fdt\"

.include <bsd.kmod.mk>
