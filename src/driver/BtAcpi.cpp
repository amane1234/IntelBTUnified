//
//  BtAcpi.cpp
//  IntelBTUnified
//

#include "BtAcpi.h"
#include "Log.h"

#include <IOKit/IOService.h>
#include <IOKit/IORegistryEntry.h>
#include <IOKit/acpi/IOACPIPlatformDevice.h>
#include <libkern/c++/OSData.h>
#include <libkern/c++/OSNumber.h>

/* The number of the root hub port, which is the _ADR of its ACPI device. 0 when it is not known, or behind a hub. */
static uint32_t
rootPortNumber(IOUSBHostDevice *dev)
{
    uint32_t port = 0, location = 0xffffffff;
    IOService *portService = dev->getProvider();
    
    OSObject *obj = dev->copyProperty("locationID");
    if (OSNumber *num = OSDynamicCast(OSNumber, obj)) {
        location = num->unsigned32BitValue();
    }
    OSSafeReleaseNULL(obj);
    /* One digit per hub after the controller's byte */
    if ((location & 0x000fffff) != 0 || !portService) {
        return 0;
    }
    
    obj = portService->copyProperty("port");
    if (OSData *data = OSDynamicCast(OSData, obj)) {
        if (data->getLength() >= sizeof(port)) {
            memcpy(&port, data->getBytesNoCopy(), sizeof(port));
        }
    } else if (OSNumber *num = OSDynamicCast(OSNumber, obj)) {
        port = num->unsigned32BitValue();
    }
    OSSafeReleaseNULL(obj);
    return port;
}

OSArray *
ibtCopyAcpiPackage(IOUSBHostDevice *dev, const char *method)
{
    const IORegistryPlane *plane = IORegistryEntry::getPlane("IOACPIPlane");
    uint32_t port = rootPortNumber(dev);
    IOACPIPlatformDevice *found = NULL;
    int matches = 0;
    
    if (!plane || !port) {
        XYLog("%s: port of the controller not known, ACPI tables not used\n", method);
        return NULL;
    }
    
    IORegistryIterator *iter = IORegistryIterator::iterateOver(plane, kIORegistryIterateRecursively);
    if (!iter) {
        return NULL;
    }
    for (int tries = 0; tries < 3; tries++) {
        while (IORegistryEntry *entry = iter->getNextObject()) {
            /* By name: OSDynamicCast would make the kext depend on IOACPIFamily */
            if (!entry->metaCast("IOACPIPlatformDevice")) {
                continue;
            }
            IOACPIPlatformDevice *acpi = static_cast<IOACPIPlatformDevice *>(entry);
            UInt32 adr = 0;
            if (acpi->validateObject(method) != kIOReturnSuccess ||
                acpi->evaluateInteger("_ADR", &adr) != kIOReturnSuccess || adr != port) {
                continue;
            }
            if (matches++ == 0) {
                acpi->retain();
                found = acpi;
            }
        }
        if (iter->isValid()) {
            break;
        }
        /* The plane changed while it was walked: from the start again */
        OSSafeReleaseNULL(found);
        matches = 0;
        iter->reset();
    }
    iter->release();
    
    OSArray *package = NULL;
    if (matches == 1) {
        OSObject *result = NULL;
        IOReturn ret = found->evaluateObject(method, &result);
        XYLog("%s of %s: 0x%x\n", method, found->getName(), ret);
        if (ret == kIOReturnSuccess && (package = OSDynamicCast(OSArray, result))) {
            package->retain();
        }
        OSSafeReleaseNULL(result);
    } else if (matches > 1) {
        /* Port numbers repeat across USB controllers. The values are for the antennas of one port: don't guess. */
        XYLog("%s: %d ports number %u, not used\n", method, matches, port);
    }
    OSSafeReleaseNULL(found);
    return package;
}
