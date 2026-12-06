import React from 'react';
import type { ZramWorkloadProfile } from '../types/zram.ts';
import { formatBytes } from '../utils/formatters.ts';

interface WorkloadProfileComparisonProps {
  profiles: ZramWorkloadProfile[];
  onRestoreBundledReport?: () => void;
}

export const WorkloadProfileComparison: React.FC<WorkloadProfileComparisonProps> = ({
  profiles,
  onRestoreBundledReport,
}) => {
  if (profiles.length === 0) {
    return (
      <section
        aria-label="Synthetic stress suite"
        className="border border-[#22262e] bg-[#121519] rounded-[2px] p-4 flex items-center justify-between gap-4"
      >
        <div>
          <h2 className="text-sm font-semibold text-[#e6e9ef]">
            Synthetic unit &amp; stress test suite
          </h2>
          <p className="text-xs text-[#9aa2b1] mt-0.5">
            Device counter snapshots (<code>/dev/zram0.stats</code>) omit per-profile <code>zram-bench</code> latency curves.
          </p>
        </div>
        {onRestoreBundledReport && (
          <button
            type="button"
            onClick={onRestoreBundledReport}
            className="px-3 py-1.5 border border-[#343a46] bg-[#181c22] text-xs font-mono text-[#e6e9ef] hover:border-[#2bd48f] cursor-pointer shrink-0"
          >
            Restore default report
          </button>
        )}
      </section>
    );
  }

  return (
    <section
      aria-label="Synthetic stress suite"
      className="border border-[#22262e] bg-[#121519] rounded-[2px]"
    >
      <div className="px-4 py-3 border-b border-[#22262e] flex flex-col lg:flex-row lg:items-baseline lg:justify-between gap-2">
        <div>
          <h2 className="text-sm font-semibold text-[#e6e9ef]">
            Synthetic unit &amp; stress profiles (<code>zram-bench</code>)
          </h2>
          <p className="text-xs text-[#9aa2b1] mt-0.5">
            Deterministic stress patterns used for CRC32, cross-page RMW, ENOSPC, and discard verification — see Real-Data Corpus for real compression claims.
          </p>
        </div>
        <span className="text-[11px] font-mono text-[#68707e]">
          Measured on QNX 8.0 QEMU + KVM
        </span>
      </div>

      <div className="overflow-x-auto">
        <table className="w-full text-left border-collapse text-xs font-mono">
          <thead>
            <tr className="bg-[#080a0d] text-[#9aa2b1] border-b border-[#22262e]">
              <th className="py-2 px-4 font-medium">Profile</th>
              <th className="py-2 px-3 font-medium">Description</th>
              <th className="py-2 px-3 text-right font-medium">Input → Stored</th>
              <th className="py-2 px-3 text-right font-medium">Ratio</th>
              <th className="py-2 px-3 text-right font-medium">Write / Read MB/s</th>
              <th className="py-2 px-3 text-right font-medium">Write p50 / p99</th>
              <th className="py-2 px-3 text-right font-medium">Read p50 / p99</th>
              <th className="py-2 px-4 text-right font-medium">CRC32</th>
            </tr>
          </thead>
          <tbody className="divide-y divide-[#22262e]">
            {profiles.map((p) => {
              const isZeroDedup = p.stored_bytes === 0 && p.input_bytes > 0;
              return (
                <tr key={p.name} className="hover:bg-[#181c22]/60">
                  <td className="py-2 px-4 text-[#e6e9ef] font-medium">{p.name}</td>
                  <td className="py-2 px-3 font-sans text-xs text-[#9aa2b1]">{p.label}</td>
                  <td className="py-2 px-3 text-right text-[#9aa2b1] whitespace-nowrap">
                    {formatBytes(p.input_bytes)} →{' '}
                    <span className="text-[#e6e9ef]">{formatBytes(p.stored_bytes)}</span>
                  </td>
                  <td className="py-2 px-3 text-right text-[#e6e9ef] whitespace-nowrap">
                    {isZeroDedup ? '0 B (dedup)' : `${p.ratio.toFixed(2)}x`}
                  </td>
                  <td className="py-2 px-3 text-right text-[#9aa2b1] whitespace-nowrap">
                    {p.write_mbps.toFixed(1)} / {p.read_mbps.toFixed(1)}
                  </td>
                  <td className="py-2 px-3 text-right text-[#9aa2b1] whitespace-nowrap">
                    {p.p50_write_us.toFixed(1)} / {p.p99_write_us.toFixed(1)} µs
                  </td>
                  <td className="py-2 px-3 text-right text-[#9aa2b1] whitespace-nowrap">
                    {p.p50_read_us.toFixed(1)} / {p.p99_read_us.toFixed(1)} µs
                  </td>
                  <td className="py-2 px-4 text-right whitespace-nowrap">
                    <span className={p.verified ? 'text-[#2bd48f]' : 'text-[#e06c75]'}>
                      {p.verified ? 'PASS' : 'FAIL'}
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
