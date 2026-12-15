//
//  MtkPvRadio.cpp
//  SimpleMtkWlan
//
//  Paravirtual Wi-Fi HAL for QEMU's `reims-wlan-pci`. The device model owns
//  the synthetic "reims" BSS and splits the air: normal infrastructure frames
//  terminate inside QEMU, everything else (AWDL, action frames, foreign
//  BSSes) travels over the host helper's SEQPACKET socket to the real radio.
//  This driver sees raw 802.11 in both directions on two rings; there is no
//  firmware, no crypto engine, and no offload path — the AP is open, and
//  AirDrop encrypts above 802.11.
//
//  The ABI is reims-wlan-pci.h's; PV_* constants come from MtkPvRadio.hpp.
//
//  SPDX-License-Identifier: GPL-2.0-or-later
//

#include <compat.h>
#include "MtkPvRadio.hpp"

#include <IOKit/IOMapper.h>
#include <IOKit/IOLib.h>		/* IOSleep */

/* Same aliases the mwx HAL uses: this tree's names are _ifnet and __mbuf. */
#define ifnet _ifnet
#define mbuf __mbuf

/*
 * The same small OpenBSD-flavored malloc/mbuf shims MtkMwx.cpp defines
 * locally; TODO: lift them into a shared header when the two HALs can
 * agree on one copy.
 */
#ifndef M_DEVBUF
#define M_DEVBUF 0
#endif
#ifndef M_NOWAIT
#define M_NOWAIT 0
#endif
#ifndef M_WAITOK
#define M_WAITOK 0
#endif

static inline struct mbuf *
m_gethdr(int how, int type)
{
	struct mbuf *m = NULL;
	mbuf_gethdr(how, type, &m);
	return m;
}

static inline struct mbuf *
MCLGETL(struct mbuf *m, int how, size_t len)
{
	u_int32_t chunks = 1;
	if (m == NULL) {
		if (mbuf_allocpacket(how, len, &chunks, &m) != 0)
			return NULL;
	} else if (mbuf_getcluster(how, mbuf_type(m), len, &m) != 0) {
		return NULL;
	}
	return m;
}

#define PVLOG(...) IOLog("pvdbg2: pv " __VA_ARGS__)
#define PV_UNUSED(x) ((void)(x))

OSDefineMetaClassAndStructors(MtkPvRadio, MtkHalService)

/* ---------------- registers ---------------- */

static inline uint32_t
pv_r32(struct PvSoftC *sc, uint32_t off)
{
	return *(volatile const uint32_t *)(sc->sc_regs + off);
}

static inline void
pv_w32(struct PvSoftC *sc, uint32_t off, uint32_t val)
{
	*(volatile uint32_t *)(sc->sc_regs + off) = val;
}

static inline uint64_t
pv_r64(struct PvSoftC *sc, uint32_t off)
{
	return *(volatile const uint64_t *)(sc->sc_regs + off);
}

static inline void
pv_w64(struct PvSoftC *sc, uint32_t off, uint64_t val)
{
	*(volatile uint64_t *)(sc->sc_regs + off) = val;
}

/* ---------------- forward ---------------- */

static void	pv_start(struct ifnet *ifp);
static int	pv_ioctl(struct ifnet *, u_long, caddr_t);
static void	pv_watchdog(struct ifnet *);
static int	pv_intr(void *);
static int	pv_newstate(struct ieee80211com *, enum ieee80211_state, int);
static int	pv_bgscan(struct ieee80211com *);
extern "C" void	MtkPvMark(struct ieee80211com *, int);
static int	pv_set_key(struct ieee80211com *, struct ieee80211_node *,
		    struct ieee80211_key *);
static void	pv_delete_key(struct ieee80211com *, struct ieee80211_node *,
		    struct ieee80211_key *);

#define PV_DEVNAME(sc)	((sc)->sc_ic.ic_if.if_xname)

/*
 * The radio's channel is the device's to know: PV_REG_CHANNEL says where the
 * host left it, and CHANNEL_REQ is the only way to move it (the helper's
 * regulatory table, not us, decides whether the move happens). True when a
 * request left: the radio will be somewhere else in ~0.2 s, and frames sent
 * before that would be on the old channel.
 */
static bool
pv_set_channel(struct PvSoftC *sc, uint8_t chan)
{
	if (chan == 0 || chan == sc->sc_channel)
		return false;
	sc->sc_channel = chan;
	pv_w32(sc, PV_REG_CHANNEL_REQ, chan);
	PVLOG("%s: channel request %u\n", PV_DEVNAME(sc), chan);
	return true;
}

/* ---------------- DMA ---------------- */

