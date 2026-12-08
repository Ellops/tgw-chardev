#![forbid(unsafe_code)]

//! Kernel-to-gateway ABI and `TGW1` v1 wire codec for `tgw-bridge`.
//!
//! Matches `include/uapi/tgw_ring.h` (40-byte fixed-point `struct tgw_sample`)
//! and `Ellops/telemetry-gateway` (`TGW1` v1 + CRC-16/CCITT-FALSE).

use std::fmt;
use std::mem::{offset_of, size_of};

pub const MAGIC: [u8; 2] = *b"TG";
pub const PROTOCOL_VERSION: u8 = 0x01;
pub const HEADER_LEN: usize = 23;
pub const CRC_LEN: usize = 2;
pub const MAX_PAYLOAD_LEN: usize = 1024;
pub const TELEMETRY_PAYLOAD_LEN: usize = 16;
pub const TELEMETRY_FRAME_LEN: usize = HEADER_LEN + TELEMETRY_PAYLOAD_LEN + CRC_LEN;
pub const ACK_PAYLOAD_LEN: usize = 5;
pub const ACK_FRAME_LEN: usize = HEADER_LEN + ACK_PAYLOAD_LEN + CRC_LEN;

pub const MSG_TYPE_TELEMETRY: u8 = 0x01;
pub const MSG_TYPE_HEARTBEAT: u8 = 0x02;
pub const MSG_TYPE_ACK: u8 = 0x03;
pub const MSG_TYPE_NACK: u8 = 0x04;

pub const FLAG_LOW_BATTERY: u8 = 0x01;
pub const FLAG_FAULT: u8 = 0x02;
pub const FLAG_CALIBRATED: u8 = 0x04;

/// Fixed-point kernel/userspace ABI matching `struct tgw_sample` in `include/uapi/tgw_ring.h`.
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
#[repr(C)]
pub struct TgwSample {
    pub timestamp_ns: u64,
    pub device_uid: u32,
    pub sequence: u32,
    pub temp_mc: i32,
    pub current_ma: i32,
    pub vibration_mg: i32,
    pub battery_mv: u16,
    pub rssi_dbm: i16,
    pub flags: u8,
    pub reserved: [u8; 7],
}

/// Snapshot matching `struct tgw_ring_stats` in `include/uapi/tgw_ring.h`.
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
#[repr(C)]
pub struct TgwRingStats {
    pub produced: u64,
    pub consumed: u64,
    pub dropped: u64,
    pub depth: u32,
    pub capacity: u32,
    pub sim_enabled: u32,
    pub sim_period_ms: u32,
}

/// Configuration matching `struct tgw_sim_config` in `include/uapi/tgw_ring.h`.
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
#[repr(C)]
pub struct TgwSimConfig {
    pub enable: u32,
    pub period_ms: u32,
    pub device_uid: u32,
    pub reserved: u32,
}

const _: () = {
    assert!(size_of::<TgwSample>() == 40);
    assert!(offset_of!(TgwSample, timestamp_ns) == 0);
    assert!(offset_of!(TgwSample, device_uid) == 8);
    assert!(offset_of!(TgwSample, sequence) == 12);
    assert!(offset_of!(TgwSample, temp_mc) == 16);
    assert!(offset_of!(TgwSample, current_ma) == 20);
    assert!(offset_of!(TgwSample, vibration_mg) == 24);
    assert!(offset_of!(TgwSample, battery_mv) == 28);
    assert!(offset_of!(TgwSample, rssi_dbm) == 30);
    assert!(offset_of!(TgwSample, flags) == 32);
    assert!(offset_of!(TgwSample, reserved) == 33);

    assert!(size_of::<TgwRingStats>() == 40);
    assert!(size_of::<TgwSimConfig>() == 16);
};

impl TgwSample {
    pub const ABI_LEN: usize = 40;

