#!/usr/bin/env bash
set -euo pipefail

QEMU_VM_DIR="${QEMU_VM_DIR:-$HOME/qnx-qemu-x86_64}"
PID_FILE="${QEMU_VM_DIR}/output/qemu.pid"

if [ ! -f "${PID_FILE}" ]; then
  echo "No PID file at ${PID_FILE}; QNX 8.0 QEMU VM is not running."
  exit 0
fi

PID="$(cat "${PID_FILE}")"
if kill -0 "${PID}" 2>/dev/null; then
  echo "Stopping QNX 8.0 QEMU VM (PID ${PID})..."
  kill "${PID}" 2>/dev/null || true
  for _ in $(seq 1 10); do
    if ! kill -0 "${PID}" 2>/dev/null; then
      break
    fi
    sleep 0.5
  done
  if kill -0 "${PID}" 2>/dev/null; then
    kill -9 "${PID}" 2>/dev/null || true
  fi
fi

rm -f "${PID_FILE}"
echo "QNX 8.0 QEMU VM stopped."
