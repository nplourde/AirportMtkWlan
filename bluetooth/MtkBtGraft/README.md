# MtkBtGraft

AirportMtkWlan's Bluetooth patcher, `AirportMtkBtPatcher.kext`, ported from
Lilu to Graft (the patch engine
reims-vgpu's macOS guests already load), so a MediaTek MT7921/MT7922 Bluetooth
adapter works in such a guest without adding Lilu.

It replaces only the patcher. The firmware loader, `AirportMtkBtFw.kext`, needs
no Lilu and is used as AirportMtkWlan ships it.

Status: working on macOS 26.7.1 (25G241) in a reims-vgpu QEMU guest with an
MT7921K (`0e8d:0608`) passed through over USB: controller on, chipset
SRS_7922, address assigned. Pairing not yet tested.

### In a VM: attach the adapter at boot, never hot-plug

bluetoothd decides once, at start, whether a BAM dongle exists. If the adapter
is absent or `AirportMtkBtFw` is still loading firmware then, it falls back to
"internal controller" mode, polls for one every second, and each poll steps
the adapter's SCO interface through alt settings 0-6. Over QEMU USB
passthrough the MT7921 stops answering after a few seconds of that and stays
wedged until the host's PSU power is cut. So keep it attached in the VM config
(`reims-ctl usb <vm> --add 0e8d:0608`) and start the VM with it.

A cold chip (first VM boot after a host power-off) takes about 20 s to load
firmware, which may race bluetoothd; this has not been tested yet. The
working boot above had the chip warm from an earlier guest boot.

Keep the host's own driver off the adapter: blacklist `btusb` in
`/etc/modprobe.d/`, or Linux loads its firmware first.

## What it does

As a Graft owned client (x86-64, macOS 12 and later):

- **USB ID remap.** When a non-BAM MT7921/MT7922 USB interface is published
  (`0e8d:0608` among them, `src/MtkBtIds.hpp`), sets the device's
  `idVendor`/`idProduct` in the IORegistry to Apple's native SRS_7922,
  `13d3:3568`, so bluetoothd drives it as a native chip. Plain IOKit, no route.
- **Patches to `/usr/sbin/BlueTool` and `/usr/sbin/bluetoothd`**, made to each
  page in memory right after its code signature is validated, by routing the
  kernel's `_cs_validate_page` through Graft. Files on disk stay untouched.
  The patterns are upstream's: skip the Broadcom firmware update, turn off
  extended scanning, scan enhancements and enhanced (extended) LE connections,
  let `MtkLoadRomPatch` succeed without a firmware file, and, before Tahoe or
  with `-mtkbtno7921srs`, the third-party vendor and chipset checks.

## What it does not do

- **No `IOUSBHostDevice::deviceRequest` hook.** Upstream routes that function
  to inject HCI commands: a fixed LE random address (0x2005) before the first
  scan-parameters command, and a replay of each advertising set's random
  address (0x2035) before enabling it. Graft on x86-64 routes only functions in
  the kernel's own symbol table, and this one lives in IOUSBHostFamily. Expect
  pairing, classic profiles and LE connections to work, and LE scanning,
  advertising, Continuity and AirDrop to be degraded or broken. Bringing it
  back needs either kext-function routing in Graft or a per-object vtable
  swap of the adapter's `IOUSBHostDevice`.
- **Nothing before macOS 12.** Upstream's Big Sur path (a route into
  IOBluetoothFamily) is not ported; the kext refuses there.
- **No arm64e build.** On arm64e Graft routes only MAC policy operations, so
  `_cs_validate_page` cannot be routed there.

## Build

On a Mac with Xcode or its Command Line Tools:

```sh
make            # build/MtkBtGraft.kext
```

`graft-sdk/` is Graft 0.4.0's owned-client header and start glue
(`graft-sdk/SOURCE`).

## Install (reims-ctl x86-64 VM)

In the OpenCore image's EFI partition (the one with `EFI/OC/config.plist`, not
macOS's own):

1. Copy `build/MtkBtGraft.kext` and AirportMtkWlan's `AirportMtkBtFw.kext` to
   `EFI/OC/Kexts/`.
2. In `config.plist`, `Kernel > Add`: an entry for `MtkBtGraft.kext`
   (`ExecutablePath` `Contents/MacOS/MtkBtGraft`, `PlistPath`
   `Contents/Info.plist`, `Enabled` true) **after `Graft.kext`**, and one for
   `AirportMtkBtFw.kext`. Remove or disable `AirportMtkBtPatcher.kext`, and
   keep `BlueToolFixup.kext` out. No Lilu.
3. Keep the boot-args AirportMtkWlan asks for on Tahoe:
   `bt_pcie_srs=1 bt-transport-override=0`.
4. Pass the adapter to the VM on the host: `reims-ctl usb VM --add 0e8d:0608`.

reims-ctl rebuilds the OpenCore image when a VM's graphics setting changes,
and keeps only the Mac's identity: redo these steps after that.

## Check

```sh
ioreg -l -d 1 | grep GraftClient.local.MtkBtGraft      # "routed: 1" is good
ioreg -l -d 1 | sed -n '/"GraftLog" = /,/^"$/p'          # remap and patch lines
ioreg -l -w0 | grep -E '"id(Vendor|Product)"' | grep -E '4307|13672'   # 13d3:3568
```

`GraftLog` gets one `patched ...` line per patch the first time it applies in a
boot, and a `remapped USB 0e8d:0608 ...` line when the adapter appears.

If the state reads `refused`, it names why. Graft refuses a function that starts
with `ENDBR64` or whose first bytes it cannot relocate; if `_cs_validate_page`
is refused that way on your macOS, this approach does not work there.

## Boot-args

| boot-arg | effect |
|---|---|
| `-mtkbtgraftoff` | the kext does nothing |
| `-mtkbtno7921srs` | no SRS_7922 remap for MT7921; drive it through the third-party (BCM-style) path instead |

## License

GPL-3.0, as the rest of AirportMtkWlan (the repository's `LICENSE`). Derived from AirportMtkWlan's
`bluetooth/AirportMtkBtPatcher` (Arxusion, laobamac) and zxystd's
IntelBluetoothFirmware patcher. `src/MtkBtIds.hpp` is a copy of `../AirportMtkBtPatcher/MtkBtIds.hpp`, unchanged.
`graft-sdk/` is Graft's, GPL-2.0-or-later OR LGPL-3.0-or-later.
