import React, { useMemo, useState } from 'react';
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

function getCellStyle(page: ZramPageSample, dimmed: boolean): React.CSSProperties {
  if (dimmed) {
    return { opacity: 0.14 };
  }
  if (page.state === 'compressed') {
    const tightness = 1 - Math.min(1, Math.max(0, page.compressed_bytes / ZRAM_PAGE_SIZE));
    const alpha = (0.35 + tightness * 0.62).toFixed(2);
    return { backgroundColor: `rgba(43, 212, 143, ${alpha})` };
  }
  if (page.state === 'zstd') {
    const tightness = 1 - Math.min(1, Math.max(0, page.compressed_bytes / ZRAM_PAGE_SIZE));
    const alpha = (0.38 + tightness * 0.58).toFixed(2);
    return { backgroundColor: `rgba(180, 142, 173, ${alpha})` };
  }
  if (page.state === 'zero') {
    return { backgroundColor: '#4da3ff' };
  }
  if (page.state === 'raw') {
    return { backgroundColor: '#e0a458' };
  }
  return { backgroundColor: '#181c22' };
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

  const filterItems: { id: StateFilter; label: string; count: number; swatch?: string }[] = [
    { id: 'all', label: 'all', count: 256 },
    { id: 'zero', label: 'zero', count: counts.zero, swatch: '#4da3ff' },
    { id: 'compressed', label: 'lz4', count: counts.compressed, swatch: '#2bd48f' },
    { id: 'zstd', label: 'zstd', count: counts.zstd, swatch: '#b48ead' },
    { id: 'raw', label: 'raw', count: counts.raw, swatch: '#e0a458' },
    { id: 'free', label: 'free', count: counts.free, swatch: '#343a46' },
  ];

  return (
    <section
      aria-label="4 KiB page-table map"
      className="border border-[#22262e] bg-[#121519] rounded-[2px]"
    >
      <div className="px-4 py-3 border-b border-[#22262e] flex flex-col lg:flex-row lg:items-center lg:justify-between gap-2">
        <div>
          <h2 className="text-sm font-semibold text-[#e6e9ef]">
            4 KiB page-table block map (256 pages · 1.00 MiB window)
          </h2>
          <p className="text-xs text-[#9aa2b1] mt-0.5">
            {hasExactPageMap
              ? 'Direct DCMD_ZRAM_GET_PAGEMAP capture from QNX 8.0.'
              : 'Proportional 256-page projection from /dev/zram0.stats.'}{' '}
            Click any cell to lock the register inspector.
          </p>
        </div>

        {/* Filter Bar */}
        <div className="flex flex-wrap items-center gap-1 text-[11px] font-mono">
          {filterItems.map((item) => {
            const active = filter === item.id;
            return (
              <button
                key={item.id}
                type="button"
                onClick={() => setFilter(active && item.id !== 'all' ? 'all' : item.id)}
                className={`px-2 py-0.5 border inline-flex items-center gap-1.5 cursor-pointer transition-colors ${
                  active
                    ? 'bg-[#e6e9ef] text-[#0c0e11] border-[#e6e9ef] font-semibold'
                    : 'bg-[#080a0d] text-[#9aa2b1] border-[#22262e] hover:border-[#343a46] hover:text-[#e6e9ef]'
                }`}
              >
                {item.swatch && (
                  <span
                    className="w-2 h-2 inline-block"
                    style={{ backgroundColor: item.swatch }}
                  />
                )}
                <span>
                  {item.label}:{item.count}
                </span>
              </button>
            );
          })}
        </div>
      </div>

      <div className="grid grid-cols-1 xl:grid-cols-12 divide-y xl:divide-y-0 xl:divide-x divide-[#22262e]">
        {/* Left: 16 x 16 Hex Matrix */}
        <div className="xl:col-span-7 p-4 bg-[#080a0d]">
          <div className="grid grid-cols-[4.5rem_1fr] gap-2 mb-1 items-center">
            <span className="text-[10px] font-mono text-[#68707e]">OFFSET</span>
            <div className="grid grid-cols-16 gap-[2px] text-center">
              {Array.from({ length: 16 }, (_, col) => (
                <span key={col} className="text-[10px] font-mono text-[#68707e]">
                  +{col.toString(16).toUpperCase()}
                </span>
              ))}
            </div>
          </div>

          <div className="space-y-[2px]">
            {Array.from({ length: 16 }, (_, row) => {
              const rowStartPage = normalizedPages[row * 16]?.page_index ?? row * 16;
              return (
                <div key={row} className="grid grid-cols-[4.5rem_1fr] gap-2 items-center">
                  <span className="text-[10px] font-mono text-[#9aa2b1]">
                    {formatHexOffset(rowStartPage)}
                  </span>
                  <div className="grid grid-cols-16 gap-[2px]">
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
                          style={getCellStyle(page, dimmed)}
                          className={`aspect-square w-full cursor-pointer border ${
                            isPinned
                              ? 'border-white ring-1 ring-white z-20'
                              : isActive
                                ? 'border-[#e6e9ef] z-10'
                                : 'border-[#22262e]/60 hover:border-[#9aa2b1]'
                          }`}
                        />
                      );
                    })}
                  </div>
                </div>
              );
            })}
          </div>

          <div className="mt-3 pt-2 border-t border-[#22262e] flex flex-wrap items-center justify-between gap-2 text-[10px] font-mono text-[#68707e]">
            <span>Opacity scales inversely with compressed byte size</span>
            <span>1 cell = 4,096 B page</span>
          </div>
        </div>

        {/* Right: Structured Descriptor Readout Table */}
        <div className="xl:col-span-5 flex flex-col justify-between bg-[#121519]">
          <div>
            <div className="px-4 py-3 border-b border-[#22262e] flex items-center justify-between">
              <div className="font-mono">
                <div className="text-[10px] text-[#68707e]">SELECTED SLOT DESCRIPTOR</div>
                <div className="text-sm font-semibold text-[#e6e9ef] mt-0.5">
                  page[{activePage.page_index}] · {formatHexOffset(activePage.page_index)}
                </div>
              </div>

              {pinnedIdx !== null ? (
                <button
                  type="button"
                  onClick={() => setPinnedIdx(null)}
                  className="px-2 py-0.5 border border-[#e0a458] text-[11px] font-mono text-[#e0a458] hover:bg-[#181c22] cursor-pointer"
                >
                  Unpin #{activePage.page_index}
                </button>
              ) : (
                <span className="text-[11px] font-mono text-[#68707e]">hover / click to lock</span>
              )}
            </div>

            <table className="w-full text-left border-collapse text-xs font-mono">
              <tbody className="divide-y divide-[#22262e]">
                <tr>
                  <td className="py-2 px-4 text-[#9aa2b1]">Byte range</td>
                  <td className="py-2 px-4 text-right text-[#e6e9ef]">
                    {formatHexRange(activePage.page_index)}
                  </td>
                </tr>
                <tr>
                  <td className="py-2 px-4 text-[#9aa2b1]">Slot state</td>
                  <td className="py-2 px-4 text-right text-[#e6e9ef]">
                    {activePage.state.toUpperCase()} (code={stateProtocolCode}) —{' '}
                    <span className="text-[#9aa2b1] font-sans">
                      {getPageStateLabel(activePage.state)}
                    </span>
                  </td>
                </tr>
                <tr>
                  <td className="py-2 px-4 text-[#9aa2b1]">Logical page size</td>
                  <td className="py-2 px-4 text-right text-[#e6e9ef]">
                    {ZRAM_PAGE_SIZE.toLocaleString()} B
                  </td>
                </tr>
                <tr>
                  <td className="py-2 px-4 text-[#9aa2b1]">Stored payload</td>
                  <td className="py-2 px-4 text-right text-[#e6e9ef] font-semibold">
                    {activePage.compressed_bytes.toLocaleString()} B
                  </td>
                </tr>
                <tr>
                  <td className="py-2 px-4 text-[#9aa2b1]">Bytes saved</td>
                  <td className="py-2 px-4 text-right text-[#2bd48f]">
                    {activePage.state === 'free'
                      ? '— (unallocated)'
                      : `${spaceMetrics.savedBytes.toLocaleString()} B (${spaceMetrics.savedPct.toFixed(1)}% · ${spaceMetrics.effectiveRatioLabel})`}
                  </td>
                </tr>
              </tbody>
            </table>

            {/* Linear Occupancy Meter */}
            <div className="p-4 border-t border-[#22262e] space-y-2">
              <div className="flex items-center justify-between text-[11px] font-mono">
                <span className="text-[#9aa2b1]">Slot occupancy vs. 4,096 B</span>
                <span className="text-[#68707e]">
                  raw cutoff ≥ {ZRAM_RAW_FALLBACK_THRESHOLD} B
                </span>
              </div>
              <div className="relative h-2 w-full bg-[#080a0d] border border-[#22262e]">
                <div
                  className="h-full bg-[#2bd48f]"
                  style={{ width: `${occupancyPct}%` }}
                />
                <div
                  className="absolute top-0 bottom-0 w-[1px] bg-[#e0a458]"
                  style={{ left: `${(ZRAM_RAW_FALLBACK_THRESHOLD / ZRAM_PAGE_SIZE) * 100}%` }}
                  title="4032 B incompressible fallback threshold"
                />
              </div>
              <p className="text-[11px] text-[#9aa2b1] leading-relaxed pt-1">
                {activePage.state === 'zero' &&
                  '64-bit word scan matched all zeros: 0 slab bytes allocated; reads memset 4 KiB directly.'}
                {activePage.state === 'compressed' &&
                  `RT LZ4 fast path compressed 4,096 B to ${activePage.compressed_bytes} B (${formatBytes(spaceMetrics.savedBytes)} saved).`}
                {activePage.state === 'zstd' &&
                  `Priority-8 idle worker recompressed cold LZ4 slot with Zstd-L3 to ${activePage.compressed_bytes} B without blocking RT writers.`}
                {activePage.state === 'raw' &&
                  'Incompressible frame exceeded 4,032 B cutoff; stored raw in 4,096 B slab class without header expansion.'}
                {activePage.state === 'free' &&
                  'Unallocated page slot or reclaimed via DCMD_ZRAM_DISCARD.'}
              </p>
            </div>
          </div>
        </div>
      </div>
    </section>
  );
};
