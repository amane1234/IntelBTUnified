# IntelBTUnified

**A single kext for Intel Bluetooth on Hackintosh.** It replaces `IntelBluetoothFirmware` + `IntelBTPatcher` + `BlueToolFixup`
(a Lilu plugin plus the firmware-loading driver in the same bundle). macOS 12 (Monterey) or later only, Intel/x86_64, OpenCore.

**English** · [Español](README.es.md)

## Status

| | |
|---|---|
| Tested | **Intel AX210** (USB `8087:0032`), macOS 26.7 (Tahoe), Core i7‑6700T, OpenCore, Lilu 1.7.3. Loads the firmware, connects and plays A2DP audio (classic Bluetooth headphones). |
| Untested | The other chips in `devices.txt`, macOS 12 – 25, and BLE devices (the random-address patch only matters for BLE). |
| Unconfirmed | The kernel log lines from the patches (`ibtp`, `btlfx`): the `dmesg` buffer had already lost them when it was checked. |

Use at your own risk: this is unsigned kernel code. Keep the original kexts around so you can roll back.

## Supported chips

The list comes from [`devices.txt`](devices.txt), the single source of truth (it generates the driver table and the `Info.plist` personalities).
Product IDs with vendor `0x8087`: `0025` `0026` `0029` `0032` `0033` `0035` `0036` `0038` `07dc` `0a2a` `0a2b` `0aa7` `0aaa`.
An ID that is not in the table is rejected instead of being silently treated as Gen2. To add a chip: one line in `devices.txt`
(plus its firmware in `fw/` if needed) and rebuild. In practice only the Gen3 path (AX210) has been exercised.

## Installation (OpenCore)

1. Download the zip from [Releases](../../releases) (or build it, see below): `…-AX210.zip` contains only the AX210/AX211 firmware
   (≈0.6 MB); `…-full.zip` contains every firmware (≈11 MB).
2. Copy `IntelBTUnified.kext` to `EFI/OC/Kexts/`.
3. In `config.plist` → `Kernel → Add`: **remove `IntelBluetoothFirmware`, `IntelBTPatcher` and `BlueToolFixup`** and add this one **after Lilu**.
   Loading them together would apply the patches twice.
4. Reboot and check:
   - `ioreg -rc IntelBluetoothFirmware | grep fw_name` → `ibt-0041-0041.sfi` on an AX210 (`(already running)` if the chip kept its
     firmware across a reboot without a power cycle; that is normal).
   - `system_profiler SPBluetoothDataType` → `State: On`.
   - `ioreg -c IntelBTUnified -r` → the Lilu plugin is active (`VersionInfo`).

### Boot-args

| Argument | Effect |
|---|---|
| `-ibtoff` | Disables the plugin (patches). `-ibtcompatoff` and `-btlfxoff` also work. |
| `-ibtupatchoff` | Disables only the IntelBTPatcher part (the HCI hook that sends the random BLE address). Needed with ForbiddenItlwm's `BTLEAdvFixup` (see below). |
| `-ibtubluetooloff` | Disables only the BlueToolFixup part (the `BlueTool`/`bluetoothd` patches and the pagein eviction). Third-party Bluetooth does not work on macOS 12+ without those patches, so use it only for diagnosis or when another kext applies them. |
| `-ibtdbg` | Debug logging (`-ibtcompatdbg`, `-btlfxdbg`). |
| `-ibtbeta` | Allows macOS newer than the declared maximum (`-ibtcompatbeta`, `-btlfxbeta`). |
| `-btlfxboardid` | Patches the board-id in `BlueTool`/`bluetoothd` (macOS 14+). |
| `-btlfxallowanyaddr` | Skips the "same address as the internal module" check (macOS 12.4+). |
| `-btlfxnvramcheck` | Skips the internal-controller NVRAM check (macOS 14 or earlier). |
| `-btlfxa2dpcheck` | Skips the BT clock check in the Fast-Connect A2DP reconnect path: "connected but no sound" with AirPods and other W1/H1/H2 headphones (macOS 12+, off by default). |
| `-btlfxadvsets` | Lets `bluetoothd` use Bluetooth 5.0 LE advertising sets, extended scanning and extended create connection (AirDrop/Continuity discovery). Made for `bluetoothd` of macOS 26.4.1 (25E253) and only applied on 26.4.x; `-btlfxadvsetsforce` applies it elsewhere, only after checking that all six patches still match (`sites` = 1, see below). Needs a Bluetooth 5.0+ controller. Do not combine with ForbiddenItlwm's `-btleadv`. |
| `-ibtnoevict` | Does not evict patched pages before a pagein (see below). Only for diagnosis: brings back the `bluetoothd` crash loop. |

