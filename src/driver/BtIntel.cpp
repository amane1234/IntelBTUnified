/** @file
  Copyright (c) 2020 zxystd. All rights reserved.
  SPDX-License-Identifier: GPL-3.0-only
**/

//
//  BtIntel.cpp
//  IntelBluetoothFirmware
//
//  Created by zxystd on 2019/11/17.
//  Copyright © 2019 zxystd. All rights reserved.
//

#include "BtIntel.h"
#include "Log.h"
#include "ibt_core.h"

#define super OSObject
OSDefineMetaClassAndAbstractStructors(BtIntel, OSObject)

bool BtIntel::
initWithDevice(IOService *client, IOUSBHostDevice *dev)
{
    XYLog("%s\n", __PRETTY_FUNCTION__);
    if (!super::init()) {
        return false;
    }
    
    m_pUSBDeviceController = new USBDeviceController();
    if (!m_pUSBDeviceController) {
        return false;
    }
    if (!m_pUSBDeviceController->init(client, dev)) {
        return false;
    }
    if (!m_pUSBDeviceController->initConfiguration()) {
        return false;
    }
    if (!m_pUSBDeviceController->findInterface()) {
        return false;
    }
    if (!m_pUSBDeviceController->findPipes()) {
        return false;
    }
    return true;
}

void BtIntel::
free()
{
    XYLog("%s\n", __PRETTY_FUNCTION__);
    OSSafeReleaseNULL(m_pUSBDeviceController);
    super::free();
}

void BtIntel::
getStatus(char *status, size_t len)
{
    snprintf(status, len, "%s%s%s", m_status ? m_status : "setup failed",
             m_neededFirmware[0] ? ": " : "", m_neededFirmware);
}

/* The only place that reads the bytes of an event: the rest of the driver uses the result (ibt_core.h). */
static ibt_event
parseEvent(const uint8_t *data, size_t size)
{
#if defined(IBT_RUST)
    return ibt_parse_event({ data, size });
#else
    ibt_event event = {};
    
    if (size < HCI_EVENT_HDR_SIZE)
        return event;
    /* What the transfer has after the event is not part of it */
    if (size > HCI_EVENT_HDR_SIZE + (size_t)data[1])
        size = HCI_EVENT_HDR_SIZE + (size_t)data[1];
    event.code = data[0];
    event.len = (uint16_t)size;
    if (event.code == HCI_EV_CMD_COMPLETE && size >= 6) {
        /* event, length, number of commands, opcode (2), status, ... */
        event.kind = IBT_EVENT_COMMAND_END;
        event.opcode = (uint16_t)(data[3] | data[4] << 8);
        event.status = data[5];
        event.params = 5;
        event.params_len = (uint16_t)(size - 5);
    } else if (event.code == HCI_EV_CMD_STATUS && size >= 6 && data[2] != 0) {
        /* event, length, status, number of commands, opcode (2). Only a failed one ends the command. */
        event.kind = IBT_EVENT_COMMAND_END;
        event.opcode = (uint16_t)(data[4] | data[5] << 8);
        event.status = data[2];
    } else if (event.code == HCI_EV_VENDOR && size >= 3) {
        /* event, length, type; for INTEL_EV_SECURE_SEND: result, opcode (2), status */
        event.kind = IBT_EVENT_VENDOR;
        event.vendor = data[2];
        if (size >= 7) {
            event.result = data[3];
            event.status = data[6];
        }
    }
    return event;
#endif
}

IOReturn BtIntel::
waitForEvent(EventMatch match, uint16_t arg, uint8_t *event, uint32_t eventBufSize, ibt_event *answer, int timeout)
{
    uint64_t now, deadline, left;
    uint32_t len = 0;
    int errors = 0;
    
    /* One deadline for all the reads: a controller that keeps sending other events must not extend it. */
    clock_interval_to_deadline(timeout, kMillisecondScale, &deadline);
    while (true) {
        clock_get_uptime(&now);
        if (now >= deadline)
            return kIOReturnTimeout;
        absolutetime_to_nanoseconds(deadline - now, &left);
        IOReturn ret = m_pUSBDeviceController->interruptPipeRead(event, eventBufSize, &len, (uint32_t)(left / 1000000) + 1);
        if (ret != kIOReturnSuccess) {
            /* A failed transfer has been cleared and the event can still come: go on, unless it keeps failing */
            if (ret == kIOReturnTimeout || ret == kIOReturnAborted || ++errors > 3)
                return ret;
            continue;
        }
        if (len == 0)
            continue;
        *answer = parseEvent(event, len);
        if (match(answer, arg))
            return kIOReturnSuccess;
        XYLog("%s skipping event 0x%02x (%u bytes)\n", __FUNCTION__, answer->code, len);
    }
}

