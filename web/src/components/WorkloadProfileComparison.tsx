import React, { useMemo, useState } from 'react';
import { BarChart3, CheckCircle2, Clock, Gauge, Sparkles } from 'lucide-react';
import type { ZramWorkloadProfile } from '../types/zram.ts';
import { formatBytes } from '../utils/formatters.ts';

interface WorkloadProfileComparisonProps {
  profiles: ZramWorkloadProfile[];
  onRestoreBundledReport?: () => void;
}

type ViewTab = 'overview' | 'throughput' | 'latency' | 'compression';

function getProfileAccent(name: string): {
  badge: string;
  bar: string;
} {
  switch (name) {
    case 'zero_bss':
      return {
        badge: 'bg-cyan-500/15 text-cyan-300 border-cyan-400/35',
        bar: 'bg-cyan-400',
      };
    case 'can_telemetry':
      return {
        badge: 'bg-emerald-500/15 text-emerald-300 border-emerald-400/35',
        bar: 'bg-emerald-400',
      };
    case 'robot_episode':
      return {
        badge: 'bg-violet-500/15 text-violet-300 border-violet-400/40',
        bar: 'bg-violet-400',
      };
    case 'qnx_slog2':
      return {
        badge: 'bg-teal-500/15 text-teal-300 border-teal-400/35',
        bar: 'bg-teal-400',
      };
    case 'elf_binary':
      return {
        badge: 'bg-sky-500/15 text-sky-300 border-sky-400/35',
        bar: 'bg-sky-400',
      };
    case 'random_entropy':
      return {
        badge: 'bg-amber-500/15 text-amber-300 border-amber-400/35',
        bar: 'bg-amber-400',
      };
    default:
      return {
        badge: 'bg-slate-700/40 text-slate-300 border-slate-600',
        bar: 'bg-indigo-400',
      };
  }
}

