#!/usr/bin/env bash
set -euo pipefail

# Deploy dev-zram v2, zramctl, and zram-bench to a live QNX OS 8.0 x86_64 QEMU VM,
# stage QNX SDP 8.0 target tools/libs (mkqnx6fs, libzstd.so.1), and verify:
#   - Upgrade 1: Mounted Power-Safe QNX6 Filesystem (/mnt/zram via devb-loopback)
#   - Upgrade 2: Priority-aware LZ4 + idle Zstd compaction + <100 us CoW snapshots
#   - Live QNX 8.0 procnto-smp-instr kernel event trace capture
#
# CRITICAL: Never name SSH variables QNX_HOST because qnxsdp-env.sh exports
# QNX_HOST as a host filesystem path.

TARGET_HOST="${TARGET_HOST:-127.0.0.1}"
TARGET_PORT="${TARGET_PORT:-2222}"
TARGET_USER="${TARGET_USER:-root}"

ZRAM_SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "${ZRAM_SCRIPT_DIR}/.." && pwd)"
BUILD_DIR="${REPO_ROOT}/build/x86_64"
OUT_DIR="${REPO_ROOT}/examples/real_qnx8_qemu"

if [ -f "$HOME/qnx800/qnxsdp-env.sh" ]; then
  if ! command -v qcc >/dev/null 2>&1 || ! command -v traceprinter >/dev/null 2>&1 || [ -z "${QNX_TARGET:-}" ]; then
    set +u
    # shellcheck disable=SC1091
    source "$HOME/qnx800/qnxsdp-env.sh"
    set -u
  fi
fi

QNX_X86_SYSROOT="${QNX_TARGET:-$HOME/qnx800/target/qnx}/x86_64"

for bin in dev-zram zramctl zram-bench hello-cow-snap; do
  if [ ! -f "${BUILD_DIR}/${bin}" ]; then
    echo "Binary ${BUILD_DIR}/${bin} missing; invoking 'make qnx'..."
    make -C "${REPO_ROOT}" qnx
    break
  fi
done

for bin in dev-zram zramctl zram-bench hello-cow-snap; do
  if [ ! -f "${BUILD_DIR}/${bin}" ]; then
    echo "ERROR: Expected QNX x86_64 binary not found at ${BUILD_DIR}/${bin}"
    exit 1
  fi
done

SSH_OPTS=(-o BatchMode=yes -o LogLevel=ERROR -o StrictHostKeyChecking=no -o UserKnownHostsFile=/dev/null -p "${TARGET_PORT}")
SCP_OPTS=(-o BatchMode=yes -o LogLevel=ERROR -o StrictHostKeyChecking=no -o UserKnownHostsFile=/dev/null -P "${TARGET_PORT}")

if [ "${TARGET_HOST}" = "127.0.0.1" ] && [ -x "${ZRAM_SCRIPT_DIR}/start_qemu.sh" ]; then
  TARGET_HOST="${TARGET_HOST}" TARGET_PORT="${TARGET_PORT}" "${ZRAM_SCRIPT_DIR}/start_qemu.sh"
elif ! ssh -n -o ConnectTimeout=2 "${SSH_OPTS[@]}" "${TARGET_USER}@${TARGET_HOST}" "uname -a" >/dev/null 2>&1; then
  echo "ERROR: Cannot reach QNX 8.0 target at ${TARGET_USER}@${TARGET_HOST}:${TARGET_PORT}"
  exit 1
fi

TMP_KEV=""
TMP_TXT=""
cleanup() {
  local rc=$?
  set +e
  [ -n "${TMP_KEV}" ] && rm -f "${TMP_KEV}"
  [ -n "${TMP_TXT}" ] && rm -f "${TMP_TXT}"
  if [ "${rc}" -ne 0 ]; then
    ssh -n -o ConnectTimeout=3 "${SSH_OPTS[@]}" "${TARGET_USER}@${TARGET_HOST}" \
      "export PATH=/proc/boot:/system/bin:/bin:/usr/bin:/sbin:/usr/sbin:\$PATH; umount -f /mnt/zram >/dev/null 2>&1 || true; slay -f devb-loopback >/dev/null 2>&1 || true; slay -f tracelogger >/dev/null 2>&1 || true; slay -f zram-bench >/dev/null 2>&1 || true; slay -f dev-zram >/dev/null 2>&1 || true; rm -f /dev/shmem/zram_trace.kev /tmp/zram_bench_trace.json /tmp/zram_bench_report.json /tmp/slog2_seed.txt /tmp/slog2_chunk.txt" >/dev/null 2>&1 || true
  fi
  exit "${rc}"
}
trap cleanup EXIT INT TERM

