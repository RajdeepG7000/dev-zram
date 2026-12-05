#!/usr/bin/env bash
set -euo pipefail

echo "=== dev-zram: WSL2 + QNX SDP 8.0 Environment Verification ==="

FAIL=0
MISSING_APT=()

check_cmd() {
  local name="$1"
  local apt_pkg="${2:-}"
  if command -v "${name}" >/dev/null 2>&1; then
    echo "[OK]   ${name}: $(command -v "${name}")"
  else
    echo "[MISS] ${name} not found"
    FAIL=1
    if [ -n "${apt_pkg}" ]; then
      MISSING_APT+=("${apt_pkg}")
    fi
  fi
}

check_c_lib() {
  local hdr="$1"
  local libflag="$2"
  local pkg="$3"
  if command -v gcc >/dev/null 2>&1 && \
     printf '#include <%s>\nint main(void){return 0;}\n' "${hdr}" | gcc -x c - -o /tmp/zram_env_probe.$$ "${libflag}" >/dev/null 2>&1; then
    rm -f "/tmp/zram_env_probe.$$"
    echo "[OK]   host <${hdr}> + ${libflag} (${pkg})"
  else
    rm -f "/tmp/zram_env_probe.$$"
    echo "[MISS] host <${hdr}> or ${libflag} missing (install ${pkg})"
    FAIL=1
    MISSING_APT+=("${pkg}")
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

echo "--- Host Build, Compression & Runtime Tools ---"
check_cmd git git
check_cmd gcc build-essential
check_cmd make build-essential
check_cmd ssh openssh-client
check_cmd scp openssh-client
check_cmd qemu-system-x86_64 qemu-system-x86
check_cmd python3 python3
check_cmd lz4 lz4
check_cmd ffmpeg ffmpeg
check_cmd node
check_cmd npm

check_c_lib "lz4.h" "-llz4" "liblz4-dev"
check_c_lib "zstd.h" "-lzstd" "libzstd-dev"

if command -v python3 >/dev/null 2>&1; then
  echo "       python3 version: $(python3 --version)"
  if python3 -m venv --help >/dev/null 2>&1; then
    echo "[OK]   python3 -m venv (python3-venv)"
  else
    echo "[MISS] python3 -m venv unavailable (install python3-venv)"
    FAIL=1
    MISSING_APT+=("python3-venv")
  fi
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
  if [ "${#MISSING_APT[@]}" -gt 0 ]; then
    # Deduplicate apt package hints preserving order
    APT_UNIQ="$(printf '%s\n' "${MISSING_APT[@]}" | awk '!seen[$0]++' | tr '\n' ' ')"
    echo ""
    echo "Install missing Ubuntu/WSL2 host packages with:"
    echo "  sudo apt-get update && sudo apt-get install -y ${APT_UNIQ}"
  fi
  echo "=== Environment check FAILED (missing required components). ==="
  exit 1
fi

echo "=== All environment checks passed! ==="