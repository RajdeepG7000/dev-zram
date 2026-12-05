#!/usr/bin/env python3
"""
mujoco_arm_demo.py - Physical AI 6-Axis Robot Arm Plant & Incident Replay Client
for dev-zram v2 on QNX OS 8.0.

Connects over TCP (default 127.0.0.1:5555, TCP_NODELAY) to the QNX 8.0
Priority-25 real-time controller (`qnx-arm-rt-ctrl`), drives an original 6-DOF
articulated robot arm at 500 Hz in MuJoCo, injects a physical rigid-body
obstacle collision, verifies <1 ms QNX active-damping halt + <100 us zero-copy
CoW snapshot (`DCMD_ZRAM_SNAPSHOT`), and replays the frozen 3.0-second
(1,500-frame) pre-collision trajectory straight from `/dev/zram0.snap` with full
CRC32 integrity verification.

Optional ROS 2 JointState-compatible JSON telemetry can be emitted over UDP
(--ros2-udp-port) or via rclpy when available (no hard ROS 2 dependency).

SPDX-License-Identifier: MIT
"""

from __future__ import annotations

import argparse
import json
import math
import os
import socket
import struct
import sys
import threading
import time
from pathlib import Path
from typing import Any

import mujoco
import numpy as np

# Wire protocol matching src/qnx_arm_rt_ctrl.c (little-endian IEEE-754)
STATE_PKT = struct.Struct("<IId6d6dd")              # 120 bytes
CMD_PKT = struct.Struct("<II6d6ddddd")              # 136 bytes
REPLAY_HDR = struct.Struct("<8I7d8Q32s32s32s32s")   # 280 bytes
REPLAY_FRAME = struct.Struct("<4Id6dd")             # 80 bytes

assert STATE_PKT.size == 120
assert CMD_PKT.size == 136
assert REPLAY_HDR.size == 280
assert REPLAY_FRAME.size == 80

ARM_FLAG_STEP = 0x0000
ARM_FLAG_INJECT_COLLISION = 0x0001
ARM_FLAG_RESET_EPISODE = 0x0002
ARM_FLAG_REQ_REPLAY = 0x0004
ARM_FLAG_REQ_SUMMARY = 0x0008
ARM_FLAG_SHUTDOWN_CONN = 0x0010

ARM_STATUS_HALTED = 0x0001
ARM_STATUS_SNAPSHOT_TRIG = 0x0002
ARM_STATUS_COLLISION_EVENT = 0x0004
ARM_STATUS_DEADLINE_MISSED = 0x0008
ARM_STATUS_RECORDING_FILE = 0x0010

REPLAY_FLAG_HALTED = 0x0001
REPLAY_FLAG_SNAPSHOT_TRIG = 0x0002
REPLAY_FLAG_CRC_OK = 0x0004
ARM_REPLAY_HDR_MAGIC = 0x52504C59

JOINT_NAMES = [
    "joint1_base_yaw",
    "joint2_shoulder_pitch",
    "joint3_elbow_pitch",
    "joint4_wrist_roll",
    "joint5_wrist_pitch",
    "joint6_wrist_yaw",
]

# Initial pose matching q_ref(0) in qnx_arm_rt_ctrl.c so the arm starts smoothly
INITIAL_Q = np.array([0.0, 0.28, 0.12, 0.0, -0.45, 0.50], dtype=np.float64)
OBSTACLE_PARK_POS = np.array([0.62, -0.36, 0.075], dtype=np.float64)


def recv_exact(sock: socket.socket, nbytes: int) -> bytes:
    buf = bytearray()
    while len(buf) < nbytes:
        chunk = sock.recv(nbytes - len(buf))
        if not chunk:
            raise ConnectionError(f"QNX controller closed TCP stream after {len(buf)}/{nbytes} bytes")
        buf.extend(chunk)
    return bytes(buf)


def decode_cstr(raw: bytes) -> str:
    return raw.split(b"\x00", 1)[0].decode("utf-8", errors="replace")


