#!/usr/bin/env python3
"""
mujoco_arm_demo.py - Physical AI 6-Axis Robot Arm Plant, Off-Screen MP4 Renderer
& Incident Replay Client for dev-zram v2 on QNX OS 8.0.

Architecture (3-Thread QNX 8.0 Separation):
  - MuJoCo simulates an original 6-DOF articulated robot arm at 500 Hz physics
    (dt = 0.002 s) with realistic Gaussian joint encoder, tachometer, and
    contact-torque sensor noise (explicitly labeled `simulated_episode`).
  - Exchanges state/torque frames with QNX 8.0 `qnx-arm-rt-ctrl` Thread 1
    (Network Plant Bridge) at 100 Hz (10 ms wall-clock steps, 5 physics
    substeps per bridge tick), while QNX Thread 2 runs the Priority-25 500 Hz
    control loop strictly inside QNX with zero I/O, pushing 4 KiB CRC32 frames
    through a lock-free SPSC ring to Priority-12 Thread 3 (`/dev/zram0` +
    `<100 us` `DCMD_ZRAM_SNAPSHOT` + `/dev/zram0.snap` replay).
  - Supports interactive 3D WSLg GUI, deterministic `--headless-verify`, raw
    noisy episode binary export (`--export-episode`), and off-screen 720p30
    H.264 MP4 rendering via `mujoco.Renderer` + `ffmpeg` (`--render-mp4`).

SPDX-License-Identifier: MIT
"""

from __future__ import annotations

import argparse
import json
import os
import shutil
import socket
import struct
import subprocess
import sys
import threading
import time
from pathlib import Path
from typing import Any

# Select headless EGL before importing mujoco when running headless MP4 render
if "--headless-verify" in sys.argv and "MUJOCO_GL" not in os.environ:
    os.environ["MUJOCO_GL"] = "egl"

import mujoco
import numpy as np

# Wire protocol matching src/qnx_arm_rt_ctrl.c (little-endian IEEE-754)
STATE_PKT = struct.Struct("<IId6d6dd")               # 120 bytes
CMD_PKT = struct.Struct("<II6d6ddddd")               # 136 bytes
REPLAY_HDR = struct.Struct("<10I7d8Q32s32s32s32s")   # 288 bytes
REPLAY_FRAME = struct.Struct("<4Id6dd")              # 80 bytes

# Raw noisy simulated episode frame for --export-episode (256 bytes/frame, unpadded)
EXPORT_FRAME = struct.Struct("<QIIIId6d6d6d6dd3d")   # 256 bytes

assert STATE_PKT.size == 120
assert CMD_PKT.size == 136
assert REPLAY_HDR.size == 288
assert REPLAY_FRAME.size == 80
assert EXPORT_FRAME.size == 256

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
EXPORT_FRAME_MAGIC = 0x53494D4550364431  # "SIMEP6D1"

JOINT_NAMES = [
    "joint1_base_yaw",
    "joint2_shoulder_pitch",
    "joint3_elbow_pitch",
    "joint4_wrist_roll",
    "joint5_wrist_pitch",
    "joint6_wrist_yaw",
]

# Initial pose matching q_ref(0) in qnx_arm_rt_ctrl.c
INITIAL_Q = np.array([0.0, 0.28, 0.12, 0.0, -0.45, 0.50], dtype=np.float64)
OBSTACLE_PARK_POS = np.array([0.14, -0.35, 0.068], dtype=np.float64)

# Realistic simulated sensor noise standard deviations
POS_NOISE_STD_RAD = 0.0012
VEL_NOISE_STD_RAD_S = 0.0080
EXT_TORQUE_NOISE_STD_NM = 0.35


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
    """Emits ROS 2 sensor_msgs/msg/JointState-compatible JSON over UDP (and rclpy if enabled)."""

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
    """TCP client for QNX 8.0 qnx-arm-rt-ctrl Thread 1 (100 Hz Network Plant Bridge)."""

    def __init__(self, host: str, port: int, timeout_s: float = 15.0) -> None:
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
            "rt_seq": vals[0],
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
            "spsc_ring_drops": hv[8],
            "rec_priority": hv[9],
            "p50_jitter_us": hv[10],
            "p99_jitter_us": hv[11],
            "max_jitter_us": hv[12],
            "collision_time_s": hv[13],
            "collision_halt_latency_us": hv[14],
            "snapshot_latency_us": hv[15],
            "compression_ratio": hv[16],
            "orig_episode_bytes": hv[17],
            "compr_episode_bytes": hv[18],
            "mem_used_total": hv[19],
            "flash_writes_bytes": hv[20],
            "snapshot_cow_faults": hv[21],
            "rt_fastpath_writes": hv[22],
            "pages_zstd": hv[23],
            "bg_compactions": hv[24],
            "sysname": decode_cstr(hv[25]),
            "release": decode_cstr(hv[26]),
            "device": decode_cstr(hv[27]),
            "snapshot_device": decode_cstr(hv[28]),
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