static bool
matchCommandEnd(const ibt_event *event, uint16_t opcode)
{
    return event->kind == IBT_EVENT_COMMAND_END && event->opcode == opcode;
}

static bool
matchEventCode(const ibt_event *event, uint16_t code)
{
    return event->len != 0 && event->code == code;
}

static bool
matchVendorEvent(const ibt_event *event, uint16_t type)
{
    return event->kind == IBT_EVENT_VENDOR && event->vendor == type;
}

IOReturn BtIntel::
waitForVendorEvent(uint8_t type, ibt_event *answer, int timeout)
{
    uint8_t buf[CMD_BUF_MAX_SIZE];
    
    return waitForEvent(matchVendorEvent, type, buf, sizeof(buf), answer, timeout);
}

bool BtIntel::
waitForDownloadDone()
{
    ibt_event event = m_downloadEvent;
    
    /* It may have come through the bulk endpoint, before the answer to the last fragment */
    if (event.len == 0 && waitForVendorEvent(INTEL_EV_SECURE_SEND, &event, 5000) != kIOReturnSuccess) {
        /* The firmware loading should not take longer than 5 seconds and thus just timeout if that happens and fail
         * the setup of this device. A bootloader can send its events through the bulk endpoint too: look there first. */
        uint8_t buf[CMD_BUF_MAX_SIZE];
        uint32_t len = 0;
        if (m_pUSBDeviceController->bulkPipeRead(buf, sizeof(buf), &len, 100) == kIOReturnSuccess)
            event = parseEvent(buf, len);
        else
            event = {};
        if (!matchVendorEvent(&event, INTEL_EV_SECURE_SEND)) {
            XYLog("waiting for firmware download done timeout\n");
            return false;
        }
    }
    if (event.result != 0) {
        XYLog("Firmware rejected by the bootloader (result 0x%02x status 0x%02x)\n", event.result, event.status);
        return false;
    }
    XYLog("Notify: Firmware download done\n");
    return true;
}

bool BtIntel::
intelSendHCISync(HciCommandHdr *cmd, uint8_t *event, uint32_t eventBufSize, ibt_event *answer, int timeout)
{
//    XYLog("%s cmd: 0x%02x len: %d\n", __PRETTY_FUNCTION__, cmd->opcode, cmd->len);
    IOReturn ret;
    uint8_t buf[CMD_BUF_MAX_SIZE];
    uint16_t opcode = OSSwapLittleToHostInt16(cmd->opcode);
    ibt_event end;
    
    if ((ret = m_pUSBDeviceController->sendHCIRequest(cmd, timeout)) != kIOReturnSuccess) {
        XYLog("%s sendHCIRequest failed: %s %d\n", __FUNCTION__, m_pUSBDeviceController->stringFromReturn(ret), ret);
        return false;
    }
    ret = waitForEvent(matchCommandEnd, opcode, event ? event : buf, event ? eventBufSize : (uint32_t)sizeof(buf), &end, timeout);
    if (ret != kIOReturnSuccess) {
        XYLog("%s no answer to command 0x%04x: %s %d\n", __FUNCTION__, opcode, m_pUSBDeviceController->stringFromReturn(ret), ret);
        return false;
    }
    if (answer)
        *answer = end;
    if (end.status != 0) {
        XYLog("%s command 0x%04x failed (event 0x%02x, status 0x%02x)\n", __FUNCTION__, opcode, end.code, end.status);
        /* A Command Status has no parameters for the caller to look at */
        return event != NULL && end.params_len != 0;
    }
    return true;
}

bool BtIntel::
intelSendHCISyncEvent(HciCommandHdr *cmd, uint8_t *event, uint32_t eventBufSize, ibt_event *answer, uint8_t syncEvent, int timeout)
{
    IOReturn ret;
    if (!event || eventBufSize == 0)
        return false;
    if ((ret = m_pUSBDeviceController->sendHCIRequest(cmd, timeout)) != kIOReturnSuccess) {
        XYLog("%s sendHCIRequest failed: %s %d\n", __FUNCTION__, m_pUSBDeviceController->stringFromReturn(ret), ret);
        return false;
    }
    /* A Command Complete has to be the one of this command, as any event of another command has the same code */
    if (syncEvent == HCI_EV_CMD_COMPLETE)
        ret = waitForEvent(matchCommandEnd, OSSwapLittleToHostInt16(cmd->opcode), event, eventBufSize, answer, timeout);
    else
        ret = waitForEvent(matchEventCode, syncEvent, event, eventBufSize, answer, timeout);
    if (ret != kIOReturnSuccess) {
        XYLog("%s event 0x%02x not received: %s %d\n", __FUNCTION__, syncEvent, m_pUSBDeviceController->stringFromReturn(ret), ret);
        return false;
    }
    return true;
}