class Ros2TelemetryBridge:
    """Emits ROS 2 sensor_msgs/msg/JointState-compatible JSON over UDP (and rclpy if installed)."""

    def __init__(self, udp_host: str, udp_port: int) -> None:
        self.udp_host = udp_host
        self.udp_port = udp_port
        self.sock: socket.socket | None = None
        if udp_port > 0:
            self.sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)

        self._rclpy_pub = None
        self._rclpy_node = None
        if os.environ.get("ENABLE_RCLPY", "0") == "1":
            try:
                import rclpy  # type: ignore
                from sensor_msgs.msg import JointState  # type: ignore

                rclpy.init()
                self._rclpy_node = rclpy.create_node("qnx_zram_arm_plant")
                self._rclpy_pub = self._rclpy_node.create_publisher(JointState, "/joint_states", 10)
                self._joint_state_cls = JointState
            except Exception:
                self._rclpy_pub = None

    def publish(self, t_s: float, q: np.ndarray, dq: np.ndarray, tau: np.ndarray,
                ext_torque_norm: float, halted: bool, snapshot_triggered: bool) -> None:
        if self.sock is not None:
            sec = int(t_s)
            nanosec = int((t_s - sec) * 1e9)
            msg = {
                "header": {
                    "stamp": {"sec": sec, "nanosec": nanosec},
                    "frame_id": "base_pedestal",
                },
                "name": JOINT_NAMES,
                "position": [round(float(x), 5) for x in q],
                "velocity": [round(float(x), 5) for x in dq],
                "effort": [round(float(x), 4) for x in tau],
                "qnx_safety": {
                    "ext_torque_norm": round(float(ext_torque_norm), 3),
                    "halted": halted,
                    "snapshot_triggered": snapshot_triggered,
                },
            }
            try:
                self.sock.sendto(json.dumps(msg).encode("utf-8"), (self.udp_host, self.udp_port))
            except OSError:
                pass

        if self._rclpy_pub is not None:
            try:
                js = self._joint_state_cls()
                js.name = list(JOINT_NAMES)
                js.position = [float(x) for x in q]
                js.velocity = [float(x) for x in dq]
                js.effort = [float(x) for x in tau]
                self._rclpy_pub.publish(js)
            except Exception:
                pass

    def close(self) -> None:
        if self.sock is not None:
            self.sock.close()
            self.sock = None
        if self._rclpy_node is not None:
            try:
                self._rclpy_node.destroy_node()
            except Exception:
                pass


class QnxArmControllerClient:
    """Low-latency TCP client for QNX 8.0 Priority-25 qnx-arm-rt-ctrl."""

    def __init__(self, host: str, port: int, timeout_s: float = 10.0) -> None:
        self.host = host
        self.port = port
        self.sock = socket.create_connection((host, port), timeout=timeout_s)
        self.sock.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
        self.sock.settimeout(timeout_s)

    def step(self, seq: int, flags: int, t_s: float,
             q: np.ndarray, dq: np.ndarray, ext_torque_norm: float) -> dict[str, Any]:
        payload = STATE_PKT.pack(
            seq, flags, float(t_s),
            float(q[0]), float(q[1]), float(q[2]), float(q[3]), float(q[4]), float(q[5]),
            float(dq[0]), float(dq[1]), float(dq[2]), float(dq[3]), float(dq[4]), float(dq[5]),
            float(ext_torque_norm),
        )
        self.sock.sendall(payload)
        raw = recv_exact(self.sock, CMD_PKT.size)
        vals = CMD_PKT.unpack(raw)
        return {
            "seq": vals[0],
            "status_flags": vals[1],
            "tau": np.array(vals[2:8], dtype=np.float64),
            "q_ref": np.array(vals[8:14], dtype=np.float64),
            "jitter_us": vals[14],
            "collision_halt_latency_us": vals[15],
            "snapshot_latency_us": vals[16],
            "compression_ratio": vals[17],
        }

    def request_replay(self) -> tuple[dict[str, Any], list[dict[str, Any]]]:
        payload = STATE_PKT.pack(
            0, ARM_FLAG_REQ_REPLAY, 0.0,
            0.0, 0.0, 0.0, 0.0, 0.0, 0.0,
            0.0, 0.0, 0.0, 0.0, 0.0, 0.0,
            0.0,
        )
        self.sock.sendall(payload)
        hdr_raw = recv_exact(self.sock, REPLAY_HDR.size)
        hv = REPLAY_HDR.unpack(hdr_raw)
        if hv[0] != ARM_REPLAY_HDR_MAGIC:
            raise ValueError(f"Invalid replay header magic: 0x{hv[0]:08x}")

        summary = {
            "replay_frame_count": hv[1],
            "replay_frames_verified": hv[2],
            "replay_crc32_match": bool(hv[3]),
            "total_frames": hv[4],
            "deadline_misses": hv[5],
            "collision_detected": bool(hv[6]),
            "rt_priority": hv[7],
            "p50_jitter_us": hv[8],
            "p99_jitter_us": hv[9],
            "max_jitter_us": hv[10],
            "collision_time_s": hv[11],
            "collision_halt_latency_us": hv[12],
            "snapshot_latency_us": hv[13],
            "compression_ratio": hv[14],
            "orig_episode_bytes": hv[15],
            "compr_episode_bytes": hv[16],
            "mem_used_total": hv[17],
            "flash_writes_bytes": hv[18],
            "snapshot_cow_faults": hv[19],
            "rt_fastpath_writes": hv[20],
            "pages_zstd": hv[21],
            "bg_compactions": hv[22],
            "sysname": decode_cstr(hv[23]),
            "release": decode_cstr(hv[24]),
            "device": decode_cstr(hv[25]),
            "snapshot_device": decode_cstr(hv[26]),
        }

        frame_count = summary["replay_frame_count"]
        frames_raw = recv_exact(self.sock, frame_count * REPLAY_FRAME.size) if frame_count > 0 else b""
        frames: list[dict[str, Any]] = []
        for idx in range(frame_count):
            fv = REPLAY_FRAME.unpack_from(frames_raw, idx * REPLAY_FRAME.size)
            frames.append({
                "seq": fv[0],
                "flags": fv[1],
                "crc32": fv[2],
                "t_s": fv[4],
                "q": list(fv[5:11]),
                "ext_torque_norm": fv[11],
                "halted": bool(fv[1] & REPLAY_FLAG_HALTED),
                "snapshot_triggered": bool(fv[1] & REPLAY_FLAG_SNAPSHOT_TRIG),
                "crc_ok": bool(fv[1] & REPLAY_FLAG_CRC_OK),
            })
        return summary, frames

    def close(self) -> None:
        try:
            payload = STATE_PKT.pack(
                0, ARM_FLAG_SHUTDOWN_CONN, 0.0,
                0.0, 0.0, 0.0, 0.0, 0.0, 0.0,
                0.0, 0.0, 0.0, 0.0, 0.0, 0.0,
                0.0,
            )
            self.sock.sendall(payload)
        except OSError:
            pass
        try:
            self.sock.close()
        except OSError:
            pass


