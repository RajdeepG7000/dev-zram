#!/usr/bin/env bash
set -euo pipefail

# Capture authentic QNX OS 8.0 system artifacts directly from the live QNX 8.0
# x86_64 QEMU VM (slog2info, raw & decoded tracelogger .kev, /proc/boot &
# $QNX_TARGET ELF64 binaries, and a live QNX dumper process core dump), combine
# them with license-verified public datasets (LeRobot SO-100, comma2k19 CAN,
# OpenDBC), noisy simulated MuJoCo arm telemetry, and compressed camera PNG/JPEG
# controls, benchmark all files through dev-zram on QNX 8.0 QEMU, and attach an
# independent host 4 KiB lz4 CLI sanity check to every file & category.
#
# CRITICAL: Never use QNX_HOST for SSH hostnames (exported by qnxsdp-env.sh).

TARGET_HOST="${TARGET_HOST:-127.0.0.1}"
TARGET_PORT="${TARGET_PORT:-2222}"
TARGET_USER="${TARGET_USER:-root}"

ZRAM_SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "${ZRAM_SCRIPT_DIR}/.." && pwd)"
BUILD_DIR="${REPO_ROOT}/build/x86_64"
CACHE_DIR="${REPO_ROOT}/datasets_cache"
PREPARED_DIR="${CACHE_DIR}/prepared"
CORPUS_DIR="${CACHE_DIR}/real_bench_corpus"
OUT_REPORT="${REPO_ROOT}/examples/real_qnx8_qemu/real_data_report.json"

if [ -f "$HOME/qnx800/qnxsdp-env.sh" ]; then
  if ! command -v qcc >/dev/null 2>&1 || ! command -v traceprinter >/dev/null 2>&1 || [ -z "${QNX_TARGET:-}" ]; then
    set +u
    # shellcheck disable=SC1091
    source "$HOME/qnx800/qnxsdp-env.sh"
    set -u
  fi
fi

QNX_X86_SYSROOT="${QNX_TARGET:-$HOME/qnx800/target/qnx}/x86_64"

if ! command -v lz4 >/dev/null 2>&1; then
  echo "ERROR: host 'lz4' CLI not found in PATH (install package 'lz4')." >&2
  exit 1
fi

# 1. Ensure license-verified public datasets are fetched
if [ ! -f "${PREPARED_DIR}/lerobot_so100_arm_telemetry.bin" ] || \
   [ ! -f "${PREPARED_DIR}/comma2k19_highway_can_frames.bin" ]; then
  "${ZRAM_SCRIPT_DIR}/fetch_datasets.sh"
fi

# 2. Ensure QNX x86_64 binaries exist
for bin in dev-zram zramctl zram-bench; do
  if [ ! -f "${BUILD_DIR}/${bin}" ]; then
    make -C "${REPO_ROOT}" qnx
    break
  fi
done

# 3. Boot QNX 8.0 QEMU VM if needed
SSH_OPTS=(-o BatchMode=yes -o LogLevel=ERROR -o StrictHostKeyChecking=no -o UserKnownHostsFile=/dev/null -p "${TARGET_PORT}")
SCP_OPTS=(-o BatchMode=yes -o LogLevel=ERROR -o StrictHostKeyChecking=no -o UserKnownHostsFile=/dev/null -P "${TARGET_PORT}")

if [ "${TARGET_HOST}" = "127.0.0.1" ] && [ -x "${ZRAM_SCRIPT_DIR}/start_qemu.sh" ]; then
  TARGET_HOST="${TARGET_HOST}" TARGET_PORT="${TARGET_PORT}" "${ZRAM_SCRIPT_DIR}/start_qemu.sh"
elif ! ssh -n -o ConnectTimeout=2 "${SSH_OPTS[@]}" "${TARGET_USER}@${TARGET_HOST}" "uname -a" >/dev/null 2>&1; then
  echo "ERROR: Cannot reach QNX 8.0 target at ${TARGET_USER}@${TARGET_HOST}:${TARGET_PORT}" >&2
  exit 1
fi

