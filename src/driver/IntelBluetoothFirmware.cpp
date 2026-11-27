//
//  IntelBluetoothFirmware.cpp
//  IntelBluetoothFirmware
//
//  Created by zxystd on 2019/11/17.
//  Copyright © 2019 zxystd. All rights reserved.
//

#include "BtIntel.h"

#include "IntelBluetoothFirmware.hpp"
#include <libkern/libkern.h>
#include <libkern/OSKextLib.h>
#include <libkern/version.h>
#include <libkern/OSTypes.h>
#include <IOKit/usb/StandardUSB.h>
#include "Hci.h"
#include "linux.h"
#include "Log.h"
#include "Devices.h"
#include <kern/thread.h>

void invalidateIntelEvents(IOUSBHostDevice *, bool);
#include <IOKit/IOMessage.h>
#include <IOKit/pwr_mgt/RootDomain.h>

#include "IntelBluetoothOpsGen1.hpp"
#include "IntelBluetoothOpsGen2.hpp"
#include "IntelBluetoothOpsGen3.hpp"

#define super IOService
OSDefineMetaClassAndStructors(IntelBluetoothFirmware, IOService)

//com.apple.iokit.IOBluetoothHostControllerUSBTransport

enum { kMyOffPowerState = 0, kMyOnPowerState = 1 };

#define kIOPMPowerOff 0

static IOPMPowerState myTwoStates[2] =
{
    {1, kIOPMPowerOff, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0},
    // inputPowerRequirement kIOPMLowPower (antes kIOPMPowerOn): un hijo de energia que exige kIOPMPowerOn
    // desactiva la suspension por inactividad del IOUSBHostDevice (IOUSBHostFamily.h), y el controlador
    // nunca se suspendia: el paquete de la CPU no bajaba de PC3.
    {1, kIOPMPowerOn, kIOPMPowerOn, kIOPMLowPower, 0, 0, 0, 0, 0, 0, 0, 0}
};

static IOReturn capabilityChanged(void *target, void *, UInt32 message, IOService *, void *arg, vm_size_t)
{
    if (message == kIOMessageSystemCapabilityChange && arg) {
        const auto *change = static_cast<IOPMSystemCapabilityChangeParameters *>(arg);
        if ((change->changeFlags & kIOPMSystemCapabilityWillChange) &&
            !(change->toCapabilities & kIOPMSystemCapabilityGraphics))
            static_cast<IntelBluetoothFirmware *>(target)->updateCapabilities(change->toCapabilities);
        if (change->changeFlags & kIOPMSystemCapabilityDidChange) {
            auto service = static_cast<IntelBluetoothFirmware *>(target);
            service->updateCapabilities(change->toCapabilities);
            const char *phase = "Sleep";
            if (change->toCapabilities & kIOPMSystemCapabilityCPU)
                phase = change->toCapabilities & kIOPMSystemCapabilityGraphics ? "FullWake" : "DarkWake";
            service->setProperty("IntelBTSystemWakeState", phase);
        }
    }
    return kIOReturnSuccess;
}

bool IntelBluetoothFirmware::init(OSDictionary *dictionary)
{
    XYLog("Driver init()\n");
    if (!super::init(dictionary)) return false;
    stateLock = IOLockAlloc();
    return stateLock != nullptr;
}

void IntelBluetoothFirmware::free() {
    XYLog("Driver free()\n");
    if (stateLock) IOLockFree(stateLock);
    super::free();
}

// Camino de error comun de start(): IOKit solo llama a stop() si start() tuvo exito,
// asi que aqui hay que deshacer PMinit y cerrar el dispositivo nosotros.
bool IntelBluetoothFirmware::fail()
{
    invalidateIntelEvents(m_pDevice, true);
    cleanUp();
    if (m_pmStarted) {
        PMstop();
        m_pmStarted = false;
    }
    return false;
}

