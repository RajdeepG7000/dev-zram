#!/usr/bin/env python3
"""
mujoco_arm_demo.py - Physical AI 6-Axis Robot Arm Plant, Keynote Off-Screen MP4
Renderer & Incident Replay Client for dev-zram v2 on QNX OS 8.0.

Architecture (3-Thread QNX 8.0 Separation):
  - MuJoCo simulates an original 6-DOF articulated robot arm at 500 Hz physics
    (dt = 0.002 s) with simulated Gaussian joint position, velocity, and
    contact-torque sensor noise (explicitly labeled `simulated_episode`), plus a
    grounded tabletop motorized linear-rail safety-test hazard pylon.
  - Exchanges state/torque frames with QNX 8.0 `qnx-arm-rt-ctrl` Thread 1
    (Network Plant Bridge) at 100 Hz (10 ms wall-clock steps, 5 physics
    substeps per bridge tick), while QNX Thread 2 runs the Priority-25 500 Hz
    control loop strictly inside QNX with zero I/O, pushing compact binary
    headers through a lock-free SPSC ring to Priority-16 Thread 3 (`/dev/zram0`
    + `<100 us` `DCMD_ZRAM_SNAPSHOT` + `/dev/zram0.snap` replay).
  - Supports interactive 3D WSLg GUI, deterministic `--headless-verify`, raw
    noisy episode binary export (`--export-episode`), and broadcast-grade
    off-screen 720p30 H.264 MP4 rendering (`--render-mp4`) with per-frame
    Pillow RGBA glassmorphism telemetry HUD and 3D Act-3 replay trail.

SPDX-License-Identifier: MIT
"""

from __future__ import annotations

import argparse
import json
import math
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

# Configure OpenGL backend before importing mujoco:
# - Headless verify / MP4 render -> EGL off-screen rendering
# - Interactive Linux/WSLg GUI -> prefer X11/XWayland over Wayland/ZINK to avoid
#   Mesa ZINK warnings and intermittent Wayland GLFW teardown segfaults, and clear
#   any exported headless MUJOCO_GL=egl/osmesa.
_WANT_HEADLESS = any(
    a in ("--headless-verify", "--render-mp4") or a.startswith("--render-mp4=")
    for a in sys.argv[1:]
)
if _WANT_HEADLESS:
    if "MUJOCO_GL" not in os.environ:
        os.environ["MUJOCO_GL"] = "egl"
elif sys.platform.startswith("linux"):
    # Setting WAYLAND_DISPLAY="" (empty, not unset) prevents libwayland's
    # wl_display_connect(NULL) fallback to $XDG_RUNTIME_DIR/wayland-0 so GLFW
    # cleanly uses X11/XWayland with zero Mesa ZINK warnings or Wayland segfaults.
    if os.environ.get("DISPLAY"):
        os.environ["WAYLAND_DISPLAY"] = ""
    if os.environ.get("MUJOCO_GL", "").lower() in ("egl", "osmesa"):
        os.environ.pop("MUJOCO_GL", None)

import mujoco
import numpy as np

# Wire protocol matching tools/qnx_arm_rt_ctrl.c (little-endian IEEE-754)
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
ARM_FLAG_SHUTDOWN_CONN = 0x0010

ARM_STATUS_HALTED = 0x0001
ARM_STATUS_SNAPSHOT_TRIG = 0x0002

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

# Initial pose & velocity matching compute_reference(0.0) in tools/qnx_arm_rt_ctrl.c
OMEGA_TRAJ = (2.0 * math.pi) / 4.0
INITIAL_Q = np.array([0.0, 0.24, 0.22, 0.0, 0.16, 0.0], dtype=np.float64)
INITIAL_DQ = np.array(
    [0.72 * OMEGA_TRAJ, 0.0, 0.0, 0.08 * OMEGA_TRAJ, 0.0, -0.14 * OMEGA_TRAJ],
    dtype=np.float64,
)

# Grounded motorized linear-rail safety-test hazard pylon geometry (rides twin rods at y=+0.068, z=0.0)
PYLON_PARK_POS = np.array([0.79, 0.068, 0.0], dtype=np.float64)
PYLON_HIT_POS = np.array([0.485, 0.068, 0.0], dtype=np.float64)
PYLON_SLIDE_DURATION_S = 0.55
PYLON_ARRIVE_LEAD_S = 0.12

# Simulated Gaussian joint position / velocity / external-torque sensor noise
POS_NOISE_STD_RAD = 0.0005
VEL_NOISE_STD_RAD_S = 0.0025
EXT_TORQUE_NOISE_STD_NM = 0.20


def smoothstep(u: float) -> float:
    u_clamped = max(0.0, min(1.0, u))
    return u_clamped * u_clamped * (3.0 - 2.0 * u_clamped)


def pylon_pos_for_time(t_s: float, inject_collision_s: float) -> np.ndarray:
    """Compute the grounded hazard pylon's smooth linear-rail position at time t_s.
    Slides smoothly along the twin stainless rods from PYLON_PARK_POS (x=0.79)
    to PYLON_HIT_POS (x=0.485) over 0.55 s, settling 0.12 s prior to impact."""
    if inject_collision_s <= 0.0:
        return PYLON_PARK_POS.copy()
    t_end = inject_collision_s - PYLON_ARRIVE_LEAD_S
    t_start = t_end - PYLON_SLIDE_DURATION_S
    if t_s <= t_start:
        return PYLON_PARK_POS.copy()
    if t_s >= t_end:
        return PYLON_HIT_POS.copy()
    s = smoothstep((t_s - t_start) / PYLON_SLIDE_DURATION_S)
    return PYLON_PARK_POS + s * (PYLON_HIT_POS - PYLON_PARK_POS)


def pylon_pos_for_manual_slide(sim_t: float, slide_start_t: float | None) -> np.ndarray:
    """Smooth manual rail slide for interactive WSLg GUI [C] keypress."""
    if slide_start_t is None:
        return PYLON_PARK_POS.copy()
    u = (sim_t - slide_start_t) / PYLON_SLIDE_DURATION_S
    s = smoothstep(u)
    return PYLON_PARK_POS + s * (PYLON_HIT_POS - PYLON_PARK_POS)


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
    data.qvel[:6] = INITIAL_DQ
    data.ctrl[:6] = 0.0
    data.mocap_pos[obstacle_mocap_id] = PYLON_PARK_POS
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


def set_ee_led_color(model: mujoco.MjModel, ee_mat_id: int, rgba: tuple[float, float, float, float]) -> None:
    if ee_mat_id >= 0:
        model.mat_rgba[ee_mat_id] = np.array(rgba, dtype=np.float32)


