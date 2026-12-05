#!/usr/bin/env bash
set -euo pipefail

# Verify QNX OS 8.0 Real-Time Freedom-From-Interference (A/B Isolation Benchmark):
#   - Condition A (baseline_idle): Priority-25 500 Hz RT loop (qnx-arm-rt-ctrl)
#     wired with mlockall(MCL_CURRENT|MCL_FUTURE) on dedicated Core 1 (--rt-core 1)
#     while dev-zram sits idle on housekeeping Core 0 (--runmask 0x1).
#   - Condition B (heavy_zram_contention): Identical Priority-25 500 Hz RT loop
#     wired on Core 1 while Core 0 is saturated by concurrent lower-priority
#     /dev/zram0 mixed-entropy writers, /dev/zram0 + /dev/zram0.snap readers,
#     --bg-zstd cold-page compaction, and ~150 ms CoW snapshot + DCMD_ZRAM_COMPACT
#     bursts.
#   - Emits examples/real_qnx8_qemu/rt_isolation_ab_report.json and enforces hard
#     assertions on zero deadline misses, zero runtime malloc calls, and active
#     Core 0 contention.
#
# CRITICAL: Never name SSH variables QNX_HOST or script path variables SCRIPT_DIR
# because qnxsdp-env.sh overwrites both.

TARGET_HOST="${TARGET_HOST:-127.0.0.1}"
TARGET_PORT="${TARGET_PORT:-2222}"
TARGET_USER="${TARGET_USER:-root}"

ISOLATION_CYCLES="${ISOLATION_CYCLES:-2000}"
RT_CORE="${RT_CORE:-1}"
ZRAM_RUNMASK="${ZRAM_RUNMASK:-0x1}"
ZRAM_SIZE="${ZRAM_SIZE:-64M}"
ZRAM_MEM_LIMIT="${ZRAM_MEM_LIMIT:-16M}"

ZRAM_SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "${ZRAM_SCRIPT_DIR}/.." && pwd)"
BUILD_DIR="${REPO_ROOT}/build/x86_64"
OUT_DIR="${REPO_ROOT}/examples/real_qnx8_qemu"
REPORT_PATH="${OUT_DIR}/rt_isolation_ab_report.json"

if [ -f "$HOME/qnx800/qnxsdp-env.sh" ]; then
  if ! command -v qcc >/dev/null 2>&1 || [ -z "${QNX_TARGET:-}" ]; then
    set +u
    # shellcheck disable=SC1091
    source "$HOME/qnx800/qnxsdp-env.sh"
    set -u
  fi
fi

QNX_X86_SYSROOT="${QNX_TARGET:-$HOME/qnx800/target/qnx}/x86_64"

for bin in dev-zram zramctl zram-bench qnx-arm-rt-ctrl; do
  if [ ! -f "${BUILD_DIR}/${bin}" ]; then
    echo "Binary ${BUILD_DIR}/${bin} missing; invoking 'make qnx'..."
    make -C "${REPO_ROOT}" qnx
    break
  fi
done

for bin in dev-zram zramctl zram-bench qnx-arm-rt-ctrl; do
  if [ ! -f "${BUILD_DIR}/${bin}" ]; then
    echo "ERROR: Expected QNX x86_64 binary not found at ${BUILD_DIR}/${bin}" >&2
    exit 1
  fi
done

SSH_OPTS=(-o BatchMode=yes -o LogLevel=ERROR -o StrictHostKeyChecking=no -o UserKnownHostsFile=/dev/null -p "${TARGET_PORT}")
SCP_OPTS=(-o BatchMode=yes -o LogLevel=ERROR -o StrictHostKeyChecking=no -o UserKnownHostsFile=/dev/null -P "${TARGET_PORT}")

