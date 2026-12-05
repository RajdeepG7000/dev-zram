import React, { useMemo, useState } from 'react';
import {
  AlertTriangle,
  CheckCircle2,
  Database,
  FileCheck2,
  Info,
  Scale,
  ShieldCheck,
} from 'lucide-react';
import type { ParsedRealDataDataset } from '../types/zram.ts';
import { formatBytes } from '../utils/formatters.ts';

interface RealDataBenchmarksProps {
  dataset: ParsedRealDataDataset;
}

function classifySourceBadge(dataSource: string, category: string): {
  label: string;
  className: string;
} {
  const hay = `${dataSource} ${category}`.toLowerCase();
  if (hay.includes('control') || hay.includes('media') || hay.includes('jpeg') || hay.includes('png')) {
    return {
      label: 'Media Control ~1x',
      className: 'bg-amber-500/15 text-amber-300 border-amber-400/40',
    };
  }
  if (hay.includes('sim') || hay.includes('mujoco')) {
    return {
      label: 'Simulated MuJoCo',
      className: 'bg-violet-500/15 text-violet-300 border-violet-400/40',
    };
  }
  if (
    hay.includes('public') ||
    hay.includes('lerobot') ||
    hay.includes('comma') ||
    hay.includes('opendbc') ||
    hay.includes('huggingface')
  ) {
    return {
      label: 'Public Dataset',
      className: 'bg-cyan-500/15 text-cyan-300 border-cyan-400/40',
    };
  }
  return {
    label: 'Real QNX 8.0 VM',
    className: 'bg-emerald-500/15 text-emerald-300 border-emerald-400/40',
  };
}

