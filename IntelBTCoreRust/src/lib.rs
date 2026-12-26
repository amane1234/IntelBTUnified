//! The parts of IntelBTUnified's firmware driver that parse data, in Rust, with the C ABI of
//! src/driver/ibt_core.h:
//!   - event.rs: the events the controller answers with
//!   - tlv.rs:   the TLV version information it sends (parseVersionTLV())
//!   - fw.rs:    the firmware files: boot parameters, header checks, Data fragments, DDC entries
//!   - ffi.rs:   the C ABI, and all the unsafe code there is; the others forbid it
//!
//! `no_std`, no allocation, no globals; the object needs nothing from the kernel except memset/memcpy.
//! `panic=abort` with a trapping panic handler. tests/ compares it with the C++ it replaced.

// `fuzzing` is set by cargo-fuzz (fuzz/): the crate then links into a std binary and uses its panic handler
#![cfg_attr(not(any(test, fuzzing)), no_std)]
#![deny(unsafe_code)]

pub mod event;
#[allow(unsafe_code)]
mod ffi;
pub mod fw;
pub mod tlv;