HOST_TMP_DIR="$(mktemp -d /tmp/zram_rt_iso.XXXXXX)"
cleanup() {
  local rc=$?
  set +e
  rm -rf "${HOST_TMP_DIR}"
  ssh -n -o ConnectTimeout=3 "${SSH_OPTS[@]}" "${TARGET_USER}@${TARGET_HOST}" \
    "export PATH=/proc/boot:/system/bin:/bin:/usr/bin:/sbin:/usr/sbin:\$PATH; touch /tmp/rt_stress_stop 2>/dev/null || true; slay -f qnx-arm-rt-ctrl >/dev/null 2>&1 || true; slay -f zram-bench >/dev/null 2>&1 || true; slay -f zramctl >/dev/null 2>&1 || true; slay -f dev-zram >/dev/null 2>&1 || true; sleep 1; rm -f /tmp/dev-zram /tmp/qnx-arm-rt-ctrl; rm -rf /tmp/rt_stress_payloads /tmp/rt_stress_stop" >/dev/null 2>&1 || true
  exit "${rc}"
}
trap cleanup EXIT INT TERM

if [ "${TARGET_HOST}" = "127.0.0.1" ] && [ -x "${ZRAM_SCRIPT_DIR}/start_qemu.sh" ]; then
  TARGET_HOST="${TARGET_HOST}" TARGET_PORT="${TARGET_PORT}" "${ZRAM_SCRIPT_DIR}/start_qemu.sh"
elif ! ssh -n -o ConnectTimeout=2 "${SSH_OPTS[@]}" "${TARGET_USER}@${TARGET_HOST}" "uname -a" >/dev/null 2>&1; then
  echo "ERROR: Cannot reach QNX 8.0 target at ${TARGET_USER}@${TARGET_HOST}:${TARGET_PORT}" >&2
  exit 1
fi

mkdir -p "${OUT_DIR}"

echo "=== Staging QNX 8.0 x86_64 RT isolation binaries and compression libraries ==="
ssh -n "${SSH_OPTS[@]}" "${TARGET_USER}@${TARGET_HOST}" \
  "export PATH=/proc/boot:/system/bin:/bin:/usr/bin:/sbin:/usr/sbin:\$PATH; umount -f /mnt/zram >/dev/null 2>&1 || true; slay -f devb-loopback >/dev/null 2>&1 || true; slay -f qnx-arm-rt-ctrl >/dev/null 2>&1 || true; slay -f zram-bench >/dev/null 2>&1 || true; slay -f dev-zram >/dev/null 2>&1 || true; sleep 1; chmod -R u+w /tmp/qnx_stage 2>/dev/null || true; rm -rf /tmp/qnx_stage /tmp/rt_stress_payloads; mkdir -p /tmp/qnx_stage/lib; rm -f /tmp/dev-zram /tmp/zramctl /tmp/zram-bench /tmp/qnx-arm-rt-ctrl /tmp/dev-zram-rt.log /tmp/rt_cond_a.json /tmp/rt_cond_b.json /tmp/rt_zram_status_a.json /tmp/rt_zram_status_b.json /tmp/rt_zram0_stats_b.txt /tmp/rt_snaps_triggered.txt /tmp/rt_stress_stop"

STAGE_LIBS=()
for cand in \
  "${QNX_X86_SYSROOT}/usr/lib/libzstd.so.1" \
  "${QNX_X86_SYSROOT}/usr/lib/liblz4.so.1"; do
  if [ -f "${cand}" ]; then
    STAGE_LIBS+=("${cand}")
  fi
done
if [ "${#STAGE_LIBS[@]}" -gt 0 ]; then
  scp "${SCP_OPTS[@]}" "${STAGE_LIBS[@]}" "${TARGET_USER}@${TARGET_HOST}:/tmp/qnx_stage/lib/"
fi

scp "${SCP_OPTS[@]}" \
  "${BUILD_DIR}/dev-zram" \
  "${BUILD_DIR}/zramctl" \
  "${BUILD_DIR}/zram-bench" \
  "${BUILD_DIR}/qnx-arm-rt-ctrl" \
  "${TARGET_USER}@${TARGET_HOST}:/tmp/"

