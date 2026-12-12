// SPDX-License-Identifier: GPL-3.0-only
//
// MtkBtGraft: AirportMtkWlan's Bluetooth patcher (AirportMtkBtPatcher) ported
// from Lilu to Graft, the patch engine reims-vgpu's guests already load, as a
// Graft "owned client" for x86-64 macOS 12 (Monterey) and later.
//
// Derived from AirportMtkWlan's bluetooth/AirportMtkBtPatcher
// (https://github.com/Arxusion/AirportMtkWlan, GPL-3.0), itself derived from
// zxystd's IntelBluetoothFirmware patcher. The byte patterns and the USB ID
// remap below are theirs; what changed is the engine underneath:
//
//   Lilu                                     here
//   ---------------------------------------  ------------------------------------
//   onPatcherLoad + routeMultipleLong of     graft_route_kernel of
//   _cs_validate_page                        _cs_validate_page (kernel symbol)
//   KernelPatcher::findAndReplace(WithMask)  replaceAll() below
//   onKextLoad(IOUSBHostFamily) -> publish   publish notifier installed at start
//   notifier for IOUSBHostInterface
//   checkKernelArgument / getKernelVersion   PE_parse_boot_argn / version_major
//   route of IOUSBHostDevice::deviceRequest  NOT PORTED (see README.md): Graft
//   (HCI 0x2005 / 0x2035 injection)          routes only the kernel's own
//                                            functions on x86-64
//   route of IOBluetoothHostController::     NOT PORTED: macOS 11 and earlier
//   FindQueuedRequest (Big Sur and earlier)
//
// AirportMtkBtFw (the firmware loader) needs no Lilu and is used unchanged.
#include <IOKit/IOLib.h>
#include <IOKit/IOService.h>
#include <libkern/OSAtomic.h>
#include <libkern/version.h>
#include <mach/vm_param.h>
#include <pexpert/pexpert.h>
#include <string.h>
#include <sys/param.h>
#include <sys/vnode.h>

#include <graft/Graft.h>

#include "MtkBtIds.hpp"

// An injected kext marked OSBundleRequired Root is started only when one of its
// personalities matches, so this class matches IOResources (Info.plist) and
// does nothing itself: the kmod start glue (graft-sdk/Start.cpp) runs
// graft_client_initialize() when the kext loads.
class MtkBtGraft final : public IOService {
    OSDeclareDefaultStructors(MtkBtGraft)
};
OSDefineMetaClassAndStructors(MtkBtGraft, IOService);

