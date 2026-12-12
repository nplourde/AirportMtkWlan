# MT7921 Bluetooth that moves cleanly between the Linux host and the Tahoe VM

## Context

Bluetooth now works in the Tahoe VM (stock AirportMtkBtFw + MtkBtGraft, SRS_7922, address assigned), with two catches:

- **The host has no Bluetooth.** `btusb` is blacklisted in `/etc/modprobe.d/blacklist-btusb-passthrough.conf`, a precaution from before the root cause was known.
- **Hot-plugging hangs the chip.** If the adapter reaches a running guest, bluetoothd has already decided at startup that there is no dongle. It then runs in "internal controller" mode, polling every second, and each poll steps the chip's SCO interface through alt settings 0–6. Over QEMU passthrough the chip hangs after about 6 polls, and only a PSU power cut recovers it. So the adapter can't move between host and guest without restarting the VM.

Goal: Linux uses the adapter whenever Tahoe is off, Tahoe takes it at start, and attaching or detaching it on a running Tahoe is safe.

## Phase 1 — Give the host its Bluetooth back (no code)

The cold-chip test (14:45) showed that Linux initializing the chip first was not what broke the guest; the dongle check at bluetoothd startup was. Restoring `btusb` should therefore be safe. It also removes the untested cold-chip race at VM boot, because Linux will have loaded firmware at host boot.

1. The user deletes `/etc/modprobe.d/blacklist-btusb-passthrough.conf` (sudo) and reboots the host. A plain reboot is enough, since the chip is healthy now.
2. Check that `hci0` is up on the host (`journalctl -k | grep "Bluetooth: hci0"`, `bluetoothctl show`).
3. Start Tahoe with the adapter still attached in its config. QEMU detaches `btusb` at start, as it did before the blacklist existed.
4. In the guest: `system_profiler SPBluetoothDataType` shows an address and SRS_7922, and bluetoothd logs "Found external Bluetooth dongle" with no restarts.
5. Stop Tahoe: `btusb` should rebind on the host and `hci0` return.

If step 4 fails, put the blacklist back and continue with Phase 2 anyway.

## Phase 2 — Make hot-plugging safe (MtkBtGraft change)

**Approach:** when the adapter appears in a running guest, restart bluetoothd as soon as `AirportMtkBtFw` finishes loading firmware. On its next start, bluetoothd's dongle check accepts `13d3:3568` from its BAM table (its `Found_USB_Dongle` function), which is the path that works. The restart has to land before the second or third poll, so polling for "firmware loaded" every 100 ms leaves plenty of margin.

Only file changed: `~/Source/MtkBtGraft/src/MtkBtGraft.cpp`, plus the README. Mirror the change into the fork at `bluetooth/MtkBtGraft/`.

- **Hook point:** the existing `onUsbInterfacePublished()` (`src/MtkBtGraft.cpp:82`). Remapping happens there once per arrival of the device, because later interfaces already read the BAM IDs. In that same branch:
  - Record the arrival time (`microuptime`).
  - Retain the `IOUSBHostDevice`.
  - Arm a `thread_call` that polls every 100 ms, for up to 60 s.
- **Poll:** read the `FirmwareLoaded` OSBoolean that `AirportMtkBtFw::publishReg()` sets on the device (upstream `bluetooth/AirportMtkBtFw/AirportMtkBtFw.cpp`).
  - If it's `true`, kick bluetoothd and stop.
  - If the device has been terminated, or 60 s have passed, stop.
- **Kick:**
  - Find bluetoothd by scanning pids with `proc_name()`.
  - Get its start time with `proc_find()`, `proc_starttime()` and `proc_rele()`.
  - Only if it **started before the adapter arrived**, send `proc_signal(pid, SIGKILL)`. launchd relaunches it.
  - This KPI set is in `Kernel.framework/Headers/sys/proc.h` in the guest's SDK (lines 107–158).
  - A bluetoothd that started after the arrival saw the dongle, so a normal boot sees no extra restart.
- **Log** each step through the existing `graft_client_log`, for example "firmware loaded, restarted bluetoothd (pid N)" or "bluetoothd newer than device, left alone".
- **Opt-out:** boot-arg `-mtkbtgraftnokick`, read with the existing `bootArg()` helper and read once in `graft_client_initialize()` (`src/MtkBtGraft.cpp:288`).
- **Cleanup:** cancel and free the `thread_call` and release the device when done. Keep one watcher at a time with an `OSCompareAndSwap` guard.

README: replace "attach at boot, never hot-plug" with a description of the restart, and keep the PSU-cut warning for the case where the kick is disabled.

## Phase 3 — Publish

- Commit to `~/Source/AirportMtkWlan-upstream`, `bluetooth/MtkBtGraft/`, on `main`, and push to `fork` (nplourde/AirportMtkWlan).
- Update the memory note `mt7921-bt-wedge-needs-psu-cut.md` with the new rules.

## Verification

Each hardware step can cost a PSU power cut if it goes wrong, so every attach uses the auto-detach watchdog from this session: a guest `log stream` for EP0 timeouts or stalls on `Bluetooth USB Host Controller`, and `reims-ctl usb Tahoe --remove 0e8d:0608` after 2 errors. The user runs a usbmon capture (`/sys/kernel/debug/usb/usbmon/1u`) in a second terminal during the hot-plug tests.

1. **Phase 1:** steps 2–5 above.
2. **Build:** `make` on Tahoe, `plutil -lint`; `nm -u` shows `_proc_name`, `_proc_find`, `_proc_starttime`, `_proc_rele`, `_proc_signal`.
3. **Normal boot with the adapter attached:** the Graft log says bluetoothd was left alone, bluetoothd has 0 restarts, and an address is assigned.
4. **Hot-plug** (Tahoe running, adapter detached, then `--add` live):
   - The Graft log shows the restart.
   - bluetoothd logs "Found external Bluetooth dongle" after the restart.
   - usbmon shows at most 1–2 `SET_INTERFACE` bursts (`s 01 0b`) and no EP0 timeouts.
   - `system_profiler` shows an address.
5. **Handoff loop, 3 times:** detach live, and the host gets `hci0` back via `btusb`. Re-attach live, and Tahoe gets Bluetooth back. No `error -110/-71` from `usb 1-9` in the host kernel log.
6. **Pairing:** pair one device (keyboard, mouse or headphones) in Tahoe.