static int
pv_dma_alloc(struct PvSoftC *sc)
{
	struct {
		IOBufferMemoryDescriptor **mem;
		void **virt;
		bus_addr_t *pa;
		size_t size;
		size_t align;
		int cached;
	} what[] = {
		{ &sc->sc_rxdesc_mem, (void **)&sc->sc_rxdesc,
		  &sc->sc_rxdesc_pa, PV_RING_COUNT * PV_DESC_SIZE, 4096, 1 },
		{ &sc->sc_txdesc_mem, (void **)&sc->sc_txdesc,
		  &sc->sc_txdesc_pa, PV_RING_COUNT * PV_DESC_SIZE, 4096, 1 },
		{ &sc->sc_rxdata_mem, (void **)&sc->sc_rxdata,
		  &sc->sc_rxdata_pa, PV_RING_COUNT * PV_FRAME_MAX, 4096, 0 },
		{ &sc->sc_txdata_mem, (void **)&sc->sc_txdata,
		  &sc->sc_txdata_pa, PV_RING_COUNT * PV_FRAME_MAX, 4096, 0 },
	};

	for (auto &w : what) {
		bus_dma_segment_t seg;
		int rsegs;
		int error;
		if (w.cached)
			error = bus_dmamem_alloc_cached(0, w.size, w.align,
			    &seg, &rsegs);
		else
			error = bus_dmamem_alloc(0, w.size, w.align, 0,
			    &seg, 1, &rsegs, 0);
		if (error || seg.buf == NULL) {
			PVLOG("dma alloc %zu failed (%d)\n", w.size, error);
			return ENOMEM;
		}
		*w.mem = seg.buf;
		*w.pa = seg.ds_addr;
		void *kva = NULL;
		if (bus_dmamem_map(0, &seg, 1, w.size, &kva, 0) != 0 ||
		    kva == NULL) {
			PVLOG("dma map %zu failed\n", w.size);
			return ENOMEM;
		}
		*w.virt = kva;
		memset(kva, 0, w.size);
	}

	/* Offer every RX slot: capacity in LEN, buffer in ADDR, FLAGS zero. */
	for (uint32_t i = 0; i < PV_RING_COUNT; i++) {
		sc->sc_rxdesc[i].len = PV_FRAME_MAX;
		sc->sc_rxdesc[i].flags = 0;
		sc->sc_rxdesc[i].addr =
		    htole64(sc->sc_rxdata_pa + (uint64_t)i * PV_FRAME_MAX);
		sc->sc_txdesc[i].addr =
		    htole64(sc->sc_txdata_pa + (uint64_t)i * PV_FRAME_MAX);
	}
	return 0;
}

static void
pv_dma_release(struct PvSoftC *sc)
{
	if (sc->sc_txdata_mem) { sc->sc_txdata_mem->complete();
		sc->sc_txdata_mem->release(); sc->sc_txdata_mem = NULL; }
	if (sc->sc_rxdata_mem) { sc->sc_rxdata_mem->complete();
		sc->sc_rxdata_mem->release(); sc->sc_rxdata_mem = NULL; }
	if (sc->sc_txdesc_mem) { sc->sc_txdesc_mem->complete();
		sc->sc_txdesc_mem->release(); sc->sc_txdesc_mem = NULL; }
	if (sc->sc_rxdesc_mem) { sc->sc_rxdesc_mem->complete();
		sc->sc_rxdesc_mem->release(); sc->sc_rxdesc_mem = NULL; }
}

/* ---------------- TX ---------------- */

static inline uint32_t
pv_tx_room(struct PvSoftC *sc)
{
	uint32_t cons = pv_r32(sc, PV_REG_TX_CONSUMER);
	return (uint32_t)PV_RING_COUNT - (sc->sc_tx_prod - cons);
}

/* Copy one frame into the next TX slot and kick. Frees m. */
static int
pv_tx_frame(struct PvSoftC *sc, struct mbuf *m)
{
	struct ifnet *ifp = &sc->sc_ic.ic_if;
	uint32_t len;

	/*
	 * No defragment step: mbuf_copydata walks the chain, and the
	 * in-place m_defrag shim cannot be made to work against the XNU
	 * mbuf KPI (it corrupted the cluster pool and panicked the guest).
	 */
	len = mbuf_pkthdr_len(m);
	if (len == 0 || len > PV_FRAME_MAX) {
		m_freem(m);
		ifp->if_oerrors++;
		return EMSGSIZE;
	}
	/*
	 * Callers on two threads (main work loop: pv_start; WCL work queue:
	 * pv_bgscan's probes and MtkPvMark) share the slot and the producer
	 * index. Room is re-checked under the lock: the unlocked check in
	 * pv_start can be beaten by the other thread, and the bgscan
	 * callers do not check at all — overwriting an unconsumed slot
	 * would corrupt a frame the device has not read yet.
	 */
	IOSimpleLockLock(sc->sc_tx_lock);
	if (pv_tx_room(sc) == 0) {
		IOSimpleLockUnlock(sc->sc_tx_lock);
		m_freem(m);
		ifp->if_oerrors++;
		return ENOBUFS;
	}
	uint32_t idx = sc->sc_tx_prod & (PV_RING_COUNT - 1);
	if (mbuf_copydata(m, 0, len, sc->sc_txdata + (size_t)idx * PV_FRAME_MAX) != 0) {
		IOSimpleLockUnlock(sc->sc_tx_lock);
		m_freem(m);
		return ENOMEM;
	}
	sc->sc_txdesc[idx].len = len;
	sc->sc_txdesc[idx].flags = 0;
	/* Produce, then kick: the device re-reads the slot on the drain. */
	sc->sc_tx_prod++;
	pv_w32(sc, PV_REG_TX_PRODUCER, sc->sc_tx_prod);
	pv_w32(sc, PV_REG_TX_KICK, 1);
	sc->sc_tx_pkts++;
	IOSimpleLockUnlock(sc->sc_tx_lock);
	m_freem(m);
	return 0;
}