namespace {

// This kext's CFBundleIdentifier, which the Makefile also passes as
// GRAFT_CLIENT_ID. Graft serves calls that name a kext placed at boot.
constexpr const char *Client = "local.MtkBtGraft";

// Darwin major versions.
constexpr int Monterey = 21;
constexpr int Ventura = 22;
constexpr int Sequoia = 24;
constexpr int Tahoe = 25;

bool gSkipMt7921Srs = false;
IONotifier *gUsbIfNotifier = nullptr;

bool bootArg(const char *name) {
    int value = 0;
    return PE_parse_boot_argn(name, &value, sizeof(value));
}

// ---------------------------------------------------------------------------
// USB ID remap: present non-BAM MT7921/MT7922 adapters as Apple's native
// SRS_7922 (13d3:3568) so bluetoothd drives them as a native chip.
// ---------------------------------------------------------------------------

void setBamIds(IOService *service) {
    if (!service)
        return;
    service->setProperty("idVendor", static_cast<unsigned long long>(MtkBtIds::kBamMt7922Vid), 32);
    service->setProperty("idProduct", static_cast<unsigned long long>(MtkBtIds::kBamMt7922Pid), 32);
}

bool onUsbInterfacePublished(void *, void *, IOService *interface, IONotifier *) {
    if (!interface)
        return true;
    IOService *device = interface->getProvider();
    if (!device)
        return true;
    auto *vidObj = OSDynamicCast(OSNumber, device->getProperty("idVendor"));
    auto *pidObj = OSDynamicCast(OSNumber, device->getProperty("idProduct"));
    if (!vidObj || !pidObj)
        return true;
    uint32_t vid = vidObj->unsigned32BitValue();
    uint32_t pid = pidObj->unsigned32BitValue();
    if (!MtkBtIds::shouldRemapBamUsbId(vid, pid, !gSkipMt7921Srs))
        return true;
    setBamIds(device);
    setBamIds(interface);
    graft_client_log(Client, "remapped USB %04x:%04x to %04x:%04x on %s", vid, pid,
                     MtkBtIds::kBamMt7922Vid, MtkBtIds::kBamMt7922Pid, device->getName());
    return true;
}

// ---------------------------------------------------------------------------
// Page patches for /usr/sbin/BlueTool and /usr/sbin/bluetoothd, applied to a
// page's bytes right after the kernel validates its code signature, so the
// files on disk stay untouched.
// ---------------------------------------------------------------------------

// Replaces every occurrence of `find` in data[0, size), Lilu's
// findAndReplaceWithMask semantics: a byte matches when
// (data & findMask) == (find & findMask), and a replacement writes
// (data & ~replMask) | (repl & replMask). A null mask is all 0xff.
size_t replaceAll(uint8_t *data, size_t size, const uint8_t *find, const uint8_t *findMask,
                  const uint8_t *repl, const uint8_t *replMask, size_t len) {
    size_t count = 0;
    if (len == 0 || size < len)
        return 0;
    for (size_t i = 0; i + len <= size;) {
        bool match = true;
        for (size_t j = 0; j < len; ++j) {
            uint8_t m = findMask ? findMask[j] : 0xff;
            if ((data[i + j] & m) != (find[j] & m)) {
                match = false;
                break;
            }
        }
        if (!match) {
            ++i;
            continue;
        }
        for (size_t j = 0; j < len; ++j) {
            uint8_t m = replMask ? replMask[j] : 0xff;
            data[i + j] = static_cast<uint8_t>((data[i + j] & ~m) | (repl[j] & m));
        }
        ++count;
        i += len;
    }
    return count;
}

// Each patch logs to Graft's log the first time it applies in a boot.
enum Patch : uint32_t {
    SkipBluetoolFirmwareUpdate,
    DisableExtScans,
    DisableScanEnhancements,
    DisableEnhancedConnections,
    DisableEnhancedConnectionsV2,
    MtkLoadRomPatchFallback,
    VendorCheck,
    ChipsetCheck,
    ChipsetCheckVentura,
    ChipsetCheckSequoia,
    PatchCount,
};
const char *const PatchNames[PatchCount] = {
    "BlueTool SkipBluetoothAutomaticFirmwareUpdate",
    "bluetoothd DisableExtScans",
    "bluetoothd DisableScanEnhancements",
    "bluetoothd DisableEnhancedConnections",
    "bluetoothd DisableEnhancedConnectionsV2",
    "bluetoothd MtkLoadRomPatch fallback",
    "bluetoothd third-party vendor check",
    "bluetoothd chipset check",
    "bluetoothd chipset check (Ventura)",
    "bluetoothd chipset check (Sequoia+)",
};
volatile UInt32 gPatchLogged[PatchCount];

void applied(Patch patch, size_t count) {
    if (count && OSCompareAndSwap(0, 1, &gPatchLogged[patch]))
        graft_client_log(Client, "patched %s", PatchNames[patch]);
}

void patchBlueTool(uint8_t *page) {
    // Skip the Broadcom USB DFU serial-flash update: point the existence check
    // for /etc/bluetool/SkipBluetoothAutomaticFirmwareUpdate at a file that
    // always exists. Both buffers are 51 bytes, the second NUL-padded.
    static const char find[51] = "/etc/bluetool/SkipBluetoothAutomaticFirmwareUpdate";
    static const char repl[51] = "/System/Library/CoreServices/boot.efi";
    applied(SkipBluetoolFirmwareUpdate,
            replaceAll(page, PAGE_SIZE, reinterpret_cast<const uint8_t *>(find), nullptr,
                       reinterpret_cast<const uint8_t *>(repl), nullptr, sizeof(find)));
}

// `mov (%rax),%rcx; mov %rax,%rdi; callq *disp32(%rcx); mov %eax,%r14d; mov %al,...`
// with the call replaced by `xor %eax,%eax; nop x4`: the controller feature
// query at that vtable offset answers 0.
void zeroVirtualCall(uint8_t *page, uint8_t disp, Patch patch) {
    const uint8_t find[] = {0x48, 0x8b, 0x08, 0x48, 0x89, 0xc7, 0xff, 0x91, disp,
                            0x09, 0x00, 0x00, 0x41, 0x89, 0xc6, 0x88, 0x05};
    static const uint8_t repl[] = {0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x31, 0xc0, 0x90,
                                   0x90, 0x90, 0x90, 0x00, 0x00, 0x00, 0x00, 0x00};
    static const uint8_t replMask[] = {0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0xff, 0xff, 0xff,
                                       0xff, 0xff, 0xff, 0x00, 0x00, 0x00, 0x00, 0x00};
    applied(patch, replaceAll(page, PAGE_SIZE, find, nullptr, repl, replMask, sizeof(find)));
}

void patchBluetoothd(uint8_t *page) {
    // 1. Extended scanning: the stock firmware returns no scan reports with it.
    zeroVirtualCall(page, 0xa8, DisableExtScans);
    // 2. Apple's scan-enhancement vendor command, which the firmware rejects.
    zeroVirtualCall(page, 0xd8, DisableScanEnhancements);
    // 2b. LE Extended Create Connection (0x2043) and its V2 (0x2085): with
    // legacy scanning forced, the controller refuses them, and bluetoothd
    // crash-loops on consecutive "command disallowed" events.
    zeroVirtualCall(page, 0xb0, DisableEnhancedConnections);
    zeroVirtualCall(page, 0xb8, DisableEnhancedConnectionsV2);

    // 3. MtkLoadRomPatch returns 0 instead of 0x72 when its firmware file is
    // absent from /etc/bluetool: AirportMtkBtFw has already loaded it.
    static const uint8_t romFind[] = {0x31, 0xc0, 0xe8, 0x00, 0x00, 0x00, 0x00, 0xbb,
                                      0x72, 0x00, 0x00, 0x00, 0x48, 0x8b, 0x05};
    static const uint8_t romFindMask[] = {0xff, 0xff, 0xff, 0x00, 0x00, 0x00, 0x00, 0xff,
                                          0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff};
    static const uint8_t romRepl[] = {0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x31,
                                      0xdb, 0x90, 0x90, 0x90, 0x00, 0x00, 0x00};
    static const uint8_t romReplMask[] = {0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0xff,
                                          0xff, 0xff, 0xff, 0xff, 0x00, 0x00, 0x00};
    applied(MtkLoadRomPatchFallback, replaceAll(page, PAGE_SIZE, romFind, romFindMask, romRepl,
                                                romReplMask, sizeof(romFind)));

    // 4. Before Tahoe, or with -mtkbtno7921srs (no SRS_7922 remap), the
    // third-party USB controller bypass adapted from BlueToolFixup.
    if (version_major < Tahoe || gSkipMt7921Srs) {
        static const uint8_t vendorFind[] = {0x81, 0xfa, 0x5c, 0x0a, 0x00, 0x00, 0x74};
        static const uint8_t vendorRepl[] = {0x81, 0xfa, 0x5c, 0x0a, 0x00, 0x00, 0xeb};
        applied(VendorCheck, replaceAll(page, PAGE_SIZE, vendorFind, nullptr, vendorRepl,
                                        nullptr, sizeof(vendorFind)));
        if (version_major < Tahoe) {
            static const uint8_t chipFind[] = {0x81, 0xf9, 0xcf, 0x07, 0x00, 0x00, 0x72};
            static const uint8_t chipRepl[] = {0x81, 0xf9, 0xcf, 0x07, 0x00, 0x00, 0xeb};
            static const uint8_t chip13Find[] = {0x81, 0xf9, 0x9e, 0x0f, 0x00, 0x00, 0x77, 0x1a};
            static const uint8_t chip15Find[] = {0x81, 0xf9, 0x6f, 0x17, 0x00, 0x00, 0x77, 0x30};
            static const uint8_t nops[] = {0x90, 0x90, 0x90, 0x90, 0x90, 0x90, 0x90, 0x90};
            applied(ChipsetCheck, replaceAll(page, PAGE_SIZE, chipFind, nullptr, chipRepl,
                                             nullptr, sizeof(chipFind)));
            if (version_major >= Sequoia)
                applied(ChipsetCheckSequoia, replaceAll(page, PAGE_SIZE, chip15Find, nullptr,
                                                        nops, nullptr, sizeof(chip15Find)));
            else if (version_major >= Ventura)
                applied(ChipsetCheckVentura, replaceAll(page, PAGE_SIZE, chip13Find, nullptr,
                                                        nops, nullptr, sizeof(chip13Find)));
        }
    }
}

// XNU's cs_validate_page (bsd/kern/ubc_subr.c). memory_object_t and
// memory_object_offset_t are passed through untouched, so they are declared by
// their ABI here.
using CsValidatePage = void(vnode_t vp, void *pager, uint64_t pageOffset, const void *data,
                            int *validatedP, int *taintedP, int *nxP);

// Graft writes the original here; it is converted to the prototype at the call
// (graft/Graft.h). It and the code below stay resident for the whole boot.
void *gOriginalCsValidatePage;

void replacementCsValidatePage(vnode_t vp, void *pager, uint64_t pageOffset, const void *data,
                               int *validatedP, int *taintedP, int *nxP) {
    reinterpret_cast<CsValidatePage *>(gOriginalCsValidatePage)(vp, pager, pageOffset, data,
                                                               validatedP, taintedP, nxP);
    if (!vp || !data)
        return;

    char path[PATH_MAX];
    int pathLen = sizeof(path);
    if (vn_getpath(vp, path, &pathLen) != 0)
        return;
    if (strncmp(path, "/usr/sbin/", 10) != 0)
        return;

    auto *page = static_cast<uint8_t *>(const_cast<void *>(data));
    if (strcmp(path + 10, "BlueTool") == 0)
        patchBlueTool(page);
    else if (strcmp(path + 10, "bluetoothd") == 0)
        patchBluetoothd(page);
}

graft_route_request gRoutes[] = {
    {"_cs_validate_page", reinterpret_cast<void *>(replacementCsValidatePage),
     &gOriginalCsValidatePage},
};

} // namespace

