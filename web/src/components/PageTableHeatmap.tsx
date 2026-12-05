import React, { useMemo, useState } from 'react';
import { Grid, Info, Lock, Unlock } from 'lucide-react';
import type { PageState, ZramPageSample } from '../types/zram.ts';
import {
  computePageSpaceSaved,
  formatBytes,
  formatHexOffset,
  formatHexRange,
  getPageStateLabel,
  getPageStateProtocolCode,
  ZRAM_PAGE_SIZE,
  ZRAM_RAW_FALLBACK_THRESHOLD,
} from '../utils/formatters.ts';

interface PageTableHeatmapProps {
  pages: ZramPageSample[];
  hasExactPageMap: boolean;
}

type StateFilter = 'all' | PageState;

function getCellInlineStyle(page: ZramPageSample, dimmed: boolean): React.CSSProperties {
  if (dimmed) {
    return { opacity: 0.16 };
  }
  if (page.state === 'compressed') {
    const ratioTightness = 1 - Math.min(1, Math.max(0, page.compressed_bytes / ZRAM_PAGE_SIZE));
    const alpha = (0.34 + ratioTightness * 0.64).toFixed(2);
    return {
      backgroundColor: `rgba(16, 185, 129, ${alpha})`,
    };
  }
  if (page.state === 'zstd') {
    const ratioTightness = 1 - Math.min(1, Math.max(0, page.compressed_bytes / ZRAM_PAGE_SIZE));
    const alpha = (0.38 + ratioTightness * 0.60).toFixed(2);
    return {
      backgroundColor: `rgba(139, 92, 246, ${alpha})`,
    };
  }
  return {};
}

function getCellClassName(page: ZramPageSample, isActive: boolean, isPinned: boolean): string {
  const base =
    'relative aspect-square w-full rounded-[4px] transition-transform duration-100 cursor-pointer border focus:outline-none ';
  const ring = isPinned
    ? 'ring-2 ring-white border-white z-20 scale-115 '
    : isActive
      ? 'ring-2 ring-slate-200/80 border-slate-100 z-10 scale-110 '
      : '';

  switch (page.state) {
    case 'zero':
      return `${base}${ring}bg-cyan-400/90 border-cyan-300/40 hover:brightness-110`;
    case 'compressed':
      return `${base}${ring}border-emerald-400/35 hover:brightness-115`;
    case 'zstd':
      return `${base}${ring}border-violet-400/45 hover:brightness-115`;
    case 'raw':
      return `${base}${ring}bg-amber-400/90 border-amber-300/45 hover:brightness-110`;
    case 'free':
      return `${base}${ring}bg-slate-800/85 border-slate-700/60 hover:bg-slate-700/90`;
  }
}

