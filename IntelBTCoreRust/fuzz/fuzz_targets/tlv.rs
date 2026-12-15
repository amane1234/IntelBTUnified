//! cargo +nightly fuzz run tlv: any version event from the controller must parse without a panic (a trap in the
//! kext).
#![no_main]
use ibt_core::tlv::{parse, VersionTlv};
use libfuzzer_sys::fuzz_target;

fuzz_target!(|data: &[u8]| {
    let mut v = VersionTlv::default();
    let _ = parse(&mut v, data);
});
