#!/usr/bin/env bash
set -euo pipefail

# Build (if needed) and launch an instrumented QNX SDP 8.0 x86_64 QEMU target
# with user-mode TCP port forwarding:
#   127.0.0.1:2222 -> guest :22   (SSH / SCP)
#   127.0.0.1:5555 -> guest :5555 (Physical AI 500 Hz RT arm controller)
#   127.0.0.1:8787 -> guest :8787 (Live telemetry / auxiliary TCP port)
#
# CRITICAL: Never use QNX_HOST for SSH hostnames because qnxsdp-env.sh exports
# QNX_HOST as the host toolchain directory path.

QEMU_VM_DIR="${QEMU_VM_DIR:-$HOME/qnx-qemu-x86_64}"
TARGET_HOST="${TARGET_HOST:-127.0.0.1}"
TARGET_PORT="${TARGET_PORT:-2222}"
ARM_CTRL_PORT="${ARM_CTRL_PORT:-5555}"
TELEM_PORT="${TELEM_PORT:-8787}"
TARGET_USER="${TARGET_USER:-root}"

ZRAM_SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"

if ! command -v mkqnximage >/dev/null 2>&1; then
  if [ -f "$HOME/qnx800/qnxsdp-env.sh" ]; then
    set +u
    # shellcheck disable=SC1091
    source "$HOME/qnx800/qnxsdp-env.sh"
    set -u
  else
    echo "ERROR: mkqnximage not in PATH and ~/qnx800/qnxsdp-env.sh not found."
    exit 1
  fi
fi

SSH_PUB=""
if [ -f "$HOME/.ssh/id_ed25519.pub" ]; then
  SSH_PUB="$HOME/.ssh/id_ed25519.pub"
elif [ -f "$HOME/.ssh/id_rsa.pub" ]; then
  SSH_PUB="$HOME/.ssh/id_rsa.pub"
else
  mkdir -p "$HOME/.ssh"
  chmod 700 "$HOME/.ssh"
  ssh-keygen -q -t ed25519 -N "" -f "$HOME/.ssh/id_ed25519"
  SSH_PUB="$HOME/.ssh/id_ed25519.pub"
fi

if [ ! -f "${QEMU_VM_DIR}/output/disk-qemu.vmdk" ]; then
  echo "=== Building QNX SDP 8.0 QEMU x86_64 target image in ${QEMU_VM_DIR} ==="
  mkdir -p "${QEMU_VM_DIR}"
  (
    cd "${QEMU_VM_DIR}"
    mkqnximage --type=qemu --arch=x86_64 --cpu=2 --ram=1G --graphics=no \
      --ssh-ident="${SSH_PUB}" --noprompt --build
  )
fi

PID_FILE="${QEMU_VM_DIR}/output/qemu.pid"
NEED_START=1
if [ -f "${PID_FILE}" ]; then
  EXISTING_PID="$(cat "${PID_FILE}")"
  CMDLINE=""; [ -r "/proc/${EXISTING_PID}/cmdline" ] && CMDLINE="$(tr '\0' ' ' < "/proc/${EXISTING_PID}/cmdline" 2>/dev/null || true)"
  if kill -0 "${EXISTING_PID}" 2>/dev/null && echo "${CMDLINE}" | grep -q "qemu-system"; then
    if echo "${CMDLINE}" | grep -q "hostfwd=tcp:${TARGET_HOST}:${ARM_CTRL_PORT}-:5555" && \
       echo "${CMDLINE}" | grep -q "hostfwd=tcp:${TARGET_HOST}:${TELEM_PORT}-:8787"; then
      echo "QNX 8.0 QEMU VM already running with required port forwards (PID ${EXISTING_PID})."
      NEED_START=0
    else
      echo "Restarting QNX 8.0 QEMU VM (PID ${EXISTING_PID}) to enable :${ARM_CTRL_PORT} and :${TELEM_PORT} forwards..."
      "${ZRAM_SCRIPT_DIR}/stop_qemu.sh"
    fi
  fi
fi

if [ "${NEED_START}" -eq 1 ]; then
  rm -f "${PID_FILE}" "${QEMU_VM_DIR}/output/qemu.out"
  KVM_ARGS=(-cpu max)
  if [ -w /dev/kvm ]; then
    KVM_ARGS=(-enable-kvm -cpu host)
  fi

  if [ -f "${QEMU_VM_DIR}/output/ifs.bin" ]; then
    BOOT_ARGS=(-kernel output/ifs.bin)
  else
    BOOT_ARGS=(-bios /usr/share/qemu/OVMF.fd)
  fi

  NETDEV_SPEC="user,id=net0,hostfwd=tcp:${TARGET_HOST}:${TARGET_PORT}-:22,hostfwd=tcp:${TARGET_HOST}:${ARM_CTRL_PORT}-:5555,hostfwd=tcp:${TARGET_HOST}:${TELEM_PORT}-:8787"

  echo "=== Starting QNX 8.0 QEMU x86_64 VM (SSH -> ${TARGET_HOST}:${TARGET_PORT}, RT -> :${ARM_CTRL_PORT}, Telem -> :${TELEM_PORT}) ==="
  (
    cd "${QEMU_VM_DIR}"
    qemu-system-x86_64 \
      -smp 2 "${KVM_ARGS[@]}" -m 1G \
      -drive file=output/disk-qemu.vmdk,if=ide,id=drv0 \
      -snapshot \
      -netdev "${NETDEV_SPEC}" \
      -device virtio-net-pci,netdev=net0 \
      -object rng-random,filename=/dev/urandom,id=rng0 \
      -device virtio-rng-pci,rng=rng0 \
      "${BOOT_ARGS[@]}" \
      -display none \
      -serial file:output/qemu.out \
      -pidfile output/qemu.pid \
      -daemonize
  )
fi

echo "Waiting for QNX 8.0 sshd on ${TARGET_HOST}:${TARGET_PORT} ..."
for _ in $(seq 1 45); do
  if UNAME_OUT=$(ssh -n -o BatchMode=yes -o ConnectTimeout=2 -o LogLevel=ERROR -o StrictHostKeyChecking=no -o UserKnownHostsFile=/dev/null -p "${TARGET_PORT}" "${TARGET_USER}@${TARGET_HOST}" "uname -a" 2>/dev/null); then
    echo "QNX 8.0 target ready: ${UNAME_OUT}"
    exit 0
  fi
  sleep 2
done

echo "ERROR: Timed out waiting for QNX 8.0 SSH. Last serial console output:"
tail -n 50 "${QEMU_VM_DIR}/output/qemu.out" 2>/dev/null || true
exit 1
