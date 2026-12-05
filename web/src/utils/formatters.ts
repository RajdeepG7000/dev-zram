import type { PageState, ZramPageSample } from '../types/zram.ts';

export const ZRAM_PAGE_SIZE = 4096;
export const ZRAM_RAW_FALLBACK_THRESHOLD = 4032;

export function formatBytes(bytes: number, decimals = 2): string {
  if (!Number.isFinite(bytes) || bytes < 0) return '0 B';
  if (bytes === 0) return '0 B';
  if (bytes < 1024) return `${Math.round(bytes)} B`;
  const k = 1024;
  const units = ['KiB', 'MiB', 'GiB', 'TiB'];
  const i = Math.min(units.length - 1, Math.floor(Math.log(bytes) / Math.log(k)) - 1);
  const val = bytes / Math.pow(k, i + 1);
  return `${val.toFixed(decimals)} ${units[i]}`;
}

export function formatHexOffset(pageIndex: number): string {
  const byteOffset = Math.max(0, Math.trunc(pageIndex)) * ZRAM_PAGE_SIZE;
  return `0x${byteOffset.toString(16).toUpperCase().padStart(6, '0')}`;
}

export function formatHexRange(pageIndex: number): string {
  const start = Math.max(0, Math.trunc(pageIndex)) * ZRAM_PAGE_SIZE;
  const end = start + ZRAM_PAGE_SIZE - 1;
  return `0x${start.toString(16).toUpperCase().padStart(6, '0')} – 0x${end.toString(16).toUpperCase().padStart(6, '0')}`;
}

export function computePageSpaceSaved(page: ZramPageSample): {
  savedBytes: number;
  savedPct: number;
  effectiveRatioLabel: string;
} {
  if (page.state === 'free') {
    return {
      savedBytes: 0,
      savedPct: 0,
      effectiveRatioLabel: 'Unallocated',
    };
  }
  if (page.state === 'zero') {
    return {
      savedBytes: ZRAM_PAGE_SIZE,
      savedPct: 100,
      effectiveRatioLabel: '∞ (0 B alloc)',
    };
  }
  if (page.state === 'raw') {
    return {
      savedBytes: 0,
      savedPct: 0,
      effectiveRatioLabel: '1.00x (raw 4K)',
    };
  }
  // Both 'compressed' (LZ4) and 'zstd' (background Zstd level-3 compacted)
  const clamped = Math.max(1, Math.min(ZRAM_PAGE_SIZE, Math.round(page.compressed_bytes)));
  const savedBytes = Math.max(0, ZRAM_PAGE_SIZE - clamped);
  const savedPct = (savedBytes / ZRAM_PAGE_SIZE) * 100;
  const ratio = ZRAM_PAGE_SIZE / clamped;
  return {
    savedBytes,
    savedPct,
    effectiveRatioLabel: `${ratio.toFixed(2)}x`,
  };
}

export function getPageStateLabel(state: PageState): string {
  switch (state) {
    case 'zero':
      return 'Zero-Page Dedup';
    case 'compressed':
      return 'LZ4 Fast-Path';
    case 'zstd':
      return 'Zstd Idle-Compacted';
    case 'raw':
      return 'Raw 4 KiB Fallback';
    case 'free':
      return 'Free / Reclaimed';
  }
}

export function getPageStateProtocolCode(state: PageState): number {
  switch (state) {
    case 'free':
      return 0;
    case 'zero':
      return 1;
    case 'compressed':
      return 2;
    case 'raw':
      return 3;
    case 'zstd':
      return 4;
  }
}