static void
pv_start(struct ifnet *ifp)
{
	struct PvSoftC *sc = (struct PvSoftC *)ifp->if_softc;
	struct ieee80211com *ic = &sc->sc_ic;
	struct ieee80211_node *ni;
	struct mbuf *m;
	int mgmt;
	int s = splnet();

	if (!(ifp->if_flags & IFF_RUNNING) || ifq_is_oactive(&ifp->if_snd)) {
		splx(s);
		return;
	}

	for (;;) {
		/* Management frames first; they must flow in every state. */
		m = mq_dequeue(&ic->ic_mgtq);
		if (m != NULL) {
			/*
			 * ieee80211_send_mgmt (and tx_compressed_bar) took a
			 * node reference for this frame and parked the node in
			 * rcvif; it is ours to drop once the frame is sent, as
			 * hal_mwx does.
			 */
			ni = (struct ieee80211_node *)mbuf_pkthdr_rcvif(m);
			mgmt = 1;
			goto sendit;
		}
		if (ic->ic_state != IEEE80211_S_RUN ||
		    (ic->ic_xflags & IEEE80211_F_TX_MGMT_ONLY))
			break;
		if (pv_tx_room(sc) == 0) {
			/* Stop pulling; the TX interrupt restarts us. */
			ifq_set_oactive(&ifp->if_snd);
			break;
		}
		m = ifq_dequeue(&ifp->if_snd);
		if (m == NULL)
			break;
		if ((m = ieee80211_encap(ifp, m, &ni)) == NULL) {
			ifp->if_oerrors++;
			continue;
		}
		mgmt = 0;
	sendit:
		if (pv_tx_room(sc) == 0) {
			if (mgmt) {
				/*
				 * Should not happen for management; do not
				 * lose it. The frame goes back with its node
				 * reference (still in rcvif). mq_enqueue frees
				 * the frame when the queue is full, and then
				 * the reference is ours to drop.
				 */
				if (mq_enqueue(&ic->ic_mgtq, m) != 0 &&
				    ni != NULL)
					ieee80211_release_node(ic, ni);
			} else {
				/*
				 * The other TX thread took the room between
				 * the check above and here. A data frame has
				 * no node in rcvif, so it cannot ride ic_mgtq.
				 */
				m_freem(m);
				ifp->if_oerrors++;
				if (ni != NULL)
					ieee80211_release_node(ic, ni);
			}
			ifq_set_oactive(&ifp->if_snd);
			break;
		}
		(void)pv_tx_frame(sc, m);
		if (ni != NULL)
			ieee80211_release_node(ic, ni);
	}
	splx(s);
}

/* ---------------- RX ---------------- */

static void
pv_rx_drain(struct PvSoftC *sc)
{
	struct ieee80211com *ic = &sc->sc_ic;
	struct ifnet *ifp = &ic->ic_if;
	struct mbuf_list mlout = MBUF_LIST_INITIALIZER();
	uint32_t prod = pv_r32(sc, PV_REG_RX_PRODUCER);

	while (sc->sc_rx_cons != prod) {
		uint32_t idx = sc->sc_rx_cons & (PV_RING_COUNT - 1);
		uint32_t len = sc->sc_rxdesc[idx].len;
		sc->sc_rx_cons++;
		pv_w32(sc, PV_REG_RX_CONSUMER, sc->sc_rx_cons);
		/* Re-offer the slot whatever happens to this frame. */
		sc->sc_rxdesc[idx].len = PV_FRAME_MAX;

		if (len == 0 || len > PV_FRAME_MAX) {
			sc->sc_rx_drop++;
			continue;
		}
		struct mbuf *m = MCLGETL(NULL, M_DONTWAIT, len);
		if (m == NULL) {
			sc->sc_rx_drop++;
			continue;
		}
		/*
		 * mbuf_allocpacket reserves capacity but leaves each segment's
		 * length at zero, and copyback walks the chain by length: set
		 * the lengths across the chain before copying, as hal_mwx does.
		 * Without this net80211 and the IP stack receive a frame whose
		 * length disagrees with its data; the mismatch corrupts the
		 * mbuf/cluster pools and the guest panics minutes into any data
		 * session (MCHECK m_type garbage, NULL derefs in _m_get and
		 * _m_drop_extended on unrelated senders).
		 */
		{
			size_t remaining = len;
			struct mbuf *seg;
			for (seg = m; seg != NULL; seg = mbuf_next(seg)) {
				size_t capacity =
				    mbuf_len(seg) + mbuf_trailingspace(seg);
				size_t used =
				    remaining < capacity ? remaining : capacity;
				mbuf_setlen(seg, used);
				remaining -= used;
			}
			if (remaining != 0) {
				m_freem(m);
				sc->sc_rx_drop++;
				continue;
			}
		}
		mbuf_pkthdr_setlen(m, len);
		if (mbuf_copyback(m, 0, len,
		    sc->sc_rxdata + (size_t)idx * PV_FRAME_MAX,
		    M_DONTWAIT) != 0) {
			m_freem(m);
			sc->sc_rx_drop++;
			continue;
		}
		struct ieee80211_rxinfo rxi;
		memset(&rxi, 0, sizeof(rxi));
		rxi.rxi_rssi = -45;		/* the register ABI carries no
						 * signal yet; honest middle */
		rxi.rxi_chan = sc->sc_channel;

		struct ieee80211_frame *wh = mtod(m, struct ieee80211_frame *);
		struct ieee80211_node *ni = ieee80211_find_rxnode(ic, wh);
		ieee80211_inputm(ifp, m, ni, &rxi, &mlout);
		ieee80211_release_node(ic, ni);
		sc->sc_rx_pkts++;
	}
	if (!ml_empty(&mlout))
		if_input(ifp, &mlout);
}

/* ---------------- interrupt ---------------- */

static int
pv_intr(void *arg)
{
	struct PvSoftC *sc = (struct PvSoftC *)arg;
	struct ifnet *ifp = &sc->sc_ic.ic_if;
	int s = splnet();
	uint32_t status = pv_r32(sc, PV_REG_INT_STATUS);

	if (status == 0) {
		splx(s);
		return 0;
	}
	/*
	 * newstate runs re-entrant from here; nothing below may sleep. Set
	 * only past the spurious-interrupt return, which would otherwise
	 * leave it stuck true and make pv_newstate skip its channel settle.
	 */
	sc->sc_in_rx = true;
	pv_w32(sc, PV_REG_INT_STATUS, status);	/* write-1-to-clear */

	if (status & PV_INT_RX)
		pv_rx_drain(sc);
	if (status & PV_INT_TX) {
		if (ifq_is_oactive(&ifp->if_snd)) {
			ifq_clr_oactive(&ifp->if_snd);
			pv_start(ifp);
		}
	}
	if (status & PV_INT_RADIO)
		PVLOG("%s: radio link now %u\n", PV_DEVNAME(sc),
		    pv_r32(sc, PV_REG_RADIO));
	sc->sc_in_rx = false;
	splx(s);
	return 0;
}