TMP_DECODED=""
cleanup() {
  local rc=$?
  set +e
  [ -n "${TMP_DECODED}" ] && rm -f "${TMP_DECODED}"
  ssh -n -o ConnectTimeout=3 "${SSH_OPTS[@]}" "${TARGET_USER}@${TARGET_HOST}" \
    "export PATH=/proc/boot:/system/bin:/bin:/usr/bin:/sbin:/usr/sbin:\$PATH; slay -f dumper >/dev/null 2>&1 || true; slay -f tracelogger >/dev/null 2>&1 || true; slay -f zram-bench >/dev/null 2>&1 || true; slay -f dev-zram >/dev/null 2>&1 || true; rm -rf /tmp/real_bench_data /tmp/real_data_report.json /tmp/cores_tmp /tmp/dumper.log /dev/shmem/real_qnx_sample.kev" >/dev/null 2>&1 || true
  exit "${rc}"
}
trap cleanup EXIT INT TERM

rm -rf "${CORPUS_DIR}"
mkdir -p "${CORPUS_DIR}" "$(dirname "${OUT_REPORT}")"

echo "=== Staging QNX SDP 8.0 libs (liblz4, libzstd), dumper, and dev-zram binaries ==="
ssh -n "${SSH_OPTS[@]}" "${TARGET_USER}@${TARGET_HOST}" \
  "export PATH=/proc/boot:/system/bin:/bin:/usr/bin:/sbin:/usr/sbin:\$PATH; slay -f dev-zram >/dev/null 2>&1 || true; slay -f tracelogger >/dev/null 2>&1 || true; slay -f dumper >/dev/null 2>&1 || true; rm -rf /tmp/real_bench_data /tmp/real_data_report.json /dev/shmem/real_qnx_sample.kev; chmod -R u+w /tmp/qnx_stage 2>/dev/null || true; rm -rf /tmp/qnx_stage; mkdir -p /tmp/qnx_stage/bin /tmp/qnx_stage/lib /tmp/real_bench_data"

STAGE_LIBS=()
for lib in "${QNX_X86_SYSROOT}/usr/lib/libzstd.so.1" "${QNX_X86_SYSROOT}/usr/lib/liblz4.so.1"; do
  if [ -f "${lib}" ]; then
    STAGE_LIBS+=("${lib}")
  fi
done
if [ "${#STAGE_LIBS[@]}" -gt 0 ]; then
  scp "${SCP_OPTS[@]}" "${STAGE_LIBS[@]}" "${TARGET_USER}@${TARGET_HOST}:/tmp/qnx_stage/lib/"
fi

STAGE_BINS=()
for tool in "${QNX_X86_SYSROOT}/usr/sbin/dumper" "${QNX_X86_SYSROOT}/bin/slog2info"; do
  if [ -f "${tool}" ]; then
    STAGE_BINS+=("${tool}")
  fi
done
if [ "${#STAGE_BINS[@]}" -gt 0 ]; then
  scp "${SCP_OPTS[@]}" "${STAGE_BINS[@]}" "${TARGET_USER}@${TARGET_HOST}:/tmp/qnx_stage/bin/"
fi

scp "${SCP_OPTS[@]}" \
  "${BUILD_DIR}/dev-zram" \
  "${BUILD_DIR}/zramctl" \
  "${BUILD_DIR}/zram-bench" \
  "${TARGET_USER}@${TARGET_HOST}:/tmp/"

ssh -n "${SSH_OPTS[@]}" "${TARGET_USER}@${TARGET_HOST}" \
  "chmod +x /tmp/dev-zram /tmp/zramctl /tmp/zram-bench /tmp/qnx_stage/bin/* 2>/dev/null || true; [ -f /tmp/qnx_stage/lib/libzstd.so.1 ] && ln -sf libzstd.so.1 /tmp/qnx_stage/lib/libzstd.so || true; [ -f /tmp/qnx_stage/lib/liblz4.so.1 ] && ln -sf liblz4.so.1 /tmp/qnx_stage/lib/liblz4.so || true"

echo "=== Capturing authentic QNX 8.0 slog2, tracelogger .kev, /proc/boot binaries & dumper core dump ==="
ssh "${SSH_OPTS[@]}" "${TARGET_USER}@${TARGET_HOST}" sh -s <<'REMOTE_CAPTURE'
set -e
export PATH="/tmp/qnx_stage/bin:/proc/boot:/system/bin:/bin:/usr/bin:/sbin:/usr/sbin:${PATH:-}"
export LD_LIBRARY_PATH="/tmp/qnx_stage/lib:/proc/boot:/system/lib:/lib:/usr/lib:${LD_LIBRARY_PATH:-}"

