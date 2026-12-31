/*-
 * SPDX-License-Identifier: BSD-2-Clause
 *
 * Copyright (c) 2026 spagu
 */

/*
 * Data path codec, gate and counters; see cywfm_data.h for the layout.
 * Fields are read and written byte by byte, so the code does not depend
 * on the host's byte order or on the alignment of the buffer.
 */

#ifndef _KERNEL
#include <string.h>
#endif

#include "cywfm_data.h"

/*
 * Decode the BCDC data header at the start of a payload of len bytes.
 * The version is reported, not checked (cywfm_data.h).
 */
enum cywfmDataResult
cywfmBdcParse(const uint8_t *buf, size_t len, struct cywfmBdcHdr *hdr)
{
	size_t off;

	if (len < CYWFM_BDC_LEN)
		return (CYWFM_DATA_SHORT);
	off = CYWFM_BDC_LEN + (size_t)buf[3] * 4;
	if (off > len)
		return (CYWFM_DATA_BAD_OFFSET);
	hdr->version = buf[0] >> 4;
	hdr->prio = buf[1] & CYWFM_BDC_PRIO_MASK;
	hdr->ifIdx = buf[2] & CYWFM_BDC_IF_MASK;
	hdr->pktOff = off;
	return (CYWFM_DATA_OK);
}

/*
 * Complete a data frame whose packet of pktLen bytes the caller has put
 * at buf + CYWFM_DATA_TX_OFF: the SDPCM headers and the BCDC data header
 * (firmware interface ifIdx, no data offset) go in front of it.  Index
 * 0, the primary interface, gives the frames of every run before multi-vap.
 * *frameLen is the frame length; the transfer pads it
 * (cywfmSdpcmXferLen()).
 */
enum cywfmDataResult
cywfmDataTxFrame(uint8_t *buf, size_t bufSize, uint8_t seq, uint8_t ifIdx,
    uint8_t prio, size_t pktLen, size_t *frameLen)
{
	uint8_t *bdc = buf + CYWFM_SDPCM_HDR_LEN;

	if (ifIdx > CYWFM_BDC_IF_MASK)
		return (CYWFM_DATA_BAD_IF);
	if (pktLen > CYWFM_ETHER_MAX)
		return (CYWFM_DATA_LONG);
	if (CYWFM_DATA_TX_OFF + pktLen > bufSize)
		return (CYWFM_DATA_NO_ROOM);
	bdc[0] = CYWFM_BDC_VER << 4;
	bdc[1] = prio & CYWFM_BDC_PRIO_MASK;
	bdc[2] = ifIdx;
	bdc[3] = 0;
	/* Cannot fail: the frame is below the limit and fits the buffer. */
	(void)cywfmSdpcmBuild(buf, bufSize, seq, CYWFM_SDPCM_CHAN_DATA, bdc,
	    CYWFM_BDC_LEN + pktLen, frameLen);
	return (CYWFM_DATA_OK);
}

/*
 * Where the Ethernet packet lies in a data channel payload of len
 * bytes, and the firmware interface it came on (*ifIdx, bits 0-3 of the
 * header).  A packet with the firmware event type is refused: events
 * come on their own channel, and one on the data channel may have come
 * over the air.
 */
enum cywfmDataResult
cywfmDataRxPacket(const uint8_t *buf, size_t len, size_t *off,
    size_t *pktLen, uint8_t *ifIdx)
{
	struct cywfmBdcHdr hdr;
	enum cywfmDataResult res;
	const uint8_t *pkt;
	size_t n;

	res = cywfmBdcParse(buf, len, &hdr);
	if (res != CYWFM_DATA_OK)
		return (res);
	n = len - hdr.pktOff;
	if (n < CYWFM_ETHER_HDR)
		return (CYWFM_DATA_SHORT);
	if (n > CYWFM_ETHER_MAX)
		return (CYWFM_DATA_LONG);
	pkt = buf + hdr.pktOff;
	if ((pkt[12] << 8 | pkt[13]) == CYWFM_ETHERTYPE_BRCM)
		return (CYWFM_DATA_FW_EVENT);
	*off = hdr.pktOff;
	*pktLen = n;
	*ifIdx = hdr.ifIdx;
	return (CYWFM_DATA_OK);
}

/* Precedence of a priority: best effort (0) and 2 swap places. */
uint8_t
cywfmDataPrec(uint8_t prio)
{

	prio &= CYWFM_BDC_PRIO_MASK;
	return (prio == 0 || prio == 2 ? prio ^ 2 : prio);
}

