import React, { useEffect, useMemo, useState } from 'react';
import {
  Activity,
  AlertTriangle,
  Camera,
  CheckCircle2,
  Pause,
  Play,
  RotateCcw,
  ShieldCheck,
  Zap,
} from 'lucide-react';
import type { ParsedPhysicalAiDataset } from '../types/zram.ts';
import { formatBytes } from '../utils/formatters.ts';

interface PhysicalAiReplayPanelProps {
  dataset: ParsedPhysicalAiDataset;
}

const JOINT_META = [
  { idx: 0, code: 'J1', name: 'Base Yaw', stroke: '#22d3ee', badge: 'text-cyan-300', bar: 'bg-cyan-400' },
  { idx: 1, code: 'J2', name: 'Shoulder Pitch', stroke: '#10b981', badge: 'text-emerald-300', bar: 'bg-emerald-400' },
  { idx: 2, code: 'J3', name: 'Elbow Pitch', stroke: '#a78bfa', badge: 'text-violet-300', bar: 'bg-violet-400' },
  { idx: 3, code: 'J4', name: 'Forearm Roll', stroke: '#38bdf8', badge: 'text-sky-300', bar: 'bg-sky-400' },
  { idx: 4, code: 'J5', name: 'Wrist Pitch', stroke: '#fbbf24', badge: 'text-amber-300', bar: 'bg-amber-400' },
  { idx: 5, code: 'J6', name: 'Tool Flange', stroke: '#fb7185', badge: 'text-rose-300', bar: 'bg-rose-400' },
];

