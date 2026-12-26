//! The firmware files of Gen2/Gen3 controllers (.sfi, .ddc in fw/, compressed into the kext): where their
//! pieces are and what to send, from IntelBluetoothOpsGen2.cpp, IntelBluetoothOpsGen3.cpp and BtIntel.cpp.
//! The driver sends the pieces; here every offset and length is checked against the file.
//!
//!   - boot_params(): firmwareVersion(), the HCI_Intel_Write_Boot_Params command of the .sfi
//!   - plan(): the header checks of IntelBluetoothOpsGen3::downloadFirmwareData()
//!   - next_fragment(): one Data fragment of downloadFirmwarePayload()
//!   - next_ddc(): one entry of loadDDCConfig()
//!
//! Same results as the C++ for well-formed files. Differences, made on purpose, for malformed ones: a command
//! or DDC entry that runs past the end of the file and a file too short for the headers it declares stop with
//! an error instead of reading past the file; a DDC entry longer than the 253 bytes its command buffer holds
//! (loadDDCConfig() wrote up to 2 bytes past its 256-byte stack buffer, and looped forever on a length byte of
//! 255) is an error too.
#![forbid(unsafe_code)]

/// FWCommandHdr / HciCommandHdr: opcode (2), parameter length (1)
const CMD_HDR: usize = 3;
const CMD_WRITE_BOOT_PARAMS: u16 = 0xfc0e;
pub const RSA_HEADER_LEN: usize = 644;
pub const ECDSA_OFFSET: usize = 644;
pub const ECDSA_HEADER_LEN: usize = 320;
const CSS_HEADER_OFFSET: usize = 8;
/// CMD_BUF_MAX_SIZE (256) less the command header
pub const DDC_MAX: usize = 256 - CMD_HDR;

/// cmd_write_boot_params: boot address and the firmware build (number, week, year)
#[repr(C)]
#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
pub struct BootParams {
    pub boot_addr: u32,
    pub build_num: u8,
    pub build_ww: u8,
    pub build_yy: u8,
    pub reserved: u8,
}

/// The first Write Boot Params command of the file, None when there is none before the end (or before a command
/// that runs past it)
pub fn boot_params(fw: &[u8]) -> Option<BootParams> {
    let mut pos = 0usize;
    while pos < fw.len() {
        let hdr = fw.get(pos..pos + CMD_HDR)?;
        let opcode = u16::from_le_bytes([hdr[0], hdr[1]]);
        let len = hdr[2] as usize;
        if opcode == CMD_WRITE_BOOT_PARAMS {
            let p = fw.get(pos + CMD_HDR..pos + CMD_HDR + 7)?;
            return Some(BootParams {
                boot_addr: u32::from_le_bytes([p[0], p[1], p[2], p[3]]),
                build_num: p[4],
                build_ww: p[5],
                build_yy: p[6],
                reserved: 0,
            });
        }
        pos += CMD_HDR + len;
    }
    None
}

/// What downloadFirmwareData() sends for a Gen3 file after the version check (FwPlan in ibt_core.h)
pub const PLAN_NOTHING: u32 = 0;
/// RSA header (CSS 128, public key 256, signature 256 at 0, 128, 388), payload from 644
pub const PLAN_RSA: u32 = 1;
/// RSA header, payload from 644 + 320 (the ECDSA header is skipped)
pub const PLAN_RSA_SKIP_ECDSA: u32 = 2;
/// ECDSA header (CSS 128, public key 96, signature 96 at 644, 772, 868), payload from 964
pub const PLAN_ECDSA: u32 = 3;
/// CSS header version not RSA, or SBE type not 0 for an RSA-only variant, or no ECDSA header
pub const PLAN_INVALID: u32 = 4;
/// the file is too short for the headers it declares
pub const PLAN_TOO_SHORT: u32 = 5;

/// The header checks of IntelBluetoothOpsGen3::downloadFirmwareData() for hardware variant and SBE type.
/// Variants 0x15 and 0x16, and SBE types other than 0 and 1 from 0x17 on, send nothing, as before.
pub fn plan(fw: &[u8], hw_variant: u8, sbe_type: u8) -> u32 {
    let le32 = |off: usize| fw.get(off..off + 4).map(|b| u32::from_le_bytes([b[0], b[1], b[2], b[3]]));
    match le32(CSS_HEADER_OFFSET) {
        None => return PLAN_TOO_SHORT,
        Some(0x0001_0000) => {}
        Some(_) => return PLAN_INVALID,
    }
    if hw_variant <= 0x14 {
        if sbe_type != 0 {
            return PLAN_INVALID;
        }
        return if fw.len() < RSA_HEADER_LEN { PLAN_TOO_SHORT } else { PLAN_RSA };
    }
    if hw_variant < 0x17 {
        return PLAN_NOTHING;
    }
    // the CSS header for ECDSA follows the RSA header
    match fw.get(ECDSA_OFFSET) {
        None => return PLAN_TOO_SHORT,
        Some(&0x06) => {}
        Some(_) => return PLAN_INVALID,
    }
    match le32(ECDSA_OFFSET + CSS_HEADER_OFFSET) {
        None => return PLAN_TOO_SHORT,
        Some(0x0002_0000) => {}
        Some(_) => return PLAN_INVALID,
    }
    let plan = match sbe_type {
        0 => PLAN_RSA_SKIP_ECDSA,
        1 => PLAN_ECDSA,
        _ => return PLAN_NOTHING,
    };
    if fw.len() < RSA_HEADER_LEN + ECDSA_HEADER_LEN {
        return PLAN_TOO_SHORT;
    }
    plan
}

