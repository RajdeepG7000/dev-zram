#!/usr/bin/env bash
set -euo pipefail

# Stage dev-zram binaries, on-target QNX unit tests (test-store-qnx), QNX SDP 8.0
# compression libraries (liblz4.so.1, libzstd.so.1), and QNX6/RAM block drivers
# (mkqnx6fs, devb-loopback, devb-ram, io-blk.so, fs-qnx6.so, cam-disk.so) onto a
# running QNX OS 8.0 x86_64 QEMU VM.
#
# CRITICAL: Never name SSH variables QNX_HOST or script dir variables SCRIPT_DIR
# because qnxsdp-env.sh overwrites both.

TARGET_HOST="${TARGET_HOST:-127.0.0.1}"
TARGET_PORT="${TARGET_PORT:-2222}"
TARGET_USER="${TARGET_USER:-root}"

ZRAM_SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "${ZRAM_SCRIPT_DIR}/.." && pwd)"
BUILD_DIR="${REPO_ROOT}/build/x86_64"

if [ -f "$HOME/qnx800/qnxsdp-env.sh" ]; then
  if ! command -v qcc >/dev/null 2>&1 || [ -z "${QNX_TARGET:-}" ]; then
    set +u
    # shellcheck disable=SC1091
    source "$HOME/qnx800/qnxsdp-env.sh"
    set -u
  fi
fi

QNX_X86_SYSROOT="${QNX_TARGET:-$HOME/qnx800/target/qnx}/x86_64"

REQ_BINS=(dev-zram zramctl zram-bench test-store-qnx)
if [ -f "${REPO_ROOT}/examples/hello_cow_snap.c" ]; then
  REQ_BINS+=(hello-cow-snap)
fi
if [ -f "${REPO_ROOT}/tools/qnx_arm_rt_ctrl.c" ]; then
  REQ_BINS+=(qnx-arm-rt-ctrl)
fi

for bin in "${REQ_BINS[@]}"; do
  if [ ! -f "${BUILD_DIR}/${bin}" ]; then
    echo "Binary ${BUILD_DIR}/${bin} missing; invoking 'make qnx'..."
    make -C "${REPO_ROOT}" qnx
    break
  fi
done

for bin in "${REQ_BINS[@]}"; do
  if [ ! -f "${BUILD_DIR}/${bin}" ]; then
    echo "ERROR: Expected QNX x86_64 binary missing at ${BUILD_DIR}/${bin}" >&2
    exit 1
  fi
done

SSH_OPTS=(-o BatchMode=yes -o LogLevel=ERROR -o StrictHostKeyChecking=no -o UserKnownHostsFile=/dev/null -p "${TARGET_PORT}")
SCP_OPTS=(-o BatchMode=yes -o LogLevel=ERROR -o StrictHostKeyChecking=no -o UserKnownHostsFile=/dev/null -P "${TARGET_PORT}")

if [ "${TARGET_HOST}" = "127.0.0.1" ] && [ -x "${ZRAM_SCRIPT_DIR}/start_qemu.sh" ]; then
  TARGET_HOST="${TARGET_HOST}" TARGET_PORT="${TARGET_PORT}" "${ZRAM_SCRIPT_DIR}/start_qemu.sh"
elif ! ssh -n -o ConnectTimeout=2 "${SSH_OPTS[@]}" "${TARGET_USER}@${TARGET_HOST}" "uname -a" >/dev/null 2>&1; then
  echo "ERROR: Cannot reach QNX 8.0 target at ${TARGET_USER}@${TARGET_HOST}:${TARGET_PORT}" >&2
  exit 1
fi

echo "=== Staging dev-zram binaries and QNX SDP 8.0 tools/libs into /tmp/qnx_stage ==="
ssh -n "${SSH_OPTS[@]}" "${TARGET_USER}@${TARGET_HOST}" \
  "export PATH=/proc/boot:/system/bin:/bin:/usr/bin:/sbin:/usr/sbin:\$PATH; umount -f /mnt/zram >/dev/null 2>&1 || true; slay -f devb-loopback >/dev/null 2>&1 || true; slay -f devb-ram >/dev/null 2>&1 || true; slay -f qnx-arm-rt-ctrl >/dev/null 2>&1 || true; slay -f dev-zram >/dev/null 2>&1 || true; sleep 0.2; rm -rf /tmp/qnx_stage 2>/dev/null || true; mkdir -p /tmp/qnx_stage/bin /tmp/qnx_stage/lib"