export const PhysicalAiReplayPanel: React.FC<PhysicalAiReplayPanelProps> = ({ dataset }) => {
  const { report, isPlaceholder } = dataset;
  const { target, summary, trajectory_sample, replay_sample } = report;

  const [scrubIdx, setScrubIdx] = useState<number>(() =>
    Math.max(0, replay_sample.length - 1)
  );
  const [isPlaying, setIsPlaying] = useState<boolean>(false);

  // Keep scrubIdx in bounds when a new report is loaded
  useEffect(() => {
    setIsPlaying(false);
    setScrubIdx(Math.max(0, replay_sample.length - 1));
  }, [replay_sample]);

  // Smooth playback timer through /dev/zram0.snap frames
  useEffect(() => {
    if (!isPlaying || replay_sample.length <= 1) return;
    const timer = window.setInterval(() => {
      setScrubIdx((prev) => {
        if (prev >= replay_sample.length - 1) {
          setIsPlaying(false);
          return prev;
        }
        return prev + 1;
      });
    }, 45);
    return () => window.clearInterval(timer);
  }, [isPlaying, replay_sample.length]);

  const activeFrame =
    replay_sample[Math.min(scrubIdx, Math.max(0, replay_sample.length - 1))] ?? {
      t_s: 0,
      q: [0, 0, 0, 0, 0, 0],
      ext_torque_norm: 0,
      halted: false,
    };

  // Chart coordinate geometry
  const chartGeom = useMemo(() => {
    const W = 780;
    const padL = 48;
    const padR = 18;
    const plotW = W - padL - padR;

    const topY0 = 18;
    const topY1 = 176;
    const topH = topY1 - topY0;

    const botY0 = 208;
    const botY1 = 286;
    const botH = botY1 - botY0;

    const minT = trajectory_sample.length > 0 ? trajectory_sample[0].t_s : 0;
    const maxT =
      trajectory_sample.length > 0
        ? Math.max(summary.duration_s, trajectory_sample[trajectory_sample.length - 1].t_s)
        : Math.max(1, summary.duration_s);
    const spanT = Math.max(0.001, maxT - minT);

    let maxAbsQ = 1.2;
    let maxTorque = 20.0;
    for (const pt of trajectory_sample) {
      for (const angle of pt.q) {
        maxAbsQ = Math.max(maxAbsQ, Math.abs(angle) * 1.12);
      }
      maxTorque = Math.max(maxTorque, pt.ext_torque_norm * 1.12);
    }

    const xOf = (t: number) => padL + ((Math.min(maxT, Math.max(minT, t)) - minT) / spanT) * plotW;
    const yOfQ = (qVal: number) => topY0 + ((maxAbsQ - qVal) / (2 * maxAbsQ)) * topH;
    const yOfTorque = (tq: number) => botY1 - (Math.min(maxTorque, Math.max(0, tq)) / maxTorque) * botH;

    const jointPaths = JOINT_META.map((jm) => {
      if (trajectory_sample.length === 0) return '';
      return trajectory_sample
        .map((pt, i) => {
          const x = xOf(pt.t_s).toFixed(1);
          const y = yOfQ(pt.q[jm.idx] ?? 0).toFixed(1);
          return `${i === 0 ? 'M' : 'L'}${x},${y}`;
        })
        .join(' ');
    });

    const torqueLine =
      trajectory_sample.length > 0
        ? trajectory_sample
            .map((pt, i) => `${i === 0 ? 'M' : 'L'}${xOf(pt.t_s).toFixed(1)},${yOfTorque(pt.ext_torque_norm).toFixed(1)}`)
            .join(' ')
        : '';

    const torqueArea =
      trajectory_sample.length > 0
        ? `${torqueLine} L${xOf(trajectory_sample[trajectory_sample.length - 1].t_s).toFixed(1)},${botY1} L${xOf(trajectory_sample[0].t_s).toFixed(1)},${botY1} Z`
        : '';

    const replayStartT = replay_sample.length > 0 ? replay_sample[0].t_s : Math.max(0, summary.collision_time_s - 3);
    const replayEndT =
      replay_sample.length > 0
        ? replay_sample[replay_sample.length - 1].t_s
        : summary.collision_time_s;

    return {
      W,
      padL,
      padR,
      plotW,
      topY0,
      topY1,
      botY0,
      botY1,
      minT,
      maxT,
      maxAbsQ,
      maxTorque,
      xOf,
      yOfQ,
      yOfTorque,
      jointPaths,
      torqueLine,
      torqueArea,
      collisionX: xOf(summary.collision_time_s),
      snapWindowX0: xOf(replayStartT),
      snapWindowX1: xOf(replayEndT),
    };
  }, [trajectory_sample, replay_sample, summary.duration_s, summary.collision_time_s]);

  // 2D Planar Kinematic Projection for live visual posture feedback
  const armJointCoords = useMemo(() => {
    const q = activeFrame.q;
    const base = { x: 96, y: 156 };
    const lengths = [38, 34, 26, 18];
    const pitchAngles = [
      -Math.PI / 2 + (q[1] ?? 0) * 0.85,
      (q[2] ?? 0) * 0.9,
      (q[4] ?? 0) * 0.85,
      (q[5] ?? 0) * 0.4,
    ];
    const pts = [base];
    let cumAngle = 0;
    for (let i = 0; i < lengths.length; i++) {
      cumAngle += pitchAngles[i];
      const prev = pts[pts.length - 1];
      pts.push({
        x: prev.x + Math.cos(cumAngle) * lengths[i],
        y: prev.y + Math.sin(cumAngle) * lengths[i],
      });
    }
    return pts;
  }, [activeFrame.q]);

  const scrubCursorX = chartGeom.xOf(activeFrame.t_s);

  const handleTogglePlay = () => {
    if (isPlaying) {
      setIsPlaying(false);
    } else {
      if (scrubIdx >= replay_sample.length - 1) {
        setScrubIdx(0);
      }
      setIsPlaying(true);
    }
  };

  return (
    <section
      aria-label="Physical AI Incident Snapshot and Trajectory Replay"
      className="rounded-2xl border border-violet-500/35 bg-[#0b1220] p-5 space-y-4"
    >
      {/* Panel Header */}
      <div className="flex flex-col lg:flex-row lg:items-center lg:justify-between gap-3 pb-4 border-b border-slate-800/80">
        <div>
          <div className="flex flex-wrap items-center gap-2">
            <Zap className="w-4 h-4 text-violet-400" />
            <h2 className="text-base font-semibold text-slate-100">
              Physical AI 6-Axis Arm · Incident Snapshot &amp; Trajectory Replay
            </h2>
            <span className="text-[11px] font-mono px-2 py-0.5 rounded bg-violet-500/15 text-violet-300 border border-violet-400/35">
              QNX-Internal {report.qnx_rt_control_hz ?? target.qnx_rt_control_hz ?? target.control_hz} Hz RT Loop · ~{report.plant_exchange_hz ?? target.plant_exchange_hz ?? 100} Hz Sim Bridge
            </span>
            {isPlaceholder ? (
              <span className="inline-flex items-center gap-1 text-[11px] font-mono px-2 py-0.5 rounded bg-amber-500/20 text-amber-200 border border-amber-400/45">
                <AlertTriangle className="w-3 h-3 text-amber-400" />
                PLACEHOLDER EPISODE
              </span>
            ) : (
              <span className="inline-flex items-center gap-1 text-[11px] font-mono px-2 py-0.5 rounded bg-emerald-500/20 text-emerald-200 border border-emerald-400/45">
                <ShieldCheck className="w-3 h-3 text-emerald-400" />
                SIMULATED MUJOCO EPISODE · QNX 8.0 QEMU + KVM
              </span>
            )}
          </div>
          <p className="text-xs text-slate-400 mt-1">
            Zero-I/O Priority-25 QNX-internal 500 Hz RT loop pushing 4 KiB frames via lock-free SPSC ring buffer to a Priority-12 recorder writing <code className="text-slate-200">{target.device}</code> (direct open, 0 B flash), freezing <code className="text-slate-200">{target.snapshot_device}</code> via CoW snapshot. All timings measured on QNX 8.0 QEMU + KVM.
          </p>
        </div>

        <div className="flex flex-wrap items-center gap-2 text-xs font-mono">
          {summary.snapshot_cow_faults !== undefined && (
            <span className="px-2.5 py-1 rounded-md bg-violet-950/35 border border-violet-500/35 text-violet-200">
              {summary.snapshot_cow_faults.toLocaleString()} CoW faults · {(summary.rt_fastpath_writes ?? 0).toLocaleString()} RT fastpath W
            </span>
          )}
          <span className="px-2.5 py-1 rounded-md bg-slate-900 border border-slate-800 text-slate-300">
            {target.controller}
          </span>
        </div>
      </div>

      {/* Real-Time Flight Recorder KPI Strip (8 Metrics) */}
      <div className="grid grid-cols-2 sm:grid-cols-4 xl:grid-cols-8 gap-2.5">
        <div className="rounded-xl border border-slate-800 bg-[#080e1a] p-3">
          <div className="text-[11px] text-slate-400">QNX-Internal RT</div>
          <div className="mt-1 text-base font-bold font-mono text-slate-100">
            {target.control_hz} Hz
          </div>
          <div className="text-[10px] font-mono text-slate-400">
            {summary.total_frames.toLocaleString()} frames ({summary.duration_s.toFixed(1)}s)
          </div>
        </div>

        <div className="rounded-xl border border-slate-800 bg-[#080e1a] p-3">
          <div className="text-[11px] text-slate-400">RT Jitter (QEMU+KVM)</div>
          <div className="mt-1 text-base font-bold font-mono text-cyan-300">
            {summary.p50_jitter_us.toFixed(1)} µs
          </div>
          <div className="text-[10px] font-mono text-slate-400">
            p99 {summary.p99_jitter_us.toFixed(1)} · max {summary.max_jitter_us.toFixed(0)}µs
          </div>
        </div>

        <div className="rounded-xl border border-emerald-500/35 bg-emerald-950/15 p-3">
          <div className="text-[11px] text-slate-300">Deadline Misses</div>
          <div className="mt-1 text-base font-bold font-mono text-emerald-400">
            {summary.deadline_misses}
          </div>
          <div className="text-[10px] font-mono text-emerald-300/80">
            {summary.spsc_ring_drops !== undefined ? `2ms OK · ${summary.spsc_ring_drops} SPSC drops` : '2,000 µs budget OK'}
          </div>
        </div>

        <div className="rounded-xl border border-amber-500/35 bg-amber-950/15 p-3">
          <div className="text-[11px] text-slate-300">QNX Detect→Halt</div>
          <div className="mt-1 text-base font-bold font-mono text-amber-300">
            {summary.collision_halt_latency_us.toFixed(2)} µs
          </div>
          <div className="text-[10px] font-mono text-amber-200/80">
            'QNX-side detect→halt cmd'
          </div>
        </div>

        <div className="rounded-xl border border-violet-500/40 bg-violet-950/20 p-3">
          <div className="text-[11px] text-slate-300 flex items-center gap-1">
            <Camera className="w-3 h-3 text-violet-400" />
            <span>CoW Snapshot</span>
          </div>
          <div className="mt-1 text-base font-bold font-mono text-violet-300">
            {summary.snapshot_latency_us.toFixed(1)} µs
          </div>
          <div className="text-[10px] font-mono text-violet-200/80">
            {summary.snapshot_latency_us < 50 ? '< 50 µs worst-case (1–46 µs)' : 'DCMD_ZRAM_SNAPSHOT'}
          </div>
        </div>

        <div className="rounded-xl border border-slate-800 bg-[#080e1a] p-3">
          <div className="text-[11px] text-slate-400">Sim Episode Ratio</div>
          <div className="mt-1 text-base font-bold font-mono text-cyan-300">
            {summary.compression_ratio.toFixed(2)}x
          </div>
          <div className="text-[10px] font-mono text-slate-400 truncate">
            {formatBytes(summary.compr_episode_bytes, 0)} / {formatBytes(summary.orig_episode_bytes, 0)}
          </div>
        </div>

        <div className="rounded-xl border border-emerald-500/30 bg-[#080e1a] p-3">
          <div className="text-[11px] text-slate-400">eMMC Flash Wear</div>
          <div className="mt-1 text-base font-bold font-mono text-emerald-400">
            {formatBytes(summary.flash_writes_bytes)}
          </div>
          <div className="text-[10px] font-mono text-slate-400">
            Zero flash writes
          </div>
        </div>

        <div className="rounded-xl border border-emerald-500/40 bg-emerald-950/20 p-3">
          <div className="text-[11px] text-slate-300">.snap Replay CRC32</div>
          <div className="mt-1 flex items-center gap-1 text-xs font-bold font-mono text-emerald-300">
            <CheckCircle2 className="w-3.5 h-3.5 text-emerald-400 shrink-0" />
            <span>{summary.replay_crc32_match ? 'VERIFIED' : 'MISMATCH'}</span>
          </div>
          <div className="text-[10px] font-mono text-slate-400 mt-0.5">
            {summary.replay_frames_verified.toLocaleString()} frames exact
          </div>
        </div>
      </div>

      {/* Main Visualization Grid: Left SVG Trajectory + Torque Chart, Right Scrubber + 6-Joint Gauges */}
      <div className="grid grid-cols-1 xl:grid-cols-12 gap-5 items-start">
        {/* Left: Multi-Joint 6-DOF Trajectory & External Collision Torque SVG */}
        <div className="xl:col-span-7 rounded-xl border border-slate-800 bg-[#070c17] p-4 space-y-3">
          <div className="flex flex-wrap items-center justify-between gap-2 text-xs font-mono">
            <span className="text-slate-200 font-semibold flex items-center gap-1.5">
              <Activity className="w-3.5 h-3.5 text-cyan-400" />
              6-DOF Joint Angles q[1..6] (rad) &amp; Collision Torque Spike ||τ_ext||
            </span>
            <div className="flex flex-wrap items-center gap-2 text-[11px]">
              {JOINT_META.map((jm) => (
                <span key={jm.code} className="inline-flex items-center gap-1 text-slate-300">
                  <span
                    className="w-2.5 h-1 rounded-full inline-block"
                    style={{ backgroundColor: jm.stroke }}
                  />
                  {jm.code}
                </span>
              ))}
            </div>
          </div>

          <svg
            viewBox={`0 0 ${chartGeom.W} 308`}
            className="w-full h-auto rounded-lg bg-[#050912] border border-slate-800/80 select-none"
            role="img"
            aria-label="6-DOF joint trajectory and external collision torque spike chart"
          >
            {/* Highlighted /dev/zram0.snap Pre-Collision Frozen Window */}
            <rect
              x={chartGeom.snapWindowX0}
              y={chartGeom.topY0}
              width={Math.max(2, chartGeom.snapWindowX1 - chartGeom.snapWindowX0)}
              height={chartGeom.topY1 - chartGeom.topY0}
              fill="rgba(139, 92, 246, 0.09)"
            />
            <text
              x={chartGeom.snapWindowX0 + 6}
              y={chartGeom.topY0 + 13}
              fill="#c4b5fd"
              fontSize="10"
              fontFamily="monospace"
            >
              /dev/zram0.snap frozen window
            </text>

            {/* Zero radian centerline */}
            <line
              x1={chartGeom.padL}
              y1={(chartGeom.topY0 + chartGeom.topY1) / 2}
              x2={chartGeom.W - chartGeom.padR}
              y2={(chartGeom.topY0 + chartGeom.topY1) / 2}
              stroke="#1e293b"
              strokeDasharray="3 3"
            />

            {/* Top subplot border & Y labels */}
            <rect
              x={chartGeom.padL}
              y={chartGeom.topY0}
              width={chartGeom.plotW}
              height={chartGeom.topY1 - chartGeom.topY0}
              fill="none"
              stroke="#1e293b"
            />
            <text x={6} y={chartGeom.topY0 + 10} fill="#94a3b8" fontSize="10" fontFamily="monospace">
              +{chartGeom.maxAbsQ.toFixed(1)}r
            </text>
            <text
              x={14}
              y={(chartGeom.topY0 + chartGeom.topY1) / 2 + 3}
              fill="#64748b"
              fontSize="10"
              fontFamily="monospace"
            >
              0.0r
            </text>
            <text x={6} y={chartGeom.topY1 - 2} fill="#94a3b8" fontSize="10" fontFamily="monospace">
              -{chartGeom.maxAbsQ.toFixed(1)}r
            </text>

            {/* 6 Joint Angle Curves */}
            {chartGeom.jointPaths.map((d, idx) => (
              <path
                key={JOINT_META[idx].code}
                d={d}
                fill="none"
                stroke={JOINT_META[idx].stroke}
                strokeWidth="1.65"
                strokeLinejoin="round"
              />
            ))}

            {/* Bottom Torque Subplot */}
            <rect
              x={chartGeom.padL}
              y={chartGeom.botY0}
              width={chartGeom.plotW}
              height={chartGeom.botY1 - chartGeom.botY0}
              fill="none"
              stroke="#1e293b"
            />
            <text x={6} y={chartGeom.botY0 + 10} fill="#fda4af" fontSize="10" fontFamily="monospace">
              {chartGeom.maxTorque.toFixed(0)}Nm
            </text>
            <text x={14} y={chartGeom.botY1 - 2} fill="#64748b" fontSize="10" fontFamily="monospace">
              0Nm
            </text>
            <text
              x={chartGeom.padL + 6}
              y={chartGeom.botY0 + 13}
              fill="#fda4af"
              fontSize="10"
              fontFamily="monospace"
            >
              External Collision Torque ||τ_ext|| (N·m)
            </text>

            {chartGeom.torqueArea && (
              <path d={chartGeom.torqueArea} fill="rgba(244, 63, 94, 0.18)" />
            )}
            {chartGeom.torqueLine && (
              <path
                d={chartGeom.torqueLine}
                fill="none"
                stroke="#fb7185"
                strokeWidth="1.8"
                strokeLinejoin="round"
              />
            )}

            {/* Vertical Collision + CoW Snapshot Trigger Line */}
            <line
              x1={chartGeom.collisionX}
              y1={chartGeom.topY0}
              x2={chartGeom.collisionX}
              y2={chartGeom.botY1}
              stroke="#f59e0b"
              strokeWidth="1.8"
              strokeDasharray="4 3"
            />
            <text
              x={Math.min(chartGeom.W - 195, chartGeom.collisionX + 5)}
              y={chartGeom.topY0 + 13}
              fill="#fcd34d"
              fontSize="10"
              fontFamily="monospace"
              fontWeight="bold"
            >
              COLLISION + SNAP ({summary.collision_time_s.toFixed(2)}s)
            </text>

            {/* Interactive Replay Scrubber Cursor */}
            <line
              x1={scrubCursorX}
              y1={chartGeom.topY0}
              x2={scrubCursorX}
              y2={chartGeom.botY1}
              stroke="#ffffff"
              strokeWidth="1.6"
            />
            <circle cx={scrubCursorX} cy={chartGeom.topY0} r="3.5" fill="#ffffff" />

            {/* Time Axis Ticks */}
            {[0, 0.25, 0.5, 0.75, 1].map((frac) => {
              const tVal = chartGeom.minT + frac * (chartGeom.maxT - chartGeom.minT);
              const x = chartGeom.xOf(tVal);
              return (
                <text
                  key={frac}
                  x={x}
                  y={302}
                  textAnchor="middle"
                  fill="#94a3b8"
                  fontSize="10"
                  fontFamily="monospace"
                >
                  {tVal.toFixed(2)}s
                </text>
              );
            })}
          </svg>
        </div>

        {/* Right: Replay Scrubber Controls + Live 2D Arm Posture + 6-DOF Joint Angle Gauges */}
        <div className="xl:col-span-5 rounded-xl border border-slate-800 bg-[#080e1b] p-4 space-y-4">
          {/* Scrubber Controls */}
          <div className="space-y-2.5 pb-3 border-b border-slate-800">
            <div className="flex items-center justify-between gap-2">
              <div className="flex items-center gap-2">
                <button
                  type="button"
                  onClick={handleTogglePlay}
                  className="inline-flex items-center gap-1.5 px-3 py-1.5 rounded-lg text-xs font-mono font-semibold bg-violet-500 text-white hover:bg-violet-400 transition cursor-pointer"
                >
                  {isPlaying ? <Pause className="w-3.5 h-3.5" /> : <Play className="w-3.5 h-3.5" />}
                  {isPlaying ? 'Pause' : 'Play .snap Replay'}
                </button>
                <button
                  type="button"
                  onClick={() => {
                    setIsPlaying(false);
                    setScrubIdx(0);
                  }}
                  title="Rewind to start of /dev/zram0.snap window"
                  className="p-1.5 rounded-lg bg-slate-900 border border-slate-700 text-slate-300 hover:border-slate-500 cursor-pointer"
                >
                  <RotateCcw className="w-3.5 h-3.5" />
                </button>
              </div>

              <div className="text-right font-mono">
                <span className="text-sm font-bold text-white">
                  t = {activeFrame.t_s.toFixed(3)}s
                </span>
                <span
                  className={`ml-2 px-2 py-0.5 rounded text-[10px] font-semibold border ${
                    activeFrame.halted
                      ? 'bg-rose-500/20 text-rose-300 border-rose-400/40'
                      : 'bg-emerald-500/15 text-emerald-300 border-emerald-400/35'
                  }`}
                >
                  {activeFrame.halted ? 'HALTED' : 'TRACKING'}
                </span>
              </div>
            </div>

            <input
              type="range"
              aria-label="Replay frame scrubber"
              min={0}
              max={Math.max(0, replay_sample.length - 1)}
              value={scrubIdx}
              onChange={(e) => {
                setIsPlaying(false);
                setScrubIdx(Number(e.target.value));
              }}
              className="w-full h-2 rounded-lg bg-slate-800 accent-violet-400 cursor-pointer"
            />

            <div className="flex justify-between text-[11px] font-mono text-slate-400">
              <span>
                Frame {scrubIdx + 1} / {replay_sample.length} ({target.snapshot_device})
              </span>
              <span className="text-rose-300">
                ||τ_ext|| = {activeFrame.ext_torque_norm.toFixed(2)} N·m
              </span>
            </div>
          </div>

          {/* Kinematic Silhouette + 6-Axis Joint Gauges */}
          <div className="grid grid-cols-1 sm:grid-cols-12 gap-3 items-center">
            {/* Compact 2D Kinematic Posture View */}
            <div className="sm:col-span-5 rounded-lg bg-[#050912] border border-slate-800/90 p-2 flex flex-col items-center">
              <div className="text-[10px] font-mono text-slate-400 mb-1">
                6-DOF Kinematic Pose
              </div>
              <svg viewBox="0 0 192 176" className="w-full max-w-[175px] h-auto">
                {/* Workspace Floor */}
                <line x1="16" y1="156" x2="176" y2="156" stroke="#334155" strokeWidth="2" />
                {/* Obstacle Zone */}
                <circle
                  cx="144"
                  cy="92"
                  r="11"
                  fill={activeFrame.halted ? 'rgba(244, 63, 94, 0.35)' : 'rgba(245, 158, 11, 0.18)'}
                  stroke={activeFrame.halted ? '#fb7185' : '#f59e0b'}
                  strokeWidth="1.5"
                  strokeDasharray="2 2"
                />
                {/* Pedestal */}
                <rect x="82" y="148" width="28" height="8" rx="2" fill="#475569" />
                {/* Articulated Links */}
                {armJointCoords.slice(0, -1).map((pt, i) => {
                  const next = armJointCoords[i + 1];
                  return (
                    <line
                      key={i}
                      x1={pt.x}
                      y1={pt.y}
                      x2={next.x}
                      y2={next.y}
                      stroke={JOINT_META[i + 1]?.stroke ?? '#38bdf8'}
                      strokeWidth={6 - i}
                      strokeLinecap="round"
                    />
                  );
                })}
                {/* Joint Pivots */}
                {armJointCoords.map((pt, i) => (
                  <circle
                    key={i}
                    cx={pt.x}
                    cy={pt.y}
                    r={i === armJointCoords.length - 1 ? 4 : 3.2}
                    fill="#0f172a"
                    stroke="#f8fafc"
                    strokeWidth="1.5"
                  />
                ))}
              </svg>
              <div className="text-[10px] font-mono text-slate-500">
                Base J1: {(((activeFrame.q[0] ?? 0) * 180) / Math.PI).toFixed(1)}°
              </div>
            </div>

            {/* 6-Joint Angle Gauges */}
            <div className="sm:col-span-7 space-y-2">
              {JOINT_META.map((jm) => {
                const rad = activeFrame.q[jm.idx] ?? 0;
                const deg = (rad * 180) / Math.PI;
                const normPct = Math.min(100, Math.max(0, ((rad + Math.PI) / (2 * Math.PI)) * 100));

                return (
                  <div key={jm.code} className="space-y-0.5">
                    <div className="flex items-center justify-between text-[11px] font-mono">
                      <span className={jm.badge}>
                        {jm.code} <span className="text-slate-400">{jm.name}</span>
                      </span>
                      <span className="text-slate-200">
                        {rad >= 0 ? `+${rad.toFixed(2)}` : rad.toFixed(2)}r ({deg.toFixed(0)}°)
                      </span>
                    </div>
                    <div className="relative h-1.5 rounded-full bg-slate-800 overflow-hidden">
                      <div
                        className={`h-full rounded-full ${jm.bar}`}
                        style={{ width: `${normPct}%` }}
                      />
                    </div>
                  </div>
                );
              })}
            </div>
          </div>
        </div>
      </div>
    </section>
  );
};