/* ---------------- 802.11 glue ---------------- */

/* The helper re-creates its monitor vif on every channel change (~0.2 s). */
#define PV_CHANNEL_SETTLE_MS 300

/*
 * Follow the radio before any state that puts frames on it — and drive the
 * handshake mwx leaves to firmware: open-system AUTH here, (re)assoc there.
 * The core's input path advances AUTH -> ASSOC -> RUN as the answers arrive
 * through the ring; its mgmt timer retries if a frame was lost, including
 * one sent while the radio was still tuning to the target's channel.
 */
static int
pv_newstate(struct ieee80211com *ic, enum ieee80211_state nstate, int arg)
{
	struct PvSoftC *sc = (struct PvSoftC *)ic->ic_softc;
	struct ieee80211_node *ni = ic->ic_bss;

	MtkPvMark(ic, 5 + nstate);
	switch (nstate) {
	case IEEE80211_S_SCAN:
		PVLOG("newstate SCAN from %d in_rx %d\n", ic->ic_state,
		    sc->sc_in_rx);
		pv_set_channel(sc, (uint8_t)pv_r32(sc, PV_REG_CHANNEL));
		break;
	case IEEE80211_S_AUTH:
	case IEEE80211_S_ASSOC:
		PVLOG("newstate %d from %d chan %u\n", nstate, ic->ic_state,
		    ieee80211_chan2ieee(ic, ni->ni_chan));
		if (pv_set_channel(sc,
		    (uint8_t)ieee80211_chan2ieee(ic, ni->ni_chan)) &&
		    !sc->sc_in_rx)
			IOSleep(PV_CHANNEL_SETTLE_MS);
		if (nstate == IEEE80211_S_AUTH) {
			IEEE80211_SEND_MGMT(ic, ni,
			    IEEE80211_FC0_SUBTYPE_AUTH,
			    IEEE80211_AUTH_OPEN_REQUEST);
		} else {
			IEEE80211_SEND_MGMT(ic, ni,
			    ni->ni_fails++ > 2 ?
			    IEEE80211_FC0_SUBTYPE_REASSOC_REQ :
			    IEEE80211_FC0_SUBTYPE_ASSOC_REQ, 0);
		}
		break;
	default:
		PVLOG("newstate %d from %d\n", nstate, ic->ic_state);
		break;
	}
	return (*sc->sc_newstate)(ic, nstate, arg);
}

/* Build and send one broadcast probe request; frees m on every path. */
static int
pv_send_probe(struct PvSoftC *sc, struct ieee80211com *ic)
{
	struct mbuf *m;
	struct ieee80211_frame *wh;
	uint8_t *item;
	static const uint8_t bcast[IEEE80211_ADDR_LEN] = {
		0xff, 0xff, 0xff, 0xff, 0xff, 0xff };
	const uint16_t hdrlen = sizeof(struct ieee80211_frame);
	const uint16_t bodylen = 14; /* cap(2) tsf(8) listen(2) any-SSID(2) */

	m = m_gethdr(M_DONTWAIT, MT_DATA);
	if (m == NULL)
		return ENOBUFS;
	mbuf_setlen(m, hdrlen + bodylen);
	mbuf_pkthdr_setlen(m, hdrlen + bodylen);
	wh = mtod(m, struct ieee80211_frame *);
	memset(wh, 0, sizeof(*wh));
	wh->i_fc[0] = IEEE80211_FC0_TYPE_MGT | IEEE80211_FC0_SUBTYPE_PROBE_REQ;	wh->i_fc[1] = 0;
	IEEE80211_ADDR_COPY(wh->i_addr1, bcast);
	IEEE80211_ADDR_COPY(wh->i_addr2, ic->ic_myaddr);
	IEEE80211_ADDR_COPY(wh->i_addr3, bcast);
	item = (uint8_t *)(wh + 1);
	item[0] = IEEE80211_CAPINFO_ESS & 0xff;
	item[1] = IEEE80211_CAPINFO_ESS >> 8;
	memset(item + 2, 0, 8);		/* timestamp */
	item[10] = 1; item[11] = 0;	/* listen interval */
	item[12] = 0; item[13] = 0;	/* SSID element, length 0: any */
	return pv_tx_frame(sc, m);
}

/*
 * Debug breadcrumbs while the kprintf path is unreachable: a management
 * frame of subtype 13 (action, which the device forwards untouched) whose
 * total length is 96 + code. QEMU's reims-wlan-pci reports every short frame
 * it forwards, so the host's qemu.log reads as a trace of the driver's
 * state machine.
 */
extern "C" void
MtkPvMark(struct ieee80211com *ic, int code)
{
	struct PvSoftC *sc = (struct PvSoftC *)ic->ic_softc;
	struct mbuf *m;
	struct ieee80211_frame *wh;
	static const uint8_t bcast[IEEE80211_ADDR_LEN] = {
		0xff, 0xff, 0xff, 0xff, 0xff, 0xff };
	const uint16_t len = 96 + (uint16_t)code;

	if (sc == NULL || sc->sc_map == NULL)
		return;
	m = m_gethdr(M_DONTWAIT, MT_DATA);
	if (m == NULL)
		return;
	mbuf_setlen(m, len);
	mbuf_pkthdr_setlen(m, len);
	wh = mtod(m, struct ieee80211_frame *);
	memset(wh, 0, len);
	wh->i_fc[0] = IEEE80211_FC0_TYPE_MGT | (13 << 4);
	IEEE80211_ADDR_COPY(wh->i_addr1, bcast);
	IEEE80211_ADDR_COPY(wh->i_addr2, ic->ic_myaddr);
	IEEE80211_ADDR_COPY(wh->i_addr3, bcast);
	(void)pv_tx_frame(sc, m);
}

