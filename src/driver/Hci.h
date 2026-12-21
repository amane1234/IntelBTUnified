/** @file
  Copyright (c) 2020 zxystd. All rights reserved.
  SPDX-License-Identifier: GPL-3.0-only
**/

//
//  Hci.h
//  IntelBluetoothFirmware
//
//  Created by zxystd on 2019/11/17.
//  Copyright © 2019 zxystd. All rights reserved.
//

#ifndef Hci_h
#define Hci_h

typedef struct __attribute__((packed))
{
    uint16_t    opcode;    /* OCF & OGF */
    uint8_t     len;
    uint8_t     data[];
} HciCommandHdr;

typedef struct __attribute__((packed))
{
    uint8_t     evt;
    uint8_t     len;
} HciEventHdr;

typedef struct __attribute__((packed)) 
{
    HciEventHdr evt;
    uint8_t     numCommands;
    uint16_t    opcode;
    uint8_t     data[];
} HciResponse;


/* HCI events */
#define HCI_EV_CMD_COMPLETE     0x0e
#define HCI_EV_CMD_STATUS       0x0f
#define HCI_EV_VENDOR           0xff

/* Intel vendor events: the byte after the event header (HciResponse.numCommands) */
#define INTEL_EV_BOOTUP         0x02
#define INTEL_EV_SECURE_SEND    0x06

/* HCI timeouts (ms) */
#define HCI_INIT_TIMEOUT        10000   /* 10 seconds */
#define HCI_CMD_TIMEOUT         2000    /*  2 seconds */

#define HCI_OP_RESET            0x0c03

/* ---- HCI Packet structures ---- */
#define HCI_COMMAND_HDR_SIZE 3
#define HCI_EVENT_HDR_SIZE   2

#endif /* Hci_h */