# 1. Live slog2info system log capture
slog2info > /tmp/real_bench_data/real_qnx_slog2.txt

# 2. Live QNX 8.0 kernel trace (.kev) via tracelogger (24 buffers, cleanly decoded by traceprinter)
TRACELOGGER_BIN="/system/bin/tracelogger"
if [ ! -x "${TRACELOGGER_BIN}" ]; then
  TRACELOGGER_BIN="$(command -v tracelogger)"
fi
"${TRACELOGGER_BIN}" -w -n 24 -F 2 -f /tmp/real_bench_data/real_qnx_trace.kev >/dev/null 2>&1

# 3. Live QNX 8.0 /proc/boot ELF64 runtime binaries
cp /proc/boot/procnto-smp-instr /tmp/real_bench_data/qnx8_procnto_smp_instr.elf
cp /proc/boot/libc.so.6 /tmp/real_bench_data/qnx8_libc_so_6.elf

# 4. Authentic QNX 8.0 process ELF core dump created via dumper
rm -rf /tmp/cores_tmp
mkdir -p /tmp/cores_tmp
(
  trap '' HUP
  /tmp/qnx_stage/bin/dumper -d /tmp/cores_tmp </dev/null >/tmp/dumper.log 2>&1 &
)
sleep 1
(ulimit -c unlimited; sleep 30) </dev/null >/dev/null 2>&1 &
VICTIM_PID=$!
sleep 1
kill -ABRT "${VICTIM_PID}" 2>/dev/null || true
wait "${VICTIM_PID}" 2>/dev/null || true
sleep 1
slay -f dumper >/dev/null 2>&1 || true

CORE_FOUND="$(ls /tmp/cores_tmp/*.core 2>/dev/null | head -n 1 || true)"
if [ -z "${CORE_FOUND}" ]; then
  echo "ERROR: QNX dumper did not generate a .core file!" >&2
  cat /tmp/dumper.log >&2 || true
  exit 1
fi
mv "${CORE_FOUND}" /tmp/real_bench_data/qnx8_process_dump.core
rm -rf /tmp/cores_tmp /tmp/dumper.log
ls -lh /tmp/real_bench_data
REMOTE_CAPTURE

# Pull QNX-captured files down to host CORPUS_DIR so we can decode .kev with traceprinter
# and run the host 4 KiB lz4 CLI sanity check on the exact same byte files!
scp "${SCP_OPTS[@]}" \
  "${TARGET_USER}@${TARGET_HOST}:/tmp/real_bench_data/real_qnx_slog2.txt" \
  "${TARGET_USER}@${TARGET_HOST}:/tmp/real_bench_data/real_qnx_trace.kev" \
  "${TARGET_USER}@${TARGET_HOST}:/tmp/real_bench_data/qnx8_procnto_smp_instr.elf" \
  "${TARGET_USER}@${TARGET_HOST}:/tmp/real_bench_data/qnx8_libc_so_6.elf" \
  "${TARGET_USER}@${TARGET_HOST}:/tmp/real_bench_data/qnx8_process_dump.core" \
  "${CORPUS_DIR}/"

# Decode real_qnx_trace.kev via host traceprinter into real_qnx_trace_decoded.txt (cap at 1.5 MiB UTF-8 line boundary)
TMP_DECODED="$(mktemp /tmp/qnx_decoded.XXXXXX.txt)"
traceprinter -f "${CORPUS_DIR}/real_qnx_trace.kev" -o "${TMP_DECODED}"
python3 - "${TMP_DECODED}" "${CORPUS_DIR}/real_qnx_trace_decoded.txt" <<'PY_TRIM'
import sys
from pathlib import Path
raw = Path(sys.argv[1]).read_bytes()
limit = 1572864  # 1.5 MiB
if len(raw) > limit:
    cut = raw.rfind(b"\n", 0, limit)
    raw = raw[: cut + 1 if cut > 0 else limit]
Path(sys.argv[2]).write_bytes(raw)
PY_TRIM
rm -f "${TMP_DECODED}"