/*
 * Hop, dwell, probe: the helper re-tunes the physical radio on request
 * (~0.2 s to re-create its monitor vif) and honors CHANNEL_REQ only for
 * its regulatory allow-list — the same {6, 44, 149} table as
 * crates/reims-wifi-radio's tx_allowed(), which is the authority. Beacons
 * and probe answers come back through the ring into the core's scan table
 * while we dwell.
 */
#define PV_SCAN_LISTEN_MS 200
static const uint8_t pv_scan_chans[] = { 6, 44, 149 };

static int
pv_bgscan(struct ieee80211com *ic)
{
	struct PvSoftC *sc = (struct PvSoftC *)ic->ic_softc;
	unsigned i;

	/* Called from a work-loop or task thread — never from pv_intr. */
	PVLOG("bgscan start\n");
	MtkPvMark(ic, 1);
	for (i = 0; i < sizeof(pv_scan_chans) / sizeof(pv_scan_chans[0]);
	    i++) {
		pv_set_channel(sc, pv_scan_chans[i]);
		IOSleep(PV_CHANNEL_SETTLE_MS);
		(void)pv_send_probe(sc, ic);
		IOSleep(PV_SCAN_LISTEN_MS);
	}
	/*
	 * The sweep left the radio on the last hop. Associated (wclScanKick
	 * runs this from S_RUN as a background scan), end_scan keeps the
	 * link, so put the radio back on the BSS's channel first: otherwise
	 * the device sits on 149 while net80211 believes it is on the BSS's
	 * channel, and every data frame goes out on the wrong one.
	 */
	if (ic->ic_state == IEEE80211_S_RUN && ic->ic_bss != NULL &&
	    ic->ic_bss->ni_chan != NULL &&
	    ic->ic_bss->ni_chan != IEEE80211_CHAN_ANYC) {
		if (pv_set_channel(sc,
		    (uint8_t)ieee80211_chan2ieee(ic, ic->ic_bss->ni_chan)))
			IOSleep(PV_CHANNEL_SETTLE_MS);
	}
	PVLOG("bgscan done\n");
	MtkPvMark(ic, 2);
	/*
	 * mwx's firmware reports scan completion and the core then ends the
	 * scan; here the sweep above is the whole scan, so end it. That is
	 * what fires IEEE80211_EVT_SCAN_DONE, which completes the WCL scan
	 * the family is waiting on, and it lands the core back in INIT so
	 * the next request starts a fresh session.
	 */
	ieee80211_end_scan(&ic->ic_if);
	return 0;
}

static int
pv_set_key(struct ieee80211com *ic, struct ieee80211_node *ni,
    struct ieee80211_key *k)
{
	/* The synthetic AP is open; AWDL data is unencrypted at 802.11.
	 * If a key ever must live "in hardware", this is where the control
	 * message would go — for now, refuse cleanly and let the core's
	 * software crypto decide (TODO Phase 2: software CCMP via the core). */
	PV_UNUSED(ic); PV_UNUSED(ni); PV_UNUSED(k);
	return -1;
}

static void
pv_delete_key(struct ieee80211com *ic, struct ieee80211_node *ni,
    struct ieee80211_key *k)
{
	PV_UNUSED(ic); PV_UNUSED(ni); PV_UNUSED(k);
}

static void
pv_watchdog(struct ifnet *ifp)
{
	struct PvSoftC *sc = (struct PvSoftC *)ifp->if_softc;
	PVLOG("%s: watchdog; tx=%u rx=%u drop=%u\n", PV_DEVNAME(sc),
	    sc->sc_tx_pkts, sc->sc_rx_pkts, sc->sc_rx_drop);
}

static int
pv_ioctl(struct ifnet *ifp, u_long cmd, caddr_t data)
{
	int s = splnet();
	int err = 0;

	switch (cmd) {
	case SIOCSIFADDR:
		ifp->if_flags |= IFF_UP;
		/* FALLTHROUGH */
	case SIOCSIFFLAGS:
		if (ifp->if_flags & IFF_UP) {
			if (!(ifp->if_flags & IFF_RUNNING)) {
				struct PvSoftC *sc =
				    (struct PvSoftC *)ifp->if_softc;
				ifp->if_flags |= IFF_RUNNING;
				PV_UNUSED(sc);
			}
		} else {
			if (ifp->if_flags & IFF_RUNNING)
				ifp->if_flags &= ~IFF_RUNNING;
		}
		break;
	default:
		err = ieee80211_ioctl(ifp, cmd, data);
		break;
	}
	splx(s);
	return err;
}

/* ---------------- net80211 attach ---------------- */

static const uint8_t pv_channels_5ghz[] = {
	36, 40, 44, 48, 52, 56, 60, 64,
	100, 104, 108, 112, 116, 120, 124, 128, 132, 136, 140, 144,
	149, 153, 157, 161, 165,
};
static const uint8_t pv_channels_2ghz[] = {
	1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13,
};