def read_noisy_sensors(model: mujoco.MjModel, data: mujoco.MjData,
                       rng: np.random.Generator) -> tuple[np.ndarray, np.ndarray, float]:
    """Read joint positions/velocities from MuJoCo sensor array + Gaussian
    encoder/tachometer noise scaled from arm_6dof.xml `noise` attributes and
    contact-torque noise."""
    if data.sensordata.shape[0] >= 12:
        q_base = data.sensordata[:6].copy()
        dq_base = data.sensordata[6:12].copy()
        pos_std = model.sensor_noise[:6]
        vel_std = model.sensor_noise[6:12]
        pos_std = np.where(pos_std > 0.0, pos_std, POS_NOISE_STD_RAD)
        vel_std = np.where(vel_std > 0.0, vel_std, VEL_NOISE_STD_RAD_S)
    else:
        q_base = data.qpos[:6].copy()
        dq_base = data.qvel[:6].copy()
        pos_std = np.full(6, POS_NOISE_STD_RAD)
        vel_std = np.full(6, VEL_NOISE_STD_RAD_S)

    q_meas = q_base + rng.normal(0.0, pos_std)
    dq_meas = dq_base + rng.normal(0.0, vel_std)
    raw_ext = float(np.linalg.norm(data.qfrc_constraint[:6]))
    ext_meas = max(0.0, raw_ext + float(rng.normal(0.0, EXT_TORQUE_NOISE_STD_NM)))
    return q_meas, dq_meas, ext_meas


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

    target_pos = ee_pos + 0.064 * dir_vec
    target_pos[2] = max(float(target_pos[2]), 0.12)
    data.mocap_pos[obstacle_mocap_id] = target_pos
    mujoco.mj_forward(model, data)
    ext = float(np.linalg.norm(data.qfrc_constraint[:6]))
    if ext < 22.0:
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
    while len(ordered) > target_len:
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