### With ForbiddenItlwm (AirDrop)

[ForbiddenItlwm](https://github.com/retropineaple/ForbiddenItlwm)'s `BTLEAdvFixup.kext` hooks the same function as the IntelBTPatcher
part (`IOUSBHostDevice::deviceRequest`), and Lilu panics if two plugins hook the same function. To use both:

- Add `-ibtupatchoff`: `BTLEAdvFixup` takes over that part's job. Add ForbiddenItlwm's own flags too (`-btleadv`, `-itlawdl…`,
  see its [BOOT-FLAGS](https://github.com/retropineaple/ForbiddenItlwm/blob/main/docs/BOOT-FLAGS.md)).
- In `Kernel → Add`, put `IntelBTUnified.kext` before `BTLEAdvFixup.kext`. `BTLEAdvFixup` must load after the BlueToolFixup patches,
  which this kext applies.
- After rebooting, `ioreg -l -w0 -d1 | grep '"BTLEAdvHookRouted'` must show `1`.
- Before updating macOS, boot once without `-btleadv`. If the update still fails, also disable `BTLEAdvFixup` and add
  `-ibtubluetooloff` for the update (ForbiddenItlwm's guide asks the same of `BlueToolFixup`).

Tested on an Intel AX210 with macOS 26.7.3 (Tahoe), ForbiddenItlwm 0.6.0-beta.4 and BTLEAdvFixup 0.9.4: it boots without a panic,
`BTLEAdvFixup`'s hooks are active, `awdl0` is up and Bluetooth is on. Another user reports it working on an AX210
([#2](https://github.com/laguillo/IntelBTUnified/pull/2#issuecomment-7117792255)). Long-term stability is not confirmed yet: each kext
works around the APFS crash loop described below in its own way (this one evicts pages before a pagein, `BTLEAdvFixup` hooks
`apfs_vnop_verify`), and both are active at once. ForbiddenItlwm's own guide supports only
`IntelBluetoothFirmware` + `BlueToolFixup` + `BTLEAdvFixup`.

### Reading the kernel logs

The kext's messages do not show up in `log show`; only in `sudo dmesg`. The default buffer (128 KB) fills up quickly; add the
boot-arg `msgbuf=1048576`. Look for `ibt`, `ibtp`, `btlfx` and `IntelFirmware`. The `start (IntelBTPatcher=1 BlueToolFixup=1)` line
shows which parts are enabled. You should see `ibtp: routed __ZN15IOUSBHostDevice13deviceRequest…` (unless `-ibtupatchoff`)
and `btlfx: patched /usr/sbin/bluetoothd: … at 0x…` lines, one per patch and place (unless `-ibtubluetooloff`).

`ioreg -r -c IntelBTUnified -d1 | grep btlfx-patched` lists every `bluetoothd`/`BlueTool` patch active on this boot with `applied`
(how often it was written, page re-reads included) and `sites` (how many distinct places of the binary it hit). `sites` should be 1 for
`-btlfxa2dpcheck` and each `-btlfxadvsets` patch: 0 means the pattern did not match this macOS build, more than 1 that it also hit
unrelated code.

## Building

You only need the **Command Line Tools** (no Xcode), `git`, `python3` and `make`.

```sh
make deps                          # clone MacKernelSDK and Lilu (commits pinned in the Makefile) into deps/
make FW="ibt-0041-*"               # AX210/AX211 firmware only → build/IntelBTUnified.kext
make clean; make                   # every firmware
make DEBUG=1                       # with DBGLOG
make dist                          # builds dist/IntelBTUnified-<version>-{AX210,full}.zip
```

Run `make clean` when you change `FW`. To pick another firmware, `FW` takes space-separated glob patterns
(`ls fw/` lists the files; the `ibt-XXXX-YYYY` name comes from the log: `Found device firmware …`).

## What changed from the originals

- **HCI patch (IntelBTPatcher):** it only acts on HCI commands from the Intel controllers in `devices.txt` (it used to inspect requests
  from *any* USB device); the random BLE address is generated per boot (it was a constant shared by every machine); lengths are
  validated (underflow in `wLength - 3`); no descriptor leak; macOS ≤ 11 support removed. The address is sent only when a scan
  (legacy or extended) uses a random own address and the host has not set one, once per device until the next `HCI_Reset` or sleep,
  under a lock. Host commands are refused only until the firmware of a newly attached device is loaded; sleep and wake traffic passes untouched
  (a controller that loses power re-enumerates and is loaded again).
- **`bluetoothd`/`BlueTool` patches (BlueToolFixup):** the same ones, and each logs a line the first time it is applied at a place, so a
  pattern that stops matching after a macOS update shows up instead of failing silently; the `btlfx-patched` property counts them.
  `-btlfxallowanyaddr` used to overwrite the `call` displacement it masks with zeros (no replace mask). The opt-in `-btlfxa2dpcheck` and
  `-btlfxadvsets` patches come from [BlueToolFixup-FixA2DP-BLE](https://github.com/amane1234/BlueToolFixup-FixA2DP-BLE).
- **`bluetoothd` crash loop (Bluetooth turning itself on and off):** the patches are written into the file's page cache, and
  `bluetoothd`/`BlueTool` are compressed on the sealed system volume in 64 KB chunks whose hash APFS checks on every pagein. With a
  patched page still resident and a neighbour in the same chunk evicted, the pagein fails (`compressed data hash mismatch`),
  `bluetoothd` dies with `SIGBUS` and launchd restarts it over and over. Upstream BlueToolFixup has the same problem. The kext now
  hooks `vnode_pagein` and evicts the patched pages of the chunk first; they are re-read and re-patched when next used.
- **Firmware driver:** a leaked `IOMemoryDescriptor` on every successful bulk write; `start()` error paths (PMstop, closing the device,
  the wrong `stop(this)` call); a leaked reference on `fw_name`; chip generation now taken from `devices.txt`; the uncompressed firmware size is
  stored when packaging instead of assuming 4×; its own `_start`/`_stop` removed, which overrode the ones from `libkmod`.
  HCI events are matched to the command by opcode and status, vendor notifications by subevent, and an interrupt read that times out
  waits for its aborted completion. A failed firmware download after "reset to bootloader" now fails the setup (it reported success while
  the chip re-enumerated); the device is closed before `FirmwareLoaded` is published; `fw_name` is right for Gen2 chips (Gen3 class
  shadowed it); bounds checks on firmware, DDC and TLV parsing (a DDC length of 255 looped forever and overflowed the command buffer).
  The driver's ON state accepts `kIOPMLowPower` from the USB device, so the controller can idle-suspend (it kept the CPU package at
  PC3). BlazarU (hw_variant `0x1d`) and its `ibt-0093-0041` firmware are supported. These two come from
  [amane1234/IntelBluetoothFirmware](https://github.com/amane1234/IntelBluetoothFirmware).
- **Packaging:** a single bundle and a generated `Info.plist`; reproducible builds without Xcode.

## Layout

```
devices.txt             chip table (single source of truth)
src/IntelBTUnified.cpp  Lilu plugin: HCI patch + bluetoothd/BlueTool patches
src/driver/             IOKit driver and Intel protocol (Gen1/2/3), derived from IntelBluetoothFirmware
fw/                     .sfi/.ddc firmware (Linux linux-firmware, license in licenses/)
scripts/                generators for Devices.h, Info.plist, FwBinary.cpp and kmod_info
Makefile                build with clang + MacKernelSDK + Lilu headers
```

## Credits and license

- [IntelBluetoothFirmware / IntelBTPatcher](https://github.com/OpenIntelWireless/IntelBluetoothFirmware) — zxystd and OpenIntelWireless (GPL‑3.0).
- [BlueToolFixup](https://github.com/acidanthera/BrcmPatchRAM) — Dhinak G and acidanthera.
- [Lilu](https://github.com/acidanthera/Lilu) and [MacKernelSDK](https://github.com/acidanthera/MacKernelSDK) — acidanthera.
- Intel firmware: redistributable under [`licenses/iwlwifi-firmware.txt`](licenses/iwlwifi-firmware.txt).

This project is distributed under **GPL‑3.0‑only** ([`LICENSE`](LICENSE)), inherited from the original projects.
Each source file keeps its original authorship header.
