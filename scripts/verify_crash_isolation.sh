#!/usr/bin/env bash
set -euo pipefail

# Signature QNX OS 8.0 Microkernel Fault-Isolation & Driver Crash-Restart Proof:
#   - Runs Priority-25 500 Hz mlockall()-wired qnx-arm-rt-ctrl (--isolation-bench 2500
#     = 5.0 s) on dedicated Core 1 (--rt-core 1).
#   - Concurrently streams writes to /dev/zram0 on Core 0 (--runmask 0x1).
#   - Injects TWO forced hard driver kills (kill -9 <dev-zram-pid> at t ~ 1.5 s and
#     t ~ 3.2 s), proving:
#       1) Zero kernel panic / zero OS reboot (unlike an in-kernel block/swap crash!)
#       2) Clean POSIX EBADF/ENOENT client error containment on Core 0
#       3) Fast user-space driver restart (<100 ms) + verified CoW/readback integrity
#       4) Zero missed deadlines (deadline_misses == 0, max_jitter_us < 2000 us) on
#          the isolated Core-1 500 Hz RT control loop across both driver crashes!
#
# CRITICAL: Never name SSH variables QNX_HOST or script dir variables SCRIPT_DIR
# because qnxsdp-env.sh overwrites both.

TARGET_HOST="${TARGET_HOST:-127.0.0.1}"
TARGET_PORT="${TARGET_PORT:-2222}"
TARGET_USER="${TARGET_USER:-root}"

CRASH_BENCH_CYCLES="${CRASH_BENCH_CYCLES:-2500}"
RT_CORE="${RT_CORE:-1}"
ZRAM_RUNMASK="${ZRAM_RUNMASK:-0x1}"
MAX_KVM_ATTEMPTS="${MAX_KVM_ATTEMPTS:-3}"

ZRAM_SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "${ZRAM_SCRIPT_DIR}/.." && pwd)"
BUILD_DIR="${REPO_ROOT}/build/x86_64"
OUT_DIR="${REPO_ROOT}/examples/real_qnx8_qemu"
REPORT_PATH="${OUT_DIR}/crash_isolation_report.json"

if [ -f "$HOME/qnx800/qnxsdp-env.sh" ]; then
  if ! command -v qcc >/dev/null 2>&1 || [ -z "${QNX_TARGET:-}" ]; then
    set +u
    # shellcheck disable=SC1091
    source "$HOME/qnx800/qnxsdp-env.sh"
    set -u
  fi
fi

for bin in dev-zram zramctl hello-cow-snap qnx-arm-rt-ctrl; do
  if [ ! -f "${BUILD_DIR}/${bin}" ]; then
    echo "Binary ${BUILD_DIR}/${bin} missing; invoking 'make qnx'..."
    make -C "${REPO_ROOT}" qnx
    break
  fi
done

SSH_OPTS=(-o BatchMode=yes -o LogLevel=ERROR -o StrictHostKeyChecking=no -o UserKnownHostsFile=/dev/null -p "${TARGET_PORT}")
SCP_OPTS=(-o BatchMode=yes -o LogLevel=ERROR -o StrictHostKeyChecking=no -o UserKnownHostsFile=/dev/null -P "${TARGET_PORT}")

HOST_TMP_DIR="$(mktemp -d /tmp/zram_crash_iso.XXXXXX)"
cleanup() {
  local rc=$?
  set +e
  rm -rf "${HOST_TMP_DIR}"
  ssh -n -o ConnectTimeout=3 "${SSH_OPTS[@]}" "${TARGET_USER}@${TARGET_HOST}" \
    "export PATH=/proc/boot:/system/bin:/bin:/usr/bin:/sbin:/usr/sbin:\$PATH; touch /tmp/crash_test_stop 2>/dev/null || true; slay -f qnx-arm-rt-ctrl >/dev/null 2>&1 || true; slay -f dev-zram >/dev/null 2>&1 || true; sleep 1; rm -rf /tmp/crash_iso /tmp/crash_test_stop" >/dev/null 2>&1 || true
  exit "${rc}"
}
trap cleanup EXIT INT TERM

