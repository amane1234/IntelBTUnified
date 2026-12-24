//
//  USBHCIController.cpp
//  IntelBluetoothFirmware
//
//  Created by qcwap on 2021/5/21.
//  Copyright © 2021 zxystd. All rights reserved.
//

#include "USBDeviceController.hpp"
#include "Log.h"
#include "Hci.h"
#include "BtAcpi.h"

#define super OSObject
OSDefineMetaClassAndStructors(USBDeviceController, OSObject)

#define kReadBufferSize 4096

/* IOUSBHostFamily reports a stall with its own code; kIOUSBPipeStalled is the one of the old IOUSBFamily */
static inline bool isStall(IOReturn ret)
{
    return ret == kUSBHostReturnPipeStalled || ret == kIOUSBPipeStalled;
}

bool USBDeviceController::
init(IOService *client, IOUSBHostDevice *dev)
{
    XYLog("%s\n", __PRETTY_FUNCTION__);
    if (!super::init()) {
        return false;
    }
    _hciLock = IOLockAlloc();
    if (!_hciLock) {
        return false;
    }
    mReadBuffer = IOBufferMemoryDescriptor::inTaskWithOptions(kernel_task
                                                              , kIODirectionIn, kReadBufferSize);
    if (!mReadBuffer) {
        XYLog("Fail to alloc read buffer\n");
        return false;
    }
    
    mReadBuffer->prepare(kIODirectionIn);
    mIntDone = false;
    mIntSeq = 0;
    memset(&mIntResp, 0, sizeof(mIntResp));
    m_pDevice = dev;
    m_pClient = client;
    return true;
}

bool USBDeviceController::
findInterface()
{
    XYLog("%s\n", __PRETTY_FUNCTION__);
    /* Setting the configuration terminates the interfaces of the previous one, which can still be among the children
     * for a moment, and the iterator stops when the children change: try again for up to a second. */
    for (int tries = 0; tries < 20 && m_pInterface == NULL; tries++) {
        if (tries > 0)
            IOSleep(50);
        OSIterator* iterator = m_pDevice->getChildIterator(gIOServicePlane);
        OSObject* candidate = NULL;
        if (iterator == NULL) {
            XYLog("can not create child iterator\n");
            return false;
        }
        while((candidate = iterator->getNextObject()) != NULL) {
            IOUSBHostInterface* interfaceCandidate = OSDynamicCast(IOUSBHostInterface, candidate);
            if(interfaceCandidate != NULL && !interfaceCandidate->isInactive()) {
                /* The HCI endpoints (interrupt, bulk) are on interface 0; the others carry SCO audio. The order of the
                 * children is not guaranteed. */
                const StandardUSB::InterfaceDescriptor *desc = interfaceCandidate->getInterfaceDescriptor();
                if (desc == NULL || desc->bInterfaceNumber != 0) {
                    continue;
                }
                XYLog("Found interface!!!\n");
                /* The iterator holds the only reference this method had */
                interfaceCandidate->retain();
                m_pInterface = interfaceCandidate;
                break;
            }
        }
        OSSafeReleaseNULL(iterator);
    }
    if (m_pInterface == NULL) {
        XYLog("HCI interface not found\n");
        return false;
    }
    if (!m_pInterface->open(m_pClient)) {
        XYLog("can not open interface\n");
        return false;
    }
    return true;
}

void USBDeviceController::
free()
{
    XYLog("%s\n", __PRETTY_FUNCTION__);
    /* Synchronous: a completion that ran after this would use the freed object */
    if (m_pBulkWritePipe) {
        m_pBulkWritePipe->abort(IOUSBHostIOSource::kAbortSynchronous);
        OSSafeReleaseNULL(m_pBulkWritePipe);
    }
    if (m_pBulkReadPipe) {
        m_pBulkReadPipe->abort(IOUSBHostIOSource::kAbortSynchronous);
        OSSafeReleaseNULL(m_pBulkReadPipe);
    }
    if (m_pInterruptReadPipe) {
        m_pInterruptReadPipe->abort(IOUSBHostIOSource::kAbortSynchronous);
        OSSafeReleaseNULL(m_pInterruptReadPipe);
    }
    if (mReadBuffer) {
        mReadBuffer->complete(kIODirectionIn);
        OSSafeReleaseNULL(mReadBuffer);
    }
    if (_hciLock) {
        IOLockFree(_hciLock);
        _hciLock = NULL;
    }
    if (m_pInterface) {
        if (m_pClient && m_pInterface->isOpen(m_pClient)) {
            m_pInterface->close(m_pClient);
        }
        OSSafeReleaseNULL(m_pInterface);
    }
    m_pClient = NULL;
    m_pDevice = NULL;
    super::free();
}

