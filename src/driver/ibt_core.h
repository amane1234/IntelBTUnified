//
//  ibt_core.h
//  IntelBTUnified
//
//  The parts of the firmware driver that parse data, implemented in Rust (IntelBTCoreRust, linked as
//  build/obj/ibt_core.o): the events and the TLV version information the controller sends, and the pieces of the
//  .sfi and .ddc firmware files. Every offset and length is checked against the data. `make RUST=0` keeps the C++
//  (IBT_RUST is then not defined). tests/ compares the two (`make -C tests`).
//

#ifndef ibt_core_h
#define ibt_core_h

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#if !defined(IBT_RUST_NO)
#define IBT_RUST 1
#endif

#ifdef __cplusplus
extern "C" {
#endif

/* Bytes to read, which have to stay as they are during the call. data may be NULL: there are none then. */
typedef struct {
	const uint8_t *data;
	size_t len;
} ibt_bytes;

/* The event at the start of a transfer. The pointers of the other functions are to initialised variables. */
#define IBT_EVENT_OTHER             0 /* anything else, or too short for what it says it is */
#define IBT_EVENT_COMMAND_END       1 /* Command Complete, or a Command Status with an error: opcode, status */
#define IBT_EVENT_VENDOR            2 /* Intel's: vendor (INTEL_EV_*); result and status, for INTEL_EV_SECURE_SEND */
typedef struct {
	uint8_t kind, code, status, vendor, result, reserved;
	uint16_t opcode;
	uint16_t len;        /* the bytes of the event, 0 when there is not even a header */
	uint16_t params;     /* Command Complete: where its return parameters are in the transfer, status first */
	uint16_t params_len; /* and their bytes, all of them inside the transfer; 0 for a Command Status */
} ibt_event;
ibt_event ibt_parse_event(ibt_bytes transfer);

/* parseVersionTLV(): version is an IntelVersionTLV (45 bytes, packed); data starts with the status byte.
 * false when the data ended inside a TLV (the TLVs before it were taken). */
bool ibt_parse_version_tlv(void *version, ibt_bytes data);

/* The HCI_Intel_Write_Boot_Params command of a .sfi file */
typedef struct {
	uint32_t boot_addr;
	uint8_t build_num, build_ww, build_yy, reserved;
} ibt_boot_params;

/* firmwareVersion(): false when the file has no complete Write Boot Params command */
bool ibt_fw_boot_params(ibt_bytes fw, ibt_boot_params *out);

/* IntelBluetoothOpsGen3::downloadFirmwareData() after the version check */
#define IBT_FW_PLAN_NOTHING         0 /* nothing to send (hardware variants 0x15, 0x16; unknown SBE type) */
#define IBT_FW_PLAN_RSA             1 /* RSA header, payload from 644 */
#define IBT_FW_PLAN_RSA_SKIP_ECDSA  2 /* RSA header, payload from 964 */
#define IBT_FW_PLAN_ECDSA           3 /* ECDSA header at 644, payload from 964 */
#define IBT_FW_PLAN_INVALID         4 /* wrong CSS header version, SBE type or ECDSA header */
#define IBT_FW_PLAN_TOO_SHORT       5 /* the file is too short for its headers */
uint32_t ibt_fw_plan(ibt_bytes fw, uint8_t hw_variant, uint8_t sbe_type);

/* downloadFirmwarePayload(): the Data fragment at pos (its length, 0 at the end); false for a malformed file */
bool ibt_fw_next_fragment(ibt_bytes fw, size_t pos, size_t *frag_len);

/* loadDDCConfig(): the DDC entry at pos (its length, 0 at the end); false for a malformed file */
bool ibt_fw_next_ddc(ibt_bytes fw, size_t pos, size_t *entry_len);

#ifdef __cplusplus
}
#endif

#endif /* ibt_core_h */