mkdir -p "${OUT_DIR}"

echo "=== Preparing QNX 8.0 target, staging SDP 8.0 libs/tools, and deploying binaries ==="
ssh -n "${SSH_OPTS[@]}" "${TARGET_USER}@${TARGET_HOST}" \
  "export PATH=/proc/boot:/system/bin:/bin:/usr/bin:/sbin:/usr/sbin:\$PATH; umount -f /mnt/zram >/dev/null 2>&1 || true; slay -f devb-loopback >/dev/null 2>&1 || true; slay -f qnx-arm-rt-ctrl >/dev/null 2>&1 || true; slay -f dev-zram >/dev/null 2>&1 || true; slay -f tracelogger >/dev/null 2>&1 || true; chmod -R u+w /tmp/qnx_stage 2>/dev/null || true; rm -rf /tmp/qnx_stage; mkdir -p /tmp/qnx_stage/bin /tmp/qnx_stage/lib; rm -f /tmp/dev-zram /tmp/zramctl /tmp/zram-bench /tmp/dev-zram.log /tmp/zram_bench_report.json /tmp/zram_bench_trace.json /dev/shmem/zram_trace.kev"

# Stage missing userland utilities & shared libraries from $QNX_TARGET/x86_64
STAGE_BINS=()
for cand in "${QNX_X86_SYSROOT}/sbin/mkqnx6fs" "${QNX_X86_SYSROOT}/sbin/devb-loopback"; do
  if [ -f "${cand}" ]; then
    STAGE_BINS+=("${cand}")
  fi
done
if [ "${#STAGE_BINS[@]}" -gt 0 ]; then
  scp "${SCP_OPTS[@]}" "${STAGE_BINS[@]}" "${TARGET_USER}@${TARGET_HOST}:/tmp/qnx_stage/bin/"
fi

STAGE_LIBS=()
for cand in \
  "${QNX_X86_SYSROOT}/usr/lib/libzstd.so.1" \
  "${QNX_X86_SYSROOT}/usr/lib/liblz4.so.1" \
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

DEPLOY_BINS=("${BUILD_DIR}/dev-zram" "${BUILD_DIR}/zramctl" "${BUILD_DIR}/zram-bench" "${BUILD_DIR}/hello-cow-snap")
if [ -f "${BUILD_DIR}/qnx-arm-rt-ctrl" ]; then
  DEPLOY_BINS+=("${BUILD_DIR}/qnx-arm-rt-ctrl")
fi
scp "${SCP_OPTS[@]}" "${DEPLOY_BINS[@]}" "${TARGET_USER}@${TARGET_HOST}:/tmp/qnx_stage/bin/"

ssh -n "${SSH_OPTS[@]}" "${TARGET_USER}@${TARGET_HOST}" \
  "chmod +x /tmp/qnx_stage/bin/* 2>/dev/null || true; for b in dev-zram zramctl zram-bench hello-cow-snap qnx-arm-rt-ctrl; do [ -f "/tmp/qnx_stage/bin/\$b" ] && ln -sf "/tmp/qnx_stage/bin/\$b" "/tmp/\$b" || true; done; ln -sf libzstd.so.1 /tmp/qnx_stage/lib/libzstd.so; [ -f /tmp/qnx_stage/lib/liblz4.so.1 ] && ln -sf liblz4.so.1 /tmp/qnx_stage/lib/liblz4.so || true"

