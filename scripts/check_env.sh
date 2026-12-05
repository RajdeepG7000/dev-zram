#!/usr/bin/env bash
set -euo pipefail

echo "=== dev-zram: WSL2 + QNX SDP 8.0 Environment Verification ==="

FAIL=0

check_cmd() {
  local name="$1"
  if command -v "${name}" >/dev/null 2>&1; then
    echo "[OK]   ${name}: $(command -v "${name}")"
  else
    echo "[MISS] ${name} not found"
    FAIL=1
  fi
}

ZRAM_SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "${ZRAM_SCRIPT_DIR}/.." && pwd)"

echo "--- OS / Filesystem ---"
uname -a
if echo "${REPO_ROOT}" | grep -q "^/mnt/"; then
  echo "[MISS] Project directory (${REPO_ROOT}) is on /mnt/ DrvFs. Move to native WSL2 ext4 (e.g. ~/projects/dev-zram)."
  FAIL=1
else
  echo "[OK]   Native Linux filesystem: ${REPO_ROOT}"
fi

if [ -w /dev/kvm ]; then
  echo "[OK]   Hardware virtualization (/dev/kvm) is writable"
else
  echo "[WARN] /dev/kvm not writable; QEMU will fall back to software emulation"
fi

echo "--- Host Build & Runtime Tools ---"
check_cmd git
check_cmd gcc
check_cmd make
check_cmd ssh
check_cmd scp
check_cmd qemu-system-x86_64
check_cmd python3
check_cmd node
check_cmd npm

if command -v python3 >/dev/null 2>&1; then
  echo "       python3 version: $(python3 --version)"
fi

if command -v node >/dev/null 2>&1; then
  echo "       node version: $(node -v)"
fi

echo "--- QNX SDP 8.0 Toolchain ---"
QNX_ENV="${HOME}/qnx800/qnxsdp-env.sh"
if [ -f "${QNX_ENV}" ]; then
  echo "[OK]   Found ${QNX_ENV}"
  set +u
  # shellcheck disable=SC1090
  source "${QNX_ENV}"
  set -u

  if command -v qcc >/dev/null 2>&1; then
    echo "[OK]   qcc available: $(qcc -V 2>&1 | head -n 1)"
    if qcc -Vgcc_ntox86_64 >/dev/null 2>&1 || qcc -V 2>&1 | grep -q "gcc_ntox86_64"; then
      echo "[OK]   qcc target gcc_ntox86_64 verified"
    else
      echo "[MISS] qcc target gcc_ntox86_64 unavailable"
      FAIL=1
    fi
    if qcc -Vgcc_ntoaarch64le >/dev/null 2>&1 || qcc -V 2>&1 | grep -q "gcc_ntoaarch64le"; then
      echo "[OK]   qcc target gcc_ntoaarch64le verified"
    else
      echo "[MISS] qcc target gcc_ntoaarch64le unavailable"
      FAIL=1
    fi
  else
    echo "[MISS] qcc not in PATH after sourcing ${QNX_ENV}"
    FAIL=1
  fi

  check_cmd mkqnximage
  check_cmd traceprinter
else
  echo "[MISS] ${QNX_ENV} not found. Install QNX SDP 8.0 into ~/qnx800."
  FAIL=1
fi

echo "--- QNX 8.0 QEMU Target Image ---"
QEMU_VM_DIR="${QEMU_VM_DIR:-$HOME/qnx-qemu-x86_64}"
if [ -f "${QEMU_VM_DIR}/output/disk-qemu.vmdk" ] && [ -f "${QEMU_VM_DIR}/output/ifs.bin" ]; then
  echo "[OK]   Prebuilt QNX 8.0 x86_64 QEMU image ready at ${QEMU_VM_DIR}"
else
  echo "[INFO] No prebuilt image at ${QEMU_VM_DIR}; start_qemu.sh will build one via mkqnximage."
fi

if [ "${FAIL}" -ne 0 ]; then
  echo "=== Environment check FAILED (missing required components). ==="
  exit 1
fi

echo "=== All environment checks passed! ==="