export const WorkloadProfileComparison: React.FC<WorkloadProfileComparisonProps> = ({
  profiles,
  onRestoreBundledReport,
}) => {
  const [tab, setTab] = useState<ViewTab>('overview');

  const maxima = useMemo(() => {
    let maxMbps = 1;
    let maxLatencyUs = 1;
    let maxNonZeroRatio = 4;

    for (const p of profiles) {
      maxMbps = Math.max(maxMbps, p.write_mbps, p.read_mbps);
      maxLatencyUs = Math.max(
        maxLatencyUs,
        p.p50_write_us,
        p.p99_write_us,
        p.p50_read_us,
        p.p99_read_us
      );
      if (p.stored_bytes > 0 && Number.isFinite(p.ratio)) {
        maxNonZeroRatio = Math.max(maxNonZeroRatio, p.ratio);
      }
    }

    return { maxMbps, maxLatencyUs, maxNonZeroRatio };
  }, [profiles]);

  if (profiles.length === 0) {
    return (
      <section
        aria-label="Embedded Workload Profile Comparison"
        className="rounded-2xl border border-slate-800/90 bg-[#0b1220] p-5"
      >
        <div className="flex items-center justify-between gap-4">
          <div>
            <div className="flex items-center gap-2">
              <BarChart3 className="w-4 h-4 text-emerald-400" />
              <h2 className="text-base font-semibold text-slate-100">
                Embedded Workload Profile Comparison
              </h2>
            </div>
            <p className="text-xs text-slate-400 mt-1">
              Raw <code className="text-slate-200">/dev/zram0.stats</code> snapshots contain global device counters without per-profile <code className="text-slate-200">zram-bench</code> latency curves.
            </p>
          </div>
          {onRestoreBundledReport && (
            <button
              type="button"
              onClick={onRestoreBundledReport}
              className="px-3 py-1.5 rounded-lg text-xs font-mono bg-emerald-500/20 text-emerald-300 border border-emerald-400/40 hover:bg-emerald-500/30 cursor-pointer shrink-0"
            >
              Load Full Benchmark Report
            </button>
          )}
        </div>
      </section>
    );
  }

  return (
    <section
      aria-label="Embedded Workload Profile Comparison"
      className="rounded-2xl border border-slate-800/90 bg-[#0b1220] p-5"
    >
      <div className="flex flex-col md:flex-row md:items-center md:justify-between gap-3 pb-4 border-b border-slate-800/80">
        <div>
          <div className="flex items-center gap-2">
            <BarChart3 className="w-4 h-4 text-emerald-400" />
            <h2 className="text-base font-semibold text-slate-100">
              Synthetic Unit & Stress Test Profiles
            </h2>
            <span className="text-[11px] font-mono px-2 py-0.5 rounded bg-slate-800 text-slate-300 border border-slate-700">
              Synthetic Stress Suite · Measured on QNX 8.0 QEMU + KVM
            </span>
          </div>
          <p className="text-xs text-slate-400 mt-1">
            Deterministic unit &amp; stress profiles (CRC32, RMW, ENOSPC, CoW, discard) measured on QNX 8.0 QEMU + KVM — see Real-Data Benchmarks above for real corpus ratios. Already-compressed camera video/JPEG/H.264 achieves ~1.00x (raw 4 KiB fallback).
          </p>
        </div>

        <div className="flex flex-wrap items-center gap-1.5 text-xs font-mono">
          <button
            type="button"
            onClick={() => setTab('overview')}
            className={`px-2.5 py-1 rounded-md border transition cursor-pointer ${
              tab === 'overview'
                ? 'bg-slate-100 text-slate-900 border-white font-semibold'
                : 'bg-slate-900 text-slate-300 border-slate-700 hover:border-slate-500'
            }`}
          >
            All Metrics
          </button>
          <button
            type="button"
            onClick={() => setTab('throughput')}
            className={`px-2.5 py-1 rounded-md border inline-flex items-center gap-1 transition cursor-pointer ${
              tab === 'throughput'
                ? 'bg-sky-500/25 text-sky-200 border-sky-400'
                : 'bg-slate-900 text-slate-300 border-slate-700 hover:border-slate-500'
            }`}
          >
            <Gauge className="w-3.5 h-3.5" />
            Throughput
          </button>
          <button
            type="button"
            onClick={() => setTab('latency')}
            className={`px-2.5 py-1 rounded-md border inline-flex items-center gap-1 transition cursor-pointer ${
              tab === 'latency'
                ? 'bg-violet-500/25 text-violet-200 border-violet-400'
                : 'bg-slate-900 text-slate-300 border-slate-700 hover:border-slate-500'
            }`}
          >
            <Clock className="w-3.5 h-3.5" />
            p50/p99 Latency
          </button>
          <button
            type="button"
            onClick={() => setTab('compression')}
            className={`px-2.5 py-1 rounded-md border inline-flex items-center gap-1 transition cursor-pointer ${
              tab === 'compression'
                ? 'bg-emerald-500/25 text-emerald-200 border-emerald-400'
                : 'bg-slate-900 text-slate-300 border-slate-700 hover:border-slate-500'
            }`}
          >
            <Sparkles className="w-3.5 h-3.5" />
            Compression
          </button>
        </div>
      </div>

      <div className="mt-4 space-y-3">
        {profiles.map((p) => {
          const accent = getProfileAccent(p.name);
          const isZeroDedup = p.stored_bytes === 0 && p.input_bytes > 0;
          const storedSharePct =
            p.input_bytes > 0 ? Math.min(100, (p.stored_bytes / p.input_bytes) * 100) : 100;

          const writeBarPct = Math.min(100, (p.write_mbps / maxima.maxMbps) * 100);
          const readBarPct = Math.min(100, (p.read_mbps / maxima.maxMbps) * 100);

          const wP50Pct = Math.min(100, (p.p50_write_us / maxima.maxLatencyUs) * 100);
          const wP99Pct = Math.min(100, (p.p99_write_us / maxima.maxLatencyUs) * 100);
          const rP50Pct = Math.min(100, (p.p50_read_us / maxima.maxLatencyUs) * 100);
          const rP99Pct = Math.min(100, (p.p99_read_us / maxima.maxLatencyUs) * 100);

          return (
            <div
              key={p.name}
              className="rounded-xl border border-slate-800/90 bg-[#080e1a] p-4 hover:border-slate-700 transition"
            >
              <div className="flex flex-wrap items-center justify-between gap-2 mb-3">
                <div className="flex flex-wrap items-center gap-2">
                  <span
                    className={`px-2 py-0.5 rounded text-xs font-mono font-semibold border ${accent.badge}`}
                  >
                    {p.name}
                  </span>
                  <span className="text-sm font-medium text-slate-100">{p.label}</span>
                </div>

                <div className="flex items-center gap-3 text-xs font-mono">
                  <span className="text-slate-400">
                    {formatBytes(p.input_bytes)} →{' '}
                    <strong className="text-slate-100">{formatBytes(p.stored_bytes)}</strong>
                  </span>
                  <span className="px-2 py-0.5 rounded bg-slate-900 border border-slate-700 text-cyan-300 font-bold">
                    {isZeroDedup ? '∞ (0 B · Dedup)' : `${p.ratio.toFixed(2)}x`}
                  </span>
                  <span
                    className={`inline-flex items-center gap-1 px-2 py-0.5 rounded border ${
                      p.verified
                        ? 'bg-emerald-500/15 text-emerald-300 border-emerald-500/30'
                        : 'bg-rose-500/15 text-rose-300 border-rose-500/30'
                    }`}
                  >
                    <CheckCircle2 className="w-3 h-3" />
                    {p.verified ? 'CRC32 OK' : 'MISMATCH'}
                  </span>
                </div>
              </div>

              <div
                className={`grid gap-4 ${
                  tab === 'overview' ? 'grid-cols-1 lg:grid-cols-3' : 'grid-cols-1'
                }`}
              >
                {(tab === 'overview' || tab === 'compression') && (
                  <div className="rounded-lg bg-slate-900/65 border border-slate-800/80 p-3 space-y-2">
                    <div className="flex items-center justify-between text-[11px] font-mono text-slate-400">
                      <span>Physical Footprint vs 100% Raw</span>
                      <span className="text-emerald-300">
                        {isZeroDedup
                          ? '100.0% saved'
                          : `${Math.max(0, 100 - storedSharePct).toFixed(1)}% saved`}
                      </span>
                    </div>
                    <div className="h-2.5 w-full rounded-full bg-slate-800 overflow-hidden">
                      <div
                        className={`h-full rounded-full ${accent.bar}`}
                        style={{ width: `${isZeroDedup ? 1.5 : Math.max(2, storedSharePct)}%` }}
                      />
                    </div>
                    <div className="flex justify-between text-[11px] font-mono text-slate-400">
                      <span>Stored: {formatBytes(p.stored_bytes)}</span>
                      <span>Ratio: {p.ratio.toFixed(2)}x</span>
                    </div>
                  </div>
                )}

                {(tab === 'overview' || tab === 'throughput') && (
                  <div className="rounded-lg bg-slate-900/65 border border-slate-800/80 p-3 space-y-2">
                    <div className="text-[11px] font-mono text-slate-400">
                      Throughput (MB/s)
                    </div>
                    <div className="space-y-1.5">
                      <div className="grid grid-cols-[3.4rem_1fr_4.8rem] items-center gap-2 text-[11px] font-mono">
                        <span className="text-sky-300">Write</span>
                        <div className="h-2 rounded-full bg-slate-800 overflow-hidden">
                          <div
                            className="h-full bg-sky-400 rounded-full"
                            style={{ width: `${Math.max(3, writeBarPct)}%` }}
                          />
                        </div>
                        <span className="text-right text-slate-200">
                          {p.write_mbps.toFixed(1)} MB/s
                        </span>
                      </div>

                      <div className="grid grid-cols-[3.4rem_1fr_4.8rem] items-center gap-2 text-[11px] font-mono">
                        <span className="text-emerald-300">Read</span>
                        <div className="h-2 rounded-full bg-slate-800 overflow-hidden">
                          <div
                            className="h-full bg-emerald-400 rounded-full"
                            style={{ width: `${Math.max(3, readBarPct)}%` }}
                          />
                        </div>
                        <span className="text-right text-slate-200">
                          {p.read_mbps.toFixed(1)} MB/s
                        </span>
                      </div>
                    </div>
                  </div>
                )}

                {(tab === 'overview' || tab === 'latency') && (
                  <div className="rounded-lg bg-slate-900/65 border border-slate-800/80 p-3 space-y-2">
                    <div className="flex items-center justify-between text-[11px] font-mono text-slate-400">
                      <span>MsgSend Latency (µs · QNX 8.0 QEMU + KVM)</span>
                      <span className="text-[10px] text-violet-300">solid=p50 · bar=p99</span>
                    </div>

                    <div className="space-y-1.5">
                      <div className="grid grid-cols-[3.4rem_1fr_6.8rem] items-center gap-2 text-[11px] font-mono">
                        <span className="text-violet-300">W µs</span>
                        <div className="relative h-2 rounded-full bg-slate-800 overflow-hidden">
                          <div
                            className="absolute inset-y-0 left-0 bg-violet-500/35 rounded-full"
                            style={{ width: `${Math.max(4, wP99Pct)}%` }}
                          />
                          <div
                            className="absolute inset-y-0 left-0 bg-violet-400 rounded-full"
                            style={{ width: `${Math.max(2, wP50Pct)}%` }}
                          />
                        </div>
                        <span className="text-right text-slate-200">
                          {p.p50_write_us.toFixed(1)} / {p.p99_write_us.toFixed(1)}µs
                        </span>
                      </div>

                      <div className="grid grid-cols-[3.4rem_1fr_6.8rem] items-center gap-2 text-[11px] font-mono">
                        <span className="text-cyan-300">R µs</span>
                        <div className="relative h-2 rounded-full bg-slate-800 overflow-hidden">
                          <div
                            className="absolute inset-y-0 left-0 bg-cyan-500/35 rounded-full"
                            style={{ width: `${Math.max(4, rP99Pct)}%` }}
                          />
                          <div
                            className="absolute inset-y-0 left-0 bg-cyan-400 rounded-full"
                            style={{ width: `${Math.max(2, rP50Pct)}%` }}
                          />
                        </div>
                        <span className="text-right text-slate-200">
                          {p.p50_read_us.toFixed(1)} / {p.p99_read_us.toFixed(1)}µs
                        </span>
                      </div>
                    </div>
                  </div>
                )}
              </div>
            </div>
          );
        })}
      </div>
    </section>
  );
};
