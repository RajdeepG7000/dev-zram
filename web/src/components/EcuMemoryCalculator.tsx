import React, { useMemo, useState } from 'react';
import { Calculator, Car, Cpu } from 'lucide-react';
import type { ZramWorkloadProfile } from '../types/zram.ts';
import {
  computeEcuMemorySavings,
  type WorkloadWeights,
} from '../utils/ecuCalculator.ts';

interface EcuMemoryCalculatorProps {
  profiles: ZramWorkloadProfile[];
}

const TARGET_PRESETS_MB = [
  { mb: 32, label: '32 MB · Zonal Gateway' },
  { mb: 128, label: '128 MB · ADAS Radar' },
  { mb: 512, label: '512 MB · Digital Cockpit' },
  { mb: 1024, label: '1 GB · Physical AI Arm' },
  { mb: 2048, label: '2 GB · Domain ECU' },
];

const WORKLOAD_PRESETS: { name: string; weights: WorkloadWeights }[] = [
  {
    name: 'Physical AI 6-DOF Arm',
    weights: {
      zero_bss: 15,
      can_telemetry: 15,
      qnx_slog2: 15,
      robot_episode: 35,
      elf_binary: 15,
      random_entropy: 5,
    },
  },
  {
    name: 'Digital Cockpit IVI',
    weights: {
      zero_bss: 20,
      can_telemetry: 20,
      qnx_slog2: 25,
      robot_episode: 5,
      elf_binary: 20,
      random_entropy: 10,
    },
  },
  {
    name: 'ADAS + CAN-FD Logger',
    weights: {
      zero_bss: 15,
      can_telemetry: 40,
      qnx_slog2: 25,
      robot_episode: 5,
      elf_binary: 10,
      random_entropy: 5,
    },
  },
  {
    name: 'Balanced Embedded',
    weights: {
      zero_bss: 18,
      can_telemetry: 18,
      qnx_slog2: 18,
      robot_episode: 18,
      elf_binary: 14,
      random_entropy: 14,
    },
  },
];

const SLIDER_META: {
  key: keyof WorkloadWeights;
  shortLabel: string;
  colorClass: string;
}[] = [
  { key: 'zero_bss', shortLabel: 'Zero-Filled BSS / Sparse Heap', colorClass: 'accent-cyan-400' },
  { key: 'can_telemetry', shortLabel: 'CAN-FD / Sensor Telemetry', colorClass: 'accent-emerald-400' },
  { key: 'qnx_slog2', shortLabel: 'QNX slog2 System Ring Buffers', colorClass: 'accent-teal-400' },
  { key: 'robot_episode', shortLabel: 'Physical AI 500Hz Episode', colorClass: 'accent-violet-400' },
  { key: 'elf_binary', shortLabel: 'ELF64 Binaries & Shared Libs', colorClass: 'accent-sky-400' },
  { key: 'random_entropy', shortLabel: 'Encrypted / High-Entropy Frames', colorClass: 'accent-amber-400' },
];