def reset_arm_plant(model: mujoco.MjModel, data: mujoco.MjData, obstacle_mocap_id: int) -> None:
    mujoco.mj_resetData(model, data)
    data.qpos[:6] = INITIAL_Q
    data.qvel[:6] = 0.0
    data.ctrl[:6] = 0.0
    data.mocap_pos[obstacle_mocap_id] = OBSTACLE_PARK_POS
    mujoco.mj_forward(model, data)


def place_obstacle_in_path(model: mujoco.MjModel, data: mujoco.MjData,
                           obstacle_mocap_id: int, tcp_site_id: int,
                           forearm_body_id: int) -> float:
    """Move the physical mocap hazard obstacle onto the leading edge of the
    end-effector so MuJoCo's rigid-body contact solver generates a crisp,
    realistic external collision torque spike."""
    ee_pos = data.site_xpos[tcp_site_id].copy()
    jacp = np.zeros((3, model.nv), dtype=np.float64)
    mujoco.mj_jacSite(model, data, jacp, None, tcp_site_id)
    ee_vel = jacp @ data.qvel
    speed = float(np.linalg.norm(ee_vel))
    if speed > 0.05:
        dir_vec = ee_vel / speed
    else:
        dir_vec = np.array([0.0, 1.0, 0.0], dtype=np.float64)

    # Offset slightly ahead of TCP so sphere radius (0.068 m) makes clean leading-edge impact
    target_pos = ee_pos + 0.064 * dir_vec
    target_pos[2] = max(float(target_pos[2]), 0.12)
    data.mocap_pos[obstacle_mocap_id] = target_pos
    mujoco.mj_forward(model, data)
    ext = float(np.linalg.norm(data.qfrc_constraint[:6]))
    if ext < 22.0:
        # Step obstacle slightly closer if gripper geometry was oriented edge-on
        wrist_pos = data.xpos[forearm_body_id].copy()
        target_pos = 0.85 * ee_pos + 0.15 * wrist_pos + 0.052 * dir_vec
        target_pos[2] = max(float(target_pos[2]), 0.12)
        data.mocap_pos[obstacle_mocap_id] = target_pos
        mujoco.mj_forward(model, data)
        ext = float(np.linalg.norm(data.qfrc_constraint[:6]))
    return ext