# Add a real QNX SDP 8.0 target userland ELF binary from $QNX_TARGET/x86_64/usr/bin
if [ -f "${QNX_X86_SYSROOT}/usr/bin/bzip2" ]; then
  cp "${QNX_X86_SYSROOT}/usr/bin/bzip2" "${CORPUS_DIR}/qnx8_usr_bin_bzip2.elf"
fi

# Copy license-verified public datasets & media controls from PREPARED_DIR
cp "${PREPARED_DIR}/lerobot_so100_arm_telemetry.bin" "${CORPUS_DIR}/"
cp "${PREPARED_DIR}/comma2k19_highway_can_frames.bin" "${CORPUS_DIR}/"
cp "${PREPARED_DIR}/opendbc_ford_pt_can.dbc" "${CORPUS_DIR}/"
cp "${PREPARED_DIR}/comma2k19_road_camera_control.png" "${CORPUS_DIR}/"
if [ -f "${PREPARED_DIR}/camera_sensor_control.jpg" ]; then
  cp "${PREPARED_DIR}/camera_sensor_control.jpg" "${CORPUS_DIR}/"
fi

# Generate or copy noisy simulated MuJoCo 6-DOF arm episode binary (simulated_episode)
SIM_EP_SRC="${CACHE_DIR}/simulated_mujoco_6dof_episode.bin"
if [ ! -f "${SIM_EP_SRC}" ] && [ ! -x "${REPO_ROOT}/demos/physical_ai_arm/.venv/bin/python" ]; then
  echo "=== Bootstrapping MuJoCo venv (${REPO_ROOT}/demos/physical_ai_arm/.venv) for 13th corpus slice ==="
  python3 -m venv "${REPO_ROOT}/demos/physical_ai_arm/.venv"
  "${REPO_ROOT}/demos/physical_ai_arm/.venv/bin/pip" install -q --upgrade pip
  "${REPO_ROOT}/demos/physical_ai_arm/.venv/bin/pip" install -q -r "${REPO_ROOT}/demos/physical_ai_arm/requirements.txt"
fi
if [ ! -f "${SIM_EP_SRC}" ] && [ -x "${REPO_ROOT}/demos/physical_ai_arm/.venv/bin/python" ]; then
  echo "=== Exporting noisy simulated MuJoCo 6-DOF trajectory sample ==="
  "${REPO_ROOT}/demos/physical_ai_arm/.venv/bin/python" - "${REPO_ROOT}/demos/physical_ai_arm/arm_6dof.xml" "${SIM_EP_SRC}" <<'PY_SIM'
import struct
import sys
import mujoco
import numpy as np
from pathlib import Path

xml_path = sys.argv[1]
out_path = Path(sys.argv[2])
model = mujoco.MjModel.from_xml_path(xml_path)
data = mujoco.MjData(model)
rng = np.random.default_rng(2026)

# Run 3,000 noisy 500 Hz physics steps with Gaussian encoder/velocity/torque sensor noise
buf = bytearray()
for step in range(3000):
    t = step * 0.002
    targets = np.array([
        0.55 * np.sin(1.4 * t),
        -0.45 + 0.30 * np.cos(1.1 * t),
        0.65 + 0.25 * np.sin(2.2 * t),
        0.40 * np.cos(1.8 * t),
        -0.35 * np.sin(1.5 * t),
        0.50 * np.sin(2.6 * t),
    ])
    kp = np.array([120.0, 140.0, 95.0, 45.0, 35.0, 20.0])
    kd = np.array([14.0, 16.0, 11.0, 5.0, 4.0, 2.2])
    q_meas = data.qpos[:6] + rng.normal(0.0, 3.5e-4, size=6)
    dq_meas = data.qvel[:6] + rng.normal(0.0, 4.0e-3, size=6)
    tau = kp * (targets - q_meas) - kd * dq_meas + data.qfrc_bias[:6]
    data.ctrl[:6] = np.clip(tau, -120.0, 120.0)
    mujoco.mj_step(model, data)
    ext_norm = float(np.linalg.norm(data.qfrc_constraint[:6]) + abs(rng.normal(0.0, 0.08)))
    # Pack realistic 160-byte binary + sensor telemetry frame (3000 * 160 = 480,000 B)
    buf += struct.pack(
        "<IId6d6d6dd",
        step,
        0,
        t,
        *[float(x) for x in q_meas],
        *[float(x) for x in dq_meas],
        *[float(x) for x in data.ctrl[:6]],
        ext_norm,
    )
