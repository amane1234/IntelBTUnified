//! The C ABI of src/driver/ibt_core.h. All the unsafe code of the crate is here: the conversion of a pointer and a
//! length of the driver into a slice, and the trap of the panic handler. Everything else is checked by the compiler.
//!
//! What the driver gets back is a value or goes to an `Option<&mut T>`, which in C is a pointer that may be null.

use crate::{event, fw, tlv};
use core::marker::PhantomData;

/// ibt_bytes: bytes of the driver, borrowed for a call. The fields are private: only C makes one.
#[repr(C)]
pub struct Bytes<'a> {
    data: *const u8,
    len: usize,
    borrow: PhantomData<&'a [u8]>,
}

impl<'a> Bytes<'a> {
    /// The bytes; none for a null pointer
    fn get(self) -> &'a [u8] {
        if self.data.is_null() || self.len == 0 {
            return &[];
        }
        // SAFETY: ibt_core.h asks for `len` readable bytes at `data` that do not change during the call
        unsafe { core::slice::from_raw_parts(self.data, self.len) }
    }
}

#[cfg(not(any(test, fuzzing)))]
#[panic_handler]
fn panic(_: &core::panic::PanicInfo) -> ! {
    // Nothing here should panic. Should one slip in, trap (a kernel panic with a fault address) instead of hanging.
    #[cfg(target_arch = "x86_64")]
    // SAFETY: an invalid instruction does not return and touches nothing
    unsafe {
        core::arch::asm!("ud2", options(noreturn))
    }
    #[cfg(not(target_arch = "x86_64"))]
    loop {}
}

/// Writes the value there is, if there is somewhere to; false when either is missing
fn store<T>(value: Option<T>, out: Option<&mut T>) -> bool {
    match (value, out) {
        (Some(value), Some(out)) => {
            *out = value;
            true
        }
        _ => false,
    }
}

/// The event at the start of a transfer
#[no_mangle]
pub extern "C" fn ibt_parse_event(transfer: Bytes) -> event::Event {
    event::parse(transfer.get())
}

/// parseVersionTLV(): false when the data ended inside a TLV (the TLVs before it were taken)
#[no_mangle]
pub extern "C" fn ibt_parse_version_tlv(version: Option<&mut tlv::VersionTlv>, data: Bytes) -> bool {
    version.is_some_and(|version| tlv::parse(version, data.get()))
}

/// firmwareVersion(): the Write Boot Params command of the file, false when there is none
#[no_mangle]
pub extern "C" fn ibt_fw_boot_params(fw: Bytes, out: Option<&mut fw::BootParams>) -> bool {
    store(fw::boot_params(fw.get()), out)
}

/// The header checks of IntelBluetoothOpsGen3::downloadFirmwareData(): an IBT_FW_PLAN_* value
#[no_mangle]
pub extern "C" fn ibt_fw_plan(fw: Bytes, hw_variant: u8, sbe_type: u8) -> u32 {
    fw::plan(fw.get(), hw_variant, sbe_type)
}

/// One Data fragment from pos: true with its length (0 at the end), false for a malformed file
#[no_mangle]
pub extern "C" fn ibt_fw_next_fragment(fw: Bytes, pos: usize, frag_len: Option<&mut usize>) -> bool {
    store(fw::next_fragment(fw.get(), pos), frag_len)
}

/// One DDC entry from pos: true with its length (0 at the end), false for a malformed file
#[no_mangle]
pub extern "C" fn ibt_fw_next_ddc(fw: Bytes, pos: usize, entry_len: Option<&mut usize>) -> bool {
    store(fw::next_ddc(fw.get(), pos), entry_len)
}

#[cfg(test)]
mod tests {
    use super::*;
    use core::mem::size_of;

    fn lend(bytes: &[u8]) -> Bytes<'_> {
        Bytes { data: bytes.as_ptr(), len: bytes.len(), borrow: PhantomData }
    }

    #[test]
    fn nulls() {
        let none = || Bytes { data: core::ptr::null(), len: 100, borrow: PhantomData };
        assert_eq!(ibt_parse_event(none()), event::Event::default());
        assert!(!ibt_parse_version_tlv(None, lend(&[0])));
        assert!(!ibt_fw_boot_params(lend(&[0x0e, 0xfc, 7, 1, 2, 3, 4, 5, 6, 7]), None));
        assert!(!ibt_fw_next_ddc(lend(&[2, 1, 2]), 0, None));
        let mut len = 9;
        assert!(ibt_fw_next_fragment(none(), 0, Some(&mut len)) && len == 0);
    }

    #[test]
    fn values() {
        let mut len = 0;
        assert!(ibt_fw_next_ddc(lend(&[2, 1, 2]), 0, Some(&mut len)) && len == 3);
        let mut boot = fw::BootParams::default();
        assert!(ibt_fw_boot_params(lend(&[0x0e, 0xfc, 7, 1, 0, 0, 0, 5, 6, 7]), Some(&mut boot)));
        assert_eq!((boot.boot_addr, boot.build_num), (1, 5));
        // the layout ibt_core.h declares
        assert_eq!((size_of::<event::Event>(), size_of::<Bytes>(), size_of::<fw::BootParams>()), (14, 16, 8));
        assert_eq!(size_of::<tlv::VersionTlv>(), 45);
    }
}