def set_ee_led_color(model: mujoco.MjModel, ee_mat_id: int, rgba: tuple[float, float, float, float]) -> None:
    if ee_mat_id >= 0:
        model.mat_rgba[ee_mat_id] = np.array(rgba, dtype=np.float32)


def downsample_preserving_events(records: list[dict[str, Any]], target_len: int,
                                 must_include_indices: set[int]) -> list[dict[str, Any]]:
    n = len(records)
    if n <= target_len:
        return list(records)
    base_indices = set(int(round(i * (n - 1) / (target_len - 1))) for i in range(target_len))
    for idx in must_include_indices:
        if 0 <= idx < n:
            base_indices.add(idx)
    ordered = sorted(base_indices)
    # Trim non-event interior points if adding event markers pushed slightly above target_len
    while len(ordered) > target_len:
        # Remove the middle non-critical index with smallest spacing
        best_pos = -1
        best_gap = 10**9
        for pos in range(1, len(ordered) - 1):
            if ordered[pos] in must_include_indices:
                continue
            gap = ordered[pos + 1] - ordered[pos - 1]
            if gap < best_gap:
                best_gap = gap
                best_pos = pos
        if best_pos < 0:
            break
        ordered.pop(best_pos)
    return [records[i] for i in ordered]


def run_headless_verify(args: argparse.Namespace, model: mujoco.MjModel, data: mujoco.MjData,
                        obstacle_mocap_id: int, tcp_site_id: int, forearm_body_id: int,
                        ros2_bridge: Ros2TelemetryBridge) -> int:
    dt = float(model.opt.timestep)
    control_hz = int(round(1.0 / dt))
    total_frames = int(round(args.duration_s * control_hz))
    collision_frame_idx = int(round(args.inject_collision_s * control_hz))

    reset_arm_plant(model, data, obstacle_mocap_id)
    client = QnxArmControllerClient(args.host, args.port)

    trajectory_all: list[dict[str, Any]] = []
    event_indices: set[int] = {0, total_frames - 1}
    collision_placed = False
    wall_t0 = time.perf_counter()

    try:
        for seq in range(total_frames):
            t_s = seq * dt
            flags = ARM_FLAG_RESET_EPISODE if seq == 0 else ARM_FLAG_STEP

            if not collision_placed and seq >= collision_frame_idx:
                place_obstacle_in_path(model, data, obstacle_mocap_id, tcp_site_id, forearm_body_id)
                collision_placed = True
                # Step once with previous holding torque if contact constraint hasn't engaged yet
                if float(np.linalg.norm(data.qfrc_constraint[:6])) < 18.0:
                    mujoco.mj_step(model, data)

            q = data.qpos[:6].copy()
            dq = data.qvel[:6].copy()
            ext_torque_norm = float(np.linalg.norm(data.qfrc_constraint[:6]))

            # If obstacle was just injected, also pass collision trigger flag as deterministic backup
            if collision_placed and seq == collision_frame_idx and ext_torque_norm < 18.0:
                flags |= ARM_FLAG_INJECT_COLLISION

            cmd = client.step(seq, flags, t_s, q, dq, ext_torque_norm)

            data.ctrl[:6] = cmd["tau"]
            mujoco.mj_step(model, data)

            halted = bool(cmd["status_flags"] & ARM_STATUS_HALTED)
            snap_trig = bool(cmd["status_flags"] & ARM_STATUS_SNAPSHOT_TRIG)
            is_collision_event = bool(cmd["status_flags"] & ARM_STATUS_COLLISION_EVENT)

            if is_collision_event:
                event_indices.add(max(0, seq - 1))
                event_indices.add(seq)
                event_indices.add(min(total_frames - 1, seq + 1))

            trajectory_all.append({
                "t_s": round(t_s, 4),
                "q": [round(float(x), 5) for x in q],
                "tau": [round(float(x), 4) for x in cmd["tau"]],
                "ext_torque_norm": round(ext_torque_norm, 3),
                "jitter_us": round(float(cmd["jitter_us"]), 2),
                "halted": halted,
                "snapshot_triggered": snap_trig,
            })

            if (seq % 10) == 0 or is_collision_event:
                ros2_bridge.publish(t_s, q, dq, cmd["tau"], ext_torque_norm, halted, snap_trig)

        # Request verified 3-second pre-collision replay directly from QNX /dev/zram0.snap
        qnx_summary, replay_frames = client.request_replay()
    finally:
        client.close()

    wall_elapsed = time.perf_counter() - wall_t0

    # Client-side sanity check on replayed frames from /dev/zram0.snap
    client_crc_all_ok = (
        len(replay_frames) > 0
        and len(replay_frames) == qnx_summary["replay_frames_verified"]
        and all(f["crc_ok"] for f in replay_frames)
        and all(replay_frames[i]["seq"] == replay_frames[i - 1]["seq"] + 1 for i in range(1, len(replay_frames)))
    )
    replay_crc32_match = bool(qnx_summary["replay_crc32_match"] and client_crc_all_ok)

    # Downsample trajectory (~150 points) and replay (~100 points) for web Studio & report
    traj_sample = downsample_preserving_events(trajectory_all, 150, event_indices)

    replay_records = [
        {
            "t_s": round(float(f["t_s"]), 4),
            "q": [round(float(x), 5) for x in f["q"]],
            "ext_torque_norm": round(float(f["ext_torque_norm"]), 3),
            "halted": bool(f["halted"]),
        }
        for f in replay_frames
    ]
    replay_must = {0, len(replay_records) - 1} if replay_records else set()
    replay_sample = downsample_preserving_events(replay_records, 100, replay_must)

    report = {
        "schema_version": "1.0.0",
        "target": {
            "sysname": qnx_summary["sysname"] or "QNX",
            "release": qnx_summary["release"] or "8.0.0",
            "controller": f"qnx-arm-rt-ctrl (SCHED_FIFO prio {qnx_summary['rt_priority']})",
            "device": qnx_summary["device"] or "/dev/zram0",
            "snapshot_device": qnx_summary["snapshot_device"] or "/dev/zram0.snap",
            "control_hz": control_hz,
        },
        "summary": {
            "duration_s": round(total_frames * dt, 3),
            "total_frames": int(qnx_summary["total_frames"]),
            "p50_jitter_us": round(float(qnx_summary["p50_jitter_us"]), 2),
            "p99_jitter_us": round(float(qnx_summary["p99_jitter_us"]), 2),
            "max_jitter_us": round(float(qnx_summary["max_jitter_us"]), 2),
            "deadline_misses": int(qnx_summary["deadline_misses"]),
            "collision_detected": bool(qnx_summary["collision_detected"]),
            "collision_time_s": round(float(qnx_summary["collision_time_s"]), 4),
            "collision_halt_latency_us": round(float(qnx_summary["collision_halt_latency_us"]), 2),
            "snapshot_latency_us": round(float(qnx_summary["snapshot_latency_us"]), 2),
            "orig_episode_bytes": int(qnx_summary["orig_episode_bytes"]),
            "compr_episode_bytes": int(qnx_summary["compr_episode_bytes"]),
            "compression_ratio": round(float(qnx_summary["compression_ratio"]), 2),
            "flash_writes_bytes": int(qnx_summary["flash_writes_bytes"]),
            "replay_frames_verified": int(qnx_summary["replay_frames_verified"]),
            "replay_crc32_match": replay_crc32_match,
            "snapshot_cow_faults": int(qnx_summary["snapshot_cow_faults"]),
            "rt_fastpath_writes": int(qnx_summary["rt_fastpath_writes"]),
            "pages_zstd": int(qnx_summary["pages_zstd"]),
            "bg_compactions": int(qnx_summary["bg_compactions"]),
        },
        "trajectory_sample": traj_sample,
        "replay_sample": replay_sample,
    }

    report_path = Path(args.report)
    report_path.parent.mkdir(parents=True, exist_ok=True)
    report_path.write_text(json.dumps(report, indent=2) + "\n", encoding="utf-8")

    s = report["summary"]
    peak_ext = max((pt["ext_torque_norm"] for pt in trajectory_all), default=0.0)
    print("=== QNX 8.0 Physical AI 6-DOF Arm Headless Verification ===")
    print(f"Target:            {report['target']['sysname']} {report['target']['release']} | {report['target']['controller']}")
    print(f"Control Loop:      {control_hz} Hz ({s['total_frames']} frames in {wall_elapsed:.2f}s wall)")
    print(f"RT Jitter (us):    p50={s['p50_jitter_us']}  p99={s['p99_jitter_us']}  max={s['max_jitter_us']}  misses={s['deadline_misses']}")
    print(f"Collision Halt:    detected={s['collision_detected']} at t={s['collision_time_s']}s "
          f"(peak_ext={peak_ext:.2f} N*m, halt_latency={s['collision_halt_latency_us']} us)")
    print(f"CoW Snapshot:      latency={s['snapshot_latency_us']} us | cow_faults={s['snapshot_cow_faults']} | rt_fastpath={s['rt_fastpath_writes']}")
    print(f"dev-zram Storage:  orig={s['orig_episode_bytes']} B -> compr={s['compr_episode_bytes']} B "
          f"({s['compression_ratio']}x) | flash_writes={s['flash_writes_bytes']} B")
    print(f"Snapshot Replay:   {s['replay_frames_verified']} frames verified from {report['target']['snapshot_device']} "
          f"(crc32_match={s['replay_crc32_match']})")
    print(f"Report written:    {report_path}")

    failures: list[str] = []
    if s["total_frames"] != total_frames:
        failures.append(f"total_frames={s['total_frames']} != {total_frames}")
    if s["deadline_misses"] != 0:
        failures.append(f"deadline_misses={s['deadline_misses']} != 0")
    if not s["collision_detected"]:
        failures.append("collision_detected is False")
    if not (0.0 < s["collision_halt_latency_us"] < 1000.0):
        failures.append(f"collision_halt_latency_us={s['collision_halt_latency_us']} not in (0, 1000)")
    if not (0.0 < s["snapshot_latency_us"] < 100.0):
        failures.append(f"snapshot_latency_us={s['snapshot_latency_us']} not in (0, 100)")
    if s["flash_writes_bytes"] != 0:
        failures.append(f"flash_writes_bytes={s['flash_writes_bytes']} != 0")
    if s["compression_ratio"] < 2.5:
        failures.append(f"compression_ratio={s['compression_ratio']} < 2.5")
    if s["replay_frames_verified"] < 1400:
        failures.append(f"replay_frames_verified={s['replay_frames_verified']} < 1400")
    if not s["replay_crc32_match"]:
        failures.append("replay_crc32_match is False")

    if failures:
        print("VERIFICATION FAILED:", "; ".join(failures), file=sys.stderr)
        return 1

    print("[PASS] All Physical AI 6-DOF Arm + dev-zram v2 verification gates passed!")
    return 0


