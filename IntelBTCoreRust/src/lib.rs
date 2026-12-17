//! The parts of IntelBTUnified's firmware driver that parse data, in Rust, with the C ABI of
//! src/driver/ibt_core.h:
//!   - tlv.rs: the TLV version information the controller sends (parseVersionTLV())
//!   - fw.rs:  the firmware files: boot parameters, header checks, Data fragments, DDC entries
//!
//! `no_std`, no allocation, no globals; the object needs nothing from the kernel except memset/memcpy.
//! `panic=abort` with a trapping panic handler. tests/ compares it with the C++ it replaced.

// `fuzzing` is set by cargo-fuzz (fuzz/): the crate then links into a std binary and uses its panic handler
#![cfg_attr(not(any(test, fuzzing)), no_std)]
#![allow(clippy::missing_safety_doc)]
#![deny(unsafe_op_in_unsafe_fn)]

pub mod fw;
pub mod tlv;

#[cfg(not(any(test, fuzzing)))]
#[panic_handler]
fn panic(_: &core::panic::PanicInfo) -> ! {
    // Nothing here should panic. Should one slip in, trap (a kernel panic with a fault address) instead of hanging.
    #[cfg(target_arch = "x86_64")]
    unsafe {
        core::arch::asm!("ud2", options(noreturn))
    }
    #[cfg(not(target_arch = "x86_64"))]
    loop {}
}

/// `len` bytes at `p`; empty for a null pointer or a zero length
///
/// # Safety
/// Unless `p` is null or `len` is 0, `p` points to `len` readable bytes.
unsafe fn bytes<'a>(p: *const u8, len: usize) -> &'a [u8] {
    if p.is_null() || len == 0 {
        &[]
    } else {
        // SAFETY: the caller's contract above
        unsafe { core::slice::from_raw_parts(p, len) }
    }
}

/// parseVersionTLV(): false when the data ended inside a TLV (the TLVs before it were taken)
#[no_mangle]
pub unsafe extern "C" fn ibt_parse_version_tlv(version: *mut tlv::VersionTlv, data: *const u8, len: usize) -> bool {
    // SAFETY: the caller passes an initialised VersionTlv (or null) and `len` readable bytes at `data`
    let (version, data) = unsafe { (version.as_mut(), bytes(data, len)) };
    match version {
        Some(v) => tlv::parse(v, data),
        None => false,
    }
}

/// firmwareVersion(): the Write Boot Params command of the file, false when there is none
#[no_mangle]
pub unsafe extern "C" fn ibt_fw_boot_params(fw: *const u8, len: usize, out: *mut fw::BootParams) -> bool {
    if out.is_null() {
        return false;
    }
    // SAFETY: the caller passes `len` readable bytes at `fw`
    match fw::boot_params(unsafe { bytes(fw, len) }) {
        Some(p) => {
            // SAFETY: the caller passes a writable BootParams
            unsafe { out.write(p) };
            true
        }
        None => false,
    }
}

/// The header checks of IntelBluetoothOpsGen3::downloadFirmwareData(): an IBT_FW_PLAN_* value
#[no_mangle]
pub unsafe extern "C" fn ibt_fw_plan(fw: *const u8, len: usize, hw_variant: u8, sbe_type: u8) -> u32 {
    // SAFETY: the caller passes `len` readable bytes at `fw`
    fw::plan(unsafe { bytes(fw, len) }, hw_variant, sbe_type)
}

/// One Data fragment from pos: true with its length (0 at the end), false for a malformed file
#[no_mangle]
pub unsafe extern "C" fn ibt_fw_next_fragment(fw: *const u8, len: usize, pos: usize, frag_len: *mut usize) -> bool {
    // SAFETY: the caller passes `len` readable bytes at `fw`
    let n = fw::next_fragment(unsafe { bytes(fw, len) }, pos);
    // SAFETY: the caller passes a writable usize or null
    unsafe { write_length(n, frag_len) }
}

/// One DDC entry from pos: true with its length (0 at the end), false for a malformed file
#[no_mangle]
pub unsafe extern "C" fn ibt_fw_next_ddc(fw: *const u8, len: usize, pos: usize, entry_len: *mut usize) -> bool {
    // SAFETY: the caller passes `len` readable bytes at `fw`
    let n = fw::next_ddc(unsafe { bytes(fw, len) }, pos);
    // SAFETY: the caller passes a writable usize or null
    unsafe { write_length(n, entry_len) }
}

/// True with `*out = n` for Some(n) and a non-null `out`; false otherwise, with nothing written
///
/// # Safety
/// `out` is null or writable.
unsafe fn write_length(n: Option<usize>, out: *mut usize) -> bool {
    match n {
        Some(n) if !out.is_null() => {
            // SAFETY: the caller's contract above
            unsafe { *out = n };
            true
        }
        _ => false,
    }
}