bool BtIntel::
intelBulkHCISync(HciCommandHdr *cmd, ibt_event *answer, int timeout)
{
//    XYLog("%s cmd: 0x%02x len: %d\n", __FUNCTION__, cmd->opcode, cmd->len);
    IOReturn ret;
    uint8_t buf[CMD_BUF_MAX_SIZE];
    uint32_t len;
    if ((ret = m_pUSBDeviceController->bulkWrite(cmd, HCI_COMMAND_HDR_SIZE + cmd->len, timeout)) != kIOReturnSuccess) {
        XYLog("%s bulkWrite failed: %s %d\n", __FUNCTION__, m_pUSBDeviceController->stringFromReturn(ret), ret);
        return false;
    }
    /* The answer is the Command Complete. The result of the whole download can come first, or an event that is not for
     * this command: taking it for the answer would shift all the later ones. */
    for (int events = 0; events < 8; events++) {
        len = 0;
        if ((ret = m_pUSBDeviceController->bulkPipeRead(buf, sizeof(buf), &len, timeout)) != kIOReturnSuccess) {
            XYLog("%s bulkPipeRead failed: %s %d\n", __FUNCTION__, m_pUSBDeviceController->stringFromReturn(ret), ret);
            return false;
        }
        *answer = parseEvent(buf, len);
        if (matchCommandEnd(answer, OSSwapLittleToHostInt16(cmd->opcode)))
            return true;
        if (matchVendorEvent(answer, INTEL_EV_SECURE_SEND))
            m_downloadEvent = *answer;
        XYLog("%s skipping event 0x%02x (%u bytes)\n", __FUNCTION__, answer->code, len);
    }
    return false;
}

bool BtIntel::
securedSend(uint8_t fragmentType, uint32_t len, const uint8_t *fragment)
{
    bool ret = true;
    uint8_t buf[CMD_BUF_MAX_SIZE];
    ibt_event answer;
    HciCommandHdr *hciCommand = (HciCommandHdr *)buf;
    
    /* The CSS header starts a download */
    if (fragmentType == 0x00)
        m_downloadEvent = {};
    
    while (len > 0) {
        uint8_t fragment_len = (len > 252) ? 252 : len;
        
        memset(buf, 0, sizeof(buf));
        hciCommand->opcode = OSSwapHostToLittleInt16(0xfc09);
        hciCommand->len = fragment_len + 1;
        hciCommand->data[0] = fragmentType;
        memcpy(hciCommand->data + 1, fragment, fragment_len);
        
        if (!(ret = intelBulkHCISync(hciCommand, &answer, HCI_INIT_TIMEOUT))) {
            XYLog("secure send failed\n");
            return ret;
        }
        /* The bootloader acknowledges every fragment with a Command Complete: stop at the first one it refuses. */
        if (answer.status != 0) {
            XYLog("secure send refused (fragment type %u, status 0x%02x)\n", fragmentType, answer.status);
            return false;
        }
        
        len -= fragment_len;
        fragment += fragment_len;
    }
    
    return ret;
}

bool BtIntel::
intelVersionInfo(IntelVersion *ver)
{
    const char *variant;
    
    /* The hardware platform number has a fixed value of 0x37 and
     * for now only accept this single value.
     */
    if (ver->hw_platform != 0x37) {
        XYLog("Unsupported Intel hardware platform (%u)\n",
              ver->hw_platform);
        return false;
    }
    
    /* Check for supported iBT hardware variants of this firmware
     * loading method.
     *
     * This check has been put in place to ensure correct forward
     * compatibility options when newer hardware variants come along.
     */
    switch (ver->hw_variant) {
        case 0x0b:      /* SfP */
        case 0x0c:      /* WsP */
        case 0x11:      /* JfP */
        case 0x12:      /* ThP */
        case 0x13:      /* HrP */
        case 0x14:      /* CcP */
            break;
        default:
            XYLog("Unsupported Intel hardware variant (%u)\n",
                  ver->hw_variant);
            return false;
    }
    
    switch (ver->fw_variant) {
        case 0x06:
            variant = "Bootloader";
            break;
        case 0x23:
            variant = "Firmware";
            break;
        default:
            XYLog("Unsupported firmware variant(%02x)\n", ver->fw_variant);
            return false;
    }
    
    XYLog("%s revision %u.%u build %u week %u %u\n",
          variant, ver->fw_revision >> 4, ver->fw_revision & 0x0f,
          ver->fw_build_num, ver->fw_build_ww,
          2000 + ver->fw_build_yy);
    
    return true;
}