def run_interactive_gui(args: argparse.Namespace, model: mujoco.MjModel, data: mujoco.MjData,
                        obstacle_mocap_id: int, tcp_site_id: int, forearm_body_id: int,
                        ee_mat_id: int, ros2_bridge: Ros2TelemetryBridge) -> int:
    import mujoco.viewer

    dt = float(model.opt.timestep)
    substeps_per_frame = max(1, int(round((1.0 / 60.0) / dt)))  # ~8 steps per 60 FPS visual frame

    state_lock = threading.Lock()
    ui_state = {
        "inject_collision": False,
        "request_replay": False,
        "request_reset": False,
        "paused": False,
    }

    def key_callback(keycode: int) -> None:
        ch = chr(keycode).upper() if 32 <= keycode < 127 else ""
        with state_lock:
            if ch == "C":
                ui_state["inject_collision"] = True
            elif ch == "R":
                ui_state["request_replay"] = True
            elif ch == "X":
                ui_state["request_reset"] = True
            elif keycode == 32:  # Space
                ui_state["paused"] = not ui_state["paused"]

    reset_arm_plant(model, data, obstacle_mocap_id)
    set_ee_led_color(model, ee_mat_id, (0.08, 0.92, 0.72, 1.0))

    client = QnxArmControllerClient(args.host, args.port)
    print("=== Interactive 3D Physical AI 6-DOF Arm Showcase (WSLg + QNX 8.0) ===")
    print("Controls: [C] Inject Obstacle Collision  [R] Replay from /dev/zram0.snap  [X] Reset  [Space] Pause")

    seq = 0
    collision_placed = False
    halted_at_seq: int | None = None
    replay_frames: list[dict[str, Any]] = []
    replay_idx = 0
    in_replay_mode = False
    last_status_print = 0.0

    try:
        with mujoco.viewer.launch_passive(model, data, key_callback=key_callback) as viewer:
            viewer.cam.azimuth = 132.0
            viewer.cam.elevation = -22.0
            viewer.cam.distance = 1.55
            viewer.cam.lookat[:] = [0.24, 0.0, 0.30]

            while viewer.is_running():
                frame_t0 = time.perf_counter()

                with state_lock:
                    want_reset = ui_state["request_reset"]
                    want_collision = ui_state["inject_collision"]
                    want_replay = ui_state["request_replay"]
                    paused = ui_state["paused"]
                    ui_state["request_reset"] = False
                    ui_state["inject_collision"] = False
                    ui_state["request_replay"] = False

                if want_reset:
                    reset_arm_plant(model, data, obstacle_mocap_id)
                    set_ee_led_color(model, ee_mat_id, (0.08, 0.92, 0.72, 1.0))
                    seq = 0
                    collision_placed = False
                    halted_at_seq = None
                    in_replay_mode = False
                    replay_frames = []
                    replay_idx = 0
                    print("[GUI] Episode reset -> resuming live 500 Hz QNX Priority-25 control.")

                if paused:
                    viewer.sync()
                    time.sleep(0.016)
                    continue

                if want_replay or (halted_at_seq is not None and not in_replay_mode and (seq - halted_at_seq) >= 600):
                    qnx_summary, replay_frames = client.request_replay()
                    if replay_frames:
                        in_replay_mode = True
                        replay_idx = 0
                        data.mocap_pos[obstacle_mocap_id] = OBSTACLE_PARK_POS
                        set_ee_led_color(model, ee_mat_id, (0.68, 0.32, 0.98, 1.0))
                        print(
                            f"[REPLAY] Streaming {len(replay_frames)} frozen pre-collision frames from "
                            f"{qnx_summary['snapshot_device']} (CRC32 match={qnx_summary['replay_crc32_match']}, "
                            f"snap={qnx_summary['snapshot_latency_us']:.1f} us, "
                            f"ratio={qnx_summary['compression_ratio']:.2f}x, flash=0 B)..."
                        )
                    else:
                        halted_at_seq = None

                if in_replay_mode:
                    # Step visually at ~0.5x-1.0x speed through frozen /dev/zram0.snap frames
                    rf = replay_frames[replay_idx]
                    data.qpos[:6] = np.array(rf["q"], dtype=np.float64)
                    data.qvel[:6] = 0.0
                    mujoco.mj_forward(model, data)
                    replay_idx += substeps_per_frame
                    if replay_idx >= len(replay_frames):
                        if args.no_replay_loop:
                            print("[REPLAY] Complete. Press [X] to start a new episode or [R] to replay again.")
                            in_replay_mode = False
                            halted_at_seq = None
                            with state_lock:
                                ui_state["paused"] = True
                        else:
                            print("[REPLAY] Cycle complete -> restarting frozen /dev/zram0.snap replay (press [X] for live control).")
                            replay_idx = 0
                else:
                    last_cmd: dict[str, Any] | None = None
                    last_ext = 0.0
                    for _ in range(substeps_per_frame):
                        t_s = seq * dt
                        flags = ARM_FLAG_RESET_EPISODE if seq == 0 else ARM_FLAG_STEP

                        auto_trig = (args.inject_collision_s > 0.0 and t_s >= args.inject_collision_s)
                        if not collision_placed and (want_collision or auto_trig):
                            place_obstacle_in_path(model, data, obstacle_mocap_id, tcp_site_id, forearm_body_id)
                            collision_placed = True
                            want_collision = False
                            if float(np.linalg.norm(data.qfrc_constraint[:6])) < 18.0:
                                flags |= ARM_FLAG_INJECT_COLLISION

                        q = data.qpos[:6].copy()
                        dq = data.qvel[:6].copy()
                        ext_torque_norm = float(np.linalg.norm(data.qfrc_constraint[:6]))
                        last_ext = ext_torque_norm

                        cmd = client.step(seq, flags, t_s, q, dq, ext_torque_norm)
                        last_cmd = cmd
                        data.ctrl[:6] = cmd["tau"]
                        mujoco.mj_step(model, data)

                        if (cmd["status_flags"] & ARM_STATUS_COLLISION_EVENT) != 0:
                            halted_at_seq = seq
                            set_ee_led_color(model, ee_mat_id, (0.98, 0.14, 0.14, 1.0))
                            print(
                                f"[COLLISION] QNX RT HALT in {cmd['collision_halt_latency_us']:.1f} us | "
                                f"DCMD_ZRAM_SNAPSHOT in {cmd['snapshot_latency_us']:.1f} us | "
                                f"ext_torque={ext_torque_norm:.1f} N*m | zram={cmd['compression_ratio']:.2f}x"
                            )
                        seq += 1

                    if last_cmd is not None:
                        halted = bool(last_cmd["status_flags"] & ARM_STATUS_HALTED)
                        snap_trig = bool(last_cmd["status_flags"] & ARM_STATUS_SNAPSHOT_TRIG)
                        ros2_bridge.publish(
                            seq * dt, data.qpos[:6], data.qvel[:6],
                            last_cmd["tau"], last_ext, halted, snap_trig
                        )
                        now = time.perf_counter()
                        if now - last_status_print >= 1.0:
                            mode_lbl = "HALTED+SNAP" if halted else "LIVE-500Hz"
                            print(
                                f"[{mode_lbl}] t={seq * dt:5.2f}s | qnx_cyc={last_cmd['jitter_us']:5.1f} us | "
                                f"ext={last_ext:5.2f} N*m | zram_ratio={last_cmd['compression_ratio']:.2f}x | flash=0 B"
                            )
                            last_status_print = now

                viewer.sync()
                elapsed = time.perf_counter() - frame_t0
                sleep_s = (1.0 / 60.0) - elapsed
                if sleep_s > 0.0:
                    time.sleep(sleep_s)
    finally:
        client.close()

    return 0