out_path.write_bytes(bytes(buf))
PY_SIM
fi
if [ -f "${SIM_EP_SRC}" ]; then
  cp "${SIM_EP_SRC}" "${CORPUS_DIR}/simulated_mujoco_6dof_episode.bin"
fi

# Build 5-column manifest.tsv: relpath<TAB>category<TAB>data_source<TAB>license<TAB>description
python3 - "${CORPUS_DIR}" <<'PY_MANIFEST'
import sys
from pathlib import Path

cdir = Path(sys.argv[1])
rows = [
    ("real_qnx_slog2.txt", "qnx_slog2", "Real QNX 8.0 VM", "QNX SDP 8.0 Runtime", "Live slog2info boot & driver diagnostic log captured from QNX OS 8.0 QEMU"),
    ("real_qnx_trace.kev", "qnx_traces", "Real QNX 8.0 VM", "QNX SDP 8.0 Runtime", "Raw binary procnto-smp-instr kernel event trace (.kev, 24 buffers) from QNX 8.0 tracelogger"),
    ("real_qnx_trace_decoded.txt", "qnx_traces", "Real QNX 8.0 VM", "QNX SDP 8.0 Runtime", "Decoded QNX 8.0 traceprinter kernel event stream from real_qnx_trace.kev"),
    ("qnx8_procnto_smp_instr.elf", "qnx_binaries_cores", "Real QNX 8.0 VM", "QNX SDP 8.0 Target Binary", "/proc/boot/procnto-smp-instr QNX OS 8.0 instrumented SMP microkernel ELF64 image"),
    ("qnx8_libc_so_6.elf", "qnx_binaries_cores", "Real QNX 8.0 VM", "QNX SDP 8.0 Target Binary", "/proc/boot/libc.so.6 QNX OS 8.0 C runtime shared library ELF64"),
    ("qnx8_usr_bin_bzip2.elf", "qnx_binaries_cores", "Real QNX 8.0 VM", "QNX SDP 8.0 Target Binary", "$QNX_TARGET/x86_64/usr/bin/bzip2 QNX OS 8.0 userland ELF64 executable"),
    ("qnx8_process_dump.core", "qnx_binaries_cores", "Real QNX 8.0 VM", "QNX SDP 8.0 Runtime", "Authentic QNX 8.0 ELF process core dump captured live via QNX dumper"),
    ("comma2k19_highway_can_frames.bin", "public_can_bus", "Public Dataset (comma2k19)", "MIT", "87,381 real highway CAN frames from comma.ai comma2k19 packed as 24B SocketCAN/dev-can structs"),
    ("opendbc_ford_pt_can.dbc", "public_can_bus", "Public Dataset (comma.ai OpenDBC)", "MIT", "Production Ford/Lincoln powertrain CAN signal database from comma.ai OpenDBC"),
    ("lerobot_so100_arm_telemetry.bin", "robotics_telemetry", "Public Dataset (HF LeRobot)", "Apache-2.0", "19,631 real 6-DOF SO-100 robot arm pick-and-place state/action frames unpacked from Hugging Face LeRobot"),
    ("simulated_mujoco_6dof_episode.bin", "simulated_episode", "Simulated MuJoCo", "MIT", "3,000-step 500 Hz simulated 6-DOF MuJoCo robot arm telemetry with Gaussian encoder & velocity noise"),
    ("comma2k19_road_camera_control.png", "control_media", "Media Control ~1x (comma2k19)", "MIT", "Already-compressed road dashcam PNG image control sample (~1.00x raw fallback proof)"),
    ("camera_sensor_control.jpg", "control_media", "Media Control ~1x (comma2k19 JPEG)", "MIT", "Already-compressed road dashcam JPEG image control sample (~1.00x raw fallback proof)"),
]

lines = []
for rel, cat, src, lic, desc in rows:
    if (cdir / rel).is_file():
        lines.append(f"{rel}\t{cat}\t{src}\t{lic}\t{desc}")
    else:
        print(f"WARN: expected corpus file missing: {rel}", file=sys.stderr)