// Called once from the kext's start routine. On x86-64, Graft installs routes
// only before BSD starts, which a kext OpenCore injects into the Boot
// collection is.
void graft_client_initialize() {
    if (bootArg("-mtkbtgraftoff")) {
        graft_client_state(Client, "off", "-mtkbtgraftoff");
        return;
    }
    if (version_major < Monterey) {
        graft_client_state(Client, "refused", "needs macOS 12 or later");
        return;
    }
    if (!graft_client_ready(Client)) {
        graft_client_state(Client, "refused", "Graft not active");
        return;
    }
    gSkipMt7921Srs = bootArg("-mtkbtno7921srs");

    // The ID remap needs no route; install it even if the route is refused.
    if (OSDictionary *matching = IOService::serviceMatching("IOUSBHostInterface")) {
        gUsbIfNotifier = IOService::addMatchingNotification(
            gIOPublishNotification, matching, onUsbInterfacePublished, nullptr, nullptr, 0);
        matching->release();
    }
    graft_client_log(Client, "IOUSBHostInterface notifier %s, MT7921 SRS remap %s",
                     gUsbIfNotifier ? "installed" : "FAILED", gSkipMt7921Srs ? "off" : "on");

    // On success Graft publishes "routed: 1"; on refusal it names the reason.
    graft_route_kernel(Client, gRoutes, sizeof(gRoutes) / sizeof(gRoutes[0]));
}