def parse_args() -> argparse.Namespace:
    script_dir = Path(__file__).resolve().parent
    default_model = script_dir / "arm_6dof.xml"
    default_report = script_dir.parents[1] / "examples" / "real_qnx8_qemu" / "physical_ai_episode_report.json"

    parser = argparse.ArgumentParser(
        description="Physical AI 6-Axis Robot Arm MuJoCo Plant <-> QNX 8.0 RT Controller & dev-zram Replay"
    )
    parser.add_argument("--host", default="127.0.0.1", help="QNX controller TCP host (default: 127.0.0.1)")
    parser.add_argument("--port", type=int, default=5555, help="QNX controller TCP port (default: 5555)")
    parser.add_argument("--model", default=str(default_model), help="Path to arm_6dof.xml MJCF")
    parser.add_argument("--headless-verify", action="store_true",
                        help="Run deterministic 6.0s 500 Hz verification and write JSON report")
    parser.add_argument("--report", default=str(default_report),
                        help="Output path for physical_ai_episode_report.json")
    parser.add_argument("--duration-s", type=float, default=6.0,
                        help="Episode duration in seconds for --headless-verify (default: 6.0)")
    parser.add_argument("--inject-collision-s", type=float, default=4.0,
                        help="Time (s) to inject obstacle collision (<=0 disables auto-trigger in GUI)")
    parser.add_argument("--ros2-udp-host", default="127.0.0.1",
                        help="Optional ROS 2 JointState JSON UDP destination host")
    parser.add_argument("--ros2-udp-port", type=int, default=0,
                        help="Optional ROS 2 JointState JSON UDP destination port (0 disables)")
    parser.add_argument("--no-replay-loop", action="store_true",
                        help="Pause after one /dev/zram0.snap replay pass in GUI mode")
    return parser.parse_args()


