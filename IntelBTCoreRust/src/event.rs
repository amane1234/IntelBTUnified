//! The HCI events of the controller, from BtIntel.cpp: what an event is, and the command, status and vendor result it
//! carries. The driver decides what to do with it (which answer it waits for, what is an error).
//!
//!   Command Complete: event, length, number of commands, opcode (2), return parameters (the first one, the status)
//!   Command Status:   event, length, status, number of commands, opcode (2)
//!   Intel's vendor:   event, length, type, ... (for the end of a download: result, opcode (2), status)
//!
//! The length in the event limits it: what a transfer has after that is not part of it.
#![forbid(unsafe_code)]

const HEADER: usize = 2;
const COMMAND_COMPLETE: u8 = 0x0e;
const COMMAND_STATUS: u8 = 0x0f;
const VENDOR: u8 = 0xff;

/// anything else, a Command Status without an error (the command goes on), or too short for what it says it is
pub const KIND_OTHER: u8 = 0;
/// the end of a command: opcode and status; params and params_len for a Command Complete
pub const KIND_COMMAND_END: u8 = 1;
/// vendor (its type), and result and status when it is long enough for the ones of the end of a download
pub const KIND_VENDOR: u8 = 2;

/// ibt_event (ibt_core.h)
#[repr(C)]
#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
pub struct Event {
    pub kind: u8,
    pub code: u8,
    pub status: u8,
    pub vendor: u8,
    pub result: u8,
    pub reserved: u8,
    pub opcode: u16,
    /// the bytes of the event, 0 when there is not even a header
    pub len: u16,
    /// where the return parameters are, from the start of the event, and how many bytes; the status is the first
    pub params: u16,
    pub params_len: u16,
}

pub fn parse(data: &[u8]) -> Event {
    let [code, plen, ..] = *data else { return Event::default() };
    let len = data.len().min(HEADER + plen as usize);
    let mut event = Event { code, len: len as u16, ..Event::default() };
    match *data.get(..len).unwrap_or_default() {
        [COMMAND_COMPLETE, _, _, op0, op1, ref params @ ..] => {
            if let Some(&status) = params.first() {
                event.kind = KIND_COMMAND_END;
                event.opcode = u16::from_le_bytes([op0, op1]);
                event.status = status;
                event.params = (len - params.len()) as u16;
                event.params_len = params.len() as u16;
            }
        }
        [COMMAND_STATUS, _, status, _, op0, op1, ..] if status != 0 => {
            event.kind = KIND_COMMAND_END;
            event.opcode = u16::from_le_bytes([op0, op1]);
            event.status = status;
        }
        [VENDOR, _, vendor, ref rest @ ..] => {
            event.kind = KIND_VENDOR;
            event.vendor = vendor;
            if let [result, _, _, status, ..] = *rest {
                event.result = result;
                event.status = status;
            }
        }
        _ => {}
    }
    event
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn events() {
        let version = parse(&[0x0e, 6, 1, 0x05, 0xfc, 0, 0x37, 0x13]);
        assert_eq!((version.kind, version.opcode, version.status), (KIND_COMMAND_END, 0xfc05, 0));
        assert_eq!((version.params, version.params_len, version.len), (5, 3, 8));
        // a second event in the same transfer is not part of the first
        assert_eq!(parse(&[0x0e, 4, 1, 0x05, 0xfc, 0x0c, 0x0e, 4]).params_len, 1);
        // cut: only what is there
        assert_eq!(parse(&[0x0e, 200, 1, 0x05, 0xfc, 0, 1]).params_len, 2);
        let refused = parse(&[0x0f, 4, 0x01, 1, 0x05, 0xfc]);
        assert_eq!((refused.kind, refused.opcode, refused.status, refused.params_len), (KIND_COMMAND_END, 0xfc05, 1, 0));
        // started, not ended
        assert_eq!(parse(&[0x0f, 4, 0, 1, 0x05, 0xfc]).kind, KIND_OTHER);
        let done = parse(&[0xff, 5, 0x06, 1, 0x09, 0xfc, 2]);
        assert_eq!((done.kind, done.vendor, done.result, done.status), (KIND_VENDOR, 6, 1, 2));
        assert_eq!(parse(&[0xff, 2, 0x06, 1]).result, 0);
        assert_eq!(parse(&[0x3e, 1, 9]), Event { code: 0x3e, len: 3, ..Event::default() });
    }

    #[test]
    fn short() {
        assert_eq!(parse(&[]), Event::default());
        assert_eq!(parse(&[0x0e]), Event::default());
        for event in [&[0x0eu8, 3, 1, 5, 0xfc][..], &[0x0e, 2, 1, 5, 0xfc, 0], &[0x0f, 4, 1, 1, 5], &[0xff, 0, 6]] {
            assert_eq!(parse(event).kind, KIND_OTHER);
        }
    }
}
