/*-
 * SPDX-License-Identifier: BSD-2-Clause
 *
 * Copyright (c) 2026 Vanilla Hsu
 */

/*
 * Hailo-8 AI accelerator on PCI Express: load the firmware, read the identity
 * and the temperature of the chip, and /dev/hailo* for the FreeBSD port of
 * Hailo's library.  DMA, which a neural network needs, is in hailo_dma.c.
 *
 * The firmware is not free and not part of FreeBSD.  It is read from
 * /boot/firmware/hailo8_fw.bin and has to be version 4.24.0 or later.
 * firmware(9) keeps the file in memory: a replaced one needs a reboot.
 */

#include <sys/param.h>
#include <sys/systm.h>
#include <sys/bus.h>
#include <sys/conf.h>
#include <sys/endian.h>
#include <sys/firmware.h>
#include <sys/kernel.h>
#include <sys/lock.h>
#include <sys/malloc.h>
#include <sys/module.h>
#include <sys/mutex.h>
#include <sys/queue.h>
#include <sys/rman.h>
#include <sys/sbuf.h>
#include <sys/sx.h>
#include <sys/sysctl.h>

#include <machine/bus.h>
#include <machine/resource.h>

#include <dev/pci/pcireg.h>
#include <dev/pci/pcivar.h>

#include <dev/hailo/hailo_ioctl.h>
#include <dev/hailo/hailoreg.h>
#include <dev/hailo/hailovar.h>

#define	HAILO_FW_NAME		"hailo8_fw.bin"

#define	HAILO_BOOT_TIMEOUT	5000	/* ms */
#define	HAILO_CONTROL_TIMEOUT	1000	/* ms */

MALLOC_DEFINE(M_HAILO, "hailo", "Hailo-8 AI accelerator");

SYSCTL_NODE(_hw, OID_AUTO, hailo, CTLFLAG_RD | CTLFLAG_MPSAFE, 0,
    "Hailo-8 AI accelerator");
static int hailo_load = 1;
SYSCTL_INT(_hw_hailo, OID_AUTO, load, CTLFLAG_RDTUN, &hailo_load, 0,
    "Load the firmware when the driver attaches");

static inline uint32_t
bridge_read(struct hailo_softc *sc, bus_size_t off)
{
	return (bus_read_4(sc->bridge, off));
}

static inline void
bridge_write(struct hailo_softc *sc, bus_size_t off, uint32_t val)
{
	bus_write_4(sc->bridge, off, val);
}

/* A card that is gone reads as all ones. */
bool
hailo_present(struct hailo_softc *sc)
{
	return ((bridge_read(sc, HAILO_BRIDGE_ID) & 0xffff) == HAILO_VENDOR);
}

/* Any user can cause some of the messages, by reading the temperature. */
bool
hailo_may_print(struct hailo_softc *sc)
{
	bool ok;

	mtx_lock(&sc->mtx);
	ok = ppsratecheck(&sc->msg_time, &sc->msg_count, 10) != 0;
	mtx_unlock(&sc->mtx);
	return (ok);
}

/*
 * Interrupts.
 */

/* Copy out of BAR 4, from any offset. */
static void
hailo_read_area(struct hailo_softc *sc, bus_size_t off, void *buf, size_t len)
{
	uint8_t *p = buf;
	uint32_t val;
	size_t n, skip;

	for (; len > 0; off += n, p += n, len -= n) {
		skip = off & 3;
		n = MIN(len, sizeof(val) - skip);
		val = htole32(bus_read_4(sc->fw, off - skip));
		memcpy(p, (uint8_t *)&val + skip, n);
	}
}

/* Keep the last notification, and free the buffer for the next one. */
static void
hailo_take_notification(struct hailo_softc *sc)
{
	uint32_t len, note;

	mtx_assert(&sc->mtx, MA_OWNED);

	note = bus_read_4(sc->fw, HAILO_FW_NOTIFY);
	if ((note & HAILO_FW_NOTIFY_INUSE) == 0)
		return;
	sc->notifications++;
	len = HAILO_FW_NOTIFY_LEN(note);
	if (len <= sizeof(sc->note)) {
		hailo_read_area(sc, HAILO_FW_NOTIFY + 4, sc->note, len);
		sc->note_len = len;
		sc->note_seq++;
		wakeup(&sc->note_seq);
	}
	bus_write_4(sc->fw, HAILO_FW_NOTIFY, note & ~HAILO_FW_NOTIFY_INUSE);
}

/* Collect the interrupts of the chip.  Returns false if there was none. */
bool
hailo_collect(struct hailo_softc *sc)
{
	uint32_t status;

	mtx_assert(&sc->mtx, MA_OWNED);

	if (!hailo_present(sc))
		return (false);
	status = bridge_read(sc, HAILO_BRIDGE_ISTATUS);
	if (status == 0)
		return (false);
	bridge_write(sc, HAILO_BRIDGE_ISTATUS, status);

	sc->events |= HAILO_INT_SW(status);
	if (!sc->booting && (HAILO_INT_SW(status) & HAILO_FW_INT_NOTIFY) != 0)
		hailo_take_notification(sc);
	if (HAILO_INT_SW(status) != 0)
		wakeup(&sc->events);
	if (!sc->booting &&
	    (status & (HAILO_INT_DMA_IN | HAILO_INT_DMA_OUT)) != 0)
		hailo_dma_intr(sc, status);
	return (true);
}

static void
hailo_intr(void *arg)
{
	struct hailo_softc *sc = arg;
	int i;

	mtx_lock(&sc->mtx);
	sc->interrupts++;
	/* An MSI is an edge: go on until nothing is left. */
	for (i = 0; i < 100 && hailo_collect(sc); i++)
		;
	mtx_unlock(&sc->mtx);
}

/* Forget old events, before the action that causes a new one. */
void
hailo_arm(struct hailo_softc *sc, bool booting)
{
	mtx_lock(&sc->mtx);
	sc->booting = booting;
	sc->events = 0;
	mtx_unlock(&sc->mtx);
}

