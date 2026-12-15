//
//  MtkPvRadio.hpp
//  SimpleMtkWlan
//
//  Paravirtual Wi-Fi HAL: the card is QEMU's `reims-wlan-pci`, whose radio
//  is the host's own (see vendor/qemu/include/hw/net/reims-wlan-pci.h, the
//  ABI both sides share). No firmware, no crypto engines, no offloads: two
//  DMA rings of raw 802.11 frames and a handful of registers.
//
//  SPDX-License-Identifier: GPL-2.0-or-later
//

#ifndef MtkPvRadio_hpp
#define MtkPvRadio_hpp

#include <compat.h>
#include <HAL/MtkHalService.hpp>
#include <HAL/MtkDriverInfo.hpp>
#include <HAL/MtkDriverController.hpp>

#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IOLocks.h>

/*
 * The device's guest-side mirror. Offsets and semantics come from
 * reims-wlan-pci.h; the qtest's wire tests pin them from the other side.
 */
#define PV_REG_ID           0x000 /* 'RWLP' */
#define PV_REG_VERSION      0x004
#define PV_REG_RADIO        0x008 /* 0 down, 1 up (the helper said Hello) */
#define PV_REG_CHANNEL      0x00c /* the channel the radio actually sits on */
#define PV_REG_INT_STATUS   0x010
#define PV_REG_INT_ENABLE   0x014
#define PV_REG_CONTROL      0x018
#define PV_REG_STAT_RX      0x020
#define PV_REG_STAT_TX      0x024
#define PV_REG_STAT_DROP    0x028
#define PV_REG_MAC_LO       0x030
#define PV_REG_MAC_HI       0x034
#define PV_REG_MAC_KICK     0x038
#define PV_REG_CHANNEL_REQ  0x03c
#define PV_REG_RX_BASE      0x060
#define PV_REG_RX_COUNT     0x068
#define PV_REG_RX_PRODUCER  0x06c
#define PV_REG_RX_CONSUMER  0x070
#define PV_REG_TX_BASE      0x080
#define PV_REG_TX_COUNT     0x088
#define PV_REG_TX_CONSUMER  0x08c
#define PV_REG_TX_PRODUCER  0x090
#define PV_REG_TX_KICK      0x094

#define PV_INT_RX           0x1
#define PV_INT_TX           0x2
#define PV_INT_RADIO        0x4
#define PV_CTRL_ENABLE      0x1

#define PV_DESC_SIZE        16
#define PV_RING_COUNT       256 /* power of two; both rings */
#define PV_FRAME_MAX        2048

/* One descriptor, exactly as the device reads and writes it. */
struct PvDesc {
	uint32_t len;
	uint32_t flags;
	uint64_t addr;
};

/*
 * Driver state. The 802.11 instance embeds its ifnet, as everywhere else in
 * this tree; the rings are one cached DMA block each of descriptors plus one
 * inhibit-cache block of frame buffers, so RX data never aliases the CPU's
 * idea of the descriptor bytes.
 */
struct PvSoftC {
	struct ieee80211com sc_ic;

	IOPCIDevice *sc_pci;
	IOMemoryMap *sc_map;
	volatile uint8_t *sc_regs;

	IOBufferMemoryDescriptor *sc_rxdesc_mem;
	IOBufferMemoryDescriptor *sc_rxdata_mem;
	IOBufferMemoryDescriptor *sc_txdesc_mem;
	IOBufferMemoryDescriptor *sc_txdata_mem;
	volatile struct PvDesc *sc_rxdesc;
	volatile struct PvDesc *sc_txdesc;
	uint8_t *sc_rxdata;
	uint8_t *sc_txdata;
	bus_addr_t sc_rxdesc_pa, sc_rxdata_pa, sc_txdesc_pa, sc_txdata_pa;

	/* Ring indices, free-running, mirroring the device's u32s. */
	uint32_t sc_rx_cons;
	uint32_t sc_tx_prod;

	/*
	 * Serializes TX slot fill, the sc_tx_prod bump and the PRODUCER/KICK
	 * writes. pv_start runs on the main work loop (pv_intr, if_start)
	 * while pv_bgscan's probes and MtkPvMark breadcrumbs run on the WCL
	 * work queue, and splnet()/splx() are no-ops in this port. Spin lock:
	 * the section never blocks.
	 */
	IOSimpleLock *sc_tx_lock;

	void *sc_ih;		/* pci_intr_establish handle (compat) */

	uint8_t sc_mac[6];
	uint8_t sc_channel;	/* last CHANNEL_REQ we asked for */
	bool sc_in_rx;		/* newstate runs re-entrant from pv_intr */

	bool sc_net_attached;
	bool sc_running;

	/* Wrapped state machine, the mwx way. */
	int (*sc_newstate)(struct ieee80211com *, enum ieee80211_state, int);

	uint32_t sc_rx_pkts, sc_tx_pkts, sc_rx_drop;
};

class MtkPvRadio : public MtkHalService, MtkDriverInfo, MtkDriverController {
    OSDeclareDefaultStructors(MtkPvRadio)

public:
    bool attach(IOPCIDevice *device) override;
    void detach(IOPCIDevice *device) override;
    IOReturn enable(IONetworkInterface *interface) override;
    IOReturn disable(IONetworkInterface *interface) override;
    struct ieee80211com *get80211Controller() override;
    MtkDriverInfo *getDriverInfo() override;
    MtkDriverController *getDriverController() override;
    void free() override;

    const char *getFirmwareVersion() override;
    int16_t getBSSNoise() override;
    bool is5GBandSupport() override;
    int getTxNSS() override;
    const char *getFirmwareName() override;
    UInt32 supportedFeatures() override;
    const char *getFirmwareCountryCode() override;
    uint32_t getTxQueueSize() override;
    uint32_t getRxRateKbps() override;
    int getRxRateMcs() override;
    IOReturn setCountryCode(const char *cc) override;

    void clearScanningFlags() override;
    IOReturn setMulticastList(IOEthernetAddress *addr, int count) override;
    void suspend() override;
    void resume() override;

    /*
     * AWDL (the plan's Phase 2, to be wired): setAwdlMacAddress would become
     * a control message, tuneAwdlPeer a no-op, getAwdlChannel the register
     * read. Left to the base class — unsupported — until the frames that
     * need them cross the ring.
     */

    static bool match(IOPCIDevice *device);

private:
    struct PvSoftC *com;
};

#endif /* MtkPvRadio_hpp */
