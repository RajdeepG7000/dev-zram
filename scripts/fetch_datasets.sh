#!/usr/bin/env bash
set -euo pipefail

# Fetch small, license-verified real-world robotics & automotive CAN dataset
# slices into gitignored datasets_cache/ for dev-zram real-data benchmarking,
# and emit examples/real_qnx8_qemu/dataset_attributions.json.

ZRAM_SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "${ZRAM_SCRIPT_DIR}/.." && pwd)"
CACHE_DIR="${REPO_ROOT}/datasets_cache"
RAW_DIR="${CACHE_DIR}/raw"
PREPARED_DIR="${CACHE_DIR}/prepared"
ATTR_OUT="${REPO_ROOT}/examples/real_qnx8_qemu/dataset_attributions.json"

mkdir -p "${RAW_DIR}" "${PREPARED_DIR}" "$(dirname "${ATTR_OUT}")"

# Ensure a Python interpreter with numpy + pyarrow is available without requiring sudo
PY_BIN="python3"
if ! python3 -c "import numpy, pyarrow" >/dev/null 2>&1; then
  VENV_DIR="${CACHE_DIR}/.venv"
  if [ ! -x "${VENV_DIR}/bin/python" ]; then
    echo "=== Creating local dataset helper venv in ${VENV_DIR} ==="
    python3 -m venv "${VENV_DIR}"
  fi
  if ! "${VENV_DIR}/bin/python" -c "import numpy, pyarrow" >/dev/null 2>&1; then
    echo "=== Installing numpy & pyarrow into ${VENV_DIR} ==="
    "${VENV_DIR}/bin/pip" install -q --upgrade pip
    "${VENV_DIR}/bin/pip" install -q --upgrade "numpy>=2.0" pyarrow
  fi
  PY_BIN="${VENV_DIR}/bin/python"
fi

"${PY_BIN}" - "${RAW_DIR}" "${PREPARED_DIR}" "${ATTR_OUT}" <<'PY_FETCH'
import hashlib
import json
import shutil
import struct
import subprocess
import sys
import urllib.request
from pathlib import Path

import numpy as np
import pyarrow.parquet as pq

raw_dir = Path(sys.argv[1])
prep_dir = Path(sys.argv[2])
attr_out = Path(sys.argv[3])

ALLOWED_LICENSES = {"mit", "apache-2.0", "bsd-2-clause", "bsd-3-clause", "cc-by-4.0", "cc0-1.0"}

def http_get_bytes(url: str) -> bytes:
    req = urllib.request.Request(url, headers={"User-Agent": "dev-zram-benchmark-fetcher/1.0"})
    with urllib.request.urlopen(req, timeout=45) as resp:
        return resp.read()

def http_get_json(url: str) -> dict:
    return json.loads(http_get_bytes(url).decode("utf-8"))

def download_cached(name: str, url: str) -> Path:
    dst = raw_dir / name
    if not dst.is_file() or dst.stat().st_size == 0:
        print(f"Downloading {name} from {url} ...")
        dst.write_bytes(http_get_bytes(url))
    return dst

def sha256_file(p: Path) -> str:
    return hashlib.sha256(p.read_bytes()).hexdigest()

attributions = []

# ---------------------------------------------------------------------------
# 1. Hugging Face LeRobot 6-DOF SO-100 Robot Arm Dataset (Apache-2.0 verified)
# ---------------------------------------------------------------------------
hf_dataset = "lerobot/svla_so100_pickplace"
hf_api_url = f"https://huggingface.co/api/datasets/{hf_dataset}"
hf_meta = http_get_json(hf_api_url)
hf_license = str((hf_meta.get("cardData") or {}).get("license") or "").strip().lower()
if not hf_license:
    for tag in hf_meta.get("tags") or []:
        if tag.startswith("license:"):
            hf_license = tag.split(":", 1)[1].strip().lower()
            break

if hf_license not in ALLOWED_LICENSES:
    raise RuntimeError(f"LeRobot dataset {hf_dataset} license '{hf_license}' not in allowed list {ALLOWED_LICENSES}")

print(f"[VERIFIED] {hf_dataset} license = {hf_license.upper()} (via {hf_api_url})")
hf_parquet_url = f"https://huggingface.co/datasets/{hf_dataset}/resolve/main/data/chunk-000/file-000.parquet"
hf_parquet_path = download_cached("lerobot_svla_so100_pickplace_chunk000_file000.parquet", hf_parquet_url)

tbl = pq.read_table(hf_parquet_path)
states = tbl["observation.state"].to_pylist()
actions = tbl["action"].to_pylist()
timestamps = tbl["timestamp"].to_pylist()
ep_indices = tbl["episode_index"].to_pylist()
fr_indices = tbl["frame_index"].to_pylist()