bool USBDeviceController::
initConfiguration()
{
    XYLog("%s\n", __PRETTY_FUNCTION__);
    uint8_t configIndex = 0;
    const StandardUSB::DeviceDescriptor *deviceDescriptor = m_pDevice->getDeviceDescriptor();
    if (!deviceDescriptor) {
        XYLog("no device descriptor\n");
        return false;
    }
    uint8_t configNum = deviceDescriptor->bNumConfigurations;
    if (configNum == 0) {
        XYLog("config num error (num: %d)\n", configNum);
        return false;
    }
    const StandardUSB::ConfigurationDescriptor *configDescriptor = m_pDevice->getConfigurationDescriptor(configIndex);
    if (!configDescriptor) {
        XYLog("getConfigurationDescriptor(%d) failed\n", configIndex);
        return false;
    }
    XYLog("set configuration to %d\n", configDescriptor->bConfigurationValue);
    IOReturn ret = m_pDevice->setConfiguration(configDescriptor->bConfigurationValue);
    if (ret != kIOReturnSuccess) {
        XYLog("set device configuration to %d failed\n", configDescriptor->bConfigurationValue);
        return false;
    }
    return true;
}

bool USBDeviceController::
findPipes()
{
    XYLog("%s\n", __PRETTY_FUNCTION__);
    const StandardUSB::ConfigurationDescriptor *configDescriptor;
    const StandardUSB::InterfaceDescriptor *interfaceDescriptor;
    const EndpointDescriptor *endpointDescriptor;
    uint8_t epDirection, epType;
    
    configDescriptor = m_pInterface->getConfigurationDescriptor();
    interfaceDescriptor = m_pInterface->getInterfaceDescriptor();
    if (configDescriptor == NULL || interfaceDescriptor == NULL) {
        XYLog("Find descriptor NULL\n");
        return false;
    }
    endpointDescriptor = NULL;
    while ((endpointDescriptor = StandardUSB::getNextEndpointDescriptor(configDescriptor, interfaceDescriptor, endpointDescriptor))) {
        epDirection = StandardUSB::getEndpointDirection(endpointDescriptor);
        epType = StandardUSB::getEndpointType(endpointDescriptor);
        // only the first endpoint of each kind: a second one would leak the pipe taken for the first
        if (epDirection == kUSBIn && epType == kUSBInterrupt && m_pInterruptReadPipe == NULL) {
            XYLog("Found Interrupt endpoint!\n");
            m_pInterruptReadPipe = m_pInterface->copyPipe(StandardUSB::getEndpointAddress(endpointDescriptor));
            if (m_pInterruptReadPipe == NULL) {
                XYLog("Copy InterruptReadPipe pipe fail\n");
                return false;
            }
            m_pInterruptReadPipe->retain();
            m_pInterruptReadPipe->release();
        } else {
            if (epDirection == kUSBOut && epType == kUSBBulk && m_pBulkWritePipe == NULL) {
                XYLog("Found Bulk out endpoint!\n");
                m_pBulkWritePipe = m_pInterface->copyPipe(StandardUSB::getEndpointAddress(endpointDescriptor));
                if (m_pBulkWritePipe == NULL) {
                    XYLog("Copy Bulk pipe fail\n");
                    return false;
                }
                m_pBulkWritePipe->retain();
                m_pBulkWritePipe->release();
            } else {
                if (epDirection == kUSBIn && epType == kUSBBulk && m_pBulkReadPipe == NULL) {
                    XYLog("Found Bulk in endpoint!\n");
                    m_pBulkReadPipe = m_pInterface->copyPipe(StandardUSB::getEndpointAddress(endpointDescriptor));
                    if (m_pBulkReadPipe == NULL) {
                        XYLog("Copy Bulk pipe fail\n");
                        return false;
                    }
                    m_pBulkReadPipe->retain();
                    m_pBulkReadPipe->release();
                }
            }
        }
    }
    return (m_pInterruptReadPipe != NULL && m_pBulkWritePipe != NULL && m_pBulkReadPipe != NULL);
}

