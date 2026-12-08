use std::env;
use std::fs::File;
use std::io::{Read, Write};
use std::net::TcpStream;
use std::process;
use std::thread;
use std::time::{Duration, Instant, SystemTime, UNIX_EPOCH};

use tgw_bridge::{
    AckStatus, FLAG_CALIBRATED, FLAG_FAULT, FLAG_LOW_BATTERY, Frame, FramePayload, StreamFramer,
    TELEMETRY_FRAME_LEN, TgwSample,
};

#[derive(Debug, Clone)]
pub struct BridgeConfig {
    pub device: String,
    pub host: String,
    pub port: u16,
    pub uid: u32,
    pub count: u32,
    pub interval_ms: u64,
    pub mock: bool,
    pub anomaly: bool,
}

impl Default for BridgeConfig {
    fn default() -> Self {
        Self {
            device: "/dev/tgw_ring".to_string(),
            host: "127.0.0.1".to_string(),
            port: 9000,
            uid: 0x3200_0001,
            count: 0,
            interval_ms: 500,
            mock: false,
            anomaly: false,
        }
    }
}

#[derive(Debug, Clone, PartialEq, Eq)]
pub struct BridgeReport {
    pub forwarded: u32,
    pub acks_ok: u32,
    pub nacks: u32,
}

fn parse_u32_hex_or_dec(raw: &str) -> Result<u32, String> {
    if let Some(hex) = raw.strip_prefix("0x").or_else(|| raw.strip_prefix("0X")) {
        u32::from_str_radix(hex, 16).map_err(|e| format!("invalid hex u32 '{raw}': {e}"))
    } else {
        raw.parse::<u32>()
            .map_err(|e| format!("invalid u32 '{raw}': {e}"))
    }
}

fn print_help() {
    println!(
        "tgw-bridge — Kernel /dev/tgw_ring to TGW1 TCP gateway bridge\n\
         \n\
         USAGE:\n\
         \ttgw-bridge [OPTIONS]\n\
         \n\
         OPTIONS:\n\
         \t--device <PATH>      Character device path (default: /dev/tgw_ring)\n\
         \t--host <ADDR>        telemetry-gateway TCP host (default: 127.0.0.1)\n\
         \t--port <PORT>        telemetry-gateway TCP port (default: 9000)\n\
         \t--uid <ID>           Device UID for --mock mode (default: 0x32000001)\n\
         \t--count <N>          Samples to forward; 0 = continuous (default: 0)\n\
         \t--interval-ms <MS>   Mock sample interval in ms (default: 500)\n\
         \t--mock               Generate fixed-point TgwSample records without /dev/tgw_ring\n\
         \t--anomaly            Inject 92.5 C fault sample every 2nd frame in --mock mode\n\
         \t-h, --help           Show this help text"
    );
}

fn parse_args<I>(args: I) -> Result<Option<BridgeConfig>, String>
where
    I: IntoIterator<Item = String>,
{
    let mut cfg = BridgeConfig::default();
    let mut iter = args.into_iter();
    while let Some(arg) = iter.next() {
        match arg.as_str() {
            "-h" | "--help" => {
                print_help();
                return Ok(None);
            }
            "--device" => {
                cfg.device = iter
                    .next()
                    .ok_or_else(|| "--device requires a path".to_string())?;
            }
            "--host" => {
                cfg.host = iter
                    .next()
                    .ok_or_else(|| "--host requires an address".to_string())?;
            }
            "--port" => {
                let v = iter
                    .next()
                    .ok_or_else(|| "--port requires a value".to_string())?;
                cfg.port = v
                    .parse::<u16>()
                    .map_err(|e| format!("invalid --port '{v}': {e}"))?;
            }
            "--uid" => {
                let v = iter
                    .next()
                    .ok_or_else(|| "--uid requires a value".to_string())?;
                cfg.uid = parse_u32_hex_or_dec(&v)?;
            }
            "--count" => {
                let v = iter
                    .next()
                    .ok_or_else(|| "--count requires a value".to_string())?;
                cfg.count = v
                    .parse::<u32>()
                    .map_err(|e| format!("invalid --count '{v}': {e}"))?;
            }
            "--interval-ms" => {
                let v = iter
                    .next()
                    .ok_or_else(|| "--interval-ms requires a value".to_string())?;
                cfg.interval_ms = v
                    .parse::<u64>()
                    .map_err(|e| format!("invalid --interval-ms '{v}': {e}"))?;
            }
            "--mock" => cfg.mock = true,
            "--anomaly" => cfg.anomaly = true,
            other => return Err(format!("unknown argument: {other}")),
        }
    }
    Ok(Some(cfg))
}

