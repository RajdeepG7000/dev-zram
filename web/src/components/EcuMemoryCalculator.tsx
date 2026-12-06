import React, { useMemo, useState } from 'react';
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
  { mb: 32, label: '32 MB · Zonal' },
  { mb: 128, label: '128 MB · ADAS' },
  { mb: 512, label: '512 MB · Cockpit' },
  { mb: 1024, label: '1 GB · Robotics' },
  { mb: 2048, label: '2 GB · Domain' },
];

const WORKLOAD_PRESETS: { name: string; weights: RealWorkloadWeights }[] = [
  {
    name: 'Cockpit + logs',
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
    name: 'ADAS + CAN',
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
    name: 'Robotics telemetry',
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
    name: 'Camera-heavy (control)',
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

const SLIDER_META: { key: RealWorkloadKey; shortLabel: string }[] = [
  { key: 'qnx_slog2', shortLabel: 'QNX 8.0 slog2 system logs' },
  { key: 'qnx_traces', shortLabel: 'QNX 8.0 kernel traces (.kev / text)' },
  { key: 'qnx_binaries_cores', shortLabel: 'QNX 8.0 ELF binaries & core dumps' },
  { key: 'public_can_bus', shortLabel: 'Automotive CAN bus logs (public)' },
  { key: 'robotics_telemetry', shortLabel: 'Robot arm telemetry (HF LeRobot)' },
  { key: 'control_media', shortLabel: 'Compressed camera media (~1.0x control)' },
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
      aria-label="ECU arena sizing calculator"
      className="border border-[#22262e] bg-[#121519] rounded-[2px]"
    >
      <div className="px-4 py-3 border-b border-[#22262e] flex flex-col lg:flex-row lg:items-center lg:justify-between gap-2">
        <div>
          <h2 className="text-sm font-semibold text-[#e6e9ef]">
            ECU upfront arena sizing calculator
          </h2>
          <p className="text-xs text-[#9aa2b1] mt-0.5">
            Projects the upfront <code>mmap</code> reservation required to hold a given logical dataset, derived from measured QNX 8.0 real-data category ratios and 12-class slab accounting.
          </p>
        </div>

        <div className="flex flex-wrap items-center gap-2 text-[11px] font-mono shrink-0">
          <div className="inline-flex border border-[#22262e]">
            <button
              type="button"
              onClick={() => setTier('lz4')}
              className={`px-2.5 py-1 cursor-pointer transition-colors ${
                tier === 'lz4'
                  ? 'bg-[#e6e9ef] text-[#0c0e11] font-semibold'
                  : 'bg-[#080a0d] text-[#9aa2b1] hover:text-[#e6e9ef]'
              }`}
            >
              LZ4 fast
            </button>
            <button
              type="button"
              onClick={() => setTier('zstd')}
              className={`px-2.5 py-1 cursor-pointer transition-colors border-l border-[#22262e] ${
                tier === 'zstd'
                  ? 'bg-[#e6e9ef] text-[#0c0e11] font-semibold'
                  : 'bg-[#080a0d] text-[#9aa2b1] hover:text-[#e6e9ef]'
              }`}
            >
              Zstd-L3 idle
            </button>
          </div>

          <button
            type="button"
            onClick={() => setIncludeZeros((v) => !v)}
            className="px-2.5 py-1 border border-[#22262e] bg-[#080a0d] text-[#9aa2b1] hover:border-[#343a46] hover:text-[#e6e9ef] cursor-pointer"
          >
            {includeZeros ? 'Zero pages: included' : 'Zero pages: excluded'}
          </button>
        </div>
      </div>

      {/* Presets Strip */}
      <div className="px-4 py-2 border-b border-[#22262e] bg-[#080a0d] flex flex-wrap items-center gap-1.5 text-[11px] font-mono">
        <span className="text-[#68707e] mr-1">Mix preset:</span>
        {WORKLOAD_PRESETS.map((preset) => (
          <button
            key={preset.name}
            type="button"
            onClick={() => setWeights(preset.weights)}
            className="px-2 py-0.5 border border-[#22262e] bg-[#121519] text-[#9aa2b1] hover:border-[#343a46] hover:text-[#e6e9ef] cursor-pointer"
          >
            {preset.name}
          </button>
        ))}
      </div>

      <div className="grid grid-cols-1 xl:grid-cols-12 divide-y xl:divide-y-0 xl:divide-x divide-[#22262e]">
        {/* Left: Sliders */}
        <div className="xl:col-span-6 p-4 space-y-4">
          <div className="space-y-2.5 pb-4 border-b border-[#22262e]">
            <div className="flex items-center justify-between">
              <label htmlFor="ecu-ram-slider" className="text-xs font-medium text-[#e6e9ef]">
                Target logical capacity
              </label>
              <span className="text-sm font-semibold font-mono text-[#e6e9ef]">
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
              className="w-full h-1.5 bg-[#080a0d] accent-[#2bd48f] cursor-pointer"
            />

            <div className="flex flex-wrap gap-1 pt-0.5">
              {TARGET_PRESETS_MB.map((preset) => (
                <button
                  key={preset.mb}
                  type="button"
                  onClick={() => setTargetMb(preset.mb)}
                  className={`px-2 py-0.5 text-[11px] font-mono border cursor-pointer ${
                    targetMb === preset.mb
                      ? 'bg-[#181c22] text-[#2bd48f] border-[#2bd48f]'
                      : 'bg-[#080a0d] text-[#9aa2b1] border-[#22262e] hover:border-[#343a46]'
                  }`}
                >
                  {preset.label}
                </button>
              ))}
            </div>
          </div>

          <div className="space-y-2.5">
            <div className="flex items-center justify-between text-xs">
              <span className="font-medium text-[#e6e9ef]">
                Category mix (normalized to 100%)
              </span>
              <span className="font-mono text-[11px] text-[#68707e]">
                {tier === 'zstd' ? 'Zstd-L3' : 'LZ4'}
              </span>
            </div>

            <div className="space-y-2">
              {SLIDER_META.map((meta, idx) => {
                const slice = result.slices[idx];
                return (
                  <div key={meta.key} className="space-y-0.5">
                    <div className="flex items-center justify-between text-xs font-mono">
                      <span className="font-sans text-[#9aa2b1]">{meta.shortLabel}</span>
                      <span className="text-[#e6e9ef]">
                        {slice.weightPct.toFixed(0)}% ·{' '}
                        <span className="text-[#9aa2b1]">{slice.measuredRatio.toFixed(2)}x</span>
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
                      className="w-full h-1 bg-[#080a0d] accent-[#9aa2b1] cursor-pointer"
                    />
                  </div>
                );
              })}
            </div>
          </div>
        </div>

        {/* Right: Projected Arena Readout & Breakdown Table */}
        <div className="xl:col-span-6 flex flex-col justify-between">
          <div>
            <div className="grid grid-cols-1 sm:grid-cols-3 border-b border-[#22262e] divide-y sm:divide-y-0 sm:divide-x divide-[#22262e] font-mono">
              <div className="p-3.5">
                <div className="text-[11px] font-sans text-[#9aa2b1]">Upfront RAM avoided</div>
                <div className="mt-1 text-xl font-semibold text-[#2bd48f]">
                  {result.dramSavedMb.toFixed(1)} MB
                </div>
                <div className="mt-0.5 text-[11px] text-[#68707e]">
                  {result.dramSavedPct.toFixed(1)}% smaller vs. devb-ram
                </div>
              </div>

              <div className="p-3.5">
                <div className="text-[11px] font-sans text-[#9aa2b1]">Arena required</div>
                <div className="mt-1 text-lg font-semibold text-[#e6e9ef]">
                  {formatMbOrGb(result.totalPhysicalFootprintMb)}
                </div>
                <div className="mt-0.5 text-[11px] text-[#68707e]">
                  incl. {result.metadataOverheadMb.toFixed(2)} MB slab/slots
                </div>
              </div>

              <div className="p-3.5">
                <div className="text-[11px] font-sans text-[#9aa2b1]">Effective density</div>
                <div className="mt-1 text-lg font-semibold text-[#e6e9ef]">
                  {result.effectiveRatio.toFixed(2)}x
                </div>
                <div className="mt-0.5 text-[11px] text-[#68707e]">
                  {tier.toUpperCase()} · {includeZeros ? 'w/ zeros' : 'non-zero'}
                </div>
              </div>
            </div>

            <div className="px-4 py-3 border-b border-[#22262e] space-y-1.5">
              <div className="flex justify-between text-[11px] font-mono">
                <span className="text-[#9aa2b1]">
                  Arena footprint ({footprintSharePct.toFixed(1)}%)
                </span>
                <span className="text-[#2bd48f]">
                  Headroom vs. 1:1 raw ({result.dramSavedPct.toFixed(1)}%)
                </span>
              </div>
              <div className="h-2 w-full bg-[#080a0d] border border-[#22262e]">
                <div
                  className="h-full bg-[#2bd48f]"
                  style={{ width: `${footprintSharePct}%` }}
                />
              </div>
            </div>

            <table className="w-full text-left border-collapse text-[11px] font-mono">
              <thead>
                <tr className="bg-[#080a0d] text-[#9aa2b1] border-b border-[#22262e]">
                  <th className="py-2 px-4 font-medium">Category</th>
                  <th className="py-2 px-2 text-right font-medium">Ratio</th>
                  <th className="py-2 px-2 text-right font-medium">Logical</th>
                  <th className="py-2 px-2 text-right font-medium">Arena</th>
                  <th className="py-2 px-4 text-right font-medium">Avoided</th>
                </tr>
              </thead>
              <tbody className="divide-y divide-[#22262e]">
                {result.slices.map((s) => (
                  <tr key={s.name} className="hover:bg-[#181c22]/50">
                    <td className="py-1.5 px-4 text-[#e6e9ef] font-sans">
                      <div>{s.label}</div>
                    </td>
                    <td className="py-1.5 px-2 text-right text-[#9aa2b1]">
                      {s.measuredRatio.toFixed(2)}x
                    </td>
                    <td className="py-1.5 px-2 text-right text-[#9aa2b1]">
                      {s.logicalMb.toFixed(1)} MB
                    </td>
                    <td className="py-1.5 px-2 text-right text-[#e6e9ef]">
                      {s.physicalMb.toFixed(1)} MB
                    </td>
                    <td className="py-1.5 px-4 text-right text-[#2bd48f]">
                      {s.savedMb.toFixed(1)} MB
                    </td>
                  </tr>
                ))}
              </tbody>
            </table>
          </div>

          <div className="px-4 py-2 border-t border-[#22262e] bg-[#080a0d] text-[11px] font-mono text-[#68707e]">
            Camera media stays at ~1.00x; capacity gains come from logs, traces, CAN frames, and binaries.
          </div>
        </div>
      </div>
    </section>
  );
};
