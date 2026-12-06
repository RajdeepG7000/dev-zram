#!/usr/bin/env bash
set -euo pipefail

# Launch the live Physical AI 6-Axis Robot Arm Showcase:
#   1. Ensures QNX OS 8.0 x86_64 QEMU VM is reachable on TARGET_HOST:TARGET_PORT
#      (CRITICAL: never uses QNX_HOST, which qnxsdp-env.sh sets to toolchain path).
#   2. Deploys build/x86_64/qnx-arm-rt-ctrl (and dev-zram + libzstd.so.1 if needed)
#      into QNX 8.0 QEMU via scp.
#   3. Cleanly restarts dev-zram (--runmask 0x1) and Priority-25 qnx-arm-rt-ctrl on :5555.
#   4. Launches WSL2 MuJoCo 3D plant (GUI via WSLg by default, or --headless-verify).
#   5. Cleanly tears down remote qnx-arm-rt-ctrl (and any started helpers) on exit.

TARGET_HOST="${TARGET_HOST:-127.0.0.1}"
TARGET_PORT="${TARGET_PORT:-2222}"
TARGET_USER="${TARGET_USER:-root}"
CTRL_PORT="${CTRL_PORT:-5555}"
COLLISION_THRESH="${COLLISION_THRESH:-18.0}"
ZRAM_RUNMASK="${ZRAM_RUNMASK:-0x1}"
RT_CORE="${RT_CORE:-1}"

ARM_SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
ARM_REPO_ROOT="$(cd "${ARM_SCRIPT_DIR}/../.." && pwd)"
ARM_BUILD_DIR="${ARM_REPO_ROOT}/build/x86_64"
VENV_PYTHON="${ARM_SCRIPT_DIR}/.venv/bin/python"

SSH_OPTS=(-o BatchMode=yes -o LogLevel=ERROR -o StrictHostKeyChecking=no -o UserKnownHostsFile=/dev/null -p "${TARGET_PORT}")
SCP_OPTS=(-o BatchMode=yes -o LogLevel=ERROR -o StrictHostKeyChecking=no -o UserKnownHostsFile=/dev/null -P "${TARGET_PORT}")

STARTED_DEV_ZRAM=0
SSH_TUNNEL_PID=""

cleanup() {
  local rc=$?
  set +e
  if [ -n "${SSH_TUNNEL_PID}" ] && kill -0 "${SSH_TUNNEL_PID}" 2>/dev/null; then
    kill "${SSH_TUNNEL_PID}" 2>/dev/null || true
    wait "${SSH_TUNNEL_PID}" 2>/dev/null || true
  fi

  local remote_cmd="export PATH=/proc/boot:/system/bin:/bin:/usr/bin:/sbin:/usr/sbin:\$PATH; slay -f qnx-arm-rt-ctrl >/dev/null 2>&1 || true"
  if [ "${STARTED_DEV_ZRAM}" -eq 1 ]; then
    remote_cmd="${remote_cmd}; slay -f dev-zram >/dev/null 2>&1 || true"
  fi
  ssh -n -o ConnectTimeout=3 "${SSH_OPTS[@]}" "${TARGET_USER}@${TARGET_HOST}" "${remote_cmd}" >/dev/null 2>&1 || true
  exit "${rc}"
}
trap cleanup EXIT INT TERM

if [ ! -x "${VENV_PYTHON}" ]; then
  echo "=== Bootstrapping Python venv for MuJoCo (${ARM_SCRIPT_DIR}/.venv) ==="
  python3 -m venv "${ARM_SCRIPT_DIR}/.venv"
  "${ARM_SCRIPT_DIR}/.venv/bin/pip" install --upgrade pip
  "${ARM_SCRIPT_DIR}/.venv/bin/pip" install -r "${ARM_SCRIPT_DIR}/requirements.txt"
fi

if [ ! -f "${ARM_BUILD_DIR}/qnx-arm-rt-ctrl" ] || [ ! -f "${ARM_BUILD_DIR}/dev-zram" ]; then
  if [ -f "$HOME/qnx800/qnxsdp-env.sh" ]; then
    set +u
    # shellcheck disable=SC1091
    source "$HOME/qnx800/qnxsdp-env.sh"
    set -u
  fi
  echo "=== Building QNX 8.0 x86_64 binaries (dev-zram, qnx-arm-rt-ctrl) ==="
  make -C "${ARM_REPO_ROOT}" qnx-x86_64