fn unix_timestamp_ns() -> u64 {
    SystemTime::now()
        .duration_since(UNIX_EPOCH)
        .map_or(0, |d| u64::try_from(d.as_nanos()).unwrap_or(u64::MAX))
}

enum SampleSource {
    Device(File),
    Mock {
        uid: u32,
        seq: u32,
        interval_ms: u64,
        anomaly: bool,
    },
}

impl SampleSource {
    fn open(cfg: &BridgeConfig) -> Result<Self, String> {
        if cfg.mock {
            Ok(Self::Mock {
                uid: cfg.uid,
                seq: 1,
                interval_ms: cfg.interval_ms,
                anomaly: cfg.anomaly,
            })
        } else {
            let file = File::open(&cfg.device)
                .map_err(|e| format!("failed to open {}: {e}", cfg.device))?;
            Ok(Self::Device(file))
        }
    }

    fn next_sample(&mut self) -> Result<TgwSample, String> {
        match self {
            Self::Device(file) => {
                let mut raw = [0u8; TgwSample::ABI_LEN];
                file.read_exact(&mut raw)
                    .map_err(|e| format!("failed reading 40B sample from device: {e}"))?;
                Ok(TgwSample::from_ne_bytes(&raw))
            }
            Self::Mock {
                uid,
                seq,
                interval_ms,
                anomaly,
            } => {
                let current_seq = *seq;
                *seq = seq.wrapping_add(1);
                if current_seq > 1 && *interval_ms > 0 {
                    thread::sleep(Duration::from_millis(*interval_ms));
                }
                let phase = i32::try_from(current_seq % 12).unwrap_or(0);
                let is_fault = *anomaly && current_seq.is_multiple_of(2);
                let battery_mv =
                    3760_u16.saturating_sub(u16::try_from((current_seq % 8) * 20).unwrap_or(0));
                let mut flags = FLAG_CALIBRATED;
                if battery_mv < 3300 {
                    flags |= FLAG_LOW_BATTERY;
                }
                if is_fault {
                    flags |= FLAG_FAULT;
                }
                Ok(TgwSample {
                    timestamp_ns: unix_timestamp_ns(),
                    device_uid: *uid,
                    sequence: current_seq,
                    temp_mc: if is_fault {
                        92_500
                    } else {
                        41_500 + phase * 650
                    },
                    current_ma: if is_fault {
                        16_200
                    } else {
                        3_150 + phase * 140
                    },
                    vibration_mg: if is_fault { 2_850 } else { 280 + phase * 30 },
                    battery_mv,
                    rssi_dbm: -56 - i16::try_from(current_seq % 9).unwrap_or(0),
                    flags,
                    reserved: [0; 7],
                })
            }
        }
    }
}

fn read_reply(stream: &mut TcpStream, framer: &mut StreamFramer<64>) -> Result<Frame, String> {
    let mut rx = [0u8; 64];
    loop {
        if let Some(res) = framer.next_frame() {
            return res.map_err(|e| format!("invalid gateway reply: {e}"));
        }
        let n = stream
            .read(&mut rx)
            .map_err(|e| format!("failed reading gateway reply: {e}"))?;
        if n == 0 {
            return Err("gateway closed TCP connection before sending reply".to_string());
        }
        if framer.push(&rx[..n]) < n {
            return Err("reply framer buffer overflow".to_string());
        }
    }
}