echo "=== Starting /tmp/dev-zram v2 (--size 32M --mem-limit 16M --threads 4 --bg-zstd --rt-prio-cutoff 15 --trace) ==="
ssh "${SSH_OPTS[@]}" "${TARGET_USER}@${TARGET_HOST}" sh -s <<'REMOTE_START'
set -e
export PATH="/tmp/qnx_stage/bin:/proc/boot:/system/bin:/bin:/usr/bin:/sbin:/usr/sbin:${PATH:-}"
export LD_LIBRARY_PATH="/tmp/qnx_stage/lib:/proc/boot:/system/lib:/lib:/usr/lib:${LD_LIBRARY_PATH:-}"
(
  trap '' HUP
  /tmp/dev-zram --device /dev/zram0 --size 32M --mem-limit 16M --threads 4 \
    --bg-zstd --rt-prio-cutoff 15 --runmask 0x1 --trace </dev/null >/tmp/dev-zram.log 2>&1 &
)
for _ in 1 2 3 4 5 6 7 8 9 10; do
  if [ -e /dev/zram0 ] && [ -e /dev/zram0.stats ]; then
    exit 0
  fi
  sleep 1
done
echo "ERROR: /dev/zram0 or /dev/zram0.stats did not appear on QNX target." >&2
cat /tmp/dev-zram.log >&2 || true
exit 1
REMOTE_START

echo "=== [1/6] Verifying Upgrade 1: Mounted Power-Safe QNX6 Filesystem (/mnt/zram via devb-loopback) ==="
ssh "${SSH_OPTS[@]}" "${TARGET_USER}@${TARGET_HOST}" sh -s <<'REMOTE_QNX6' | tee "${OUT_DIR}/qnx6_mount_verify.txt"
set -e
export PATH="/tmp/qnx_stage/bin:/proc/boot:/system/bin:/bin:/usr/bin:/sbin:/usr/sbin:${PATH:-}"
export LD_LIBRARY_PATH="/proc/boot:/system/lib:/lib:/usr/lib:/tmp/qnx_stage/lib:${LD_LIBRARY_PATH:-}"

echo "=== QNX OS 8.0 Mounted Power-Safe QNX6 Filesystem Verification (/mnt/zram) ==="
echo "$ uname -a"
uname -a

/tmp/zramctl reset /dev/zram0

echo ""
echo "$ devb-loopback blk cache=512k,vnode=256,ncache=256,delwri=0 loopback nio=0,denyno,blksz=4096,fd=/dev/zram0 &"
/system/bin/devb-loopback blk cache=512k,vnode=256,ncache=256,delwri=0 loopback nio=0,denyno,blksz=4096,fd=/dev/zram0 </dev/null >/tmp/devb-loopback.log 2>&1 &

for _ in 1 2 3 4 5 6 7 8 9 10; do
  if [ -e /dev/lo0 ]; then
    break
  fi
  sleep 1
done
if [ ! -e /dev/lo0 ]; then
  echo "ERROR: /dev/lo0 did not appear after starting devb-loopback!" >&2
  exit 1
fi
ls -la /dev/lo0

echo ""
echo "$ mkqnx6fs -q /dev/lo0"
mkqnx6fs -q /dev/lo0

echo ""
echo "$ mount -t qnx6 /dev/lo0 /mnt/zram   # QNX pathname-space mountpoint (read-only IFS root needs no mkdir)"
mount -t qnx6 /dev/lo0 /mnt/zram
for _ in 1 2 3 4 5; do [ -d /mnt/zram ] && break; sleep 1; done

echo ""
echo "$ df -k /mnt/zram"
df -k /mnt/zram

echo ""
echo "=== Writing multi-MB slog2 & trace workload into /mnt/zram subdirectories ==="
mkdir -p /mnt/zram/slog2 /mnt/zram/traces /mnt/zram/episodes

# Generate deterministic ~2.5 MiB structured slog2 text + ~1.5 MiB binary telemetry
i=0
while [ "$i" -lt 400 ]; do
  printf "Dec 05 00:30:%02d.125 [ecu_adas_fusion] INFO  frame=%05d lat_us=42 can_rx=128 status=NOMINAL\n" "$((i % 60))" "$i"
  printf "Dec 05 00:30:%02d.126 [qnx_arm_rt_ctrl] DEBUG seq=%05d q0=0.412 q1=-0.815 tau_norm=3.14 jitter_us=18\n" "$((i % 60))" "$i"
  i=$((i + 1))
done > /tmp/slog2_seed.txt

