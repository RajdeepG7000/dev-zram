#!/usr/bin/env bash
set -euo pipefail

# Execute the full zram_store + zram_lz4 C unit, 8-thread PTHREAD_PRIO_INHERIT
# concurrency, <100 us CoW snapshot, Zstd cold-page compaction, ENOSPC, and
# 50,000-op variable-entropy slab churn suite (build/x86_64/test-store-qnx)
# NATIVELY on a live QNX OS 8.0 x86_64 QEMU + KVM target.
#
# CRITICAL: Never name SSH variables QNX_HOST or script dir variables SCRIPT_DIR
# because qnxsdp-env.sh overwrites both.

TARGET_HOST="${TARGET_HOST:-127.0.0.1}"
TARGET_PORT="${TARGET_PORT:-2222}"
TARGET_USER="${TARGET_USER:-root}"

ZRAM_SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "${ZRAM_SCRIPT_DIR}/.." && pwd)"
BUILD_DIR="${REPO_ROOT}/build/x86_64"
OUT_DIR="${REPO_ROOT}/examples/real_qnx8_qemu"
OUT_FILE="${OUT_DIR}/qnx_target_unit_tests.txt"

if [ -f "$HOME/qnx800/qnxsdp-env.sh" ]; then
  if ! command -v qcc >/dev/null 2>&1 || [ -z "${QNX_TARGET:-}" ]; then
    set +u
    # shellcheck disable=SC1091
    source "$HOME/qnx800/qnxsdp-env.sh"
    set -u
  fi
fi

if [ ! -f "${BUILD_DIR}/test-store-qnx" ]; then
  echo "Binary ${BUILD_DIR}/test-store-qnx missing; invoking 'make qnx'..."
  make -C "${REPO_ROOT}" qnx
fi

if [ ! -f "${BUILD_DIR}/test-store-qnx" ]; then
  echo "ERROR: Expected on-target QNX unit test binary missing at ${BUILD_DIR}/test-store-qnx" >&2
  exit 1
fi

SSH_OPTS=(-o BatchMode=yes -o LogLevel=ERROR -o StrictHostKeyChecking=no -o UserKnownHostsFile=/dev/null -p "${TARGET_PORT}")

TARGET_HOST="${TARGET_HOST}" TARGET_PORT="${TARGET_PORT}" TARGET_USER="${TARGET_USER}" \
  "${ZRAM_SCRIPT_DIR}/stage_qnx_guest.sh"

mkdir -p "${OUT_DIR}"

echo "=== Running native QNX OS 8.0 unit + 50,000-op slab churn suite (test-store-qnx) ==="
ssh "${SSH_OPTS[@]}" "${TARGET_USER}@${TARGET_HOST}" sh -s <<'REMOTE_QNX_UNIT' | tee "${OUT_FILE}"
set -e
export PATH="/tmp/qnx_stage/bin:/proc/boot:/system/bin:/bin:/usr/bin:/sbin:/usr/sbin:${PATH:-}"
export LD_LIBRARY_PATH="/tmp/qnx_stage/lib:/proc/boot:/system/lib:/lib:/usr/lib:${LD_LIBRARY_PATH:-}"

echo "$ uname -a"
uname -a
echo ""
echo "$ /tmp/qnx_stage/bin/test-store-qnx"
/tmp/qnx_stage/bin/test-store-qnx
REMOTE_QNX_UNIT

python3 - "${OUT_FILE}" <<'PY_CHECK_UNIT'
import sys
from pathlib import Path

p = Path(sys.argv[1])
txt = p.read_text(encoding="utf-8")
assert "QNX" in txt and "8.0.0" in txt, "Missing QNX 8.0.0 uname header in qnx_target_unit_tests.txt"
assert "50,000 ops" in txt or "50000" in txt, "Missing 50,000-op slab churn result in qnx_target_unit_tests.txt"
assert "runtime_malloc_calls=0" in txt, "Missing runtime_malloc_calls=0 in qnx_target_unit_tests.txt"
assert "PASSED" in txt, "Missing PASSED banner in qnx_target_unit_tests.txt"
print(f"[PASS] Verified native QNX 8.0 unit + 50k churn suite -> {p}")
PY_CHECK_UNIT
