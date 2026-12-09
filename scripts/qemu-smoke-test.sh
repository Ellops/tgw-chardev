#!/usr/bin/env bash
set -euo pipefail

KVER="${KVER:-$(uname -r)}"
KERNEL_IMAGE="${KERNEL_IMAGE:-/boot/vmlinuz-${KVER}}"
KO_PATH="${KO_PATH:-kernel/tgw_ring.ko}"
CTL_PATH="${CTL_PATH:-userspace/c/tgw_ctl-static}"
BUSYBOX_BIN="${BUSYBOX_BIN:-$(command -v busybox)}"

if [[ ! -r "${KERNEL_IMAGE}" ]]; then
  echo "error: kernel image not readable at ${KERNEL_IMAGE}" >&2
  exit 1
fi
if [[ ! -f "${KO_PATH}" ]]; then
  echo "error: kernel module not found at ${KO_PATH}" >&2
  exit 1
fi
if [[ ! -x "${CTL_PATH}" ]]; then
  echo "error: static CLI binary not executable at ${CTL_PATH}" >&2
  exit 1
fi

WORKDIR="$(mktemp -d)"
trap 'rm -rf "${WORKDIR}"' EXIT

mkdir -p "${WORKDIR}/rootfs/"{bin,sbin,dev,proc,sys,etc}
cp "${BUSYBOX_BIN}" "${WORKDIR}/rootfs/bin/busybox"
chmod +x "${WORKDIR}/rootfs/bin/busybox"
for cmd in sh mount mkdir ls cat echo insmod rmmod dmesg tail poweroff; do
  ln -s /bin/busybox "${WORKDIR}/rootfs/bin/${cmd}"
done

cp "${KO_PATH}" "${WORKDIR}/rootfs/tgw_ring.ko"
cp "${CTL_PATH}" "${WORKDIR}/rootfs/tgw_ctl"
chmod +x "${WORKDIR}/rootfs/tgw_ctl"

cat <<'EOF' > "${WORKDIR}/rootfs/init"
#!/bin/sh
set -eu
mount -t proc proc /proc
mount -t sysfs sysfs /sys
mount -t devtmpfs devtmpfs /dev

echo "=== QEMU: loading tgw_ring.ko ==="
insmod /tgw_ring.ko
ls -l /dev/tgw_ring
cat /sys/class/tgw_ring/tgw_ring/stats

echo "=== QEMU: sysfs sim toggle check ==="
echo 1 > /sys/class/tgw_ring/tgw_ring/sim_enable
cat /sys/class/tgw_ring/tgw_ring/sim_enable
echo 0 > /sys/class/tgw_ring/tgw_ring/sim_enable

echo "=== QEMU: running tgw_ctl selftest ==="
/tgw_ctl selftest

echo "=== QEMU: unloading tgw_ring.ko ==="
rmmod tgw_ring
dmesg | tail -n 15
echo "RMMOD_OK"
poweroff -f
EOF
chmod +x "${WORKDIR}/rootfs/init"

(
  cd "${WORKDIR}/rootfs"
  find . -print0 | cpio --null -ov --format=newc | gzip -9 > "${WORKDIR}/initramfs.cpio.gz"
)

QEMU_LOG="${WORKDIR}/qemu.log"
QEMU_ACCEL_ARGS=(-cpu max)
if [[ -r /dev/kvm && -w /dev/kvm ]]; then
  QEMU_ACCEL_ARGS=(-enable-kvm -cpu host)
fi

set +e
timeout 60 qemu-system-x86_64 \
  "${QEMU_ACCEL_ARGS[@]}" \
  -kernel "${KERNEL_IMAGE}" \
  -initrd "${WORKDIR}/initramfs.cpio.gz" \
  -append "console=ttyS0 rdinit=/init panic=1 quiet" \
  -nographic \
  -no-reboot \
  -m 512M | tee "${QEMU_LOG}"
QEMU_RC=$?
set -e

if [[ ${QEMU_RC} -ne 0 ]]; then
  echo "error: QEMU exited with status ${QEMU_RC}" >&2
  exit "${QEMU_RC}"
fi

grep -q "TGW_SELFTEST: PASS" "${QEMU_LOG}"
grep -q "RMMOD_OK" "${QEMU_LOG}"
echo "QEMU smoke test passed (insmod -> sysfs -> tgw_ctl selftest -> rmmod)"