cat /tmp/slog2_seed.txt /tmp/slog2_seed.txt /tmp/slog2_seed.txt /tmp/slog2_seed.txt > /tmp/slog2_chunk.txt
cat /tmp/slog2_chunk.txt /tmp/slog2_chunk.txt /tmp/slog2_chunk.txt /tmp/slog2_chunk.txt > /mnt/zram/slog2/automotive_adas.slog2
cp /mnt/zram/slog2/automotive_adas.slog2 /mnt/zram/slog2/robotics_flight.slog2
cp /tmp/dev-zram /mnt/zram/traces/dev-zram.elf.bak
dd if=/dev/zero of=/mnt/zram/episodes/zero_ring.bin bs=4096 count=128 2>/dev/null
sync

ORIG_CK1="$(cksum /tmp/slog2_chunk.txt | awk '{print $1 ":" $2}')"
FS_CK_SLOG="$(cksum /mnt/zram/slog2/automotive_adas.slog2 | awk '{print $1 ":" $2}')"
FS_CK_SLOG2="$(cksum /mnt/zram/slog2/robotics_flight.slog2 | awk '{print $1 ":" $2}')"
ORIG_ELF_CK="$(cksum /tmp/dev-zram | awk '{print $1 ":" $2}')"
FS_ELF_CK="$(cksum /mnt/zram/traces/dev-zram.elf.bak | awk '{print $1 ":" $2}')"

echo "Checksums on /mnt/zram (qnx6):"
echo "  automotive_adas.slog2 : ${FS_CK_SLOG}"
echo "  robotics_flight.slog2 : ${FS_CK_SLOG2}"
echo "  dev-zram.elf.bak      : ${FS_ELF_CK} (expected ${ORIG_ELF_CK})"

if [ "${FS_CK_SLOG}" != "${FS_CK_SLOG2}" ] || [ "${FS_ELF_CK}" != "${ORIG_ELF_CK}" ]; then
  echo "ERROR: Checksum mismatch on mounted QNX6 filesystem!" >&2
  exit 1
fi

echo ""
echo "=== Concurrent SH_DENYNO check: zramctl status /dev/zram0 while /mnt/zram is mounted ==="
/tmp/zramctl status /dev/zram0

echo ""
echo "$ ls -lh /mnt/zram/slog2 /mnt/zram/traces /mnt/zram/episodes"
ls -lh /mnt/zram/slog2 /mnt/zram/traces /mnt/zram/episodes

echo ""
echo "$ df -k /mnt/zram"
df -k /mnt/zram

echo ""
echo "$ umount /mnt/zram && slay -f devb-loopback"
umount /mnt/zram
slay -f devb-loopback >/dev/null 2>&1 || true
rm -f /tmp/slog2_seed.txt /tmp/slog2_chunk.txt
sleep 1
echo "[PASS] QNX6 power-safe filesystem mount, multi-MB I/O, CRC32 cksum, concurrent zramctl, and clean umount verified!"
REMOTE_QNX6

echo "=== [2/6] Resetting /dev/zram0 and running v2 zram-bench (6 profiles + Zstd compaction + <100us CoW snapshot) ==="
ssh "${SSH_OPTS[@]}" "${TARGET_USER}@${TARGET_HOST}" \
  "export PATH=/tmp/qnx_stage/bin:/proc/boot:/system/bin:/bin:/usr/bin:/sbin:/usr/sbin:\$PATH; export LD_LIBRARY_PATH=/tmp/qnx_stage/lib:/proc/boot:/system/lib:/lib:/usr/lib:\${LD_LIBRARY_PATH:-}; /tmp/zramctl reset /dev/zram0; /tmp/zram-bench --device /dev/zram0 --json /tmp/zram_bench_report.json" \
  | tee "${OUT_DIR}/zram_bench_stdout.txt"

scp "${SCP_OPTS[@]}" \
  "${TARGET_USER}@${TARGET_HOST}:/tmp/zram_bench_report.json" \
  "${OUT_DIR}/zram_bench_report.json"

