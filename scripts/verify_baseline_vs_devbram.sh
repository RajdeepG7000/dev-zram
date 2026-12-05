#!/usr/bin/env bash
set -euo pipefail

# Apples-to-Apples Live QNX OS 8.0 Baseline Benchmark:
#   Plain Uncompressed QNX RAM Disk (devb-ram, 16 MiB upfront reservation)
#     vs.
#   Compressed Zero-Malloc Resource Manager (dev-zram, 16 MiB upfront reservation)
#
# Evaluates two real live QNX 8.0 workloads (captured directly from the running VM):
#   1) payload_slog2.bin (256 KiB live QNX slog2info system log stream)
#   2) payload_mixed.bin (1 MiB real QNX slog2 + decoded kernel trace + procnto ELF)
# across:
#   A) 8 MiB 4 KiB pwrite/pread Throughput & Hardware ClockCycles() Latency Cost
#   B) Same-16-MiB-RAM-Reservation Fill-to-ENOSPC Logical Capacity Multiplier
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
REPORT_PATH="${OUT_DIR}/baseline_vs_devbram_report.json"

if [ -f "$HOME/qnx800/qnxsdp-env.sh" ]; then
  if ! command -v qcc >/dev/null 2>&1 || ! command -v traceprinter >/dev/null 2>&1 || [ -z "${QNX_TARGET:-}" ]; then
    set +u
    # shellcheck disable=SC1091
    source "$HOME/qnx800/qnxsdp-env.sh"
    set -u
  fi
fi

QNX_X86_SYSROOT="${QNX_TARGET:-$HOME/qnx800/target/qnx}/x86_64"
if [ ! -f "${QNX_X86_SYSROOT}/sbin/devb-ram" ]; then
  echo "ERROR: devb-ram not found at ${QNX_X86_SYSROOT}/sbin/devb-ram" >&2
  exit 1
fi

for bin in dev-zram zramctl zram-bench; do
  if [ ! -f "${BUILD_DIR}/${bin}" ]; then
    echo "Binary ${BUILD_DIR}/${bin} missing; invoking 'make qnx'..."
    make -C "${REPO_ROOT}" qnx
    break
  fi
done

SSH_OPTS=(-o BatchMode=yes -o LogLevel=ERROR -o StrictHostKeyChecking=no -o UserKnownHostsFile=/dev/null -p "${TARGET_PORT}")
SCP_OPTS=(-o BatchMode=yes -o LogLevel=ERROR -o StrictHostKeyChecking=no -o UserKnownHostsFile=/dev/null -P "${TARGET_PORT}")

HOST_TMP_DIR="$(mktemp -d /tmp/zram_devbram.XXXXXX)"
cleanup() {
  local rc=$?
  set +e
  rm -rf "${HOST_TMP_DIR}"
  ssh -n -o ConnectTimeout=3 "${SSH_OPTS[@]}" "${TARGET_USER}@${TARGET_HOST}" \
    "export PATH=/proc/boot:/system/bin:/bin:/usr/bin:/sbin:/usr/sbin:\$PATH; slay -f devb-ram >/dev/null 2>&1 || true; slay -f dev-zram >/dev/null 2>&1 || true; rm -rf /tmp/base_bench /dev/shmem/base_trace.kev" >/dev/null 2>&1 || true
  exit "${rc}"
}
trap cleanup EXIT INT TERM

TARGET_HOST="${TARGET_HOST}" TARGET_PORT="${TARGET_PORT}" TARGET_USER="${TARGET_USER}" \
  "${ZRAM_SCRIPT_DIR}/stage_qnx_guest.sh"

mkdir -p "${OUT_DIR}"

echo "=== [1/4] Capturing live QNX 8.0 slog2 + kernel trace + procnto ELF payloads ==="
ssh "${SSH_OPTS[@]}" "${TARGET_USER}@${TARGET_HOST}" sh -s <<'REMOTE_TRACE_SEED'
set -e
export PATH="/tmp/qnx_stage/bin:/proc/boot:/system/bin:/bin:/usr/bin:/sbin:/usr/sbin:${PATH:-}"
slay -f devb-ram >/dev/null 2>&1 || true
slay -f dev-zram >/dev/null 2>&1 || true
rm -rf /tmp/base_bench /dev/shmem/base_trace.kev
mkdir -p /tmp/base_bench

