//
//  BtAcpi.h
//  IntelBTUnified
//

#ifndef BtAcpi_h
#define BtAcpi_h

#include <libkern/c++/OSArray.h>
#include <IOKit/usb/IOUSBHostDevice.h>

/* Evaluates method of the ACPI device of the USB port dev is plugged into, as Linux' ACPI companion of a USB device.
 * The package it returns, to be released by the caller; NULL when the port, the method or the package is missing. */
OSArray *ibtCopyAcpiPackage(IOUSBHostDevice *dev, const char *method);

#endif /* BtAcpi_h */