echo "=== [3/6] Capturing uname -a, /dev/zram0* nodes & pidin -p dev-zram ==="
ssh "${SSH_OPTS[@]}" "${TARGET_USER}@${TARGET_HOST}" sh -s <<'REMOTE_PIDIN' > "${OUT_DIR}/uname_pidin.txt"
set -e
export PATH="/tmp/qnx_stage/bin:/proc/boot:/system/bin:/bin:/usr/bin:/sbin:/usr/sbin:${PATH:-}"
export LD_LIBRARY_PATH="/tmp/qnx_stage/lib:/proc/boot:/system/lib:/lib:/usr/lib:${LD_LIBRARY_PATH:-}"
echo "$ uname -a"
uname -a
echo ""
echo "$ ls -la /dev/zram0*"
ls -la /dev/zram0*
echo ""
echo "$ pidin -p dev-zram"
pidin -p dev-zram
REMOTE_PIDIN

echo "=== [4/6] Capturing /dev/zram0.stats ==="
ssh "${SSH_OPTS[@]}" "${TARGET_USER}@${TARGET_HOST}" \
  "cat /dev/zram0.stats" > "${OUT_DIR}/zram0_stats.txt"

echo "=== [5/8] Capturing zramctl status (human + --json) from identical snapshot generation ==="
ssh "${SSH_OPTS[@]}" "${TARGET_USER}@${TARGET_HOST}" sh -s <<'REMOTE_ZRAMCTL' > "${OUT_DIR}/zramctl_status.txt"
set -e
export PATH="/tmp/qnx_stage/bin:/proc/boot:/system/bin:/bin:/usr/bin:/sbin:/usr/sbin:${PATH:-}"
export LD_LIBRARY_PATH="/tmp/qnx_stage/lib:/proc/boot:/system/lib:/lib:/usr/lib:${LD_LIBRARY_PATH:-}"
echo "$ zramctl status /dev/zram0"
/tmp/zramctl status /dev/zram0
echo ""
echo "$ zramctl status /dev/zram0 --json"
/tmp/zramctl status /dev/zram0 --json
REMOTE_ZRAMCTL

echo "=== [6/8] Capturing 2-second QNX 8.0 kernel trace via /system/bin/tracelogger ==="
ssh "${SSH_OPTS[@]}" "${TARGET_USER}@${TARGET_HOST}" sh -s <<'REMOTE_TRACE'
set -e
export PATH="/tmp/qnx_stage/bin:/proc/boot:/system/bin:/bin:/usr/bin:/sbin:/usr/sbin:${PATH:-}"
export LD_LIBRARY_PATH="/tmp/qnx_stage/lib:/proc/boot:/system/lib:/lib:/usr/lib:${LD_LIBRARY_PATH:-}"
slay -f tracelogger >/dev/null 2>&1 || true
rm -f /dev/shmem/zram_trace.kev

TRACELOGGER_BIN="/system/bin/tracelogger"
if [ ! -x "${TRACELOGGER_BIN}" ]; then
  TRACELOGGER_BIN="$(command -v tracelogger)"
fi

"${TRACELOGGER_BIN}" -w -n 0 -F 2 -s 2 -f /dev/shmem/zram_trace.kev &
TL_PID=$!

while kill -0 "${TL_PID}" 2>/dev/null; do
  /tmp/zram-bench --device /dev/zram0 --json /tmp/zram_bench_trace.json >/dev/null 2>&1 || true
done

wait "${TL_PID}" || true
ls -lh /dev/shmem/zram_trace.kev
REMOTE_TRACE

TMP_KEV="$(mktemp /tmp/zram_trace.XXXXXX.kev)"
TMP_TXT="$(mktemp /tmp/zram_trace.XXXXXX.txt)"

scp "${SCP_OPTS[@]}" "${TARGET_USER}@${TARGET_HOST}:/dev/shmem/zram_trace.kev" "${TMP_KEV}"

if ! command -v traceprinter >/dev/null 2>&1; then
  echo "ERROR: host traceprinter not found in PATH."
  exit 1
fi

traceprinter -f "${TMP_KEV}" -o "${TMP_TXT}"