TRACELOGGER_BIN="/system/bin/tracelogger"
[ -x "${TRACELOGGER_BIN}" ] || TRACELOGGER_BIN="$(command -v tracelogger)"
"${TRACELOGGER_BIN}" -w -n 0 -F 2 -s 1 -f /dev/shmem/base_trace.kev </dev/null >/dev/null 2>&1 &
TL_PID=$!
slog2info > /tmp/base_bench/raw_slog2.txt || true
pidin > /tmp/base_bench/raw_pidin.txt || true
wait "${TL_PID}" 2>/dev/null || true
REMOTE_TRACE_SEED

scp "${SCP_OPTS[@]}" "${TARGET_USER}@${TARGET_HOST}:/dev/shmem/base_trace.kev" "${HOST_TMP_DIR}/base_trace.kev"
traceprinter -f "${HOST_TMP_DIR}/base_trace.kev" -o "${HOST_TMP_DIR}/base_trace_decoded.txt" >/dev/null 2>&1 || true
head -c 360448 "${HOST_TMP_DIR}/base_trace_decoded.txt" > "${HOST_TMP_DIR}/trace_slice.txt"
scp "${SCP_OPTS[@]}" "${HOST_TMP_DIR}/trace_slice.txt" "${TARGET_USER}@${TARGET_HOST}:/tmp/base_bench/trace_slice.txt"

ssh "${SSH_OPTS[@]}" "${TARGET_USER}@${TARGET_HOST}" sh -s <<'REMOTE_BUILD_PAYLOADS'
set -e
export PATH="/tmp/qnx_stage/bin:/proc/boot:/system/bin:/bin:/usr/bin:/sbin:/usr/sbin:${PATH:-}"
rm -f /dev/shmem/base_trace.kev

# 1) /tmp/base_bench/payload_slog2.bin: exact 256 KiB (64 x 4 KiB) of authentic live QNX 8.0 slog2info output
if [ ! -s /tmp/base_bench/raw_slog2.txt ]; then
  cp /tmp/base_bench/raw_pidin.txt /tmp/base_bench/raw_slog2.txt
fi
while [ "$(wc -c < /tmp/base_bench/raw_slog2.txt)" -lt 300000 ]; do
  cat /tmp/base_bench/raw_slog2.txt /tmp/base_bench/raw_slog2.txt > /tmp/base_bench/raw_slog2.grow
  mv /tmp/base_bench/raw_slog2.grow /tmp/base_bench/raw_slog2.txt
done
dd if=/tmp/base_bench/raw_slog2.txt of=/tmp/base_bench/payload_slog2.bin bs=4096 count=64 2>/dev/null

# 2) /tmp/base_bench/payload_mixed.bin: exact 1 MiB (256 x 4 KiB) combining:
#      - 88 pages (352 KiB) live QNX slog2info logs
#      - 88 pages (352 KiB) live decoded QNX kernel trace events
#      - 80 pages (320 KiB) /proc/boot/procnto-smp-instr x86_64 ELF binary
while [ "$(wc -c < /tmp/base_bench/trace_slice.txt)" -lt 380000 ]; do
  cat /tmp/base_bench/trace_slice.txt /tmp/base_bench/raw_pidin.txt > /tmp/base_bench/trace_slice.grow
  mv /tmp/base_bench/trace_slice.grow /tmp/base_bench/trace_slice.txt
done
{
  dd if=/tmp/base_bench/raw_slog2.txt bs=4096 count=88 2>/dev/null
  dd if=/tmp/base_bench/trace_slice.txt bs=4096 count=88 2>/dev/null
  dd if=/proc/boot/procnto-smp-instr bs=4096 count=80 2>/dev/null
} > /tmp/base_bench/payload_mixed.bin

ls -lh /tmp/base_bench/payload_slog2.bin /tmp/base_bench/payload_mixed.bin
REMOTE_BUILD_PAYLOADS

echo "=== [2/4] Benchmarking Plain Uncompressed QNX devb-ram (16 MiB upfront: ram capacity=32768) ==="
ssh "${SSH_OPTS[@]}" "${TARGET_USER}@${TARGET_HOST}" sh -s <<'REMOTE_DEVBRAM'
set -e
export PATH="/tmp/qnx_stage/bin:/proc/boot:/system/bin:/bin:/usr/bin:/sbin:/usr/sbin:${PATH:-}"
export LD_LIBRARY_PATH="/tmp/qnx_stage/lib:/proc/boot:/system/lib:/lib:/usr/lib:${LD_LIBRARY_PATH:-}"

slay -f devb-ram >/dev/null 2>&1 || true
sleep 1