pub fn run_bridge(cfg: &BridgeConfig) -> Result<BridgeReport, String> {
    let mut source = SampleSource::open(cfg)?;
    let addr = format!("{}:{}", cfg.host, cfg.port);
    let mut stream =
        TcpStream::connect(&addr).map_err(|e| format!("failed to connect to {addr}: {e}"))?;
    let timeout = Some(Duration::from_secs(5));
    stream
        .set_read_timeout(timeout)
        .map_err(|e| format!("set_read_timeout failed: {e}"))?;
    stream
        .set_write_timeout(timeout)
        .map_err(|e| format!("set_write_timeout failed: {e}"))?;

    println!(
        "tgw-bridge connected to {addr} (source={})",
        if cfg.mock {
            "mock-fixed-point"
        } else {
            &cfg.device
        }
    );

    let mut framer = StreamFramer::<64>::new();
    let mut report = BridgeReport {
        forwarded: 0,
        acks_ok: 0,
        nacks: 0,
    };

    while cfg.count == 0 || report.forwarded < cfg.count {
        let sample = source.next_sample()?;
        let frame = sample.to_tgw1_frame();
        let mut wire = [0u8; TELEMETRY_FRAME_LEN];
        let len = frame
            .encode_to_slice(&mut wire)
            .map_err(|e| format!("encode TGW1 failed: {e}"))?;

        let started = Instant::now();
        stream
            .write_all(&wire[..len])
            .map_err(|e| format!("TCP write failed: {e}"))?;
        stream
            .flush()
            .map_err(|e| format!("TCP flush failed: {e}"))?;

        let reply = read_reply(&mut stream, &mut framer)?;
        let rtt = started.elapsed();
        report.forwarded += 1;

        match reply.payload {
            FramePayload::Ack { acked_seq, status } => {
                if status == AckStatus::Ok {
                    report.acks_ok += 1;
                } else {
                    report.nacks += 1;
                }
                println!(
                    "[seq={}] ABI(40B) -> TGW1({len}B) temp={:.2}C curr={:.2}A -> ACK(seq={acked_seq}, {status:?}) in {:.2}ms",
                    sample.sequence,
                    sample.temp_mc as f64 / 1000.0,
                    sample.current_ma as f64 / 1000.0,
                    rtt.as_secs_f64() * 1000.0
                );
            }
            FramePayload::Nack { acked_seq, status } => {
                report.nacks += 1;
                println!(
                    "[seq={}] NACK(seq={acked_seq}, {status:?}) in {:.2}ms",
                    sample.sequence,
                    rtt.as_secs_f64() * 1000.0
                );
            }
            other => return Err(format!("unexpected gateway reply: {other:?}")),
        }
    }

    if report.nacks > 0 {
        return Err(format!(
            "gateway rejected {} of {} bridged frames",
            report.nacks, report.forwarded
        ));
    }

    Ok(report)
}

fn main() {
    let cfg = match parse_args(env::args().skip(1)) {
        Ok(Some(c)) => c,
        Ok(None) => return,
        Err(err) => {
            eprintln!("Argument error: {err}");
            process::exit(2);
        }
    };

    if let Err(err) = run_bridge(&cfg) {
        eprintln!("tgw-bridge failed: {err}");
        process::exit(1);
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use std::net::TcpListener;
    use tgw_bridge::ACK_FRAME_LEN;

    #[test]
    fn bridges_mock_fixed_point_samples_to_mock_gateway() {
        let listener = TcpListener::bind("127.0.0.1:0").expect("bind ephemeral port");
        let port = listener.local_addr().expect("local addr").port();

        let server = thread::spawn(move || {
            let (mut stream, _) = listener.accept().expect("accept bridge");
            let mut framer = StreamFramer::<128>::new();
            let mut rx = [0u8; 64];
            let mut received = Vec::new();

            while received.len() < 3 {
                let n = stream.read(&mut rx).expect("read from bridge");
                assert!(n > 0);
                framer.push(&rx[..n]);
                while let Some(res) = framer.next_frame() {
                    let frame = res.expect("valid TGW1 frame");
                    received.push(frame.sequence);
                    let ack = Frame::ack(frame.device_uid, frame.sequence, AckStatus::Ok);
                    let mut out = [0u8; ACK_FRAME_LEN];
                    let len = ack.encode_to_slice(&mut out).expect("encode ack");
                    stream.write_all(&out[..len]).expect("write ack");
                }
            }
            received
        });

        let cfg = BridgeConfig {
            device: "/dev/tgw_ring".to_string(),
            host: "127.0.0.1".to_string(),
            port,
            uid: 0x3200_0001,
            count: 3,
            interval_ms: 5,
            mock: true,
            anomaly: true,
        };

        let report = run_bridge(&cfg).expect("run mock bridge");
        assert_eq!(
            report,
            BridgeReport {
                forwarded: 3,
                acks_ok: 3,
                nacks: 0,
            }
        );

        let seqs = server.join().expect("server thread");
        assert_eq!(seqs, vec![1, 2, 3]);
    }
}
