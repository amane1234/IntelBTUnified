//
//  IntelBTUnified.cpp
//
//  Plugin de Lilu que junta en un solo kext:
//    - IntelBTPatcher (zxystd, OpenIntelWireless): direccion aleatoria BLE para controladores Intel.
//    - BlueToolFixup (Dhinak G / acidanthera): parches de BlueTool y bluetoothd en memoria.
//  El driver que carga el firmware (IntelBluetoothFirmware) vive en el mismo bundle.
//
//  Solo macOS 12 (Monterey) o posterior: los parches de macOS 11 y anteriores se han eliminado.
//
//  SPDX-License-Identifier: GPL-3.0-only
//

#include <Headers/plugin_start.hpp>
#include <Headers/kern_api.hpp>
#include <Headers/kern_user.hpp>
#include <Headers/kern_util.hpp>
#include <Headers/kern_version.hpp>
#include <Headers/kern_devinfo.hpp>

#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/usb/IOUSBHostDevice.h>
#include <IOKit/usb/IOUSBHostInterface.h>
#include <sys/random.h>
#include <sys/ubc.h>
#include <kern/thread_call.h>
#include <libkern/OSAtomic.h>

#include "Devices.h"
#include "driver/AdvertisingReports.hpp"
#include "driver/IntelBluetoothFirmware.hpp"

#define MODULE_IBTP  "ibtp"
#define MODULE_BTLFX "btlfx"

#pragma mark - Intel HCI: direccion aleatoria (antes IntelBTPatcher)

#define INTEL_VENDOR_ID             0x8087
#define HCI_OP_LE_SET_SCAN_PARAM    0x200B
#define HCI_OP_LE_SET_RANDOM_ADDR   0x2005
#define HCI_CMD_HDR_SIZE            3

static mach_vm_address_t oldHostDeviceRequest {};

// El original usaba una direccion constante igual para todo el mundo. Ahora se genera
// una por arranque. Una direccion estatica aleatoria BLE exige los dos bits altos a 1.
static uint8_t randomAddrCmd[HCI_CMD_HDR_SIZE + 6];
// Serialize address changes and resets issued through the runtime hook.
static IOLock *scanLock;
static constexpr char addressKey[] = "IntelBTRandomAddressSent";

static void makeRandomAddressCommand() {
    uint8_t addr[6];
    bool allZero, allOne;
    do {
        read_random(addr, sizeof(addr));
        addr[5] |= 0xC0;
        // La parte aleatoria (46 bits) no puede ser todo ceros ni todo unos.
        allZero = (addr[0] | addr[1] | addr[2] | addr[3] | addr[4]) == 0 && (addr[5] & 0x3F) == 0;
        allOne  = (addr[0] & addr[1] & addr[2] & addr[3] & addr[4]) == 0xFF && (addr[5] & 0x3F) == 0x3F;
    } while (allZero || allOne);
    randomAddrCmd[0] = HCI_OP_LE_SET_RANDOM_ADDR & 0xFF;
    randomAddrCmd[1] = HCI_OP_LE_SET_RANDOM_ADDR >> 8;
    randomAddrCmd[2] = 6;
    memcpy(&randomAddrCmd[HCI_CMD_HDR_SIZE], addr, sizeof(addr));
}

static bool isIntelBluetooth(IOUSBHostDevice *dev) {
    auto desc = dev ? dev->getDeviceDescriptor() : nullptr;
    if (!desc || USBToHost16(desc->idVendor) != INTEL_VENDOR_ID)
        return false;
    uint16_t pid = USBToHost16(desc->idProduct);
    for (const IbtDevice &d : kIbtDevices)
        if (d.pid == pid)
            return true;
    return false;
}

// Track the interrupt endpoint that belongs to each supported USB device.
struct EventPipe {
    EventPipe *next;
    IOUSBHostDevice *dev;
    IOUSBHostPipe *pipe;
    uint64_t epoch;
    uint64_t addressRetry;
    bool filterRequested;
    bool filterActive;
};
static IOLock *eventLock;
static EventPipe *eventPipes;
static uint64_t nextEpoch;
static mach_vm_address_t originalCopyPipe, originalRead;
static bool observeEvents;

void invalidateIntelEvents(IOUSBHostDevice *dev, bool detach)
{
    if (!eventLock) return;
    IOLockLock(eventLock);
    for (auto link = &eventPipes; *link; link = &(*link)->next) {
        auto entry = *link;
        if (entry->dev != dev) continue;
        entry->epoch = ++nextEpoch;
        entry->addressRetry = 0;
        entry->filterRequested = entry->filterActive = false;
        dev->removeProperty(addressKey);
        if (detach) {
            *link = entry->next;
            IOLockUnlock(eventLock);
            entry->pipe->release();
            entry->dev->release();
            IOFree(entry, sizeof(*entry));
            return;
        }
        break;
    }
    IOLockUnlock(eventLock);
}

static IOUSBHostPipe *watchPipe(IOUSBHostInterface *iface, uint8_t addr)
{
    auto pipe = FunctionCast(watchPipe, originalCopyPipe)(iface, addr);
    auto dev = iface->getDevice();
    if (!pipe || !(addr & 0x80) || !isIntelBluetooth(dev) || dev->isInactive())
        return pipe;
    auto ep = pipe->getEndpointDescriptor();
    if (!ep || StandardUSB::getEndpointType(ep) != kUSBInterrupt) return pipe;
    IOLockLock(eventLock);
    if (!dev->isInactive()) {
        EventPipe *entry = eventPipes;
        while (entry && entry->dev != dev) entry = entry->next;
        if (!entry) {
            entry = static_cast<EventPipe *>(IOMallocZero(sizeof(EventPipe)));
            if (entry) {
                dev->retain();
                entry->dev = dev;
                entry->next = eventPipes;
                eventPipes = entry;
            }
        }
        if (entry && entry->pipe != pipe) {
            pipe->retain();
            OSSafeReleaseNULL(entry->pipe);
            entry->pipe = pipe;
            entry->epoch = ++nextEpoch;
            entry->addressRetry = 0;
            entry->filterRequested = entry->filterActive = false;
            dev->removeProperty(addressKey);
        }
    }
    IOLockUnlock(eventLock);
    return pipe;
}

struct ObservedRead {
    IOUSBHostCompletion original;
    IOMemoryDescriptor *buffer;
    uint64_t epoch;
};

// IOUSBHostFamily can unwire the buffer's DMA mapping before it calls the completion; readBytes/writeBytes
// on an unwired descriptor that has an IODMACommand panics ("IOGMD: not wired for the IODMACommand").
// Wire it again around every access; prepare/complete are reference counted, so this is safe if it is still wired.
static bool copyFromBuffer(IOMemoryDescriptor *buffer, void *dst, size_t size)
{
    if (buffer->prepare(kIODirectionIn) != kIOReturnSuccess)
        return false;
    bool ok = buffer->readBytes(0, dst, size) == size;
    buffer->complete(kIODirectionIn);
    return ok;
}

static bool copyToBuffer(IOMemoryDescriptor *buffer, const void *src, size_t size)
{
    if (buffer->prepare(kIODirectionOut) != kIOReturnSuccess)
        return false;
    bool ok = buffer->writeBytes(0, src, size) == size;
    buffer->complete(kIODirectionOut);
    return ok;
}

