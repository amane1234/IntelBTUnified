//
//  linux.h
//  IntelBluetoothFirmware
//
//  Created by qcwap on 2021/5/21.
//  Copyright © 2021 zxystd. All rights reserved.
//

#ifndef linux_h
#define linux_h

#include <IOKit/IOTypes.h>

typedef UInt16 __u16;
typedef UInt32 u32;
typedef UInt32 __u32;
typedef __u16 __le16;
typedef __u32 __le32;

#define __force

static inline __u32 __le32_to_cpup(const __le32 *p)
{
    return (__force __u32)*p;
}

static inline __u16 __le16_to_cpup(const __le16 *p)
{
    return (__force __u16)*p;
}

#define le32_to_cpup __le32_to_cpup
#define le16_to_cpup __le16_to_cpup

static inline u32 get_unaligned_le32(const void *p)
{
    return le32_to_cpup((__le32 *)p);
}

static inline u32 get_unaligned_le16(const void *p)
{
    return le16_to_cpup((__le16 *)p);
}

#endif /* linux_h */