int
hailo_wait(struct hailo_softc *sc, uint32_t event, int ms, const char *what)
{
	sbintime_t end;
	int error;

	error = 0;
	end = sbinuptime() + ms * SBT_1MS;
	mtx_lock(&sc->mtx);
	while ((sc->events & event) == 0 && error == 0) {
		if (sc->polling) {
			(void)msleep_sbt(&sc->events, &sc->mtx, 0, "hailo",
			    SBT_1MS, 0, 0);
			(void)hailo_collect(sc);
			if (sbinuptime() > end)
				break;
		} else
			error = msleep_sbt(&sc->events, &sc->mtx, 0, "hailo",
			    end, 0, C_ABSOLUTE);
	}
	if ((sc->events & event) == 0) {
		/* Tell a silent chip from an interrupt that got lost. */
		(void)hailo_collect(sc);
		if ((sc->events & event) != 0) {
			sc->lost_msi++;
			mtx_unlock(&sc->mtx);
			if (hailo_may_print(sc))
				device_printf(sc->dev, "%s: the chip is ready, "
				    "but its interrupt did not arrive\n", what);
			return (0);
		}
	}
	error = (sc->events & event) != 0 ? 0 : ETIMEDOUT;
	if (error != 0 && event != HAILO_BOOT_INT_RESET)
		sc->fw_timeouts++;
	mtx_unlock(&sc->mtx);
	if (error != 0 && hailo_may_print(sc))
		device_printf(sc->dev, "%s: no answer after %d ms%s\n", what,
		    ms, hailo_present(sc) ? "" : ", the card is gone");
	return (error);
}

static void
hailo_enable_intr(struct hailo_softc *sc)
{
	bridge_write(sc, HAILO_BRIDGE_IMASK,
	    bridge_read(sc, HAILO_BRIDGE_IMASK) | HAILO_INT_SW_ALL |
	    HAILO_INT_DMA_IN | HAILO_INT_DMA_OUT);
	(void)bridge_read(sc, HAILO_BRIDGE_IMASK);
}

static void
hailo_disable_intr(struct hailo_softc *sc)
{
	bridge_write(sc, HAILO_BRIDGE_IMASK, 0);
	(void)bridge_read(sc, HAILO_BRIDGE_IMASK);
}

/*
 * Memory of the chip.  Only for the time when no firmware runs: the window is
 * the one that the firmware uses for the control messages.
 */

/* Every write is read back, that also pushes it out. */
static void
hailo_write_check(struct hailo_softc *sc, struct resource *res, bus_size_t off,
    uint32_t val)
{
	bus_write_4(res, off, val);
	if (bus_read_4(res, off) != val)
		sc->mismatches++;
}

static void
hailo_set_window(struct hailo_softc *sc, uint64_t addr)
{
	hailo_write_check(sc, sc->bridge, HAILO_WIN0_PARAM, HAILO_WIN_PARAM_4K);
	hailo_write_check(sc, sc->bridge, HAILO_WIN0_SRC, 0);
	hailo_write_check(sc, sc->bridge, HAILO_WIN0_ADDR_LO, (uint32_t)addr);
	hailo_write_check(sc, sc->bridge, HAILO_WIN0_ADDR_HI, addr >> 32);
	hailo_write_check(sc, sc->bridge, HAILO_WIN0_TARGET,
	    HAILO_WIN_TARGET_CHIP);
}

static uint64_t
hailo_get_window(struct hailo_softc *sc)
{
	return ((uint64_t)bridge_read(sc, HAILO_WIN0_ADDR_HI) << 32 |
	    bridge_read(sc, HAILO_WIN0_ADDR_LO));
}

/* The address in the chip has to be a multiple of 4. */
static void
hailo_mem_write(struct hailo_softc *sc, uint32_t addr, const void *buf,
    size_t len)
{
	const uint8_t *p = buf;
	uint64_t saved;
	uint32_t base, off, val;
	size_t n;

	KASSERT((addr & 3) == 0, ("%s: address %#x", __func__, addr));

	saved = hailo_get_window(sc);
	base = 0;
	for (; len > 0; addr += n, p += n, len -= n) {
		off = addr & (HAILO_WIN_SIZE - 1);
		if (p == buf || off == 0) {
			base = addr - off;
			hailo_set_window(sc, base);
		}
		n = MIN(len, sizeof(val));
		/* Keep the bytes behind the end. */
		val = n == sizeof(val) ? 0 : le32toh(bus_read_4(sc->fw, off));
		memcpy(&val, p, n);
		hailo_write_check(sc, sc->fw, off, le32toh(val));
	}
	hailo_set_window(sc, saved);
}

static uint32_t
hailo_mem_read4(struct hailo_softc *sc, uint32_t addr)
{
	uint64_t saved;
	uint32_t val;

	saved = hailo_get_window(sc);
	hailo_set_window(sc, addr & ~(HAILO_WIN_SIZE - 1));
	val = bus_read_4(sc->fw, addr & (HAILO_WIN_SIZE - 1));
	hailo_set_window(sc, saved);
	return (val);
}

/*
 * Firmware.
 */

/* The parts of the firmware file */
struct hailo_image {
	const uint8_t		*header[2];	/* Application, core CPU */
	const uint8_t		*code[2];
	uint32_t		code_size[2];
	const uint8_t		*key, *content;
	uint32_t		key_size, content_size;
};

/* Take the next part of the file, NULL if it is too short. */
static const uint8_t *
hailo_take(const uint8_t **p, size_t *left, size_t size)
{
	const uint8_t *part;

	if (*left < size)
		return (NULL);
	part = *p;
	*p += size;
	*left -= size;
	return (part);
}

static int
hailo_parse_firmware(struct hailo_softc *sc, const struct firmware *file,
    struct hailo_image *img)
{
	static const uint32_t max[2] = {
	    HAILO_FW_APP_CODE_MAX, HAILO_FW_CORE_CODE_MAX };
	struct hailo_fw_header hdr;
	struct hailo_fw_certs certs;
	const uint8_t *p, *part;
	size_t left;
	int i;

	p = file->data;
	left = file->datasize;
	if (left > HAILO_FW_MAXSIZE)
		goto bad;
	for (i = 0; i < 2; i++) {
		part = hailo_take(&p, &left, sizeof(hdr));
		if (part == NULL)
			goto bad;
		memcpy(&hdr, part, sizeof(hdr));
		img->header[i] = part;
		img->code_size[i] = le32toh(hdr.code_size);
		if (le32toh(hdr.magic) != HAILO_FW_MAGIC ||
		    hdr.header_version != 0 ||
		    img->code_size[i] < HAILO_FW_CODE_MIN ||
		    img->code_size[i] > max[i])
			goto bad;
		img->code[i] = hailo_take(&p, &left, img->code_size[i]);
		if (img->code[i] == NULL)
			goto bad;
		if (i != 0)
			break;

		device_printf(sc->dev, "firmware file %u.%u.%u, %zu bytes\n",
		    le32toh(hdr.major), le32toh(hdr.minor),
		    HAILO_REV_NUMBER(le32toh(hdr.revision)), file->datasize);
		if (le32toh(hdr.major) < HAILO_FW_MAJOR_MIN ||
		    (le32toh(hdr.major) == HAILO_FW_MAJOR_MIN &&
		    le32toh(hdr.minor) < HAILO_FW_MINOR_MIN)) {
			device_printf(sc->dev, "this firmware is too old, "
			    "%u.%u or later is needed\n", HAILO_FW_MAJOR_MIN,
			    HAILO_FW_MINOR_MIN);
			return (EINVAL);
		}

		part = hailo_take(&p, &left, sizeof(certs));
		if (part == NULL)
			goto bad;
		memcpy(&certs, part, sizeof(certs));
		img->key_size = le32toh(certs.key_size);
		img->content_size = le32toh(certs.content_size);
		if (img->key_size > HAILO_FW_KEY_MAX ||
		    img->content_size > HAILO_FW_CONTENT_MAX)
			goto bad;
		img->key = hailo_take(&p, &left, img->key_size);
		img->content = hailo_take(&p, &left, img->content_size);
		if (img->key == NULL || img->content == NULL)
			goto bad;
	}
	if (left == 0)
		return (0);
bad:
	device_printf(sc->dev, "%s is not a firmware file for the Hailo-8, "
	    "error at byte %zu of %zu\n", file->name, file->datasize - left,
	    file->datasize);
	return (EINVAL);
}