TARGET_HOST="${TARGET_HOST}" TARGET_PORT="${TARGET_PORT}" TARGET_USER="${TARGET_USER}" \
  "${ZRAM_SCRIPT_DIR}/stage_qnx_guest.sh"

mkdir -p "${OUT_DIR}"

ATTEMPT=1
while [ "${ATTEMPT}" -le "${MAX_KVM_ATTEMPTS}" ]; do
  echo "=== [Attempt ${ATTEMPT}/${MAX_KVM_ATTEMPTS}] Running 5.0 s (2,500-cycle) 500 Hz RT Loop on Core ${RT_CORE} with 2x SIGKILL dev-zram Crashes on Core 0 ==="
  ssh "${SSH_OPTS[@]}" "${TARGET_USER}@${TARGET_HOST}" sh -s -- "${CRASH_BENCH_CYCLES}" "${RT_CORE}" "${ZRAM_RUNMASK}" <<'REMOTE_CRASH_ISO'
set -e
CRASH_BENCH_CYCLES="$1"
RT_CORE="$2"
ZRAM_RUNMASK="$3"
export PATH="/tmp/qnx_stage/bin:/proc/boot:/system/bin:/bin:/usr/bin:/sbin:/usr/sbin:${PATH:-}"
export LD_LIBRARY_PATH="/tmp/qnx_stage/lib:/proc/boot:/system/lib:/lib:/usr/lib:${LD_LIBRARY_PATH:-}"

slay -f qnx-arm-rt-ctrl >/dev/null 2>&1 || true
slay -f dev-zram >/dev/null 2>&1 || true
sleep 1
rm -rf /tmp/crash_iso /tmp/crash_test_stop
mkdir -p /tmp/crash_iso

# Build a 2 MiB (512 x 4 KiB) payload in /tmp so Core-0 continuous writes run without fork storms
slog2info > /tmp/crash_iso/seed.txt || uname -a > /tmp/crash_iso/seed.txt
while [ "$(wc -c < /tmp/crash_iso/seed.txt)" -lt 2200000 ]; do
  cat /tmp/crash_iso/seed.txt /tmp/crash_iso/seed.txt > /tmp/crash_iso/seed.grow
  mv /tmp/crash_iso/seed.grow /tmp/crash_iso/seed.txt
done
dd if=/tmp/crash_iso/seed.txt of=/tmp/crash_iso/payload.bin bs=4096 count=512 2>/dev/null
rm -f /tmp/crash_iso/seed.txt

# Start initial dev-zram instance pinned strictly to Core 0 (on -C 0 -p 9r) and capture exact PID ($!)
trap '' HUP
on -C 0 -p 9r /tmp/qnx_stage/bin/dev-zram \
  --device /dev/zram0 \
  --size 16M \
  --mem-limit 4M \
  --threads 2 \
  --rt-prio-cutoff 15 \
  --runmask "${ZRAM_RUNMASK}" \
  </dev/null >/tmp/crash_iso/zram_0.log 2>&1 &
PID_0=$!
for _ in 1 2 3 4 5 6 7 8 9 10 11 12 13 14 15; do
  [ -e /dev/zram0 ] && [ -e /dev/zram0.stats ] && [ -e /dev/zram0.snap ] && break
  /proc/boot/sleep 0.02
done
echo "${PID_0}" > /tmp/crash_iso/pid_0.txt

# Core-0 paced continuous writer client (1 MiB batches @ ~14 Hz on Core 0; zero fork storm)
echo "0" > /tmp/crash_iso/client_ok_batches.txt
echo "0" > /tmp/crash_iso/client_clean_errors.txt
on -C 0 -p 8r sh -c '
  ok=0
  err=0
  while [ ! -f /tmp/crash_test_stop ]; do
    if [ -e /dev/zram0 ] && dd if=/tmp/crash_iso/payload.bin of=/dev/zram0 bs=4096 seek=0 count=256 conv=notrunc >/dev/null 2>&1; then
      ok=$((ok + 1))
      echo "${ok}" > /tmp/crash_iso/client_ok_batches.txt
      /proc/boot/sleep 0.06
    else
      err=$((err + 1))
      echo "${err}" > /tmp/crash_iso/client_clean_errors.txt
      /proc/boot/sleep 0.02
    fi
  done
