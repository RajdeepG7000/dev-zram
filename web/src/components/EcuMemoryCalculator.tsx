import React, { useMemo, useState } from 'react';
import { Calculator, Car, Cpu } from 'lucide-react';
import type { RealDataBenchReport } from '../types/zram.ts';
import {
  computeEcuMemorySavings,
  type CompressionTier,
  type RealWorkloadKey,
  type RealWorkloadWeights,
} from '../utils/ecuCalculator.ts';

interface EcuMemoryCalculatorProps {
  realData: RealDataBenchReport;
}

const TARGET_PRESETS_MB = [
  { mb: 32, label: '32 MB · Zonal Gateway' },
  { mb: 128, label: '128 MB · ADAS Logger' },
  { mb: 512, label: '512 MB · Digital Cockpit' },
  { mb: 1024, label: '1 GB · Robotics Controller' },
  { mb: 2048, label: '2 GB · Domain ECU' },
];

const WORKLOAD_PRESETS: { name: string; weights: RealWorkloadWeights }[] = [
  {
    name: 'Automotive Cockpit + Logs',
    weights: {
      qnx_slog2: 25,
      qnx_traces: 20,
      qnx_binaries_cores: 20,
      public_can_bus: 20,
      robotics_telemetry: 5,
      control_media: 10,
    },
  },
  {
    name: 'ADAS + CAN Diagnostics',
    weights: {
      qnx_slog2: 20,
      qnx_traces: 25,
      qnx_binaries_cores: 10,
      public_can_bus: 35,
      robotics_telemetry: 0,
      control_media: 10,
    },
  },
  {
    name: 'Physical AI Robotics',
    weights: {
      qnx_slog2: 15,
      qnx_traces: 15,
      qnx_binaries_cores: 15,
      public_can_bus: 10,
      robotics_telemetry: 35,
      control_media: 10,
    },
  },
  {
    name: 'Heavy Camera Media (Control)',
    weights: {
      qnx_slog2: 10,
      qnx_traces: 10,
      qnx_binaries_cores: 10,
      public_can_bus: 10,
      robotics_telemetry: 10,
      control_media: 50,
    },
  },
];

const SLIDER_META: {
  key: RealWorkloadKey;
  shortLabel: string;
  colorClass: string;
}[] = [
  { key: 'qnx_slog2', shortLabel: 'QNX 8.0 slog2 System Logs', colorClass: 'accent-emerald-400' },
  { key: 'qnx_traces', shortLabel: 'QNX 8.0 Kernel Traces (.kev / text)', colorClass: 'accent-teal-400' },
  { key: 'qnx_binaries_cores', shortLabel: 'QNX 8.0 ELF Binaries & Core Dumps', colorClass: 'accent-sky-400' },
  { key: 'public_can_bus', shortLabel: 'Automotive CAN Bus Logs (Public)', colorClass: 'accent-cyan-400' },
  { key: 'robotics_telemetry', shortLabel: 'Robot Arm Telemetry (HF LeRobot)', colorClass: 'accent-violet-400' },
  { key: 'control_media', shortLabel: 'Compressed Camera Media (~1.0x Control)', colorClass: 'accent-amber-400' },
];

