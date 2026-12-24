# Linux defaults

What Linux (`btintel.c`, `btusb_main.c`, `hci_sync.c` of the 7.4 development tree, read on 2026-12-24) does by default for Intel USB
Bluetooth controllers, and what this kext does with each. **Nothing marked "new" has run on hardware yet**: it compiles for the
kernel, and the driver part is tested against a simulated controller (`make -C tests`).

## Done by the firmware driver (survives the `HCI_Reset` of `bluetoothd`)

| Linux default | Here |
|---|---|
| The device is released after the setup so it can suspend when idle (`usb_autopm_put_interface()`) | **New. Battery.** The driver used to stay in the power plane for as long as the Mac was awake, as a child of the USB device in a full-power state, and IOUSBHostFamily then disables idle suspend for the device (documented in `IOUSBHostFamily.h`, "Idle suspend"). It now leaves after loading the firmware. This removes a block: whether the controller really suspends is up to Apple's Bluetooth driver. `-ibtnoidle` keeps the old behaviour. |
| Current firmware from linux-firmware | **New** for AX211, Gale Peak, BE200, 8260, 8265 and 3168; the AX210 already had it. 9260, 9560, AX200 and AX201 only with `make GEN2_LINUX=1`, see below. |
| 5 s for the firmware to boot | **New.** It was 1 s; a slower boot was reset to the bootloader and Bluetooth was missing. |
| Drive strength of the BRI line (`0xfc0a`), Gale Peak only | **New**, with the default values. The UEFI variable that replaces them is not read. |
| Transmit power limits of the computer (ACPI `BRDS`), AX210 and later | **New.** Revisions 0 and 1. Can lower the power: they are the limits the computer was certified with. |
| Antenna gain of the computer (ACPI `PPAG`), AX210 and later | **New. Range**, in the EU and China, if the computer allows it. Not sent when the limits above exist and could not be applied (Linux sends it anyway). |
| Warning for a missing or Intel's shared default device address | **New**, in the log only. |
| DDC parameters, Intel event mask, `.bseq` patches, reset to the bootloader when another version runs, telemetry off | Already the same. |

`BRDS` and `PPAG` belong to the ACPI device of the USB port. It is looked up by port number and nothing is sent unless exactly one
device matches; a desktop with a PCIe card has no such tables. `-ibtnoacpi` disables both.

## Sent to the controller after every `HCI_Reset`

These are erased when `bluetoothd` resets the controller, so they have to be sent into its session. With **`-ibthostdefaults`** (new,
off by default) the `deviceRequest` hook sends them once per reset, with the first scan, and **only the ones `bluetoothd` has not set
itself**; the kernel log says which ones those are (`ibtp: host defaults set by bluetoothd: …`).

| Linux default | Effect |
|---|---|
| Default link policy: role switch, hold, sniff, park (what the controller supports) | Battery: lets idle connections sleep between polls |
| LE data length up to 251 bytes | Fewer, longer packets |
| LE 2M (and Coded) PHY | Half the air time at 2M |

It is off because the answers to these commands reach `bluetoothd`, which did not ask for them, and because macOS may already set all
three, in which case it does nothing. It needs the IntelBTPatcher part, so it has no effect with `-ibtupatchoff`.

## Firmware of 9260, 9560, AX200 and AX201

`fw/` keeps the December 2019 build for these chips. IntelBluetoothFirmware updated it in 2020 and went back in 2021
([`5ea8944`](https://github.com/OpenIntelWireless/IntelBluetoothFirmware/commit/5ea8944): "The older firmware appear working better in
macOS Monterey"). The versions of linux-firmware (2024 – 2026) are in `fw-gen2-linux/`; `make GEN2_LINUX=1` uses them. They have not
been tried on macOS. Shut the Mac down completely after changing the firmware.

## Not possible or not done here

| Linux default | Why |
|---|---|
| Wideband speech, codec offload, MSFT advertisement monitor, LE Audio packet types, scan intervals, duplicate filter, page timeouts, SSP, Secure Connections, EIR | Host stack: `bluetoothd` decides them. |
| USB transfers (`poll_sync`, two bulk reads in flight), autosuspend delay | Apple's USB transport driver. |
| `HCI_Reset` when Bluetooth is turned off | `bluetoothd` has the device then. |
| Reset through ACPI (`_PRR`, `_DSM`) | Needs a stuck controller to be detected, which happens in Apple's driver. |
| Core dumps, FSEQ and boot ROM information | Debugging only. |
| USB IDs `0037` `0039` `0040` `0043`, BlazarU/BlazarI/Scorpius Peak | New chips with another boot sequence (an intermediate loader), not a default. |
| Transmit power tables from UEFI, `BRDS` revision 2 | Only for those chips. |