static void didRead(void *owner, void *, IOReturn status, uint32_t n)
{
    auto read = static_cast<ObservedRead *>(owner);
    uint8_t event[6];
    if (status == kIOReturnSuccess && n == sizeof(event) &&
        copyFromBuffer(read->buffer, event, sizeof(event)) &&
        event[0] == 0x0e && event[1] == 4) {
        unsigned op = event[3] | (event[4] << 8);
        if (op == HCI_OP_LE_SET_RANDOM_ADDR || op == HCI_OP_RESET || op == 0x200c) {
            IOLockLock(eventLock);
            for (auto e = eventPipes; e; e = e->next) {
                if (e->epoch != read->epoch || e->dev->isInactive()) continue;
                if (op == 0x200c) {
                    e->filterActive = !event[5] && e->filterRequested;
                    break;
                }
                e->addressRetry = 0;
                if (op == HCI_OP_LE_SET_RANDOM_ADDR)
                    e->dev->setProperty(addressKey, event[5] == 0);
                else if (!event[5]) {
                    e->filterRequested = e->filterActive = false;
                    e->dev->removeProperty(addressKey);
                }
                break;
            }
            IOLockUnlock(eventLock);
        }
    }
    if (!status && n >= 24 && n <= 257) {
        uint8_t packet[257];
        bool active = false;
        IOLockLock(eventLock);
        for (auto e = eventPipes; e; e = e->next)
            if (e->epoch == read->epoch) {
                active = e->filterActive;
                break;
            }
        IOLockUnlock(eventLock);
        if (active && copyFromBuffer(read->buffer, packet, n)) {
            unsigned compact = compactAdvertisingReports(packet, n);
            if (compact < n) {
                if (copyToBuffer(read->buffer, packet, compact))
                    n = compact;
                else {
                    status = kIOReturnUnderrun;
                    n = 0;
                }
            }
        }
    }
    auto original = read->original;
    read->buffer->release();
    IOFree(read, sizeof(*read));
    original.action(original.owner, original.parameter, status, n);
}

static IOReturn watchRead(IOUSBHostPipe *pipe, IOMemoryDescriptor *buffer, uint32_t bytes,
                          IOUSBHostCompletion *completion, uint32_t timeout)
{
    uint64_t epoch = 0;
    if (buffer && completion && completion->action) {
        IOLockLock(eventLock);
        for (auto e = eventPipes; e; e = e->next)
            if (e->pipe == pipe) {
                epoch = e->epoch;
                break;
            }
        IOLockUnlock(eventLock);
    }
    auto read = epoch ? static_cast<ObservedRead *>(IOMalloc(sizeof(ObservedRead))) : nullptr;
    if (!read)
        return FunctionCast(watchRead, originalRead)(pipe, buffer, bytes, completion, timeout);
    buffer->retain();
    *read = {*completion, buffer, epoch};
    IOUSBHostCompletion wrapper {read, didRead, nullptr};
    auto ret = FunctionCast(watchRead, originalRead)(pipe, buffer, bytes, &wrapper, timeout);
    if (ret != kIOReturnSuccess) {
        buffer->release();
        IOFree(read, sizeof(*read));
    }
    return ret;
}

static bool reserveAddressWrite(IOUSBHostDevice *dev)
{
    bool reserved = false;
    IOLockLock(eventLock);
    for (auto e = eventPipes; e; e = e->next) {
        if (e->dev != dev) continue;
        if (mach_absolute_time() >= e->addressRetry) {
            clock_interval_to_deadline(1000, kMillisecondScale, &e->addressRetry);
            reserved = true;
        }
        break;
    }
    IOLockUnlock(eventLock);
    return reserved;
}

static IOReturn newHostDeviceRequest(void *that, IOService *provider, StandardUSB::DeviceRequest &request, void *data, IOMemoryDescriptor *descriptor, unsigned int &length, IOUSBHostCompletion *completion, unsigned int timeout);

// La peticion es sincrona: con timeout 0 (sin limite) un controlador colgado bloquearia el hilo
// que esta enviando el scan. El comando extra nunca espera mas de esto.
static constexpr unsigned int kExtraTimeoutMS = 1000;

static IOReturn sendRandomAddress(void *that, IOService *provider, StandardUSB::DeviceRequest req, unsigned int timeout) {
    req.wLength = sizeof(randomAddrCmd);
    unsigned int len = sizeof(randomAddrCmd);

    IOReturn ret = kIOReturnNoMemory;
    auto desc = IOBufferMemoryDescriptor::withBytes(randomAddrCmd, sizeof(randomAddrCmd), kIODirectionOut);
    if (desc) {
        ret = desc->prepare(kIODirectionOut);
        if (ret == kIOReturnSuccess) {
            ret = FunctionCast(newHostDeviceRequest, oldHostDeviceRequest)(that, provider, req, nullptr, desc, len, nullptr,
                                                                                   (timeout == 0 || timeout > kExtraTimeoutMS) ? kExtraTimeoutMS : timeout);
            desc->complete(kIODirectionOut);
        }
        desc->release();
    }
    SYSLOG(MODULE_IBTP, "[PATCH] Sending random address HCI: 0x%x", ret);
    return ret;
}

static IOReturn newHostDeviceRequest(void *that, IOService *provider, StandardUSB::DeviceRequest &request, void *data, IOMemoryDescriptor *descriptor, unsigned int &length, IOUSBHostCompletion *completion, unsigned int timeout) {
    // Antes se inspeccionaba cualquier peticion de cualquier dispositivo USB. Ahora solo comandos
    // HCI (clase, host->dispositivo, bRequest 0) de un controlador Bluetooth Intel conocido.
    auto dev = OSDynamicCast(IOUSBHostDevice, reinterpret_cast<OSObject *>(that));
    if (dev && request.wLength >= HCI_CMD_HDR_SIZE && request.bRequest == 0 &&
        (request.bmRequestType & kDeviceRequestDirectionMask) == (kRequestDirectionOut << kDeviceRequestDirectionPhase) &&
        (request.bmRequestType & kDeviceRequestTypeMask) == (kRequestTypeClass << kDeviceRequestTypePhase) &&
        isIntelBluetooth(dev)) {
        length = 0;
        // The loader owns the device and must be able to read the version and boot it.
        if (provider && provider->metaCast("IntelBluetoothFirmware"))
            return FunctionCast(newHostDeviceRequest, oldHostDeviceRequest)(that, provider, request, data, descriptor, length, completion, timeout);

        if (dev->isInactive()) return kIOReturnNoDevice;
        // Only while the loader has not finished this device (it is published once, in start()).
        // Sleep and wake never clear it: the transport's suspend/resume commands must reach the chip.
        if (dev->getProperty("FirmwareLoaded") != kOSBooleanTrue)
            return kIOReturnNotReady;

        uint8_t buf[HCI_CMD_HDR_SIZE + 255];
        size_t n = request.wLength;
        if (n > sizeof(buf))
            return kIOReturnBadArgument;
        if (data) {
            memcpy(buf, data, n);
        } else {
            if (!descriptor || descriptor->getLength() < n)
                return kIOReturnBadArgument;
            bool prepare = getKernelVersion() >= KernelVersion::Sequoia;
            if (prepare && descriptor->prepare(kIODirectionOut) != kIOReturnSuccess)
                return kIOReturnNotReady;
            auto copied = descriptor->readBytes(0, buf, n);
            if (prepare)
                descriptor->complete(kIODirectionOut);
            if (copied != n)
                return kIOReturnUnderrun;
        }
        const auto *cmd = reinterpret_cast<const HciCommandHdr *>(buf);
        if (n != HCI_CMD_HDR_SIZE + static_cast<size_t>(cmd->len))
            return kIOReturnBadArgument;
        // BCM Download Minidriver is not an Intel firmware initialization command.
        if ((cmd->opcode == 0xfc2e || cmd->opcode == 0xfc79) && cmd->len == 0)
            return kIOReturnUnsupported;
        if (observeEvents && cmd->opcode == 0x200c && cmd->len == 2) {
            IOLockLock(eventLock);
            for (auto e = eventPipes; e; e = e->next)
                if (e->dev == dev) {
                    e->filterActive = false;
                    e->filterRequested = cmd->data[0] == 1 && cmd->data[1] == 1;
                    break;
                }
            IOLockUnlock(eventLock);
        }
        bool needsAddress = false;
        if (cmd->opcode == HCI_OP_LE_SET_SCAN_PARAM && cmd->len == 7)
            needsAddress = (cmd->data[5] & 1) != 0;
        if (cmd->opcode == 0x2041 && cmd->len >= 8)
            needsAddress = (cmd->data[0] & 1) != 0;
        bool hostAddress = cmd->opcode == HCI_OP_LE_SET_RANDOM_ADDR && cmd->len == 6;
        if (needsAddress || hostAddress || cmd->opcode == HCI_OP_RESET) {
            // A parallel scan must not overtake an address write in progress.
            if (!IOLockTryLock(scanLock))
                return kIOReturnBusy;
            IOReturn ret = kIOReturnSuccess;
            if (cmd->opcode == HCI_OP_RESET)
                dev->removeProperty(addressKey);
            else if (observeEvents && needsAddress && dev->getProperty(addressKey) != kOSBooleanTrue) {
                if (reserveAddressWrite(dev))
                    ret = sendRandomAddress(that, provider, request, timeout);

            }
            if (ret == kIOReturnSuccess)
                ret = FunctionCast(newHostDeviceRequest, oldHostDeviceRequest)(that, provider, request, data, descriptor, length, completion, timeout);

            IOLockUnlock(scanLock);
            return ret;
        }
    }
    return FunctionCast(newHostDeviceRequest, oldHostDeviceRequest)(that, provider, request, data, descriptor, length, completion, timeout);
}