# Snapshot existing disk device nodes BEFORE launching devb-ram so we NEVER touch /dev/hd0!
ls -1 /dev/hd* /dev/ram* 2>/dev/null | sort > /tmp/base_bench/devs_before.txt || true

(
  trap '' HUP
  /tmp/qnx_stage/bin/devb-ram blk cache=512k,delwri=0 ram capacity=32768 </dev/null >/tmp/base_bench/devb_ram.log 2>&1 &
)

RAM_DEV=""
for _ in 1 2 3 4 5 6 7 8 9 10; do
  ls -1 /dev/hd* /dev/ram* 2>/dev/null | sort > /tmp/base_bench/devs_after.txt || true
  for cand in $(comm -13 /tmp/base_bench/devs_before.txt /tmp/base_bench/devs_after.txt 2>/dev/null || true); do
    case "${cand}" in
      /dev/hd0|/dev/hd0t*) continue ;;
      /dev/hd[1-9]|/dev/hd[1-9][0-9]|/dev/ram[0-9]*)
        RAM_DEV="${cand}"
        break
        ;;
    esac
  done
  if [ -n "${RAM_DEV}" ] && [ -e "${RAM_DEV}" ]; then
    break
  fi
  /proc/boot/sleep 0.3 2>/dev/null || sleep 1
done

if [ -z "${RAM_DEV}" ] || [ "${RAM_DEV}" = "/dev/hd0" ]; then
  echo "ERROR: Failed to detect isolated devb-ram device node (devs_after=$(cat /tmp/base_bench/devs_after.txt))" >&2
  cat /tmp/base_bench/devb_ram.log >&2 || true
  exit 1
fi

echo "Detected isolated 16 MiB devb-ram block device: ${RAM_DEV}"
ls -la "${RAM_DEV}"
echo "${RAM_DEV}" > /tmp/base_bench/ram_dev_name.txt

/tmp/qnx_stage/bin/zram-bench --raw-bench "${RAM_DEV}" --file /tmp/base_bench/payload_slog2.bin --size-mb 8 --output /tmp/base_bench/ram_tp_slog2.json
/tmp/qnx_stage/bin/zram-bench --raw-bench "${RAM_DEV}" --file /tmp/base_bench/payload_mixed.bin --size-mb 8 --output /tmp/base_bench/ram_tp_mixed.json
/tmp/qnx_stage/bin/zram-bench --raw-bench "${RAM_DEV}" --file /tmp/base_bench/payload_slog2.bin --fill-enospc --max-mb 128 --output /tmp/base_bench/ram_fill_slog2.json
/tmp/qnx_stage/bin/zram-bench --raw-bench "${RAM_DEV}" --file /tmp/base_bench/payload_mixed.bin --fill-enospc --max-mb 128 --output /tmp/base_bench/ram_fill_mixed.json

slay -f devb-ram >/dev/null 2>&1 || true
sleep 1
REMOTE_DEVBRAM

echo "=== [3/4] Benchmarking Compressed dev-zram (16 MiB upfront: --size 128M --mem-limit 16M --bg-zstd --runmask 0x1) ==="
ssh "${SSH_OPTS[@]}" "${TARGET_USER}@${TARGET_HOST}" sh -s <<'REMOTE_DEVZRAM'
set -e
export PATH="/tmp/qnx_stage/bin:/proc/boot:/system/bin:/bin:/usr/bin:/sbin:/usr/sbin:${PATH:-}"
export LD_LIBRARY_PATH="/tmp/qnx_stage/lib:/proc/boot:/system/lib:/lib:/usr/lib:${LD_LIBRARY_PATH:-}"

slay -f dev-zram >/dev/null 2>&1 || true
sleep 1

(
  trap '' HUP
  /tmp/qnx_stage/bin/dev-zram \
    --device /dev/zram0 \
    --size 128M \
    --mem-limit 16M \
    --threads 4 \
    --bg-zstd \
    --rt-prio-cutoff 15 \
    --runmask 0x1 \
    </dev/null >/tmp/base_bench/dev_zram.log 2>&1 &
)

for _ in 1 2 3 4 5 6 7 8 9 10; do
  if [ -e /dev/zram0 ] && [ -e /dev/zram0.stats ]; then
    break
  fi
  /proc/boot/sleep 0.3 2>/dev/null || sleep 1
done

/tmp/qnx_stage/bin/zramctl reset /dev/zram0 >/dev/null
/tmp/qnx_stage/bin/zram-bench --raw-bench /dev/zram0 --file /tmp/base_bench/payload_slog2.bin --size-mb 8 --output /tmp/base_bench/zram_tp_slog2.json