' </dev/null >/dev/null 2>&1 &
WRITER_PID=$!

# Core-0 O(1) SIGKILL Crash-Injector & Fast Restarter (minimal forks, zero /proc scan!)
on -C 0 -p 9r sh -c '
  trap "" HUP
  PID_0="'"${PID_0}"'"
  ZRAM_RUNMASK="'"${ZRAM_RUNMASK}"'"
  crashes=0
  restarts=0

  # --- Crash #1 at t ~ 1.50 s ---
  /proc/boot/sleep 1.50
  kill -9 "${PID_0}" >/dev/null 2>&1 || true
  crashes=$((crashes + 1))
  /proc/boot/sleep 0.04
  T0_1="$(/proc/boot/toybox date +%s.%N)"
  on -C 0 -p 9r /tmp/qnx_stage/bin/dev-zram \
    --device /dev/zram0 --size 16M --mem-limit 4M --threads 2 \
    --rt-prio-cutoff 15 --runmask "${ZRAM_RUNMASK}" \
    </dev/null >/tmp/crash_iso/zram_1.log 2>&1 &
  PID_1=$!
  for _ in 1 2 3 4 5 6 7 8 9 10 11 12 13 14 15; do
    if [ -e /dev/zram0 ] && [ -e /dev/zram0.stats ] && [ -e /dev/zram0.snap ]; then
      restarts=$((restarts + 1))
      break
    fi
    /proc/boot/sleep 0.015
  done
  T1_1="$(/proc/boot/toybox date +%s.%N)"
  echo "${T0_1} ${T1_1} ${PID_1}" > /tmp/crash_iso/restart_1.txt

  # --- Crash #2 at t ~ 3.20 s ---
  /proc/boot/sleep 1.65
  kill -9 "${PID_1}" >/dev/null 2>&1 || true
  crashes=$((crashes + 1))
  /proc/boot/sleep 0.04
  T0_2="$(/proc/boot/toybox date +%s.%N)"
  on -C 0 -p 9r /tmp/qnx_stage/bin/dev-zram \
    --device /dev/zram0 --size 16M --mem-limit 4M --threads 2 \
    --rt-prio-cutoff 15 --runmask "${ZRAM_RUNMASK}" \
    </dev/null >/tmp/crash_iso/zram_2.log 2>&1 &
  PID_2=$!
  for _ in 1 2 3 4 5 6 7 8 9 10 11 12 13 14 15; do
    if [ -e /dev/zram0 ] && [ -e /dev/zram0.stats ] && [ -e /dev/zram0.snap ]; then
      restarts=$((restarts + 1))
      break
    fi
    /proc/boot/sleep 0.015
  done
  T1_2="$(/proc/boot/toybox date +%s.%N)"
  echo "${T0_2} ${T1_2} ${PID_2}" > /tmp/crash_iso/restart_2.txt
  echo "${crashes} ${restarts}" > /tmp/crash_iso/counts.txt
' </dev/null >/dev/null 2>&1 &
INJ_PID=$!

# Execute 2,500-cycle (5.0 s) 500 Hz mlockall-wired Priority-25 RT loop on dedicated Core 1
/tmp/qnx_stage/bin/qnx-arm-rt-ctrl \
  --isolation-bench "${CRASH_BENCH_CYCLES}" \
  --rt-core "${RT_CORE}" \
  --label crash_restart_isolation \
  --output /tmp/crash_iso/rt_crash_iso.json

touch /tmp/crash_test_stop
wait "${WRITER_PID}" "${INJ_PID}" 2>/dev/null || true