    /// Decodes a 40-byte native-endian kernel record read from `/dev/tgw_ring`.
    #[must_use]
    pub fn from_ne_bytes(buf: &[u8; Self::ABI_LEN]) -> Self {
        Self {
            timestamp_ns: u64::from_ne_bytes([
                buf[0], buf[1], buf[2], buf[3], buf[4], buf[5], buf[6], buf[7],
            ]),
            device_uid: u32::from_ne_bytes([buf[8], buf[9], buf[10], buf[11]]),
            sequence: u32::from_ne_bytes([buf[12], buf[13], buf[14], buf[15]]),
            temp_mc: i32::from_ne_bytes([buf[16], buf[17], buf[18], buf[19]]),
            current_ma: i32::from_ne_bytes([buf[20], buf[21], buf[22], buf[23]]),
            vibration_mg: i32::from_ne_bytes([buf[24], buf[25], buf[26], buf[27]]),
            battery_mv: u16::from_ne_bytes([buf[28], buf[29]]),
            rssi_dbm: i16::from_ne_bytes([buf[30], buf[31]]),
            flags: buf[32],
            reserved: [
                buf[33], buf[34], buf[35], buf[36], buf[37], buf[38], buf[39],
            ],
        }
    }

    /// Encodes this record as 40 native-endian bytes matching `struct tgw_sample`.
    #[must_use]
    pub fn to_ne_bytes(&self) -> [u8; Self::ABI_LEN] {
        let mut out = [0u8; Self::ABI_LEN];
        out[0..8].copy_from_slice(&self.timestamp_ns.to_ne_bytes());
        out[8..12].copy_from_slice(&self.device_uid.to_ne_bytes());
        out[12..16].copy_from_slice(&self.sequence.to_ne_bytes());
        out[16..20].copy_from_slice(&self.temp_mc.to_ne_bytes());
        out[20..24].copy_from_slice(&self.current_ma.to_ne_bytes());
        out[24..28].copy_from_slice(&self.vibration_mg.to_ne_bytes());
        out[28..30].copy_from_slice(&self.battery_mv.to_ne_bytes());
        out[30..32].copy_from_slice(&self.rssi_dbm.to_ne_bytes());
        out[32] = self.flags;
        out[33..40].copy_from_slice(&self.reserved);
        out
    }

    /// Converts a fixed-point kernel record into a `TGW1` v1 telemetry frame.
    #[must_use]
    pub fn to_tgw1_frame(&self) -> Frame {
        Frame::telemetry(
            self.device_uid,
            self.sequence,
            self.timestamp_ns / 1_000_000,
            self.flags,
            TelemetrySample {
                temperature_c: (self.temp_mc as f32) / 1000.0,
                current_a: (self.current_ma as f32) / 1000.0,
                vibration_g: (self.vibration_mg as f32) / 1000.0,
                battery_mv: self.battery_mv,
                rssi_dbm: self.rssi_dbm,
            },
        )
    }
}

const fn build_crc16_table() -> [u16; 256] {
    let mut table = [0u16; 256];
    let mut i = 0usize;
    while i < 256 {
        let mut crc = (i as u16) << 8;
        let mut bit = 0;
        while bit < 8 {
            if (crc & 0x8000) != 0 {
                crc = (crc << 1) ^ 0x1021;
            } else {
                crc <<= 1;
            }
            bit += 1;
        }
        table[i] = crc;
        i += 1;
    }
    table
}

const CRC16_TABLE: [u16; 256] = build_crc16_table();