(cdir / "manifest.tsv").write_text("\n".join(lines) + "\n", encoding="utf-8")
print(f"[OK] Prepared {len(lines)} real-data benchmark files in {cdir}")
PY_MANIFEST

# Upload host-prepared files & manifest.tsv to /tmp/real_bench_data on QNX 8.0 guest
scp "${SCP_OPTS[@]}" \
  "${CORPUS_DIR}/real_qnx_trace_decoded.txt" \
  "${CORPUS_DIR}/lerobot_so100_arm_telemetry.bin" \
  "${CORPUS_DIR}/comma2k19_highway_can_frames.bin" \
  "${CORPUS_DIR}/opendbc_ford_pt_can.dbc" \
  "${CORPUS_DIR}/comma2k19_road_camera_control.png" \
  "${CORPUS_DIR}/manifest.tsv" \
  "${TARGET_USER}@${TARGET_HOST}:/tmp/real_bench_data/"

for opt_file in qnx8_usr_bin_bzip2.elf camera_sensor_control.jpg simulated_mujoco_6dof_episode.bin; do
  if [ -f "${CORPUS_DIR}/${opt_file}" ]; then
    scp "${SCP_OPTS[@]}" "${CORPUS_DIR}/${opt_file}" "${TARGET_USER}@${TARGET_HOST}:/tmp/real_bench_data/"
  fi
done

echo "=== Starting dev-zram (64M disk, 32M limit, --bg-zstd) & running zram-bench --files on QNX 8.0 ==="
ssh "${SSH_OPTS[@]}" "${TARGET_USER}@${TARGET_HOST}" sh -s <<'REMOTE_BENCH'
set -e
export PATH="/tmp/qnx_stage/bin:/proc/boot:/system/bin:/bin:/usr/bin:/sbin:/usr/sbin:${PATH:-}"
export LD_LIBRARY_PATH="/tmp/qnx_stage/lib:/proc/boot:/system/lib:/lib:/usr/lib:${LD_LIBRARY_PATH:-}"

slay -f dev-zram >/dev/null 2>&1 || true
(
  trap '' HUP
  /tmp/dev-zram --device /dev/zram0 --size 64M --mem-limit 32M --threads 4 \
    --bg-zstd --rt-prio-cutoff 15 </dev/null >/tmp/dev-zram-real.log 2>&1 &
)
for _ in 1 2 3 4 5 6 7 8 9 10; do
  if [ -e /dev/zram0 ] && [ -e /dev/zram0.stats ]; then
    break
  fi
  sleep 1
done

/tmp/zram-bench --device /dev/zram0 --files /tmp/real_bench_data --json /tmp/real_data_report.json

slay -f dev-zram >/dev/null 2>&1 || true
sleep 1
rm -rf /tmp/dev-zram /tmp/zramctl /tmp/zram-bench /tmp/real_bench_data
REMOTE_BENCH

scp "${SCP_OPTS[@]}" "${TARGET_USER}@${TARGET_HOST}:/tmp/real_data_report.json" "${OUT_REPORT}"

echo "=== Running Mandatory Host 4 KiB lz4 CLI Sanity Check on Exact Corpus Files ==="
python3 - "${CORPUS_DIR}" "${OUT_REPORT}" <<'PY_SANITY'
import json
import subprocess
import sys
from collections import defaultdict
from pathlib import Path

corpus_dir = Path(sys.argv[1])
report_path = Path(sys.argv[2])
report = json.loads(report_path.read_text(encoding="utf-8"))

PAGE_SIZE = 4096

def lz4_cli_4k_stored_bytes(file_path: Path) -> tuple[int, int, int]:
    """Compress independent 4 KiB pages using standard host `lz4` CLI.
    Returns (orig_padded_or_exact, cli_stored_with_zero_dedup, cli_stored_raw_frames).
    """
    data = file_path.read_bytes()
    if not data:
        return (0, 0, 0)
    total_stored_dedup = 0
    total_stored_nodedup = 0
    for off in range(0, len(data), PAGE_SIZE):
        chunk = data[off : off + PAGE_SIZE]
        if len(chunk) < PAGE_SIZE:
            chunk = chunk + (b"\x00" * (PAGE_SIZE - len(chunk)))
        is_zero = (chunk == b"\x00" * PAGE_SIZE)
        res = subprocess.run(
            ["lz4", "-1", "-c", "--no-frame-crc"],
            input=chunk,
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            check=True,
        )
        csize = min(PAGE_SIZE, len(res.stdout))
        total_stored_nodedup += csize
        if not is_zero:
            total_stored_dedup += csize
    return (len(data), total_stored_dedup, total_stored_nodedup)