export const EcuMemoryCalculator: React.FC<EcuMemoryCalculatorProps> = ({ realData }) => {
  const [targetMb, setTargetMb] = useState<number>(512);
  const [tier, setTier] = useState<CompressionTier>('zstd');
  const [includeZeros, setIncludeZeros] = useState<boolean>(false);
  const [weights, setWeights] = useState<RealWorkloadWeights>(WORKLOAD_PRESETS[0].weights);

  const result = useMemo(
    () => computeEcuMemorySavings(targetMb, weights, realData, tier, includeZeros),
    [targetMb, weights, realData, tier, includeZeros]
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
          <div className="flex flex-wrap items-center gap-2">
            <Calculator className="w-4 h-4 text-cyan-400" />
            <h2 className="text-base font-semibold text-slate-100">
              Automotive &amp; Robotics ECU DRAM Sizing Calculator
            </h2>
            <span className="text-[11px] font-mono px-2 py-0.5 rounded bg-emerald-500/15 text-emerald-300 border border-emerald-400/35">
              Driven by Real-Data Ratios ({includeZeros ? 'with zeros' : 'non-zero pages'})
            </span>
          </div>
          <p className="text-xs text-slate-400 mt-1">
            Because <code className="text-slate-200">dev-zram</code> pre-allocates its fixed <code className="text-slate-200">mmap</code> arena upfront (like <code className="text-slate-200">devb-ram</code>), project <strong className="text-slate-200">Effective Capacity per Reserved MiB</strong> (and smaller upfront RAM carve-out needed) across <code className="text-slate-300">32 MB</code>–<code className="text-slate-300">2 GB</code> using real QNX 8.0 QEMU + KVM ratios.
          </p>
        </div>

        <div className="flex flex-wrap items-center gap-2 text-xs font-mono">
          <div className="inline-flex rounded-md border border-slate-700 overflow-hidden">
            <button
              type="button"
              onClick={() => setTier('lz4')}
              className={`px-2.5 py-1 cursor-pointer transition ${
                tier === 'lz4'
                  ? 'bg-emerald-500/25 text-emerald-200 font-semibold'
                  : 'bg-slate-900 text-slate-400 hover:text-slate-200'
              }`}
            >
              LZ4 Immediate
            </button>
            <button
              type="button"
              onClick={() => setTier('zstd')}
              className={`px-2.5 py-1 cursor-pointer transition border-l border-slate-700 ${
                tier === 'zstd'
                  ? 'bg-violet-500/25 text-violet-200 font-semibold'
                  : 'bg-slate-900 text-slate-400 hover:text-slate-200'
              }`}
            >
              Zstd-L3 Idle
            </button>
          </div>

          <button
            type="button"
            onClick={() => setIncludeZeros((v) => !v)}
            className="px-2.5 py-1 rounded-md bg-slate-900 border border-slate-700 text-slate-300 hover:border-cyan-400/50 cursor-pointer"
          >
            {includeZeros ? 'Mode: With Zeros' : 'Mode: Without Zeros'}
          </button>
        </div>
      </div>

      {/* Workload Mix Presets */}
      <div className="mt-3 flex flex-wrap items-center gap-1.5 text-xs font-mono">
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
                Real-Data Workload Mix (Auto-Normalized to 100%)
              </span>
              <span className="font-mono text-slate-400">
                {tier === 'zstd' ? 'Zstd-L3 Ratio' : 'LZ4 Ratio'}
              </span>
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
                        <span className="text-cyan-300">{slice.measuredRatio.toFixed(2)}x</span>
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
                  Upfront Carve-Out Avoided
                </div>
                <div className="mt-1 text-2xl font-bold font-mono text-emerald-400">
                  {result.dramSavedMb.toFixed(1)} MB
                </div>
                <div className="mt-0.5 text-xs font-mono text-emerald-300/90">
                  {result.dramSavedPct.toFixed(1)}% Smaller Arena vs Uncompressed
                </div>
              </div>

              <div className="rounded-xl border border-slate-800 bg-slate-900/80 p-3.5">
                <div className="text-[11px] font-medium text-slate-400">
                  Reserved Arena Needed
                </div>
                <div className="mt-1 text-xl font-bold font-mono text-slate-100">
                  {formatMbOrGb(result.totalPhysicalFootprintMb)}
                </div>
                <div className="mt-0.5 text-[11px] font-mono text-slate-400">
                  Incl. {result.metadataOverheadMb.toFixed(2)} MB 12-class slab + slot table
                </div>
              </div>

              <div className="rounded-xl border border-slate-800 bg-slate-900/80 p-3.5">
                <div className="text-[11px] font-medium text-slate-400">
                  Effective Capacity / MiB
                </div>
                <div className="mt-1 text-xl font-bold font-mono text-cyan-300">
                  {result.effectiveRatio.toFixed(2)}x
                </div>
                <div className="mt-0.5 text-[11px] font-mono text-slate-400">
                  {tier.toUpperCase()} · {includeZeros ? 'incl. zeros' : 'non-zero only'}
                </div>
              </div>
            </div>

            <div className="space-y-1.5">
              <div className="flex justify-between text-xs font-mono">
                <span className="text-slate-300">
                  Reserved Arena Footprint ({footprintSharePct.toFixed(1)}%)
                </span>
                <span className="text-emerald-400">
                  Capacity Gain vs 1:1 devb-ram ({result.dramSavedPct.toFixed(1)}%)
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
                    <th className="py-2 px-3">Real-Data Category</th>
                    <th className="py-2 px-2 text-right">Ratio</th>
                    <th className="py-2 px-2 text-right">Logical</th>
                    <th className="py-2 px-2 text-right">DRAM</th>
                    <th className="py-2 px-3 text-right">Saved</th>
                  </tr>
                </thead>
                <tbody className="divide-y divide-slate-800/70">
                  {result.slices.map((s) => (
                    <tr key={s.name} className="hover:bg-slate-900/40">
                      <td className="py-1.5 px-3 text-slate-200">
                        <div>{s.label}</div>
                        <div className="text-[10px] text-slate-500">{s.sourceBadge}</div>
                      </td>
                      <td className="py-1.5 px-2 text-right text-cyan-300">
                        {s.measuredRatio.toFixed(2)}x
                      </td>
                      <td className="py-1.5 px-2 text-right text-slate-300">
                        {s.logicalMb.toFixed(1)} MB
                      </td>
                      <td className="py-1.5 px-2 text-right text-sky-300">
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
              Ratios derived strictly by exact real-data category on QNX 8.0 QEMU + KVM + fixed 12-class zero-malloc slab & slot-table accounting (compressed camera media stays ~1.00x).
            </span>
          </div>
        </div>
      </div>
    </section>
  );
};