/// Computes CRC-16/CCITT-FALSE (`poly = 0x1021`, `init = 0xFFFF`) over `data`.
#[must_use]
pub fn crc16_ccitt(data: &[u8]) -> u16 {
    let mut crc: u16 = 0xFFFF;
    for &byte in data {
        let idx = ((crc >> 8) ^ u16::from(byte)) as usize;
        crc = (crc << 8) ^ CRC16_TABLE[idx];
    }
    crc
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
#[repr(u8)]
pub enum AckStatus {
    Ok = 0,
    BadCrc = 1,
    UnknownDevice = 2,
    Malformed = 3,
}

impl TryFrom<u8> for AckStatus {
    type Error = WireError;

    fn try_from(value: u8) -> Result<Self, Self::Error> {
        match value {
            0 => Ok(Self::Ok),
            1 => Ok(Self::BadCrc),
            2 => Ok(Self::UnknownDevice),
            3 => Ok(Self::Malformed),
            other => Err(WireError::UnknownAckStatus(other)),
        }
    }
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum WireError {
    BufferTooSmall { required: usize, available: usize },
    UnsupportedVersion(u8),
    UnknownMessageType(u8),
    UnknownAckStatus(u8),
    PayloadTooLarge(usize),
    InvalidMagic,
    NonFiniteFloat,
    MalformedPayloadLength { expected: usize, actual: usize },
    UnexpectedTrailingBytes { expected: usize, actual: usize },
    CrcMismatch { expected: u16, actual: u16 },
    IncompleteFrame,
}

impl fmt::Display for WireError {
    fn fmt(&self, f: &mut fmt::Formatter<'_>) -> fmt::Result {
        match self {
            Self::BufferTooSmall {
                required,
                available,
            } => write!(f, "buffer too small: need {required}, got {available}"),
            Self::UnsupportedVersion(v) => write!(f, "unsupported protocol version: {v:#04x}"),
            Self::UnknownMessageType(t) => write!(f, "unknown message type: {t:#04x}"),
            Self::UnknownAckStatus(s) => write!(f, "unknown ack status byte: {s:#04x}"),
            Self::PayloadTooLarge(len) => {
                write!(f, "payload length {len} exceeds {MAX_PAYLOAD_LEN}")
            }
            Self::InvalidMagic => write!(f, "missing TG magic header"),
            Self::NonFiniteFloat => write!(f, "telemetry sample contains non-finite float"),
            Self::MalformedPayloadLength { expected, actual } => {
                write!(f, "expected {expected}-byte payload, got {actual}")
            }
            Self::UnexpectedTrailingBytes { expected, actual } => {
                write!(
                    f,
                    "unexpected trailing bytes: expected {expected}, got {actual}"
                )
            }
            Self::CrcMismatch { expected, actual } => {
                write!(
                    f,
                    "CRC-16 mismatch: expected {expected:#06x}, got {actual:#06x}"
                )
            }
            Self::IncompleteFrame => write!(f, "incomplete binary frame"),
        }
    }
}

impl std::error::Error for WireError {}

#[derive(Debug, Clone, Copy, PartialEq)]
pub struct TelemetrySample {
    pub temperature_c: f32,
    pub current_a: f32,
    pub vibration_g: f32,
    pub battery_mv: u16,
    pub rssi_dbm: i16,
}

#[derive(Debug, Clone, Copy, PartialEq)]
pub enum FramePayload {
    Telemetry(TelemetrySample),
    Heartbeat { uptime_secs: u32 },
    Ack { acked_seq: u32, status: AckStatus },
    Nack { acked_seq: u32, status: AckStatus },
}

impl FramePayload {
    #[must_use]
    pub const fn msg_type(&self) -> u8 {
        match self {
            Self::Telemetry(_) => MSG_TYPE_TELEMETRY,
            Self::Heartbeat { .. } => MSG_TYPE_HEARTBEAT,
            Self::Ack { .. } => MSG_TYPE_ACK,
            Self::Nack { .. } => MSG_TYPE_NACK,
        }
    }

    #[must_use]
    pub const fn wire_len(&self) -> usize {
        match self {
            Self::Telemetry(_) => TELEMETRY_PAYLOAD_LEN,
            Self::Heartbeat { .. } => 4,
            Self::Ack { .. } | Self::Nack { .. } => ACK_PAYLOAD_LEN,
        }
    }

    fn encode_into(&self, dst: &mut [u8]) -> Result<(), WireError> {
        match self {
            Self::Telemetry(s) => {
                if !s.temperature_c.is_finite()
                    || !s.current_a.is_finite()
                    || !s.vibration_g.is_finite()
                {
                    return Err(WireError::NonFiniteFloat);
                }
                dst[0..4].copy_from_slice(&s.temperature_c.to_be_bytes());
                dst[4..8].copy_from_slice(&s.current_a.to_be_bytes());
                dst[8..12].copy_from_slice(&s.vibration_g.to_be_bytes());
                dst[12..14].copy_from_slice(&s.battery_mv.to_be_bytes());
                dst[14..16].copy_from_slice(&s.rssi_dbm.to_be_bytes());
            }
            Self::Heartbeat { uptime_secs } => {
                dst[0..4].copy_from_slice(&uptime_secs.to_be_bytes());
            }
            Self::Ack { acked_seq, status } | Self::Nack { acked_seq, status } => {
                dst[0..4].copy_from_slice(&acked_seq.to_be_bytes());
                dst[4] = *status as u8;
            }
        }
        Ok(())
    }

    fn decode_from(msg_type: u8, payload: &[u8]) -> Result<Self, WireError> {
        match msg_type {
            MSG_TYPE_TELEMETRY => {
                if payload.len() != TELEMETRY_PAYLOAD_LEN {
                    return Err(WireError::MalformedPayloadLength {
                        expected: TELEMETRY_PAYLOAD_LEN,
                        actual: payload.len(),
                    });
                }
                let temperature_c =
                    f32::from_be_bytes([payload[0], payload[1], payload[2], payload[3]]);
                let current_a =
                    f32::from_be_bytes([payload[4], payload[5], payload[6], payload[7]]);
                let vibration_g =
                    f32::from_be_bytes([payload[8], payload[9], payload[10], payload[11]]);
                if !temperature_c.is_finite() || !current_a.is_finite() || !vibration_g.is_finite()
                {
                    return Err(WireError::NonFiniteFloat);
                }
                Ok(Self::Telemetry(TelemetrySample {
                    temperature_c,
                    current_a,
                    vibration_g,
                    battery_mv: u16::from_be_bytes([payload[12], payload[13]]),
                    rssi_dbm: i16::from_be_bytes([payload[14], payload[15]]),
                }))
            }
            MSG_TYPE_HEARTBEAT => {
                if payload.len() != 4 {
                    return Err(WireError::MalformedPayloadLength {
                        expected: 4,
                        actual: payload.len(),
                    });
                }
                Ok(Self::Heartbeat {
                    uptime_secs: u32::from_be_bytes([
                        payload[0], payload[1], payload[2], payload[3],
                    ]),
                })
            }
            MSG_TYPE_ACK | MSG_TYPE_NACK => {
                if payload.len() != ACK_PAYLOAD_LEN {
                    return Err(WireError::MalformedPayloadLength {
                        expected: ACK_PAYLOAD_LEN,
                        actual: payload.len(),
                    });
                }
                let acked_seq =
                    u32::from_be_bytes([payload[0], payload[1], payload[2], payload[3]]);
                let status = AckStatus::try_from(payload[4])?;
                if msg_type == MSG_TYPE_ACK {
                    Ok(Self::Ack { acked_seq, status })
                } else {
                    Ok(Self::Nack { acked_seq, status })
                }
            }
            other => Err(WireError::UnknownMessageType(other)),
        }
    }
}

#[derive(Debug, Clone, Copy, PartialEq)]
pub struct Frame {
    pub version: u8,
    pub device_uid: u32,
    pub sequence: u32,
    pub timestamp_ms: u64,
    pub flags: u8,
    pub payload: FramePayload,
}

impl Frame {
    #[must_use]
    pub const fn telemetry(
        device_uid: u32,
        sequence: u32,
        timestamp_ms: u64,
        flags: u8,
        sample: TelemetrySample,
    ) -> Self {
        Self {
            version: PROTOCOL_VERSION,
            device_uid,
            sequence,
            timestamp_ms,
            flags,
            payload: FramePayload::Telemetry(sample),
        }
    }

    #[must_use]
    pub const fn ack(device_uid: u32, acked_seq: u32, status: AckStatus) -> Self {
        Self {
            version: PROTOCOL_VERSION,
            device_uid,
            sequence: acked_seq,
            timestamp_ms: 0,
            flags: 0,
            payload: FramePayload::Ack { acked_seq, status },
        }
    }

    pub fn encode_to_slice(&self, dst: &mut [u8]) -> Result<usize, WireError> {
        if self.version != PROTOCOL_VERSION {
            return Err(WireError::UnsupportedVersion(self.version));
        }
        let payload_len = self.payload.wire_len();
        if payload_len > MAX_PAYLOAD_LEN {
            return Err(WireError::PayloadTooLarge(payload_len));
        }
        let total_len = HEADER_LEN + payload_len + CRC_LEN;
        if dst.len() < total_len {
            return Err(WireError::BufferTooSmall {
                required: total_len,
                available: dst.len(),
            });
        }
        let payload_len_u16 =
            u16::try_from(payload_len).map_err(|_| WireError::PayloadTooLarge(payload_len))?;

        dst[0..2].copy_from_slice(&MAGIC);
        dst[2] = self.version;
        dst[3] = self.payload.msg_type();
        dst[4..8].copy_from_slice(&self.device_uid.to_be_bytes());
        dst[8..12].copy_from_slice(&self.sequence.to_be_bytes());
        dst[12..20].copy_from_slice(&self.timestamp_ns_or_ms().to_be_bytes());
        dst[20] = self.flags;
        dst[21..23].copy_from_slice(&payload_len_u16.to_be_bytes());

        let crc_offset = HEADER_LEN + payload_len;
        self.payload.encode_into(&mut dst[HEADER_LEN..crc_offset])?;
        let crc = crc16_ccitt(&dst[2..crc_offset]);
        dst[crc_offset..total_len].copy_from_slice(&crc.to_be_bytes());
        Ok(total_len)
    }

    const fn timestamp_ns_or_ms(&self) -> u64 {
        self.timestamp_ms
    }

    pub fn decode_slice(bytes: &[u8]) -> Result<Self, WireError> {
        if bytes.len() < HEADER_LEN + CRC_LEN {
            return Err(WireError::IncompleteFrame);
        }
        if bytes[0..2] != MAGIC {
            return Err(WireError::InvalidMagic);
        }
        let version = bytes[2];
        if version != PROTOCOL_VERSION {
            return Err(WireError::UnsupportedVersion(version));
        }
        let msg_type = bytes[3];
        let device_uid = u32::from_be_bytes([bytes[4], bytes[5], bytes[6], bytes[7]]);
        let sequence = u32::from_be_bytes([bytes[8], bytes[9], bytes[10], bytes[11]]);
        let timestamp_ms = u64::from_be_bytes([
            bytes[12], bytes[13], bytes[14], bytes[15], bytes[16], bytes[17], bytes[18], bytes[19],
        ]);
        let flags = bytes[20];
        let payload_len = usize::from(u16::from_be_bytes([bytes[21], bytes[22]]));
        if payload_len > MAX_PAYLOAD_LEN {
            return Err(WireError::PayloadTooLarge(payload_len));
        }
        let expected_len = HEADER_LEN + payload_len + CRC_LEN;
        if bytes.len() < expected_len {
            return Err(WireError::IncompleteFrame);
        }
        if bytes.len() > expected_len {
            return Err(WireError::UnexpectedTrailingBytes {
                expected: expected_len,
                actual: bytes.len(),
            });
        }
        let crc_offset = HEADER_LEN + payload_len;
        let expected_crc = crc16_ccitt(&bytes[2..crc_offset]);
        let actual_crc = u16::from_be_bytes([bytes[crc_offset], bytes[crc_offset + 1]]);
        if expected_crc != actual_crc {
            return Err(WireError::CrcMismatch {
                expected: expected_crc,
                actual: actual_crc,
            });
        }
        let payload = FramePayload::decode_from(msg_type, &bytes[HEADER_LEN..crc_offset])?;
        Ok(Self {
            version,
            device_uid,
            sequence,
            timestamp_ms,
            flags,
            payload,
        })
    }
}

#[derive(Debug, Clone)]
pub struct StreamFramer<const N: usize> {
    buf: [u8; N],
    len: usize,
}

impl<const N: usize> Default for StreamFramer<N> {
    fn default() -> Self {
        Self::new()
    }
}

impl<const N: usize> StreamFramer<N> {
    #[must_use]
    pub const fn new() -> Self {
        Self {
            buf: [0u8; N],
            len: 0,
        }
    }

    pub fn push(&mut self, data: &[u8]) -> usize {
        let count = data.len().min(N - self.len);
        if count > 0 {
            self.buf[self.len..self.len + count].copy_from_slice(&data[..count]);
            self.len += count;
        }
        count
    }

    fn consume(&mut self, count: usize) {
        if count == 0 {
            return;
        }
        if count >= self.len {
            self.len = 0;
        } else {
            self.buf.copy_within(count..self.len, 0);
            self.len -= count;
        }
    }

    pub fn next_frame(&mut self) -> Option<Result<Frame, WireError>> {
        if self.len < MAGIC.len() {
            return None;
        }
        if let Some(pos) = self.buf[..self.len].windows(2).position(|w| w == MAGIC) {
            self.consume(pos);
        } else {
            let keep_last = usize::from(self.buf[self.len - 1] == MAGIC[0]);
            if keep_last == 1 {
                self.buf[0] = MAGIC[0];
            }
            self.len = keep_last;
            return None;
        }
        if self.len < HEADER_LEN {
            return None;
        }
        let version = self.buf[2];
        if version != PROTOCOL_VERSION {
            self.consume(MAGIC.len());
            return Some(Err(WireError::UnsupportedVersion(version)));
        }
        let payload_len = usize::from(u16::from_be_bytes([self.buf[21], self.buf[22]]));
        if payload_len > MAX_PAYLOAD_LEN {
            self.consume(MAGIC.len());
            return Some(Err(WireError::PayloadTooLarge(payload_len)));
        }
        let total_len = HEADER_LEN + payload_len + CRC_LEN;
        if total_len > N {
            self.consume(MAGIC.len());
            return Some(Err(WireError::BufferTooSmall {
                required: total_len,
                available: N,
            }));
        }
        if self.len < total_len {
            return None;
        }
        let decoded = Frame::decode_slice(&self.buf[..total_len]);
        self.consume(total_len);
        Some(decoded)
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn kernel_sample_abi_round_trip_and_tgw1_wire_parity() {
        let sample = TgwSample {
            timestamp_ns: 1_733_580_000_000_000_000,
            device_uid: 0x3200_0001,
            sequence: 1,
            temp_mc: 42_500,
            current_ma: 3_250,
            vibration_mg: 350,
            battery_mv: 3720,
            rssi_dbm: -58,
            flags: FLAG_CALIBRATED,
            reserved: [0; 7],
        };

        let raw = sample.to_ne_bytes();
        assert_eq!(TgwSample::from_ne_bytes(&raw), sample);

        let frame = sample.to_tgw1_frame();
        let mut wire = [0u8; TELEMETRY_FRAME_LEN];
        let written = frame.encode_to_slice(&mut wire).expect("encode TGW1");
        assert_eq!(written, 41);

        let hex: String = wire.iter().map(|b| format!("{b:02x}")).collect();
        assert_eq!(
            hex,
            "54470101320000010000000100000193a16b8b00040010422a0000405000003eb333330e88ffc61cb2"
        );
    }

    #[test]
    fn crc16_matches_standard_vector() {
        assert_eq!(crc16_ccitt(b"123456789"), 0x29B1);
    }
}