static bool
hailo_firmware_runs(struct hailo_softc *sc)
{
	return (hailo_get_window(sc) == HAILO_ADDR_CONTROL);
}

/*
 * Stop the running firmware, back to the boot code.  "sure": fail unless it is
 * certain that a firmware which ran does not run any more.
 */
int
hailo_soft_reset(struct hailo_softc *sc, bool sure)
{
	int error, i;

	sure = sure && hailo_firmware_runs(sc);
	sc->reset_count++;
	hailo_arm(sc, true);
	bus_write_4(sc->fw, HAILO_FW_DOORBELL, HAILO_BELL_SOFT_RESET);
	/*
	 * No answer is fine if the boot code waits already: the window can
	 * still be where the firmware had it when the last start failed.  But
	 * the boot status alone does not tell that a firmware has ended, it
	 * may be the one from before its start.
	 */
	error = hailo_wait(sc, HAILO_BOOT_INT_RESET, HAILO_BOOT_TIMEOUT,
	    "soft reset");
	if (error != 0 && sure) {
		mtx_lock(&sc->mtx);
		sc->fw_timeouts++;
		mtx_unlock(&sc->mtx);
		return (error);
	}
	for (i = 0; i < 100; i++) {
		if (hailo_mem_read4(sc, HAILO_ADDR_BOOT_STATUS) ==
		    HAILO_BOOT_WAITING) {
			/* Now the next firmware has to move it. */
			hailo_set_window(sc, 0);
			return (0);
		}
		pause_sbt("hailorst", SBT_1MS, 0, 0);
	}
	device_printf(sc->dev, "the boot code does not start again\n");
	mtx_lock(&sc->mtx);
	sc->fw_timeouts++;
	mtx_unlock(&sc->mtx);
	return (ETIMEDOUT);
}

static int
hailo_boot(struct hailo_softc *sc, const struct hailo_image *img)
{
	const uint32_t start = htole32(1);
	uint32_t mismatches;
	int error, i;

	sc->mismatches = 0;
	hailo_mem_write(sc, HAILO_ADDR_APP_HEADER, img->header[0],
	    sizeof(struct hailo_fw_header));
	hailo_mem_write(sc, HAILO_ADDR_APP_CODE, img->code[0],
	    img->code_size[0]);
	hailo_mem_write(sc, HAILO_ADDR_KEY_CERT, img->key, img->key_size);
	hailo_mem_write(sc, HAILO_ADDR_CONTENT_CERT, img->content,
	    img->content_size);
	hailo_mem_write(sc, HAILO_ADDR_CORE_CODE, img->code[1],
	    img->code_size[1]);
	hailo_mem_write(sc, HAILO_ADDR_CORE_HEADER, img->header[1],
	    sizeof(struct hailo_fw_header));
	mismatches = sc->mismatches;
	if (!hailo_present(sc)) {
		device_printf(sc->dev, "the card is gone\n");
		return (ENXIO);
	}
	/* The boot code checks the certificates, so let it decide. */
	if (mismatches != 0)
		device_printf(sc->dev, "%u words of the firmware do not read "
		    "back as written\n", mismatches);

	hailo_arm(sc, true);
	hailo_mem_write(sc, HAILO_ADDR_BOOT_START, &start, sizeof(start));
	error = hailo_wait(sc, HAILO_BOOT_INT_RUNNING, HAILO_BOOT_TIMEOUT,
	    "firmware start");
	if (error != 0) {
		device_printf(sc->dev, "boot status %#x\n",
		    hailo_mem_read4(sc, HAILO_ADDR_BOOT_STATUS));
		return (error);
	}
	for (i = 0; i < 100; i++) {
		if (hailo_firmware_runs(sc)) {
			hailo_arm(sc, false);
			/* One may have come together with the start. */
			mtx_lock(&sc->mtx);
			hailo_take_notification(sc);
			mtx_unlock(&sc->mtx);
			hailo_enable_intr(sc);
			return (0);
		}
		pause_sbt("hailofw", 50 * SBT_1MS, 0, 0);
	}
	device_printf(sc->dev, "the firmware does not open its control area\n");
	return (ETIMEDOUT);
}

/* Which of the two CPUs of the chip has to see the request */
static uint32_t
hailo_doorbell(uint32_t opcode)
{
	switch (opcode) {
	case HAILO_OP_CORE_IDENTIFY:
	case HAILO_OP_CORE_STATE:
	case HAILO_OP_NETWORK_HEADER:
	case HAILO_OP_NETWORK_CONTEXT:
	case HAILO_OP_NETWORK_STATE:
	case HAILO_OP_NETWORK_CLEAR:
	case HAILO_OP_NETWORK_CONSTS:
		return (HAILO_BELL_CORE_CPU);
	default:
		return (HAILO_BELL_APP_CPU);
	}
}

/*
 * Send a request, the opcode comes first.  "len" is the size of the buffer for
 * the response, then the length of the response, which can be larger.
 */