export const EcuMemoryCalculator: React.FC<EcuMemoryCalculatorProps> = ({ profiles }) => {
  const [targetMb, setTargetMb] = useState<number>(512);
  const [weights, setWeights] = useState<WorkloadWeights>(WORKLOAD_PRESETS[0].weights);

  const result = useMemo(
    () => computeEcuMemorySavings(targetMb, weights, profiles),
    [targetMb, weights, profiles]
  );

  const footprintSharePct = Math.min(
    100,
    Math.max(1, (result.totalPhysicalFootprintMb / result.targetLogicalMb) * 100)
  );

  const formatMbOrGb = (mb: number): string => {
    if (mb >= 1024) {
      return `${(mb / 1024).toFixed(2)} GB (${Math.round(mb)} MB)`;
    }
    return `${mb.toFixed(1)} MB`;
  };

  return (
    <section
      aria-label="Automotive and Robotics ECU Memory Calculator"
      className="rounded-2xl border border-slate-800/90 bg-[#0b1220] p-5"
    >
      <div className="flex flex-col lg:flex-row lg:items-center lg:justify-between gap-3 pb-4 border-b border-slate-800/80">
        <div>
          <div className="flex items-center gap-2">
            <Calculator className="w-4 h-4 text-cyan-400" />
            <h2 className="text-base font-semibold text-slate-100">
              Automotive &amp; Physical AI Robotics DRAM Sizing Calculator
            </h2>
          </div>
          <p className="text-xs text-slate-400 mt-1">
            Project live physical DRAM savings from <code className="text-slate-300">32 MB</code> to{' '}
            <code className="text-slate-300">2 GB</code> using the measured QNX OS 8.0 compression ratios across all 6 embedded profiles.
          </p>
        </div>

        <div className="flex flex-wrap items-center gap-1.5 text-xs font-mono">
          {WORKLOAD_PRESETS.map((preset) => (
            <button
              key={preset.name}
              type="button"
              onClick={() => setWeights(preset.weights)}
              className="px-2.5 py-1 rounded-md bg-slate-900 border border-slate-700 text-slate-300 hover:border-cyan-400/50 hover:text-cyan-200 transition cursor-pointer"
            >
              {preset.name}
            </button>
          ))}
        </div>
      </div>

      <div className="mt-4 grid grid-cols-1 xl:grid-cols-12 gap-5">
        <div className="xl:col-span-6 space-y-4">
          <div className="rounded-xl bg-[#080e1a] border border-slate-800 p-4 space-y-3">
            <div className="flex items-center justify-between">
              <label
                htmlFor="ecu-ram-slider"
                className="text-xs font-semibold uppercase tracking-wider text-slate-300 flex items-center gap-1.5"
              >
                <Car className="w-3.5 h-3.5 text-cyan-400" />
                ECU /dev/zram0 Logical Target
              </label>
              <span className="text-base font-bold font-mono text-cyan-300">
                {targetMb >= 1024
                  ? `${(targetMb / 1024).toFixed(2)} GB (${targetMb} MB)`
                  : `${targetMb} MB`}
              </span>
            </div>

            <input
              id="ecu-ram-slider"
              type="range"
              min={32}
              max={2048}
              step={16}
              value={targetMb}
              onChange={(e) => setTargetMb(Number(e.target.value))}
              className="w-full h-2 rounded-lg bg-slate-800 accent-cyan-400 cursor-pointer"
            />

            <div className="flex flex-wrap gap-1.5 pt-1">
              {TARGET_PRESETS_MB.map((preset) => (
                <button
                  key={preset.mb}
                  type="button"
                  onClick={() => setTargetMb(preset.mb)}
                  className={`px-2 py-1 rounded text-[11px] font-mono border transition cursor-pointer ${
                    targetMb === preset.mb
                      ? 'bg-cyan-500/20 text-cyan-200 border-cyan-400/60'
                      : 'bg-slate-900 text-slate-400 border-slate-800 hover:border-slate-600'
                  }`}
                >
                  {preset.label}
                </button>
              ))}
            </div>
          </div>

          <div className="rounded-xl bg-[#080e1a] border border-slate-800 p-4 space-y-3">
            <div className="flex items-center justify-between text-xs">
              <span className="font-semibold uppercase tracking-wider text-slate-300">
                Workload Mix Distribution (Auto-Normalized to 100%)
              </span>
              <span className="font-mono text-slate-400">Relative Weight</span>
            </div>

            <div className="space-y-2">
              {SLIDER_META.map((meta, idx) => {
                const slice = result.slices[idx];
                return (
                  <div key={meta.key} className="space-y-0.5">
                    <div className="flex items-center justify-between text-xs font-mono">
                      <span className="text-slate-300">{meta.shortLabel}</span>
                      <span className="text-slate-400">
                        <strong className="text-slate-100">{slice.weightPct.toFixed(0)}%</strong> ·{' '}
                        {Number.isFinite(slice.measuredRatio) && slice.measuredRatio < 999
                          ? `${slice.measuredRatio.toFixed(2)}x`
                          : '0 B Dedup'}
                      </span>
                    </div>
                    <input
                      type="range"
                      min={0}
                      max={100}
                      step={5}
                      aria-label={meta.shortLabel}
                      value={weights[meta.key]}
                      onChange={(e) =>
                        setWeights((prev) => ({
                          ...prev,
                          [meta.key]: Number(e.target.value),
                        }))
                      }
                      className={`w-full h-1.5 rounded-lg bg-slate-800 cursor-pointer ${meta.colorClass}`}
                    />
                  </div>
                );
              })}
            </div>
          </div>
        </div>

        <div className="xl:col-span-6 rounded-xl bg-[#080e1a] border border-slate-800 p-4 flex flex-col justify-between space-y-4">
          <div className="space-y-4">
            <div className="grid grid-cols-1 sm:grid-cols-3 gap-3">
              <div className="rounded-xl border border-emerald-500/35 bg-emerald-950/20 p-3.5">
                <div className="text-[11px] font-medium text-emerald-200/80">
                  Live Physical DRAM Saved
                </div>
                <div className="mt-1 text-2xl font-bold font-mono text-emerald-400">
                  {result.dramSavedMb.toFixed(1)} MB
                </div>
                <div className="mt-0.5 text-xs font-mono text-emerald-300/90">
                  {result.dramSavedPct.toFixed(1)}% DRAM Reduction
                </div>
              </div>

              <div className="rounded-xl border border-slate-800 bg-slate-900/80 p-3.5">
                <div className="text-[11px] font-medium text-slate-400">
                  Physical DRAM Required
                </div>
                <div className="mt-1 text-xl font-bold font-mono text-slate-100">
                  {formatMbOrGb(result.totalPhysicalFootprintMb)}
                </div>
                <div className="mt-0.5 text-[11px] font-mono text-slate-400">
                  Incl. {result.metadataOverheadMb.toFixed(2)} MB page table
                </div>
              </div>

              <div className="rounded-xl border border-slate-800 bg-slate-900/80 p-3.5">
                <div className="text-[11px] font-medium text-slate-400">
                  Effective Fleet Ratio
                </div>
                <div className="mt-1 text-xl font-bold font-mono text-cyan-300">
                  {result.effectiveRatio.toFixed(2)}x
                </div>
                <div className="mt-0.5 text-[11px] font-mono text-slate-400">
                  For {result.targetLogicalMb} MB logical disk
                </div>
              </div>
            </div>

            <div className="space-y-1.5">
              <div className="flex justify-between text-xs font-mono">
                <span className="text-slate-300">
                  Physical DRAM Used ({footprintSharePct.toFixed(1)}%)
                </span>
                <span className="text-emerald-400">
                  Headroom Reclaimed ({result.dramSavedPct.toFixed(1)}%)
                </span>
              </div>
              <div className="h-3.5 w-full rounded-full bg-emerald-950/60 border border-emerald-500/30 overflow-hidden flex">
                <div
                  className="h-full bg-gradient-to-r from-sky-500 via-cyan-400 to-violet-400 transition-all duration-150"
                  style={{ width: `${footprintSharePct}%` }}
                />
              </div>
            </div>

            <div className="overflow-x-auto rounded-lg border border-slate-800/90">
              <table className="w-full text-left border-collapse text-xs font-mono">
                <thead>
                  <tr className="bg-slate-900/90 text-slate-400 border-b border-slate-800">
                    <th className="py-2 px-3">Profile</th>
                    <th className="py-2 px-2 text-right">Mix</th>
                    <th className="py-2 px-2 text-right">Logical</th>
                    <th className="py-2 px-2 text-right">DRAM</th>
                    <th className="py-2 px-3 text-right">Saved</th>
                  </tr>
                </thead>
                <tbody className="divide-y divide-slate-800/70">
                  {result.slices.map((s) => (
                    <tr key={s.name} className="hover:bg-slate-900/40">
                      <td className="py-1.5 px-3 text-slate-200">{s.name}</td>
                      <td className="py-1.5 px-2 text-right text-slate-400">
                        {s.weightPct.toFixed(0)}%
                      </td>
                      <td className="py-1.5 px-2 text-right text-slate-300">
                        {s.logicalMb.toFixed(1)} MB
                      </td>
                      <td className="py-1.5 px-2 text-right text-cyan-300">
                        {s.physicalMb.toFixed(1)} MB
                      </td>
                      <td className="py-1.5 px-3 text-right text-emerald-400">
                        {s.savedMb.toFixed(1)} MB
                      </td>
                    </tr>
                  ))}
                </tbody>
              </table>
            </div>
          </div>

          <div className="flex items-center gap-2 text-[11px] text-slate-400 pt-2 border-t border-slate-800/80">
            <Cpu className="w-3.5 h-3.5 text-cyan-400 shrink-0" />
            <span>
              Computed directly from active QNX 8.0 <code className="text-slate-300">zram-bench</code> profile ratios + 16 B/page CoW descriptor table.
            </span>
          </div>
        </div>
      </div>
    </section>
  );
};