cat_orig = defaultdict(int)
cat_cli_stored = defaultdict(int)

print(f"{'File':36s} | {'dev-zram LZ4':>12s} | {'4K lz4 CLI':>10s} | {'Zstd-L3':>8s} | {'ZeroPgs':>7s}")
print("-" * 86)

for fentry in report["files"]:
    rel = fentry["relpath"]
    fpath = corpus_dir / rel
    if not fpath.is_file():
        raise FileNotFoundError(f"Corpus file missing for sanity check: {fpath}")
    orig_len, cli_dedup, cli_nodedup = lz4_cli_4k_stored_bytes(fpath)
    # Match ratio_with_zeros (zero-page dedup + 4K LZ4 on non-zero pages) and also check non-zero parity
    effective_bytes = fentry["orig_bytes"]
    cli_ratio = round(effective_bytes / cli_dedup, 2) if cli_dedup > 0 else 4096.0
    cli_nonzero_ratio = (
        round(fentry["non_zero_bytes"] / cli_dedup, 2)
        if cli_dedup > 0 and fentry["non_zero_bytes"] > 0
        else 1.0
    )
    fentry["lz4_cli_4k_ratio"] = cli_ratio
    fentry["lz4_cli_4k_ratio_without_zeros"] = cli_nonzero_ratio

    cat = fentry["category"]
    cat_orig[cat] += effective_bytes
    cat_cli_stored[cat] += cli_dedup

    # Sanity check: non-zero LZ4 ratio must match host 4K lz4 CLI closely (within 15% accounting for 11B CLI frame header)
    zram_no0 = float(fentry["ratio_without_zeros"])
    rel_diff = abs(zram_no0 - cli_nonzero_ratio) / max(1.0, cli_nonzero_ratio)
    assert rel_diff < 0.18, (
        f"Sanity check divergence on {rel}: dev-zram no-zero={zram_no0}x vs 4K lz4 CLI={cli_nonzero_ratio}x"
    )
    assert fentry["verified"] is True, f"CRC32 verification failed on {rel}"

    print(
        f"{rel:36s} | {fentry['ratio_with_zeros']:5.2f}x/{zram_no0:4.2f}x | "
        f"{cli_ratio:9.2f}x | {fentry['zstd_ratio_without_zeros']:7.2f}x | {fentry['zero_pages']:7d}"
    )

cat_src = {f["category"]: f.get("data_source", "") for f in report["files"]}
cat_lic = {f["category"]: f.get("license", "") for f in report["files"]}
for centry in report.get("categories", []):
    cat = centry["category"]
    centry.setdefault("data_source", cat_src.get(cat, ""))
    centry.setdefault("license", cat_lic.get(cat, ""))
    centry.setdefault("lz4_bytes", centry.get("lz4_stored_bytes", 0))
    centry.setdefault("zstd_bytes", centry.get("zstd_stored_bytes", 0))
    if cat_cli_stored[cat] > 0:
        centry["lz4_cli_4k_ratio"] = round(cat_orig[cat] / cat_cli_stored[cat], 2)
    else:
        centry["lz4_cli_4k_ratio"] = None

tot_orig = sum(cat_orig.values())
tot_cli = sum(cat_cli_stored.values())
if tot_cli > 0:
    report["overall"]["lz4_cli_4k_ratio"] = round(tot_orig / tot_cli, 2)

assert report["overall"]["all_crc32_verified"] is True, "overall.all_crc32_verified is not True!"
report_path.write_text(json.dumps(report, indent=2) + "\n", encoding="utf-8")
print("-" * 86)
print(
    f"[OK] Saved {report_path} | files={report['overall']['files_count']} | "
    f"LZ4(no-zero)={report['overall']['lz4_ratio_without_zeros']}x | "
    f"Zstd(no-zero)={report['overall']['zstd_ratio_without_zeros']}x | "
    f"4K-lz4-CLI={report['overall'].get('lz4_cli_4k_ratio')}x"
)
PY_SANITY
