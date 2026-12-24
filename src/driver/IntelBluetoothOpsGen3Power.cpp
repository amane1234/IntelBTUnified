//
//  IntelBluetoothOpsGen3Power.cpp
//  IntelBTUnified
//
//  What Linux' btintel_bootloader_setup_tlv() configures besides the DDC file, for USB controllers: the drive strength
//  of the BRI (btintel_set_dsbr()) and the transmit power the maker of the computer defines in ACPI, limits
//  (btintel_set_specific_absorption_rate(), BRDS) and antenna gain (btintel_set_ppag(), PPAG). None of them survives
//  a power cycle, so they are sent every time the firmware is loaded; as in Linux, none of them is sent when the
//  firmware was already running.
//

#include "IntelBluetoothOpsGen3.hpp"
#include "BootArgs.h"
#include "BtAcpi.h"
#include "Log.h"

#include <libkern/c++/OSNumber.h>

/* Domain of the Bluetooth entries of the ACPI packages */
#define ACPI_BT_DOMAIN          0x12

#define CNVI_BLAZARI            0x900
#define CNVI_GAP                0x910
#define CNVR_FMP2               0x910

#define HW_VARIANT_GAP          0x1c

struct SarLimits {
    uint32_t revision, enabled, incPowerMode;
    uint32_t chainA2400, br, edr2, edr3, le, le2M, leLR;
};

static bool
packageInt(OSArray *package, unsigned int index, uint32_t *value)
{
    OSNumber *num = OSDynamicCast(OSNumber, package->getObject(index));
    if (!num) {
        return false;
    }
    *value = num->unsigned32BitValue();
    return true;
}

/* The entry of the Bluetooth domain: { revision, { domain, ... }, ... } */
static OSArray *
bluetoothPackage(OSArray *package)
{
    uint32_t domain;
    for (unsigned int i = 1; i < package->getCount(); i++) {
        OSArray *entry = OSDynamicCast(OSArray, package->getObject(i));
        if (entry && packageInt(entry, 0, &domain) && domain == ACPI_BT_DOMAIN) {
            return entry;
        }
    }
    return NULL;
}

void IntelBluetoothOpsGen3::
setDsbr(IntelVersionTLV *ver)
{
    uint8_t buf[CMD_BUF_MAX_SIZE];
    HciCommandHdr *cmd = (HciCommandHdr *)buf;
    
    if (INTEL_HW_VARIANT(ver->cnvi_bt) != HW_VARIANT_GAP) {
        return;
    }
    /* Enable and value. The UEFI variable UefiCnvCommonDSBR, which replaces them on boards with another resistor, is not
     * read: Linux only trusts it when the UEFI locks it, and sends the default values otherwise, which it says is
     * required. */
    cmd->opcode = OSSwapHostToLittleInt16(0xfc0a);
    cmd->len = 2;
    cmd->data[0] = 0;
    cmd->data[1] = 0;
    if (!intelSendHCISync(cmd, NULL, 0, NULL, HCI_CMD_TIMEOUT)) {
        XYLog("Failed to send dsbr command\n");
    }
}

/* btintel_set_legacy_sar(): these entries take the limits without their three low bits */
bool IntelBluetoothOpsGen3::
sendLegacySar(const SarLimits *sar)
{
    uint8_t br = (uint8_t)sar->br >> 3, le = min(min((uint8_t)sar->le, (uint8_t)sar->leLR), (uint8_t)sar->le2M) >> 3;
    uint8_t edr[3] = { br, (uint8_t)((uint8_t)sar->edr2 >> 3), (uint8_t)((uint8_t)sar->edr3 >> 3) };
    
    return writeDDC(0x0131, &br, 1) && writeDDC(0x0132, &br, 1) && writeDDC(0x0133, &le, 1) &&
        writeDDC(0x0137, edr, 3) && writeDDC(0x0138, edr, 3) && writeDDC(0x013b, edr, 3) && writeDDC(0x013c, edr, 3);
}

/* btintel_set_mutual_sar() */
bool IntelBluetoothOpsGen3::
sendMutualSar(const SarLimits *sar)
{
    uint8_t increased = sar->revision == 1 && sar->incPowerMode == 0;
    uint8_t chainA = (uint8_t)sar->chainA2400, br = (uint8_t)sar->br, edr2 = (uint8_t)sar->edr2, edr3 = (uint8_t)sar->edr3;
    uint8_t le = min(min((uint8_t)sar->le, (uint8_t)sar->leLR), (uint8_t)sar->le2M) >> 3;
    uint8_t buf[CMD_BUF_MAX_SIZE];
    HciCommandHdr *cmd = (HciCommandHdr *)buf;
    
    if (!writeDDC(0x019e, &increased, 1) || (increased && !writeDDC(0x019f, &chainA, 1)) ||
        !writeDDC(0x01a0, &br, 1) || !writeDDC(0x01a1, &edr2, 1) || !writeDDC(0x01a2, &edr3, 1) ||
        !writeDDC(0x01a3, &le, 1)) {
        return false;
    }
    /* Intel SAR Enable */
    cmd->opcode = OSSwapHostToLittleInt16(0xfe25);
    cmd->len = 1;
    cmd->data[0] = 1;
    return intelSendHCISync(cmd, NULL, 0, NULL, HCI_CMD_TIMEOUT);
}