static const char *kextIOUSBHostPath[] { "/System/Library/Extensions/IOUSBHostFamily.kext/Contents/MacOS/IOUSBHostFamily" };

static KernelPatcher::KextInfo kextIOUSBHost {
    "com.apple.iokit.IOUSBHostFamily",
    kextIOUSBHostPath,
    1,
    {true, true},
    {},
    KernelPatcher::KextInfo::Unloaded
};

static void processUSBHost(KernelPatcher &patcher, size_t index, mach_vm_address_t address, size_t size) {
    if (kextIOUSBHost.loadIndex != index)
        return;
    scanLock = IOLockAlloc();
    if (!scanLock)
        return;
    eventLock = IOLockAlloc();
    if (!eventLock) return;
    KernelPatcher::RouteRequest observers[] {
        {"__ZN18IOUSBHostInterface8copyPipeEh", watchPipe, originalCopyPipe},
        {"__ZN13IOUSBHostPipe2ioEP18IOMemoryDescriptorjP19IOUSBHostCompletionj", watchRead, originalRead}
    };
    observeEvents = patcher.routeMultiple(index, observers, 2, address, size);
    patcher.clearError();
    makeRandomAddressCommand();
    KernelPatcher::RouteRequest request {
        "__ZN15IOUSBHostDevice13deviceRequestEP9IOServiceRN11StandardUSB13DeviceRequestEPvP18IOMemoryDescriptorRjP19IOUSBHostCompletionj",
        newHostDeviceRequest,
        oldHostDeviceRequest
    };
    patcher.routeMultiple(index, &request, 1, address, size);
    if (patcher.getError() == KernelPatcher::Error::NoError) {
        SYSLOG(MODULE_IBTP, "routed %s", request.symbol);
    } else {
        SYSLOG(MODULE_IBTP, "failed to resolve %s, error = %d", request.symbol, static_cast<int>(patcher.getError()));
        patcher.clearError();
    }
}

#pragma mark - BlueTool / bluetoothd (antes BlueToolFixup)

static const uint8_t kSkipUpdateFilePathOriginal[] = "/etc/bluetool/SkipBluetoothAutomaticFirmwareUpdate";
static const uint8_t kSkipUpdateFilePathPatched[]  = "/System/Library/CoreServices/boot.efi";

// Workaround 12.4 Beta 3+: macOS puede detectar el chipset dos veces (interno y dongle externo):
// 'ERROR -- Third Party Dongle has the same address as the internal module'
static const uint8_t kSkipAddressCheckOriginal[] = {
    0x48, 0x89, 0xF3,             // mov    rbx, rsi
    0xE8, 0x00, 0x00, 0x00, 0x00, // call   <somewhere>
    0x85, 0xC0,                   // test   eax, eax
    0x74, 0x1D,                   // je
};
static const uint8_t kSkipAddressCheckPatched[] = {
    0x48, 0x89, 0xF3,
    0xE8, 0x00, 0x00, 0x00, 0x00,
    0x85, 0xC0,
    0x72, 0x1D,                   // jb short
};
static const uint8_t kSkipAddressCheckMask[] = {
    0xFF, 0xFF, 0xFF,
    0xFF, 0x00, 0x00, 0x00, 0x00,
    0xFF, 0xFF,
    0xFF, 0xFF,
};

static const uint8_t kVendorCheckOriginal[] = { 0x81, 0xFA, 0x5C, 0x0A, 0x00, 0x00, 0x74 };  // cmp edx, BRCM; je
static const uint8_t kVendorCheckPatched[]  = { 0x81, 0xFA, 0x5C, 0x0A, 0x00, 0x00, 0xEB };  // jmp

// El chequeo de rango de chipset no considera valido el 0 "THIRD_PARTY_DONGLE": sin esto el
// Bluetooth no vuelve a encenderse tras el primer ciclo de energia (acidanthera/BrcmPatchRAM#18).
static const uint8_t kBadChipsetCheckOriginal[] = { 0x81, 0xF9, 0xCF, 0x07, 0x00, 0x00, 0x72 };  // jb
static const uint8_t kBadChipsetCheckPatched[]  = { 0x81, 0xF9, 0xCF, 0x07, 0x00, 0x00, 0xEB };  // jmp

static const uint8_t kBadChipsetCheckOriginal13_3[] = { 0x81, 0xF9, 0x9E, 0x0F, 0x00, 0x00, 0x77, 0x1A };
static const uint8_t kBadChipsetCheckPatched13_3[]  = { 0x90, 0x90, 0x90, 0x90, 0x90, 0x90, 0x90, 0x90 };

static const uint8_t kBadChipsetCheckOriginal15_4[] = { 0x81, 0xF9, 0x6F, 0x17, 0x00, 0x00, 0x77, 0x30 };
static const uint8_t kBadChipsetCheckPatched15_4[]  = { 0x90, 0x90, 0x90, 0x90, 0x90, 0x90, 0x90, 0x90 };

static const uint8_t kSkipInternalControllerNVRAMCheck13_3[] = {
    0x41, 0x80, 0x00, 0x01, // xor     r15b, 1
    0x75, 0x00,             // jnz     short
    0x84, 0xDB,             // test    bl, bl
    0x75, 0x00              // jnz     short
};
static const uint8_t kSkipInternalControllerNVRAMCheckMask13_3[] = {
    0xFF, 0xFF, 0x00, 0xFF,
    0xFF, 0x00,
    0xFF, 0xFF,
    0xFF, 0x00
};
static const uint8_t kSkipInternalControllerNVRAMCheckPatched13_3[] = {
    0x90, 0x90, 0x90, 0x90, 0x90, 0x90, 0x90, 0x90, 0x90, 0x90
};

// -btlfxa2dpcheck (de BlueToolFixup-FixA2DP-BLE, hexyan): muchos controladores de terceros, Intel
// incluido, fallan la comprobacion HCI_Read_Clock de bluetoothd. Con auriculares Apple (W1/H1/H2) eso
// aborta el A2DP en la reconexion Fast-Connect: "conectado pero sin sonido"
// (OpenIntelWireless/IntelBluetoothFirmware#462). "test r14d, r14d; je" pasa a "xor r14d, r14d; jmp".
// macOS 14+ (Sonoma/Sequoia/Tahoe)
static const uint8_t kFastConnectA2DPGateOriginal14_0[] = {
    0x45, 0x85, 0xF6,
    0x74, 0x25,
    0x48, 0x8D, 0x05, 0x00, 0x00, 0x00, 0x00,
    0x48, 0x8B, 0x18
};
static const uint8_t kFastConnectA2DPGatePatched14_0[] = {
    0x45, 0x31, 0xF6,
    0xEB, 0x25,
    0x48, 0x8D, 0x05, 0x00, 0x00, 0x00, 0x00,
    0x48, 0x8B, 0x18
};
static const uint8_t kFastConnectA2DPGateMask14_0[] = {
    0xFF, 0xFF, 0xFF,
    0xFF, 0xFF,
    0xFF, 0xFF, 0xFF, 0x00, 0x00, 0x00, 0x00,
    0xFF, 0xFF, 0xFF
};
// macOS 12/13 (Monterey/Ventura): "test ebx, ebx; je" -> "xor ebx, ebx; jmp"
static const uint8_t kFastConnectA2DPGateOriginal12_0[] = {
    0x85, 0xDB,
    0x74, 0x25,
    0x48, 0x8D, 0x05, 0x00, 0x00, 0x00, 0x00,
    0x48, 0x8B, 0x18
};
static const uint8_t kFastConnectA2DPGatePatched12_0[] = {
    0x31, 0xDB,
    0xEB, 0x25,
    0x48, 0x8D, 0x05, 0x00, 0x00, 0x00, 0x00,
    0x48, 0x8B, 0x18
};
static const uint8_t kFastConnectA2DPGateMask12_0[] = {
    0xFF, 0xFF,
    0xFF, 0xFF,
    0xFF, 0xFF, 0xFF, 0x00, 0x00, 0x00, 0x00,
    0xFF, 0xFF, 0xFF
};