ssh -n "${SSH_OPTS[@]}" "${TARGET_USER}@${TARGET_HOST}" \
  "chmod +x /tmp/dev-zram /tmp/zramctl /tmp/zram-bench /tmp/qnx-arm-rt-ctrl; [ -f /tmp/qnx_stage/lib/libzstd.so.1 ] && ln -sf libzstd.so.1 /tmp/qnx_stage/lib/libzstd.so || true; [ -f /tmp/qnx_stage/lib/liblz4.so.1 ] && ln -sf liblz4.so.1 /tmp/qnx_stage/lib/liblz4.so || true"

echo "=== Starting dev-zram on Core 0 (--runmask ${ZRAM_RUNMASK} --bg-zstd --mem-limit ${ZRAM_MEM_LIMIT} --size ${ZRAM_SIZE}) ==="
ssh "${SSH_OPTS[@]}" "${TARGET_USER}@${TARGET_HOST}" sh -s -- "${ZRAM_SIZE}" "${ZRAM_MEM_LIMIT}" "${ZRAM_RUNMASK}" <<'REMOTE_START_ZRAM'
set -e
ZRAM_SIZE="$1"
ZRAM_MEM_LIMIT="$2"
ZRAM_RUNMASK="$3"
export PATH="/proc/boot:/system/bin:/bin:/usr/bin:/sbin:/usr/sbin:${PATH:-}"
export LD_LIBRARY_PATH="/tmp/qnx_stage/lib:/proc/boot:/system/lib:/lib:/usr/lib:${LD_LIBRARY_PATH:-}"

(
  trap '' HUP
  /tmp/dev-zram \
    --device /dev/zram0 \
    --size "${ZRAM_SIZE}" \
    --mem-limit "${ZRAM_MEM_LIMIT}" \
    --threads 4 \
    --bg-zstd \
    --rt-prio-cutoff 15 \
    --runmask "${ZRAM_RUNMASK}" \
    </dev/null >/tmp/dev-zram-rt.log 2>&1 &
)

for _ in 1 2 3 4 5 6 7 8 9 10; do
  if [ -e /dev/zram0 ] && [ -e /dev/zram0.snap ] && [ -e /dev/zram0.stats ]; then
    exit 0
  fi
  /proc/boot/sleep 0.3 2>/dev/null || sleep 1
done

echo "ERROR: /dev/zram0 nodes failed to appear" >&2
cat /tmp/dev-zram-rt.log >&2 || true
exit 1
REMOTE_START_ZRAM

echo "=== Condition A (baseline_idle): ${ISOLATION_CYCLES} cycles @ 500 Hz on Core ${RT_CORE} (dev-zram idle) ==="
ssh "${SSH_OPTS[@]}" "${TARGET_USER}@${TARGET_HOST}" sh -s -- "${ISOLATION_CYCLES}" "${RT_CORE}" <<'REMOTE_COND_A'
set -e
ISOLATION_CYCLES="$1"
RT_CORE="$2"
export PATH="/proc/boot:/system/bin:/bin:/usr/bin:/sbin:/usr/sbin:${PATH:-}"
export LD_LIBRARY_PATH="/tmp/qnx_stage/lib:/proc/boot:/system/lib:/lib:/usr/lib:${LD_LIBRARY_PATH:-}"

/tmp/qnx-arm-rt-ctrl \
  --isolation-bench "${ISOLATION_CYCLES}" \
  --rt-core "${RT_CORE}" \
  --label baseline_idle \
  --output /tmp/rt_cond_a.json

/tmp/zramctl status /dev/zram0 --json > /tmp/rt_zram_status_a.json
REMOTE_COND_A