bool IntelBluetoothFirmware::start(IOService *provider)
{
    XYLog("Driver Start()\n");
    char fwName[64];
    m_pDevice = OSDynamicCast(IOUSBHostDevice, provider);
    if (m_pDevice == NULL) {
        XYLog("Driver Start fail, not usb device\n");
        return false;
    }
    m_pDevice->setProperty("FirmwareLoaded", false);
    m_pDevice->removeProperty("IntelBTRandomAddressSent");
    PMinit();
    m_pmStarted = true;
    registerPowerDriver(this, myTwoStates, 2);
    provider->joinPMtree(this);
    makeUsable();
    
    if (!super::start(provider))
        return fail();
    
    if (!m_pDevice->open(this)) {
        XYLog("start fail, can not open device\n");
        return fail();
    }
    if (currentType == kTypeGen1) {
        m_pBTIntel = new IntelBluetoothOpsGen1();
    } else {
        m_pBTIntel = new IntelBluetoothOpsGen3();
    }
    if (!m_pBTIntel || !m_pBTIntel->initWithDevice(this, m_pDevice)) {
        XYLog("start fail, can not init device\n");
        return fail();
    }
    XYLog("BT init succeed\n");
    if (!m_pBTIntel->setup()) {
        m_pDevice->setProperty("FirmwareLoaded", false);
        return fail();
    }
    if (currentType == kTypeGen1) {
        IntelVersion baseline {};
        if (!m_pBTIntel->readVersion(&baseline) || baseline.hw_platform != 0x37)
            return fail();
        gen1Baseline = baseline;
    }
    m_pBTIntel->getFirmwareName(fwName, sizeof(fwName));
    // Close the firmware pipes and the device before allowing the host to submit its
    // first command: FirmwareLoaded is what lets the HCI hook pass host commands.
    IOUSBHostDevice *dev = m_pDevice;
    cleanUp();
    IOLockLock(stateLock);
    started = true;
    publishReg(dev, !needsVerify && !terminating, fwName);
    scheduleVerification(dev);
    IOLockUnlock(stateLock);
    wakeNotifier = registerPrioritySleepWakeInterest(capabilityChanged, this);
    return true;
}

void IntelBluetoothFirmware::publishReg(IOUSBHostDevice *dev, bool isSucceed, const char *fwName)
{
    // Tras un reinicio sin cortar la alimentacion el chip conserva el firmware y no se descarga
    // nada: el nombre queda vacio.
    if (isSucceed)
        setProperty("fw_name", fwName[0] ? fwName : "(already running)");
    // Monterey+
    if (version_major >= 21)
        dev->setName("Bluetooth USB Host Controller");
    dev->setProperty("FirmwareLoaded", isSucceed);
}

void IntelBluetoothFirmware::cleanUp()
{
    XYLog("Clean up...\n");
    OSSafeReleaseNULL(m_pBTIntel);
    if (m_pDevice) {
        if (m_pDevice->isOpen(this)) {
            m_pDevice->close(this);
        }
        m_pDevice = NULL;
    }
}

struct IntelBluetoothFirmware::WakeJob {
    IntelBluetoothFirmware *service;
    IOUSBHostDevice *dev;
    uint64_t generation;
};

// Called with stateLock held. USB transactions must run outside PM and port workloops.
void IntelBluetoothFirmware::scheduleVerification(IOUSBHostDevice *dev)
{
    if (!dev || !started || terminating || !needsVerify || !fullWake || pending ||
        lastPowerState == kMyOffPowerState)
        return;
    auto job = static_cast<WakeJob *>(IOMalloc(sizeof(WakeJob)));
    if (!job) return;
    *job = {this, dev, generation};
    retain();
    dev->retain();
    pending = true;
    thread_t thread;
    if (kernel_thread_start(verifyWake, job, &thread) == KERN_SUCCESS) {
        thread_deallocate(thread);
        return;
    }
    pending = false;
    dev->release();
    release();
    IOFree(job, sizeof(*job));
}

void IntelBluetoothFirmware::verifyWake(void *context, wait_result_t)
{
    auto job = static_cast<WakeJob *>(context);
    auto self = job->service;
    auto dev = job->dev;
    bool verified = false;
    bool current = false;
    for (unsigned attempt = 0; attempt < 3; ++attempt) {
        IOLockLock(self->stateLock);
        current = !self->terminating && self->fullWake && self->generation == job->generation;
        IOLockUnlock(self->stateLock);
        if (!current || dev->isInactive()) break;
        if (dev->open(self)) {
            auto ops = new IntelBluetoothOpsGen3();
            if (ops && ops->initWithDevice(self, dev, false)) {
                if (self->currentType == kTypeGen1) {
                    IntelVersion ver {};
                    verified = ops->readVersion(&ver) &&
                               !memcmp(&ver, &self->gen1Baseline, sizeof(ver));
                } else {
                    verified = ops->isOperational();
                }
            }
            OSSafeReleaseNULL(ops);
            dev->close(self);
        }
        if (verified) break;
        if (attempt < 2) IOSleep(100U << attempt);
    }
    IOLockLock(self->stateLock);
    current = !self->terminating && self->generation == job->generation && self->fullWake;
    if (current && verified) {
        self->needsVerify = false;
        dev->setProperty("FirmwareLoaded", true);
    }
    IOLockUnlock(self->stateLock);
    // A busy host interface cannot be borrowed. A new USB attachment runs the
    // normal loader, including firmware download if power was lost.
    if (current && !verified && !dev->isInactive()) {
        auto ret = dev->reset();
        if (ret) XYLog("Wake re-enumeration failed: %d\n", ret);
    }
    IOLockLock(self->stateLock);
    self->pending = false;
    clock_interval_to_deadline(1000, kMillisecondScale, &self->retryAfter);
    if (self->generation != job->generation)
        self->scheduleVerification(dev);
    IOLockUnlock(self->stateLock);
    dev->release();
    self->release();
    IOFree(job, sizeof(*job));
}