# Pack raw uncompressed in-RAM C telemetry structs:
# struct lerobot_so100_frame {
#   int64_t episode_index; int64_t frame_index; double timestamp_s;
#   float q_deg[6]; float action_deg[6];
# }; (72 bytes per control step, zero synthetic padding)
arm_buf = bytearray()
for i in range(len(states)):
    q6 = (list(states[i]) + [0.0] * 6)[:6]
    a6 = (list(actions[i]) + [0.0] * 6)[:6]
    arm_buf += struct.pack(
        "<qqd6f6f",
        int(ep_indices[i]),
        int(fr_indices[i]),
        float(timestamps[i]),
        *[float(x) for x in q6],
        *[float(x) for x in a6],
    )

lerobot_bin_path = prep_dir / "lerobot_so100_arm_telemetry.bin"
lerobot_bin_path.write_bytes(bytes(arm_buf))
attributions.append({
    "id": "lerobot_so100_arm_telemetry",
    "prepared_file": lerobot_bin_path.name,
    "category": "robotics_telemetry",
    "dataset_name": "LeRobot SO-100 6-DOF Pick-and-Place (lerobot/svla_so100_pickplace)",
    "source_url": hf_parquet_url,
    "license_verification_url": hf_api_url,
    "license": "Apache-2.0",
    "raw_download_bytes": hf_parquet_path.stat().st_size,
    "prepared_bytes": lerobot_bin_path.stat().st_size,
    "records_count": len(states),
    "format_note": "Unpacked from Parquet container into raw 72-byte IEEE-754 float32/int64 6-DOF joint state + action C structs as held in controller RAM.",
    "sha256": sha256_file(lerobot_bin_path),
})

# ---------------------------------------------------------------------------
# 2. comma.ai comma2k19 Highway CAN Bus Capture & OpenDBC Matrix (MIT verified)
# ---------------------------------------------------------------------------
c2k_api_url = "https://api.github.com/repos/commaai/comma2k19"
c2k_meta = http_get_json(c2k_api_url)
c2k_lic = str((c2k_meta.get("license") or {}).get("spdx_id") or "").strip().lower()
if c2k_lic not in ALLOWED_LICENSES:
    raise RuntimeError(f"comma2k19 license '{c2k_lic}' not allowed")
print(f"[VERIFIED] commaai/comma2k19 license = {c2k_lic.upper()} (via {c2k_api_url})")

c2k_base = (
    "https://raw.githubusercontent.com/commaai/comma2k19/master/"
    "Example_1/b0c9d2329ad1606b%7C2018-08-02--08-34-47/40"
)
can_t_p = download_cached("comma2k19_raw_can_t.npy", f"{c2k_base}/processed_log/CAN/raw_can/t")
can_addr_p = download_cached("comma2k19_raw_can_address.npy", f"{c2k_base}/processed_log/CAN/raw_can/address")
can_src_p = download_cached("comma2k19_raw_can_src.npy", f"{c2k_base}/processed_log/CAN/raw_can/src")
can_data_p = download_cached("comma2k19_raw_can_data.npy", f"{c2k_base}/processed_log/CAN/raw_can/data")

t_arr = np.load(can_t_p)
addr_arr = np.load(can_addr_p)
src_arr = np.load(can_src_p)
data_arr = np.load(can_data_p, allow_pickle=True)

# Pack first 87,381 real vehicle CAN frames (~2.00 MiB = 2,097,144 B) into
# 24-byte SocketCAN / QNX dev-can ring-buffer records:
# struct qnx_can_msg { double t_s; uint32_t can_id; uint16_t bus; uint16_t dlc; uint8_t payload[8]; };
max_frames = min(len(t_arr), 87381)
can_buf = bytearray(max_frames * 24)
offset = 0
for i in range(max_frames):
    raw_msg = data_arr[i]
    if isinstance(raw_msg, str):
        bmsg = raw_msg.encode("latin1")
    else:
        bmsg = bytes(raw_msg)
    dlc = min(len(bmsg), 8)
    padded = (bmsg[:8] + b"\x00" * 8)[:8]
    struct.pack_into(
        "<dIHH8s",
        can_buf,
        offset,
        float(t_arr[i]),
        int(addr_arr[i]) & 0xFFFFFFFF,
        int(src_arr[i]) & 0xFFFF,
        dlc,
        padded,
    )
    offset += 24

can_bin_path = prep_dir / "comma2k19_highway_can_frames.bin"
can_bin_path.write_bytes(bytes(can_buf))
attributions.append({
    "id": "comma2k19_highway_can_frames",
    "prepared_file": can_bin_path.name,
    "category": "automotive_can",
    "dataset_name": "comma2k19 Real Highway Raw CAN Bus Capture (Segment b0c9d2329ad1606b/40)",
    "source_url": f"{c2k_base}/processed_log/CAN/raw_can/",
    "license_verification_url": c2k_api_url,
    "license": "MIT",
    "raw_download_bytes": sum(p.stat().st_size for p in (can_t_p, can_addr_p, can_src_p, can_data_p)),
    "prepared_bytes": can_bin_path.stat().st_size,
    "records_count": max_frames,
    "format_note": "87,381 real highway CAN frames packed into 24-byte QNX dev-can / SocketCAN structs (float64 timestamp, uint32 arbitration ID, uint16 bus, uint16 DLC, 8-byte payload).",
    "sha256": sha256_file(can_bin_path),
})