STAGE_SYS_BINS=()
for cand in \
  "${QNX_X86_SYSROOT}/sbin/mkqnx6fs" \
  "${QNX_X86_SYSROOT}/sbin/devb-loopback" \
  "${QNX_X86_SYSROOT}/sbin/devb-ram"; do
  if [ -f "${cand}" ]; then
    STAGE_SYS_BINS+=("${cand}")
  fi
done
if [ "${#STAGE_SYS_BINS[@]}" -gt 0 ]; then
  scp "${SCP_OPTS[@]}" "${STAGE_SYS_BINS[@]}" "${TARGET_USER}@${TARGET_HOST}:/tmp/qnx_stage/bin/"
fi

STAGE_LIBS=()
for cand in \
  "${QNX_X86_SYSROOT}/usr/lib/liblz4.so.1" \
  "${QNX_X86_SYSROOT}/usr/lib/libzstd.so.1" \
  "${QNX_X86_SYSROOT}/lib/dll/io-blk.so" \
  "${QNX_X86_SYSROOT}/lib/dll/fs-qnx6.so" \
  "${QNX_X86_SYSROOT}/lib/dll/cam-disk.so"; do
  if [ -f "${cand}" ]; then
    STAGE_LIBS+=("${cand}")
  fi
done
if [ "${#STAGE_LIBS[@]}" -gt 0 ]; then
  scp "${SCP_OPTS[@]}" "${STAGE_LIBS[@]}" "${TARGET_USER}@${TARGET_HOST}:/tmp/qnx_stage/lib/"
fi

PROJECT_BINS=()
for bin in dev-zram zramctl zram-bench hello-cow-snap qnx-arm-rt-ctrl test-store-qnx; do
  if [ -f "${BUILD_DIR}/${bin}" ]; then
    PROJECT_BINS+=("${BUILD_DIR}/${bin}")
  fi
done
scp "${SCP_OPTS[@]}" "${PROJECT_BINS[@]}" "${TARGET_USER}@${TARGET_HOST}:/tmp/qnx_stage/bin/"

ssh "${SSH_OPTS[@]}" "${TARGET_USER}@${TARGET_HOST}" sh -s <<'REMOTE_LINK'
set -e
export PATH="/proc/boot:/system/bin:/bin:/usr/bin:/sbin:/usr/sbin:${PATH:-}"
chmod +x /tmp/qnx_stage/bin/* 2>/dev/null || true
for b in dev-zram zramctl zram-bench hello-cow-snap qnx-arm-rt-ctrl test-store-qnx; do
  if [ -f "/tmp/qnx_stage/bin/${b}" ]; then
    rm -f "/tmp/${b}" 2>/dev/null || true
    ln -sf "/tmp/qnx_stage/bin/${b}" "/tmp/${b}"
  fi
done
[ -f /tmp/qnx_stage/lib/liblz4.so.1 ] && ln -sf liblz4.so.1 /tmp/qnx_stage/lib/liblz4.so || true
[ -f /tmp/qnx_stage/lib/libzstd.so.1 ] && ln -sf libzstd.so.1 /tmp/qnx_stage/lib/libzstd.so || true
REMOTE_LINK

cat <<EOF
=== QNX 8.0 Guest Staging Complete (${TARGET_USER}@${TARGET_HOST}:${TARGET_PORT}) ===
Connect interactively and export staged paths with:
  ssh -p ${TARGET_PORT} ${TARGET_USER}@${TARGET_HOST}
  export PATH=/tmp/qnx_stage/bin:/proc/boot:/system/bin:/bin:/usr/bin:/sbin:/usr/sbin:\$PATH
  export LD_LIBRARY_PATH=/tmp/qnx_stage/lib:/proc/boot:/system/lib:/lib:/usr/lib:\${LD_LIBRARY_PATH:-}
EOF
