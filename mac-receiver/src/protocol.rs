//! Wire protocol shared by the Switch client, the Mac receiver, and the switch-sim test tool.
//!
//! Two packet kinds, both UDP:
//!
//! Hello (6 bytes) — Switch -> Mac, repeated until acknowledged:
//!   [0] magic    = 0xC6
//!   [1] version  = 1
//!   [2..6] pairing code, 4 ASCII digits
//!
//! Mac -> Switch reply to Hello (1 byte): 0x01 = accepted, 0x00 = wrong code.
//!
//! State (14 bytes) — Switch -> Mac, one full snapshot per tick (self-healing: a dropped
//! packet never leaves a button stuck, since the next packet re-asserts the whole state):
//!   [0] magic    = 0xC5
//!   [1] version  = 1
//!   [2..4]  seq      u16 LE, wraps, only used for latency/debug logging
//!   [4..6]  buttons  u16 LE bitmask, see `Button`
//!   [6..8]  lx       i16 LE, -32768..32767
//!   [8..10] ly       i16 LE
//!   [10..12] rx      i16 LE
//!   [12..14] ry      i16 LE

pub const PROTOCOL_VERSION: u8 = 1;
pub const HELLO_MAGIC: u8 = 0xC6;
pub const STATE_MAGIC: u8 = 0xC5;
pub const HELLO_LEN: usize = 6;
pub const STATE_LEN: usize = 14;
pub const DEFAULT_PORT: u16 = 58123;

/// Bit positions within the `buttons` field of a State packet.
#[rustfmt::skip]
pub mod button {
    pub const UP:    u16 = 1 << 0;
    pub const DOWN:  u16 = 1 << 1;
    pub const LEFT:  u16 = 1 << 2;
    pub const RIGHT: u16 = 1 << 3;
    pub const MINUS: u16 = 1 << 4;
    pub const PLUS:  u16 = 1 << 5;
    pub const L3:    u16 = 1 << 6;
    pub const R3:    u16 = 1 << 7;
    pub const L:     u16 = 1 << 8;
    pub const R:     u16 = 1 << 9;
    pub const ZL:    u16 = 1 << 10;
    pub const ZR:    u16 = 1 << 11;
    pub const A:     u16 = 1 << 12;
    pub const B:     u16 = 1 << 13;
    pub const X:     u16 = 1 << 14;
    pub const Y:     u16 = 1 << 15;
}

#[derive(Debug, Clone, Copy, Default, PartialEq, Eq)]
pub struct ControllerState {
    pub seq: u16,
    pub buttons: u16,
    pub lx: i16,
    pub ly: i16,
    pub rx: i16,
    pub ry: i16,
}

impl ControllerState {
    pub fn pressed(&self, mask: u16) -> bool {
        self.buttons & mask != 0
    }

    pub fn encode(&self) -> [u8; STATE_LEN] {
        let mut buf = [0u8; STATE_LEN];
        buf[0] = STATE_MAGIC;
        buf[1] = PROTOCOL_VERSION;
        buf[2..4].copy_from_slice(&self.seq.to_le_bytes());
        buf[4..6].copy_from_slice(&self.buttons.to_le_bytes());
        buf[6..8].copy_from_slice(&self.lx.to_le_bytes());
        buf[8..10].copy_from_slice(&self.ly.to_le_bytes());
        buf[10..12].copy_from_slice(&self.rx.to_le_bytes());
        buf[12..14].copy_from_slice(&self.ry.to_le_bytes());
        buf
    }

    pub fn decode(buf: &[u8]) -> Option<ControllerState> {
        if buf.len() != STATE_LEN || buf[0] != STATE_MAGIC || buf[1] != PROTOCOL_VERSION {
            return None;
        }
        let u16_at = |i: usize| u16::from_le_bytes([buf[i], buf[i + 1]]);
        let i16_at = |i: usize| i16::from_le_bytes([buf[i], buf[i + 1]]);
        Some(ControllerState {
            seq: u16_at(2),
            buttons: u16_at(4),
            lx: i16_at(6),
            ly: i16_at(8),
            rx: i16_at(10),
            ry: i16_at(12),
        })
    }
}

pub fn encode_hello(code: &str) -> Option<[u8; HELLO_LEN]> {
    let bytes = code.as_bytes();
    if bytes.len() != 4 || !bytes.iter().all(u8::is_ascii_digit) {
        return None;
    }
    let mut buf = [0u8; HELLO_LEN];
    buf[0] = HELLO_MAGIC;
    buf[1] = PROTOCOL_VERSION;
    buf[2..6].copy_from_slice(bytes);
    Some(buf)
}

pub fn decode_hello(buf: &[u8]) -> Option<String> {
    if buf.len() != HELLO_LEN || buf[0] != HELLO_MAGIC || buf[1] != PROTOCOL_VERSION {
        return None;
    }
    if !buf[2..6].iter().all(u8::is_ascii_digit) {
        return None;
    }
    Some(String::from_utf8_lossy(&buf[2..6]).into_owned())
}

pub const HELLO_ACK: u8 = 0x01;
pub const HELLO_NACK: u8 = 0x00;

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn state_roundtrip() {
        let s = ControllerState { seq: 42, buttons: button::A | button::UP, lx: -100, ly: 200, rx: 32000, ry: -32000 };
        let buf = s.encode();
        assert_eq!(ControllerState::decode(&buf), Some(s));
    }

    #[test]
    fn hello_roundtrip() {
        let buf = encode_hello("1234").unwrap();
        assert_eq!(decode_hello(&buf), Some("1234".to_string()));
    }

    #[test]
    fn rejects_garbage() {
        assert_eq!(ControllerState::decode(&[0u8; 14]), None);
        assert_eq!(decode_hello(b"abcdef"), None);
    }
}