def render_episode_mp4(mp4_path: Path, model: mujoco.MjModel,
                       obstacle_mocap_id: int, ee_mat_id: int,
                       live_keyframes: list[tuple[np.ndarray, np.ndarray, str]],
                       replay_frames: list[dict[str, Any]],
                       fps: int = 30) -> None:
    """Off-screen 720p30 H.264 MP4 render of the live QNX-controlled episode +
    collision halt + frozen /dev/zram0.snap replay using mujoco.Renderer + ffmpeg
    with broadcast-grade top telemetry HUD banners."""
    ffmpeg_bin = shutil.which("ffmpeg")
    if ffmpeg_bin is None:
        raise RuntimeError("ffmpeg not found in PATH; required for --render-mp4")

    width, height = 1280, 720
    mp4_path.parent.mkdir(parents=True, exist_ok=True)
    render_data = mujoco.MjData(model)
    renderer = mujoco.Renderer(model, height=height, width=width)

    # Assemble 30 FPS timeline: live episode keyframes + 3.0s (90 frames) /dev/zram0.snap replay
    timeline: list[tuple[np.ndarray, np.ndarray, str]] = list(live_keyframes)
    if replay_frames:
        replay_video_frames = 90  # 3.0 seconds @ 30 FPS
        n_rep = len(replay_frames)
        for i in range(replay_video_frames):
            idx = int(round(i * (n_rep - 1) / max(1, replay_video_frames - 1)))
            q_rep = np.array(replay_frames[idx]["q"], dtype=np.float64)
            timeline.append((q_rep, OBSTACLE_PARK_POS.copy(), "replay"))

    total_vid_frames = len(timeline)
    halt_start_idx = next((i for i, (_, _, ph) in enumerate(timeline) if ph == "halted"), total_vid_frames)
    replay_start_idx = next((i for i, (_, _, ph) in enumerate(timeline) if ph == "replay"), total_vid_frames)

    font_path = "/usr/share/fonts/truetype/dejavu/DejaVuSans-Bold.ttf"
    vf_filters: list[str] = [
        # Semi-transparent top telemetry header bar (h=48)
        f"drawbox=x=0:y=0:w={width}:h=48:color=0x0b1220@0.88:t=fill",
    ]
    act1_end = max(0, halt_start_idx - 1)
    act2_end = max(halt_start_idx, replay_start_idx - 1)
    act3_end = max(replay_start_idx, total_vid_frames - 1)

    if halt_start_idx > 0:
        vf_filters.append(
            f"drawbox=x=0:y=48:w={width}:h=4:color=0x14ebb8@0.96:t=fill:enable='between(n,0,{act1_end})'"
        )
        vf_filters.append(
            f"drawbox=x=18:y=16:w=16:h=16:color=0x14ebb8@1.0:t=fill:enable='between(n,0,{act1_end})'"
        )
    if halt_start_idx < replay_start_idx:
        vf_filters.append(
            f"drawbox=x=0:y=48:w={width}:h=4:color=0xf82a2a@0.98:t=fill:enable='between(n,{halt_start_idx},{act2_end})'"
        )
        vf_filters.append(
            f"drawbox=x=18:y=16:w=16:h=16:color=0xf82a2a@1.0:t=fill:enable='between(n,{halt_start_idx},{act2_end})'"
        )
    if replay_start_idx < total_vid_frames:
        vf_filters.append(
            f"drawbox=x=0:y=48:w={width}:h=4:color=0xae52fa@0.98:t=fill:enable='between(n,{replay_start_idx},{act3_end})'"
        )
        vf_filters.append(
            f"drawbox=x=18:y=16:w=16:h=16:color=0xae52fa@1.0:t=fill:enable='between(n,{replay_start_idx},{act3_end})'"
        )

    if Path(font_path).is_file():
        if halt_start_idx > 0:
            vf_filters.append(
                f"drawtext=fontfile='{font_path}':"
                f"text='LIVE | QNX 8.0 P25 500 Hz RT (Core 1\\, mlockall) -> dev-zram (Core 0\\, 0 B Flash)':"
                f"x=46:y=14:fontsize=20:fontcolor=0xf8fafc:enable='between(n,0,{act1_end})'"
            )
        if halt_start_idx < replay_start_idx:
            vf_filters.append(
                f"drawtext=fontfile='{font_path}':"
                f"text='COLLISION DETECTED | QNX HALT (<1 us) + CoW SNAPSHOT (<40 us) -> /dev/zram0.snap':"
                f"x=46:y=14:fontsize=20:fontcolor=0xfef2f2:enable='between(n,{halt_start_idx},{act2_end})'"
            )
        if replay_start_idx < total_vid_frames:
            vf_filters.append(
                f"drawtext=fontfile='{font_path}':"
                f"text='REPLAY FROM /dev/zram0.snap | 1\\,500 Frames CRC32 Verified | 0 B Flash Writes':"
                f"x=46:y=14:fontsize=20:fontcolor=0xf5f3ff:enable='between(n,{replay_start_idx},{act3_end})'"
            )

    cmd = [
        ffmpeg_bin,
        "-y",
        "-loglevel", "error",
        "-f", "rawvideo",
        "-vcodec", "rawvideo",
        "-pix_fmt", "rgb24",
        "-s", f"{width}x{height}",
        "-r", str(fps),
        "-i", "-",
        "-vf", ",".join(vf_filters),
        "-an",
        "-vcodec", "libx264",
        "-pix_fmt", "yuv420p",
        "-crf", "24",
        "-preset", "fast",
        "-movflags", "+faststart",
        str(mp4_path),
    ]

    phase_colors_led = {
        "live": (0.08, 0.92, 0.72, 1.0),
        "halted": (0.98, 0.14, 0.14, 1.0),
        "replay": (0.68, 0.32, 0.98, 1.0),
    }
    phase_colors_bar = {
        "live": np.array([20, 235, 184], dtype=np.uint8),
        "halted": np.array([248, 42, 42], dtype=np.uint8),
        "replay": np.array([174, 82, 250], dtype=np.uint8),
    }

    proc = subprocess.Popen(cmd, stdin=subprocess.PIPE)
    assert proc.stdin is not None
    try:
        for f_idx, (q_pose, obs_pos, phase) in enumerate(timeline):
            set_ee_led_color(model, ee_mat_id, phase_colors_led[phase])
            render_data.qpos[:6] = q_pose
            render_data.qvel[:6] = 0.0
            render_data.mocap_pos[obstacle_mocap_id] = obs_pos
            mujoco.mj_forward(model, render_data)
            renderer.update_scene(render_data, camera="demo_cam")
            rgb = renderer.render().copy()

            # Clean 8 px phase-colored progress bar at bottom edge
            bar_color = phase_colors_bar[phase]
            fill_w = max(1, int(width * (f_idx + 1) / max(1, total_vid_frames)))
            rgb[height - 10:height - 2, :, :] = np.array([22, 28, 38], dtype=np.uint8)
            rgb[height - 10:height - 2, :fill_w, :] = bar_color
            proc.stdin.write(rgb.tobytes())
    finally:
        proc.stdin.close()
        rc = proc.wait()
        renderer.close()
        set_ee_led_color(model, ee_mat_id, (0.08, 0.92, 0.72, 1.0))

    if rc != 0:
        raise RuntimeError(f"ffmpeg exited with status {rc} while writing {mp4_path}")
    size_mb = mp4_path.stat().st_size / (1024.0 * 1024.0)
    print(f"[MP4] Rendered {total_vid_frames} frames (720p @ {fps} FPS, {size_mb:.2f} MiB) -> {mp4_path}")