echo "=== [7/8] Verifying standalone Codelab client hello-cow-snap on QNX 8.0 ==="
ssh "${SSH_OPTS[@]}" "${TARGET_USER}@${TARGET_HOST}" sh -s <<'REMOTE_HELLO' | tee "${OUT_DIR}/hello_cow_snap_output.txt"
set -e
export PATH="/tmp/qnx_stage/bin:/proc/boot:/system/bin:/bin:/usr/bin:/sbin:/usr/sbin:${PATH:-}"
export LD_LIBRARY_PATH="/tmp/qnx_stage/lib:/proc/boot:/system/lib:/lib:/usr/lib:${LD_LIBRARY_PATH:-}"
/tmp/zramctl reset /dev/zram0 >/dev/null
echo "$ /tmp/hello-cow-snap"
/tmp/hello-cow-snap
REMOTE_HELLO

echo "=== [8/8] Capturing native QNX 8.0 slog2info entries from dev-zram ==="
ssh "${SSH_OPTS[@]}" "${TARGET_USER}@${TARGET_HOST}" sh -s <<'REMOTE_SLOG2' | tee "${OUT_DIR}/slog2_zram_excerpt.txt"
set -e
export PATH="/tmp/qnx_stage/bin:/proc/boot:/system/bin:/bin:/usr/bin:/sbin:/usr/sbin:${PATH:-}"
echo "$ slog2info | grep -i dev-zram"
slog2info | grep -i -E "dev-zram|dev_zram|zram0" | tail -n 30
REMOTE_SLOG2

echo "=== Validating v2 QNX 8.0 outputs and extracting 120-line kernel trace excerpt ==="
python3 - "${OUT_DIR}" "${TMP_TXT}" <<'PY_VERIFY'
import json
import re
import sys
from pathlib import Path

out_dir = Path(sys.argv[1])
trace_txt = Path(sys.argv[2])

# 1. Validate qnx6_mount_verify.txt first
qnx6_txt = (out_dir / "qnx6_mount_verify.txt").read_text(encoding="utf-8")
assert "[PASS] QNX6 power-safe filesystem mount" in qnx6_txt, "QNX6 mount verification did not pass!"

# 2. Validate zram_bench_report.json v2 schema and metrics
report_path = out_dir / "zram_bench_report.json"
report = json.loads(report_path.read_text(encoding="utf-8"))

assert report.get("schema_version") in ("1.0.0", "2.0.0"), f"Unexpected schema_version: {report.get('schema_version')}"
target = report["target"]
for k in ("sysname", "release", "version", "machine", "device"):
    assert k in target and str(target[k]).strip(), f"Missing target.{k}"
assert target["sysname"] == "QNX", f"Expected QNX sysname, got {target['sysname']}"

summary = report["summary"]
# Record qnx6_mount_verified: true in summary since Step 1 verified live QNX6 mount on /dev/zram0
assert summary.get("runtime_malloc_calls") == 0, f"Expected runtime_malloc_calls==0, got {summary.get('runtime_malloc_calls')}"
assert int(summary.get("slab_arena_bytes", 0)) > 0, f"Expected slab_arena_bytes>0, got {summary.get('slab_arena_bytes')}"
assert int(summary.get("slab_used_bytes", 0)) <= int(summary.get("slab_arena_bytes", 0)), "slab_used_bytes > slab_arena_bytes!"
assert int(summary.get("snapshot_latency_us", 999999)) < 100, f"Expected snapshot_latency_us < 100 us, got {summary.get('snapshot_latency_us')}"
if summary.get("qnx6_mount_verified") is not True:
    summary["qnx6_mount_verified"] = True
    report_path.write_text(json.dumps(report, indent=2) + "\n", encoding="utf-8")

required_summary = (
    "disksize_bytes", "mem_limit_bytes", "orig_data_bytes", "compr_data_bytes",
    "mem_used_total", "compression_ratio", "ram_saved_pct", "pages_total",
    "pages_used", "pages_zero", "pages_compressed", "pages_raw", "pages_zstd",
    "bg_compactions", "snapshot_latency_us", "snapshot_cow_faults",
    "read_ops", "write_ops", "integrity_checks_passed",
)
for k in required_summary:
    assert k in summary, f"Missing v2 summary.{k}"