// -btlfxadvsets (de BlueToolFixup-FixA2DP-BLE, zhuxi): conjuntos de anuncio LE de la especificacion
// (Bluetooth 5.0), escaneo y conexion extendidos con un THIRD_PARTY_DONGLE, para el descubrimiento de
// AirDrop/Continuity. Con el chipset 0 bluetoothd no activa la capacidad, el camino VSC alternativo
// tambien exige un chipset conocido y el anuncio LE nunca arranca ("Stack is not started").
// Hechos sobre el bluetoothd x86_64 de macOS 26.4.1 (25E253); solo se aplican en 26.4.x.
// Capacidad "BT Spec advertising sets" (vtable +0x9c0): mov rcx,[rax]; mov rdi,rax; call [rcx+0x9c0]; mov r14d,eax
static const uint8_t kSpecAdvSetsCapOriginal26[] = {
    0x48, 0x8B, 0x08,
    0x48, 0x89, 0xC7,
    0xFF, 0x91, 0xC0, 0x09, 0x00, 0x00,
    0x41, 0x89, 0xC6
};
// mov eax, 1 (no "mov al, 1": la instruccion siguiente copia todo eax) + nop
static const uint8_t kSpecAdvSetsCapPatched26[] = {
    0x48, 0x8B, 0x08,
    0x48, 0x89, 0xC7,
    0xB8, 0x01, 0x00, 0x00, 0x00, 0x90,
    0x41, 0x89, 0xC6
};
// Capacidad de escaneo extendido (vtable +0x9a8). Apple la activa junto con la anterior: una vez usados
// los comandos de anuncio extendidos, el controlador rechaza el escaneo LE clasico (Command Disallowed).
static const uint8_t kExtScanCapOriginal26[] = {
    0x48, 0x8B, 0x08,
    0x48, 0x89, 0xC7,
    0xFF, 0x91, 0xA8, 0x09, 0x00, 0x00,
    0x41, 0x89, 0xC6
};
// Mascara de eventos LE: con chipset 0 se escribe 0x1f (solo eventos clasicos) y un escaneo extendido no
// informa de nada. Se quita el cmove para usar la mascara completa, como cualquier chipset de Apple.
static const uint8_t kLeEventMaskOriginal26[] = {
    0x85, 0xC0,
    0x48, 0x8D, 0x05, 0xA0, 0xF2, 0x8F, 0x00,
    0x48, 0x8D, 0x15, 0xA1, 0xF2, 0x8F, 0x00,
    0x48, 0x0F, 0x44, 0xD0
};
static const uint8_t kLeEventMaskPatched26[] = {
    0x85, 0xC0,
    0x48, 0x8D, 0x05, 0xA0, 0xF2, 0x8F, 0x00,
    0x48, 0x8D, 0x15, 0xA1, 0xF2, 0x8F, 0x00,
    0x0F, 0x1F, 0x40, 0x00
};
// Con chipset <= 3 bluetoothd desactiva LE Set Advertising Set Random Address y luego activa conjuntos con
// direccion propia aleatoria, que el controlador rechaza (0x12). Solo se salta esa llamada (jmp +7).
static const uint8_t kAdvSetAddrOriginal26[] = {
    0x83, 0xB8, 0x34, 0x03, 0x00, 0x00, 0x03,
    0x77, 0x2A,
    0x31, 0xFF, 0xE8, 0xA2, 0x7D, 0xCE, 0xFF
};
static const uint8_t kAdvSetAddrPatched26[] = {
    0x83, 0xB8, 0x34, 0x03, 0x00, 0x00, 0x03,
    0xEB, 0x07,
    0x31, 0xFF, 0xE8, 0xA2, 0x7D, 0xCE, 0xFF
};
// LE Extended Create Connection: con el escaneo extendido el controlador rechaza LE Create Connection
// (0x200d) y bluetoothd acaba reiniciandose. Se pasa 1 al setter de gEnableExtendedCreateConnectionCommand.
static const uint8_t kExtCreateConnOriginal26[] = {
    0x0F, 0xB6, 0xBD, 0x5E, 0xFF, 0xFF, 0xFF,
    0xE8, 0x2F, 0xB0, 0xCF, 0xFF
};
static const uint8_t kExtCreateConnPatched26[] = {
    0xBF, 0x01, 0x00, 0x00, 0x00, 0x66, 0x90,
    0xE8, 0x2F, 0xB0, 0xCF, 0xFF
};
// bluetoothd solo reenvia la direccion aleatoria de un conjunto cuando cambia, pero el controlador Intel
// la olvida al reescribir los parametros del conjunto y cada activacion falla con 0x12. Se envia siempre.
static const uint8_t kAdvSetAddrResendOriginal26[] = {
    0x8B, 0x54, 0x3A, 0x03,
    0x33, 0x94, 0x08, 0x11, 0x0D, 0x00, 0x00,
    0x44, 0x09, 0xC2,
    0x0F, 0x84, 0x80, 0x00, 0x00, 0x00
};
static const uint8_t kAdvSetAddrResendPatched26[] = {
    0x8B, 0x54, 0x3A, 0x03,
    0x33, 0x94, 0x08, 0x11, 0x0D, 0x00, 0x00,
    0x44, 0x09, 0xC2,
    0x66, 0x0F, 0x1F, 0x44, 0x00, 0x00
};

static bool shouldPatchBoardId = false;
static bool shouldPatchAddress = false;
static bool shouldPatchNvramCheck = false;
static bool shouldPatchA2DPCheck = false;
static bool shouldPatchSpecAdvSets = false;

// Los parches advsets salen del bluetoothd de 26.4.1. La mayoria llevan desplazamientos relativos a rip y
// no coinciden en otra version, pero los dos de capacidad solo fijan un offset de vtable, que otras
// versiones usan para otros metodos: se aplicarian sin el resto, bluetoothd mezclaria comandos LE
// extendidos y clasicos y se reiniciaria cortando todas las conexiones.
static bool isVerifiedSpecAdvSetsBuild() {
    return getKernelVersion() == KernelVersion::Tahoe && getKernelMinorVersion() == 4;
}

static constexpr size_t kBoardIdSize = sizeof("Mac-F60DEB81FF30ACF6");
static constexpr size_t kBoardIdSizeLegacy = sizeof("Mac-F22586C8");

static const char boardIdsWithUSBBluetooth[][kBoardIdSize] = {
    "Mac-F60DEB81FF30ACF6", "Mac-9F18E312C5C2BF0B", "Mac-937CB26E2E02BB01", "Mac-E43C1C25D4880AD6",
    "Mac-06F11FD93F0323C5", "Mac-06F11F11946D27C5", "Mac-A369DDC4E67F1C45", "Mac-FFE5EF870D7BA81A",
    "Mac-DB15BD556843C820", "Mac-B809C3757DA9BB8D", "Mac-65CE76090165799A", "Mac-4B682C642B45593E",
    "Mac-77F17D7DA9285301", "Mac-BE088AF8C5EB4FA2"
};

static mach_vm_address_t orig_cs_validate {};

