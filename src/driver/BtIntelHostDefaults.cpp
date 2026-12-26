//
//  BtIntelHostDefaults.cpp
//  IntelBTUnified
//
//  See HostDefaults.h
//

#include "Log.h"
#include "BtIntel.h"
#include "HostDefaults.h"

IbtHostDefaults ibtHostDefaults;
bool ibtHostDefaultsReady = false;

#define HCI_OP_READ_LOCAL_COMMANDS      0x1002
#define HCI_OP_READ_LOCAL_FEATURES      0x1003
#define HCI_OP_READ_BD_ADDR             0x1009
#define HCI_OP_LE_READ_LOCAL_FEATURES   0x2003
#define HCI_OP_LE_READ_MAX_DATA_LEN     0x202f

/* HCI_LE_Write_Suggested_Default_Data_Length accepts no more than this on the 1M, 2M and Coded PHYs */
#define LE_MAX_TX_LEN       0x00fb
#define LE_MAX_TX_TIME      0x4290
#define LE_MIN_TX_LEN       0x001b

#define LE_PHY_1M           0x01
#define LE_PHY_2M           0x02
#define LE_PHY_CODED        0x04

/* A command without parameters; its answer has to have status 0 and at least len bytes after it */
bool BtIntel::
readCommand(uint16_t opcode, uint8_t *data, uint32_t len)
{
    uint8_t buf[CMD_BUF_MAX_SIZE];
    ibt_event answer;
    HciCommandHdr cmd = {
        .opcode = OSSwapHostToLittleInt16(opcode),
        .len = 0,
    };
    
    memset(buf, 0, sizeof(buf));
    if (!intelSendHCISync(&cmd, buf, sizeof(buf), &answer, HCI_CMD_TIMEOUT)) {
        return false;
    }
    /* The status, then the data */
    if (answer.status != 0 || answer.params_len < 1 + len) {
        XYLog("%s 0x%04x: status 0x%02x, %u bytes\n", __FUNCTION__, opcode, answer.status, answer.params_len);
        return false;
    }
    memcpy(data, buf + answer.params + 1, len);
    return true;
}

void BtIntel::
checkBdaddr()
{
    /* For some Intel based controllers, the default Bluetooth device address 00:03:19:9E:8B:00 can be found. These
     * controllers are fully operational, but have the danger of duplicate addresses and that in turn can cause
     * problems with Bluetooth operation.
     */
    static const uint8_t intelDefault[6] = { 0x00, 0x8b, 0x9e, 0x19, 0x03, 0x00 };
    uint8_t addr[6];
    
    if (readCommand(HCI_OP_READ_BD_ADDR, addr, sizeof(addr)) && memcmp(addr, intelDefault, sizeof(addr)) == 0) {
        XYLog("Found Intel default device address: another controller may have the same one\n");
    }
}

void BtIntel::
readHostDefaults()
{
    uint8_t commands[64], features[8], leFeatures[8], maxLen[4];
    IbtHostDefaults d = {};
    
    __atomic_store_n(&ibtHostDefaultsReady, false, __ATOMIC_RELEASE);
    
    if (!readCommand(HCI_OP_READ_LOCAL_COMMANDS, commands, sizeof(commands)) ||
        !readCommand(HCI_OP_READ_LOCAL_FEATURES, features, sizeof(features))) {
        return;
    }
    
    /* hci_setup_link_policy_sync() */
    if (commands[5] & 0x10) {
        if (features[0] & 0x20)
            d.linkPolicy |= 0x0001;     /* role switch */
        if (features[0] & 0x40)
            d.linkPolicy |= 0x0002;     /* hold */
        if (features[0] & 0x80)
            d.linkPolicy |= 0x0004;     /* sniff */
        if (features[1] & 0x01)
            d.linkPolicy |= 0x0008;     /* park */
    }
    
    if (readCommand(HCI_OP_LE_READ_LOCAL_FEATURES, leFeatures, sizeof(leFeatures))) {
        /* hci_le_set_write_def_data_len_sync() */
        if ((leFeatures[0] & 0x20) && readCommand(HCI_OP_LE_READ_MAX_DATA_LEN, maxLen, sizeof(maxLen))) {
            uint16_t len = maxLen[0] | maxLen[1] << 8, time = maxLen[2] | maxLen[3] << 8;
            if (len > LE_MIN_TX_LEN) {
                d.leTxLen = len > LE_MAX_TX_LEN ? LE_MAX_TX_LEN : len;
                d.leTxTime = time > LE_MAX_TX_TIME ? LE_MAX_TX_TIME : time;
            }
        }
        /* hci_le_set_default_phy_sync() */
        if (commands[35] & 0x20) {
            d.lePhys = LE_PHY_1M;
            if (leFeatures[1] & 0x01)
                d.lePhys |= LE_PHY_2M;
            if ((leFeatures[1] & 0x08) && !m_codedPhyBroken)
                d.lePhys |= LE_PHY_CODED;
        }
    }
    
    XYLog("Host defaults: link policy 0x%04x, LE data length %u (%u us), LE PHYs 0x%02x\n",
          d.linkPolicy, d.leTxLen, d.leTxTime, d.lePhys);
    ibtHostDefaults = d;
    __atomic_store_n(&ibtHostDefaultsReady, true, __ATOMIC_RELEASE);
}