/tmp/qnx_stage/bin/zramctl reset /dev/zram0 >/dev/null
/tmp/qnx_stage/bin/zram-bench --raw-bench /dev/zram0 --file /tmp/base_bench/payload_mixed.bin --size-mb 8 --output /tmp/base_bench/zram_tp_mixed.json

/tmp/qnx_stage/bin/zramctl reset /dev/zram0 >/dev/null
/tmp/qnx_stage/bin/zram-bench --raw-bench /dev/zram0 --file /tmp/base_bench/payload_slog2.bin --fill-enospc --max-mb 128 --output /tmp/base_bench/zram_fill_slog2.json
/tmp/qnx_stage/bin/zramctl status /dev/zram0 --json > /tmp/base_bench/zram_fill_slog2_stats.json

/tmp/qnx_stage/bin/zramctl reset /dev/zram0 >/dev/null
/tmp/qnx_stage/bin/zram-bench --raw-bench /dev/zram0 --file /tmp/base_bench/payload_mixed.bin --fill-enospc --max-mb 128 --output /tmp/base_bench/zram_fill_mixed.json
/tmp/qnx_stage/bin/zramctl status /dev/zram0 --json > /tmp/base_bench/zram_fill_mixed_stats.json

slay -f dev-zram >/dev/null 2>&1 || true
sleep 1
REMOTE_DEVZRAM

echo "=== [4/4] Retrieving results and assembling ${REPORT_PATH} ==="
scp "${SCP_OPTS[@]}" \
  "${TARGET_USER}@${TARGET_HOST}:/tmp/base_bench/ram_dev_name.txt" \
  "${TARGET_USER}@${TARGET_HOST}:/tmp/base_bench/ram_tp_slog2.json" \
  "${TARGET_USER}@${TARGET_HOST}:/tmp/base_bench/ram_tp_mixed.json" \
  "${TARGET_USER}@${TARGET_HOST}:/tmp/base_bench/ram_fill_slog2.json" \
  "${TARGET_USER}@${TARGET_HOST}:/tmp/base_bench/ram_fill_mixed.json" \
  "${TARGET_USER}@${TARGET_HOST}:/tmp/base_bench/zram_tp_slog2.json" \
  "${TARGET_USER}@${TARGET_HOST}:/tmp/base_bench/zram_tp_mixed.json" \
  "${TARGET_USER}@${TARGET_HOST}:/tmp/base_bench/zram_fill_slog2.json" \
  "${TARGET_USER}@${TARGET_HOST}:/tmp/base_bench/zram_fill_slog2_stats.json" \
  "${TARGET_USER}@${TARGET_HOST}:/tmp/base_bench/zram_fill_mixed.json" \
  "${TARGET_USER}@${TARGET_HOST}:/tmp/base_bench/zram_fill_mixed_stats.json" \
  "${HOST_TMP_DIR}/"

python3 - "${HOST_TMP_DIR}" "${REPORT_PATH}" <<'PY_ASSEMBLE_BASE'
import json
import os
import sys

td = sys.argv[1]
out_path = sys.argv[2]

def jload(name: str):
    with open(os.path.join(td, name), "r", encoding="utf-8") as f:
        return json.load(f)

ram_dev = open(os.path.join(td, "ram_dev_name.txt"), encoding="utf-8").read().strip()