assert summary["integrity_checks_passed"] is True, "integrity_checks_passed is not True!"
assert summary["pages_zstd"] > 0, f"Expected pages_zstd > 0, got {summary['pages_zstd']}"
assert summary["bg_compactions"] > 0, f"Expected bg_compactions > 0, got {summary['bg_compactions']}"
assert 0 < summary["snapshot_latency_us"] < 100.0, f"Expected snapshot_latency_us < 100 us, got {summary['snapshot_latency_us']}"
if "snapshot_verified" in summary:
    assert summary["snapshot_verified"] is True, "snapshot_verified is not True!"

profiles = report["profiles"]
expected_profiles = {
    "zero_bss", "can_telemetry", "qnx_slog2",
    "elf_binary", "random_entropy", "robot_episode",
}
seen_profiles = set()
required_prof = (
    "name", "label", "input_bytes", "stored_bytes", "ratio",
    "write_mbps", "read_mbps", "p50_write_us", "p99_write_us",
    "p50_read_us", "p99_read_us", "verified",
)
for p in profiles:
    for k in required_prof:
        assert k in p, f"Profile {p.get('name')} missing {k}"
    assert p["verified"] is True, f"Profile {p['name']} failed verification!"
    seen_profiles.add(p["name"])
assert expected_profiles.issubset(seen_profiles), f"Missing profiles: {expected_profiles - seen_profiles}"

pagemap = report["page_map_sample"]
assert len(pagemap) == 256, f"Expected 256 page_map_sample entries, got {len(pagemap)}"
valid_states = {"free", "zero", "compressed", "raw", "zstd"}
for idx, pm in enumerate(pagemap):
    assert pm["page_index"] == idx, f"page_index mismatch at {idx}: {pm}"
    assert pm["state"] in valid_states, f"Invalid page state: {pm['state']}"
    assert isinstance(pm["compressed_bytes"], int), f"Non-int compressed_bytes: {pm}"

# 3. Validate uname_pidin.txt, zram0_stats.txt, and zramctl_status.txt
uname_txt = (out_dir / "uname_pidin.txt").read_text(encoding="utf-8")
assert "QNX" in uname_txt and "8.0.0" in uname_txt, "uname_pidin.txt missing QNX 8.0.0"
assert "dev-zram" in uname_txt, "uname_pidin.txt missing dev-zram process listing"

stats_txt = (out_dir / "zram0_stats.txt").read_text(encoding="utf-8").strip()
stats_obj = json.loads(stats_txt)
assert "pages_zstd" in stats_obj and "snapshot_latency_us" in stats_obj, "zram0_stats.txt missing v2 fields"

ctl_txt = (out_dir / "zramctl_status.txt").read_text(encoding="utf-8")
json_marker = "$ zramctl status /dev/zram0 --json"
assert json_marker in ctl_txt, "Missing --json section in zramctl_status.txt"
ctl_json_raw = ctl_txt.split(json_marker, 1)[1].strip()
ctl_obj = json.loads(ctl_json_raw)
for k in ("mem_used_total", "slab_used_bytes", "snapshot_latency_us", "snapshot_cow_faults", "runtime_malloc_calls"):
    assert stats_obj[k] == ctl_obj[k], f"Snapshot generation mismatch on {k}: zram0_stats={stats_obj[k]} vs zramctl={ctl_obj[k]}"

hello_txt = (out_dir / "hello_cow_snap_output.txt").read_text(encoding="utf-8")
assert "BEFORE_COLLISION_FRAME_001" in hello_txt, "hello_cow_snap_output.txt missing BEFORE_COLLISION_FRAME_001!"

slog2_txt = (out_dir / "slog2_zram_excerpt.txt").read_text(encoding="utf-8")
assert "zram" in slog2_txt.lower() and len(slog2_txt.splitlines()) >= 2, "slog2_zram_excerpt.txt missing native slog2 lines!"

# 4. Extract 120-line kernel trace excerpt showing dev-zram MSG_RECEIVEV / MSG_REPLYV / USREVENT
lines = trace_txt.read_text(encoding="utf-8", errors="replace").splitlines()

header_end = 0
for i, line in enumerate(lines[:60]):
    if "-- KERNEL EVENTS --" in line:
        header_end = i + 1
        break
if header_end == 0:
    header_end = min(20, len(lines))
header_lines = lines[:header_end]