static int
hailo_message(struct hailo_softc *sc, const void *request, size_t request_len,
    void *response, uint32_t *len)
{
	const uint8_t *p = request;
	uint32_t opcode, size, val;
	size_t i;
	int error;

	sx_assert(&sc->lock, SA_XLOCKED);
	MPASS(request_len >= sizeof(opcode) &&
	    request_len <= HAILO_MSG_MAXSIZE);

	memcpy(&opcode, request, sizeof(opcode));
	opcode = le32toh(opcode);
	if (!hailo_firmware_runs(sc)) {
		device_printf(sc->dev, "the firmware does not run\n");
		sc->running = false;
		return (ENXIO);
	}

	hailo_arm(sc, false);
	sc->mismatches = 0;
	hailo_write_check(sc, sc->fw, HAILO_FW_REQUEST, request_len);
	for (i = 0; i < request_len; i += sizeof(val)) {
		val = 0;
		memcpy(&val, p + i, MIN(request_len - i, sizeof(val)));
		hailo_write_check(sc, sc->fw, HAILO_FW_REQUEST + 4 + i,
		    le32toh(val));
	}
	if (sc->mismatches != 0) {
		if (hailo_may_print(sc))
			device_printf(sc->dev, "request %u: cannot write it\n",
			    opcode);
		return (EIO);
	}
	bus_write_4(sc->fw, HAILO_FW_DOORBELL, hailo_doorbell(opcode));
	error = hailo_wait(sc, HAILO_FW_INT_CONTROL, HAILO_CONTROL_TIMEOUT,
	    "control request");
	if (error != 0) {
		/* Do not ask again before the next load. */
		sc->running = false;
		return (error);
	}

	size = *len;
	*len = bus_read_4(sc->fw, HAILO_FW_RESPONSE);
	if (*len < sizeof(struct hailo_status) || *len > HAILO_MSG_MAXSIZE) {
		if (hailo_may_print(sc))
			device_printf(sc->dev, "request %u: response of %u "
			    "bytes\n", opcode, *len);
		return (EIO);
	}
	hailo_read_area(sc, HAILO_FW_RESPONSE + 4, response, MIN(*len, size));
	return (0);
}

/*
 * A request of the driver, without parameters.  A response that is longer than
 * expected is fine, a newer firmware may add fields at the end.
 */
static int
hailo_control(struct hailo_softc *sc, uint32_t opcode, void *response,
    size_t size)
{
	const uint32_t request = htole32(opcode);
	struct hailo_status status;
	uint32_t len;
	int error;

	MPASS(size >= sizeof(status));

	len = size;
	error = hailo_message(sc, &request, sizeof(request), response, &len);
	if (error != 0)
		return (error);
	memcpy(&status, response, sizeof(status));
	if (status.major != 0) {
		mtx_lock(&sc->mtx);
		sc->fw_errors++;
		mtx_unlock(&sc->mtx);
		if (hailo_may_print(sc))
			device_printf(sc->dev, "request %u: firmware error "
			    "%#x, %#x\n", opcode, le32toh(status.major),
			    le32toh(status.minor));
		return (EIO);
	}
	if (len < size) {
		if (hailo_may_print(sc))
			device_printf(sc->dev, "request %u: response of %u "
			    "bytes, expected %zu\n", opcode, len, size);
		return (EIO);
	}
	return (0);
}

/* Stop the network that is active, the way a program does it. */
int
hailo_network_reset(struct hailo_softc *sc)
{
	struct hailo_network_state request;
	struct hailo_status status;
	uint32_t len;
	int error;

	memset(&request, 0, sizeof(request));
	request.opcode = htole32(HAILO_OP_NETWORK_STATE);
	request.state = HAILO_NETWORK_RESET;
	request.network = HAILO_NETWORK_NONE;
	len = sizeof(status);
	error = hailo_message(sc, &request, sizeof(request), &status, &len);
	if (error == 0 && status.major != 0) {
		mtx_lock(&sc->mtx);
		sc->fw_errors++;
		mtx_unlock(&sc->mtx);
		device_printf(sc->dev, "reset of the network: firmware error "
		    "%#x, %#x\n", le32toh(status.major),
		    le32toh(status.minor));
		error = EIO;
	}
	return (error);
}

static const char *
hailo_arch_name(uint32_t arch)
{
	switch (arch) {
	case 0:
		return ("Hailo-8 A0");
	case 1:
		return ("Hailo-8");
	case 2:
		return ("Hailo-8L");
	default:
		return ("unknown chip");
	}
}

/* Text of the firmware: not terminated, and not to be trusted. */
static void
hailo_text(struct sbuf *sb, const uint8_t *text, uint32_t len, size_t max)
{
	size_t i;

	len = MIN(le32toh(len), max);
	for (i = 0; i < len && text[i] != 0; i++)
		sbuf_putc(sb, text[i] >= ' ' && text[i] < 0x7f ? text[i] : '?');
}

static void
hailo_version(struct sbuf *sb, const struct hailo_fw_version *v)
{
	sbuf_printf(sb, "%u.%u.%u", le32toh(v->major), le32toh(v->minor),
	    HAILO_REV_NUMBER(le32toh(v->revision)));
}

static int
hailo_identify(struct hailo_softc *sc)
{
	struct hailo_core_identity core;
	int error;

	error = hailo_control(sc, HAILO_OP_IDENTIFY, &sc->id, sizeof(sc->id));
	if (error != 0)
		return (error);
	/* This one shows that the second CPU runs as well. */
	error = hailo_control(sc, HAILO_OP_CORE_IDENTIFY, &core, sizeof(core));
	if (error != 0)
		return (error);
	sc->core = core.fw;
	if ((le32toh(core.fw.revision) & HAILO_REV_CORE) == 0)
		device_printf(sc->dev, "the core CPU does not run a core "
		    "firmware, revision %#x\n", le32toh(core.fw.revision));
	return (0);
}

static void
hailo_report(struct hailo_softc *sc)
{
	struct sbuf sb;
	char buf[128];

	sbuf_new(&sb, buf, sizeof(buf), SBUF_FIXEDLEN);
	sbuf_cat(&sb, hailo_arch_name(le32toh(sc->id.arch)));
	sbuf_cat(&sb, ", firmware ");
	hailo_version(&sb, &sc->id.fw);
	sbuf_cat(&sb, ", core CPU ");
	hailo_version(&sb, &sc->core);
	(void)sbuf_finish(&sb);
	device_printf(sc->dev, "%s\n", sbuf_data(&sb));
	sbuf_delete(&sb);
}