IOReturn USBDeviceController::
bulkPipeRead(void *buf, uint32_t buf_size, uint32_t *size, uint32_t timeout)
{
    uint32_t actualLength = 0;
    IOReturn ret = m_pBulkReadPipe->io(mReadBuffer, (uint32_t)mReadBuffer->getLength(), actualLength, timeout);
    if (isStall(ret)) {
        m_pBulkReadPipe->clearStall(true);
        ret = m_pBulkReadPipe->io(mReadBuffer, (uint32_t)mReadBuffer->getLength(), actualLength, timeout);
    }
    if (ret == kIOReturnSuccess) {
        if (buf && actualLength > buf_size) {
            XYLog("%s buf size too small. buflen: %d act: %d\n", __FUNCTION__, buf_size, actualLength);
        }
        if (buf) {
            memcpy(buf, mReadBuffer->getBytesNoCopy(), min(actualLength, buf_size));
        }
        if (size) {
            *size = min(actualLength, buf_size);
        }
    } else {
        XYLog("%s failed: %s %d\n", __FUNCTION__, stringFromReturn(ret), ret);
    }
    return ret;
}

void USBDeviceController::
interruptHandler(void *owner, void *parameter, IOReturn status, uint32_t bytesTransferred)
{
    USBDeviceController *controller = OSDynamicCast(USBDeviceController, (OSObject *)owner);
    if (!controller) {
        return;
    }
    switch (status) {
        case kIOReturnSuccess:
            break;
        default:
            XYLog("%s status: %s (%d) len: %d\n", __FUNCTION__, controller->stringFromReturn(status), status, bytesTransferred);
            break;
    }
    
    /* The waiter may not be asleep yet (the transfer can end before it takes the lock), and it may have given up
     * already: the result is stored under the lock and the waiter checks it before it sleeps. */
    IOLockLock(controller->_hciLock);
    if ((uint32_t)(uintptr_t)parameter == controller->mIntSeq && !controller->mIntDone) {
        controller->mIntResp.status = status;
        controller->mIntResp.dataLen = bytesTransferred;
        controller->mIntDone = true;
        IOLockWakeup(controller->_hciLock, controller, true);
    }
    IOLockUnlock(controller->_hciLock);
}