fi

for bin in dev-zram qnx-arm-rt-ctrl; do
  if [ ! -f "${ARM_BUILD_DIR}/${bin}" ]; then
    echo "ERROR: Expected QNX x86_64 binary missing: ${ARM_BUILD_DIR}/${bin}" >&2
    exit 1
  fi
done

if ! ssh -n -o ConnectTimeout=2 "${SSH_OPTS[@]}" "${TARGET_USER}@${TARGET_HOST}" "uname -a" >/dev/null 2>&1; then
  if [ "${TARGET_HOST}" = "127.0.0.1" ] && [ -x "${ARM_REPO_ROOT}/scripts/start_qemu.sh" ]; then
    TARGET_HOST="${TARGET_HOST}" TARGET_PORT="${TARGET_PORT}" "${ARM_REPO_ROOT}/scripts/start_qemu.sh"
  else
    echo "ERROR: Cannot reach QNX 8.0 target at ${TARGET_USER}@${TARGET_HOST}:${TARGET_PORT}" >&2
    exit 1
  fi
fi

echo "=== Deploying qnx-arm-rt-ctrl to QNX 8.0 target (${TARGET_USER}@${TARGET_HOST}:${TARGET_PORT}) ==="
ssh -n "${SSH_OPTS[@]}" "${TARGET_USER}@${TARGET_HOST}" \
  "export PATH=/proc/boot:/system/bin:/bin:/usr/bin:/sbin:/usr/sbin:\$PATH; umount -f /mnt/zram >/dev/null 2>&1 || true; slay -f devb-loopback >/dev/null 2>&1 || true; slay -f qnx-arm-rt-ctrl >/dev/null 2>&1 || true; slay -f dev-zram >/dev/null 2>&1 || true; sleep 0.3; rm -f /tmp/dev-zram /tmp/qnx-arm-rt-ctrl; mkdir -p /tmp/qnx_stage/lib"

scp "${SCP_OPTS[@]}" \
  "${ARM_BUILD_DIR}/qnx-arm-rt-ctrl" \
  "${TARGET_USER}@${TARGET_HOST}:/tmp/qnx-arm-rt-ctrl"

# Stage libzstd.so.1 and liblz4.so.1 if present in QNX SDP 8.0 target tree and missing on guest
for libname in libzstd.so.1 liblz4.so.1; do
  LIB_PATH="${QNX_TARGET:-$HOME/qnx800/target/qnx}/x86_64/usr/lib/${libname}"
  if [ -f "${LIB_PATH}" ]; then
    if ! ssh -n "${SSH_OPTS[@]}" "${TARGET_USER}@${TARGET_HOST}" "[ -f /tmp/qnx_stage/lib/${libname} ]" >/dev/null 2>&1; then
      scp "${SCP_OPTS[@]}" "${LIB_PATH}" "${TARGET_USER}@${TARGET_HOST}:/tmp/qnx_stage/lib/${libname}"
    fi
  fi
done

# Always restart dev-zram cleanly pinned to housekeeping Core 0 so Core-0/Core-1 isolation is guaranteed
echo "=== Starting dev-zram on QNX 8.0 (/dev/zram0, 32M disk, 16M limit, --bg-zstd, --rt-prio-cutoff 15, --runmask ${ZRAM_RUNMASK}) ==="
scp "${SCP_OPTS[@]}" "${ARM_BUILD_DIR}/dev-zram" "${TARGET_USER}@${TARGET_HOST}:/tmp/dev-zram"
ssh "${SSH_OPTS[@]}" "${TARGET_USER}@${TARGET_HOST}" sh -s -- "${ZRAM_RUNMASK}" <<'REMOTE_ZRAM'
set -e
ZRAM_RUNMASK="$1"
export PATH="/proc/boot:/system/bin:/bin:/usr/bin:/sbin:/usr/sbin:${PATH:-}"
export LD_LIBRARY_PATH="/tmp/qnx_stage/lib:/proc/boot:/system/lib:/lib:/usr/lib:${LD_LIBRARY_PATH:-}"
chmod +x /tmp/dev-zram
slay -f dev-zram >/dev/null 2>&1 || true
sleep 0.2
(
  trap '' HUP
  /tmp/dev-zram --device /dev/zram0 --size 32M --mem-limit 16M --threads 4 --bg-zstd --rt-prio-cutoff 15 --runmask "${ZRAM_RUNMASK}" \
    </dev/null >/tmp/dev-zram-arm.log 2>&1 &
)
for _ in 1 2 3 4 5 6 7 8 9 10; do
  if [ -e /dev/zram0 ] && [ -e /dev/zram0.snap ]; then
    exit 0
  fi
  sleep 1