/* True when a packet of priority prio may go to the chip now. */
bool
cywfmDataGate(uint8_t txSeq, uint8_t window, uint8_t fcMask, uint8_t prio)
{

	return (cywfmSdpcmCanSend(txSeq, window) &&
	    (fcMask & (1u << cywfmDataPrec(prio))) == 0);
}

/*
 * The class of a drop for a full queue: flow control holds the priority
 * (checked first), else the credit window is shut, else the gate is open
 * and the poll thread has not come round yet.
 */
enum cywfmTxFullWhy
cywfmDataFullWhy(uint8_t txSeq, uint8_t txWindow, uint8_t fcMask,
    uint8_t prio)
{

	if ((fcMask & (1u << cywfmDataPrec(prio))) != 0)
		return (CYWFM_TXFULL_FLOW);
	if (!cywfmSdpcmCanSend(txSeq, txWindow))
		return (CYWFM_TXFULL_CREDIT);
	return (CYWFM_TXFULL_ROUND);
}

/*
 * Ticks the poll thread may sleep before its next round; 0: none.
 *
 * rxMore: the receive drain stopped at its bound.  txPending: a packet
 * waits in the transmit queue.  gateOpen: the chip takes it now.
 * flowStopped: the firmware's flow control mask holds it.  With a
 * packet waiting only for a credit the next one arrives in a frame
 * header, so the thread looks again after busyTicks instead of a whole
 * interval (idleTicks); busyTicks 0 or above the interval keeps the
 * interval.  A stop by flow control keeps the interval too: it may last
 * long (docs/boards.md, a Pi 4 run spent 30 minutes polling at 1 ms),
 * and the start arrives in a frame header like any other.
 */
int
cywfmDataPollWait(bool rxMore, bool txPending, bool gateOpen,
    bool flowStopped, int idleTicks, int busyTicks)
{

	if (rxMore || (txPending && gateOpen))
		return (0);
	if (txPending && !flowStopped && busyTicks > 0 &&
	    busyTicks < idleTicks)
		return (busyTicks);
	return (idleTicks);
}

/*
 * Count a change of the flow control mask for priority prio.  Returns
 * -1 when its fifo stopped, 1 when it started again, 0 otherwise.
 */
int
cywfmDataFlow(struct cywfmDataStats *st, uint8_t oldMask, uint8_t newMask,
    uint8_t prio)
{
	uint8_t bit = (uint8_t)(1u << cywfmDataPrec(prio));

	if ((oldMask & bit) == (newMask & bit))
		return (0);
	if ((newMask & bit) != 0) {
		st->flowStops++;
		return (-1);
	}
	st->flowStarts++;
	return (1);
}

/* The flow control mask a mailbox word carries, if it carries one. */
bool
cywfmDataMboxFc(uint32_t mbox, uint8_t *fcMask)
{

	if ((mbox & CYWFM_MBOX_FC) == 0)
		return (false);
	*fcMask = (uint8_t)(mbox >> CYWFM_MBOX_FC_SHIFT);
	return (true);
}

/* True for an Ethernet frame of type EAPOL (no VLAN tag). */
bool
cywfmDataIsEapol(const uint8_t *pkt, size_t len)
{

	return (len >= CYWFM_ETHER_HDR &&
	    ((unsigned)pkt[12] << 8 | pkt[13]) == CYWFM_ETHERTYPE_EAPOL);
}

