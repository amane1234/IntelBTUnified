//! cargo +nightly fuzz run event: any transfer from the controller must give an event that lies inside it.
#![no_main]
use ibt_core::event::parse;
use libfuzzer_sys::fuzz_target;

fuzz_target!(|data: &[u8]| {
    let event = parse(data);
    assert!(event.len as usize <= data.len() && event.params + event.params_len <= event.len);
});
