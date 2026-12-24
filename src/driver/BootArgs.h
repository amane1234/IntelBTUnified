//
//  BootArgs.h
//  IntelBTUnified
//
//  Boot-args of the firmware driver (the Lilu plugin reads its own with checkKernelArgument()).
//

#ifndef BootArgs_h
#define BootArgs_h

#include <pexpert/pexpert.h>

static inline bool ibtBootArg(const char *name)
{
    int value[16];
    return PE_parse_boot_argn(name, value, sizeof(value));
}

#endif /* BootArgs_h */