/* btintel_acpi_set_sar(). False when the computer defines limits that could not be applied. */
bool IntelBluetoothOpsGen3::
setSar(IntelVersionTLV *ver)
{
    uint32_t cnvi = INTEL_CNVX_TOP_TYPE(ver->cnvi_top), cnvr = INTEL_CNVX_TOP_TYPE(ver->cnvr_top);
    SarLimits sar = {};
    bool ok = false;
    
    OSArray *package = m_pUSBDeviceController->copyAcpiPackage("BRDS");
    if (!package) {
        return true;
    }
    OSArray *bt = bluetoothPackage(package);
    if (!bt) {
        package->release();
        return true;
    }
    
    if (packageInt(package, 0, &sar.revision) && packageInt(bt, 1, &sar.enabled)) {
        /* Revision 0: domain, enabled, BR, EDR2, EDR3, LE, LE 2M, LE LR
         * Revision 1: domain, enabled, increased power mode, 2.4 GHz chain A, and the same six */
        unsigned int first = sar.revision == 0 ? 2 : 4;
        if (sar.enabled != 1) {
            XYLog("BRDS: Bluetooth SAR is not enabled\n");
            ok = true;
        } else if (sar.revision > 1 || bt->getCount() != first + 6 ||
                   (sar.revision == 1 && (!packageInt(bt, 2, &sar.incPowerMode) || !packageInt(bt, 3, &sar.chainA2400))) ||
                   !packageInt(bt, first, &sar.br) || !packageInt(bt, first + 1, &sar.edr2) ||
                   !packageInt(bt, first + 2, &sar.edr3) || !packageInt(bt, first + 3, &sar.le) ||
                   !packageInt(bt, first + 4, &sar.le2M) || !packageInt(bt, first + 5, &sar.leLR)) {
            XYLog("BRDS: unsupported table (revision %u, %u elements)\n", sar.revision, bt->getCount());
        } else if (cnvi < CNVI_BLAZARI && cnvr < CNVR_FMP2) {
            ok = sendLegacySar(&sar);
            XYLog("BRDS: legacy Bluetooth SAR %s\n", ok ? "applied" : "failed");
        } else if (cnvi == CNVI_GAP || cnvr == CNVR_FMP2) {
            ok = sendMutualSar(&sar);
            XYLog("BRDS: mutual Bluetooth SAR %s\n", ok ? "applied" : "failed");
        } else {
            XYLog("BRDS: no SAR for this controller (0x%x, 0x%x)\n", cnvi, cnvr);
        }
    }
    package->release();
    return ok;
}

void IntelBluetoothOpsGen3::
setPpag(IntelVersionTLV *ver)
{
    uint8_t buf[CMD_BUF_MAX_SIZE];
    HciCommandHdr *cmd = (HciCommandHdr *)buf;
    uint32_t domain = 0, mode = 0;
    
    /* PPAG is not supported if CRF is HrP2, Jfp2, JfP1 */
    switch (INTEL_CNVX_TOP_TYPE(ver->cnvr_top)) {
        case 0x504:     /* Hrp2 */
        case 0x202:     /* Jfp2 */
        case 0x201:     /* Jfp1 */
            return;
    }
    
    OSArray *package = m_pUSBDeviceController->copyAcpiPackage("PPAG");
    if (!package) {
        return;
    }
    OSArray *table = package->getCount() == 2 ? OSDynamicCast(OSArray, package->getObject(1)) : NULL;
    bool valid = table && packageInt(table, 0, &domain) && packageInt(table, 1, &mode) && domain == ACPI_BT_DOMAIN;
    package->release();
    if (!valid) {
        XYLog("PPAG: no Bluetooth table\n");
        return;
    }
    
    /* Bit 0: enabled in the EU, bit 1: enabled in China */
    mode &= 0x03;
    if (!mode) {
        XYLog("PPAG: disabled by the computer\n");
        return;
    }
    cmd->opcode = OSSwapHostToLittleInt16(0xfe0b);
    cmd->len = 4;
    cmd->data[0] = (uint8_t)mode;
    cmd->data[1] = cmd->data[2] = cmd->data[3] = 0;
    if (intelSendHCISync(cmd, NULL, 0, NULL, HCI_CMD_TIMEOUT)) {
        XYLog("PPAG: enabled (mode %u)\n", mode);
    }
}

void IntelBluetoothOpsGen3::
setTransmitPower(IntelVersionTLV *ver)
{
    if (ibtBootArg("-ibtnoacpi")) {
        return;
    }
    /* Unlike Linux, no gain when the limits that go with it could not be applied. */
    if (!setSar(ver)) {
        XYLog("PPAG not enabled: the SAR limits were not applied\n");
        return;
    }
    setPpag(ver);
}