// cs_validate_page se ejecuta en cada pagein, asi que un parche se vuelve a aplicar cada vez que una pagina se
// desaloja y se relee. Cada parche cuenta cuantas veces se aplico y en cuantos sitios distintos del binario
// (offsets del archivo). "sites" es el numero a mirar: 1 para la puerta a2dpcheck y cada parche advsets; mas
// significa que el patron tambien toco codigo ajeno, 0 que no coincidio (otra version de macOS). Se publica
// en la propiedad btlfx-patched:  ioreg -r -c IntelBTUnified -d1 | grep btlfx-patched
// Cada sitio nuevo se registra una vez en el log; tras una actualizacion de macOS un patron que deja de
// coincidir desaparece del log en vez de fallar en silencio.
static constexpr size_t kMaxTrackedSites = 8;

struct PatchStat {
    const char *name;
    bool active;                                   // activo en este arranque (boot-args, version de macOS)
    volatile SInt32 applied;                       // sustituciones, incluidas paginas releidas
    volatile SInt32 sites;                         // offsets distintos, hasta kMaxTrackedSites
    volatile UInt64 siteOffsets[kMaxTrackedSites]; // offset + 1, 0 = libre
    volatile bool moreSites;                       // hay mas sitios de los que se guardan
};

enum PatchId : size_t {
    PatchSkipUpdate,
    PatchBlueToolBid,
    PatchVendor,
    PatchChipset,
    PatchChipset13,
    PatchChipset15,
    PatchNvram,
    PatchBtdBid,
    PatchAddress,
    PatchA2DPGate,
    PatchSpecAdvSetsCap,
    PatchExtScanCap,
    PatchLeEventMask,
    PatchAdvSetAddr,
    PatchExtCreateConn,
    PatchAdvSetAddrResend,
    PatchCount
};

static PatchStat patchStats[PatchCount] = {
    { "BlueTool skip firmware auto-update" },
    { "BlueTool board-id" },
    { "vendor check" },
    { "chipset range check" },
    { "chipset range check (13.3)" },
    { "chipset range check (15.4)" },
    { "internal controller NVRAM check" },
    { "board-id" },
    { "same-address check" },
    { "a2dpcheck fast-connect gate" },
    { "advsets BT Spec advertising sets capability" },
    { "advsets extended scanning capability" },
    { "advsets LE event mask" },
    { "advsets advertising set random address" },
    { "advsets extended create connection" },
    { "advsets advertising set address resend" },
};

// Publicar propiedades reserva memoria y toma locks del registro, cosa que no se puede hacer dentro de
// cs_validate_page (camino de fallo de pagina): ahi solo se cuentan y se encola esta llamada.
static thread_call_t patchStatsCall {nullptr};

static void updatePatchStats(thread_call_param_t, thread_call_param_t) {
    IOService *service = ADDPR(selfInstance);
    if (!service) {
        // El servicio del plugin aun no ha arrancado: reintentar en un segundo
        uint64_t deadline;
        clock_interval_to_deadline(1, kSecondScale, &deadline);
        thread_call_enter_delayed(patchStatsCall, deadline);
        return;
    }
    OSDictionary *all = OSDictionary::withCapacity(PatchCount);
    if (!all)
        return;
    for (const PatchStat &stat : patchStats) {
        if (!stat.active)
            continue;
        OSDictionary *entry = OSDictionary::withCapacity(3);
        OSNumber *applied = OSNumber::withNumber(static_cast<UInt32>(stat.applied), 32);
        OSNumber *sites = OSNumber::withNumber(static_cast<UInt32>(stat.sites), 32);
        if (entry && applied && sites) {
            entry->setObject("applied", applied);
            entry->setObject("sites", sites);
            if (stat.moreSites)
                entry->setObject("more-sites", kOSBooleanTrue);
            all->setObject(stat.name, entry);
        }
        OSSafeReleaseNULL(applied);
        OSSafeReleaseNULL(sites);
        OSSafeReleaseNULL(entry);
    }
    service->setProperty("btlfx-patched", all);
    all->release();
}

// Devuelve true si el offset no se habia visto
static bool recordSite(PatchStat &stat, UInt64 fileOffset) {
    const UInt64 key = fileOffset + 1;
    for (size_t i = 0; i < kMaxTrackedSites; i++) {
        UInt64 current = stat.siteOffsets[i];
        if (current == key)
            return false;
        if (current == 0) {
            if (OSCompareAndSwap64(0, key, &stat.siteOffsets[i])) {
                OSIncrementAtomic(&stat.sites);
                return true;
            }
            // Otra CPU ocupo el hueco primero; puede haber guardado este mismo offset
            if (stat.siteOffsets[i] == key)
                return false;
        }
    }
    bool first = !stat.moreSites;
    stat.moreSites = true;
    return first;
}

// Sustituye cada coincidencia de la pagina por separado para registrar cada sitio. Las mascaras, si las hay,
// miden findSize; replaceSize solo puede diferir de findSize sin mascaras. Sin replaceMask los bytes
// enmascarados de find (p. ej. un desplazamiento de call) se sobrescribirian con los de replace.
static bool applyPatch(PatchId id, const void *data, memory_object_offset_t pageOffset, const char *path,
                       const void *find, size_t findSize, const void *findMask,
                       const void *replace, size_t replaceSize, const void *replaceMask) {
    PatchStat &stat = patchStats[id];
    auto page = static_cast<uint8_t *>(const_cast<void *>(data));
    size_t applied = 0;
    size_t offset = 0;
    while (offset + findSize <= PAGE_SIZE) {
        size_t found = offset;
        if (!KernelPatcher::findPattern(find, findMask, findSize, page, PAGE_SIZE, &found))
            break;
        if (!KernelPatcher::findAndReplaceWithMask(page + found, findSize, find, findSize, findMask, findMask ? findSize : 0,
                                                   replace, replaceSize, replaceMask, replaceMask ? findSize : 0, 1, 0))
            break;
        applied++;
        const UInt64 fileOffset = static_cast<UInt64>(pageOffset) + found;
        if (recordSite(stat, fileOffset))
            SYSLOG(MODULE_BTLFX, "patched %s: %s at 0x%llx", path, stat.name, (unsigned long long)fileOffset);
        offset = found + findSize;
    }
    if (applied) {
        OSAddAtomic(static_cast<SInt32>(applied), &stat.applied);
        // Si ya esta encolada no se encola dos veces
        if (patchStatsCall)
            thread_call_enter(patchStatsCall);
    }
    return applied != 0;
}

template <size_t findSize, size_t replaceSize>
static inline bool applyPatch(PatchId id, const void *data, memory_object_offset_t pageOffset, const char *path,
                              const uint8_t (&find)[findSize], const uint8_t (&replace)[replaceSize]) {
    return applyPatch(id, data, pageOffset, path, find, findSize, nullptr, replace, replaceSize, nullptr);
}

// La misma mascara para buscar y para sustituir: los bytes enmascarados se conservan.
template <size_t size>
static inline bool applyPatchWithMask(PatchId id, const void *data, memory_object_offset_t pageOffset, const char *path,
                                      const uint8_t (&find)[size], const uint8_t (&mask)[size], const uint8_t (&replace)[size]) {
    return applyPatch(id, data, pageOffset, path, find, size, mask, replace, size, mask);
}

#pragma mark - Paginas parcheadas y bloques comprimidos de APFS

// Los parches se escriben en la pagina de la cache del archivo (UBC), no en una copia privada del
// proceso. BlueTool y bluetoothd estan comprimidos en el volumen de sistema sellado, en bloques de
// 64 KB, y APFS verifica el hash de un bloque cuando carga cualquier pagina suya. Si la pagina
// parcheada sigue en memoria y una vecina del mismo bloque fue desalojada, APFS ve un bloque que no
// cuadra con el hash ("compressed data hash mismatch"): la carga falla, bluetoothd muere con SIGBUS
// y launchd lo reinicia en bucle (el Bluetooth se enciende y apaga solo) hasta que la pagina
// parcheada tambien sale de memoria. Visto en macOS 26.7.2 y 26.7.3; afecta igual a BlueToolFixup.
//
// Remedio 1 (desalojo): antes de cada pagein de esos binarios se desalojan las paginas parcheadas
// del mismo bloque. APFS lee entonces el bloque original, y la pagina parcheada, cuando se vuelva a
// usar, se carga de nuevo y pasa otra vez por cs_validate_page, que la vuelve a parchear.
//
// Problema 2 (revalidacion, ForbiddenItlwm #62): macOS tambien puede volver a validar una pagina
// que sigue en memoria con los parches puestos. Validar esos bytes contra la firma no cuadra, la
// pagina queda marcada como tainted y el sistema mata a bluetoothd ("Code Signature Invalid").
//
// Remedio 2 (revalidacion): de cada pagina parcheada se guardan los bytes originales y los
// parcheados. Si llega a validacion una pagina registrada cuyo contenido es exactamente el
// parcheado, se le devuelven los bytes originales, se valida y despues el paso normal de parches la
// vuelve a parchear (los patrones originales estan otra vez). Se hace con un lock que se mantiene
// durante la validacion, por eso es un mutex y no un spinlock.