IOReturn USBDeviceController::
interruptPipeRead(void *buf, uint32_t buf_size, uint32_t *size, uint32_t timeout)
{
    AbsoluteTime deadline;
    IOUSBHostCompletion comple;
    
    clock_interval_to_deadline(timeout, kMillisecondScale, reinterpret_cast<uint64_t*> (&deadline));
    
    IOLockLock(_hciLock);
    uint32_t seq = ++mIntSeq;
    mIntDone = false;
    memset(&mIntResp, 0, sizeof(mIntResp));
    IOLockUnlock(_hciLock);
    
    comple.action = interruptHandler;
    comple.owner = this;
    comple.parameter = (void *)(uintptr_t)seq;
    
    IOReturn ret = m_pInterruptReadPipe->io(mReadBuffer, (uint32_t)mReadBuffer->getLength(), &comple, 0);
    if (isStall(ret)) {
        m_pInterruptReadPipe->clearStall(true);
        ret = m_pInterruptReadPipe->io(mReadBuffer, (uint32_t)mReadBuffer->getLength(), &comple, 0);
    }
    
    if (ret == kIOReturnSuccess) {
        IOLockLock(_hciLock);
        // The completion can run before this point: look at mIntDone before sleeping, and again after every wakeup.
        while (!mIntDone) {
            if (IOLockSleepDeadline(_hciLock, this, deadline, THREAD_UNINT) != THREAD_AWAKENED)
                break;
        }
        if (!mIntDone) {
            // A completion that comes after this is not for the next request.
            mIntSeq++;
            IOLockUnlock(_hciLock);
            // Synchronous: the pending transfer writes into mReadBuffer, which the next request uses too.
            m_pInterruptReadPipe->abort(IOUSBHostIOSource::kAbortSynchronous);
            XYLog("%s Timeout\n", __FUNCTION__);
            return kIOReturnTimeout;
        }
        InterruptResp resp = mIntResp;
        // A transfer that failed half way has data too: it is not an event.
        if (resp.status != kIOReturnSuccess) {
            IOLockUnlock(_hciLock);
            /* Any error but a timeout halts the endpoint, and every later read fails until it is cleared (here, not in
             * the completion: it aborts the pending transfers and sends a request). A device that does not respond
             * would not answer the request either. */
            if (resp.status != kIOReturnAborted)
                m_pInterruptReadPipe->clearStall(resp.status != kIOReturnNotResponding);
            return resp.status;
        }
        /* An empty transfer (the end of an event of whole packets) is not an error: the caller reads on. */
        if (buf && resp.dataLen > buf_size) {
            XYLog("%s buf size too small. buflen: %d act: %d\n", __FUNCTION__, buf_size, resp.dataLen);
        }
        if (buf) {
            memcpy(buf, mReadBuffer->getBytesNoCopy(), min(resp.dataLen, buf_size));
        }
        if (size) {
            *size = min(resp.dataLen, buf_size);
        }
        IOLockUnlock(_hciLock);
    } else {
        XYLog("%s failed: %s %d\n", __FUNCTION__, stringFromReturn(ret), ret);
    }
    return ret;
}

IOReturn USBDeviceController::
sendHCIRequest(HciCommandHdr *cmd, uint32_t timeout)
{
    uint32_t actualLength = 0;
    StandardUSB::DeviceRequest request =
    {
        .bmRequestType = makeDeviceRequestbmRequestType(kRequestDirectionOut, kRequestTypeClass, kRequestRecipientDevice),
        .bRequest = 0,
        .wValue = 0,
        .wIndex = 0,
        .wLength = (uint16_t)(HCI_COMMAND_HDR_SIZE + cmd->len)
    };
    
    return m_pInterface->deviceRequest(request, cmd, actualLength, timeout);
}

IOReturn USBDeviceController::
bulkWrite(const void *data, uint32_t length, uint32_t timeout)
{
    if (!m_pBulkWritePipe) {
        XYLog("Bulk write pipe not available.\n");
        return kIOReturnNotReady;
    }
    IOMemoryDescriptor* buffer = IOMemoryDescriptor::withAddress((void *)data, length, kIODirectionOut);
    if (!buffer) {
        XYLog("Unable to allocate bulk write buffer.\n");
        return kIOReturnNoMemory;
    }
    IOReturn ret;
    uint32_t actLen = 0;
    if ((ret = buffer->prepare(kIODirectionOut)) != kIOReturnSuccess) {
        XYLog("Failed to prepare bulk write memory buffer (error %d).\n", ret);
        buffer->release();
        return ret;
    }
    ret = m_pBulkWritePipe->io(buffer, (uint32_t)buffer->getLength(), actLen, timeout);
    if (ret != kIOReturnSuccess)
        XYLog("Failed to write to bulk pipe (error %d)\n", ret);
    IOReturn completeRet = buffer->complete(kIODirectionOut);
    if (completeRet != kIOReturnSuccess)
        XYLog("Failed to complete bulk write memory buffer (error %d)\n", completeRet);
    // El descriptor se liberaba solo en los caminos de error: una fuga por cada escritura correcta.
    buffer->release();
    return ret != kIOReturnSuccess ? ret : completeRet;
}

const char* USBDeviceController::
stringFromReturn(IOReturn code)
{
    return m_pDevice->stringFromReturn(code);
}

OSArray *USBDeviceController::
copyAcpiPackage(const char *method)
{
    return ibtCopyAcpiPackage(m_pDevice, method);
}