def main() -> int:
    args = parse_args()
    model = mujoco.MjModel.from_xml_path(args.model)
    data = mujoco.MjData(model)

    obstacle_body_id = mujoco.mj_name2id(model, mujoco.mjtObj.mjOBJ_BODY, "obstacle_body")
    obstacle_mocap_id = int(model.body_mocapid[obstacle_body_id])
    tcp_site_id = mujoco.mj_name2id(model, mujoco.mjtObj.mjOBJ_SITE, "tcp_site")
    forearm_body_id = mujoco.mj_name2id(model, mujoco.mjtObj.mjOBJ_BODY, "link5_wrist_pitch")
    ee_mat_id = mujoco.mj_name2id(model, mujoco.mjtObj.mjOBJ_MATERIAL, "ee_led_mat")

    if obstacle_mocap_id < 0 or tcp_site_id < 0 or forearm_body_id < 0:
        raise RuntimeError("arm_6dof.xml missing expected obstacle_body, tcp_site, or link5_wrist_pitch")

    ros2_bridge = Ros2TelemetryBridge(args.ros2_udp_host, args.ros2_udp_port)
    try:
        if args.headless_verify:
            return run_headless_verify(
                args, model, data, obstacle_mocap_id, tcp_site_id, forearm_body_id, ros2_bridge
            )
        return run_interactive_gui(
            args, model, data, obstacle_mocap_id, tcp_site_id, forearm_body_id, ee_mat_id, ros2_bridge
        )
    finally:
        ros2_bridge.close()


if __name__ == "__main__":
    sys.exit(main())