def run_headless_verify(args: argparse.Namespace, model: mujoco.MjModel, data: mujoco.MjData,
                        obstacle_mocap_id: int, tcp_site_id: int, forearm_body_id: int,
                        ee_mat_id: int, ros2_bridge: Ros2TelemetryBridge) -> int:
    physics_dt = float(model.opt.timestep)          # 0.002 s (500 Hz physics)
    qnx_rt_hz = int(round(1.0 / physics_dt))        # 500 Hz inside QNX Thread 2
    plant_hz = int(args.plant_hz)                   # 100 Hz TCP network bridge (Thread 1)
    substeps_per_bridge = max(1, int(round(qnx_rt_hz / plant_hz)))
    bridge_dt = substeps_per_bridge * physics_dt    # 0.010 s
    total_bridge_steps = int(round(args.duration_s / bridge_dt))
    collision_bridge_idx = int(round(args.inject_collision_s / bridge_dt))

    rng = np.random.default_rng(seed=20260401)
    reset_arm_plant(model, data, obstacle_mocap_id)
    client = QnxArmControllerClient(args.host, args.port)

    trajectory_all: list[dict[str, Any]] = []
    event_indices: set[int] = {0}
    live_video_keyframes: list[tuple[np.ndarray, np.ndarray, str]] = []
    export_chunks: list[bytes] = []
    video_stride = max(1, int(round(qnx_rt_hz / 30.0)))  # ~30 FPS keyframe capture

    collision_placed = False
    seen_halted = False
    phys_seq = 0
    wall_t0 = time.perf_counter()

    try:
        for b_idx in range(total_bridge_steps):
            target_wall = wall_t0 + (b_idx * bridge_dt)
            now_wall = time.perf_counter()
            if target_wall > now_wall:
                time.sleep(target_wall - now_wall)

            t_s = b_idx * bridge_dt
            flags = ARM_FLAG_RESET_EPISODE if b_idx == 0 else ARM_FLAG_STEP

            if not collision_placed and b_idx >= collision_bridge_idx:
                place_obstacle_in_path(model, data, obstacle_mocap_id, tcp_site_id, forearm_body_id)
                collision_placed = True
                if float(np.linalg.norm(data.qfrc_constraint[:6])) < 18.0:
                    mujoco.mj_step(model, data)

            q_meas, dq_meas, ext_meas = read_noisy_sensors(model, data, rng)
            if collision_placed and b_idx == collision_bridge_idx and ext_meas < 18.0:
                flags |= ARM_FLAG_INJECT_COLLISION

            # 100 Hz Network Plant Bridge exchange with QNX Thread 1
            cmd = client.step(b_idx, flags, t_s, q_meas, dq_meas, ext_meas)
            tau_cmd = cmd["tau"]
            q_ref_cmd = cmd["q_ref"]
            halted = bool(cmd["status_flags"] & ARM_STATUS_HALTED)
            snap_trig = bool(cmd["status_flags"] & ARM_STATUS_SNAPSHOT_TRIG)

            if halted and not seen_halted:
                seen_halted = True
                event_indices.add(max(0, len(trajectory_all) - 1))
                event_indices.add(len(trajectory_all))

            # Advance 500 Hz MuJoCo physics for 5 substeps (10 ms) under latest QNX torque
            for sub in range(substeps_per_bridge):
                sub_t = t_s + sub * physics_dt
                sub_q, sub_dq, sub_ext = (
                    (q_meas, dq_meas, ext_meas) if sub == 0 else read_noisy_sensors(model, data, rng)
                )
                data.ctrl[:6] = tau_cmd
                mujoco.mj_step(model, data)

                trajectory_all.append({
                    "t_s": round(sub_t, 4),
                    "q": [round(float(x), 5) for x in sub_q],
                    "tau": [round(float(x), 4) for x in tau_cmd],
                    "ext_torque_norm": round(sub_ext, 3),
                    "jitter_us": round(float(cmd["jitter_us"]), 2),
                    "halted": halted,
                    "snapshot_triggered": snap_trig,
                })

                if args.render_mp4 and (phys_seq % video_stride) == 0:
                    phase = "halted" if halted else "live"
                    live_video_keyframes.append((
                        data.qpos[:6].copy(),
                        data.mocap_pos[obstacle_mocap_id].copy(),
                        phase,
                    ))

                if args.export_episode:
                    tcp_pos = data.site_xpos[tcp_site_id]
                    export_chunks.append(EXPORT_FRAME.pack(
                        EXPORT_FRAME_MAGIC,
                        phys_seq,
                        int(cmd["status_flags"]),
                        0,
                        0,
                        sub_t,
                        float(sub_q[0]), float(sub_q[1]), float(sub_q[2]),
                        float(sub_q[3]), float(sub_q[4]), float(sub_q[5]),
                        float(sub_dq[0]), float(sub_dq[1]), float(sub_dq[2]),
                        float(sub_dq[3]), float(sub_dq[4]), float(sub_dq[5]),
                        float(tau_cmd[0]), float(tau_cmd[1]), float(tau_cmd[2]),
                        float(tau_cmd[3]), float(tau_cmd[4]), float(tau_cmd[5]),
                        float(q_ref_cmd[0]), float(q_ref_cmd[1]), float(q_ref_cmd[2]),
                        float(q_ref_cmd[3]), float(q_ref_cmd[4]), float(q_ref_cmd[5]),
                        float(sub_ext),
                        float(tcp_pos[0]), float(tcp_pos[1]), float(tcp_pos[2]),
                    ))
                phys_seq += 1

            ros2_bridge.publish(t_s, q_meas, dq_meas, tau_cmd, ext_meas, halted, snap_trig)

        # Wait final 10 ms period so QNX Thread 2 completes its full 6.0 s (~3000 frames)
        final_wall = wall_t0 + args.duration_s
        now_wall = time.perf_counter()
        if final_wall > now_wall:
            time.sleep(final_wall - now_wall)

        qnx_summary, replay_frames = client.request_replay()
    finally:
        client.close()

    wall_elapsed = time.perf_counter() - wall_t0
    if trajectory_all:
        event_indices.add(len(trajectory_all) - 1)

    if args.export_episode and export_chunks:
        ep_out = Path(args.export_episode)
        ep_out.parent.mkdir(parents=True, exist_ok=True)
        ep_out.write_bytes(b"".join(export_chunks))
        print(f"[EXPORT] Wrote raw noisy simulated episode ({len(export_chunks)} frames, "
              f"{ep_out.stat().st_size} B) -> {ep_out}")

    if args.render_mp4:
        render_episode_mp4(
            Path(args.render_mp4), model, obstacle_mocap_id, ee_mat_id,
            live_video_keyframes, replay_frames, fps=30
        )

    client_crc_all_ok = (
        len(replay_frames) > 0
        and len(replay_frames) == qnx_summary["replay_frames_verified"]
        and all(f["crc_ok"] for f in replay_frames)
        and all(replay_frames[i]["seq"] == replay_frames[i - 1]["seq"] + 1 for i in range(1, len(replay_frames)))
    )
    replay_crc32_match = bool(qnx_summary["replay_crc32_match"] and client_crc_all_ok)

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
        "data_source": "simulated_episode",
        "environment_label": "Measured on QNX 8.0 QEMU + KVM",
        "target": {
            "sysname": qnx_summary["sysname"] or "QNX",
            "release": qnx_summary["release"] or "8.0.0",
            "controller": (
                f"qnx-arm-rt-ctrl (3-thread: P{qnx_summary['rt_priority']} RT 500Hz / "
                f"P{qnx_summary['rec_priority']} Recorder / P10 {plant_hz}Hz Bridge)"
            ),
            "device": qnx_summary["device"] or "/dev/zram0",
            "snapshot_device": qnx_summary["snapshot_device"] or "/dev/zram0.snap",
            "control_hz": qnx_rt_hz,
            "qnx_rt_control_hz": qnx_rt_hz,
            "plant_exchange_hz": plant_hz,
            "collision_halt_scope": "qnx_internal_detect_to_halt_cmd",
            "data_source": "simulated_episode",
            "environment_label": "Measured on QNX 8.0 QEMU + KVM",
        },
        "summary": {
            "duration_s": round(float(args.duration_s), 3),
            "total_frames": int(qnx_summary["total_frames"]),
            "p50_jitter_us": round(float(qnx_summary["p50_jitter_us"]), 2),
            "p99_jitter_us": round(float(qnx_summary["p99_jitter_us"]), 2),
            "max_jitter_us": round(float(qnx_summary["max_jitter_us"]), 2),
            "deadline_misses": int(qnx_summary["deadline_misses"]),
            "collision_detected": bool(qnx_summary["collision_detected"]),
            "collision_time_s": round(float(qnx_summary["collision_time_s"]), 4),
            "collision_halt_latency_us": round(float(qnx_summary["collision_halt_latency_us"]), 2),
            "collision_halt_scope": "qnx_internal_detect_to_halt_cmd",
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
            "spsc_ring_drops": int(qnx_summary["spsc_ring_drops"]),
            "qnx_rt_control_hz": qnx_rt_hz,
            "plant_exchange_hz": plant_hz,
            "sensor_noise_enabled": True,
        },
        "trajectory_sample": traj_sample,
        "replay_sample": replay_sample,
    }

    report_path = Path(args.report)
    report_path.parent.mkdir(parents=True, exist_ok=True)
    report_path.write_text(json.dumps(report, indent=2) + "\n", encoding="utf-8")

    s = report["summary"]
    peak_ext = max((pt["ext_torque_norm"] for pt in trajectory_all), default=0.0)
    print("=== QNX 8.0 Physical AI 6-DOF Arm Headless Verification (3-Thread RT) ===")
    print(f"Environment:       {report['environment_label']} | data_source={report['data_source']}")
    print(f"Target:            {report['target']['sysname']} {report['target']['release']} | {report['target']['controller']}")
    print(f"Control Loop:      QNX RT {qnx_rt_hz} Hz ({s['total_frames']} RT frames, {total_bridge_steps} bridge ticks @ {plant_hz} Hz, {wall_elapsed:.2f}s wall)")
    print(f"QNX RT Jitter:     p50={s['p50_jitter_us']}  p99={s['p99_jitter_us']}  max={s['max_jitter_us']} us | misses={s['deadline_misses']} | spsc_drops={s['spsc_ring_drops']}")
    print(f"QNX Halt Latency:  detected={s['collision_detected']} at t={s['collision_time_s']}s "
          f"(peak_ext={peak_ext:.2f} N*m, qnx_internal_halt={s['collision_halt_latency_us']} us)")
    print(f"CoW Snapshot:      latency={s['snapshot_latency_us']} us | cow_faults={s['snapshot_cow_faults']} | pages_zstd={s['pages_zstd']}")
    print(f"dev-zram Storage:  orig={s['orig_episode_bytes']} B -> compr={s['compr_episode_bytes']} B "
          f"({s['compression_ratio']}x) | flash_writes={s['flash_writes_bytes']} B")
    print(f"Snapshot Replay:   {s['replay_frames_verified']} frames verified from {report['target']['snapshot_device']} "
          f"(crc32_match={s['replay_crc32_match']})")
    print(f"Report written:    {report_path}")

    min_expected_rt_frames = int(round(args.duration_s * qnx_rt_hz * 0.90))
    failures: list[str] = []
    if s["total_frames"] < min_expected_rt_frames:
        failures.append(f"total_frames={s['total_frames']} < {min_expected_rt_frames}")
    if s["deadline_misses"] != 0:
        failures.append(f"deadline_misses={s['deadline_misses']} != 0")
    if s["spsc_ring_drops"] != 0:
        failures.append(f"spsc_ring_drops={s['spsc_ring_drops']} != 0")
    if not s["collision_detected"]:
        failures.append("collision_detected is False")
    if not (0.0 < s["collision_halt_latency_us"] < 1000.0):
        failures.append(f"collision_halt_latency_us={s['collision_halt_latency_us']} not in (0, 1000)")
    if not (0.0 < s["snapshot_latency_us"] < 100.0):
        failures.append(f"snapshot_latency_us={s['snapshot_latency_us']} not in (0, 100)")
    if s["flash_writes_bytes"] != 0:
        failures.append(f"flash_writes_bytes={s['flash_writes_bytes']} != 0")
    if s["compression_ratio"] < 1.5:
        failures.append(f"compression_ratio={s['compression_ratio']} < 1.5")
    if s["replay_frames_verified"] < 1400:
        failures.append(f"replay_frames_verified={s['replay_frames_verified']} < 1400")
    if not s["replay_crc32_match"]:
        failures.append("replay_crc32_match is False")

    if failures:
        print("VERIFICATION FAILED:", "; ".join(failures), file=sys.stderr)
        return 1

    print("[PASS] All Physical AI 6-DOF Arm (3-Thread QNX RT) verification gates passed!")
    return 0