static constexpr off_t kCompressionChunk = 0x10000;
static constexpr size_t kMaxPatchedPages = 32;

struct PatchedPage {
    vnode_t vp;
    uint32_t vid;
    off_t offset;
    uint8_t *original;  // bytes antes de que ningun hook de la cadena la tocara
    uint8_t *patched;   // bytes tal como los dejaron nuestros parches
};

static PatchedPage patchedPages[kMaxPatchedPages];
static size_t patchedPageCount = 0;
static size_t patchedPageNext = 0;
static IOLock *patchedPagesLock = nullptr;  // nullptr = tabla inactiva
static uint8_t *patchedPagesBlock = nullptr;
static constexpr size_t kPatchedPagesBlockSize = kMaxPatchedPages * 2 * PAGE_SIZE + PAGE_SIZE;
static uint8_t *scratchPage = nullptr;      // ultimo PAGE_SIZE del bloque, compartido (se usa con el lock)
static bool evictEnabled = false;
static bool revalidateEnabled = false;
static bool evictionLogged = false;
static bool revalidationLogged = false;

// Contadores publicados en el registro (solo desde publishCall, nunca desde los hooks).
static uint32_t evictionCount = 0;
static uint32_t revalidationCount = 0;
static uint32_t revalidationFailureCount = 0;
static thread_call_t publishCall = nullptr;

using t_ubc_msync = errno_t (*)(vnode_t, off_t, off_t, off_t *, int);
using t_vnode_vid = uint32_t (*)(vnode_t);
static t_ubc_msync ubcMsync = nullptr;
static t_vnode_vid vnodeVid = nullptr;
static mach_vm_address_t orig_vnode_pagein {};

static void publishCounters(thread_call_param_t, thread_call_param_t) {
    auto self = ADDPR(selfInstance);
    if (self == nullptr)
        return;
    self->setProperty("PatchedPages", (unsigned long long)__atomic_load_n(&patchedPageCount, __ATOMIC_RELAXED), 32);
    self->setProperty("Evictions", (unsigned long long)__atomic_load_n(&evictionCount, __ATOMIC_RELAXED), 32);
    self->setProperty("Revalidations", (unsigned long long)__atomic_load_n(&revalidationCount, __ATOMIC_RELAXED), 32);
    self->setProperty("RevalidationFailures", (unsigned long long)__atomic_load_n(&revalidationFailureCount, __ATOMIC_RELAXED), 32);
}

static void releasePatchedTable() {
    if (patchedPagesLock != nullptr) {
        IOLockFree(patchedPagesLock);
        patchedPagesLock = nullptr;
    }
    if (patchedPagesBlock != nullptr) {
        IOFree(patchedPagesBlock, kPatchedPagesBlockSize);
        patchedPagesBlock = nullptr;
        scratchPage = nullptr;
    }
    if (publishCall != nullptr) {
        thread_call_free(publishCall);
        publishCall = nullptr;
    }
}

// Con patchedPagesLock cogido. Devuelve true si la entrada es nueva o sustituye a otra.
static bool rememberPatchedPage(vnode_t vp, uint32_t vid, off_t offset, const uint8_t *original, const uint8_t *patched) {
    size_t count = __atomic_load_n(&patchedPageCount, __ATOMIC_RELAXED);
    size_t slot = count;
    for (size_t i = 0; i < count; i++) {
        if (patchedPages[i].vp == vp && patchedPages[i].offset == offset) {
            slot = i;
            break;
        }
    }
    bool fresh = false;
    if (slot == count) {
        fresh = true;
        if (count < kMaxPatchedPages) {
            __atomic_store_n(&patchedPageCount, count + 1, __ATOMIC_RELEASE);
        } else {
            slot = patchedPageNext;
            patchedPageNext = (patchedPageNext + 1) % kMaxPatchedPages;
        }
    }
    patchedPages[slot].vid = vid;
    patchedPages[slot].offset = offset;
    memcpy(patchedPages[slot].original, original, PAGE_SIZE);
    memcpy(patchedPages[slot].patched, patched, PAGE_SIZE);
    __atomic_store_n(&patchedPages[slot].vp, vp, __ATOMIC_RELEASE);
    return fresh;
}

// Llamado al principio de cada vnode_pagein del sistema: tiene que ser barato cuando el vnode no es
// uno de los parcheados (solo comparaciones de punteros, sin lock).
static void evictPatchedNeighbours(vnode_t vp, off_t start, off_t size) {
    size_t count = __atomic_load_n(&patchedPageCount, __ATOMIC_ACQUIRE);
    bool known = false;
    for (size_t i = 0; i < count && !known; i++)
        known = __atomic_load_n(&patchedPages[i].vp, __ATOMIC_RELAXED) == vp;
    if (!known)
        return;

    off_t end = start + size;
    off_t chunkStart = start & ~(kCompressionChunk - 1);
    off_t chunkEnd = (end + kCompressionChunk - 1) & ~(kCompressionChunk - 1);
    uint32_t vid = vnodeVid(vp);
    off_t victims[kMaxPatchedPages];
    size_t victimCount = 0;

    // ubc_msync nunca se llama con el lock cogido: se copian las victimas, se suelta y se desaloja.
    IOLockLock(patchedPagesLock);
    for (size_t i = 0; i < patchedPageCount; i++) {
        auto &page = patchedPages[i];
        // Las paginas del propio rango estan ausentes (son las que se cargan) y alguna esta marcada
        // como ocupada por este mismo fallo de pagina: no se tocan.
        if (page.vp == vp && page.vid == vid && page.offset >= chunkStart && page.offset < chunkEnd &&
            (page.offset < start || page.offset >= end))
            victims[victimCount++] = page.offset;
    }
    IOLockUnlock(patchedPagesLock);

    for (size_t i = 0; i < victimCount; i++) {
        errno_t err = ubcMsync(vp, victims[i], victims[i] + PAGE_SIZE, nullptr, UBC_INVALIDATE);
        __atomic_fetch_add(&evictionCount, 1, __ATOMIC_RELAXED);
        if (!__atomic_exchange_n(&evictionLogged, true, __ATOMIC_RELAXED))
            SYSLOG(MODULE_BTLFX, "evicting patched page 0x%llx before pagein 0x%llx+0x%llx (err %d); further evictions are not logged",
                   (unsigned long long)victims[i], (unsigned long long)start, (unsigned long long)size, err);
        DBGLOG(MODULE_BTLFX, "evicted patched page 0x%llx before pagein 0x%llx+0x%llx (err %d)",
               (unsigned long long)victims[i], (unsigned long long)start, (unsigned long long)size, err);
    }
    if (victimCount != 0 && publishCall != nullptr)
        thread_call_enter(publishCall);
}

static int patched_vnode_pagein(vnode_t vp, upl_t upl, upl_offset_t upl_offset, vm_object_offset_t f_offset, upl_size_t size, int flags, int *errorp) {
    if (__atomic_load_n(&patchedPageCount, __ATOMIC_RELAXED) != 0)
        evictPatchedNeighbours(vp, (off_t)f_offset, (off_t)size);
    return FunctionCast(patched_vnode_pagein, orig_vnode_pagein)(vp, upl, upl_offset, f_offset, size, flags, errorp);
}