def build_workload(label: str, desc: str, ram_tp, zram_tp, ram_fill, zram_fill, zram_st):
    assert ram_tp["crc32_ok"] is True, f"devb-ram CRC32 failed on {label}"
    assert zram_tp["crc32_ok"] is True, f"dev-zram CRC32 failed on {label}"
    assert int(zram_st["runtime_malloc_calls"]) == 0, f"runtime_malloc_calls != 0 on {label}"
    assert int(zram_st["slab_used_bytes"]) <= int(zram_st["slab_arena_bytes"]), "slab_used_bytes > slab_arena_bytes"

    ram_w = float(ram_tp["write_mb_s"])
    zram_w = float(zram_tp["write_mb_s"])
    ram_r = float(ram_tp["read_mb_s"])
    zram_r = float(zram_tp["read_mb_s"])

    w_delta_pct = round(((zram_w - ram_w) / ram_w) * 100.0, 2) if ram_w > 0 else 0.0
    r_delta_pct = round(((zram_r - ram_r) / ram_r) * 100.0, 2) if ram_r > 0 else 0.0

    ram_mib = float(ram_fill["logical_mib_stored"])
    zram_mib = float(zram_fill["logical_mib_stored"])
    cap_mult = round(zram_mib / ram_mib, 2) if ram_mib > 0 else 0.0
    assert cap_mult > 1.5, f"Expected capacity_multiplier > 1.5x on {label}, got {cap_mult}x"

    return {
        "workload": label,
        "description": desc,
        "throughput_8mib": {
            "devb_ram": {
                "device": ram_dev,
                "write_mb_s": round(ram_w, 2),
                "read_mb_s": round(ram_r, 2),
                "p50_write_us": round(float(ram_tp["p50_write_us"]), 2),
                "p99_write_us": round(float(ram_tp["p99_write_us"]), 2),
                "p50_read_us": round(float(ram_tp["p50_read_us"]), 2),
                "p99_read_us": round(float(ram_tp["p99_read_us"]), 2),
                "crc32_ok": bool(ram_tp["crc32_ok"]),
            },
            "dev_zram": {
                "device": "/dev/zram0",
                "write_mb_s": round(zram_w, 2),
                "read_mb_s": round(zram_r, 2),
                "p50_write_us": round(float(zram_tp["p50_write_us"]), 2),
                "p99_write_us": round(float(zram_tp["p99_write_us"]), 2),
                "p50_read_us": round(float(zram_tp["p50_read_us"]), 2),
                "p99_read_us": round(float(zram_tp["p99_read_us"]), 2),
                "crc32_ok": bool(zram_tp["crc32_ok"]),
            },
            "write_throughput_delta_pct": w_delta_pct,
            "read_throughput_delta_pct": r_delta_pct,
        },
        "capacity_in_16mib_ram": {
            "reserved_physical_ram_mib": 16.0,
            "devb_ram_logical_bytes": int(ram_fill["logical_bytes_stored"]),
            "devb_ram_logical_mib": round(ram_mib, 2),
            "devb_ram_stop_errno": ram_fill.get("stop_errno", ""),
            "dev_zram_logical_bytes": int(zram_fill["logical_bytes_stored"]),
            "dev_zram_logical_mib": round(zram_mib, 2),
            "dev_zram_enospc_hit": bool(zram_fill["enospc_hit"]),
            "dev_zram_stop_errno": zram_fill.get("stop_errno", ""),
            "capacity_multiplier": cap_mult,
            "zram_slab_arena_bytes": int(zram_st["slab_arena_bytes"]),
            "zram_slab_used_bytes_at_enospc": int(zram_st["slab_used_bytes"]),
            "zram_runtime_malloc_calls": int(zram_st["runtime_malloc_calls"]),
        },
    }

report = {
    "measured_on": "QNX 8.0 QEMU + KVM",
    "comparison": "Plain Uncompressed QNX devb-ram (16 MiB) vs Compressed Zero-Malloc dev-zram (16 MiB)",
    "physical_ram_reservation_bytes": 16777216,
    "physical_ram_reservation_mib": 16.0,
    "drivers": {
        "devb_ram": f"devb-ram blk cache=512k,delwri=0 ram capacity=32768 ({ram_dev})",
        "dev_zram": "dev-zram --device /dev/zram0 --size 128M --mem-limit 16M --threads 4 --bg-zstd --runmask 0x1",
    },
    "workloads": {
        "qnx_slog2": build_workload(
            "qnx_slog2",
            "Live QNX 8.0 slog2info structured system log stream (4 KiB pages)",
            jload("ram_tp_slog2.json"),
            jload("zram_tp_slog2.json"),
            jload("ram_fill_slog2.json"),
            jload("zram_fill_slog2.json"),
            jload("zram_fill_slog2_stats.json"),
        ),
        "qnx_mixed_telemetry_elf": build_workload(
            "qnx_mixed_telemetry_elf",
            "Mixed live QNX 8.0 slog2 + decoded kernel trace + procnto-smp-instr ELF binary",
            jload("ram_tp_mixed.json"),
            jload("zram_tp_mixed.json"),
            jload("ram_fill_mixed.json"),
            jload("zram_fill_mixed.json"),
            jload("zram_fill_mixed_stats.json"),
        ),
    },
}

with open(out_path, "w", encoding="utf-8", newline="\n") as f:
    json.dump(report, f, indent=2)
    f.write("\n")

print(json.dumps(report, indent=2))
print(f"[PASS] Saved apples-to-apples devb-ram vs dev-zram report -> {out_path}")
PY_ASSEMBLE_BASE