static int
pv_attach_net(struct PvSoftC *sc, IOEthernetController *controller)
{
	struct ieee80211com *ic = &sc->sc_ic;
	struct ifnet *ifp = &ic->ic_if;
	uint8_t i, chan;

	ic->ic_softc = sc;
	strlcpy(ifp->if_xname, "pvw0", IFNAMSIZ);
	ifp->if_softc = sc;
	ifp->if_flags = IFF_BROADCAST | IFF_SIMPLEX | IFF_MULTICAST;
	ifp->if_ioctl = pv_ioctl;
	ifp->if_start = pv_start;
	ifp->if_watchdog = pv_watchdog;
	IEEE80211_ADDR_COPY(ic->ic_myaddr, sc->sc_mac);

	ic->ic_phytype = IEEE80211_T_OFDM;
	ic->ic_opmode = IEEE80211_M_STA;
	ic->ic_state = IEEE80211_S_INIT;
	/* Plain station: no HT/VHT/HE, no offloads, no monitor on a
	 * paravirtual radio that has none. QoS stays (WMM is expected). */
	ic->ic_caps =
	    IEEE80211_C_WEP | IEEE80211_C_RSN |
	    IEEE80211_C_SCANALL | IEEE80211_C_SCANALLBAND |
	    IEEE80211_C_SHSLOT | IEEE80211_C_SHPREAMBLE |
	    IEEE80211_C_QOS;

	ic->ic_sup_rates[IEEE80211_MODE_11A] = ieee80211_std_rateset_11a;
	ic->ic_sup_rates[IEEE80211_MODE_11G] = ieee80211_std_rateset_11g;

	for (i = 0; i < nitems(pv_channels_5ghz); i++) {
		chan = pv_channels_5ghz[i];
		ic->ic_channels[chan].ic_freq =
		    ieee80211_ieee2mhz(chan, IEEE80211_CHAN_5GHZ);
		ic->ic_channels[chan].ic_flags = IEEE80211_CHAN_A;
		if (chan >= 52 && chan <= 144)
			ic->ic_channels[chan].ic_flags |=
			    IEEE80211_CHAN_DFS | IEEE80211_CHAN_PASSIVE;
	}
	for (i = 0; i < nitems(pv_channels_2ghz); i++) {
		chan = pv_channels_2ghz[i];
		ic->ic_channels[chan].ic_freq =
		    ieee80211_ieee2mhz(chan, IEEE80211_CHAN_2GHZ);
		ic->ic_channels[chan].ic_flags =
		    IEEE80211_CHAN_CCK | IEEE80211_CHAN_OFDM |
		    IEEE80211_CHAN_DYN | IEEE80211_CHAN_2GHZ;
	}
	ieee80211_channel_init(ifp);
	ic->ic_ibss_chan = &ic->ic_channels[1];
	ic->ic_max_rssi = 100;

	if_attach(ifp);
	ieee80211_ifattach(ifp, controller);
	sc->sc_net_attached = true;
	ieee80211_media_init(ifp);

	ic->ic_bgscan_start = pv_bgscan;
	ic->ic_set_key = pv_set_key;
	ic->ic_delete_key = pv_delete_key;
	sc->sc_newstate = ic->ic_newstate;
	ic->ic_newstate = pv_newstate;

	PVLOG("%s: net80211 attached, mac %s\n", PV_DEVNAME(sc),
	    ether_sprintf(ic->ic_myaddr));
	return 0;
}

/* ---------------- HAL ---------------- */

/* Free the softc and what attach hung on it outside the DMA/BAR teardown. */
static void
pv_softc_free(struct PvSoftC *sc)
{
	if (sc->sc_tx_lock != NULL) {
		IOSimpleLockFree(sc->sc_tx_lock);
		sc->sc_tx_lock = NULL;
	}
	::free(sc);
}

bool
MtkPvRadio::match(IOPCIDevice *device)
{
	if (device == NULL)
		return false;
	uint16_t vendor = device->configRead16(kIOPCIConfigVendorID);
	uint16_t product = device->configRead16(kIOPCIConfigDeviceID);
	return vendor == 0x1234 && product == 0x574c;
}

bool
MtkPvRadio::attach(IOPCIDevice *device)
{
	/*
	 * `get80211Controller()` may have been called before us (the Airport
	 * front end wraps ic_event_handler pre-attach, and mwx allocates sc
	 * there), so "com is set" no longer means "attached": check the BAR
	 * map, which only attach fills in.
	 */
	if (com != NULL && com->sc_map != NULL)
		return true;
	IOMapper::checkForSystemMapper();
	if (com == NULL)
		com = (struct PvSoftC *)malloc(sizeof(*com), M_DEVBUF,
		    M_WAITOK | M_ZERO);
	if (com == NULL)
		return false;
	struct PvSoftC *sc = com;
	sc->sc_pci = device;

	/* Before sc_map: MtkPvMark treats a mapped BAR as "TX may run". */
	if (sc->sc_tx_lock == NULL)
		sc->sc_tx_lock = IOSimpleLockAlloc();
	if (sc->sc_tx_lock == NULL) {
		pv_softc_free(sc); com = NULL;
		return false;
	}

	sc->sc_map = device->mapDeviceMemoryWithRegister(
	    kIOPCIConfigBaseAddress0);
	if (sc->sc_map == NULL) {
		PVLOG("BAR0 map failed\n");
		pv_softc_free(sc); com = NULL;
		return false;
	}
	sc->sc_regs = (volatile uint8_t *)sc->sc_map->getVirtualAddress();

	uint32_t id = pv_r32(sc, PV_REG_ID);
	if (id != 'RWLP' || pv_r32(sc, PV_REG_VERSION) != 1) {
		PVLOG("id %c%c%c%c version %u unsupported\n", id, id >> 8,
		    id >> 16, id >> 24, pv_r32(sc, PV_REG_VERSION));
		sc->sc_map->release();
		pv_softc_free(sc); com = NULL;
		return false;
	}

	/* MAC: a locally-administered random, stable for the boot. The
	 * front end may override it through kIOMACAddress on the wrapper;
	 * the device learns the effective address via MAC_KICK and derives
	 * the AP's BSSID from it (locally-administered bit flipped). */
	IOEthernetAddress hwaddr;
	hwaddr.bytes[0] = 0x02;
	hwaddr.bytes[1] = arc4random() & 0xff;
	hwaddr.bytes[2] = arc4random() & 0xff;
	hwaddr.bytes[3] = arc4random() & 0xff;
	hwaddr.bytes[4] = arc4random() & 0xff;
	hwaddr.bytes[5] = arc4random() & 0xff;
	memcpy(sc->sc_mac, hwaddr.bytes, 6);
	pv_w32(sc, PV_REG_MAC_LO, sc->sc_mac[0] | (sc->sc_mac[1] << 8) |
	    (sc->sc_mac[2] << 16) | (sc->sc_mac[3] << 24));
	pv_w32(sc, PV_REG_MAC_HI, sc->sc_mac[4] | (sc->sc_mac[5] << 8));
	pv_w32(sc, PV_REG_MAC_KICK, 1);

	if (pv_dma_alloc(sc) != 0) {
		pv_dma_release(sc);
		sc->sc_map->release();
		pv_softc_free(sc); com = NULL;
		return false;
	}

	/* MSI: the compat shim finds the PCIMessaged vector and lets
	 * IOPCIFamily program it. */
	struct pci_attach_args pa;
	memset(&pa, 0, sizeof(pa));
	pa.pa_tag = device;
	pa.workloop = getMainWorkLoop();
	pci_intr_handle_t ih = NULL;
	if (pci_intr_map(&pa, &ih) != 0 || ih == NULL) {
		PVLOG("intr map failed\n");
		pv_dma_release(sc);
		sc->sc_map->release();
		pv_softc_free(sc); com = NULL;
		return false;
	}
	sc->sc_ih = pci_intr_establish(pa.pa_pc, ih, IPL_NET, pv_intr, sc,
	    "pvradio");
	if (sc->sc_ih == NULL) {
		PVLOG("intr establish failed\n");
		pv_dma_release(sc);
		sc->sc_map->release();
		pv_softc_free(sc); com = NULL;
		return false;
	}

	if (pv_attach_net(sc, getController()) != 0) {
		pci_intr_disestablish(pa.pa_pc, sc->sc_ih);
		sc->sc_ih = NULL;
		pv_dma_release(sc);
		sc->sc_map->release();
		pv_softc_free(sc); com = NULL;
		return false;
	}

	PVLOG("attached at BAR %p; radio %s\n", (void *)sc->sc_regs,
	    pv_r32(sc, PV_REG_RADIO) ? "up" : "down (helper not yet Hello?)");
	return true;
}