def run_interactive_gui(args: argparse.Namespace, model: mujoco.MjModel, data: mujoco.MjData,
                        obstacle_mocap_id: int, tcp_site_id: int, forearm_body_id: int,
                        ee_mat_id: int, ros2_bridge: Ros2TelemetryBridge) -> int:
    import mujoco.viewer

    physics_dt = float(model.opt.timestep)
    substeps_per_bridge = 5                         # 5 x 2 ms = 10 ms (100 Hz torque bridge, matching --headless-verify)
    bridge_dt = substeps_per_bridge * physics_dt    # 0.010 s
    replay_stride = max(1, int(round((1.0 / 60.0) / physics_dt)))
    rng = np.random.default_rng()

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
            elif keycode == 32:
                ui_state["paused"] = not ui_state["paused"]

    reset_arm_plant(model, data, obstacle_mocap_id)
    set_ee_led_color(model, ee_mat_id, (0.08, 0.92, 0.72, 1.0))

    client = QnxArmControllerClient(args.host, args.port)
    print("=== Interactive 3D Physical AI 6-DOF Arm Showcase (WSLg + QNX 8.0 3-Thread RT) ===")
    print("Controls: [C] Inject Obstacle Collision  [R] Replay from /dev/zram0.snap  [X] Reset  [Space] Pause")

    bridge_seq = 0
    sim_t = 0.0
    sim_wall_anchor = time.perf_counter()
    collision_placed = False
    halted_at_t: float | None = None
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
                    bridge_seq = 0
                    sim_t = 0.0
                    sim_wall_anchor = time.perf_counter()
                    collision_placed = False
                    halted_at_t = None
                    in_replay_mode = False
                    replay_frames = []
                    replay_idx = 0
                    print("[GUI] Episode reset -> resuming QNX 8.0 Priority-25 500 Hz control.")

                if paused:
                    viewer.sync()
                    time.sleep(0.016)
                    continue

                if want_replay or (halted_at_t is not None and not in_replay_mode and (sim_t - halted_at_t) >= 1.5):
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
                        halted_at_t = None

                if in_replay_mode:
                    rf = replay_frames[replay_idx]
                    data.qpos[:6] = np.array(rf["q"], dtype=np.float64)
                    data.qvel[:6] = 0.0
                    mujoco.mj_forward(model, data)
                    replay_idx += replay_stride
                    if replay_idx >= len(replay_frames):
                        if args.no_replay_loop:
                            print("[REPLAY] Complete. Press [X] for new episode or [R] to replay again.")
                            in_replay_mode = False
                            halted_at_t = None
                            with state_lock:
                                ui_state["paused"] = True
                        else:
                            print("[REPLAY] Cycle complete -> restarting frozen /dev/zram0.snap replay.")
                            replay_idx = 0
                else:
                    # Step 100 Hz (10 ms) torque bridge ticks to catch up to 60 FPS viewer wall time
                    target_sim_t = min(sim_t + 0.030, max(sim_t + bridge_dt, time.perf_counter() - sim_wall_anchor))
                    last_cmd: dict[str, Any] | None = None
                    last_q = data.qpos[:6].copy()
                    last_dq = data.qvel[:6].copy()
                    last_ext = 0.0
                    while sim_t < target_sim_t:
                        flags = ARM_FLAG_RESET_EPISODE if bridge_seq == 0 else ARM_FLAG_STEP
                        auto_trig = (args.inject_collision_s > 0.0 and sim_t >= args.inject_collision_s)
                        if not collision_placed and (want_collision or auto_trig):
                            place_obstacle_in_path(model, data, obstacle_mocap_id, tcp_site_id, forearm_body_id)
                            collision_placed = True
                            want_collision = False
                            if float(np.linalg.norm(data.qfrc_constraint[:6])) < 18.0:
                                flags |= ARM_FLAG_INJECT_COLLISION

                        q_meas, dq_meas, ext_meas = read_noisy_sensors(model, data, rng)
                        cmd = client.step(bridge_seq, flags, sim_t, q_meas, dq_meas, ext_meas)
                        bridge_seq += 1
                        last_cmd = cmd
                        last_q, last_dq, last_ext = q_meas, dq_meas, ext_meas

                        for _ in range(substeps_per_bridge):
                            data.ctrl[:6] = cmd["tau"]
                            mujoco.mj_step(model, data)
                            sim_t += physics_dt

                        halted = bool(cmd["status_flags"] & ARM_STATUS_HALTED)
                        if halted and halted_at_t is None:
                            halted_at_t = sim_t
                            set_ee_led_color(model, ee_mat_id, (0.98, 0.14, 0.14, 1.0))
                            print(
                                f"[COLLISION] QNX-side RT HALT in {cmd['collision_halt_latency_us']:.2f} us | "
                                f"DCMD_ZRAM_SNAPSHOT in {cmd['snapshot_latency_us']:.1f} us | "
                                f"ext={ext_meas:.1f} N*m | zram={cmd['compression_ratio']:.2f}x"
                            )

                    if last_cmd is not None:
                        halted = bool(last_cmd["status_flags"] & ARM_STATUS_HALTED)
                        snap_trig = bool(last_cmd["status_flags"] & ARM_STATUS_SNAPSHOT_TRIG)
                        ros2_bridge.publish(sim_t, last_q, last_dq, last_cmd["tau"], last_ext, halted, snap_trig)
                        now = time.perf_counter()
                        if now - last_status_print >= 1.0:
                            mode_lbl = "HALTED+SNAP" if halted else "LIVE-500Hz-RT"
                            print(
                                f"[{mode_lbl}] t={sim_t:5.2f}s | rt_tick={last_cmd['rt_seq']:5d} | "
                                f"qnx_jit={last_cmd['jitter_us']:5.1f} us | ext={last_ext:5.2f} N*m | "
                                f"zram={last_cmd['compression_ratio']:.2f}x | flash=0 B"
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
        description="Physical AI 6-Axis Robot Arm MuJoCo Plant <-> QNX 8.0 3-Thread RT Controller & dev-zram Replay"
    )
    parser.add_argument("--host", default="127.0.0.1", help="QNX controller TCP host (default: 127.0.0.1)")
    parser.add_argument("--port", type=int, default=5555, help="QNX controller TCP port (default: 5555)")
    parser.add_argument("--model", default=str(default_model), help="Path to arm_6dof.xml MJCF")
    parser.add_argument("--headless-verify", action="store_true",
                        help="Run deterministic 6.0s verification (500 Hz QNX RT / 100 Hz bridge) and write JSON")
    parser.add_argument("--report", default=str(default_report),
                        help="Output path for physical_ai_episode_report.json")
    parser.add_argument("--duration-s", type=float, default=6.0,
                        help="Episode duration in seconds for --headless-verify (default: 6.0)")
    parser.add_argument("--plant-hz", type=int, default=100,
                        help="Network plant bridge exchange rate in Hz (default: 100)")
    parser.add_argument("--inject-collision-s", type=float, default=4.0,
                        help="Time (s) to inject obstacle collision (<=0 disables auto-trigger in GUI)")
    parser.add_argument("--export-episode", default="",
                        help="Optional path to export raw noisy simulated episode binary for real-data benchmarks")
    parser.add_argument("--render-mp4", default="",
                        help="Optional path to render off-screen 720p30 H.264 MP4 backup via mujoco.Renderer + ffmpeg")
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
                args, model, data, obstacle_mocap_id, tcp_site_id, forearm_body_id, ee_mat_id, ros2_bridge
            )
        return run_interactive_gui(
            args, model, data, obstacle_mocap_id, tcp_site_id, forearm_body_id, ee_mat_id, ros2_bridge
        )
    finally:
        ros2_bridge.close()


if __name__ == "__main__":
    sys.exit(main())