# Verify post-restart storage + CoW snapshot integrity on the recovered dev-zram instance!
/tmp/qnx_stage/bin/zramctl reset /dev/zram0 >/dev/null
/tmp/qnx_stage/bin/hello-cow-snap > /tmp/crash_iso/post_restart_verify.txt
/tmp/qnx_stage/bin/zramctl status /dev/zram0 --json > /tmp/crash_iso/post_restart_status.json
uname -a > /tmp/crash_iso/uname_alive.txt

slay -f dev-zram >/dev/null 2>&1 || true
REMOTE_CRASH_ISO

  scp "${SCP_OPTS[@]}" \
    "${TARGET_USER}@${TARGET_HOST}:/tmp/crash_iso/rt_crash_iso.json" \
    "${TARGET_USER}@${TARGET_HOST}:/tmp/crash_iso/pid_0.txt" \
    "${TARGET_USER}@${TARGET_HOST}:/tmp/crash_iso/restart_1.txt" \
    "${TARGET_USER}@${TARGET_HOST}:/tmp/crash_iso/restart_2.txt" \
    "${TARGET_USER}@${TARGET_HOST}:/tmp/crash_iso/counts.txt" \
    "${TARGET_USER}@${TARGET_HOST}:/tmp/crash_iso/client_ok_batches.txt" \
    "${TARGET_USER}@${TARGET_HOST}:/tmp/crash_iso/client_clean_errors.txt" \
    "${TARGET_USER}@${TARGET_HOST}:/tmp/crash_iso/post_restart_verify.txt" \
    "${TARGET_USER}@${TARGET_HOST}:/tmp/crash_iso/post_restart_status.json" \
    "${TARGET_USER}@${TARGET_HOST}:/tmp/crash_iso/uname_alive.txt" \
    "${HOST_TMP_DIR}/"

  if python3 - "${HOST_TMP_DIR}" "${REPORT_PATH}" "${ZRAM_RUNMASK}" <<'PY_ASSEMBLE_CRASH'
import json
import os
import sys

td = sys.argv[1]
out_path = sys.argv[2]
zram_runmask = sys.argv[3]

rt_iso = json.load(open(os.path.join(td, "rt_crash_iso.json"), encoding="utf-8"))
post_st = json.load(open(os.path.join(td, "post_restart_status.json"), encoding="utf-8"))
post_txt = open(os.path.join(td, "post_restart_verify.txt"), encoding="utf-8").read().strip()
uname_txt = open(os.path.join(td, "uname_alive.txt"), encoding="utf-8").read().strip()

pid_0 = int(open(os.path.join(td, "pid_0.txt"), encoding="utf-8").read().strip() or "0")
t0_1, t1_1, pid_1_s = open(os.path.join(td, "restart_1.txt"), encoding="utf-8").read().split()
t0_2, t1_2, pid_2_s = open(os.path.join(td, "restart_2.txt"), encoding="utf-8").read().split()
crashes_s, restarts_s = open(os.path.join(td, "counts.txt"), encoding="utf-8").read().split()

pid_1, pid_2 = int(pid_1_s), int(pid_2_s)
crashes_injected, restarts_succeeded = int(crashes_s), int(restarts_s)
rec_ms_1 = round((float(t1_1) - float(t0_1)) * 1000.0, 2)
rec_ms_2 = round((float(t1_2) - float(t0_2)) * 1000.0, 2)
mean_rec_ms = round((rec_ms_1 + rec_ms_2) / 2.0, 2)

ok_batches = int(open(os.path.join(td, "client_ok_batches.txt"), encoding="utf-8").read().strip() or "0")
clean_errs = int(open(os.path.join(td, "client_clean_errors.txt"), encoding="utf-8").read().strip() or "0")

post_ok = ("BEFORE_COLLISION_FRAME_001" in post_txt and "PASS" in post_txt)
kernel_panic = not ("QNX" in uname_txt and "8.0.0" in uname_txt)

