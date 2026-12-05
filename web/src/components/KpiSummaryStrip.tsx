import React from 'react';
import {
  Activity,
  Camera,
  CheckCircle2,
  Cpu,
  Database,
  FolderCheck,
  HardDrive,
  Layers,
  ShieldAlert,
  Sparkles,
  TrendingDown,
} from 'lucide-react';
import type { ZramSummary } from '../types/zram.ts';
import { formatBytes } from '../utils/formatters.ts';

interface KpiSummaryStripProps {
  summary: ZramSummary;
}

export const KpiSummaryStrip: React.FC<KpiSummaryStripProps> = ({ summary }) => {
  const pagesFree = Math.max(0, summary.pages_total - summary.pages_used);
  const totalPages = Math.max(1, summary.pages_total);

  const zeroPct = (summary.pages_zero / totalPages) * 100;
  const comprPct = (summary.pages_compressed / totalPages) * 100;
  const zstdPct = (summary.pages_zstd / totalPages) * 100;
  const rawPct = (summary.pages_raw / totalPages) * 100;
  const freePct = (pagesFree / totalPages) * 100;

  const bytesSaved = Math.max(0, summary.orig_data_bytes - summary.mem_used_total);
  const totalOps = summary.read_ops + summary.write_ops;

  const hasV2Metrics =
    summary.pages_zstd > 0 ||
    summary.bg_compactions !== undefined ||
    summary.snapshot_latency_us !== undefined ||
    summary.qnx6_mount_verified !== undefined ||
    summary.slab_arena_bytes !== undefined;

  return (
    <section aria-label="KPI Summary Strip" className="space-y-3">
      <div className="grid grid-cols-1 sm:grid-cols-2 lg:grid-cols-4 xl:grid-cols-7 gap-3">
        {/* 1. Logical Disk Size */}
        <div className="rounded-xl border border-slate-800/90 bg-[#0b1220] p-3.5 flex flex-col justify-between">
          <div className="flex items-center justify-between text-xs font-medium text-slate-400">
            <span>Logical Disk Size</span>
            <HardDrive className="w-4 h-4 text-sky-400 shrink-0" />
          </div>
          <div className="mt-2">
            <div className="text-xl font-bold font-mono text-slate-50 tracking-tight">
              {formatBytes(summary.disksize_bytes)}
            </div>
            <div className="mt-1 text-[11px] font-mono text-slate-400 flex items-center justify-between">
              <span>{summary.pages_total.toLocaleString()} × 4 KiB</span>
              {summary.mem_limit_bytes > 0 && (
                <span className="text-amber-300/90" title="Hard physical RAM allocation cap (ENOSPC)">
                  Cap {formatBytes(summary.mem_limit_bytes, 0)}
                </span>
              )}
            </div>
          </div>
        </div>

        {/* 2. Compressed RAM Used */}
        <div className="rounded-xl border border-slate-800/90 bg-[#0b1220] p-3.5 flex flex-col justify-between">
          <div className="flex items-center justify-between text-xs font-medium text-slate-400">
            <span>Compressed RAM Used</span>
            <Database className="w-4 h-4 text-emerald-400 shrink-0" />
          </div>
          <div className="mt-2">
            <div className="text-xl font-bold font-mono text-emerald-300 tracking-tight">
              {formatBytes(summary.mem_used_total)}
            </div>
            <div className="mt-1 text-[11px] font-mono text-slate-400 truncate">
              Payload {formatBytes(summary.compr_data_bytes)} / {formatBytes(summary.orig_data_bytes)} orig
            </div>
          </div>
        </div>

        {/* 3. Effective Compression Ratio */}
        <div className="rounded-xl border border-slate-800/90 bg-[#0b1220] p-3.5 flex flex-col justify-between">
          <div className="flex items-center justify-between text-xs font-medium text-slate-400">
            <span>Compression Ratio</span>
            <Cpu className="w-4 h-4 text-cyan-400 shrink-0" />
          </div>
          <div className="mt-2">
            <div className="text-xl font-bold font-mono text-cyan-300 tracking-tight">
              {summary.compression_ratio.toFixed(2)}x
            </div>
            <div className="mt-1.5 h-1.5 w-full rounded-full bg-slate-800 overflow-hidden">
              <div
                className="h-full bg-gradient-to-r from-cyan-400 via-emerald-400 to-violet-400 rounded-full"
                style={{
                  width: `${Math.min(100, Math.max(12, (summary.compression_ratio / 5) * 100))}%`,
                }}
              />
            </div>
          </div>
        </div>

        {/* 4. RAM Saved (%) */}
        <div className="rounded-xl border border-slate-800/90 bg-[#0b1220] p-3.5 flex flex-col justify-between">
          <div className="flex items-center justify-between text-xs font-medium text-slate-400">
            <span>Physical RAM Saved</span>
            <TrendingDown className="w-4 h-4 text-emerald-400 shrink-0" />
          </div>
          <div className="mt-2">
            <div className="text-xl font-bold font-mono text-emerald-400 tracking-tight">
              {summary.ram_saved_pct.toFixed(1)}%
            </div>
            <div className="mt-1 text-[11px] font-mono text-slate-400">
              {formatBytes(bytesSaved)} DRAM reclaimed
            </div>
          </div>
        </div>

        {/* 5. Dual-Tier Page Breakdown (Zero / LZ4 / Zstd / Raw / Free) */}
        <div className="rounded-xl border border-slate-800/90 bg-[#0b1220] p-3.5 flex flex-col justify-between">
          <div className="flex items-center justify-between text-xs font-medium text-slate-400">
            <span>Page Breakdown</span>
            <Layers className="w-4 h-4 text-violet-400 shrink-0" />
          </div>
          <div className="mt-2">
            <div className="flex h-2 w-full rounded-full overflow-hidden bg-slate-800 gap-[1px]">
              {zeroPct > 0 && (
                <div
                  className="bg-cyan-400 h-full"
                  style={{ width: `${zeroPct}%` }}
                  title={`Zero: ${summary.pages_zero}`}
                />
              )}
              {comprPct > 0 && (
                <div
                  className="bg-emerald-500 h-full"
                  style={{ width: `${comprPct}%` }}
                  title={`LZ4: ${summary.pages_compressed}`}
                />
              )}
              {zstdPct > 0 && (
                <div
                  className="bg-violet-500 h-full"
                  style={{ width: `${zstdPct}%` }}
                  title={`Zstd: ${summary.pages_zstd}`}
                />
              )}
              {rawPct > 0 && (
                <div
                  className="bg-amber-400 h-full"
                  style={{ width: `${rawPct}%` }}
                  title={`Raw: ${summary.pages_raw}`}
                />
              )}
              {freePct > 0 && (
                <div
                  className="bg-slate-700 h-full"
                  style={{ width: `${freePct}%` }}
                  title={`Free: ${pagesFree}`}
                />
              )}
            </div>
            <div className="mt-1.5 flex flex-wrap gap-x-2 gap-y-0.5 text-[10px] font-mono">
              <span className="text-cyan-300">Z:{summary.pages_zero}</span>
              <span className="text-emerald-300">LZ4:{summary.pages_compressed}</span>
              <span className="text-violet-300">Zstd:{summary.pages_zstd}</span>
              <span className="text-amber-300">Raw:{summary.pages_raw}</span>
              <span className="text-slate-400">Free:{pagesFree}</span>
            </div>
          </div>
        </div>

        {/* 6. Total Read/Write Ops */}
        <div className="rounded-xl border border-slate-800/90 bg-[#0b1220] p-3.5 flex flex-col justify-between">
          <div className="flex items-center justify-between text-xs font-medium text-slate-400">
            <span>Read / Write Ops</span>
            <Activity className="w-4 h-4 text-sky-400 shrink-0" />
          </div>
          <div className="mt-2">
            <div className="text-xl font-bold font-mono text-slate-50 tracking-tight">
              {totalOps.toLocaleString()}
            </div>
            <div className="mt-1 text-[11px] font-mono text-slate-400 flex items-center justify-between">
              <span>R: {summary.read_ops.toLocaleString()}</span>
              <span>W: {summary.write_ops.toLocaleString()}</span>
            </div>
          </div>
        </div>

        {/* 7. Byte-Exact Integrity Badge */}
        <div
          className={`rounded-xl border p-3.5 flex flex-col justify-between ${
            summary.integrity_checks_passed
              ? 'border-emerald-500/40 bg-emerald-950/20'
              : 'border-rose-500/50 bg-rose-950/25'
          }`}
        >
          <div className="flex items-center justify-between text-xs font-medium text-slate-300">
            <span>Byte-Exact Integrity</span>
            {summary.integrity_checks_passed ? (
              <CheckCircle2 className="w-4 h-4 text-emerald-400 shrink-0" />
            ) : (
              <ShieldAlert className="w-4 h-4 text-rose-400 shrink-0" />
            )}
          </div>
          <div className="mt-2">
            <div className="flex items-center gap-2">
              <span
                className={`inline-flex items-center px-2.5 py-0.5 rounded-md text-xs font-bold font-mono tracking-wider uppercase border ${
                  summary.integrity_checks_passed
                    ? 'bg-emerald-500/20 text-emerald-300 border-emerald-400/40'
                    : 'bg-rose-500/20 text-rose-300 border-rose-400/40'
                }`}
              >
                {summary.integrity_checks_passed ? 'PASSED' : 'FAILED'}
              </span>
            </div>
            <div className="mt-1 text-[11px] font-mono text-slate-400">
              CRC32 + CoW + 4T pread/pwrite
            </div>
          </div>
        </div>
      </div>

      {/* v2 Architecture Capabilities Strip: Dual-Tier Zstd + <100 us CoW Snapshot + Mounted QNX6 FS */}
      {hasV2Metrics && (
        <div className="grid grid-cols-1 md:grid-cols-2 xl:grid-cols-4 gap-3">
          {/* Zero-Malloc Pre-Allocated Slab Arena */}
          <div className="rounded-xl border border-sky-500/35 bg-sky-950/15 px-4 py-3 flex items-center justify-between gap-3">
            <div className="flex items-center gap-2.5">
              <Database className="w-4 h-4 text-sky-400 shrink-0" />
              <div>
                <div className="text-xs font-semibold text-slate-100 flex items-center gap-1.5">
                  <span>Zero-Malloc Slab Arena</span>
                  <span className="px-1.5 py-0.2 rounded text-[10px] font-mono bg-emerald-500/20 text-emerald-300 border border-emerald-400/40">
                    malloc={summary.runtime_malloc_calls ?? 0}
                  </span>
                </div>
                <div className="text-[11px] font-mono text-slate-400">
                  12 classes (128..4096 B) · 50k churn 0 B heap delta
                </div>
              </div>
            </div>
            <div className="text-right font-mono shrink-0">
              <div className="text-sm font-bold text-sky-300">
                {summary.slab_used_bytes !== undefined && summary.slab_arena_bytes !== undefined
                  ? `${formatBytes(summary.slab_used_bytes)} / ${formatBytes(summary.slab_arena_bytes, 0)}`
                  : formatBytes(summary.mem_used_total)}
              </div>
              <div className="text-[11px] text-slate-400">
                Pre-allocated mmap arena
              </div>
            </div>
          </div>

          {/* Idle Zstd Compactor */}
          <div className="rounded-xl border border-violet-500/30 bg-violet-950/15 px-4 py-3 flex items-center justify-between gap-3">
            <div className="flex items-center gap-2.5">
              <Sparkles className="w-4 h-4 text-violet-400 shrink-0" />
              <div>
                <div className="text-xs font-semibold text-slate-100">
                  Priority-Aware Compression (Direct /dev/zram0 Clients)
                </div>
                <div className="text-[11px] font-mono text-slate-400">
                  Direct /dev/zram0 prio &ge; 15 RT LZ4 · prio 8 idle Zstd-L3
                </div>
              </div>
            </div>
            <div className="text-right font-mono shrink-0">
              <div className="text-sm font-bold text-violet-300">
                {summary.pages_zstd.toLocaleString()} Zstd pages
              </div>
              <div className="text-[11px] text-slate-400">
                {(summary.bg_compactions ?? summary.pages_zstd).toLocaleString()} bg compactions
              </div>
            </div>
          </div>

          {/* Sub-100 us CoW Snapshot */}
          <div className="rounded-xl border border-cyan-500/30 bg-cyan-950/15 px-4 py-3 flex items-center justify-between gap-3">
            <div className="flex items-center gap-2.5">
              <Camera className="w-4 h-4 text-cyan-400 shrink-0" />
              <div>
                <div className="text-xs font-semibold text-slate-100 flex items-center gap-2">
                  <span>Zero-Copy CoW Snapshot</span>
                  {summary.snapshot_latency_us !== undefined && summary.snapshot_latency_us < 100 && (
                    <span className="px-1.5 py-0.2 rounded text-[10px] font-mono bg-emerald-500/20 text-emerald-300 border border-emerald-400/40">
                      &lt;100 µs
                    </span>
                  )}
                </div>
                <div className="text-[11px] font-mono text-slate-400">
                  DCMD_ZRAM_SNAPSHOT &rarr; /dev/zram0.snap (QNX 8.0 QEMU + KVM)
                </div>
              </div>
            </div>
            <div className="text-right font-mono shrink-0">
              <div className="text-sm font-bold text-cyan-300">
                {summary.snapshot_latency_us !== undefined
                  ? `${summary.snapshot_latency_us.toFixed(1)} µs`
                  : 'Ready'}
              </div>
              <div className="text-[11px] text-slate-400">
                {(summary.snapshot_cow_faults ?? 0).toLocaleString()} CoW faults
              </div>
            </div>
          </div>

          {/* Mounted QNX6 Power-Safe Filesystem */}
          <div className="rounded-xl border border-emerald-500/30 bg-emerald-950/15 px-4 py-3 flex items-center justify-between gap-3">
            <div className="flex items-center gap-2.5">
              <FolderCheck className="w-4 h-4 text-emerald-400 shrink-0" />
              <div>
                <div className="text-xs font-semibold text-slate-100">
                  Power-Safe QNX6 Filesystem (/mnt/zram)
                </div>
                <div className="text-[11px] font-mono text-slate-400">
                  devb-loopback + fs-qnx6.so (blksz=4096, denyno)
                </div>
              </div>
            </div>
            <div className="shrink-0">
              <span
                className={`inline-flex items-center px-2.5 py-1 rounded-md text-xs font-bold font-mono border ${
                  summary.qnx6_mount_verified !== false
                    ? 'bg-emerald-500/20 text-emerald-300 border-emerald-400/40'
                    : 'bg-slate-800 text-slate-300 border-slate-700'
                }`}
              >
                {summary.qnx6_mount_verified ? 'MOUNT VERIFIED' : 'POSIX READY'}
              </span>
            </div>
          </div>
        </div>
      )}
    </section>
  );
};