proc_block = []
dev_zram_pid = None
for i, line in enumerate(lines):
    if "dev-zram" in line and i >= 2 and "PROCCREATE_NAME" in "\n".join(lines[max(0, i - 4):i + 1]):
        start_p = max(header_end, i - 3)
        while start_p > header_end and not lines[start_p].startswith("t:"):
            start_p -= 1
        end_p = min(len(lines), i + 1)
        proc_block = lines[start_p:end_p]
        m = re.search(r"(?<!p)pid:(\d+)", "\n".join(proc_block))
        if m:
            dev_zram_pid = m.group(1)
        break

target_total = 120
remaining = target_total - len(header_lines) - len(proc_block)

usrevent_indices = [
    i for i, l in enumerate(lines)
    if i >= header_end and "USREVENT" in l and ("zram" in l.lower() or dev_zram_pid is None)
]
if not usrevent_indices:
    usrevent_indices = [i for i, l in enumerate(lines) if i >= header_end and "USREVENT" in l]

best_window = None
for idx in usrevent_indices:
    for offset in range(-remaining // 2, 5, 4):
        w_start = max(header_end, idx + offset)
        w_end = min(len(lines), w_start + remaining)
        w_start = max(header_end, w_end - remaining)
        if not lines[w_start].startswith("t:"):
            continue
        chunk = "\n".join(lines[w_start:w_end])
        if "USREVENT" in chunk and "MSG_RECEIVEV" in chunk and "MSG_REPLYV" in chunk:
            if dev_zram_pid is None or f"pid:{dev_zram_pid}" in chunk:
                best_window = lines[w_start:w_end]
                break
            elif best_window is None:
                best_window = lines[w_start:w_end]
    if best_window is not None and (dev_zram_pid is None or f"pid:{dev_zram_pid}" in "\n".join(best_window)):
        break

if best_window is None:
    reply_indices = [i for i, l in enumerate(lines) if i >= header_end and "MSG_REPLYV" in l]
    if not reply_indices:
        raise AssertionError("Decoded trace contains no MSG_REPLYV kernel events!")
    w_start = max(header_end, reply_indices[len(reply_indices) // 2] - remaining // 2)
    while w_start < len(lines) and not lines[w_start].startswith("t:"):
        w_start += 1
    w_end = min(len(lines), w_start + remaining)
    w_start = max(header_end, w_end - remaining)
    best_window = lines[w_start:w_end]

excerpt = header_lines + proc_block + best_window
assert len(excerpt) == target_total, f"Expected {target_total} lines, got {len(excerpt)}"
excerpt_text = "\n".join(excerpt) + "\n"

for token in ("MSG_RECEIVEV", "MSG_REPLYV", "USREVENT"):
    assert token in excerpt_text, f"Kernel trace excerpt missing required '{token}' event!"

(out_dir / "qnx8_kernel_trace_excerpt.txt").write_text(excerpt_text, encoding="utf-8")
print(
    f"[OK] Validated v2 zram_bench_report.json "
    f"(ratio={summary['compression_ratio']}x, saved={summary['ram_saved_pct']}%, "
    f"pages_zstd={summary['pages_zstd']}, bg_compactions={summary['bg_compactions']}, "
    f"snapshot_latency_us={summary['snapshot_latency_us']}us, cow_faults={summary['snapshot_cow_faults']})"
)
print(f"[OK] Saved 120-line kernel trace excerpt (dev-zram pid={dev_zram_pid}, total trace lines={len(lines)})")
PY_VERIFY

echo "=== Stopping verification daemon & cleaning temp trace files (keeping /tmp/qnx_stage staged for Codelab SSH) ==="
ssh -n "${SSH_OPTS[@]}" "${TARGET_USER}@${TARGET_HOST}" \
  "export PATH=/proc/boot:/system/bin:/bin:/usr/bin:/sbin:/usr/sbin:\$PATH; slay -f dev-zram >/dev/null 2>&1 || true; sleep 1; rm -f /dev/shmem/zram_trace.kev /tmp/zram_bench_trace.json /tmp/zram_bench_report.json"

echo "=== Live QNX 8.0 QEMU v2 verification succeeded! Artifacts saved in ${OUT_DIR} ==="
ls -lh "${OUT_DIR}"
