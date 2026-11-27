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

#define super OSObject
OSDefineMetaClassAndAbstractStructors(BtIntel, OSObject)

bool BtIntel::
initWithDevice(IOService *client, IOUSBHostDevice *dev, bool configure)
{
    XYLog("%s\n", __PRETTY_FUNCTION__);
    if (!super::init()) {
        return false;
    }
    
    m_pUSBDeviceController = new USBDeviceController();
    if (!m_pUSBDeviceController || !m_pUSBDeviceController->init(client, dev)) {
        return false;
    }
    if (configure && !m_pUSBDeviceController->initConfiguration()) {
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

bool BtIntel::
intelSendHCISync(HciCommandHdr *cmd, void *event, uint32_t eventBufSize, uint32_t *size, int timeout)
{
    return intelSendHCISyncEvent(cmd, event, eventBufSize, size, HCI_EV_CMD_COMPLETE, timeout);
}

bool BtIntel::
intelSendHCISyncEvent(HciCommandHdr *cmd, void *event, uint32_t eventBufSize, uint32_t *size, uint8_t syncEvent, int timeout)
{
    IOReturn ret;
    if ((ret = m_pUSBDeviceController->sendHCIRequest(cmd, timeout)) != kIOReturnSuccess) {
        XYLog("%s sendHCIRequest failed: %s %d\n", __FUNCTION__, m_pUSBDeviceController->stringFromReturn(ret), ret);
        return false;
    }
    uint8_t packet[2 + 255];
    uint64_t deadline;
    clock_interval_to_deadline(timeout, kMillisecondScale, &deadline);
    for (unsigned skipped = 0; skipped < 16; ++skipped) {
        uint64_t now = mach_absolute_time(), ns;
        if (now >= deadline)
            break;
        absolutetime_to_nanoseconds(deadline - now, &ns);
        uint32_t n = 0;
        ret = m_pUSBDeviceController->interruptPipeRead(packet, sizeof(packet), &n,
                                                       (ns + 999999) / 1000000);
        if (ret != kIOReturnSuccess || n < 2 || n != 2U + packet[1])
            return false;
        bool complete = packet[0] == HCI_EV_CMD_COMPLETE;
        bool status = packet[0] == HCI_EV_CMD_STATUS;
        if (complete || status) {
            // Command Complete without return parameters (e.g. the NOP the controller
            // sends after a reset) is 5 bytes; Command Status is always 6.
            if (n < 5 || (status && n != 6))
                return false;
            unsigned offset = complete ? 3 : 4;
            if ((packet[offset] | (packet[offset + 1] << 8)) != OSSwapLittleToHostInt16(cmd->opcode))
                continue;
            if (complete && n < 6)
                return false;
            if (packet[complete ? 5 : 2])
                return false;
        }
        if (packet[0] != syncEvent)
            continue;
        if (event) {
            if (n > eventBufSize)
                return false;
            memcpy(event, packet, n);
        }
        if (size)
            *size = n;
        return true;
    }
    return false;
}

bool BtIntel::
intelBulkHCISync(HciCommandHdr *cmd, void *event, uint32_t eventBufSize, uint32_t *size, int timeout)
{
//    XYLog("%s cmd: 0x%02x len: %d\n", __FUNCTION__, cmd->opcode, cmd->len);
    IOReturn ret;
    if ((ret = m_pUSBDeviceController->bulkWrite(cmd, HCI_COMMAND_HDR_SIZE + cmd->len, timeout)) != kIOReturnSuccess) {
        XYLog("%s bulkWrite failed: %s %d\n", __FUNCTION__, m_pUSBDeviceController->stringFromReturn(ret), ret);
        return false;
    }
    uint8_t response[257];
    uint32_t n = 0;
    if (size)
        *size = 0;
    ret = m_pUSBDeviceController->bulkPipeRead(response, sizeof(response), &n, timeout);
    if (ret || n < 6 || n != 2U + response[1] || response[0] != HCI_EV_CMD_COMPLETE ||
        (response[3] | (response[4] << 8)) != OSSwapLittleToHostInt16(cmd->opcode) || response[5])
        return false;
    if (event) {
        if (n > eventBufSize)
            return false;
        memcpy(event, response, n);
    }
    if (size)
        *size = n;
    return true;
}

bool BtIntel::
securedSend(uint8_t fragmentType, uint32_t len, const uint8_t *fragment)
{
    bool ret = true;
    uint8_t buf[CMD_BUF_MAX_SIZE];
    HciCommandHdr *hciCommand = (HciCommandHdr *)buf;
    
    while (len > 0) {
        uint8_t fragment_len = (len > 252) ? 252 : len;
        
        memset(buf, 0, sizeof(buf));
        hciCommand->opcode = OSSwapHostToLittleInt16(0xfc09);
        hciCommand->len = fragment_len + 1;
        hciCommand->data[0] = fragmentType;
        memcpy(hciCommand->data + 1, fragment, fragment_len);
        
        if (!(ret = intelBulkHCISync(hciCommand, NULL, 0, NULL, HCI_INIT_TIMEOUT))) {
            XYLog("secure send failed\n");
            return ret;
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

IOReturn BtIntel::
waitIntelNotification(uint8_t subevent, unsigned timeout)
{
    uint8_t packet[257];
    uint64_t deadline;
    clock_interval_to_deadline(timeout, kMillisecondScale, &deadline);
    for (unsigned skipped = 0; skipped < 16; ++skipped) {
        uint64_t now = mach_absolute_time(), ns;
        if (now >= deadline)
            break;
        absolutetime_to_nanoseconds(deadline - now, &ns);
        uint32_t n = 0;
        auto ret = m_pUSBDeviceController->interruptPipeRead(packet, sizeof(packet), &n,
                                                             (ns + 999999) / 1000000);
        if (ret != kIOReturnSuccess)
            return ret;
        if (n < 2 || n != 2U + packet[1])
            return kIOReturnError;
        if (packet[0] != 0xff || n < 3 || packet[2] != subevent)
            continue;
        // Like Linux (btintel_bootup / btintel_secure_send_result), a notification
        // with an unexpected size is ignored instead of failing the setup.
        if (subevent == 0x02) {
            // Bootup: zero, num_cmds, source, reset_type, reset_reason, ddc_status.
            if (n != 3 + sizeof(IntelBootUp))
                continue;
            return kIOReturnSuccess;
        }
        // Secure Send Result: result, opcode (little endian), status. Only the
        // result decides whether the image was accepted.
        if (n != 3 + sizeof(IntelSecureSendResult))
            continue;
        return packet[3] ? kIOReturnError : kIOReturnSuccess;
    }
    return kIOReturnTimeout;
}

bool BtIntel::
intelBoot(uint32_t bootAddr)
{
    if (!sendIntelReset(bootAddr)) {
        XYLog("Intel Soft Reset failed\n");
        resetToBootloader();
        return false;
    }
    
    /* The bootloader will not indicate when the device is ready. This
     * is done by the operational firmware sending bootup notification.
     *
     * Booting into operational firmware should not take longer than
     * 1 second. However if that happens, then just fail the setup
     * since something went wrong.
     */
    IOReturn ret = waitIntelNotification(0x02, 1000);
    if (ret == kIOReturnTimeout)
        resetToBootloader();
    return ret == kIOReturnSuccess;
}

bool BtIntel::
loadDDCConfig(const char *ddcFileName)
{
    uint8_t buf[sizeof(HciCommandHdr) + 255];
    HciCommandHdr *cmd = (HciCommandHdr *)buf;
    
    OSData *fwData = requestFirmwareData(ddcFileName);
    
    if (fwData == NULL) {
        XYLog("DDC file not found: %s\n", ddcFileName);
        return false;
    }
    
    XYLog("Load DDC config: %s %d\n", ddcFileName, fwData->getLength());
    
    const uint8_t *fw_ptr = (const uint8_t *)fwData->getBytesNoCopy();
    const uint8_t *fw_end = fw_ptr + fwData->getLength();
    
    /* DDC file contains one or more DDC structure which has
     * Length (1 byte), DDC ID (2 bytes), and DDC value (Length - 2).
     */
    while (fw_ptr < fw_end) {
        // The whole structure, length byte included, is the command parameter. A length
        // of 255 does not fit in one command (and used to wrap to 0: endless loop).
        size_t cmd_plen = (size_t)fw_ptr[0] + sizeof(uint8_t);
        if (fw_ptr[0] < 2 || cmd_plen > 255 || cmd_plen > (size_t)(fw_end - fw_ptr)) {
            XYLog("DDC file corrupted at offset %u\n",
                  (unsigned)(fw_ptr - (const uint8_t *)fwData->getBytesNoCopy()));
            OSSafeReleaseNULL(fwData);
            return false;
        }

        cmd->opcode = OSSwapHostToLittleInt16(0xfc8b);
        cmd->len = (uint8_t)cmd_plen;
        memcpy(cmd->data, fw_ptr, cmd_plen);
        if (!intelSendHCISync(cmd, NULL, 0, NULL, HCI_INIT_TIMEOUT)) {
            XYLog("Failed to send Intel_Write_DDC\n");
            OSSafeReleaseNULL(fwData);
            return false;
        }

        fw_ptr += cmd_plen;
    }
    OSSafeReleaseNULL(fwData);
    
    XYLog("Load DDC config done\n");
    return true;
}