void
MtkPvRadio::detach(IOPCIDevice *device)
{
	if (com == NULL)
		return;
	struct PvSoftC *sc = com;
	struct ifnet *ifp = &sc->sc_ic.ic_if;

	pv_w32(sc, PV_REG_CONTROL, 0);
	pv_w32(sc, PV_REG_INT_ENABLE, 0);
	if (sc->sc_ih != NULL) {
		pci_intr_disestablish(0, sc->sc_ih);
		sc->sc_ih = NULL;
	}
	if (sc->sc_net_attached) {
		ieee80211_ifdetach(ifp);
		/* if_input-side teardown lives with ieee80211_ifdetach in
		 * this tree, as in mwx. */
		sc->sc_net_attached = false;
	}
	pv_dma_release(sc);
	if (sc->sc_map != NULL) {
		sc->sc_map->release();
		sc->sc_map = NULL;
	}
	pv_softc_free(sc);
	com = NULL;
	PV_UNUSED(device);
}

IOReturn
MtkPvRadio::enable(IONetworkInterface *interface)
{
	if (com == NULL)
		return kIOReturnNotAttached;
	struct PvSoftC *sc = com;
	struct ifnet *ifp = &sc->sc_ic.ic_if;

	if (ifp->if_flags & IFF_RUNNING)
		return kIOReturnSuccess;

	/*
	 * Announce the reset the way mwx_init does. WCL defers a join issued
	 * while a MAC reconfiguration is in flight and resumes it only on
	 * DRIVER_READY, and this HAL has no other source for that event: a
	 * join following setLLADDR (a private Wi-Fi address) would otherwise
	 * sit in the deferred queue until its 15 s timer expires. RESET_BEGIN
	 * lets the front end tell WiFiKit the adapter is resetting; WCL
	 * suppresses that notice while mac_reconfig is pending, so emitting
	 * the pair here is safe on both the reconfiguration and the plain
	 * power-on path.
	 */
	if (sc->sc_ic.ic_event_handler)
		sc->sc_ic.ic_event_handler(&sc->sc_ic,
		    IEEE80211_EVT_DRIVER_RESET_BEGIN, NULL);

	/*
	 * Rings first, then the door.
	 *
	 * Writing RX_COUNT and TX_COUNT resets the device's producer and
	 * consumer to 0, so the software indices restart with them. Echoing
	 * the old ones back was a poison pill: the device then reads its
	 * producer minus consumer as an unsigned sea, calls the RX ring full
	 * forever — no enqueue, no RX interrupt, nothing ever drains — and
	 * TX drains a lap of stale descriptors. Radio power cycles, joins
	 * that power-cycle, and resume all land here with live counters.
	 */
	for (uint32_t i = 0; i < PV_RING_COUNT; i++)
		sc->sc_rxdesc[i].len = PV_FRAME_MAX;	/* re-offer every slot */
	sc->sc_rx_cons = 0;
	pv_w64(sc, PV_REG_RX_BASE, sc->sc_rxdesc_pa);
	pv_w32(sc, PV_REG_RX_COUNT, PV_RING_COUNT);
	pv_w32(sc, PV_REG_RX_CONSUMER, sc->sc_rx_cons);
	/* The TX index restart races a bgscan breadcrumb like any fill. */
	IOSimpleLockLock(sc->sc_tx_lock);
	sc->sc_tx_prod = 0;
	pv_w64(sc, PV_REG_TX_BASE, sc->sc_txdesc_pa);
	pv_w32(sc, PV_REG_TX_COUNT, PV_RING_COUNT);
	pv_w32(sc, PV_REG_TX_PRODUCER, sc->sc_tx_prod);
	IOSimpleLockUnlock(sc->sc_tx_lock);
	pv_w32(sc, PV_REG_INT_ENABLE, PV_INT_RX | PV_INT_TX | PV_INT_RADIO);
	pv_w32(sc, PV_REG_CONTROL, PV_CTRL_ENABLE);
	ifp->if_flags |= IFF_RUNNING;
	pv_start(ifp);

	/*
	 * Airport answers every scan request with "error 22" while the core
	 * still sits in IEEE80211_S_INIT; mwx leaves INIT by kicking off
	 * ieee80211_begin_scan() at the end of init, so do the same. With no
	 * dwell timer armed the core's own channel walker stays parked in S
	 * SCAN — pv_bgscan is the scan for this device.
	 *
	 * But only from S_INIT. setHardwareAddress runs disable+enable to
	 * apply a private address mid-association, so this can fire with the
	 * core in AUTH/ASSOC/RUN; there begin_scan → next_scan →
	 * newstate(S_SCAN) lands on the "beacon miss" branch, which ran
	 * free_allnodes(ic, 1): it frees ic_bss, leaves ic->ic_bss dangling,
	 * and the very next line dereferences it — a use-after-free while TX
	 * is in flight on another CPU (find_txnode refs ic_bss per frame).
	 * A re-enable must not tear down a live association.
	 */
	MtkPvMark(&sc->sc_ic, 10);
	if (sc->sc_ic.ic_state == IEEE80211_S_INIT)
		ieee80211_begin_scan(ifp);

	if (sc->sc_ic.ic_event_handler)
		sc->sc_ic.ic_event_handler(&sc->sc_ic,
		    IEEE80211_EVT_DRIVER_READY, NULL);

	PVLOG("%s: enabled; radio %u channel %u\n", PV_DEVNAME(sc),
	    pv_r32(sc, PV_REG_RADIO), pv_r32(sc, PV_REG_CHANNEL));
	return kIOReturnSuccess;
}