export const PageTableHeatmap: React.FC<PageTableHeatmapProps> = ({ pages, hasExactPageMap }) => {
  const normalizedPages = useMemo(() => {
    const out: ZramPageSample[] = [];
    for (let i = 0; i < 256; i++) {
      const existing = pages[i];
      if (existing) {
        out.push(existing);
      } else {
        out.push({ page_index: i, state: 'free', compressed_bytes: 0 });
      }
    }
    return out;
  }, [pages]);

  const counts = useMemo(() => {
    const c = { zero: 0, compressed: 0, zstd: 0, raw: 0, free: 0 };
    for (const p of normalizedPages) {
      c[p.state]++;
    }
    return c;
  }, [normalizedPages]);

  const [filter, setFilter] = useState<StateFilter>('all');
  const [hoveredIdx, setHoveredIdx] = useState<number | null>(null);
  const [pinnedIdx, setPinnedIdx] = useState<number | null>(null);

  const defaultRepresentativeIdx = useMemo(() => {
    const firstZstd = normalizedPages.findIndex((p) => p.state === 'zstd');
    if (firstZstd >= 0) return firstZstd;
    const firstCompressed = normalizedPages.findIndex((p) => p.state === 'compressed');
    if (firstCompressed >= 0) return firstCompressed;
    const firstNonFree = normalizedPages.findIndex((p) => p.state !== 'free');
    return firstNonFree >= 0 ? firstNonFree : 0;
  }, [normalizedPages]);

  const activeIdx =
    pinnedIdx !== null ? pinnedIdx : hoveredIdx !== null ? hoveredIdx : defaultRepresentativeIdx;
  const activePage = normalizedPages[activeIdx] ?? normalizedPages[0];
  const spaceMetrics = computePageSpaceSaved(activePage);
  const stateProtocolCode = getPageStateProtocolCode(activePage.state);

  const occupancyPct = Math.min(
    100,
    Math.max(0, (activePage.compressed_bytes / ZRAM_PAGE_SIZE) * 100)
  );

  return (
    <section
      aria-label="Interactive 4 KiB Page-Table Heatmap"
      className="rounded-2xl border border-slate-800/90 bg-[#0b1220] p-5"
    >
      <div className="flex flex-col lg:flex-row lg:items-center lg:justify-between gap-3 pb-4 border-b border-slate-800/80">
        <div>
          <div className="flex items-center gap-2">
            <Grid className="w-4 h-4 text-cyan-400" />
            <h2 className="text-base font-semibold text-slate-100">
              Interactive 4 KiB Page-Table Heatmap Grid
            </h2>
            <span
              className={`text-[11px] font-mono px-2 py-0.5 rounded border ${
                hasExactPageMap
                  ? 'bg-emerald-500/15 text-emerald-300 border-emerald-500/30'
                  : 'bg-sky-500/15 text-sky-300 border-sky-500/30'
              }`}
            >
              {hasExactPageMap
                ? 'DCMD_ZRAM_GET_PAGEMAP · 256 Pages (1.00 MiB)'
                : 'Proportional 256-Page Projection (.stats)'}
            </span>
          </div>
          <p className="text-xs text-slate-400 mt-1">
            Dual-tier page inspection across Zero-Dedup (cyan), RT LZ4 (emerald), Idle Zstd-L3 (violet), Raw 4K (amber), and Free/Discarded (slate).{counts.zstd > 0 ? ` (${counts.zstd} cold LZ4 pages actively compacted to Zstd-L3; ${counts.compressed} hot LZ4 pages remaining.)` : ''}
          </p>
        </div>

        {/* State Filter Pills */}
        <div className="flex flex-wrap items-center gap-1.5 text-xs font-mono">
          <button
            type="button"
            onClick={() => setFilter('all')}
            className={`px-2.5 py-1 rounded-md border transition cursor-pointer ${
              filter === 'all'
                ? 'bg-slate-100 text-slate-900 border-white font-semibold'
                : 'bg-slate-900/90 text-slate-300 border-slate-700 hover:border-slate-500'
            }`}
          >
            All (256)
          </button>
          <button
            type="button"
            onClick={() => setFilter(filter === 'zero' ? 'all' : 'zero')}
            className={`px-2.5 py-1 rounded-md border flex items-center gap-1.5 transition cursor-pointer ${
              filter === 'zero'
                ? 'bg-cyan-500/25 text-cyan-200 border-cyan-400'
                : 'bg-slate-900/90 text-cyan-300 border-slate-800 hover:border-cyan-500/50'
            }`}
          >
            <span className="w-2.5 h-2.5 rounded-xs bg-cyan-400 inline-block" />
            Zero ({counts.zero})
          </button>
          <button
            type="button"
            onClick={() => setFilter(filter === 'compressed' ? 'all' : 'compressed')}
            className={`px-2.5 py-1 rounded-md border flex items-center gap-1.5 transition cursor-pointer ${
              filter === 'compressed'
                ? 'bg-emerald-500/25 text-emerald-200 border-emerald-400'
                : 'bg-slate-900/90 text-emerald-300 border-slate-800 hover:border-emerald-500/50'
            }`}
          >
            <span className="w-2.5 h-2.5 rounded-xs bg-emerald-500 inline-block" />
            LZ4 ({counts.compressed})
          </button>
          <button
            type="button"
            onClick={() => setFilter(filter === 'zstd' ? 'all' : 'zstd')}
            className={`px-2.5 py-1 rounded-md border flex items-center gap-1.5 transition cursor-pointer ${
              filter === 'zstd'
                ? 'bg-violet-500/25 text-violet-200 border-violet-400'
                : 'bg-slate-900/90 text-violet-300 border-slate-800 hover:border-violet-500/50'
            }`}
          >
            <span className="w-2.5 h-2.5 rounded-xs bg-violet-500 inline-block" />
            Zstd ({counts.zstd})
          </button>
          <button
            type="button"
            onClick={() => setFilter(filter === 'raw' ? 'all' : 'raw')}
            className={`px-2.5 py-1 rounded-md border flex items-center gap-1.5 transition cursor-pointer ${
              filter === 'raw'
                ? 'bg-amber-500/25 text-amber-200 border-amber-400'
                : 'bg-slate-900/90 text-amber-300 border-slate-800 hover:border-amber-500/50'
            }`}
          >
            <span className="w-2.5 h-2.5 rounded-xs bg-amber-400 inline-block" />
            Raw ({counts.raw})
          </button>
          <button
            type="button"
            onClick={() => setFilter(filter === 'free' ? 'all' : 'free')}
            className={`px-2.5 py-1 rounded-md border flex items-center gap-1.5 transition cursor-pointer ${
              filter === 'free'
                ? 'bg-slate-700 text-slate-100 border-slate-400'
                : 'bg-slate-900/90 text-slate-400 border-slate-800 hover:border-slate-600'
            }`}
          >
            <span className="w-2.5 h-2.5 rounded-xs bg-slate-700 inline-block" />
            Free ({counts.free})
          </button>
        </div>
      </div>

      <div className="mt-4 grid grid-cols-1 xl:grid-cols-12 gap-5 items-start">
        {/* Left: 16 x 16 Page Matrix */}
        <div className="xl:col-span-7 bg-[#070c17] border border-slate-800/80 rounded-xl p-3.5">
          <div className="grid grid-cols-[4.5rem_1fr] gap-2 mb-1.5 items-center">
            <span className="text-[10px] font-mono text-slate-500 uppercase tracking-wider">
              Base Off
            </span>
            <div className="grid grid-cols-16 gap-1 text-center">
              {Array.from({ length: 16 }, (_, col) => (
                <span key={col} className="text-[10px] font-mono text-slate-500">
                  +{col.toString(16).toUpperCase()}
                </span>
              ))}
            </div>
          </div>

          <div className="space-y-1">
            {Array.from({ length: 16 }, (_, row) => {
              const rowStartPage = normalizedPages[row * 16]?.page_index ?? row * 16;
              return (
                <div key={row} className="grid grid-cols-[4.5rem_1fr] gap-2 items-center">
                  <span className="text-[10px] font-mono text-slate-400">
                    {formatHexOffset(rowStartPage)}
                  </span>
                  <div className="grid grid-cols-16 gap-1">
                    {Array.from({ length: 16 }, (_, col) => {
                      const idx = row * 16 + col;
                      const page = normalizedPages[idx];
                      const dimmed = filter !== 'all' && page.state !== filter;
                      const isPinned = pinnedIdx === idx;
                      const isActive = activeIdx === idx;

                      return (
                        <button
                          key={idx}
                          type="button"
                          aria-label={`Page ${page.page_index}, state ${page.state}, ${page.compressed_bytes} bytes`}
                          onMouseEnter={() => setHoveredIdx(idx)}
                          onMouseLeave={() => setHoveredIdx(null)}
                          onFocus={() => setHoveredIdx(idx)}
                          onClick={() => setPinnedIdx(isPinned ? null : idx)}
                          style={getCellInlineStyle(page, dimmed)}
                          className={getCellClassName(page, isActive, isPinned)}
                        />
                      );
                    })}
                  </div>
                </div>
              );
            })}
          </div>

          <div className="mt-3 pt-2.5 border-t border-slate-800/70 flex flex-wrap items-center justify-between gap-2 text-[11px] text-slate-400">
            <div className="flex flex-wrap items-center gap-3 font-mono">
              <span className="inline-flex items-center gap-1">
                <span
                  className="w-3 h-3 rounded-xs inline-block border border-emerald-400/40"
                  style={{ backgroundColor: 'rgba(16, 185, 129, 0.90)' }}
                />
                <span>LZ4 (RT)</span>
              </span>
              <span className="inline-flex items-center gap-1">
                <span
                  className="w-3 h-3 rounded-xs inline-block border border-violet-400/45"
                  style={{ backgroundColor: 'rgba(139, 92, 246, 0.90)' }}
                />
                <span>Zstd-L3 (Idle)</span>
              </span>
              <span className="text-slate-500">Brighter shade = tighter bytes</span>
            </div>
            <span className="font-mono text-slate-500">1 cell = 4,096 B (1 page)</span>
          </div>
        </div>

        {/* Right: Active Page Frame Inspector Card */}
        <div className="xl:col-span-5 rounded-xl border border-slate-800 bg-[#080e1b] p-4 space-y-4">
          <div className="flex items-center justify-between border-b border-slate-800 pb-3">
            <div>
              <div className="text-xs uppercase tracking-wider font-mono text-slate-400">
                Selected 4 KiB Page Descriptor
              </div>
              <div className="text-lg font-bold font-mono text-slate-50 mt-0.5 flex items-center gap-2">
                <span>page_index #{activePage.page_index}</span>
                <span className="text-xs font-normal text-slate-400">
                  ({formatHexOffset(activePage.page_index)})
                </span>
              </div>
            </div>

            {pinnedIdx !== null ? (
              <button
                type="button"
                onClick={() => setPinnedIdx(null)}
                className="inline-flex items-center gap-1.5 px-2.5 py-1 rounded-md text-xs font-mono bg-amber-500/15 text-amber-300 border border-amber-400/40 hover:bg-amber-500/25 cursor-pointer"
              >
                <Lock className="w-3.5 h-3.5" />
                Pinned (Unpin)
              </button>
            ) : (
              <span className="inline-flex items-center gap-1 text-[11px] font-mono text-slate-400">
                <Unlock className="w-3.5 h-3.5 text-slate-500" />
                Click cell to pin
              </span>
            )}
          </div>

          <div className="grid grid-cols-2 gap-3">
            <div className="rounded-lg bg-slate-900/90 border border-slate-800/90 p-3">
              <div className="text-[11px] text-slate-400">Page State</div>
              <div className="mt-1 flex items-center gap-2">
                <span
                  className={`inline-flex items-center px-2 py-0.5 rounded text-xs font-mono font-semibold uppercase ${
                    activePage.state === 'zero'
                      ? 'bg-cyan-500/20 text-cyan-300 border border-cyan-400/40'
                      : activePage.state === 'compressed'
                        ? 'bg-emerald-500/20 text-emerald-300 border border-emerald-400/40'
                        : activePage.state === 'zstd'
                          ? 'bg-violet-500/20 text-violet-300 border border-violet-400/45'
                          : activePage.state === 'raw'
                            ? 'bg-amber-500/20 text-amber-300 border border-amber-400/40'
                            : 'bg-slate-800 text-slate-300 border border-slate-600'
                  }`}
                >
                  {activePage.state}
                </span>
                <span className="text-[11px] font-mono text-slate-500">
                  code={stateProtocolCode}
                </span>
              </div>
              <div className="mt-1 text-[11px] text-slate-400">
                {getPageStateLabel(activePage.state)}
              </div>
            </div>

            <div className="rounded-lg bg-slate-900/90 border border-slate-800/90 p-3">
              <div className="text-[11px] text-slate-400">Device Byte Offset</div>
              <div className="mt-1 text-sm font-bold font-mono text-sky-300">
                {formatHexOffset(activePage.page_index)}
              </div>
              <div className="mt-1 text-[11px] font-mono text-slate-400">
                {formatHexRange(activePage.page_index)}
              </div>
            </div>
          </div>

          <div className="grid grid-cols-2 gap-3">
            <div className="rounded-lg bg-slate-900/90 border border-slate-800/90 p-3">
              <div className="text-[11px] text-slate-400">Compressed Bytes Stored</div>
              <div className="mt-1 text-base font-bold font-mono text-slate-100">
                {activePage.compressed_bytes.toLocaleString()} B
              </div>
              <div className="mt-0.5 text-[11px] font-mono text-slate-400">
                Logical frame: {ZRAM_PAGE_SIZE.toLocaleString()} B
              </div>
            </div>

            <div className="rounded-lg bg-slate-900/90 border border-slate-800/90 p-3">
              <div className="text-[11px] text-slate-400">Physical Space Saved</div>
              <div className="mt-1 text-base font-bold font-mono text-emerald-400">
                {activePage.state === 'free'
                  ? '— (Unallocated)'
                  : `${spaceMetrics.savedBytes.toLocaleString()} B (${spaceMetrics.savedPct.toFixed(1)}%)`}
              </div>
              <div className="mt-0.5 text-[11px] font-mono text-slate-400">
                Page Ratio: {spaceMetrics.effectiveRatioLabel}
              </div>
            </div>
          </div>

          <div className="rounded-lg bg-slate-900/70 border border-slate-800/80 p-3 space-y-2">
            <div className="flex items-center justify-between text-[11px] font-mono">
              <span className="text-slate-300">4,096 B Page Allocation Footprint</span>
              <span className="text-amber-300/90">
                Raw Fallback ≥ {ZRAM_RAW_FALLBACK_THRESHOLD} B
              </span>
            </div>
            <div className="relative h-3 w-full rounded-full bg-slate-800 overflow-hidden">
              <div
                className={`h-full transition-all duration-150 ${
                  activePage.state === 'zero'
                    ? 'bg-cyan-400'
                    : activePage.state === 'compressed'
                      ? 'bg-emerald-400'
                      : activePage.state === 'zstd'
                        ? 'bg-violet-400'
                        : activePage.state === 'raw'
                          ? 'bg-amber-400'
                          : 'bg-slate-600'
                }`}
                style={{ width: `${occupancyPct}%` }}
              />
              <div
                className="absolute top-0 bottom-0 w-[2px] bg-amber-300/80"
                style={{ left: `${(ZRAM_RAW_FALLBACK_THRESHOLD / ZRAM_PAGE_SIZE) * 100}%` }}
                title="4032 B incompressible fallback threshold"
              />
            </div>
            <div className="flex items-start gap-1.5 text-[11px] text-slate-400 leading-relaxed">
              <Info className="w-3.5 h-3.5 text-slate-400 shrink-0 mt-0.5" />
              <span>
                {activePage.state === 'zero' &&
                  '64-bit word scan detected all-zero page: 0 heap bytes allocated; reads memset 4 KiB directly.'}
                {activePage.state === 'compressed' &&
                  `Priority-aware RT LZ4 fast-path compressed 4,096 B down to ${activePage.compressed_bytes} B (${formatBytes(spaceMetrics.savedBytes)} saved).`}
                {activePage.state === 'zstd' &&
                  `Idle background compactor (prio 8) recompressed cold LZ4 page with Zstd-L3 down to ${activePage.compressed_bytes} B (${formatBytes(spaceMetrics.savedBytes)} saved) without stalling prio ≥ 15 RT writers.`}
                {activePage.state === 'raw' &&
                  'High-entropy page exceeded 4,032 B threshold; stored as raw 4,096 B frame to prevent expansion.'}
                {activePage.state === 'free' &&
                  'Page slot is unallocated or reclaimed via DCMD_ZRAM_DISCARD ioctl.'}
              </span>
            </div>
          </div>
        </div>
      </div>
    </section>
  );
};
