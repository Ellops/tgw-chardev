# `tgw-chardev` — Linux Kernel Telemetry Ring Driver & Userspace Toolkit

An out-of-tree **Linux Kernel 6.x Character Device Driver** (`tgw_ring.ko` &rarr; `/dev/tgw_ring`) paired with a **POSIX C control/selftest CLI** (`tgw_ctl`) and a **Rust kernel-to-cloud bridge daemon** (`tgw-bridge`) that streams kernel telemetry samples directly into [`Ellops/telemetry-gateway`](https://github.com/Ellops/telemetry-gateway) over the `TGW1` CRC-16 binary TCP protocol.

Designed around strict Linux kernel engineering practices: **zero floating-point math in kernel space** (integer fixed-point UAPI ABI), **`spin_lock_irqsave` + `kfifo` ring buffer**, **`wait_event_interruptible` blocking + `O_NONBLOCK` + `poll()` readiness**, **`ioctl` / `sysfs` control**, **`LINUX_VERSION_CODE` compatibility guards** (`6.2`–`6.16+`), and **automated QEMU boot & `insmod` &rarr; `selftest` &rarr; `rmmod` CI verification**.

---

## Architecture

```mermaid
flowchart LR
    subgraph KERNEL["Linux Kernel Space (tgw_ring.ko)"]
        TIMER["timer_list Simulator\n(Softirq Producer)"] -->|"spin_lock_irqsave"| KFIFO["kfifo Ring Buffer\n(40B struct tgw_sample)"]
        WRITE["write() / ioctl(INJECT_FAULT)"] -->|"spin_lock_irqsave"| KFIFO
        KFIFO -->|"wait_queue (read_wq / write_wq)"| CHARDEV["/dev/tgw_ring\n(read / poll / ioctl)"]
        SYSFS["/sys/class/tgw_ring/tgw_ring/\n(stats, sim_enable, sim_period_ms)"] -.->|"sysfs_emit"| KFIFO
    end

    CHARDEV -->|"40B Fixed-Point ABI"| CTL["tgw_ctl (POSIX C11 CLI)\nstats / sim / fault / monitor / selftest"]
    CHARDEV -->|"read_exact() 40B"| BRIDGE["tgw-bridge (Rust Daemon)\nABI -> TGW1 + CRC-16"]
    BRIDGE -->|"41B Binary TCP :9000"| GW["Ellops/telemetry-gateway\n(Loco.rs + Tokio FrameCodec)"]
    GW -->|"30B Binary ACK / NACK"| BRIDGE
```

---

## Repository Structure

| Path | Language / Target | Purpose |
| :--- | :--- | :--- |
| [`include/uapi/tgw_ring.h`](include/uapi/tgw_ring.h) | C ABI Header | Shared kernel/userspace fixed-point `struct tgw_sample` (40 B), `struct tgw_ring_stats` (40 B), `struct tgw_sim_config` (16 B), and `TGW_IOC_*` macros |
| [`kernel/tgw_ring.c`](kernel/tgw_ring.c) | Linux Kernel C | Character device driver (`/dev/tgw_ring`) with `kfifo`, `spinlock_t`, `wait_queue_head_t`, `timer_list`, `poll`, `unlocked_ioctl`, and `sysfs` attribute group |
| [`kernel/compat.h`](kernel/compat.h) | Kernel Header | `LINUX_VERSION_CODE` guards for `devnode` (`6.2+`), `class_create` (`6.4+`), `timer_delete_sync` (`6.15+`), and `timer_container_of` (`6.16+`) |
| [`userspace/c/tgw_ctl.c`](userspace/c/tgw_ctl.c) | POSIX C11 | Control, monitor (`poll` + `read`), fault injection, and 7-stage automated driver `selftest` CLI |
| [`userspace/rust/tgw-bridge`](userspace/rust/tgw-bridge/src/main.rs) | Rust | Bridges 40-byte `/dev/tgw_ring` kernel records into 41-byte `TGW1` v1 CRC-16 TCP frames (`--mock` mode included for host testing) |
| [`scripts/qemu-smoke-test.sh`](scripts/qemu-smoke-test.sh) | Shell + QEMU | Packs BusyBox + `tgw_ring.ko` + `tgw_ctl-static` into an initramfs, boots a real Linux kernel in QEMU, and runs `insmod` &rarr; `sysfs` &rarr; `selftest` &rarr; `rmmod` |

---

## Fixed-Point UAPI ABI (`struct tgw_sample`, 40 bytes)

Kernel space avoids FPU/SSE context switching by storing sensor readings in scaled integer units:

| Offset | Size | Field | Type | Scaling / Units |
| :--- | :--- | :--- | :--- | :--- |
| `0..8` | 8 | `timestamp_ns` | `__u64` | Monotonic `ktime_get_ns()` (auto-filled if `0` on `write()`) |
| `8..12` | 4 | `device_uid` | `__u32` | 32-bit hardware node ID (e.g. `0x32000001`) |
| `12..16` | 4 | `sequence` | `__u32` | Monotonic ring sequence number |
| `16..20` | 4 | `temp_mc` | `__s32` | Millidegrees Celsius (`42500` = `42.500 °C`) |
| `20..24` | 4 | `current_ma` | `__s32` | Milliamperes (`3250` = `3.250 A`) |
| `24..28` | 4 | `vibration_mg` | `__s32` | Milli-g (`350` = `0.350 g`) |
| `28..30` | 2 | `battery_mv` | `__u16` | Millivolts (`3720`) |
| `30..32` | 2 | `rssi_dbm` | `__s16` | Radio RSSI in dBm (`-58`) |
| `32` | 1 | `flags` | `__u8` | `0x01` Low Battery, `0x02` Fault, `0x04` Calibrated |
| `33..40` | 7 | `reserved` | `__u8[7]` | Explicit zero-padding to 40 bytes |

---

## `ioctl` & `sysfs` Interface

### `ioctl` Commands (`/dev/tgw_ring`, magic `'T'`)
- `TGW_IOC_GET_STATS` (`_IOR('T', 1, struct tgw_ring_stats)`) — Atomically snapshot `produced`, `consumed`, `dropped`, `depth`, `capacity`, `sim_enabled`, `sim_period_ms`.
- `TGW_IOC_RESET` (`_IO('T', 2)`) — Flush `kfifo` and reset counters.
- `TGW_IOC_SET_SIM` (`_IOW('T', 3, struct tgw_sim_config)`) — Enable/disable kernel timer telemetry generator (`10..=10000 ms`).
- `TGW_IOC_INJECT_FAULT` (`_IO('T', 4)`) — Push a fault sample (`92.500 °C`, `16.200 A`, `2.850 g`, `TGW_FLAG_FAULT`) to test downstream alerting.

### `sysfs` Attributes (`/sys/class/tgw_ring/tgw_ring/`)
- `stats` (`0444`) — Single-line human-readable snapshot (`produced=... consumed=... dropped=... depth=... capacity=...`)
- `sim_enable` (`0644`) — `0` / `1` toggle for the kernel timer producer
- `sim_period_ms` (`0644`) — Timer period in milliseconds (`10..=10000`)

---

## Quickstart

### 1. Build & Test on Linux (Module + C CLI + QEMU)
```bash
# Build kernel module & C CLI (-Wall -Wextra -Werror)
make kernel cli cli-static

# Load module and run automated 7-stage driver selftest
sudo insmod kernel/tgw_ring.ko
./userspace/c/tgw_ctl selftest

# Optional: run full isolated QEMU boot test (requires qemu-system-x86 + busybox-static)
bash scripts/qemu-smoke-test.sh

# Unload module cleanly
sudo rmmod tgw_ring
```

### 2. Stream Kernel Telemetry to `telemetry-gateway` via Rust `tgw-bridge`
```bash
# On Linux with tgw_ring.ko loaded and simulator enabled:
./userspace/c/tgw_ctl sim on 500
cd userspace/rust/tgw-bridge
cargo run -- --device /dev/tgw_ring --host 127.0.0.1 --port 9000

# On any OS (Windows / macOS / Linux) without loading the kernel module:
cargo run -- --mock --uid 0x32000001 --count 5 --interval-ms 250 --host 127.0.0.1 --port 9000
```

### 3. Run Rust Bridge Unit & Mock Integration Tests
```bash
cd userspace/rust/tgw-bridge
cargo fmt --all -- --check
cargo clippy --all-targets -- -D warnings
cargo test
```

---

## License

- **Userspace (`userspace/`, `include/`, `scripts/`):** [MIT License](LICENSE)
- **Kernel Module (`kernel/`):** Dual MIT/GPL (`MODULE_LICENSE("Dual MIT/GPL")`)