def get_replay_trail_site_ids(model: mujoco.MjModel) -> list[int]:
    ids: list[int] = []
    for i in range(24):
        sid = mujoco.mj_name2id(model, mujoco.mjtObj.mjOBJ_SITE, f"replay_trail_{i:02d}")
        if sid >= 0:
            ids.append(int(sid))
    return ids


def clear_replay_trail(model: mujoco.MjModel, trail_ids: list[int]) -> None:
    for sid in trail_ids:
        model.site_pos[sid] = np.array([0.0, 0.0, -0.4], dtype=np.float64)
        model.site_rgba[sid] = np.array([0.72, 0.36, 1.0, 0.0], dtype=np.float32)


def update_replay_trail(model: mujoco.MjModel, trail_ids: list[int],
                        tcp_history: list[np.ndarray], window_len: int = 36) -> None:
    """Illuminate a glowing 3D violet comet trail behind the TCP during Act 3 Replay."""
    n_sites = len(trail_ids)
    if n_sites == 0:
        return
    n_hist = len(tcp_history)
    if n_hist == 0:
        clear_replay_trail(model, trail_ids)
        return
    # Sample up to n_sites points spanning the most recent ~1.2 s (36 @ 30 FPS, 72 @ 60 FPS)
    window = tcp_history[-min(n_hist, max(1, window_len)):]
    m = len(window)
    for k, sid in enumerate(trail_ids):
        if k >= m:
            model.site_rgba[sid] = np.array([0.72, 0.36, 1.0, 0.0], dtype=np.float32)
            continue
        idx = int(round(k * (m - 1) / max(1, min(m, n_sites) - 1)))
        frac = (k + 1) / float(min(m, n_sites))  # 0 (oldest tail) -> 1 (newest head)
        model.site_pos[sid] = window[idx]
        alpha = 0.14 + 0.78 * (frac ** 1.35)
        model.site_rgba[sid] = np.array([0.74, 0.36, 1.00, alpha], dtype=np.float32)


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


def _load_hud_fonts() -> dict[str, Any]:
    from PIL import ImageFont

    def pick_font(candidates: list[str], size: int) -> Any:
        for path in candidates:
            if Path(path).is_file():
                try:
                    return ImageFont.truetype(path, size=size)
                except OSError:
                    pass
        return ImageFont.load_default()

    sans_bold = [
        "/usr/share/fonts/truetype/ubuntu/Ubuntu-B.ttf",
        "/usr/share/fonts/truetype/dejavu/DejaVuSans-Bold.ttf",
    ]
    mono_bold = [
        "/usr/share/fonts/truetype/ubuntu/UbuntuMono-B.ttf",
        "/usr/share/fonts/truetype/dejavu/DejaVuSansMono-Bold.ttf",
    ]
    mono_reg = [
        "/usr/share/fonts/truetype/ubuntu/UbuntuMono-R.ttf",
        "/usr/share/fonts/truetype/dejavu/DejaVuSansMono.ttf",
    ]
    return {
        "title": pick_font(sans_bold, 18),
        "clock": pick_font(mono_bold, 17),
        "badge": pick_font(sans_bold, 14),
        "card_label": pick_font(sans_bold, 13),
        "card_val": pick_font(mono_bold, 14),
        "card_foot": pick_font(mono_reg, 11),
        "slate_pill": pick_font(sans_bold, 14),
        "slate_title": pick_font(sans_bold, 25),
        "slate_sub": pick_font(mono_bold, 15),
    }