bool BtIntel::
intelBoot(uint32_t bootAddr)
{
    ibt_event event;
    
    if (!sendIntelReset(bootAddr)) {
        XYLog("Intel Soft Reset failed\n");
        resetToBootloader();
        return false;
    }
    
    /* The bootloader will not indicate when the device is ready. This
     * is done by the operational firmware sending bootup notification.
     *
     * Booting into operational firmware should not take longer than
     * 5 seconds. However if that happens, then just fail the setup
     * since something went wrong.
     */
    IOReturn ret = waitForVendorEvent(INTEL_EV_BOOTUP, &event, 5000);
    if (ret != kIOReturnSuccess) {
        XYLog("Intel boot failed\n");
        if (ret == kIOReturnTimeout) {
            XYLog("Reset to bootloader\n");
            resetToBootloader();
        }
        return false;
    }
    XYLog("Notify: Device reboot done\n");
    return true;
}

bool BtIntel::
writeDDC(uint16_t id, const uint8_t *value, uint8_t len)
{
    uint8_t buf[CMD_BUF_MAX_SIZE];
    HciCommandHdr *cmd = (HciCommandHdr *)buf;
    
    if (len > CMD_BUF_MAX_SIZE - HCI_COMMAND_HDR_SIZE - 3) {
        return false;
    }
    /* Length (1 byte, of what follows), DDC ID (2 bytes) and value */
    cmd->opcode = OSSwapHostToLittleInt16(0xfc8b);
    cmd->len = len + 3;
    cmd->data[0] = len + 2;
    cmd->data[1] = (uint8_t)id;
    cmd->data[2] = (uint8_t)(id >> 8);
    memcpy(cmd->data + 3, value, len);
    return intelSendHCISync(cmd, NULL, 0, NULL, HCI_CMD_TIMEOUT);
}

bool BtIntel::
loadDDCConfig(const char *ddcFileName)
{
    const uint8_t *fw_ptr;
    uint8_t buf[CMD_BUF_MAX_SIZE];
    HciCommandHdr *cmd = (HciCommandHdr *)buf;
    
    OSData *fwData = requestFirmwareData(ddcFileName);
    
    if (fwData == NULL) {
        XYLog("DDC file not found: %s\n", ddcFileName);
        return false;
    }
    
    XYLog("Load DDC config: %s %d\n", ddcFileName, fwData->getLength());
    
#if defined(IBT_RUST)
    (void)fw_ptr;
    /* DDC file contains one or more DDC structure which has
     * Length (1 byte), DDC ID (2 bytes), and DDC value (Length - 2).
     */
    {
        const uint8_t *ddc = (const uint8_t *)fwData->getBytesNoCopy();
        size_t ddcLen = fwData->getLength(), pos = 0, entry = 0;
        while (true) {
            if (!ibt_fw_next_ddc({ ddc, ddcLen }, pos, &entry)) {
                XYLog("Malformed DDC file at offset %zu\n", pos);
                OSSafeReleaseNULL(fwData);
                return false;
            }
            if (!entry)
                break;
            cmd->opcode = OSSwapHostToLittleInt16(0xfc8b);
            cmd->len = (uint8_t)entry;
            memcpy(cmd->data, ddc + pos, entry);
            if (!intelSendHCISync(cmd, NULL, 0, NULL, HCI_INIT_TIMEOUT)) {
                XYLog("Failed to send Intel_Write_DDC\n");
                OSSafeReleaseNULL(fwData);
                return false;
            }
            pos += entry;
        }
    }
#else
    fw_ptr = (uint8_t *)fwData->getBytesNoCopy();
    
    /* DDC file contains one or more DDC structure which has
     * Length (1 byte), DDC ID (2 bytes), and DDC value (Length - 2).
     */
    while (fwData->getLength() > fw_ptr - (uint8_t *)fwData->getBytesNoCopy()) {
        size_t left = fwData->getLength() - (fw_ptr - (uint8_t *)fwData->getBytesNoCopy());
        size_t cmd_plen = fw_ptr[0] + sizeof(uint8_t);

        if (cmd_plen > left || cmd_plen > CMD_BUF_MAX_SIZE - HCI_COMMAND_HDR_SIZE) {
            XYLog("Malformed DDC file\n");
            OSSafeReleaseNULL(fwData);
            return false;
        }
        cmd->opcode = OSSwapHostToLittleInt16(0xfc8b);
        cmd->len = cmd_plen;
        memcpy(cmd->data, fw_ptr, cmd->len);
        if (!intelSendHCISync(cmd, NULL, 0, NULL, HCI_INIT_TIMEOUT)) {
            XYLog("Failed to send Intel_Write_DDC\n");
            OSSafeReleaseNULL(fwData);
            return false;
        }

        fw_ptr += cmd_plen;
    }
#endif
    OSSafeReleaseNULL(fwData);
    
    XYLog("Load DDC config done\n");
    return true;
}