static uint32_t
cywfmDataBe32(const uint8_t *p)
{

	return ((uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 |
	    (uint32_t)p[2] << 8 | p[3]);
}

/*
 * Look at a packet of pktLen bytes for the chip, whose first len bytes are at
 * pkt (CYWFM_TCP_HDR_MAX of them, or the whole packet).
 */
void
cywfmDataTcpParse(const uint8_t *pkt, size_t len, size_t pktLen,
    struct cywfmTcpInfo *info)
{
	const uint8_t *addr, *ip, *opt, *tcp;
	size_t addrLen, ipLen, left;
	unsigned int type;

	memset(info, 0, sizeof(*info));
	info->kind = CYWFM_TCP_NONE;
	if (len < CYWFM_ETHER_HDR)
		return;
	type = (unsigned)pkt[12] << 8 | pkt[13];
	ip = pkt + CYWFM_ETHER_HDR;
	left = len - CYWFM_ETHER_HDR;
	if (type == 0x0800) {
		if (left < 20 || ip[9] != 6)
			return;
		info->kind = CYWFM_TCP_UNKNOWN;
		/* Options, or a fragment. */
		if (ip[0] != 0x45 || (ip[6] & 0x3f) != 0 || ip[7] != 0)
			return;
		info->tos = ip[1];
		ipLen = (size_t)ip[2] << 8 | ip[3];
		addr = ip + 12;
		addrLen = 8;
		tcp = ip + 20;
	} else if (type == 0x86dd) {
		if (left < 40)
			return;
		if (ip[6] != 6) {
			/* TCP may follow an extension header. */
			if (ip[6] != 17 && ip[6] != 58)
				info->kind = CYWFM_TCP_UNKNOWN;
			return;
		}
		info->kind = CYWFM_TCP_UNKNOWN;
		info->tos = (uint8_t)(ip[0] << 4 | ip[1] >> 4);
		ipLen = 40 + ((size_t)ip[4] << 8 | ip[5]);
		addr = ip + 8;
		addrLen = 32;
		tcp = ip + 40;
	} else
		return;
	left -= (size_t)(tcp - ip);
	if (left < 20 || ipLen > pktLen - CYWFM_ETHER_HDR)
		return;
	info->hdrLen = (uint8_t)((tcp[12] >> 4) * 4);
	if (info->hdrLen < 20 || info->hdrLen > left)
		return;
	info->kind = CYWFM_TCP_OTHER;
	memcpy(info->flow, pkt, CYWFM_ETHER_HDR);
	memcpy(info->flow + CYWFM_ETHER_HDR, addr, addrLen);
	memcpy(info->flow + CYWFM_ETHER_HDR + 32, tcp, 4);
	info->seq = cywfmDataBe32(tcp + 4);
	info->ack = cywfmDataBe32(tcp + 8);
	info->win = (uint16_t)(tcp[14] << 8 | tcp[15]);
	/* Payload, or a flag beside ACK (the low bits of byte 12 are flags). */
	if (ipLen != (size_t)(tcp - ip) + info->hdrLen ||
	    (tcp[12] & 0x0f) != 0 || tcp[13] != 0x10)
		return;
	/* No option, or NOP, NOP, timestamp as every stack sends it. */
	opt = tcp + 20;
	if (info->hdrLen != 20 && (info->hdrLen != 32 || opt[0] != 1 ||
	    opt[1] != 1 || opt[2] != 8 || opt[3] != 10))
		return;
	info->kind = CYWFM_TCP_ACK;
}

/* Can a and b belong to one direction of the same connection? */
bool
cywfmDataTcpSameFlow(const struct cywfmTcpInfo *a,
    const struct cywfmTcpInfo *b)
{

	if (a->kind == CYWFM_TCP_NONE || b->kind == CYWFM_TCP_NONE)
		return (false);
	if (a->kind == CYWFM_TCP_UNKNOWN || b->kind == CYWFM_TCP_UNKNOWN)
		return (true);
	return (memcmp(a->flow, b->flow, sizeof(a->flow)) == 0);
}

/* A duplicate ACK of prev: the sender counts them, so none may go. */
bool
cywfmDataAckIsDup(const struct cywfmTcpInfo *prev,
    const struct cywfmTcpInfo *ack)
{

	return (prev->kind == CYWFM_TCP_ACK && ack->kind == CYWFM_TCP_ACK &&
	    prev->ack == ack->ack && prev->win == ack->win);
}

/*
 * Says ack all that old does?  Both are pure ACKs of the same connection
 * with no data between them, and ack acknowledges more, or the same with
 * another window.
 */
bool
cywfmDataAckReplaces(const struct cywfmTcpInfo *ack,
    const struct cywfmTcpInfo *old)
{
	uint32_t more = ack->ack - old->ack;

	if (ack->kind != CYWFM_TCP_ACK || old->kind != CYWFM_TCP_ACK ||
	    !cywfmDataTcpSameFlow(ack, old) || ack->seq != old->seq ||
	    ack->tos != old->tos || ack->hdrLen != old->hdrLen)
		return (false);
	return (more != 0 ? more < 0x80000000u : ack->win != old->win);
}

/*
 * Which message of the handshakes an EAPOL-Key frame is, for a debug
 * line; NULL when it is no EAPOL-Key frame of descriptor type RSN (2) or
 * WPA (254).  The key information is read as the standard sends it,
 * most significant byte first.
 */
const char *
cywfmDataEapolKeyName(const uint8_t *pkt, size_t len)
{
	unsigned int info;
	bool ack, mic, pairwise;

	if (!cywfmDataIsEapol(pkt, len) || len < CYWFM_EAPOL_KEY_MIN ||
	    pkt[CYWFM_ETHER_HDR + 1] != CYWFM_EAPOL_TYPE_KEY ||
	    (pkt[CYWFM_ETHER_HDR + 4] != 2 && pkt[CYWFM_ETHER_HDR + 4] != 254))
		return (NULL);
	info = (unsigned int)pkt[CYWFM_ETHER_HDR + 5] << 8 |
	    pkt[CYWFM_ETHER_HDR + 6];
	pairwise = (info & CYWFM_EAPOL_KI_PAIRWISE) != 0;
	ack = (info & CYWFM_EAPOL_KI_ACK) != 0;
	mic = (info & CYWFM_EAPOL_KI_MIC) != 0;
	if (pairwise && ack && !mic)
		return ("4-way message 1");
	if (pairwise && ack && (info & CYWFM_EAPOL_KI_INSTALL) != 0)
		return ("4-way message 3");
	if (pairwise && mic && !ack)
		return ((info & CYWFM_EAPOL_KI_SECURE) != 0 ?
		    "4-way message 4" : "4-way message 2");
	if (!pairwise && mic)
		return (ack ? "group message 1" : "group message 2");
	return ("key frame");
}

/*
 * May a packet of pktLen bytes join a transmit queue that holds up to
 * qMax?  Counts it as queued, or as dropped with the reason returned.
 */
enum cywfmTxDrop
cywfmDataTxAdmit(struct cywfmDataStats *st, size_t pktLen, bool running,
    unsigned int qMax)
{
	enum cywfmTxDrop drop;

	if (!running)
		drop = CYWFM_TXD_DOWN;
	else if (pktLen < CYWFM_ETHER_HDR)
		drop = CYWFM_TXD_SHORT;
	else if (pktLen > CYWFM_ETHER_MAX)
		drop = CYWFM_TXD_LONG;
	else if (st->txQueued >= qMax)
		drop = CYWFM_TXD_QFULL;
	else {
		st->txQueued++;
		if (st->txQueued > st->txQueuePeak)
			st->txQueuePeak = st->txQueued;
		return (CYWFM_TXD_NONE);
	}
	st->txDrop[drop]++;
	return (drop);
}

/* A queued packet left the queue: sent (CYWFM_TXD_NONE) or dropped. */
void
cywfmDataTxDone(struct cywfmDataStats *st, size_t pktLen,
    enum cywfmTxDrop drop)
{

	if (st->txQueued > 0)
		st->txQueued--;
	if (drop != CYWFM_TXD_NONE) {
		st->txDrop[drop]++;
		return;
	}
	st->txPackets++;
	st->txBytes += pktLen;
}

/* A received packet went up (CYWFM_RXD_NONE) or was dropped. */
void
cywfmDataRxDone(struct cywfmDataStats *st, size_t pktLen,
    enum cywfmRxDrop drop)
{

	if (drop != CYWFM_RXD_NONE) {
		st->rxDrop[drop]++;
		return;
	}
	st->rxPackets++;
	st->rxBytes += pktLen;
}

/* The receive drop reason of a result of cywfmDataRxPacket(). */
enum cywfmRxDrop
cywfmDataRxDrop(enum cywfmDataResult res)
{

	switch (res) {
	case CYWFM_DATA_OK:
		return (CYWFM_RXD_NONE);
	case CYWFM_DATA_SHORT:
		return (CYWFM_RXD_SHORT);
	case CYWFM_DATA_LONG:
		return (CYWFM_RXD_LONG);
	case CYWFM_DATA_FW_EVENT:
		return (CYWFM_RXD_EVENT);
	default:
		return (CYWFM_RXD_HDR);
	}
}

const char *
cywfmDataResultName(enum cywfmDataResult result)
{

	switch (result) {
	case CYWFM_DATA_OK:
		return ("ok");
	case CYWFM_DATA_SHORT:
		return ("shorter than the headers");
	case CYWFM_DATA_BAD_OFFSET:
		return ("data offset past the frame");
	case CYWFM_DATA_LONG:
		return ("packet above the limit");
	case CYWFM_DATA_FW_EVENT:
		return ("firmware event type on the data channel");
	case CYWFM_DATA_NO_ROOM:
		return ("no room for the frame");
	case CYWFM_DATA_BAD_IF:
		return ("interface index above 15");
	default:
		return ("unknown result");
	}
}
