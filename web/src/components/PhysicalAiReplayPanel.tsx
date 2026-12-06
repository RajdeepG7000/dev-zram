import React, { useEffect, useMemo, useState } from 'react';
import type { ParsedPhysicalAiDataset } from '../types/zram.ts';
import { formatBytes } from '../utils/formatters.ts';

interface PhysicalAiReplayPanelProps {
  dataset: ParsedPhysicalAiDataset;
}

const JOINT_META = [
  { idx: 0, code: 'J1', name: 'Base yaw', stroke: '#2bd48f' },
  { idx: 1, code: 'J2', name: 'Shoulder pitch', stroke: '#4da3ff' },
  { idx: 2, code: 'J3', name: 'Elbow pitch', stroke: '#b48ead' },
  { idx: 3, code: 'J4', name: 'Forearm roll', stroke: '#7aa2f7' },
  { idx: 4, code: 'J5', name: 'Wrist pitch', stroke: '#e0a458' },
  { idx: 5, code: 'J6', name: 'Tool flange', stroke: '#9aa2b1' },
];

export const PhysicalAiReplayPanel: React.FC<PhysicalAiReplayPanelProps> = ({ dataset }) => {
  const { report, isPlaceholder } = dataset;
  const { target, summary, trajectory_sample, replay_sample } = report;

  const [scrubIdx, setScrubIdx] = useState<number>(() =>
    Math.max(0, replay_sample.length - 1)
  );
  const [isPlaying, setIsPlaying] = useState<boolean>(false);

  useEffect(() => {
    setIsPlaying(false);
    setScrubIdx(Math.max(0, replay_sample.length - 1));
  }, [replay_sample]);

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

  const chartGeom = useMemo(() => {
    const W = 780;
    const padL = 48;
    const padR = 16;
    const plotW = W - padL - padR;

    const topY0 = 16;
    const topY1 = 176;
    const topH = topY1 - topY0;

    const botY0 = 206;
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
      jointPaths,
      torqueLine,
      torqueArea,
      collisionX: xOf(summary.collision_time_s),
      snapWindowX0: xOf(replayStartT),
      snapWindowX1: xOf(replayEndT),
    };
  }, [trajectory_sample, replay_sample, summary.duration_s, summary.collision_time_s]);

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
      aria-label="6-axis arm flight recorder and snapshot replay"
      className="border border-[#22262e] bg-[#121519] rounded-[2px]"
    >
      {/* Header */}
      <div className="px-4 py-3 border-b border-[#22262e] flex flex-col lg:flex-row lg:items-baseline lg:justify-between gap-2">
        <div>
          <h2 className="text-sm font-semibold text-[#e6e9ef]">
            Example client: 6-DOF arm flight recorder &amp; CoW snapshot replay (simulated episode)
          </h2>
          <p className="text-xs text-[#9aa2b1] mt-0.5">
            Priority-25 QNX-internal {report.qnx_rt_control_hz ?? target.qnx_rt_control_hz ?? target.control_hz} Hz control loop (~{report.plant_exchange_hz ?? target.plant_exchange_hz ?? 100} Hz MuJoCo bridge) pushing frames over a lock-free SPSC ring to <code>{target.device}</code>, freezing <code>{target.snapshot_device}</code> on collision.
          </p>
        </div>

        <div className="flex flex-wrap items-center gap-4 text-[11px] font-mono text-[#9aa2b1] shrink-0">
          {isPlaceholder && <span className="text-[#e0a458]">preview fixture</span>}
          <span>{target.controller}</span>
          <span className="text-[#68707e]">Measured on QNX 8.0 QEMU + KVM</span>
        </div>
      </div>

      {/* 8-Column Hairline Readout Strip */}
      <div className="grid grid-cols-2 sm:grid-cols-4 xl:grid-cols-8 border-b border-[#22262e] divide-y sm:divide-y-0 sm:divide-x divide-[#22262e] font-mono text-xs">
        <div className="p-3">
          <div className="text-[11px] font-sans text-[#9aa2b1]">Control rate</div>
          <div className="mt-0.5 font-semibold text-[#e6e9ef]">{target.control_hz} Hz</div>
          <div className="text-[10px] text-[#68707e]">
            {summary.total_frames.toLocaleString()} frames ({summary.duration_s.toFixed(1)}s)
          </div>
        </div>

        <div className="p-3">
          <div className="text-[11px] font-sans text-[#9aa2b1]">Loop jitter</div>
          <div className="mt-0.5 font-semibold text-[#e6e9ef]">
            p50 {summary.p50_jitter_us.toFixed(1)} µs
          </div>
          <div className="text-[10px] text-[#68707e]">
            p99 {summary.p99_jitter_us.toFixed(1)} · max {summary.max_jitter_us.toFixed(0)} µs
          </div>
        </div>

        <div className="p-3">
          <div className="text-[11px] font-sans text-[#9aa2b1]">Deadline misses</div>
          <div className="mt-0.5 font-semibold text-[#2bd48f]">{summary.deadline_misses}</div>
          <div className="text-[10px] text-[#68707e]">
            {summary.spsc_ring_drops ?? 0} SPSC drops
          </div>
        </div>

        <div className="p-3">
          <div className="text-[11px] font-sans text-[#9aa2b1]">QNX detect→halt</div>
          <div className="mt-0.5 font-semibold text-[#e6e9ef]">
            {summary.collision_halt_latency_us.toFixed(2)} µs
          </div>
          <div className="text-[10px] text-[#68707e]">internal QNX path</div>
        </div>

        <div className="p-3">
          <div className="text-[11px] font-sans text-[#9aa2b1]">CoW snapshot</div>
          <div className="mt-0.5 font-semibold text-[#e6e9ef]">
            {summary.snapshot_latency_us.toFixed(1)} µs
          </div>
          <div className="text-[10px] text-[#68707e]">
            {(summary.snapshot_cow_faults ?? 0).toLocaleString()} CoW faults
          </div>
        </div>

        <div className="p-3">
          <div className="text-[11px] font-sans text-[#9aa2b1]">Ring ratio</div>
          <div className="mt-0.5 font-semibold text-[#e6e9ef]">
            {summary.compression_ratio.toFixed(2)}x
          </div>
          <div className="text-[10px] text-[#68707e] truncate">
            {formatBytes(summary.compr_episode_bytes, 0)} / {formatBytes(summary.orig_episode_bytes, 0)}
          </div>
        </div>

        <div className="p-3">
          <div className="text-[11px] font-sans text-[#9aa2b1]">Flash writes</div>
          <div className="mt-0.5 font-semibold text-[#2bd48f]">
            {formatBytes(summary.flash_writes_bytes)}
          </div>
          <div className="text-[10px] text-[#68707e]">RAM ring only</div>
        </div>

        <div className="p-3">
          <div className="text-[11px] font-sans text-[#9aa2b1]">Replay CRC32</div>
          <div className="mt-0.5 font-semibold text-[#2bd48f]">
            {summary.replay_crc32_match ? 'PASS' : 'FAIL'}
          </div>
          <div className="text-[10px] text-[#68707e]">
            {summary.replay_frames_verified.toLocaleString()} frames
          </div>
        </div>
      </div>

      {/* Oscilloscope Trace + Replay Scrubber */}
      <div className="grid grid-cols-1 xl:grid-cols-12 divide-y xl:divide-y-0 xl:divide-x divide-[#22262e]">
        {/* Left: Joint & Torque Oscilloscope */}
        <div className="xl:col-span-7 p-4 bg-[#080a0d] space-y-2.5">
          <div className="flex flex-wrap items-center justify-between gap-2 text-[11px] font-mono">
            <span className="text-[#9aa2b1]">
              Joint angles q[1..6] (rad) &amp; external torque norm ||τ_ext|| (N·m)
            </span>
            <div className="flex flex-wrap items-center gap-2.5 text-[10px]">
              {JOINT_META.map((jm) => (
                <span key={jm.code} className="inline-flex items-center gap-1 text-[#9aa2b1]">
                  <span
                    className="w-2.5 h-[2px] inline-block"
                    style={{ backgroundColor: jm.stroke }}
                  />
                  {jm.code}
                </span>
              ))}
            </div>
          </div>

          <svg
            viewBox={`0 0 ${chartGeom.W} 306`}
            className="w-full h-auto bg-[#080a0d] border border-[#22262e] select-none"
            role="img"
            aria-label="6-DOF joint trajectory and external collision torque chart"
          >
            {/* Snapshot Frozen Window */}
            <rect
              x={chartGeom.snapWindowX0}
              y={chartGeom.topY0}
              width={Math.max(2, chartGeom.snapWindowX1 - chartGeom.snapWindowX0)}
              height={chartGeom.topY1 - chartGeom.topY0}
              fill="rgba(43, 212, 143, 0.06)"
            />
            <text
              x={chartGeom.snapWindowX0 + 6}
              y={chartGeom.topY0 + 12}
              fill="#9aa2b1"
              fontSize="10"
              fontFamily="IBM Plex Mono, monospace"
            >
              /dev/zram0.snap window
            </text>

            {/* Zero centerline */}
            <line
              x1={chartGeom.padL}
              y1={(chartGeom.topY0 + chartGeom.topY1) / 2}
              x2={chartGeom.W - chartGeom.padR}
              y2={(chartGeom.topY0 + chartGeom.topY1) / 2}
              stroke="#22262e"
              strokeDasharray="2 3"
            />

            <rect
              x={chartGeom.padL}
              y={chartGeom.topY0}
              width={chartGeom.plotW}
              height={chartGeom.topY1 - chartGeom.topY0}
              fill="none"
              stroke="#22262e"
            />
            <text x={6} y={chartGeom.topY0 + 9} fill="#68707e" fontSize="10" fontFamily="IBM Plex Mono, monospace">
              +{chartGeom.maxAbsQ.toFixed(1)}r
            </text>
            <text
              x={12}
              y={(chartGeom.topY0 + chartGeom.topY1) / 2 + 3}
              fill="#68707e"
              fontSize="10"
              fontFamily="IBM Plex Mono, monospace"
            >
              0.0r
            </text>
            <text x={6} y={chartGeom.topY1 - 2} fill="#68707e" fontSize="10" fontFamily="IBM Plex Mono, monospace">
              -{chartGeom.maxAbsQ.toFixed(1)}r
            </text>

            {chartGeom.jointPaths.map((d, idx) => (
              <path
                key={JOINT_META[idx].code}
                d={d}
                fill="none"
                stroke={JOINT_META[idx].stroke}
                strokeWidth="1.4"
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
              stroke="#22262e"
            />
            <text x={6} y={chartGeom.botY0 + 10} fill="#e06c75" fontSize="10" fontFamily="IBM Plex Mono, monospace">
              {chartGeom.maxTorque.toFixed(0)}Nm
            </text>
            <text x={14} y={chartGeom.botY1 - 2} fill="#68707e" fontSize="10" fontFamily="IBM Plex Mono, monospace">
              0Nm
            </text>
            <text
              x={chartGeom.padL + 6}
              y={chartGeom.botY0 + 12}
              fill="#9aa2b1"
              fontSize="10"
              fontFamily="IBM Plex Mono, monospace"
            >
              External collision torque ||τ_ext|| (N·m)
            </text>

            {chartGeom.torqueArea && (
              <path d={chartGeom.torqueArea} fill="rgba(224, 108, 117, 0.14)" />
            )}
            {chartGeom.torqueLine && (
              <path
                d={chartGeom.torqueLine}
                fill="none"
                stroke="#e06c75"
                strokeWidth="1.5"
                strokeLinejoin="round"
              />
            )}

            {/* Collision Trigger Line */}
            <line
              x1={chartGeom.collisionX}
              y1={chartGeom.topY0}
              x2={chartGeom.collisionX}
              y2={chartGeom.botY1}
              stroke="#e0a458"
              strokeWidth="1.4"
              strokeDasharray="3 3"
            />
            <text
              x={Math.min(chartGeom.W - 185, chartGeom.collisionX + 5)}
              y={chartGeom.topY0 + 12}
              fill="#e0a458"
              fontSize="10"
              fontFamily="IBM Plex Mono, monospace"
            >
              collision @ {summary.collision_time_s.toFixed(2)}s
            </text>

            {/* Scrubber Cursor */}
            <line
              x1={scrubCursorX}
              y1={chartGeom.topY0}
              x2={scrubCursorX}
              y2={chartGeom.botY1}
              stroke="#e6e9ef"
              strokeWidth="1.2"
            />

            {[0, 0.25, 0.5, 0.75, 1].map((frac) => {
              const tVal = chartGeom.minT + frac * (chartGeom.maxT - chartGeom.minT);
              const x = chartGeom.xOf(tVal);
              return (
                <text
                  key={frac}
                  x={x}
                  y={301}
                  textAnchor="middle"
                  fill="#68707e"
                  fontSize="10"
                  fontFamily="IBM Plex Mono, monospace"
                >
                  {tVal.toFixed(2)}s
                </text>
              );
            })}
          </svg>
        </div>

        {/* Right: Scrubber + 2D Pose + Joint Readout Table */}
        <div className="xl:col-span-5 p-4 flex flex-col justify-between space-y-4 bg-[#121519]">
          <div className="space-y-2.5 pb-3 border-b border-[#22262e]">
            <div className="flex items-center justify-between gap-2">
              <div className="flex items-center gap-1.5">
                <button
                  type="button"
                  onClick={handleTogglePlay}
                  className="px-3 py-1 border border-[#343a46] bg-[#181c22] hover:border-[#2bd48f] text-xs font-mono text-[#e6e9ef] cursor-pointer transition-colors"
                >
                  {isPlaying ? 'Pause' : 'Play .snap'}
                </button>
                <button
                  type="button"
                  onClick={() => {
                    setIsPlaying(false);
                    setScrubIdx(0);
                  }}
                  className="px-2.5 py-1 border border-[#22262e] bg-[#080a0d] hover:border-[#343a46] text-xs font-mono text-[#9aa2b1] cursor-pointer"
                >
                  Rewind
                </button>
              </div>

              <div className="text-right font-mono text-xs">
                <span className="text-[#e6e9ef] font-semibold">
                  t = {activeFrame.t_s.toFixed(3)}s
                </span>
                <span
                  className={`ml-2 text-[11px] ${
                    activeFrame.halted ? 'text-[#e06c75]' : 'text-[#2bd48f]'
                  }`}
                >
                  [{activeFrame.halted ? 'HALTED' : 'TRACKING'}]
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
              className="w-full h-1.5 bg-[#080a0d] accent-[#2bd48f] cursor-pointer"
            />

            <div className="flex justify-between text-[11px] font-mono text-[#9aa2b1]">
              <span>
                frame {scrubIdx + 1} / {replay_sample.length} ({target.snapshot_device})
              </span>
              <span>||τ_ext|| = {activeFrame.ext_torque_norm.toFixed(2)} N·m</span>
            </div>
          </div>

          <div className="grid grid-cols-1 sm:grid-cols-12 gap-3 items-center">
            <div className="sm:col-span-5 bg-[#080a0d] border border-[#22262e] p-2 flex flex-col items-center">
              <div className="text-[10px] font-mono text-[#68707e] mb-1">PLANAR PROJECTION</div>
              <svg viewBox="0 0 192 176" className="w-full max-w-[170px] h-auto">
                <line x1="16" y1="156" x2="176" y2="156" stroke="#343a46" strokeWidth="1.5" />
                <circle
                  cx="144"
                  cy="92"
                  r="11"
                  fill={activeFrame.halted ? 'rgba(224, 108, 117, 0.28)' : 'rgba(224, 164, 88, 0.14)'}
                  stroke={activeFrame.halted ? '#e06c75' : '#e0a458'}
                  strokeWidth="1.2"
                  strokeDasharray="2 2"
                />
                <rect x="82" y="148" width="28" height="8" fill="#343a46" />
                {armJointCoords.slice(0, -1).map((pt, i) => {
                  const next = armJointCoords[i + 1];
                  return (
                    <line
                      key={i}
                      x1={pt.x}
                      y1={pt.y}
                      x2={next.x}
                      y2={next.y}
                      stroke="#9aa2b1"
                      strokeWidth={5 - i * 0.8}
                      strokeLinecap="square"
                    />
                  );
                })}
                {armJointCoords.map((pt, i) => (
                  <circle
                    key={i}
                    cx={pt.x}
                    cy={pt.y}
                    r={i === armJointCoords.length - 1 ? 3.5 : 2.8}
                    fill="#0c0e11"
                    stroke="#2bd48f"
                    strokeWidth="1.4"
                  />
                ))}
              </svg>
              <div className="text-[10px] font-mono text-[#68707e]">
                J1 yaw: {(((activeFrame.q[0] ?? 0) * 180) / Math.PI).toFixed(1)}°
              </div>
            </div>

            <div className="sm:col-span-7 space-y-2">
              {JOINT_META.map((jm) => {
                const rad = activeFrame.q[jm.idx] ?? 0;
                const deg = (rad * 180) / Math.PI;
                const normPct = Math.min(100, Math.max(0, ((rad + Math.PI) / (2 * Math.PI)) * 100));

                return (
                  <div key={jm.code} className="space-y-0.5">
                    <div className="flex items-center justify-between text-[11px] font-mono">
                      <span className="text-[#9aa2b1]">
                        <strong className="text-[#e6e9ef] font-medium">{jm.code}</strong> {jm.name}
                      </span>
                      <span className="text-[#e6e9ef]">
                        {rad >= 0 ? `+${rad.toFixed(2)}` : rad.toFixed(2)}r ({deg.toFixed(0)}°)
                      </span>
                    </div>
                    <div className="h-1 bg-[#080a0d] border border-[#22262e]">
                      <div
                        className="h-full"
                        style={{ width: `${normPct}%`, backgroundColor: jm.stroke }}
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