export const RealDataBenchmarks: React.FC<RealDataBenchmarksProps> = ({ dataset }) => {
  const { report, isPlaceholder } = dataset;
  const { overall, categories, files } = report;
  const [selectedCategory, setSelectedCategory] = useState<string>('all');

  const filteredFiles = useMemo(() => {
    if (selectedCategory === 'all') return files;
    return files.filter((f) => f.category === selectedCategory);
  }, [files, selectedCategory]);

  const totalPages = Math.max(1, overall.total_zero_pages + overall.total_non_zero_pages);
  const zeroPageSharePct = (overall.total_zero_pages / totalPages) * 100;
  const overallCliMatched =
    overall.lz4_cli_4k_ratio !== null &&
    overall.lz4_cli_4k_ratio !== undefined &&
    Math.abs(overall.lz4_ratio_with_zeros - overall.lz4_cli_4k_ratio) <= 0.1;

  return (
    <section
      aria-label="Real-Data Benchmarks Primary View"
      className="rounded-2xl border border-emerald-500/35 bg-[#0b1220] p-5 space-y-4"
    >
      {/* Header */}
      <div className="flex flex-col lg:flex-row lg:items-center lg:justify-between gap-3 pb-4 border-b border-slate-800/80">
        <div>
          <div className="flex flex-wrap items-center gap-2">
            <Database className="w-4 h-4 text-emerald-400" />
            <h2 className="text-base font-semibold text-slate-100">
              Real-Data Compression Benchmarks (Primary Evaluation)
            </h2>
            <span className="text-[11px] font-mono px-2 py-0.5 rounded bg-sky-500/15 text-sky-300 border border-sky-400/35">
              Measured on QNX 8.0 QEMU + KVM
            </span>
            {isPlaceholder ? (
              <span className="inline-flex items-center gap-1 text-[11px] font-mono px-2 py-0.5 rounded bg-amber-500/20 text-amber-200 border border-amber-400/45">
                <AlertTriangle className="w-3 h-3 text-amber-400" />
                PLACEHOLDER REAL-DATA PREVIEW
              </span>
            ) : (
              <span className="inline-flex items-center gap-1 text-[11px] font-mono px-2 py-0.5 rounded bg-emerald-500/20 text-emerald-200 border border-emerald-400/45">
                <ShieldCheck className="w-3 h-3 text-emerald-400" />
                VERIFIED LIVE CORPUS ({overall.files_count} FILES)
              </span>
            )}
          </div>
          <p className="text-xs text-slate-400 mt-1">
            Per-file and per-category ratios on real QNX 8.0 captures, license-verified public datasets, noisy simulated episodes, and compressed media controls — reporting{' '}
            <strong className="text-slate-200">WITH &amp; WITHOUT zero pages</strong> verified against an independent{' '}
            <code className="text-cyan-300">4 KiB lz4 CLI</code> sanity check.
          </p>
        </div>

        <div className="flex items-center gap-2 text-xs font-mono shrink-0">
          {overall.lz4_cli_4k_ratio != null && (
            <span className="inline-flex items-center gap-1.5 px-2.5 py-1 rounded-md bg-emerald-500/15 text-emerald-200 border border-emerald-400/40">
              <Scale className="w-3.5 h-3.5 text-cyan-300" />
              <span>
                {overall.lz4_ratio_with_zeros.toFixed(2)}x vs {overall.lz4_cli_4k_ratio.toFixed(2)}x CLI
              </span>
              {overallCliMatched && (
                <span className="px-1.5 py-0.5 rounded text-[10px] font-bold bg-emerald-400/20 text-emerald-300 leading-none">
                  MATCH
                </span>
              )}
            </span>
          )}
          <span className="inline-flex items-center gap-1.5 px-2.5 py-1 rounded-md bg-emerald-500/15 text-emerald-300 border border-emerald-400/40">
            <FileCheck2 className="w-3.5 h-3.5" />
            {overall.all_crc32_verified ? 'ALL CRC32 OK' : 'CRC FAILED'}
          </span>
        </div>
      </div>

      {/* Overall Summary Cards: With Zeros vs Without Zeros */}
      <div className="grid grid-cols-1 sm:grid-cols-2 xl:grid-cols-4 gap-3">
        <div className="rounded-xl border border-slate-800 bg-[#080e1a] p-3.5">
          <div className="text-[11px] font-medium text-slate-400">
            LZ4 Immediate (Direct RT Tier)
          </div>
          <div className="mt-1.5 flex items-baseline gap-3 font-mono">
            <div>
              <div className="text-xl font-bold text-emerald-300">
                {overall.lz4_ratio_without_zeros.toFixed(2)}x
              </div>
              <div className="text-[10px] text-slate-400">non-zero pages</div>
            </div>
            <div className="border-l border-slate-800 pl-3">
              <div className="text-base font-semibold text-slate-200">
                {overall.lz4_ratio_with_zeros.toFixed(2)}x
              </div>
              <div className="text-[10px] text-slate-500">incl. zero pages</div>
            </div>
          </div>
          <div className="mt-1.5 text-[11px] font-mono text-slate-400">
            {formatBytes(overall.total_lz4_bytes)} / {formatBytes(overall.total_orig_bytes)}
            {overall.lz4_cli_4k_ratio != null ? ` · CLI ${overall.lz4_cli_4k_ratio.toFixed(2)}x` : ''}
          </div>
        </div>

        <div className="rounded-xl border border-violet-500/35 bg-violet-950/15 p-3.5">
          <div className="text-[11px] font-medium text-violet-200/80">
            Zstd-L3 Compacted (Idle Tier)
          </div>
          <div className="mt-1.5 flex items-baseline gap-3 font-mono">
            <div>
              <div className="text-xl font-bold text-violet-300">
                {overall.zstd_ratio_without_zeros.toFixed(2)}x
              </div>
              <div className="text-[10px] text-violet-200/70">non-zero pages</div>
            </div>
            <div className="border-l border-violet-500/30 pl-3">
              <div className="text-base font-semibold text-slate-200">
                {overall.zstd_ratio_with_zeros.toFixed(2)}x
              </div>
              <div className="text-[10px] text-slate-400">incl. zero pages</div>
            </div>
          </div>
          <div className="mt-1.5 text-[11px] font-mono text-slate-400">
            {formatBytes(overall.total_zstd_bytes)} / {formatBytes(overall.total_orig_bytes)}
          </div>
        </div>

        <div className="rounded-xl border border-slate-800 bg-[#080e1a] p-3.5">
          <div className="text-[11px] font-medium text-slate-400">
            Zero-Page Separation Audit
          </div>
          <div className="mt-1.5 text-lg font-bold font-mono text-cyan-300">
            {overall.total_non_zero_pages.toLocaleString()} non-zero
          </div>
          <div className="mt-1 text-[11px] font-mono text-slate-400">
            {overall.total_zero_pages.toLocaleString()} zero pages ({zeroPageSharePct.toFixed(1)}% of corpus)
          </div>
          <div className="mt-1 text-[10px] font-mono text-slate-500">
            Non-zero: {formatBytes(overall.total_non_zero_bytes)} · malloc={overall.runtime_malloc_calls ?? 0}
          </div>
        </div>

        <div className="rounded-xl border border-amber-500/30 bg-amber-950/15 p-3.5 flex flex-col justify-between">
          <div className="flex items-center gap-1.5 text-[11px] font-semibold text-amber-200">
            <Info className="w-3.5 h-3.5 text-amber-400 shrink-0" />
            <span>Scope &amp; Media Control (~1.00x)</span>
          </div>
          <p className="text-[11px] text-amber-100/80 leading-relaxed mt-1">
            Already-compressed camera media (JPEG/PNG/H.264) achieves <strong>~1.00x</strong> (raw 4 KiB fallback).{' '}
            <code className="text-amber-200">dev-zram</code> targets telemetry, logs, traces, ELF binaries, and core dumps.
          </p>
        </div>
      </div>

      {/* Category Filter Pills */}
      {categories.length > 0 && (
        <div className="flex flex-wrap items-center gap-1.5 text-xs font-mono">
          <button
            type="button"
            onClick={() => setSelectedCategory('all')}
            className={`px-2.5 py-1 rounded-md border transition cursor-pointer ${
              selectedCategory === 'all'
                ? 'bg-slate-100 text-slate-900 border-white font-semibold'
                : 'bg-slate-900 text-slate-300 border-slate-700 hover:border-slate-500'
            }`}
          >
            All ({files.length})
          </button>
          {categories.map((cat) => {
            const badge = classifySourceBadge(cat.data_source, cat.category);
            const active = selectedCategory === cat.category;
            return (
              <button
                key={cat.category}
                type="button"
                onClick={() => setSelectedCategory(active ? 'all' : cat.category)}
                className={`px-2 py-1 rounded-md border transition cursor-pointer inline-flex items-center gap-1.5 ${
                  active
                    ? 'bg-emerald-500/25 text-emerald-100 border-emerald-400 font-semibold'
                    : 'bg-slate-900 text-slate-300 border-slate-800 hover:border-slate-600'
                }`}
              >
                <span>{cat.category}</span>
                <span className={`text-[10px] px-1 rounded border ${badge.className}`}>
                  {cat.lz4_ratio_without_zeros.toFixed(2)}x/{cat.zstd_ratio_without_zeros.toFixed(2)}x
                </span>
              </button>
            );
          })}
        </div>
      )}

      {/* Compact Per-File Table (Zero horizontal overflow at 1280px) */}
      <div className="overflow-x-auto rounded-xl border border-slate-800/90 bg-[#070c17]">
        <table className="w-full text-left border-collapse text-[11px] font-mono">
          <thead>
            <tr className="bg-slate-900/90 text-slate-400 border-b border-slate-800">
              <th className="py-2 px-2.5">File</th>
              <th className="py-2 px-2">Source &amp; License</th>
              <th className="py-2 px-2 text-right">Size (z/nz)</th>
              <th className="py-2 px-2 text-right">LZ4 (w/0·no0)</th>
              <th className="py-2 px-2 text-right">
                <span className="inline-flex items-center gap-1 text-cyan-300">
                  <Scale className="w-3 h-3" />
                  4K CLI Parity
                </span>
              </th>
              <th className="py-2 px-2 text-right">Zstd (w/0·no0)</th>
              <th className="py-2 px-2 text-right">W p50/p99 µs</th>
              <th className="py-2 px-2 text-center">CRC</th>
            </tr>
          </thead>
          <tbody className="divide-y divide-slate-800/75">
            {filteredFiles.map((file) => {
              const badge = classifySourceBadge(file.data_source, file.category);
              const cliDelta =
                file.lz4_cli_4k_ratio !== null
                  ? Math.abs(file.ratio_with_zeros - file.lz4_cli_4k_ratio)
                  : null;
              const isCliMatch = cliDelta !== null && cliDelta <= 0.15;

              return (
                <tr key={file.relpath} className="hover:bg-slate-900/45 align-top">
                  <td className="py-2 px-2.5 max-w-[215px]">
                    <div className="text-slate-100 font-semibold truncate" title={file.relpath}>
                      {file.relpath}
                    </div>
                    {file.description && (
                      <div
                        className="text-[10px] font-sans text-slate-400 mt-0.5 truncate"
                        title={file.description}
                      >
                        {file.description}
                      </div>
                    )}
                  </td>
                  <td className="py-2 px-2 max-w-[140px]">
                    <span
                      className={`inline-block px-1.5 py-0.5 rounded text-[10px] font-semibold border leading-none ${badge.className}`}
                    >
                      {badge.label}
                    </span>
                    <div className="text-[10px] text-slate-400 mt-1 truncate" title={file.license}>
                      {file.license}
                    </div>
                  </td>
                  <td className="py-2 px-2 text-right whitespace-nowrap">
                    <div className="text-slate-200">{formatBytes(file.orig_bytes)}</div>
                    <div className="text-[10px] text-slate-400">
                      <span className="text-cyan-300">{file.zero_pages}z</span>/{file.non_zero_pages}nz
                    </div>
                  </td>
                  <td className="py-2 px-2 text-right whitespace-nowrap">
                    <div className="text-emerald-300 font-semibold">
                      {file.ratio_with_zeros.toFixed(2)}x
                      <span className="text-slate-500">·</span>
                      <span className="text-emerald-200">{file.ratio_without_zeros.toFixed(2)}x</span>
                    </div>
                    <div className="text-[10px] text-slate-500">
                      {formatBytes(file.lz4_stored_bytes)}
                    </div>
                  </td>
                  <td className="py-2 px-2 text-right whitespace-nowrap">
                    {file.lz4_cli_4k_ratio !== null ? (
                      <div className="inline-flex flex-col items-end gap-0.5">
                        <span className="text-cyan-300 font-semibold">
                          {file.lz4_cli_4k_ratio.toFixed(2)}x
                        </span>
                        <span
                          className={`px-1.5 py-0.5 rounded text-[9px] font-bold leading-none border ${
                            isCliMatch
                              ? 'bg-emerald-500/20 text-emerald-300 border-emerald-400/40'
                              : 'bg-amber-500/20 text-amber-300 border-amber-400/40'
                          }`}
                          title={`Delta vs dev-zram LZ4: ${cliDelta?.toFixed(2)}x`}
                        >
                          {isCliMatch ? 'MATCH' : `Δ ${cliDelta?.toFixed(2)}x`}
                        </span>
                      </div>
                    ) : (
                      <span className="text-slate-500">—</span>
                    )}
                  </td>
                  <td className="py-2 px-2 text-right whitespace-nowrap">
                    <div className="text-violet-300 font-semibold">
                      {file.zstd_ratio_with_zeros.toFixed(2)}x
                      <span className="text-slate-500">·</span>
                      <span className="text-violet-200">
                        {file.zstd_ratio_without_zeros.toFixed(2)}x
                      </span>
                    </div>
                    <div className="text-[10px] text-slate-500">
                      {formatBytes(file.zstd_stored_bytes)}
                    </div>
                  </td>
                  <td className="py-2 px-2 text-right whitespace-nowrap text-slate-300">
                    <div>
                      {file.p50_write_us.toFixed(1)}/{file.p99_write_us.toFixed(1)}
                    </div>
                    <div className="text-[10px] text-slate-500">
                      {file.write_mbps.toFixed(0)} MB/s
                    </div>
                  </td>
                  <td className="py-2 px-2 text-center">
                    <span
                      className={`inline-flex items-center gap-0.5 px-1.5 py-0.5 rounded text-[10px] border leading-none ${
                        file.verified
                          ? 'bg-emerald-500/15 text-emerald-300 border-emerald-500/30'
                          : 'bg-rose-500/15 text-rose-300 border-rose-500/30'
                      }`}
                    >
                      <CheckCircle2 className="w-2.5 h-2.5" />
                      {file.verified ? 'OK' : 'ERR'}
                    </span>
                  </td>
                </tr>
              );
            })}
          </tbody>
        </table>
      </div>
    </section>
  );
};