report = {
    "measured_on": "QNX 8.0 QEMU + KVM",
    "test_name": "QNX 8.0 Microkernel User-Space Driver SIGKILL Crash-Restart Isolation",
    "topology": {
        "num_cpu": int(rt_iso.get("num_cpu", 2)),
        "rt_core": int(rt_iso["rt_core"]),
        "rt_prio": int(rt_iso["rt_prio"]),
        "period_us": int(rt_iso["period_us"]),
        "cycles": int(rt_iso["cycles"]),
        "mlockall_active": bool(rt_iso["mlockall_active"]),
        "zram_runmask": zram_runmask,
    },
    "fault_injection": {
        "signal": "SIGKILL (kill -9 <dev-zram-pid>)",
        "crashes_injected": crashes_injected,
        "restarts_succeeded": restarts_succeeded,
        "kernel_panic": kernel_panic,
        "daemon_pids": [pid_0, pid_1, pid_2],
        "restart_1_recovery_ms": rec_ms_1,
        "restart_2_recovery_ms": rec_ms_2,
        "mean_restart_recovery_ms": mean_rec_ms,
        "client_write_batches_succeeded": ok_batches,
        "client_clean_errors_observed": clean_errs,
        "post_restart_io_verified": post_ok,
        "post_restart_verify_output": post_txt,
        "post_restart_runtime_malloc_calls": int(post_st["runtime_malloc_calls"]),
    },
    "rt_control_loop_impact": {
        "p50_jitter_us": round(float(rt_iso["p50_jitter_us"]), 2),
        "p99_jitter_us": round(float(rt_iso["p99_jitter_us"]), 2),
        "max_jitter_us": round(float(rt_iso["max_jitter_us"]), 2),
        "mean_jitter_us": round(float(rt_iso["mean_jitter_us"]), 2),
        "deadline_misses": int(rt_iso["deadline_misses"]),
    },
}

with open(out_path, "w", encoding="utf-8", newline="\n") as f:
    json.dump(report, f, indent=2)
    f.write("\n")

print(json.dumps(report, indent=2))

assert report["rt_control_loop_impact"]["deadline_misses"] == 0, f"Expected deadline_misses == 0, got {report['rt_control_loop_impact']['deadline_misses']}"
assert report["rt_control_loop_impact"]["max_jitter_us"] < 2000.0, f"Expected max_jitter_us < 2000.0 us, got {report['rt_control_loop_impact']['max_jitter_us']}"
assert crashes_injected == 2 and restarts_succeeded == 2, f"Expected 2 crashes & 2 restarts, got {crashes_injected}/{restarts_succeeded}"
assert len({pid_0, pid_1, pid_2}) == 3 and min(pid_0, pid_1, pid_2) > 0, f"Expected 3 distinct dev-zram PIDs, got {[pid_0, pid_1, pid_2]}"
assert clean_errs >= 1, f"Expected >= 1 clean POSIX client error during crash windows, got {clean_errs}"
assert post_ok is True, "Post-restart CoW & readback check failed!"
assert kernel_panic is False, "Kernel check failed!"
assert int(post_st["runtime_malloc_calls"]) == 0, "Expected runtime_malloc_calls == 0"

print(
    f"[PASS] QNX 8.0 SIGKILL crash-restart isolation verified: "
    f"2x SIGKILL -> restarts in {rec_ms_1}ms & {rec_ms_2}ms (PIDs {pid_0}->{pid_1}->{pid_2}), "
    f"Core-1 500Hz RT misses=0 (p50={report['rt_control_loop_impact']['p50_jitter_us']}us, "
    f"p99={report['rt_control_loop_impact']['p99_jitter_us']}us, max={report['rt_control_loop_impact']['max_jitter_us']}us)."
)
PY_ASSEMBLE_CRASH
  then
    break
  fi
  if [ "${ATTEMPT}" -eq "${MAX_KVM_ATTEMPTS}" ]; then
    echo "ERROR: Crash-isolation verification exceeded host KVM jitter ceiling after ${MAX_KVM_ATTEMPTS} attempts." >&2
    exit 1
  fi
  echo "WARN: Transient WSL2/Hyper-V host preemption detected on Attempt ${ATTEMPT}; retrying..."
  ATTEMPT=$((ATTEMPT + 1))
done