static int
hailo_load_file(struct hailo_softc *sc)
{
	const struct firmware *file;
	struct hailo_image img;
	bool allowed;
	int error;

	file = firmware_get_flags(HAILO_FW_NAME, FIRMWARE_GET_NOWARN);
	if (file == NULL) {
		device_printf(sc->dev, "no firmware, put it at "
		    "/boot/firmware/%s and set dev.hailo.%d.load=1\n",
		    HAILO_FW_NAME, device_get_unit(sc->dev));
		return (ENOENT);
	}

	sx_xlock(&sc->lock);
	/* The one that uses the DMA has to stop it first. */
	sx_xlock(&sc->dma_lock);
	error = sc->lost ? ENXIO : sc->owner != NULL ? EBUSY : 0;
	sx_xunlock(&sc->dma_lock);
	/* A bad file must not stop a firmware that runs. */
	allowed = error == 0;
	if (error == 0)
		error = hailo_parse_firmware(sc, file, &img);
	if (error == 0) {
		sc->running = false;
		if (hailo_firmware_runs(sc))
			error = hailo_soft_reset(sc, false);
		else if (hailo_mem_read4(sc, HAILO_ADDR_BOOT_STATUS) !=
		    HAILO_BOOT_WAITING)
			/* Not expected, maybe the last start failed: try. */
			(void)hailo_soft_reset(sc, false);
		if (error == 0)
			error = hailo_boot(sc, &img);
		if (error == 0)
			error = hailo_identify(sc);
		if (error == 0) {
			sc->running = true;
			hailo_report(sc);
		}
	}
	if (allowed) {
		/* Even without success: now it is up to the user. */
		sx_xlock(&sc->dma_lock);
		sc->reload = false;
		sx_xunlock(&sc->dma_lock);
	}
	sx_xunlock(&sc->lock);
	firmware_put(file, FIRMWARE_UNLOAD);
	return (error);
}

/*
 * A detach must not wait for this one: kldunload(8) holds the lock of the
 * kernel linker, and firmware(9) needs the same lock to find the file.
 */
static int
hailo_load_firmware(struct hailo_softc *sc)
{
	int error;

	mtx_lock(&sc->mtx);
	if (sc->loading || sc->detaching || sc->suspended) {
		mtx_unlock(&sc->mtx);
		return (EBUSY);
	}
	sc->loading = true;
	mtx_unlock(&sc->mtx);

	error = hailo_load_file(sc);

	mtx_lock(&sc->mtx);
	sc->loading = false;
	mtx_unlock(&sc->mtx);
	return (error);
}

/* The chip was reset, make it ready for the next program. */
static void
hailo_reload_firmware(struct hailo_softc *sc)
{
	bool reload, wait;
	int error;

	for (;;) {
		sx_slock(&sc->dma_lock);
		reload = sc->reload;
		sx_sunlock(&sc->dma_lock);
		/* The user may have loaded it at the same time. */
		if (!reload)
			return;
		error = hailo_load_firmware(sc);
		mtx_lock(&sc->mtx);
		wait = error == EBUSY && !sc->suspended;
		mtx_unlock(&sc->mtx);
		if (!wait)
			break;
		pause_sbt("hailorl", 10 * SBT_1MS, 0, 0);
	}
	if (error == 0)
		return;
	/* Programs must not wait for what does not come. */
	sx_xlock(&sc->dma_lock);
	sc->reload = false;
	sx_xunlock(&sc->dma_lock);
	device_printf(sc->dev, "cannot load the firmware again, error %d, try "
	    "dev.hailo.%d.load=1\n", error, device_get_unit(sc->dev));
}

/*
 * Sysctl.
 */

static int
hailo_sysctl_load(SYSCTL_HANDLER_ARGS)
{
	struct hailo_softc *sc = arg1;
	int error, val;

	val = 0;
	error = sysctl_handle_int(oidp, &val, 0, req);
	if (error != 0 || req->newptr == NULL)
		return (error);
	if (val != 1)
		return (EINVAL);
	return (hailo_load_firmware(sc));
}

enum { HAILO_INFO_CHIP, HAILO_INFO_FIRMWARE, HAILO_INFO_CORE, HAILO_INFO_BOARD,
    HAILO_INFO_PRODUCT, HAILO_INFO_PART, HAILO_INFO_SERIAL };

static int
hailo_sysctl_info(SYSCTL_HANDLER_ARGS)
{
	struct hailo_softc *sc = arg1;
	const struct hailo_identity *id = &sc->id;
	struct sbuf sb;
	char buf[64];
	int error;

	sbuf_new(&sb, buf, sizeof(buf), SBUF_FIXEDLEN | SBUF_INCLUDENUL);
	sx_slock(&sc->lock);
	if (sc->running) {
		switch (arg2) {
		case HAILO_INFO_CHIP:
			sbuf_cat(&sb, hailo_arch_name(le32toh(id->arch)));
			break;
		case HAILO_INFO_FIRMWARE:
			hailo_version(&sb, &id->fw);
			break;
		case HAILO_INFO_CORE:
			hailo_version(&sb, &sc->core);
			break;
		case HAILO_INFO_BOARD:
			hailo_text(&sb, id->board, id->board_len,
			    sizeof(id->board));
			break;
		case HAILO_INFO_PRODUCT:
			hailo_text(&sb, id->product, id->product_len,
			    sizeof(id->product));
			break;
		case HAILO_INFO_PART:
			hailo_text(&sb, id->part, id->part_len,
			    sizeof(id->part));
			break;
		case HAILO_INFO_SERIAL:
			hailo_text(&sb, id->serial, id->serial_len,
			    sizeof(id->serial));
			break;
		}
	}
	sx_sunlock(&sc->lock);
	error = sbuf_finish(&sb);
	if (error == 0)
		error = SYSCTL_OUT(req, sbuf_data(&sb), sbuf_len(&sb));
	sbuf_delete(&sb);
	return (error);
}

/* IEEE 754 single to thousandths, without the FPU.  -1000000 if not sane. */
static int
hailo_milli(uint32_t f)
{
	uint64_t val;
	int exp;

	exp = (int)((f >> 23) & 0xff) - 127;
	if (exp < -10)
		return (0);
	if (exp > 9)
		return (-1000000);
	val = (uint64_t)((f & 0x7fffff) | 0x800000) * 1000;
	val = (val + (1ull << (22 - exp))) >> (23 - exp);
	return ((f & 0x80000000) != 0 ? -(int)val : (int)val);
}

static int
hailo_sysctl_temperature(SYSCTL_HANDLER_ARGS)
{
	struct hailo_softc *sc = arg1;
	struct hailo_temperature t;
	int error, milli, val;

	sx_xlock(&sc->lock);
	error = sc->running ? hailo_control(sc, HAILO_OP_TEMPERATURE, &t,
	    sizeof(t)) : ENXIO;
	sx_xunlock(&sc->lock);
	if (error != 0)
		return (error);
	milli = hailo_milli(le32toh(t.sensor[arg2]));
	if (milli < -273000)
		return (EIO);
	val = (milli + 273150) / 100;
	return (sysctl_handle_int(oidp, &val, 0, req));
}