done
echo "ERROR: /dev/zram0 or /dev/zram0.snap did not appear." >&2
cat /tmp/dev-zram-arm.log >&2 || true
exit 1
REMOTE_ZRAM
STARTED_DEV_ZRAM=1

echo "=== Starting Priority-25 qnx-arm-rt-ctrl on QNX 8.0 (TCP :${CTRL_PORT}, --rt-core ${RT_CORE}) ==="
ssh "${SSH_OPTS[@]}" "${TARGET_USER}@${TARGET_HOST}" sh -s -- "${CTRL_PORT}" "${COLLISION_THRESH}" "${RT_CORE}" <<'REMOTE_CTRL'
set -e
CTRL_PORT="$1"
COLLISION_THRESH="$2"
RT_CORE="$3"
export PATH="/proc/boot:/system/bin:/bin:/usr/bin:/sbin:/usr/sbin:${PATH:-}"
export LD_LIBRARY_PATH="/tmp/qnx_stage/lib:/proc/boot:/system/lib:/lib:/usr/lib:${LD_LIBRARY_PATH:-}"
chmod +x /tmp/qnx-arm-rt-ctrl
rm -f /tmp/qnx-arm-rt-ctrl.log
(
  trap '' HUP
  /tmp/qnx-arm-rt-ctrl \
    --port "${CTRL_PORT}" \
    --device /dev/zram0 \
    --snap-device /dev/zram0.snap \
    --record-file /mnt/zram/episode.bin \
    --collision-thresh "${COLLISION_THRESH}" \
    --rt-core "${RT_CORE}" \
    </dev/null >/tmp/qnx-arm-rt-ctrl.log 2>&1 &
)
for _ in 1 2 3 4 5 6 7 8 9 10; do
  if grep -q "Ready on TCP" /tmp/qnx-arm-rt-ctrl.log 2>/dev/null; then
    cat /tmp/qnx-arm-rt-ctrl.log
    exit 0
  fi
  sleep 1
done
echo "ERROR: qnx-arm-rt-ctrl failed to bind TCP :${CTRL_PORT}" >&2
cat /tmp/qnx-arm-rt-ctrl.log >&2 || true
exit 1
REMOTE_CTRL

# Use QEMU direct hostfwd (127.0.0.1:5555 -> guest :5555) when active;
# otherwise fall back automatically to an SSH local forward.
if ! "${VENV_PYTHON}" -c "import socket; s=socket.create_connection(('127.0.0.1', ${CTRL_PORT}), 1.5); s.close()" >/dev/null 2>&1; then
  echo "=== Opening SSH TCP forward 127.0.0.1:${CTRL_PORT} -> QNX :${CTRL_PORT} ==="
  ssh -N -o ExitOnForwardFailure=yes -L "127.0.0.1:${CTRL_PORT}:127.0.0.1:${CTRL_PORT}" \
    "${SSH_OPTS[@]}" "${TARGET_USER}@${TARGET_HOST}" &
  SSH_TUNNEL_PID=$!
  for _ in 1 2 3 4 5 6 7 8 9 10; do
    if "${VENV_PYTHON}" -c "import socket; s=socket.create_connection(('127.0.0.1', ${CTRL_PORT}), 1.0); s.close()" >/dev/null 2>&1; then
      break
    fi
    sleep 0.3
  done
fi

echo "=== Launching MuJoCo 6-DOF Physical AI Arm Plant -> QNX 8.0 (127.0.0.1:${CTRL_PORT}) ==="
"${VENV_PYTHON}" "${ARM_SCRIPT_DIR}/mujoco_arm_demo.py" --host 127.0.0.1 --port "${CTRL_PORT}" "$@"