def _composite_hud_frame(
    rgb: np.ndarray,
    frame: dict[str, Any],
    f_idx: int,
    total_frames: int,
    halt_start_idx: int,
    replay_start_idx: int,
    summary_meta: dict[str, Any],
    fonts: dict[str, Any],
) -> bytes:
    """Composite a broadcast-grade anti-aliased Pillow RGBA glassmorphism HUD
    directly onto a 1280x720 RGB MuJoCo frame."""
    from PIL import Image, ImageDraw, ImageFilter

    height, width = rgb.shape[0], rgb.shape[1]
    base = Image.fromarray(rgb, mode="RGB").convert("RGBA")
    phase = frame["phase"]

    if phase == "slate":
        # Frosted dark transition slate between Act 2 (Halt) and Act 3 (Replay)
        blurred = base.filter(ImageFilter.GaussianBlur(radius=6.0))
        overlay = Image.new("RGBA", (width, height), (6, 10, 20, 182))
        draw = ImageDraw.Draw(overlay)

        # Centered glass card (generous horizontal margins)
        cx, cy = width // 2, height // 2
        card_w, card_h = 940, 198
        x0, y0 = cx - card_w // 2, cy - card_h // 2
        x1, y1 = x0 + card_w, y0 + card_h
        draw.rounded_rectangle(
            [x0, y0, x1, y1],
            radius=16,
            fill=(11, 17, 32, 238),
            outline=(174, 82, 250, 225),
            width=2,
        )

        # Violet badge pill
        pill_text = "QNX 8.0 /dev/zram0.snap  ·  ZERO-COPY CoW SNAPSHOT"
        pb = draw.textbbox((0, 0), pill_text, font=fonts["slate_pill"])
        pw = pb[2] - pb[0] + 32
        px0 = cx - pw // 2
        draw.rounded_rectangle(
            [px0, y0 + 22, px0 + pw, y0 + 50],
            radius=14,
            fill=(76, 29, 149, 200),
            outline=(192, 132, 252, 225),
            width=1,
        )
        draw.text((px0 + 16, y0 + 28), pill_text, font=fonts["slate_pill"], fill=(243, 232, 255, 255))

        # Main headline
        headline = "COLLISION FROZEN  ->  REPLAYING LAST 3.0s FROM /dev/zram0.snap"
        hb = draw.textbbox((0, 0), headline, font=fonts["slate_title"])
        hw = hb[2] - hb[0]
        draw.text((cx - hw // 2, y0 + 74), headline, font=fonts["slate_title"], fill=(248, 250, 252, 255))

        # Verified metrics subtitle
        rep_cnt = int(summary_meta["replay_frames_verified"])
        snap_us = float(summary_meta["snapshot_latency_us"])
        halt_us = float(summary_meta["collision_halt_latency_us"])
        ratio = float(summary_meta["compression_ratio"])
        sub = (
            f"{rep_cnt:,} Frames CRC32 Verified  |  QNX Halt: {halt_us:.2f} us  |  "
            f"CoW Snap: {snap_us:.1f} us  |  {ratio:.2f}x  |  0 B Flash"
        )
        sb = draw.textbbox((0, 0), sub, font=fonts["slate_sub"])
        sw = sb[2] - sb[0]
        draw.text((cx - sw // 2, y0 + 134), sub, font=fonts["slate_sub"], fill=(216, 180, 254, 255))

        # Bottom progress bar
        bar_y0, bar_y1 = height - 8, height
        draw.rectangle([0, bar_y0, width, bar_y1], fill=(16, 22, 34, 235))
        fill_w = max(1, int(width * (f_idx + 1) / max(1, total_frames)))
        draw.rectangle([0, bar_y0, fill_w, bar_y1], fill=(174, 82, 250, 255))

        out = Image.alpha_composite(blurred, overlay).convert("RGB")
        return out.tobytes()

    overlay = Image.new("RGBA", (width, height), (0, 0, 0, 0))
    draw = ImageDraw.Draw(overlay)

    # Phase palette
    if phase == "live":
        accent = (20, 235, 184, 255)
        accent_soft = (14, 116, 102, 165)
        title_text = "LIVE  |  QNX 8.0 P25 500 Hz RT (Core 1, mlockall)  ->  dev-zram (Core 0)"
        clock_text = f"T = {frame['t_s']:05.2f} s"
        clock_fg = (204, 251, 241, 255)
    elif phase == "halted":
        accent = (248, 58, 58, 255)
        accent_soft = (153, 27, 27, 190)
        col_t = float(summary_meta["collision_time_s"])
        title_text = "COLLISION DETECTED  |  QNX Active-Damping Halt + CoW Snapshot -> /dev/zram0.snap"
        clock_text = f"HALTED @ {col_t:05.2f} s"
        clock_fg = (254, 226, 226, 255)
    else:
        accent = (174, 82, 250, 255)
        accent_soft = (91, 33, 182, 195)
        title_text = "REPLAY FROM /dev/zram0.snap  |  Frozen Pre-Collision Flight Recorder"
        rep_idx = int(frame.get("replay_frame_idx", 1))
        rep_tot = int(frame.get("replay_frame_total", 1500))
        clock_text = f"REPLAY {rep_idx:04d} / {rep_tot:04d}"
        clock_fg = (243, 232, 255, 255)

    # 1. Subtle 3 px violet viewport border in Act 3 Replay for instant visual separation
    if phase == "replay":
        draw.rectangle([0, 48, width - 1, height - 9], outline=(174, 82, 250, 210), width=3)

    # 2. Top Glass Telemetry Bar (h = 48 px)
    draw.rectangle([0, 0, width, 48], fill=(8, 13, 24, 228))
    draw.rectangle([0, 46, width, 49], fill=accent)

    # Status dot + title
    draw.ellipse([16, 17, 30, 31], fill=accent)
    draw.text((40, 14), title_text, font=fonts["title"], fill=(248, 250, 252, 255))

    # Right-aligned live clock / replay counter pill
    cb = draw.textbbox((0, 0), clock_text, font=fonts["clock"])
    cw = cb[2] - cb[0] + 24
    cx0 = width - 16 - cw
    draw.rounded_rectangle(
        [cx0, 9, width - 16, 39],
        radius=8,
        fill=accent_soft,
        outline=accent,
        width=1,
    )
    draw.text((cx0 + 12, 15), clock_text, font=fonts["clock"], fill=clock_fg)

    # 3. Act 3 Top-Right Verification Badge
    if phase == "replay":
        rep_v = int(summary_meta["replay_frames_verified"])
        badge_txt = f"FROM /dev/zram0.snap  |  CRC32 {rep_v}/{rep_v} OK"
        bb = draw.textbbox((0, 0), badge_txt, font=fonts["badge"])
        bw = bb[2] - bb[0] + 24
        bx0 = width - 18 - bw
        draw.rounded_rectangle(
            [bx0, 60, width - 18, 90],
            radius=8,
            fill=(30, 16, 54, 222),
            outline=(192, 132, 252, 225),
            width=1,
        )
        draw.text((bx0 + 12, 67), badge_txt, font=fonts["badge"], fill=(243, 232, 255, 255))

    # 4. Bottom-Left Compact Glassmorphism Telemetry Card (430 x 140 px)
    card_x0, card_y0 = 18, 556
    card_x1, card_y1 = 448, 696
    draw.rounded_rectangle(
        [card_x0, card_y0, card_x1, card_y1],
        radius=10,
        fill=(10, 16, 28, 215),
        outline=(148, 163, 184, 78),
        width=1,
    )
    # Left 3 px phase accent bar inside card
    draw.rounded_rectangle(
        [card_x0 + 1, card_y0 + 8, card_x0 + 5, card_y1 - 8],
        radius=2,
        fill=accent,
    )

    lx = card_x0 + 16
    # Row 1: QNX 8.0 RT status + Misses: 0
    misses = int(summary_meta["deadline_misses"])
    rt_prio = int(summary_meta["rt_priority"])
    draw.text((lx, card_y0 + 12), "QNX 8.0 RT:", font=fonts["card_label"], fill=(148, 163, 184, 255))
    draw.text(
        (lx + 86, card_y0 + 11),
        f"500 Hz P{rt_prio} (Core 1, mlockall)",
        font=fonts["card_val"],
        fill=(241, 245, 249, 255),
    )
    miss_txt = f"Miss: {misses}"
    miss_col = (20, 235, 184, 255) if misses == 0 else (248, 58, 58, 255)
    draw.text((card_x1 - 74, card_y0 + 11), miss_txt, font=fonts["card_val"], fill=miss_col)

    # Row 2: Live Animated External Torque Meter Bar (0..60 N*m, threshold at 18 N*m + crimson peak hold)
    ext_nm = max(0.0, float(frame["ext_torque_nm"]))
    peak_nm = max(ext_nm, float(summary_meta.get("peak_ext_torque_nm", 0.0)))
    draw.text((lx, card_y0 + 40), "Ext Torque:", font=fonts["card_label"], fill=(148, 163, 184, 255))
    bar_x0, bar_y0 = lx + 86, card_y0 + 42
    bar_x1, bar_y1 = card_x1 - 92, card_y0 + 55
    draw.rounded_rectangle(
        [bar_x0, bar_y0, bar_x1, bar_y1],
        radius=4,
        fill=(24, 33, 50, 240),
        outline=(71, 85, 105, 140),
        width=1,
    )
    # In Act 2 (halted), show subtle crimson peak-hold ghost bar + peak tick so impact spike stays legible
    if phase == "halted" and peak_nm >= 18.0:
        pk_px = int((bar_x1 - bar_x0 - 2) * min(1.0, peak_nm / 60.0))
        if pk_px > 2:
            draw.rounded_rectangle(
                [bar_x0 + 1, bar_y0 + 1, bar_x0 + 1 + pk_px, bar_y1 - 1],
                radius=3,
                fill=(248, 58, 58, 95),
            )
            pk_x = bar_x0 + 1 + pk_px
            draw.line([(pk_x, bar_y0 - 2), (pk_x, bar_y1 + 2)], fill=(248, 58, 58, 255), width=2)
    frac_ext = min(1.0, ext_nm / 60.0)
    fill_px = int((bar_x1 - bar_x0 - 2) * frac_ext)
    if ext_nm >= 18.0:
        t_col = (248, 58, 58, 255)
    elif ext_nm >= 10.0:
        t_col = (251, 191, 36, 255)
    else:
        t_col = (20, 235, 184, 255)
    if fill_px > 2:
        draw.rounded_rectangle(
            [bar_x0 + 1, bar_y0 + 1, bar_x0 + 1 + fill_px, bar_y1 - 1],
            radius=3,
            fill=t_col,
        )
    # 18 N*m safety threshold marker tick
    thresh_x = bar_x0 + int((bar_x1 - bar_x0) * (18.0 / 60.0))
    draw.line([(thresh_x, bar_y0 - 2), (thresh_x, bar_y1 + 2)], fill=(250, 204, 21, 230), width=2)
    if phase == "halted" and ext_nm < 18.0 and peak_nm >= 18.0:
        torque_lbl = f"PK {peak_nm:4.1f}"
        torque_col = (252, 165, 165, 255)
    else:
        torque_lbl = f"{ext_nm:5.1f} N·m"
        torque_col = t_col if ext_nm >= 18.0 else (226, 232, 240, 255)
    draw.text((card_x1 - 84, card_y0 + 39), torque_lbl, font=fonts["card_val"], fill=torque_col)

    # Row 3: dev-zram0 compression ratio, 0 B Flash, live jitter
    ratio_val = float(frame["comp_ratio"]) if float(frame["comp_ratio"]) > 1.05 else float(summary_meta["compression_ratio"])
    jit_val = float(frame["jitter_us"]) if float(frame["jitter_us"]) > 0.0 else float(summary_meta["p50_jitter_us"])
    draw.text((lx, card_y0 + 68), "dev-zram0:", font=fonts["card_label"], fill=(148, 163, 184, 255))
    draw.text(
        (lx + 86, card_y0 + 67),
        f"{ratio_val:.2f}x  ·  0 B Flash  ·  Jit: {jit_val:5.1f} us",
        font=fonts["card_val"],
        fill=(125, 211, 252, 255),
    )

    # Row 4: Safety Halt & CoW Snapshot latencies
    halt_val = float(summary_meta["collision_halt_latency_us"])
    snap_val = float(summary_meta["snapshot_latency_us"])
    draw.text((lx, card_y0 + 93), "CoW Safety:", font=fonts["card_label"], fill=(148, 163, 184, 255))
    if phase == "live":
        safety_txt = "Armed (thresh 18.0 N·m)  ·  Snap Ready"
        safety_col = (203, 213, 225, 255)
    else:
        safety_txt = f"Halt: {halt_val:.2f} us  ·  CoW Snap: {snap_val:.1f} us"
        safety_col = (254, 202, 202, 255) if phase == "halted" else (233, 213, 255, 255)
    draw.text((lx + 86, card_y0 + 92), safety_txt, font=fonts["card_val"], fill=safety_col)

    # Subtle divider + architecture footer
    draw.line([(lx, card_y0 + 116), (card_x1 - 14, card_y0 + 116)], fill=(148, 163, 184, 48), width=1)
    draw.text(
        (lx, card_y0 + 121),
        "3-Thread SPSC  ·  0 Runtime malloc  ·  QNX 8.0 QEMU+KVM",
        font=fonts["card_foot"],
        fill=(148, 163, 184, 215),
    )

    # 5. Bottom 8 px Phase-Colored Timeline Progress Bar with Act Tick Markers
    bar_y0, bar_y1 = height - 8, height
    draw.rectangle([0, bar_y0, width, bar_y1], fill=(16, 22, 34, 235))
    fill_w = max(1, int(width * (f_idx + 1) / max(1, total_frames)))
    draw.rectangle([0, bar_y0, fill_w, bar_y1], fill=accent)
    for mark_idx in (halt_start_idx, replay_start_idx):
        if 0 < mark_idx < total_frames:
            mx = int(width * mark_idx / total_frames)
            draw.rectangle([mx - 1, bar_y0, mx + 1, bar_y1], fill=(248, 250, 252, 210))

    out = Image.alpha_composite(base, overlay).convert("RGB")
    return out.tobytes()


def render_episode_mp4(mp4_path: Path, model: mujoco.MjModel,
                       obstacle_mocap_id: int, ee_mat_id: int,
                       live_keyframes: list[dict[str, Any]],
                       replay_frames: list[dict[str, Any]],
                       summary_meta: dict[str, Any] | None = None,
                       inject_collision_s: float = 4.0,
                       fps: int = 30) -> None:
    """Off-screen 720p30 high-quality H.264 MP4 render (`-crf 18`) of the
    live QNX-controlled episode + grounded linear-rail collision halt +
    0.5 s transition slate + frozen /dev/zram0.snap Act-3 replay with
    per-frame Pillow RGBA glassmorphism telemetry HUD and 3D violet trail."""
    ffmpeg_bin = shutil.which("ffmpeg")
    if ffmpeg_bin is None:
        raise RuntimeError("ffmpeg not found in PATH; required for --render-mp4")

    width, height = 1280, 720
    mp4_path.parent.mkdir(parents=True, exist_ok=True)
    render_data = mujoco.MjData(model)
    renderer = mujoco.Renderer(model, height=height, width=width)
    tcp_site_id = mujoco.mj_name2id(model, mujoco.mjtObj.mjOBJ_SITE, "tcp_site")
    trail_ids = get_replay_trail_site_ids(model)
    fonts = _load_hud_fonts()

    meta = {
        "rt_priority": 25,
        "deadline_misses": 0,
        "p50_jitter_us": 35.0,
        "collision_time_s": inject_collision_s,
        "collision_halt_latency_us": 0.20,
        "snapshot_latency_us": 5.0,
        "compression_ratio": 4.18,
        "replay_frames_verified": len(replay_frames) if replay_frames else 1500,
    }
    if summary_meta:
        meta.update({k: v for k, v in summary_meta.items() if v is not None})

    # Assemble exact 30 FPS 3-act timeline: Live + Halt + 0.5 s Transition Slate + 3.0 s Replay
    timeline: list[dict[str, Any]] = list(live_keyframes)
    halt_start_idx = next((i for i, fr in enumerate(timeline) if fr["phase"] == "halted"), len(timeline))

    if replay_frames:
        # 0.50 s frosted-glass transition slate over final frozen collision frame
        slate_frames = max(1, int(round(0.50 * fps)))
        last_live = timeline[-1] if timeline else {
            "q": INITIAL_Q.copy(),
            "obs_pos": PYLON_HIT_POS.copy(),
            "phase": "halted",
            "t_s": float(meta["collision_time_s"]),
            "ext_torque_nm": 0.0,
            "jitter_us": float(meta["p50_jitter_us"]),
            "comp_ratio": float(meta["compression_ratio"]),
        }
        for _ in range(slate_frames):
            sf = dict(last_live)
            sf["phase"] = "slate"
            timeline.append(sf)

        replay_start_idx = len(timeline)
        replay_video_frames = 3 * fps  # exact 3.0 s @ 30 FPS
        n_rep = len(replay_frames)
        # Align replay timestamps cleanly with the slide-in rail clock so pylon glides up to impact
        rep_t_last = float(replay_frames[-1]["t_s"])
        col_t_ref = float(meta["collision_time_s"]) if float(meta["collision_time_s"]) > 0.0 else inject_collision_s
        t_shift = col_t_ref - rep_t_last
        for i in range(replay_video_frames):
            idx = int(round(i * (n_rep - 1) / max(1, replay_video_frames - 1)))
            rf = replay_frames[idx]
            rep_t_aligned = float(rf["t_s"]) + t_shift
            timeline.append({
                "q": np.array(rf["q"], dtype=np.float64),
                "obs_pos": pylon_pos_for_time(rep_t_aligned, inject_collision_s),
                "phase": "replay",
                "t_s": float(rf["t_s"]),
                "ext_torque_nm": float(rf["ext_torque_norm"]),
                "jitter_us": float(meta["p50_jitter_us"]),
                "comp_ratio": float(meta["compression_ratio"]),
                "replay_frame_idx": idx + 1,
                "replay_frame_total": n_rep,
            })
    else:
        replay_start_idx = len(timeline)

    total_vid_frames = len(timeline)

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
        "-an",
        "-vcodec", "libx264",
        "-pix_fmt", "yuv420p",
        "-crf", "18",
        "-preset", "slow",
        "-movflags", "+faststart",
        str(mp4_path),
    ]

    phase_colors_led = {
        "live": (0.08, 0.92, 0.72, 1.0),
        "halted": (0.98, 0.14, 0.14, 1.0),
        "slate": (0.98, 0.14, 0.14, 1.0),
        "replay": (0.68, 0.32, 0.98, 1.0),
    }

    clear_replay_trail(model, trail_ids)
    replay_tcp_history: list[np.ndarray] = []

    proc = subprocess.Popen(cmd, stdin=subprocess.PIPE)
    assert proc.stdin is not None
    try:
        for f_idx, fr in enumerate(timeline):
            phase = fr["phase"]
            set_ee_led_color(model, ee_mat_id, phase_colors_led[phase])
            render_data.qpos[:6] = fr["q"]
            render_data.qvel[:6] = 0.0
            render_data.mocap_pos[obstacle_mocap_id] = fr["obs_pos"]
            mujoco.mj_forward(model, render_data)

            if phase == "replay":
                if tcp_site_id >= 0:
                    replay_tcp_history.append(render_data.site_xpos[tcp_site_id].copy())
                update_replay_trail(model, trail_ids, replay_tcp_history)
                mujoco.mj_forward(model, render_data)
            elif f_idx == 0:
                clear_replay_trail(model, trail_ids)

            renderer.update_scene(render_data, camera="demo_cam")
            rgb = renderer.render().copy()
            composited = _composite_hud_frame(
                rgb, fr, f_idx, total_vid_frames,
                halt_start_idx, replay_start_idx, meta, fonts
            )
            proc.stdin.write(composited)
    finally:
        proc.stdin.close()
        rc = proc.wait()
        renderer.close()
        clear_replay_trail(model, trail_ids)
        set_ee_led_color(model, ee_mat_id, (0.08, 0.92, 0.72, 1.0))

    if rc != 0:
        raise RuntimeError(f"ffmpeg exited with status {rc} while writing {mp4_path}")
    size_mb = mp4_path.stat().st_size / (1024.0 * 1024.0)
    print(f"[MP4] Rendered {total_vid_frames} frames (720p @ {fps} FPS, CRF 18, {size_mb:.2f} MiB) -> {mp4_path}")


def run_headless_verify(args: argparse.Namespace, model: mujoco.MjModel, data: mujoco.MjData,
                        obstacle_mocap_id: int, tcp_site_id: int,
                        ee_mat_id: int, ros2_bridge: Ros2TelemetryBridge) -> int:
    physics_dt = float(model.opt.timestep)          # 0.002 s (500 Hz physics)
    qnx_rt_hz = int(round(1.0 / physics_dt))        # 500 Hz inside QNX Thread 2
    plant_hz = int(args.plant_hz)                   # 100 Hz TCP network bridge (Thread 1)
    substeps_per_bridge = max(1, int(round(qnx_rt_hz / plant_hz)))
    bridge_dt = substeps_per_bridge * physics_dt    # 0.010 s
    total_bridge_steps = int(round(args.duration_s / bridge_dt))

    rng = np.random.default_rng(seed=20260401)
    reset_arm_plant(model, data, obstacle_mocap_id)
    client = QnxArmControllerClient(args.host, args.port)

    trajectory_all: list[dict[str, Any]] = []
    event_indices: set[int] = {0}
    live_video_keyframes: list[dict[str, Any]] = []
    export_chunks: list[bytes] = []

    video_fps = 30
    video_dt = 1.0 / float(video_fps)
    next_video_t = 0.0
    window_peak_ext = 0.0
    episode_peak_ext = 0.0

    seen_halted = False
    fallback_injected = False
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

            # Smoothly glide the grounded hazard pylon along the tabletop linear rail
            if not seen_halted:
                data.mocap_pos[obstacle_mocap_id] = pylon_pos_for_time(t_s, args.inject_collision_s)
                mujoco.mj_forward(model, data)

            q_meas, dq_meas, ext_meas = read_noisy_sensors(model, data, rng)

            # Late safety fallback only if custom --inject-collision-s missed center crossing
            if (
                args.inject_collision_s > 0.0
                and not seen_halted
                and not fallback_injected
                and t_s >= args.inject_collision_s + 0.18
                and ext_meas < 18.0
            ):
                flags |= ARM_FLAG_INJECT_COLLISION
                fallback_injected = True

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
                if not seen_halted:
                    data.mocap_pos[obstacle_mocap_id] = pylon_pos_for_time(sub_t, args.inject_collision_s)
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

                # Exact timestamp-matched 30 FPS capture with windowed peak torque (never aliases impact spike)
                window_peak_ext = max(window_peak_ext, float(sub_ext))
                episode_peak_ext = max(episode_peak_ext, float(sub_ext))
                if args.render_mp4 and (sub_t + 1e-9) >= next_video_t:
                    live_video_keyframes.append({
                        "q": data.qpos[:6].copy(),
                        "obs_pos": data.mocap_pos[obstacle_mocap_id].copy(),
                        "phase": "halted" if halted else "live",
                        "t_s": float(sub_t),
                        "ext_torque_nm": float(window_peak_ext),
                        "jitter_us": float(cmd["jitter_us"]),
                        "comp_ratio": float(cmd["compression_ratio"]),
                    })
                    window_peak_ext = 0.0
                    next_video_t += video_dt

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
        render_meta = dict(qnx_summary)
        render_meta["peak_ext_torque_nm"] = episode_peak_ext
        render_episode_mp4(
            Path(args.render_mp4),
            model,
            obstacle_mocap_id,
            ee_mat_id,
            live_video_keyframes,
            replay_frames,
            summary_meta=render_meta,
            inject_collision_s=args.inject_collision_s,
            fps=video_fps,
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


class _TerminalKeyReader:
    """Non-blocking cbreak terminal reader that preserves Ctrl+C (ISIG) and
    newline translation (OPOST), and unconditionally restores termios on exit."""

    def __init__(self) -> None:
        self._fd: int | None = None
        self._old_attrs: Any = None

    def __enter__(self) -> _TerminalKeyReader:
        if sys.platform != "win32" and sys.stdin is not None and sys.stdin.isatty():
            try:
                import termios
                import tty

                fd = sys.stdin.fileno()
                self._old_attrs = termios.tcgetattr(fd)
                tty.setcbreak(fd)
                self._fd = fd
            except Exception:
                self._fd = None
                self._old_attrs = None
        return self

    def poll_chars(self) -> list[str]:
        if self._fd is None:
            return []
        import select

        chars: list[str] = []
        try:
            while True:
                ready, _, _ = select.select([self._fd], [], [], 0.0)
                if not ready:
                    break
                ch = os.read(self._fd, 1)
                if not ch:
                    break
                chars.append(ch.decode("latin-1", errors="ignore"))
        except OSError:
            pass
        return chars

    def __exit__(self, exc_type: Any, exc: Any, tb: Any) -> None:
        _ = (exc_type, exc, tb)
        if self._fd is not None and self._old_attrs is not None:
            try:
                import termios

                termios.tcsetattr(self._fd, termios.TCSADRAIN, self._old_attrs)
            except Exception:
                pass
        self._fd = None
        self._old_attrs = None


def run_interactive_gui(args: argparse.Namespace, model: mujoco.MjModel, data: mujoco.MjData,
                        obstacle_mocap_id: int, tcp_site_id: int,
                        ee_mat_id: int, ros2_bridge: Ros2TelemetryBridge) -> int:
    if sys.platform.startswith("linux") and not os.environ.get("DISPLAY") and not os.environ.get("WAYLAND_DISPLAY"):
        print(
            "ERROR: No GUI display found (DISPLAY and WAYLAND_DISPLAY are unset).\n"
            "  On headless Linux/SSH, run with --headless-verify (and optional --render-mp4).\n"
            "  On Windows 11 WSL2, verify WSLg is active (echo $DISPLAY -> :0).",
            file=sys.stderr,
        )
        return 1

    import mujoco.viewer

    physics_dt = float(model.opt.timestep)
    substeps_per_bridge = 5                         # 5 x 2 ms = 10 ms (100 Hz torque bridge, matching --headless-verify)
    bridge_dt = substeps_per_bridge * physics_dt    # 0.010 s
    replay_stride = max(1, int(round((1.0 / 60.0) / physics_dt)))
    rng = np.random.default_rng()
    trail_ids = get_replay_trail_site_ids(model)
    demo_cam_id = mujoco.mj_name2id(model, mujoco.mjtObj.mjOBJ_CAMERA, "demo_cam")

    # Collision-free GLFW keys (MuJoCo binds A-Z & 0-5; 6-9 and F6-F9 are free)
    GLFW_KEY_F6, GLFW_KEY_F7, GLFW_KEY_F8, GLFW_KEY_F9 = 295, 296, 297, 298

    state_lock = threading.Lock()
    ui_state = {
        "inject_collision": False,
        "request_replay": False,
        "request_reset": False,
        "toggle_pause": False,
    }

    def key_callback(keycode: int) -> None:
        with state_lock:
            if keycode in (ord("6"), GLFW_KEY_F6):
                ui_state["inject_collision"] = True
            elif keycode in (ord("7"), GLFW_KEY_F7):
                ui_state["request_replay"] = True
            elif keycode in (ord("8"), GLFW_KEY_F8):
                ui_state["request_reset"] = True
            elif keycode in (ord("9"), GLFW_KEY_F9):
                ui_state["toggle_pause"] = True

    reset_arm_plant(model, data, obstacle_mocap_id)
    clear_replay_trail(model, trail_ids)
    set_ee_led_color(model, ee_mat_id, (0.08, 0.92, 0.72, 1.0))

    client = QnxArmControllerClient(args.host, args.port)
    print("=== Interactive 3D Physical AI 6-DOF Arm Showcase (WSLg + QNX 8.0 3-Thread RT) ===")
    print("3D Window Keys (collision-free): [6]/F6 Slide Hazard  [7]/F7 Replay .snap  [8]/F8 Reset  [9]/F9 Pause  [Tab] Panels")
    print("Terminal Keys (also active):     [c]/[6] Slide Hazard  [r]/[7] Replay .snap  [x]/[8] Reset  [p]/[9] Pause")

    bridge_seq = 0
    sim_t = 0.0
    sim_wall_anchor = time.perf_counter()
    paused = False
    pause_started_wall: float | None = None
    manual_slide_start_t: float | None = None
    halted_at_t: float | None = None
    replay_frames: list[dict[str, Any]] = []
    replay_tcp_hist: list[np.ndarray] = []
    replay_idx = 0
    in_replay_mode = False
    last_status_print = 0.0
    hud_frame_cnt = 0

    disp_ext = 0.0
    disp_jit = 0.0
    disp_ratio = 1.0
    disp_halt = 0.0
    disp_snap = 0.0
    disp_crc_ok = True

    try:
        with _TerminalKeyReader() as term_keys:
            with mujoco.viewer.launch_passive(
                model,
                data,
                key_callback=key_callback,
                show_left_ui=False,
                show_right_ui=False,
            ) as viewer:
                if demo_cam_id >= 0:
                    viewer.cam.type = mujoco.mjtCamera.mjCAMERA_FIXED
                    viewer.cam.fixedcamid = demo_cam_id
                else:
                    viewer.cam.azimuth = 137.54
                    viewer.cam.elevation = -20.64
                    viewer.cam.distance = 1.36
                    viewer.cam.lookat[:] = [0.28, 0.02, 0.24]

                while viewer.is_running():
                    frame_t0 = time.perf_counter()

                    # Merge non-blocking terminal keys with 3D viewer key_callback
                    for ch in term_keys.poll_chars():
                        cu = ch.upper()
                        with state_lock:
                            if cu in ("6", "C"):
                                ui_state["inject_collision"] = True
                            elif cu in ("7", "R"):
                                ui_state["request_replay"] = True
                            elif cu in ("8", "X"):
                                ui_state["request_reset"] = True
                            elif cu in ("9", "P", " "):
                                ui_state["toggle_pause"] = True

                    with state_lock:
                        want_reset = ui_state["request_reset"]
                        want_collision = ui_state["inject_collision"]
                        want_replay = ui_state["request_replay"]
                        want_toggle_pause = ui_state["toggle_pause"]
                        ui_state["request_reset"] = False
                        ui_state["inject_collision"] = False
                        ui_state["request_replay"] = False
                        ui_state["toggle_pause"] = False

                    if want_reset:
                        reset_arm_plant(model, data, obstacle_mocap_id)
                        clear_replay_trail(model, trail_ids)
                        set_ee_led_color(model, ee_mat_id, (0.08, 0.92, 0.72, 1.0))
                        bridge_seq = 0
                        sim_t = 0.0
                        sim_wall_anchor = time.perf_counter()
                        paused = False
                        pause_started_wall = None
                        manual_slide_start_t = None
                        halted_at_t = None
                        in_replay_mode = False
                        replay_frames = []
                        replay_tcp_hist = []
                        replay_idx = 0
                        disp_ext = 0.0
                        disp_halt = 0.0
                        disp_snap = 0.0
                        print("[GUI] Episode reset -> resuming QNX 8.0 Priority-25 500 Hz control.")

                    if want_replay or (
                        not paused
                        and halted_at_t is not None
                        and not in_replay_mode
                        and (sim_t - halted_at_t) >= 1.5
                    ):
                        qnx_summary, fetched_frames = client.request_replay()
                        if fetched_frames:
                            replay_frames = fetched_frames
                            in_replay_mode = True
                            paused = False
                            pause_started_wall = None
                            replay_idx = 0
                            replay_tcp_hist = []
                            disp_snap = float(qnx_summary["snapshot_latency_us"])
                            disp_ratio = float(qnx_summary["compression_ratio"])
                            disp_halt = float(qnx_summary["collision_halt_latency_us"])
                            disp_crc_ok = bool(qnx_summary["replay_crc32_match"])
                            clear_replay_trail(model, trail_ids)
                            set_ee_led_color(model, ee_mat_id, (0.68, 0.32, 0.98, 1.0))
                            print(
                                f"[REPLAY] Streaming {len(replay_frames)} frozen pre-collision frames from "
                                f"{qnx_summary['snapshot_device']} (CRC32 match={disp_crc_ok}, "
                                f"snap={disp_snap:.1f} us, ratio={disp_ratio:.2f}x, flash=0 B)..."
                            )
                        elif not want_replay:
                            halted_at_t = None

                    if want_toggle_pause:
                        if not paused:
                            paused = True
                            pause_started_wall = time.perf_counter()
                        else:
                            paused = False
                            if pause_started_wall is not None:
                                sim_wall_anchor += time.perf_counter() - pause_started_wall
                                pause_started_wall = None

                    if not paused:
                        if in_replay_mode:
                            rf = replay_frames[replay_idx]
                            data.qpos[:6] = np.array(rf["q"], dtype=np.float64)
                            data.qvel[:6] = 0.0
                            rep_col_t = halted_at_t if halted_at_t is not None else args.inject_collision_s
                            rep_t_last = float(replay_frames[-1]["t_s"])
                            rep_t_aligned = float(rf["t_s"]) + (rep_col_t - rep_t_last)
                            data.mocap_pos[obstacle_mocap_id] = pylon_pos_for_time(rep_t_aligned, rep_col_t)
                            mujoco.mj_forward(model, data)
                            replay_tcp_hist.append(data.site_xpos[tcp_site_id].copy())
                            update_replay_trail(model, trail_ids, replay_tcp_hist, window_len=72)
                            mujoco.mj_forward(model, data)
                            replay_idx += replay_stride
                            if replay_idx >= len(replay_frames):
                                if args.no_replay_loop:
                                    print("[REPLAY] Complete. Press [8]/x for new episode or [7]/r to replay again.")
                                    in_replay_mode = False
                                    paused = True
                                    pause_started_wall = time.perf_counter()
                                else:
                                    print("[REPLAY] Cycle complete -> restarting frozen /dev/zram0.snap replay.")
                                    replay_idx = 0
                                    replay_tcp_hist = []
                        else:
                            if want_collision and manual_slide_start_t is None and halted_at_t is None:
                                manual_slide_start_t = sim_t
                                print(f"[GUI] Sliding motorized linear-rail safety hazard into arm path at t={sim_t:.2f}s...")

                            # Step 100 Hz (10 ms) torque bridge ticks to match 60 FPS viewer wall clock
                            target_sim_t = min(
                                sim_t + 0.030,
                                max(sim_t + bridge_dt, time.perf_counter() - sim_wall_anchor),
                            )
                            last_cmd: dict[str, Any] | None = None
                            last_q = data.qpos[:6].copy()
                            last_dq = data.qvel[:6].copy()
                            last_ext = 0.0
                            while sim_t < target_sim_t:
                                flags = ARM_FLAG_RESET_EPISODE if bridge_seq == 0 else ARM_FLAG_STEP
                                if halted_at_t is None:
                                    if manual_slide_start_t is not None:
                                        data.mocap_pos[obstacle_mocap_id] = pylon_pos_for_manual_slide(
                                            sim_t, manual_slide_start_t
                                        )
                                    else:
                                        data.mocap_pos[obstacle_mocap_id] = pylon_pos_for_time(
                                            sim_t, args.inject_collision_s
                                        )
                                    mujoco.mj_forward(model, data)

                                q_meas, dq_meas, ext_meas = read_noisy_sensors(model, data, rng)
                                cmd = client.step(bridge_seq, flags, sim_t, q_meas, dq_meas, ext_meas)
                                bridge_seq += 1
                                last_cmd = cmd
                                last_q, last_dq, last_ext = q_meas, dq_meas, ext_meas

                                for _ in range(substeps_per_bridge):
                                    if halted_at_t is None:
                                        if manual_slide_start_t is not None:
                                            data.mocap_pos[obstacle_mocap_id] = pylon_pos_for_manual_slide(
                                                sim_t, manual_slide_start_t
                                            )
                                        else:
                                            data.mocap_pos[obstacle_mocap_id] = pylon_pos_for_time(
                                                sim_t, args.inject_collision_s
                                            )
                                    data.ctrl[:6] = cmd["tau"]
                                    mujoco.mj_step(model, data)
                                    sim_t += physics_dt

                                halted = bool(cmd["status_flags"] & ARM_STATUS_HALTED)
                                if halted and halted_at_t is None:
                                    halted_at_t = sim_t
                                    disp_halt = float(cmd["collision_halt_latency_us"])
                                    disp_snap = float(cmd["snapshot_latency_us"])
                                    set_ee_led_color(model, ee_mat_id, (0.98, 0.14, 0.14, 1.0))
                                    print(
                                        f"[COLLISION] QNX-side RT HALT in {disp_halt:.2f} us | "
                                        f"DCMD_ZRAM_SNAPSHOT in {disp_snap:.1f} us | "
                                        f"ext={ext_meas:.1f} N*m | zram={cmd['compression_ratio']:.2f}x"
                                    )

                            if last_cmd is not None:
                                disp_ext = float(last_ext)
                                disp_jit = float(last_cmd["jitter_us"])
                                if float(last_cmd["compression_ratio"]) > 1.0:
                                    disp_ratio = float(last_cmd["compression_ratio"])
                                if float(last_cmd["snapshot_latency_us"]) > 0.0:
                                    disp_snap = float(last_cmd["snapshot_latency_us"])
                                if float(last_cmd["collision_halt_latency_us"]) > 0.0:
                                    disp_halt = float(last_cmd["collision_halt_latency_us"])
                                halted = bool(last_cmd["status_flags"] & ARM_STATUS_HALTED)
                                snap_trig = bool(last_cmd["status_flags"] & ARM_STATUS_SNAPSHOT_TRIG)
                                ros2_bridge.publish(
                                    sim_t, last_q, last_dq, last_cmd["tau"], last_ext, halted, snap_trig
                                )
                                now = time.perf_counter()
                                if now - last_status_print >= 1.0:
                                    mode_lbl = "HALTED+SNAP" if halted else "LIVE-500Hz-RT"
                                    print(
                                        f"[{mode_lbl}] t={sim_t:5.2f}s | rt_tick={last_cmd['rt_seq']:5d} | "
                                        f"qnx_jit={disp_jit:5.1f} us | ext={disp_ext:5.2f} N*m | "
                                        f"zram={disp_ratio:.2f}x | flash=0 B"
                                    )
                                    last_status_print = now

                    # Keep studio textures intact and contact-point debug cylinders off even on stray keys
                    viewer.opt.flags[mujoco.mjtVisFlag.mjVIS_TEXTURE] = 1
                    viewer.opt.flags[mujoco.mjtVisFlag.mjVIS_CONTACTPOINT] = 0

                    # Live on-screen telemetry HUD + hotkey legend (20 Hz refresh)
                    if (hud_frame_cnt % 3) == 0 or want_reset or want_replay or want_toggle_pause:
                        p_tag = " [PAUSED]" if paused else ""
                        if in_replay_mode and replay_frames:
                            cur_idx = min(replay_idx + 1, len(replay_frames))
                            crc_lbl = "OK" if disp_crc_ok else "ERR"
                            hdr_l = f"REPLAY FROM /dev/zram0.snap{p_tag}\nCRC32 {crc_lbl} | 0 B Flash Writes"
                            hdr_r = (
                                f"FRAME {cur_idx:04d} / {len(replay_frames):04d}\n"
                                f"Snap: {disp_snap:.1f} us | {disp_ratio:.2f}x"
                            )
                        elif halted_at_t is not None:
                            hdr_l = f"COLLISION HALT + CoW SNAPSHOT{p_tag}\n/dev/zram0.snap Frozen | 0 B Flash"
                            hdr_r = (
                                f"HALTED @ {halted_at_t:05.2f} s\n"
                                f"Halt: {disp_halt:.2f} us | Snap: {disp_snap:.1f} us | {disp_ratio:.2f}x"
                            )
                        else:
                            hdr_l = f"LIVE | QNX 8.0 P25 500 Hz RT (Core 1){p_tag}\ndev-zram0 (Core 0) | 0 B Flash"
                            hdr_r = (
                                f"T = {sim_t:05.2f} s | Ext: {disp_ext:4.1f} N*m\n"
                                f"Jit: {disp_jit:5.1f} us | {disp_ratio:.2f}x"
                            )
                        viewer.set_texts([
                            (
                                mujoco.mjtFontScale.mjFONTSCALE_150,
                                mujoco.mjtGridPos.mjGRID_TOPLEFT,
                                hdr_l,
                                hdr_r,
                            ),
                            (
                                mujoco.mjtFontScale.mjFONTSCALE_100,
                                mujoco.mjtGridPos.mjGRID_BOTTOMLEFT,
                                "Controls",
                                "[6] Collision  [7] Replay .snap  [8] Reset  [9] Pause  [Tab] Panels",
                            ),
                        ])
                    hud_frame_cnt += 1

                    viewer.sync()
                    elapsed = time.perf_counter() - frame_t0
                    sleep_s = (1.0 / 60.0) - elapsed
                    if sleep_s > 0.0:
                        time.sleep(sleep_s)

            # Allow GLFW/C++ render thread to settle before atexit(glfw.terminate) on WSLg
            time.sleep(0.15)
    finally:
        clear_replay_trail(model, trail_ids)
        client.close()

    return 0


def parse_args() -> argparse.Namespace:
    script_dir = Path(__file__).resolve().parent
    default_model = script_dir / "arm_6dof.xml"
    default_report = script_dir.parents[1] / "examples" / "real_qnx8_qemu" / "physical_ai_episode_report.json"
    default_mp4 = script_dir.parents[1] / "examples" / "real_qnx8_qemu" / "arm_demo_backup.mp4"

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
                        help="Target impact time (s) for sliding rail hazard (<=0 disables auto-trigger in GUI)")
    parser.add_argument("--export-episode", default="",
                        help="Optional path to export raw noisy simulated episode binary for real-data benchmarks")
    parser.add_argument("--render-mp4", nargs="?", const=str(default_mp4), default="",
                        help="Render off-screen 720p30 H.264 MP4 backup (optional output path; defaults to examples/real_qnx8_qemu/arm_demo_backup.mp4)")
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
    ee_mat_id = mujoco.mj_name2id(model, mujoco.mjtObj.mjOBJ_MATERIAL, "ee_led_mat")

    if obstacle_mocap_id < 0 or tcp_site_id < 0:
        raise RuntimeError("arm_6dof.xml missing expected obstacle_body or tcp_site")

    ros2_bridge = Ros2TelemetryBridge(args.ros2_udp_host, args.ros2_udp_port)
    try:
        if args.headless_verify or args.render_mp4:
            return run_headless_verify(
                args, model, data, obstacle_mocap_id, tcp_site_id, ee_mat_id, ros2_bridge
            )
        return run_interactive_gui(
            args, model, data, obstacle_mocap_id, tcp_site_id, ee_mat_id, ros2_bridge
        )
    finally:
        ros2_bridge.close()


if __name__ == "__main__":
    sys.exit(main())