static void
hailo_add_sysctls(struct hailo_softc *sc)
{
	static const struct {
		const char *name, *descr;
	} info[] = {
		[HAILO_INFO_CHIP] = { "chip", "Chip" },
		[HAILO_INFO_FIRMWARE] = { "firmware", "Firmware version" },
		[HAILO_INFO_CORE] = { "firmware_core",
		    "Firmware version of the core CPU" },
		[HAILO_INFO_BOARD] = { "board", "Name of the board" },
		[HAILO_INFO_PRODUCT] = { "product", "Product name" },
		[HAILO_INFO_PART] = { "part_number", "Part number" },
		[HAILO_INFO_SERIAL] = { "serial_number", "Serial number" },
	};
	struct sysctl_ctx_list *ctx = &sc->sysctl_ctx;
	struct sysctl_oid_list *top;
	u_int i;

	top = SYSCTL_CHILDREN(device_get_sysctl_tree(sc->dev));
	for (i = 0; i < nitems(info); i++)
		SYSCTL_ADD_PROC(ctx, top, OID_AUTO, info[i].name,
		    CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_MPSAFE, sc, i,
		    hailo_sysctl_info, "A", info[i].descr);
	SYSCTL_ADD_PROC(ctx, top, OID_AUTO, "temperature",
	    CTLTYPE_INT | CTLFLAG_RD | CTLFLAG_MPSAFE, sc, 0,
	    hailo_sysctl_temperature, "IK", "Temperature, sensor 0");
	SYSCTL_ADD_PROC(ctx, top, OID_AUTO, "temperature1",
	    CTLTYPE_INT | CTLFLAG_RD | CTLFLAG_MPSAFE, sc, 1,
	    hailo_sysctl_temperature, "IK", "Temperature, sensor 1");
	SYSCTL_ADD_PROC(ctx, top, OID_AUTO, "load",
	    CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_MPSAFE, sc, 0,
	    hailo_sysctl_load, "I", "Write 1 to load the firmware again");
	SYSCTL_ADD_UINT(ctx, top, OID_AUTO, "interrupts", CTLFLAG_RD,
	    &sc->interrupts, 0, "Interrupts");
	SYSCTL_ADD_UINT(ctx, top, OID_AUTO, "lost_msi", CTLFLAG_RD,
	    &sc->lost_msi, 0, "Events of the chip whose interrupt was lost");
	SYSCTL_ADD_UINT(ctx, top, OID_AUTO, "notifications", CTLFLAG_RD,
	    &sc->notifications, 0, "Notifications of the firmware");
	SYSCTL_ADD_UINT(ctx, top, OID_AUTO, "fw_timeouts", CTLFLAG_RD,
	    &sc->fw_timeouts, 0, "Firmware waits that timed out");
	SYSCTL_ADD_UINT(ctx, top, OID_AUTO, "fw_errors", CTLFLAG_RD,
	    &sc->fw_errors, 0,
	    "Driver-initiated firmware requests that returned an error");
	SYSCTL_ADD_UINT(ctx, top, OID_AUTO, "reset_count", CTLFLAG_RD,
	    &sc->reset_count, 0, "Soft resets issued to the chip");
	hailo_dma_sysctls(sc, top);
}

/*
 * Device node.
 */

/*
 * The firmware can reach all memory of the computer and the flash memory of
 * the card.  Programs may ask questions and run a network, nothing else.
 */
static bool
hailo_request_allowed(uint32_t opcode)
{
	switch (opcode) {
	case HAILO_OP_IDENTIFY:
	case HAILO_OP_CORE_IDENTIFY:
	case HAILO_OP_INFORMATION:
	case HAILO_OP_TEMPERATURE:
	case HAILO_OP_HEALTH:
	case HAILO_OP_THROTTLING:
	case HAILO_OP_OVERCURRENT:
	case HAILO_OP_IDLE_TIME:
	case HAILO_OP_APP_STATE:
	case HAILO_OP_CORE_STATE:
	case HAILO_OP_BOARD_CONFIG:
	case HAILO_OP_EXAMINE_CONFIG:
	case HAILO_OP_READ_CONFIG:
	case HAILO_OP_POWER_GET:
	case HAILO_OP_POWER_STOP:
	/*
	 * A measurement can suspend the overcurrent protection of the card.
	 * It resumes by itself after a single one, but a continuous one
	 * (HAILO_OP_POWER_SET and _START) would last until a program stops
	 * it, and the program can die before that.
	 */
	case HAILO_OP_POWER:
	/* These have more checks in hailo_dma_request(). */
	case HAILO_OP_NETWORK_HEADER:
	case HAILO_OP_NETWORK_CONTEXT:
	case HAILO_OP_NETWORK_STATE:
	case HAILO_OP_NETWORK_CLEAR:
	case HAILO_OP_NETWORK_CONSTS:
		return (true);
	default:
		return (false);
	}
}

static int
hailo_ioctl_control(struct hailo_file *f, struct hailo_if_control *c)
{
	struct hailo_softc *sc = f->sc;
	struct hailo_status status;
	uint32_t opcode;
	int error;

	if (c->request_len < sizeof(opcode) ||
	    c->request_len > HAILO_MSG_MAXSIZE)
		return (EINVAL);
	memcpy(&opcode, c->request, sizeof(opcode));
	opcode = le32toh(opcode);
	if (!hailo_request_allowed(opcode))
		return (EOPNOTSUPP);

	error = sx_xlock_sig(&sc->lock);
	if (error != 0)
		return (error);
	memset(c->response, 0, sizeof(c->response));
	c->response_len = sizeof(c->response);
	/* An error of the firmware is in the response, for the library. */
	error = !sc->running ? ENXIO :
	    hailo_dma_request(f, opcode, c->request, c->request_len);
	if (error == 0) {
		error = hailo_message(sc, c->request, c->request_len,
		    c->response, &c->response_len);
		memcpy(&status, c->response, sizeof(status));
		hailo_dma_response(sc, opcode, c->request, error == 0 &&
		    status.major == 0);
	}
	sx_xunlock(&sc->lock);
	return (error);
}

static int
hailo_ioctl_notify(struct hailo_softc *sc, struct hailo_file *f,
    struct hailo_if_notification *n)
{
	int error;

	error = 0;
	mtx_lock(&sc->mtx);
	while (!f->off && f->seen == sc->note_seq && error == 0)
		error = msleep(&sc->note_seq, &sc->mtx, PCATCH, "hailont", 0);
	if (f->off)
		error = ECANCELED;
	if (error == 0) {
		/* Only the last one is kept, like in the Linux driver. */
		f->seen = sc->note_seq;
		n->len = sc->note_len;
		memcpy(n->data, sc->note, sc->note_len);
	}
	mtx_unlock(&sc->mtx);
	return (error);
}