/// One Data fragment of downloadFirmwarePayload(): the commands from pos up to the first whole command that
/// ends on a 4-byte boundary (the file pads with Intel_NOP commands). Some(length), Some(0) at the end of the
/// file, None for a command that runs past the end or a fragment that never reaches a 4-byte boundary.
pub fn next_fragment(fw: &[u8], pos: usize) -> Option<usize> {
    if pos >= fw.len() {
        return Some(0);
    }
    let mut len = 0usize;
    loop {
        let hdr = fw.get(pos + len..pos + len + CMD_HDR)?;
        len += CMD_HDR + hdr[2] as usize;
        if pos + len > fw.len() {
            return None;
        }
        if len % 4 == 0 {
            return Some(len);
        }
    }
}

/// One entry of loadDDCConfig() at pos: its length byte, ID (2) and value, sent whole as the parameters of
/// Intel_Write_DDC. Some(entry length), Some(0) at the end, None for an entry that runs past the end or does not
/// fit the command buffer after its 3-byte header.
pub fn next_ddc(fw: &[u8], pos: usize) -> Option<usize> {
    if pos >= fw.len() {
        return Some(0);
    }
    let len = fw[pos] as usize + 1;
    if len > DDC_MAX || pos + len > fw.len() {
        return None;
    }
    Some(len)
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn commands() {
        // a NOP (3 + 1), then Write Boot Params (3 + 7) and a NOP of 3 + 3: fragments of 4 and 16
        let mut fw = vec![0x01, 0xfc, 1, 0];
        fw.extend_from_slice(&[0x0e, 0xfc, 7, 0x78, 0x56, 0x34, 0x12, 5, 6, 7]);
        fw.extend_from_slice(&[0x01, 0xfc, 3, 0, 0, 0]);
        let bp = boot_params(&fw).unwrap();
        assert_eq!((bp.boot_addr, bp.build_num, bp.build_ww, bp.build_yy), (0x12345678, 5, 6, 7));
        assert_eq!(next_fragment(&fw, 0), Some(4));
        assert_eq!(next_fragment(&fw, 4), Some(16));
        assert_eq!(next_fragment(&fw, 20), Some(0));
        assert_eq!(next_fragment(&fw[..19], 4), None);
        assert_eq!(boot_params(&fw[..10]), None);
        // DDC: 3-byte entry (length 2, ID), then an entry of length 255
        let ddc = [2, 0x01, 0x02, 3, 1, 2, 3];
        assert_eq!((next_ddc(&ddc, 0), next_ddc(&ddc, 3), next_ddc(&ddc, 7)), (Some(3), Some(4), Some(0)));
        assert_eq!(next_ddc(&[255; 300], 0), None);
        assert_eq!(next_ddc(&[253; 300], 0), None);
        assert_eq!(next_ddc(&[252; 300], 0), Some(253));
        assert_eq!(next_ddc(&ddc[..6], 3), None);
    }

    #[test]
    fn plans() {
        let mut fw = vec![0u8; 1000];
        fw[8..12].copy_from_slice(&0x0001_0000u32.to_le_bytes());
        assert_eq!(plan(&fw, 0x12, 0), PLAN_RSA);
        assert_eq!(plan(&fw, 0x12, 1), PLAN_INVALID);
        assert_eq!(plan(&fw, 0x16, 0), PLAN_NOTHING);
        assert_eq!(plan(&fw, 0x17, 0), PLAN_INVALID);
        fw[644] = 6;
        fw[652..656].copy_from_slice(&0x0002_0000u32.to_le_bytes());
        assert_eq!(plan(&fw, 0x17, 0), PLAN_RSA_SKIP_ECDSA);
        assert_eq!(plan(&fw, 0x19, 1), PLAN_ECDSA);
        assert_eq!(plan(&fw, 0x19, 2), PLAN_NOTHING);
        assert_eq!(plan(&fw[..900], 0x19, 1), PLAN_TOO_SHORT);
        assert_eq!(plan(&fw[..10], 0x19, 1), PLAN_TOO_SHORT);
    }
}
