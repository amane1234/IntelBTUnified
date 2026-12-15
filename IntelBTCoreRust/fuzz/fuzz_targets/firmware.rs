//! cargo +nightly fuzz run firmware: any firmware file must give fragments and DDC entries inside the file, and
//! the walks must end.
#![no_main]
use ibt_core::fw;
use libfuzzer_sys::fuzz_target;

fuzz_target!(|d: (u8, u8, u16, &[u8])| {
    let (hw, sbe, start, data) = d;
    let _ = fw::boot_params(data);
    let _ = fw::plan(data, hw, sbe);
    let mut pos = start as usize % (data.len() + 1);
    while let Some(n) = fw::next_fragment(data, pos) {
        if n == 0 {
            break;
        }
        assert!(n % 4 == 0 && pos + n <= data.len());
        pos += n;
    }
    let mut pos = 0;
    while let Some(n) = fw::next_ddc(data, pos) {
        if n == 0 {
            break;
        }
        assert!(n <= fw::DDC_MAX && pos + n <= data.len());
        pos += n;
    }
});