echo "=== Condition B (heavy_zram_contention): ${ISOLATION_CYCLES} cycles @ 500 Hz on Core ${RT_CORE} under heavy Core 0 dev-zram load ==="
ssh "${SSH_OPTS[@]}" "${TARGET_USER}@${TARGET_HOST}" sh -s -- "${ISOLATION_CYCLES}" "${RT_CORE}" <<'REMOTE_COND_B'
set -e
ISOLATION_CYCLES="$1"
RT_CORE="$2"
export PATH="/proc/boot:/system/bin:/bin:/usr/bin:/sbin:/usr/sbin:${PATH:-}"
export LD_LIBRARY_PATH="/tmp/qnx_stage/lib:/proc/boot:/system/lib:/lib:/usr/lib:${LD_LIBRARY_PATH:-}"

mkdir -p /tmp/rt_stress_payloads

# Build 12 MiB mixed-entropy payloads in RAM (/tmp) before starting the contention window
# so each dd pass streams 3,072 x 4 KiB pages continuously without fork/exec storms:
#   - payload_mix_a.bin (12 MiB = 3,072 pages): real QNX ELF binaries + structured slog2/pidin text
#   - payload_mix_b.bin (12 MiB = 3,072 pages): offset-shifted ELF + text mix to drive real CoW faults
{
  slog2info 2>/dev/null || true
  pidin 2>/dev/null || true
  cat /proc/boot/*.sh 2>/dev/null || true
} > /tmp/rt_stress_payloads/seed_txt.txt
for _ in 1 2 3 4 5 6 7 8 9 10 11 12; do
  cat /tmp/rt_stress_payloads/seed_txt.txt
done > /tmp/rt_stress_payloads/unit_txt.bin

cat /proc/boot/procnto-smp-instr /proc/boot/libc.so.6 /tmp/qnx_stage/lib/libzstd.so.1 /tmp/rt_stress_payloads/unit_txt.bin > /tmp/rt_stress_payloads/unit_mix.bin
cat /tmp/rt_stress_payloads/unit_mix.bin /tmp/rt_stress_payloads/unit_mix.bin /tmp/rt_stress_payloads/unit_mix.bin > /tmp/rt_stress_payloads/raw_12m.bin
dd if=/tmp/rt_stress_payloads/raw_12m.bin of=/tmp/rt_stress_payloads/payload_mix_a.bin bs=4096 count=3072 2>/dev/null
{
  dd if=/tmp/rt_stress_payloads/raw_12m.bin bs=4096 skip=97 count=2048 2>/dev/null || true
  dd if=/tmp/rt_stress_payloads/raw_12m.bin bs=4096 skip=0 count=1024 2>/dev/null || true
} > /tmp/rt_stress_payloads/payload_mix_b.bin
rm -f /tmp/rt_stress_payloads/seed_txt.txt /tmp/rt_stress_payloads/unit_txt.bin /tmp/rt_stress_payloads/unit_mix.bin /tmp/rt_stress_payloads/raw_12m.bin

# Reset dev-zram once BEFORE Condition B starts so all stats reflect Condition B contention
/tmp/zramctl reset /dev/zram0 >/dev/null
rm -f /tmp/rt_stress_stop
echo "0" > /tmp/rt_snaps_triggered.txt

# Pre-seed 2,048 pages on Core 0 so initial snapshots + Zstd compaction have live pages
on -C 0 -p 9r dd if=/tmp/rt_stress_payloads/payload_mix_a.bin of=/dev/zram0 bs=4096 seek=0 count=2048 conv=notrunc >/dev/null 2>&1

# Worker 1 (Core 0, Priority 9): Interleaved count=512 mixed-entropy writes + /dev/zram0 & /dev/zram0.snap reads
on -C 0 -p 9r sh -c '
  off=0
  while [ ! -f /tmp/rt_stress_stop ]; do
    dd if=/tmp/rt_stress_payloads/payload_mix_b.bin of=/dev/zram0 bs=4096 skip="${off}" seek="${off}" count=512 conv=notrunc >/dev/null 2>&1 || true
    [ -f /tmp/rt_stress_stop ] && break
    dd if=/dev/zram0 of=/dev/null bs=16384 skip=$((off / 4)) count=128 >/dev/null 2>&1 || true
    dd if=/dev/zram0.snap of=/dev/null bs=16384 count=64 >/dev/null 2>&1 || true
    [ -f /tmp/rt_stress_stop ] && break
    dd if=/tmp/rt_stress_payloads/payload_mix_a.bin of=/dev/zram0 bs=4096 skip="${off}" seek="${off}" count=512 conv=notrunc >/dev/null 2>&1 || true
    off=$(( (off + 512) % 2560 ))
  done
' </dev/null >/dev/null 2>&1 &
W1_PID=$!

# Worker 2 (Core 0, Priority 9): ~150 ms CoW snapshot + periodic DCMD_ZRAM_COMPACT loop (alongside active --bg-zstd)
on -C 0 -p 9r sh -c '
  snaps=0
  while [ ! -f /tmp/rt_stress_stop ]; do
    if /tmp/zramctl snapshot /dev/zram0 >/dev/null 2>&1; then
      snaps=$((snaps + 1))
      echo "${snaps}" > /tmp/rt_snaps_triggered.txt
    fi
    [ -f /tmp/rt_stress_stop ] && break
    if [ $((snaps % 4)) -eq 1 ]; then
      /tmp/zramctl compact /dev/zram0 >/dev/null 2>&1 || true
    fi
    /proc/boot/sleep 0.15 2>/dev/null || sleep 1
  done
' </dev/null >/dev/null 2>&1 &
W2_PID=$!

# Allow Core 0 contention workers 200 ms to reach steady-state saturation
/proc/boot/sleep 0.20 2>/dev/null || sleep 1

# Run the exact Priority-25 500 Hz mlockall-wired RT loop on Core 1 during peak Core 0 contention
/tmp/qnx-arm-rt-ctrl \
  --isolation-bench "${ISOLATION_CYCLES}" \
  --rt-core "${RT_CORE}" \
  --label heavy_zram_contention \
  --output /tmp/rt_cond_b.json

touch /tmp/rt_stress_stop
wait "${W1_PID}" "${W2_PID}" 2>/dev/null || true

# Capture dev-zram telemetry immediately after Condition B completes
/tmp/zramctl status /dev/zram0 --json > /tmp/rt_zram_status_b.json
cat /dev/zram0.stats > /tmp/rt_zram0_stats_b.txt
rm -rf /tmp/rt_stress_payloads /tmp/rt_stress_stop
REMOTE_COND_B

echo "=== Retrieving Condition A & Condition B telemetry from QNX 8.0 target ==="
scp "${SCP_OPTS[@]}" \
  "${TARGET_USER}@${TARGET_HOST}:/tmp/rt_cond_a.json" \
  "${TARGET_USER}@${TARGET_HOST}:/tmp/rt_cond_b.json" \
  "${TARGET_USER}@${TARGET_HOST}:/tmp/rt_zram_status_b.json" \
  "${TARGET_USER}@${TARGET_HOST}:/tmp/rt_zram0_stats_b.txt" \
  "${TARGET_USER}@${TARGET_HOST}:/tmp/rt_snaps_triggered.txt" \
  "${HOST_TMP_DIR}/"

echo "=== Assembling ${REPORT_PATH} and validating RT isolation & zero-malloc invariants ==="
python3 - "${HOST_TMP_DIR}" "${REPORT_PATH}" "${ZRAM_RUNMASK}" <<'PY_ASSEMBLE'
import json
import os
import re
import sys

tmp_dir = sys.argv[1]
report_path = sys.argv[2]
zram_runmask = sys.argv[3]

with open(os.path.join(tmp_dir, "rt_cond_a.json"), "r", encoding="utf-8") as f:
    cond_a_raw = json.load(f)

with open(os.path.join(tmp_dir, "rt_cond_b.json"), "r", encoding="utf-8") as f:
    cond_b_raw = json.load(f)

with open(os.path.join(tmp_dir, "rt_zram_status_b.json"), "r", encoding="utf-8") as f:
    zram_status_b = json.load(f)

with open(os.path.join(tmp_dir, "rt_zram0_stats_b.txt"), "r", encoding="utf-8") as f:
    stats_text_b = f.read()

with open(os.path.join(tmp_dir, "rt_snaps_triggered.txt"), "r", encoding="utf-8") as f:
    snaps_triggered = int(f.read().strip() or "0")


def extract_stat_u64(key: str) -> int:
    if key in zram_status_b and zram_status_b[key] is not None:
        return int(zram_status_b[key])
    # Fallback parser for /dev/zram0.stats (JSON or key: value text)
    try:
        parsed = json.loads(stats_text_b)
        if key in parsed and parsed[key] is not None:
            return int(parsed[key])
    except Exception:
        pass
    m = re.search(rf'"{re.escape(key)}"\s*:\s*(\d+)', stats_text_b)
    if not m:
        m = re.search(rf'\b{re.escape(key)}\s*[:=]\s*(\d+)', stats_text_b)
    if m:
        return int(m.group(1))
    raise KeyError(f"Required dev-zram stat '{key}' missing from zramctl --json and /dev/zram0.stats")


contention_stats = {
    "write_ops": extract_stat_u64("write_ops"),
    "read_ops": extract_stat_u64("read_ops"),
    "bg_compactions": extract_stat_u64("bg_compactions"),
    "snapshots_triggered": snaps_triggered,
    "snapshot_latency_us": extract_stat_u64("snapshot_latency_us"),
    "snapshot_cow_faults": extract_stat_u64("snapshot_cow_faults"),
    "slab_arena_bytes": extract_stat_u64("slab_arena_bytes"),
    "slab_used_bytes": extract_stat_u64("slab_used_bytes"),
    "runtime_malloc_calls": extract_stat_u64("runtime_malloc_calls"),
}

condition_a = {
    "label": cond_a_raw.get("label", "baseline_idle"),
    "p50_jitter_us": round(float(cond_a_raw["p50_jitter_us"]), 3),
    "p99_jitter_us": round(float(cond_a_raw["p99_jitter_us"]), 3),
    "max_jitter_us": round(float(cond_a_raw["max_jitter_us"]), 3),
    "mean_jitter_us": round(float(cond_a_raw["mean_jitter_us"]), 3),
    "deadline_misses": int(cond_a_raw["deadline_misses"]),
    "cycles": int(cond_a_raw["cycles"]),
    "rt_core": int(cond_a_raw["rt_core"]),
    "mlockall_active": bool(cond_a_raw["mlockall_active"]),
}

condition_b = {
    "label": cond_b_raw.get("label", "heavy_zram_contention"),
    "p50_jitter_us": round(float(cond_b_raw["p50_jitter_us"]), 3),
    "p99_jitter_us": round(float(cond_b_raw["p99_jitter_us"]), 3),
    "max_jitter_us": round(float(cond_b_raw["max_jitter_us"]), 3),
    "mean_jitter_us": round(float(cond_b_raw["mean_jitter_us"]), 3),
    "deadline_misses": int(cond_b_raw["deadline_misses"]),
    "cycles": int(cond_b_raw["cycles"]),
    "rt_core": int(cond_b_raw["rt_core"]),
    "mlockall_active": bool(cond_b_raw["mlockall_active"]),
    "contention_stats": contention_stats,
}

delta = {
    "p50_delta_us": round(condition_b["p50_jitter_us"] - condition_a["p50_jitter_us"], 3),
    "p99_delta_us": round(condition_b["p99_jitter_us"] - condition_a["p99_jitter_us"], 3),
    "max_delta_us": round(condition_b["max_jitter_us"] - condition_a["max_jitter_us"], 3),
    "mean_delta_us": round(condition_b["mean_jitter_us"] - condition_a["mean_jitter_us"], 3),
    "zero_deadline_misses_both": (
        condition_a["deadline_misses"] == 0 and condition_b["deadline_misses"] == 0
    ),
}

report = {
    "measured_on": cond_b_raw.get("measured_on", "QNX 8.0 QEMU + KVM"),
    "host_target_topology": {
        "num_cpu": int(cond_b_raw.get("num_cpu", 2)),
        "rt_core": int(condition_b["rt_core"]),
        "zram_runmask": zram_runmask,
        "mlockall_active": bool(condition_a["mlockall_active"] and condition_b["mlockall_active"]),
        "period_us": int(cond_b_raw.get("period_us", 2000)),
        "cycles": int(condition_b["cycles"]),
        "rt_prio": int(cond_b_raw.get("rt_prio", 25)),
    },
    "condition_a": condition_a,
    "condition_b": condition_b,
    "delta": delta,
}

with open(report_path, "w", encoding="utf-8", newline="\n") as f:
    json.dump(report, f, indent=2)
    f.write("\n")

print(json.dumps(report, indent=2))

errors = []
if condition_a["deadline_misses"] != 0:
    errors.append(f"condition_a.deadline_misses={condition_a['deadline_misses']} (expected 0)")
if condition_b["deadline_misses"] != 0:
    errors.append(f"condition_b.deadline_misses={condition_b['deadline_misses']} (expected 0)")
if not condition_a["mlockall_active"] or not condition_b["mlockall_active"]:
    errors.append("mlockall_active was false in Condition A or Condition B")
if contention_stats["write_ops"] <= 0:
    errors.append(f"condition_b.contention_stats.write_ops={contention_stats['write_ops']} (expected > 0)")
if contention_stats["read_ops"] <= 0:
    errors.append(f"condition_b.contention_stats.read_ops={contention_stats['read_ops']} (expected > 0)")
if contention_stats["snapshots_triggered"] <= 0:
    errors.append(f"condition_b.contention_stats.snapshots_triggered={contention_stats['snapshots_triggered']} (expected > 0)")
if contention_stats["runtime_malloc_calls"] != 0:
    errors.append(f"condition_b.contention_stats.runtime_malloc_calls={contention_stats['runtime_malloc_calls']} (expected 0)")
if contention_stats["slab_arena_bytes"] <= 0:
    errors.append(f"condition_b.contention_stats.slab_arena_bytes={contention_stats['slab_arena_bytes']} (expected > 0)")
if contention_stats["slab_used_bytes"] > contention_stats["slab_arena_bytes"]:
    errors.append(
        f"slab_used_bytes ({contention_stats['slab_used_bytes']}) > slab_arena_bytes ({contention_stats['slab_arena_bytes']})"
    )

if errors:
    for err in errors:
        print(f"ASSERTION FAILED: {err}", file=sys.stderr)
    sys.exit(1)

print(
    f"PASS: RT isolation verified on QNX 8.0 QEMU + KVM — "
    f"A(p50={condition_a['p50_jitter_us']}us, p99={condition_a['p99_jitter_us']}us, max={condition_a['max_jitter_us']}us, misses=0) vs "
    f"B(p50={condition_b['p50_jitter_us']}us, p99={condition_b['p99_jitter_us']}us, max={condition_b['max_jitter_us']}us, misses=0; "
    f"writes={contention_stats['write_ops']}, snaps={contention_stats['snapshots_triggered']}, "
    f"zstd_compactions={contention_stats['bg_compactions']}, cow_faults={contention_stats['snapshot_cow_faults']}, "
    f"runtime_malloc_calls={contention_stats['runtime_malloc_calls']})."
)
PY_ASSEMBLE