void IntelBluetoothFirmware::retryVerification()
{
    IOLockLock(stateLock);
    if (mach_absolute_time() >= retryAfter)
        scheduleVerification(OSDynamicCast(IOUSBHostDevice, getProvider()));
    IOLockUnlock(stateLock);
}

void IntelBluetoothFirmware::updateCapabilities(uint32_t caps)
{
    IOLockLock(stateLock);
    auto dev = OSDynamicCast(IOUSBHostDevice, getProvider());
    bool full = (caps & kIOPMSystemCapabilityGraphics) && (caps & kIOPMSystemCapabilityCPU);
    if (fullWake != full) ++generation;
    fullWake = full;
    if (dev && !terminating && !(caps & kIOPMSystemCapabilityCPU) && !needsVerify) {
        ++generation;
        needsVerify = true;
        dev->setProperty("FirmwareLoaded", false);
        invalidateIntelEvents(dev, false);
    }
    scheduleVerification(dev);
    IOLockUnlock(stateLock);
}

IOReturn IntelBluetoothFirmware::setPowerState(unsigned long ordinal, IOService *what)
{
    if (what != this || ordinal > kMyOnPowerState) return IOPMAckImplied;
    IOLockLock(stateLock);
    auto dev = OSDynamicCast(IOUSBHostDevice, getProvider());
    if (dev && ordinal != lastPowerState && !terminating) {
        bool asleep = ordinal == kMyOffPowerState;
        if (asleep && lastPowerState == kMyOnPowerState) {
            ++generation;
            needsVerify = true;
            dev->setProperty("FirmwareLoaded", false);
            invalidateIntelEvents(dev, false);
        }
        lastPowerState = ordinal;
        dev->setProperty("IntelBTTransportAsleep", asleep);
        scheduleVerification(dev);
    }
    IOLockUnlock(stateLock);
    return IOPMAckImplied;
}

bool IntelBluetoothFirmware::willTerminate(IOService *provider, IOOptionBits options)
{
    IOLockLock(stateLock);
    terminating = true;
    invalidateIntelEvents(OSDynamicCast(IOUSBHostDevice, provider), true);
    ++generation;
    provider->setProperty("FirmwareLoaded", false);
    IOLockUnlock(stateLock);
    return super::willTerminate(provider, options);
}

void IntelBluetoothFirmware::stop(IOService *provider)
{
    XYLog("Driver Stop()\n");
    invalidateIntelEvents(OSDynamicCast(IOUSBHostDevice, provider), true);
    if (m_pmStarted) {
        PMstop();
        m_pmStarted = false;
    }
    if (wakeNotifier) {
        wakeNotifier->remove();
        wakeNotifier = nullptr;
    }
    provider->setProperty("FirmwareLoaded", false);
    super::stop(provider);
}

IOService * IntelBluetoothFirmware::probe(IOService *provider, SInt32 *score)
{
    XYLog("Driver Probe()\n");
    if (!super::probe(provider, score)) {
        XYLog("super probe failed\n");
        return NULL;
    }
    IOUSBHostDevice *dev = OSDynamicCast(IOUSBHostDevice, provider);
    if (!dev) {
        XYLog("is not usb device\n");
        return NULL;
    }
    UInt16 vendorID = USBToHost16(dev->getDeviceDescriptor()->idVendor);
    UInt16 productID = USBToHost16(dev->getDeviceDescriptor()->idProduct);
    XYLog("name=%s, class=%s, vendorID=0x%04X, productID=0x%04X\n", dev->getName(), provider->metaClass->getClassName(), vendorID, productID);
    // La generacion sale de devices.txt (la misma tabla que genera las personalidades
    // del Info.plist). Un ID desconocido ya no cae en Gen2 en silencio: se rechaza.
    for (const IbtDevice &d : kIbtDevices) {
        if (d.pid == productID && vendorID == 0x8087) {
            currentType = (BTType)d.gen;
            return this;
        }
    }
    XYLog("productID 0x%04X not in the supported device table\n", productID);
    return NULL;
}