// Aplica los parches de BlueTool (blueTool) o bluetoothd; devuelve si alguno coincidio.
static bool applyPatches(bool blueTool, const void *data, memory_object_offset_t page_offset, const char *path) {
    bool patched = false;
    if (blueTool) {
        patched |= applyPatch(PatchSkipUpdate, data, page_offset, path, kSkipUpdateFilePathOriginal, kSkipUpdateFilePathPatched);
        if (shouldPatchBoardId)
            patched |= applyPatch(PatchBlueToolBid, data, page_offset, path, boardIdsWithUSBBluetooth[0], kBoardIdSize, nullptr,
                                  BaseDeviceInfo::get().boardIdentifier, kBoardIdSize, nullptr);
    } else {
        patched |= applyPatch(PatchVendor, data, page_offset, path, kVendorCheckOriginal, kVendorCheckPatched);
        patched |= applyPatch(PatchChipset, data, page_offset, path, kBadChipsetCheckOriginal, kBadChipsetCheckPatched);
        if (patchStats[PatchChipset13].active)
            patched |= applyPatch(PatchChipset13, data, page_offset, path, kBadChipsetCheckOriginal13_3, kBadChipsetCheckPatched13_3);
        if (patchStats[PatchChipset15].active)
            patched |= applyPatch(PatchChipset15, data, page_offset, path, kBadChipsetCheckOriginal15_4, kBadChipsetCheckPatched15_4);
        // Todo el patron se sustituye por NOP, incluidos los saltos enmascarados: sin replaceMask.
        if (shouldPatchNvramCheck)
            patched |= applyPatch(PatchNvram, data, page_offset, path, kSkipInternalControllerNVRAMCheck13_3, sizeof(kSkipInternalControllerNVRAMCheck13_3),
                                  kSkipInternalControllerNVRAMCheckMask13_3, kSkipInternalControllerNVRAMCheckPatched13_3,
                                  sizeof(kSkipInternalControllerNVRAMCheckPatched13_3), nullptr);
        if (shouldPatchBoardId)
            patched |= applyPatch(PatchBtdBid, data, page_offset, path, boardIdsWithUSBBluetooth[0], kBoardIdSize, nullptr,
                                  BaseDeviceInfo::get().boardIdentifier, kBoardIdSize, nullptr);
        // El desplazamiento del call se conserva (antes se escribia 00 00 00 00 encima).
        if (shouldPatchAddress)
            patched |= applyPatchWithMask(PatchAddress, data, page_offset, path, kSkipAddressCheckOriginal, kSkipAddressCheckMask, kSkipAddressCheckPatched);
        if (shouldPatchA2DPCheck) {
            if (getKernelVersion() >= KernelVersion::Sonoma)
                patched |= applyPatchWithMask(PatchA2DPGate, data, page_offset, path, kFastConnectA2DPGateOriginal14_0,
                                              kFastConnectA2DPGateMask14_0, kFastConnectA2DPGatePatched14_0);
            else
                patched |= applyPatchWithMask(PatchA2DPGate, data, page_offset, path, kFastConnectA2DPGateOriginal12_0,
                                              kFastConnectA2DPGateMask12_0, kFastConnectA2DPGatePatched12_0);
        }
        if (shouldPatchSpecAdvSets) {
            patched |= applyPatch(PatchSpecAdvSetsCap, data, page_offset, path, kSpecAdvSetsCapOriginal26, kSpecAdvSetsCapPatched26);
            patched |= applyPatch(PatchExtScanCap, data, page_offset, path, kExtScanCapOriginal26, kSpecAdvSetsCapPatched26);
            patched |= applyPatch(PatchLeEventMask, data, page_offset, path, kLeEventMaskOriginal26, kLeEventMaskPatched26);
            patched |= applyPatch(PatchAdvSetAddr, data, page_offset, path, kAdvSetAddrOriginal26, kAdvSetAddrPatched26);
            patched |= applyPatch(PatchExtCreateConn, data, page_offset, path, kExtCreateConnOriginal26, kExtCreateConnPatched26);
            patched |= applyPatch(PatchAdvSetAddrResend, data, page_offset, path, kAdvSetAddrResendOriginal26, kAdvSetAddrResendPatched26);
        }
    }
    return patched;
}

static void patched_cs_validate_page(vnode_t vp, memory_object_t pager, memory_object_offset_t page_offset, const void *data, int *validated_p, int *tainted_p, int *nx_p) {
    if (data == nullptr) {
        FunctionCast(patched_cs_validate_page, orig_cs_validate)(vp, pager, page_offset, data, validated_p, tainted_p, nx_p);
        return;
    }
    char path[PATH_MAX];
    int pathlen = PATH_MAX;
    static constexpr size_t dirLength = sizeof("/usr/sbin/")-1;
    bool blueTool = false;
    bool target = false;
    if (vn_getpath(vp, path, &pathlen) == 0 && UNLIKELY(strncmp(path, "/usr/sbin/", dirLength) == 0)) {
        blueTool = strcmp(path + dirLength, "BlueTool") == 0;
        target = blueTool || strcmp(path + dirLength, "bluetoothd") == 0;
    }
    if (!target) {
        FunctionCast(patched_cs_validate_page, orig_cs_validate)(vp, pager, page_offset, data, validated_p, tainted_p, nx_p);
        return;
    }

    IOLock *lock = patchedPagesLock;
    if (lock == nullptr) {
        // Tabla inactiva: validar y parchear, como antes de la proteccion.
        FunctionCast(patched_cs_validate_page, orig_cs_validate)(vp, pager, page_offset, data, validated_p, tainted_p, nx_p);
        applyPatches(blueTool, data, page_offset, path);
        return;
    }

    bool again = false, failed = false, registered = false;
    IOLockLock(lock);
    uint32_t vid = vnodeVid(vp);
    if (revalidateEnabled) {
        size_t count = __atomic_load_n(&patchedPageCount, __ATOMIC_RELAXED);
        for (size_t i = 0; i < count; i++) {
            auto &rec = patchedPages[i];
            if (rec.vp == vp && rec.vid == vid && rec.offset == (off_t)page_offset && memcmp(data, rec.patched, PAGE_SIZE) == 0) {
                memcpy(const_cast<void *>(data), rec.original, PAGE_SIZE);
                again = true;
                break;
            }
        }
    }
    memcpy(scratchPage, data, PAGE_SIZE);

    FunctionCast(patched_cs_validate_page, orig_cs_validate)(vp, pager, page_offset, data, validated_p, tainted_p, nx_p);
    bool patched = applyPatches(blueTool, data, page_offset, path);

    if (again) {
        __atomic_fetch_add(&revalidationCount, 1, __ATOMIC_RELAXED);
        failed = !(validated_p && *validated_p) || (tainted_p && *tainted_p);
        if (failed)
            __atomic_fetch_add(&revalidationFailureCount, 1, __ATOMIC_RELAXED);
    }
    if (patched)
        registered = rememberPatchedPage(vp, vid, (off_t)page_offset, scratchPage, static_cast<const uint8_t *>(data));
    IOLockUnlock(lock);

    if (again && !__atomic_exchange_n(&revalidationLogged, true, __ATOMIC_RELAXED))
        SYSLOG(MODULE_BTLFX, "page 0x%llx of %s was validated again with the patches applied; it was checked with its original bytes (%s); further revalidations are not logged",
               (unsigned long long)page_offset, path, failed ? "validation FAILED" : "validation ok");
    if ((again || registered) && publishCall != nullptr)
        thread_call_enter(publishCall);
}

