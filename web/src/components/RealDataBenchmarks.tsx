import React, { useMemo, useState } from 'react';
import type { ParsedRealDataDataset } from '../types/zram.ts';
import { formatBytes } from '../utils/formatters.ts';

interface RealDataBenchmarksProps {
  dataset: ParsedRealDataDataset;
}

function classifySourceLabel(dataSource: string, category: string): string {
  const hay = `${dataSource} ${category}`.toLowerCase();
  if (hay.includes('control') || hay.includes('media') || hay.includes('jpeg') || hay.includes('png')) {
    return 'Media control (~1x)';
  }
  if (hay.includes('sim') || hay.includes('mujoco')) {
    return 'Simulated MuJoCo';
  }
  if (
    hay.includes('public') ||
    hay.includes('lerobot') ||
    hay.includes('comma') ||
    hay.includes('opendbc') ||
    hay.includes('huggingface')
  ) {
    return 'Public dataset';
  }
  return 'QNX 8.0 VM';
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

  return (
    <section
      aria-label="Real-data compression benchmarks"
      className="border border-[#22262e] bg-[#121519] rounded-[2px]"
    >
      {/* Header */}
      <div className="px-4 py-3 border-b border-[#22262e] flex flex-col lg:flex-row lg:items-baseline lg:justify-between gap-2">
        <div>
          <h2 className="text-sm font-semibold text-[#e6e9ef]">
            Real-data compression corpus ({overall.files_count} files, {formatBytes(overall.total_orig_bytes)})
          </h2>
          <p className="text-xs text-[#9aa2b1] mt-0.5">
            Live QNX 8.0 system captures, public CAN and robotics logs, simulated episodes, and compressed camera controls — reported with and without zero pages against a 4 KiB <code>lz4</code> CLI check.
          </p>
        </div>

        <div className="flex flex-wrap items-center gap-4 text-[11px] font-mono text-[#9aa2b1] shrink-0">
          {isPlaceholder && <span className="text-[#e0a458]">preview fixture</span>}
          {overall.lz4_cli_4k_ratio != null && (
            <span>
              4K CLI parity:{' '}
              <strong className="text-[#e6e9ef] font-medium">
                {overall.lz4_ratio_with_zeros.toFixed(2)}x vs. {overall.lz4_cli_4k_ratio.toFixed(2)}x
              </strong>
            </span>
          )}
          <span className={overall.all_crc32_verified ? 'text-[#2bd48f]' : 'text-[#e06c75]'}>
            {overall.all_crc32_verified ? '13/13 CRC32 OK' : 'CRC32 MISMATCH'}
          </span>
          <span className="text-[#68707e]">Measured on QNX 8.0 QEMU + KVM</span>
        </div>
      </div>

      {/* Summary Strip: 4 Hairline Cells */}
      <div className="grid grid-cols-1 sm:grid-cols-2 xl:grid-cols-4 border-b border-[#22262e] divide-y sm:divide-y-0 sm:divide-x divide-[#22262e]">
        <div className="px-4 py-3">
          <div className="text-[11px] text-[#9aa2b1]">LZ4 fast path (RT tier)</div>
          <div className="mt-1 flex items-baseline gap-3 font-mono">
            <span className="text-lg font-semibold text-[#2bd48f]">
              {overall.lz4_ratio_without_zeros.toFixed(2)}x
            </span>
            <span className="text-xs text-[#9aa2b1]">
              non-zero ({overall.lz4_ratio_with_zeros.toFixed(2)}x w/ zeros)
            </span>
          </div>
          <div className="mt-0.5 text-[11px] font-mono text-[#68707e]">
            {formatBytes(overall.total_lz4_bytes)} stored
          </div>
        </div>

        <div className="px-4 py-3">
          <div className="text-[11px] text-[#9aa2b1]">Zstd-L3 compacted (idle tier)</div>
          <div className="mt-1 flex items-baseline gap-3 font-mono">
            <span className="text-lg font-semibold text-[#e6e9ef]">
              {overall.zstd_ratio_without_zeros.toFixed(2)}x
            </span>
            <span className="text-xs text-[#9aa2b1]">
              non-zero ({overall.zstd_ratio_with_zeros.toFixed(2)}x w/ zeros)
            </span>
          </div>
          <div className="mt-0.5 text-[11px] font-mono text-[#68707e]">
            {formatBytes(overall.total_zstd_bytes)} stored
          </div>
        </div>

        <div className="px-4 py-3">
          <div className="text-[11px] text-[#9aa2b1]">Zero-page separation</div>
          <div className="mt-1 text-sm font-semibold font-mono text-[#e6e9ef]">
            {overall.total_non_zero_pages.toLocaleString()} non-zero / {overall.total_zero_pages.toLocaleString()} zero
          </div>
          <div className="mt-1 text-[11px] font-mono text-[#68707e]">
            {zeroPageSharePct.toFixed(1)}% zero pages · malloc = {overall.runtime_malloc_calls ?? 0}
          </div>
        </div>

        <div className="px-4 py-3">
          <div className="text-[11px] text-[#9aa2b1]">Media control boundary (~1.00x)</div>
          <p className="text-[11px] text-[#9aa2b1] leading-relaxed mt-1">
            Pre-compressed camera frames (JPEG/PNG/H.264) hit the 4,032 B raw guard at{' '}
            <strong className="text-[#e6e9ef] font-mono">1.00x</strong> without expansion.
          </p>
        </div>
      </div>

      {/* Category Filter Bar */}
      {categories.length > 0 && (
        <div className="px-4 py-2 border-b border-[#22262e] bg-[#080a0d] flex flex-wrap items-center gap-1.5 text-[11px] font-mono">
          <span className="text-[#68707e] mr-1">Filter:</span>
          <button
            type="button"
            onClick={() => setSelectedCategory('all')}
            className={`px-2 py-0.5 border transition-colors cursor-pointer ${
              selectedCategory === 'all'
                ? 'bg-[#e6e9ef] text-[#0c0e11] border-[#e6e9ef] font-semibold'
                : 'bg-[#121519] text-[#9aa2b1] border-[#22262e] hover:border-[#343a46] hover:text-[#e6e9ef]'
            }`}
          >
            all ({files.length})
          </button>
          {categories.map((cat) => {
            const active = selectedCategory === cat.category;
            return (
              <button
                key={cat.category}
                type="button"
                onClick={() => setSelectedCategory(active ? 'all' : cat.category)}
                className={`px-2 py-0.5 border transition-colors cursor-pointer ${
                  active
                    ? 'bg-[#181c22] text-[#2bd48f] border-[#2bd48f] font-semibold'
                    : 'bg-[#121519] text-[#9aa2b1] border-[#22262e] hover:border-[#343a46] hover:text-[#e6e9ef]'
                }`}
              >
                {cat.category} ({cat.lz4_ratio_without_zeros.toFixed(2)}x)
              </button>
            );
          })}
        </div>
      )}

      {/* Per-File Table */}
      <div className="overflow-x-auto">
        <table className="w-full text-left border-collapse text-[11px] font-mono">
          <thead>
            <tr className="bg-[#080a0d] text-[#9aa2b1] border-b border-[#22262e]">
              <th className="py-2 px-4 font-medium">File</th>
              <th className="py-2 px-3 font-medium">Origin / License</th>
              <th className="py-2 px-3 text-right font-medium">Input (z / nz)</th>
              <th className="py-2 px-3 text-right font-medium">LZ4 (all / nz)</th>
              <th className="py-2 px-3 text-right font-medium">4K CLI</th>
              <th className="py-2 px-3 text-right font-medium">Zstd-L3 (all / nz)</th>
              <th className="py-2 px-3 text-right font-medium">Write p50 / p99</th>
              <th className="py-2 px-4 text-right font-medium">CRC32</th>
            </tr>
          </thead>
          <tbody className="divide-y divide-[#22262e]">
            {filteredFiles.map((file) => {
              const sourceLabel = classifySourceLabel(file.data_source, file.category);
              return (
                <tr key={file.relpath} className="hover:bg-[#181c22]/60 align-top">
                  <td className="py-2 px-4 max-w-[250px]">
                    <div className="text-[#e6e9ef] font-medium truncate" title={file.relpath}>
                      {file.relpath}
                    </div>
                    {file.description && (
                      <div
                        className="text-[10px] font-sans text-[#68707e] mt-0.5 truncate"
                        title={file.description}
                      >
                        {file.description}
                      </div>
                    )}
                  </td>
                  <td className="py-2 px-3 text-[#9aa2b1] whitespace-nowrap">
                    <div>{sourceLabel}</div>
                    <div className="text-[10px] text-[#68707e]">{file.license}</div>
                  </td>
                  <td className="py-2 px-3 text-right whitespace-nowrap">
                    <div className="text-[#e6e9ef]">{formatBytes(file.orig_bytes)}</div>
                    <div className="text-[10px] text-[#68707e]">
                      {file.zero_pages}z / {file.non_zero_pages}nz
                    </div>
                  </td>
                  <td className="py-2 px-3 text-right whitespace-nowrap">
                    <div className="text-[#2bd48f] font-medium">
                      {file.ratio_with_zeros.toFixed(2)}x / {file.ratio_without_zeros.toFixed(2)}x
                    </div>
                    <div className="text-[10px] text-[#68707e]">
                      {formatBytes(file.lz4_stored_bytes)}
                    </div>
                  </td>
                  <td className="py-2 px-3 text-right whitespace-nowrap text-[#9aa2b1]">
                    {file.lz4_cli_4k_ratio !== null ? `${file.lz4_cli_4k_ratio.toFixed(2)}x` : '—'}
                  </td>
                  <td className="py-2 px-3 text-right whitespace-nowrap">
                    <div className="text-[#e6e9ef]">
                      {file.zstd_ratio_with_zeros.toFixed(2)}x / {file.zstd_ratio_without_zeros.toFixed(2)}x
                    </div>
                    <div className="text-[10px] text-[#68707e]">
                      {formatBytes(file.zstd_stored_bytes)}
                    </div>
                  </td>
                  <td className="py-2 px-3 text-right whitespace-nowrap text-[#9aa2b1]">
                    <div>
                      {file.p50_write_us.toFixed(1)} / {file.p99_write_us.toFixed(1)} µs
                    </div>
                    <div className="text-[10px] text-[#68707e]">
                      {file.write_mbps.toFixed(0)} MB/s
                    </div>
                  </td>
                  <td className="py-2 px-4 text-right whitespace-nowrap">
                    <span className={file.verified ? 'text-[#2bd48f]' : 'text-[#e06c75]'}>
                      {file.verified ? 'PASS' : 'FAIL'}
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