static int
hailo_ioctl_log(struct hailo_softc *sc, struct hailo_if_log *l)
{
	bus_size_t base;
	uint32_t chip, host;
	size_t len, n;
	int error;

	if (l->size > sizeof(l->data))
		return (EINVAL);
	base = l->app_cpu != 0 ? HAILO_FW_LOG_APP : HAILO_FW_LOG_CORE;

	error = sx_xlock_sig(&sc->lock);
	if (error != 0)
		return (error);
	if (!sc->running || !hailo_firmware_runs(sc)) {
		error = ENXIO;
		goto out;
	}
	host = bus_read_4(sc->fw, base + HAILO_LOG_HOST);
	chip = bus_read_4(sc->fw, base + HAILO_LOG_CHIP);
	if (host >= HAILO_LOG_SIZE || chip >= HAILO_LOG_SIZE) {
		if (hailo_may_print(sc))
			device_printf(sc->dev, "bad offsets in the log, "
			    "%#x and %#x\n", host, chip);
		error = EIO;
		goto out;
	}
	len = (chip + HAILO_LOG_SIZE - host) % HAILO_LOG_SIZE;
	len = MIN(len, l->size);
	n = MIN(len, HAILO_LOG_SIZE - host);
	hailo_read_area(sc, base + HAILO_LOG_DATA + host, l->data, n);
	hailo_read_area(sc, base + HAILO_LOG_DATA, l->data + n, len - n);
	if (len > 0)
		bus_write_4(sc->fw, base + HAILO_LOG_HOST,
		    (host + len) % HAILO_LOG_SIZE);
	l->len = len;
out:
	sx_xunlock(&sc->lock);
	return (error);
}

static int
hailo_ioctl(struct cdev *cdev, u_long cmd, caddr_t data, int fflag,
    struct thread *td)
{
	struct hailo_softc *sc = cdev->si_drv1;
	struct hailo_if_properties *prop;
	struct hailo_if_version *ver;
	struct hailo_file *f;
	int error;

	error = devfs_get_cdevpriv((void **)&f);
	if (error != 0)
		return (error);

	switch (cmd) {
	case HAILO_IOC_PROPERTIES:
		prop = (struct hailo_if_properties *)data;
		memset(prop, 0, sizeof(*prop));
		prop->desc_max_page_size = sc->max_page_size;
		prop->dma_engines = 1;
		sx_slock(&sc->lock);
		prop->fw_loaded = sc->running;
		sx_sunlock(&sc->lock);
		return (0);
	case HAILO_IOC_VERSION:
		ver = (struct hailo_if_version *)data;
		ver->major = HAILO_IF_MAJOR;
		ver->minor = HAILO_IF_MINOR;
		ver->revision = HAILO_IF_REVISION;
		return (0);
	case HAILO_IOC_CONTROL:
		return (hailo_ioctl_control(f,
		    (struct hailo_if_control *)data));
	case HAILO_IOC_NOTIFY:
		return (hailo_ioctl_notify(sc, f,
		    (struct hailo_if_notification *)data));
	case HAILO_IOC_NOTIFY_OFF:
		mtx_lock(&sc->mtx);
		f->off = true;
		wakeup(&sc->note_seq);
		mtx_unlock(&sc->mtx);
		return (0);
	case HAILO_IOC_LOG:
		return (hailo_ioctl_log(sc, (struct hailo_if_log *)data));
	default:
		return (hailo_dma_ioctl(f, cmd, data));
	}
}

/* destroy_dev() waits for this one. */
static void
hailo_file_dtor(void *arg)
{
	struct hailo_file *f = arg;
	struct hailo_softc *sc = f->sc;

	if (hailo_dma_close(f))
		hailo_reload_firmware(sc);
	mtx_lock(&sc->mtx);
	sc->opens--;
	mtx_unlock(&sc->mtx);
	free(f, M_HAILO);
}

static int
hailo_open(struct cdev *cdev, int oflags, int devtype, struct thread *td)
{
	struct hailo_softc *sc = cdev->si_drv1;
	struct hailo_file *f;
	int error;

	f = malloc(sizeof(*f), M_HAILO, M_WAITOK | M_ZERO);
	f->sc = sc;
	mtx_lock(&sc->mtx);
	if (sc->detaching) {
		mtx_unlock(&sc->mtx);
		free(f, M_HAILO);
		return (ENXIO);
	}
	sc->opens++;
	f->seen = sc->note_seq;
	mtx_unlock(&sc->mtx);
	error = devfs_set_cdevpriv(f, hailo_file_dtor);
	if (error != 0)
		hailo_file_dtor(f);
	return (error);
}

static struct cdevsw hailo_cdevsw = {
	.d_version =	D_VERSION,
	.d_name =	"hailo",
	.d_open =	hailo_open,
	.d_ioctl =	hailo_ioctl,
};

static int
hailo_make_dev(struct hailo_softc *sc)
{
	struct make_dev_args args;

	make_dev_args_init(&args);
	args.mda_devsw = &hailo_cdevsw;
	args.mda_uid = UID_ROOT;
	args.mda_gid = GID_WHEEL;
	args.mda_mode = 0600;
	args.mda_si_drv1 = sc;
	return (make_dev_s(&args, &sc->cdev, "hailo%d",
	    device_get_unit(sc->dev)));
}

/*
 * Device.
 */

static int
hailo_probe(device_t dev)
{
	if (pci_get_vendor(dev) != HAILO_VENDOR ||
	    pci_get_device(dev) != HAILO_DEVICE_HAILO8)
		return (ENXIO);
	device_set_desc(dev, "Hailo-8 AI accelerator");
	return (BUS_PROBE_DEFAULT);
}

static int
hailo_detach(device_t dev)
{
	struct hailo_softc *sc = device_get_softc(dev);

	mtx_lock(&sc->mtx);
	/* A card that did not stop would write again after the next attach. */
	if (sc->loading || sc->detaching || sc->opens != 0 || sc->lost) {
		mtx_unlock(&sc->mtx);
		return (EBUSY);
	}
	sc->detaching = true;
	mtx_unlock(&sc->mtx);

	if (sc->cdev != NULL)
		destroy_dev(sc->cdev);
	/* Waits for the handlers that still run. */
	sysctl_ctx_free(&sc->sysctl_ctx);
	if (sc->bridge != NULL && sc->ih != NULL)
		hailo_disable_intr(sc);
	if (sc->ih != NULL)
		bus_teardown_intr(dev, sc->irq, sc->ih);
	pci_disable_busmaster(dev);
	if (sc->irq != NULL) {
		bus_release_resource(dev, SYS_RES_IRQ, 1, sc->irq);
		pci_release_msi(dev);
	}
	hailo_dma_detach(sc);
	if (sc->fw != NULL)
		bus_release_resource(dev, SYS_RES_MEMORY, PCIR_BAR(4), sc->fw);
	if (sc->vdma != NULL)
		bus_release_resource(dev, SYS_RES_MEMORY, PCIR_BAR(2),
		    sc->vdma);
	if (sc->bridge != NULL)
		bus_release_resource(dev, SYS_RES_MEMORY, PCIR_BAR(0),
		    sc->bridge);
	mtx_destroy(&sc->mtx);
	sx_destroy(&sc->dma_lock);
	sx_destroy(&sc->lock);
	return (0);
}

