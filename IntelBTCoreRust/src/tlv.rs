//! The TLV version information of Intel controllers from TyP on (parseVersionTLV() of IntelBluetoothOpsGen3.cpp,
//! after Linux' btintel_parse_version_tlv()): the parameters of the HCI_Intel_Read_Version event, as the
//! controller sends them over USB.
//!
//! Differences from the C++, made on purpose (both only for data that does not follow the format):
//!   - a TLV is only read when its header and value lie inside the data; the C++ read past the end of the
//!     256-byte event buffer when a length did not fit;
//!   - a field is only taken from a TLV long enough for it; the C++ read past the TLV;
//!   - the OTP BD address takes at most its 6 bytes; the C++ copied the TLV's length (up to 255 bytes) into the
//!     6-byte field, past the end of the structure on the stack.
#![forbid(unsafe_code)]

/// IntelVersionTLV (BtIntel.h), packed: the fields at their offsets
#[repr(C, packed)]
#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
pub struct VersionTlv {
    pub cnvi_top: u32,
    pub cnvr_top: u32,
    pub cnvi_bt: u32,
    pub cnvr_bt: u32,
    pub dev_rev_id: u16,
    pub img_type: u8,
    pub timestamp: u16,
    pub build_type: u8,
    pub build_num: u32,
    pub secure_boot: u8,
    pub otp_lock: u8,
    pub api_lock: u8,
    pub debug_lock: u8,
    pub min_fw_build_nn: u8,
    pub min_fw_build_cw: u8,
    pub min_fw_build_yy: u8,
    pub limited_cce: u8,
    pub sbe_type: u8,
    pub git_sha1: u32,
    pub otp_bd_addr: [u8; 6],
}

// IntelBluetoothOpsGen3.hpp
const CNVI_TOP: u8 = 0x10;
const CNVR_TOP: u8 = 0x11;
const CNVI_BT: u8 = 0x12;
const CNVR_BT: u8 = 0x13;
const DEV_REV_ID: u8 = 0x16;
const IMAGE_TYPE: u8 = 0x1c;
const TIME_STAMP: u8 = 0x1d;
const BUILD_TYPE: u8 = 0x1e;
const BUILD_NUM: u8 = 0x1f;
const SECURE_BOOT: u8 = 0x28;
const OTP_LOCK: u8 = 0x2a;
const API_LOCK: u8 = 0x2b;
const DEBUG_LOCK: u8 = 0x2c;
const MIN_FW: u8 = 0x2d;
const LIMITED_CCE: u8 = 0x2e;
const SBE_TYPE: u8 = 0x2f;
const OTP_BDADDR: u8 = 0x30;
const GIT_SHA1: u8 = 0x32;

fn le16(v: &[u8]) -> Option<u16> {
    Some(u16::from_le_bytes(v.get(..2)?.try_into().ok()?))
}
fn le32(v: &[u8]) -> Option<u32> {
    Some(u32::from_le_bytes(v.get(..4)?.try_into().ok()?))
}

/// Updates version from data: the Command Complete status byte, then TLVs (type, length, value). The fields of
/// TLVs that are not present keep their values. Returns false when the data ended inside a TLV (the TLVs
/// before it were taken); parseVersionTLV() logs that and goes on, as it did before.
pub fn parse(version: &mut VersionTlv, data: &[u8]) -> bool {
    // the Command Complete status
    let Some(mut rest) = data.get(1..) else { return true };
    while !rest.is_empty() {
        let (Some(&ty), Some(&len)) = (rest.first(), rest.get(1)) else { return false };
        let Some(val) = rest.get(2..2 + len as usize) else { return false };
        let b = |i: usize| val.get(i).copied();
        match ty {
            CNVI_TOP => le32(val).map(|x| version.cnvi_top = x),
            CNVR_TOP => le32(val).map(|x| version.cnvr_top = x),
            CNVI_BT => le32(val).map(|x| version.cnvi_bt = x),
            CNVR_BT => le32(val).map(|x| version.cnvr_bt = x),
            DEV_REV_ID => le16(val).map(|x| version.dev_rev_id = x),
            IMAGE_TYPE => b(0).map(|x| version.img_type = x),
            // the running firmware's calendar week and year
            TIME_STAMP => le16(val).map(|x| {
                version.min_fw_build_cw = val[0];
                version.min_fw_build_yy = val[1];
                version.timestamp = x;
            }),
            BUILD_TYPE => b(0).map(|x| version.build_type = x),
            // the running firmware's build number
            BUILD_NUM => le32(val).map(|x| {
                version.min_fw_build_nn = val[0];
                version.build_num = x;
            }),
            SECURE_BOOT => b(0).map(|x| version.secure_boot = x),
            OTP_LOCK => b(0).map(|x| version.otp_lock = x),
            API_LOCK => b(0).map(|x| version.api_lock = x),
            DEBUG_LOCK => b(0).map(|x| version.debug_lock = x),
            MIN_FW => val.get(..3).map(|v| {
                version.min_fw_build_nn = v[0];
                version.min_fw_build_cw = v[1];
                version.min_fw_build_yy = v[2];
            }),
            LIMITED_CCE => b(0).map(|x| version.limited_cce = x),
            SBE_TYPE => b(0).map(|x| version.sbe_type = x),
            OTP_BDADDR => {
                let n = val.len().min(6);
                let mut addr = version.otp_bd_addr;
                addr[..n].copy_from_slice(&val[..n]);
                version.otp_bd_addr = addr;
                Some(())
            }
            GIT_SHA1 => le32(val).map(|x| version.git_sha1 = x),
            _ => Some(()),
        };
        rest = &rest[2 + len as usize..];
    }
    true
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn ax210_like() {
        // status, CNVI_BT, IMAGE_TYPE, TIME_STAMP, BUILD_NUM, SBE_TYPE, OTP_BDADDR with 8 bytes
        let mut d = vec![0u8];
        d.extend_from_slice(&[0x12, 4, 0x10, 0x00, 0x37, 0x00]);
        d.extend_from_slice(&[0x1c, 1, 0x01]);
        d.extend_from_slice(&[0x1d, 2, 0x2b, 0x17]);
        d.extend_from_slice(&[0x1f, 4, 0x05, 0, 0, 0]);
        d.extend_from_slice(&[0x2f, 1, 0x01]);
        d.extend_from_slice(&[0x30, 8, 1, 2, 3, 4, 5, 6, 7, 8]);
        let mut v = VersionTlv::default();
        assert!(parse(&mut v, &d));
        assert_eq!({ v.cnvi_bt }, 0x0037_0010);
        assert_eq!((v.img_type, v.min_fw_build_cw, v.min_fw_build_yy, v.min_fw_build_nn), (1, 0x2b, 0x17, 5));
        assert_eq!((v.sbe_type, v.otp_bd_addr), (1, [1, 2, 3, 4, 5, 6]));
        // a TLV that runs past the end
        let mut v = VersionTlv::default();
        assert!(!parse(&mut v, &[0, 0x1c, 5, 1]));
        assert_eq!(v.img_type, 0);
        // a value too short for its field
        assert!(parse(&mut v, &[0, 0x12, 2, 1, 2]));
        assert_eq!({ v.cnvi_bt }, 0);
        assert_eq!(core::mem::size_of::<VersionTlv>(), 45);
    }
}
