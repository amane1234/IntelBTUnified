# CLAUDE.md

This file provides guidance to Claude Code (claude.ai/code) when working with code in this repository.

## Overview

A single kext (Lilu plugin + IOKit driver) replacing the upstream `IntelBluetoothFirmware`, `IntelBTPatcher` and `BlueToolFixup` kexts for Intel Bluetooth controllers on Hackintosh (macOS 12+, OpenCore). Tested only on an Intel AX210 under macOS Tahoe. Upstream sources: OpenIntelWireless/IntelBluetoothFirmware, acidanthera/BrcmPatchRAM.

## Build (Command Line Tools only, no Xcode)

Run from the repository root:

```
make deps                          # clone MacKernelSDK + Lilu into deps/ at the commits pinned in the Makefile
make clean; make                   # all firmwares (~11 MB)
make clean; make FW="ibt-XXXX-*"   # only the firmwares matching the glob patterns
make DEBUG=1                       # enables DBGLOG
```

- Changing `FW`, `RUST`, `DEBUG` or `VERSION` rebuilds what depends on them (`build/config.stamp`); no `make clean` needed.
- Output is `build/IntelBTUnified.kext`; `make dist` zips it into `dist/IntelBTUnified-<version>.zip`. `build/`, `deps/` and `dist/` are git-ignored. The kext is unsigned.
- `make RUST=0` builds without Rust (the C++ parsers under `#else` in `src/driver`); the default needs cargo with the `x86_64-apple-darwin` target.
- `make -C tests` runs the only tests, on the host under ASan/UBSan (needs a C++ compiler, cargo and zlib): the Rust parsers (`IntelBTCoreRust`) against the C++ they replaced (`core_diff`), and the firmware driver of `src/driver` against a simulated Intel controller at the USB level with real files of `fw/` (`driver_sim.cpp`, kernel stubs in `tests/stubs/`; `VERBOSE=1 ./build/driver_sim` prints the driver's log), and the plugin's `deviceRequest` hook, `bluetoothd` patches and pagein eviction, with threads (`plugin_test.cpp`; `gen_plugin.py` cuts them out of `IntelBTUnified.cpp` by the text around them). Add a case there when changing the protocol code. Kernel code is otherwise verified statically: compile, then diff `nm -u` against the kernel (`nm -gj /System/Library/Kernels/kernel`) and Lilu's exports to confirm every undefined symbol resolves.
- The build does not use Xcode, so `Info.plist` and the `kmod_info` stub are generated (`scripts/gen_plist.py`, `scripts/kmod_info.c.in`). The kernel entry points `_start`/`_stop` come from MacKernelSDK's `libkmodc++`/`libkmod`; do not define your own (the upstream `zutil.c` did, which breaks static constructors/OSMetaClass registration).

## Architecture

One bundle, four cooperating pieces:

1. **Lilu plugin** — `src/IntelBTUnified.cpp`, single `PluginConfiguration` (Monterey..Tahoe). Merges two upstream plugins:
   - an HCI hook on `IOUSBHostDevice::deviceRequest` (after `IOUSBHostFamily` loads) that resends a random BLE address before `LE_SET_SCAN_PARAM` on Intel controllers listed in `devices.txt`;
   - `cs_validate_page` patching of `/usr/sbin/BlueTool` and `/usr/sbin/bluetoothd` in memory (byte patterns tied to macOS builds). Each patch logs once when first applied.
2. **IOKit firmware driver** — `src/driver/` (`IntelBluetoothFirmware` class, `BtIntel*`, `IntelBluetoothOpsGen1/2/3`, `USBDeviceController`). Matches the USB device, picks the generation from `devices.txt`, downloads the `.sfi`/`.ddc` firmware over bulk pipes. Only Gen3 (AX210/AX211/…) has been exercised on this machine.
3. **Rust parsers** — `IntelBTCoreRust/` (`no_std`, C ABI in `src/driver/ibt_core.h`, built by the Makefile into `build/obj/ibt_core.o`): the controller's events (`event.rs`, `parseEvent()`: the only place that reads the bytes of an event; the driver uses the `ibt_event` it returns), the TLV version information (`parseVersionTLV()`), and the `.sfi`/`.ddc` pieces (`firmwareVersion()`, the Gen3 header checks of `downloadFirmwareData()`, `downloadFirmwarePayload()`, `loadDDCConfig()`). The original C++ stays under `#else` for `RUST=0`; `tests/gen_reference.py` extracts it for the comparison, so keep those `#if defined(IBT_RUST)` blocks intact. All the `unsafe` is in `ffi.rs` (two blocks); the other modules have `#![forbid(unsafe_code)]`. Take input as `Bytes` (`ibt_bytes`) and give output by value or through `Option<&mut T>`: neither needs new `unsafe`.
4. **Generated pieces** (all under `build/`, driven by `devices.txt`, the single source of truth for supported USB product IDs): `Devices.h` (driver and plugin tables), `Info.plist` personalities, and `FwBinary.cpp` (zlib-compressed firmware from `fw/`, with the uncompressed size stored).

`docs/LINUX_DEFAULTS.md` lists what Linux does by default for these controllers and what is ported (boot-args `-ibtnoidle`, `-ibtnoacpi`, opt-in `-ibthostdefaults`); keep it in step with the code. The driver leaves the power plane (`PMstop()`) once the firmware is loaded: as a power child of the `IOUSBHostDevice` it would disable the idle suspend of the controller.

Boot-args: `-ibtoff` / `-ibtdbg` / `-ibtbeta` plus the legacy `-ibtcompat*` and `-btlfx*` spellings; feature flags `-btlfxboardid`, `-btlfxallowanyaddr`, `-btlfxnvramcheck`, `-btlfxa2dpcheck` (opt-in Fast-Connect A2DP gate patch of `bluetoothd` for Apple headphones; ported from upstream BlueToolFixup 9fa6e54d85, untested here; only on the builds in `kA2DPVerifiedBuilds` unless `-btlfxa2dpcheckforce`, check others with `scripts/check_a2dp.py`); `-ibtnoevict` disables the pagein eviction and `-ibtnorevalidate` the revalidation protection (both diagnosis only); `-ibtupatchoff` / `-ibtubluetooloff` skip registering the IntelBTPatcher (`deviceRequest`) / BlueToolFixup (`processPatcher`) hooks, so the kext can sit next to ForbiddenItlwm's `BTLEAdvFixup`, which hooks the same `deviceRequest` (two Lilu routes of one function panic). The `-ibtu…` prefix is how they were contributed (PR #2); keep it, boot-args are a published interface.

## Things that are easy to get wrong

- Intel AX210 is USB `8087:0032` (AX201 is `0026`). The bundle id is `local.IntelBTUnified`; the Lilu plugin IOService class is named after `PRODUCT_NAME` (`IntelBTUnified`).
- Never load this kext together with the three old ones; patches would apply twice. In OpenCore it must come after Lilu in `Kernel → Add`.
- After a warm reboot the chip usually keeps its firmware, so the driver downloads nothing (`FirmwareStatus` on the USB device: `already running: <file>`); that is normal. `fw_name` `(already running)` is not: the file is not in the kext or the version was not understood (on 2026-12-07 a restart did make it reload).
  A firmware change therefore only shows after a full shutdown; `system_profiler SPBluetoothDataType` → `Firmware Version` tells which one runs (AX210: `v12619` with 1.3.0b1's firmware, `v13719` before).
  On sleep (S3) the chip loses power: at wake it drops off USB (`hardware connection lost`), comes back in its bootloader and the driver loads the firmware again (~1.3 s); `bluetoothd` reattaches when the driver releases the device.
- `fw/ibt-0041-0041.sfi` comes from linux-firmware since 1.3.0b1 (its version is in linux-firmware's `WHENCE`; the build date is BCD at offset 0x14 of the file); since 2026-12-24 the other files of `fw/` do too, except `ibt-17-*`, `ibt-18-*`, `ibt-19-*` and `ibt-20-*` (9260/9560/AX200/AX201), which stay at upstream IntelBluetoothFirmware's: it reverted their update on purpose (`5ea8944`). linux-firmware's versions of those are in `fw-gen2-linux/`, used by `make GEN2_LINUX=1`.
- The controller's answers are matched, not just read (`BtIntel::waitForEvent()`): `intelSendHCISync()` waits for the Command Complete of its own opcode and skips other events, and vendor events are awaited by type. Do not go back to taking the first event that arrives: one unrelated event shifts every later answer by one.
- IOUSBHostFamily returns `kUSBHostReturnPipeStalled` (`0xe0005000`), not `kIOUSBPipeStalled` (`0xe000404f`, old IOUSBFamily), and any transfer error but a timeout halts the pipe until `clearStall()`.
- A Gen 2 firmware file is named after the bootloader's revision; the running firmware reports another one, so the name built from it may not exist (AX201: `ibt-19-16-4` loads, `ibt-19-16-0` is asked for). `identifyRunning()` handles it; it is not a missing file.
- Lilu's `routeMultiple()` logs and clears its own errors: check its return value, `getError()` is always `NoError` afterwards.
- Kernel code cannot be exercised by building: it only runs after the kext is installed into the EFI and the machine reboots. Do not modify a mounted EFI (`/Volumes/NO NAME` on this machine) without being asked.
- Kernel logs are not in the unified log. `sudo dmesg` is the only source, its 128 KB buffer is flooded by ItlIwx Wi-Fi scan lines, and `sudo` cannot prompt inside Claude Code (the user must run it in their own Terminal and dump to a file). The boot-arg `msgbuf=1048576` has no effect on this Tahoe kernel (`kern.msgbuf` stays 131072); `sudo sysctl kern.msgbuf=1048576` enlarges it until the next boot (with ForbiddenItlwm, 128 KB holds only ~10 s of AWDL/itlwm lines).
- `cs_validate_page` patches modify the shared page-cache page of the file. `bluetoothd`/`BlueTool` are APFS-compressed (64 KB chunks, hash-verified on the sealed volume), so a resident patched page makes the pagein of any evicted neighbour in the same chunk fail → `bluetoothd` SIGBUS crash loop (crash reports show `compressed data hash mismatch` in `ktriageinfo`). The `vnode_pagein` hook evicts the chunk's patched pages (`ubc_msync` + `UBC_INVALIDATE`) before the pagein; do not remove it. `ubc_msync` sleeps uninterruptibly on a busy page, but two pageins cannot deadlock in the hook: `vm_fault_page()` frees the faulting page before it calls the pager, and the UPL that makes pages busy is created inside the original `vnode_pagein`. Reproducible from user space without root: `msync(MS_INVALIDATE)` one neighbour page of the patched page in a read-only mmap of `/usr/sbin/bluetoothd`, then read it → `EFAULT`.
- Second, separate failure: macOS can revalidate a resident patched page of `bluetoothd`/`BlueTool` after many hours of uptime; the patched bytes do not match the signature → "Code Signature Invalid" kill, repeatedly (found by ForbiddenItlwm #62, not reproduced here). The `cs_validate_page` hook keeps original + patched bytes per patched page (table of 32; an `IOLock` held while validating `BlueTool`/`bluetoothd` pages, never across `ubc_msync`) and validates with the original bytes, then re-patches; do not remove it (`-ibtnorevalidate` disables it). The counters `PatchedPages`/`Evictions`/`Revalidations`/`RevalidationFailures` are published on the plugin service through a thread call; never write to the registry from the hooks, nor to the log (`cs_validate_page` runs with the file's memory object locked): note it and call `scheduleReport()`, `logEvents()` writes it.
- The kext does not set the NVRAM variables `bluetoothExternalDongleFailed` (`00`) and `bluetoothInternalControllerInfo` (14 zero bytes) that BlueToolFixup's README requires for Intel Bluetooth; users set them in OpenCore (`NVRAM → Add` + `Delete`). `-btlfxnvramcheck` replaces them only up to Sonoma (the flag is not read from Sequoia on, as upstream). The test machine has both set.
- License is GPL-3.0-only (inherited); the firmware license is `licenses/iwlwifi-firmware.txt`.

See `README.md` for install steps and the list of fixes made over the upstream code.