IOReturn
MtkPvRadio::disable(IONetworkInterface *interface)
{
	if (com == NULL)
		return kIOReturnSuccess;
	struct PvSoftC *sc = com;
	struct ifnet *ifp = &sc->sc_ic.ic_if;

	if (!(ifp->if_flags & IFF_RUNNING))
		return kIOReturnSuccess;
	pv_w32(sc, PV_REG_CONTROL, 0);
	pv_w32(sc, PV_REG_INT_ENABLE, 0);
	ifp->if_flags &= ~IFF_RUNNING;
	ifq_clr_oactive(&ifp->if_snd);
	PVLOG("%s: disabled\n", PV_DEVNAME(sc));
	return kIOReturnSuccess;
}

struct ieee80211com *
MtkPvRadio::get80211Controller()
{
	/*
	 * The Airport front end writes ic_event_handler (and reads ic_caps)
	 * before it calls attach(), exactly like the itlwm fork this descends
	 * from; mwx allocates the softc lazily here for that reason. Returning
	 * NULL pre-attach instead writes through it: a boot-time kernel fault
	 * that takes the VM down before a single PV register is touched.
	 */
	if (com == NULL)
		com = (struct PvSoftC *)malloc(sizeof(*com), M_DEVBUF,
		    M_WAITOK | M_ZERO);
	return com == NULL ? NULL : &com->sc_ic;
}

MtkDriverInfo *
MtkPvRadio::getDriverInfo()
{
	return this;
}

MtkDriverController *
MtkPvRadio::getDriverController()
{
	return this;
}

void
MtkPvRadio::free()
{
	if (com != NULL) {
		pv_softc_free(com);
		com = NULL;
	}
	MtkHalService::free();
}

/* ---------------- MtkDriverInfo ---------------- */

const char *
MtkPvRadio::getFirmwareVersion()
{
	return "pv-1";
}

const char *
MtkPvRadio::getFirmwareName()
{
	return "reims-wlan-pci";
}

int16_t
MtkPvRadio::getBSSNoise()
{
	return -95;
}

bool
MtkPvRadio::is5GBandSupport()
{
	return true;
}

int
MtkPvRadio::getTxNSS()
{
	return 1;
}

UInt32
MtkPvRadio::supportedFeatures()
{
	return kIONetworkFeatureMultiPages;
}

const char *
MtkPvRadio::getFirmwareCountryCode()
{
	return "CA";	/* the host helper's regulatory truth; TODO: follow
			 * setCountryCode once WCL pushes one through. */
}

IOReturn
MtkPvRadio::setCountryCode(const char *cc)
{
	/* The helper owns regulatory; nothing to program. */
	PV_UNUSED(cc);
	return kIOReturnSuccess;
}

uint32_t
MtkPvRadio::getTxQueueSize()
{
	return PV_RING_COUNT;
}

uint32_t
MtkPvRadio::getRxRateKbps()
{
	return 0;	/* the register ABI carries no RX rate yet */
}

int
MtkPvRadio::getRxRateMcs()
{
	return -1;
}

void
MtkPvRadio::clearScanningFlags()
{
}

IOReturn
MtkPvRadio::setMulticastList(IOEthernetAddress *addr, int count)
{
	/* The device bridges by 802.11 addresses; multicast filtering is the
	 * synthetic AP's problem, and it is promiscuous on the BSS. */
	PV_UNUSED(addr); PV_UNUSED(count);
	return kIOReturnSuccess;
}

void
MtkPvRadio::suspend()
{
	if (com != NULL) {
		pv_w32(com, PV_REG_CONTROL, 0);
		pv_w32(com, PV_REG_INT_ENABLE, 0);
	}
}

void
MtkPvRadio::resume()
{
	if (com != NULL) {
		pv_w32(com, PV_REG_INT_ENABLE, PV_INT_RX | PV_INT_TX | PV_INT_RADIO);
		pv_w32(com, PV_REG_CONTROL, PV_CTRL_ENABLE);
	}
}
