//
//  HostDefaults.h
//  IntelBTUnified
//
//  The defaults Linux' Bluetooth core sends to every controller after HCI_Reset (net/bluetooth/hci_sync.c) that save
//  power or air time. They do not survive the HCI_Reset of bluetoothd, so the firmware driver only works out the
//  values the controller supports (BtIntel::readHostDefaults()) and the deviceRequest hook of the Lilu plugin sends
//  them later, only those bluetoothd has not set itself. Opt-in: -ibthostdefaults.
//

#ifndef HostDefaults_h
#define HostDefaults_h

#include <stdint.h>

struct IbtHostDefaults {
    uint16_t linkPolicy;    /* HCI_Write_Default_Link_Policy_Settings: role switch, hold, sniff, park. 0: don't send */
    uint16_t leTxLen;       /* HCI_LE_Write_Suggested_Default_Data_Length. 0: don't send */
    uint16_t leTxTime;
    uint8_t  lePhys;        /* HCI_LE_Set_Default_PHY, transmit and receive. 0: don't send */
};

/* Written by the driver before it releases the controller, read by the hook when ibtHostDefaultsReady is set */
extern IbtHostDefaults ibtHostDefaults;
extern bool ibtHostDefaultsReady;

#define HCI_OP_WRITE_DEF_LINK_POLICY    0x080f
#define HCI_OP_LE_WRITE_DEF_DATA_LEN    0x2024
#define HCI_OP_LE_SET_DEFAULT_PHY       0x2031

#endif /* HostDefaults_h */