static int
hailo_shutdown(device_t dev)
{
	struct hailo_softc *sc = device_get_softc(dev);

	/* No program runs any more.  Whatever the chip does, keep it inside. */
	hailo_disable_intr(sc);
	pci_disable_busmaster(dev);
	return (0);
}

/* The chip forgets the firmware, so no program may use it meanwhile. */
static int
hailo_suspend(device_t dev)
{
	struct hailo_softc *sc = device_get_softc(dev);
	int error;

	sx_xlock(&sc->lock);
	sx_xlock(&sc->dma_lock);
	mtx_lock(&sc->mtx);
	if (sc->loading || sc->detaching || sc->owner != NULL || sc->lost)
		error = EBUSY;
	else {
		error = 0;
		sc->suspended = true;
	}
	mtx_unlock(&sc->mtx);
	if (error == 0) {
		sc->running = false;
		hailo_disable_intr(sc);
	}
	sx_xunlock(&sc->dma_lock);
	sx_xunlock(&sc->lock);
	return (error);
}

static int
hailo_resume(device_t dev)
{
	struct hailo_softc *sc = device_get_softc(dev);

	bridge_write(sc, HAILO_BRIDGE_ISTATUS, ~0u);
	hailo_enable_intr(sc);
	mtx_lock(&sc->mtx);
	sc->suspended = false;
	mtx_unlock(&sc->mtx);
	device_printf(dev, "set dev.hailo.%d.load=1 to load the firmware "
	    "again\n", device_get_unit(dev));
	return (0);
}

static int
hailo_attach(device_t dev)
{
	struct hailo_softc *sc = device_get_softc(dev);
	int count, error, rid;

	sc->dev = dev;
	sx_init(&sc->lock, "hailo");
	sx_init(&sc->dma_lock, "hailo DMA");
	mtx_init(&sc->mtx, "hailo events", NULL, MTX_DEF);
	sysctl_ctx_init(&sc->sysctl_ctx);

	rid = PCIR_BAR(0);
	sc->bridge = bus_alloc_resource_any(dev, SYS_RES_MEMORY, &rid,
	    RF_ACTIVE);
	rid = PCIR_BAR(2);
	sc->vdma = bus_alloc_resource_any(dev, SYS_RES_MEMORY, &rid,
	    RF_ACTIVE);
	rid = PCIR_BAR(4);
	sc->fw = bus_alloc_resource_any(dev, SYS_RES_MEMORY, &rid, RF_ACTIVE);
	if (sc->bridge == NULL || sc->vdma == NULL || sc->fw == NULL ||
	    rman_get_size(sc->bridge) < HAILO_BRIDGE_MINSIZE ||
	    rman_get_size(sc->vdma) < HAILO_VDMA_MINSIZE ||
	    rman_get_size(sc->fw) < HAILO_FW_MINSIZE) {
		device_printf(dev, "cannot map the registers\n");
		error = ENXIO;
		goto fail;
	}
	if (!hailo_present(sc)) {
		device_printf(dev, "the registers do not answer, ID %#x\n",
		    bridge_read(sc, HAILO_BRIDGE_ID));
		error = ENXIO;
		goto fail;
	}

	error = hailo_dma_attach(sc);
	if (error != 0)
		goto fail;

	/* The chip has a single MSI and Linux uses no other interrupt. */
	hailo_disable_intr(sc);
	count = 1;
	error = pci_alloc_msi(dev, &count);
	if (error != 0) {
		device_printf(dev, "cannot allocate the MSI, error %d\n",
		    error);
		goto fail;
	}
	rid = 1;
	sc->irq = bus_alloc_resource_any(dev, SYS_RES_IRQ, &rid, RF_ACTIVE);
	if (sc->irq == NULL) {
		pci_release_msi(dev);
		device_printf(dev, "cannot allocate the interrupt\n");
		error = ENXIO;
		goto fail;
	}
	error = bus_setup_intr(dev, sc->irq, INTR_TYPE_MISC | INTR_MPSAFE,
	    NULL, hailo_intr, sc, &sc->ih);
	if (error != 0) {
		sc->ih = NULL;
		device_printf(dev, "cannot set up the interrupt, error %d\n",
		    error);
		goto fail;
	}
	/*
	 * An MSI is a write to memory, so it needs this.  It also lets the
	 * card reach all memory: a Raspberry Pi 5 has no IOMMU for it.
	 */
	pci_enable_busmaster(dev);
	bridge_write(sc, HAILO_BRIDGE_ISTATUS, ~0u);
	hailo_enable_intr(sc);
	error = hailo_make_dev(sc);
	if (error != 0) {
		device_printf(dev, "cannot create the device node, error %d\n",
		    error);
		goto fail;
	}
	hailo_add_sysctls(sc);

	/* Without a firmware the driver stays, "load" can try again. */
	if (hailo_load != 0 && root_mounted())
		(void)hailo_load_firmware(sc);
	else
		device_printf(dev, "set dev.hailo.%d.load=1 to load the "
		    "firmware\n", device_get_unit(dev));
	return (0);

fail:
	(void)hailo_detach(dev);
	return (error);
}

static device_method_t hailo_methods[] = {
	DEVMETHOD(device_probe,		hailo_probe),
	DEVMETHOD(device_attach,	hailo_attach),
	DEVMETHOD(device_detach,	hailo_detach),
	DEVMETHOD(device_shutdown,	hailo_shutdown),
	DEVMETHOD(device_suspend,	hailo_suspend),
	DEVMETHOD(device_resume,	hailo_resume),

	DEVMETHOD_END
};

static driver_t hailo_driver = {
	"hailo",
	hailo_methods,
	sizeof(struct hailo_softc),
};

/*
 * No PNP information on purpose: devmatch(8) would load the module at every
 * boot, and that should wait until the driver has proven itself.
 */
DRIVER_MODULE(hailo, pci, hailo_driver, NULL, NULL);
MODULE_VERSION(hailo, 1);
MODULE_DEPEND(hailo, pci, 1, 1, 1);
MODULE_DEPEND(hailo, firmware, 1, 1, 1);