# OpenDBC real vehicle CAN database (MIT)
odbc_api_url = "https://api.github.com/repos/commaai/opendbc"
odbc_meta = http_get_json(odbc_api_url)
odbc_lic = str((odbc_meta.get("license") or {}).get("spdx_id") or "").strip().lower()
if odbc_lic not in ALLOWED_LICENSES:
    raise RuntimeError(f"opendbc license '{odbc_lic}' not allowed")
print(f"[VERIFIED] commaai/opendbc license = {odbc_lic.upper()} (via {odbc_api_url})")

dbc_url = "https://raw.githubusercontent.com/commaai/opendbc/master/opendbc/dbc/ford_lincoln_base_pt.dbc"
dbc_raw = download_cached("ford_lincoln_base_pt.dbc", dbc_url)
dbc_prep = prep_dir / "opendbc_ford_pt_can.dbc"
shutil.copyfile(dbc_raw, dbc_prep)
attributions.append({
    "id": "opendbc_ford_pt_can_dbc",
    "prepared_file": dbc_prep.name,
    "category": "automotive_can",
    "dataset_name": "comma.ai OpenDBC Ford/Lincoln Powertrain CAN Database",
    "source_url": dbc_url,
    "license_verification_url": odbc_api_url,
    "license": "MIT",
    "raw_download_bytes": dbc_raw.stat().st_size,
    "prepared_bytes": dbc_prep.stat().st_size,
    "records_count": dbc_prep.read_text(encoding="utf-8", errors="replace").count("\nBO_ "),
    "format_note": "Unmodified production automotive CAN DBC signal matrix.",
    "sha256": sha256_file(dbc_prep),
})

# ---------------------------------------------------------------------------
# 3. Compressed Camera Media Control Samples (PNG + JPEG -> ~1.00x control)
# ---------------------------------------------------------------------------
png_url = f"{c2k_base}/preview.png"
png_raw = download_cached("comma2k19_preview.png", png_url)
png_prep = prep_dir / "comma2k19_road_camera_control.png"
shutil.copyfile(png_raw, png_prep)
attributions.append({
    "id": "comma2k19_road_camera_control_png",
    "prepared_file": png_prep.name,
    "category": "control_media",
    "dataset_name": "comma2k19 Dashcam Road Frame (Already-Compressed PNG Control)",
    "source_url": png_url,
    "license_verification_url": c2k_api_url,
    "license": "MIT",
    "raw_download_bytes": png_raw.stat().st_size,
    "prepared_bytes": png_prep.stat().st_size,
    "records_count": 1,
    "format_note": "Already-compressed PNG road camera frame included as negative/control benchmark proving ~1.00x on compressed camera media.",
    "sha256": sha256_file(png_prep),
})

jpg_prep = prep_dir / "camera_sensor_control.jpg"
if shutil.which("ffmpeg"):
    subprocess.run(
        [
            "ffmpeg", "-y", "-loglevel", "error",
            "-i", str(png_raw),
            "-q:v", "2",
            str(jpg_prep),
        ],
        check=True,
    )
    attributions.append({
        "id": "comma2k19_road_camera_control_jpg",
        "prepared_file": jpg_prep.name,
        "category": "control_media",
        "dataset_name": "comma2k19 Dashcam Road Frame (JPEG q=2 Transcode Control)",
        "source_url": png_url,
        "license_verification_url": c2k_api_url,
        "license": "MIT",
        "raw_download_bytes": png_raw.stat().st_size,
        "prepared_bytes": jpg_prep.stat().st_size,
        "records_count": 1,
        "format_note": "JPEG-encoded road camera frame derived from comma2k19 preview.png via ffmpeg (-q:v 2) to demonstrate ~1.00x raw fallback on JPEG/video streams.",
        "sha256": sha256_file(jpg_prep),
    })

out_doc = {
    "schema_version": "1.0.0",
    "note": "All public dataset slices were license-verified programmatically via Hugging Face / GitHub APIs and cached locally in gitignored datasets_cache/.",
    "datasets": attributions,
}
attr_out.write_text(json.dumps(out_doc, indent=2) + "\n", encoding="utf-8")
print(f"[OK] Wrote {attr_out} with {len(attributions)} license-verified dataset entries:")
for entry in attributions:
    print(f"  - {entry['prepared_file']:36s} | {entry['license']:10s} | {entry['prepared_bytes']:9d} B | {entry['category']}")
PY_FETCH