static void processPatcher(KernelPatcher &patcher) {
    if (getKernelVersion() >= KernelVersion::Sonoma) {
        shouldPatchBoardId = checkKernelArgument("-btlfxboardid");
    } else {
        auto boardId = BaseDeviceInfo::get().boardIdentifier;
        auto boardIdSize = strlen(boardId) + 1;
        shouldPatchBoardId = boardIdSize == kBoardIdSize || boardIdSize == kBoardIdSizeLegacy;
        if (shouldPatchBoardId)
            for (size_t i = 0; i < arrsize(boardIdsWithUSBBluetooth); i++)
                if (strcmp(boardIdsWithUSBBluetooth[i], boardId) == 0) {
                    shouldPatchBoardId = false;
                    break;
                }
    }
    // 12.4 Beta 3+, XNU 21.5
    if ((getKernelVersion() == KernelVersion::Monterey && getKernelMinorVersion() >= 5) || getKernelVersion() > KernelVersion::Monterey)
        shouldPatchAddress = checkKernelArgument("-btlfxallowanyaddr");
    if (getKernelVersion() <= KernelVersion::Sonoma)
        shouldPatchNvramCheck = checkKernelArgument("-btlfxnvramcheck");
    shouldPatchA2DPCheck = checkKernelArgument("-btlfxa2dpcheck");
    shouldPatchSpecAdvSets = checkKernelArgument("-btlfxadvsets");
    if (shouldPatchSpecAdvSets && !isVerifiedSpecAdvSetsBuild() && !checkKernelArgument("-btlfxadvsetsforce")) {
        SYSLOG(MODULE_BTLFX, "[advsets] made for macOS 26.4.x only, not applied on Darwin %d.%d (-btlfxadvsetsforce overrides)",
               getKernelVersion(), getKernelMinorVersion());
        shouldPatchSpecAdvSets = false;
    }
    if (shouldPatchSpecAdvSets)
        SYSLOG(MODULE_BTLFX, "[advsets] BT Spec LE advertising sets for third-party controllers enabled");
    if (shouldPatchA2DPCheck)
        SYSLOG(MODULE_BTLFX, "[a2dpcheck] bluetoothd Read Clock workaround enabled (fast-connect A2DP bypass)");
    // Solo los parches de este arranque aparecen en btlfx-patched
    patchStats[PatchSkipUpdate].active = true;
    patchStats[PatchBlueToolBid].active = shouldPatchBoardId;
    patchStats[PatchVendor].active = true;
    patchStats[PatchChipset].active = true;
    patchStats[PatchChipset13].active = getKernelVersion() >= KernelVersion::Ventura && getKernelVersion() < KernelVersion::Sequoia;
    patchStats[PatchChipset15].active = getKernelVersion() >= KernelVersion::Sequoia;
    patchStats[PatchNvram].active = shouldPatchNvramCheck;
    patchStats[PatchBtdBid].active = shouldPatchBoardId;
    patchStats[PatchAddress].active = shouldPatchAddress;
    patchStats[PatchA2DPGate].active = shouldPatchA2DPCheck;
    for (size_t i = PatchSpecAdvSetsCap; i <= PatchAdvSetAddrResend; i++)
        patchStats[i].active = shouldPatchSpecAdvSets;
    patchStatsCall = thread_call_allocate(updatePatchStats, nullptr);
    // Antes que cs_validate_page: si esto falla no se registra ninguna pagina y todo sigue como antes.
    evictEnabled = !checkKernelArgument("-ibtnoevict");
    revalidateEnabled = !checkKernelArgument("-ibtnorevalidate");
    if (!evictEnabled)
        SYSLOG(MODULE_BTLFX, "-ibtnoevict: patched pages are not evicted before pagein");
    if (!revalidateEnabled)
        SYSLOG(MODULE_BTLFX, "-ibtnorevalidate: patched pages are not checked with their original bytes on revalidation");

    vnodeVid = reinterpret_cast<t_vnode_vid>(patcher.solveSymbol(KernelPatcher::KernelID, "_vnode_vid"));
    if (vnodeVid == nullptr)
        patcher.clearError();
    if (evictEnabled) {
        ubcMsync = reinterpret_cast<t_ubc_msync>(patcher.solveSymbol(KernelPatcher::KernelID, "_ubc_msync"));
        if (ubcMsync == nullptr) {
            patcher.clearError();
            SYSLOG(MODULE_BTLFX, "failed to resolve ubc_msync, patched pages will not be evicted");
            evictEnabled = false;
        }
    }
    if (vnodeVid == nullptr) {
        SYSLOG(MODULE_BTLFX, "failed to resolve vnode_vid, patched pages will not be evicted nor revalidated");
        evictEnabled = revalidateEnabled = false;
    }

    if (evictEnabled || revalidateEnabled) {
        patchedPagesLock = IOLockAlloc();
        patchedPagesBlock = static_cast<uint8_t *>(IOMalloc(kPatchedPagesBlockSize));
        if (patchedPagesLock == nullptr || patchedPagesBlock == nullptr) {
            SYSLOG(MODULE_BTLFX, "failed to allocate the patched pages table, patched pages will not be evicted nor revalidated");
            releasePatchedTable();
            evictEnabled = revalidateEnabled = false;
        } else {
            bzero(patchedPagesBlock, kPatchedPagesBlockSize);
            for (size_t i = 0; i < kMaxPatchedPages; i++) {
                patchedPages[i].original = patchedPagesBlock + (2 * i) * PAGE_SIZE;
                patchedPages[i].patched = patchedPagesBlock + (2 * i + 1) * PAGE_SIZE;
            }
            scratchPage = patchedPagesBlock + kMaxPatchedPages * 2 * PAGE_SIZE;
            publishCall = thread_call_allocate(publishCounters, nullptr);
            if (publishCall == nullptr)
                SYSLOG(MODULE_BTLFX, "failed to allocate the counters thread call, counters will not be published");
        }
    }
    if (evictEnabled) {
        KernelPatcher::RouteRequest pageinRoute("_vnode_pagein", patched_vnode_pagein, orig_vnode_pagein);
        if (!patcher.routeMultipleLong(KernelPatcher::KernelID, &pageinRoute, 1)) {
            SYSLOG(MODULE_BTLFX, "failed to route vnode_pagein, patched pages will not be evicted");
            patcher.clearError();
            evictEnabled = false;
            if (!revalidateEnabled)
                releasePatchedTable();
        }
    }
    SYSLOG(MODULE_BTLFX, "patched page protections: eviction=%d revalidation=%d", evictEnabled, revalidateEnabled);

    KernelPatcher::RouteRequest csRoute("_cs_validate_page", patched_cs_validate_page, orig_cs_validate);
    if (!patcher.routeMultipleLong(KernelPatcher::KernelID, &csRoute, 1))
        SYSLOG(MODULE_BTLFX, "failed to route cs validation pages");
}

#pragma mark - Lilu
// Independent Lilu patch controls; the firmware IOKit driver is separate.
static void pluginStart() {
    const bool disableIntelPatch = checkKernelArgument("-ibtupatchoff");
    const bool disableBlueTool = checkKernelArgument("-ibtubluetooloff");
    SYSLOG("ibt", "start (IntelBTPatcher=%d BlueToolFixup=%d)", !disableIntelPatch, !disableBlueTool);
    if (!disableIntelPatch) {
        lilu.onKextLoadForce(&kextIOUSBHost, 1,
            [](void *, KernelPatcher &patcher, size_t index, mach_vm_address_t address, size_t size) {
                processUSBHost(patcher, index, address, size);
            });
    }
    if (!disableBlueTool) {
        lilu.onPatcherLoadForce([](void *, KernelPatcher &patcher) {
            processPatcher(patcher);
        });
    }
}



// Argumentos de arranque. Se aceptan tambien los de los kexts originales.
static const char *bootargOff[] { "-ibtoff", "-ibtcompatoff", "-btlfxoff" };
static const char *bootargDebug[] { "-ibtdbg", "-ibtcompatdbg", "-btlfxdbg" };
static const char *bootargBeta[] { "-ibtbeta", "-ibtcompatbeta", "-btlfxbeta" };

PluginConfiguration ADDPR(config) {
    xStringify(PRODUCT_NAME),
    parseModuleVersion(xStringify(MODULE_VERSION)),
    LiluAPI::AllowNormal | LiluAPI::AllowInstallerRecovery | LiluAPI::AllowSafeMode,
    bootargOff,
    arrsize(bootargOff),
    bootargDebug,
    arrsize(bootargDebug),
    bootargBeta,
    arrsize(bootargBeta),
    KernelVersion::Monterey,
    KernelVersion::Tahoe,
    pluginStart
};
