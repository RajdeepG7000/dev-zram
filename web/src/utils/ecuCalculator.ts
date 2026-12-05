import type { RealDataBenchReport, ZramWorkloadProfile } from '../types/zram.ts';

export type RealWorkloadKey =
  | 'qnx_slog2'
  | 'qnx_traces'
  | 'qnx_binaries_cores'
  | 'public_can_bus'
  | 'robotics_telemetry'
  | 'control_media';

export type CompressionTier = 'lz4' | 'zstd';

export type RealWorkloadWeights = Record<RealWorkloadKey, number>;

export interface EcuSliceBreakdown {
  name: RealWorkloadKey;
  label: string;
  sourceBadge: string;
  weightPct: number;
  logicalMb: number;
  physicalMb: number;
  savedMb: number;
  measuredRatio: number;
}

export interface EcuSavingsResult {
  targetLogicalMb: number;
  compressionTier: CompressionTier;
  physicalDramUsedMb: number;
  metadataOverheadMb: number;
  totalPhysicalFootprintMb: number;
  dramSavedMb: number;
  dramSavedPct: number;
  effectiveRatio: number;
  slices: EcuSliceBreakdown[];
}

const SLICE_DEFS: {
  key: RealWorkloadKey;
  exactCategories: string[];
  label: string;
  defaultSource: string;
  fallbackCategorySubstrings: string[];
  fallbackLz4: number;
  fallbackZstd: number;
}[] = [
  {
    key: 'qnx_slog2',
    exactCategories: ['qnx_slog2'],
    label: 'QNX 8.0 slog2 System Logs',
    defaultSource: 'Real QNX 8.0 VM',
    fallbackCategorySubstrings: ['slog2'],
    fallbackLz4: 4.34,
    fallbackZstd: 6.45,
  },
  {
    key: 'qnx_traces',
    exactCategories: ['qnx_traces', 'qnx_trace_kev', 'qnx_trace_text'],
    label: 'QNX 8.0 Kernel Traces (.kev / text)',
    defaultSource: 'Real QNX 8.0 VM',
    fallbackCategorySubstrings: ['trace', 'kev'],
    fallbackLz4: 2.71,
    fallbackZstd: 4.45,
  },
  {
    key: 'qnx_binaries_cores',
    exactCategories: ['qnx_binaries_cores', 'qnx_binaries', 'qnx_coredump'],
    label: 'QNX 8.0 ELF Binaries & Core Dumps',
    defaultSource: 'Real QNX 8.0 VM',
    fallbackCategorySubstrings: ['binar', 'core', 'elf'],
    fallbackLz4: 1.47,
    fallbackZstd: 1.88,
  },
  {
    key: 'public_can_bus',
    exactCategories: ['public_can_bus'],
    label: 'Automotive CAN Bus Logs (Public)',
    defaultSource: 'Public Dataset (comma.ai OpenDBC)',
    fallbackCategorySubstrings: ['can_bus', 'opendbc'],
    fallbackLz4: 1.88,
    fallbackZstd: 2.54,
  },
  {
    key: 'robotics_telemetry',
    exactCategories: ['robotics_telemetry', 'public_robotics'],
    label: 'Robot Arm Telemetry (HF LeRobot)',
    defaultSource: 'Public Dataset (HF LeRobot)',
    fallbackCategorySubstrings: ['robotics', 'lerobot'],
    fallbackLz4: 1.87,
    fallbackZstd: 2.62,
  },
  {
    key: 'control_media',
    exactCategories: ['control_media'],
    label: 'Compressed Camera Media (Control ~1x)',
    defaultSource: 'Media Control ~1x (PNG/JPEG)',
    fallbackCategorySubstrings: ['control_media', 'media'],
    fallbackLz4: 1.0,
    fallbackZstd: 1.0,
  },
];

function computeCategoryGroupRatio(
  cats: RealDataBenchReport['categories'],
  tier: CompressionTier,
  includeZeros: boolean
): { ratio: number; sourceBadge: string } {
  const totalOrig = cats.reduce(
    (acc, c) => acc + (includeZeros ? c.orig_bytes : c.non_zero_bytes),
    0
  );
  const totalStored = cats.reduce(
    (acc, c) => acc + (tier === 'zstd' ? c.zstd_bytes : c.lz4_bytes),
    0
  );
  const ratio =
    totalOrig > 0 && totalStored > 0
      ? Number((totalOrig / totalStored).toFixed(2))
      : tier === 'zstd'
        ? includeZeros
          ? cats[0].zstd_ratio_with_zeros
          : cats[0].zstd_ratio_without_zeros
        : includeZeros
          ? cats[0].lz4_ratio_with_zeros
          : cats[0].lz4_ratio_without_zeros;
  return {
    ratio: Math.max(1.0, ratio),
    sourceBadge: cats[0].data_source,
  };
}

function resolveRealRatioForSlice(
  def: (typeof SLICE_DEFS)[number],
  realData: RealDataBenchReport | undefined,
  tier: CompressionTier,
  includeZeros: boolean
): { ratio: number; sourceBadge: string } {
  if (!realData) {
    return {
      ratio: tier === 'zstd' ? def.fallbackZstd : def.fallbackLz4,
      sourceBadge: def.defaultSource,
    };
  }

  // 1. Strict exact category match FIRST (prevents cross-category contamination like comma2k19 JPEG -> public_can_bus)
  const exactCats = realData.categories.filter((c) =>
    def.exactCategories.includes(c.category.toLowerCase())
  );
  if (exactCats.length > 0) {
    const res = computeCategoryGroupRatio(exactCats, tier, includeZeros);
    return {
      ratio: res.ratio,
      sourceBadge: res.sourceBadge || def.defaultSource,
    };
  }

  // 2. Fallback substring match against category key ONLY (never data_source)
  const fallbackCats = realData.categories.filter((c) => {
    const catKey = c.category.toLowerCase();
    return def.fallbackCategorySubstrings.some((m) => catKey.includes(m));
  });
  if (fallbackCats.length > 0) {
    const res = computeCategoryGroupRatio(fallbackCats, tier, includeZeros);
    return {
      ratio: res.ratio,
      sourceBadge: res.sourceBadge || def.defaultSource,
    };
  }

  // 3. Fallback exact category match against files[]
  const exactFiles = realData.files.filter((f) =>
    def.exactCategories.includes(f.category.toLowerCase())
  );
  if (exactFiles.length > 0) {
    const totalOrig = exactFiles.reduce(
      (acc, f) => acc + (includeZeros ? f.orig_bytes : f.non_zero_bytes),
      0
    );
    const totalStored = exactFiles.reduce(
      (acc, f) => acc + (tier === 'zstd' ? f.zstd_stored_bytes : f.lz4_stored_bytes),
      0
    );
    const ratio =
      totalOrig > 0 && totalStored > 0
        ? Number((totalOrig / totalStored).toFixed(2))
        : tier === 'zstd'
          ? def.fallbackZstd
          : def.fallbackLz4;
    return {
      ratio: Math.max(1.0, ratio),
      sourceBadge: exactFiles[0].data_source || def.defaultSource,
    };
  }

  return {
    ratio: tier === 'zstd' ? def.fallbackZstd : def.fallbackLz4,
    sourceBadge: def.defaultSource,
  };
}

export function computeEcuMemorySavings(
  targetLogicalMb: number,
  weights: Partial<RealWorkloadWeights>,
  realData?: RealDataBenchReport,
  tier: CompressionTier = 'zstd',
  includeZeros = false,
  _legacyProfiles?: ZramWorkloadProfile[]
): EcuSavingsResult {
  const clampedTargetMb = Math.min(2048, Math.max(32, targetLogicalMb));

  let totalWeight = 0;
  for (const def of SLICE_DEFS) {
    totalWeight += Math.max(0, weights[def.key] ?? 0);
  }

  let physicalDramUsedMb = 0;
  const slices: EcuSliceBreakdown[] = [];

  for (const def of SLICE_DEFS) {
    const weightPct =
      totalWeight <= 0
        ? 100 / SLICE_DEFS.length
        : (Math.max(0, weights[def.key] ?? 0) / totalWeight) * 100;
    const logicalMb = (clampedTargetMb * weightPct) / 100;
    const { ratio, sourceBadge } = resolveRealRatioForSlice(def, realData, tier, includeZeros);

    const physicalMb = logicalMb / Math.max(1.0, ratio);
    const savedMb = Math.max(0, logicalMb - physicalMb);
    physicalDramUsedMb += physicalMb;

    slices.push({
      name: def.key,
      label: def.label,
      sourceBadge,
      weightPct,
      logicalMb,
      physicalMb,
      savedMb,
      measuredRatio: ratio,
    });
  }

  // Estimate fixed 12-class zero-malloc slab rounding + out-of-band descriptor overhead (~5.5% of compressed payload + 16 B/page slot table)
  const pagesCount = (clampedTargetMb * 1024 * 1024) / 4096;
  const slotTableMb = (pagesCount * 16) / (1024 * 1024);
  const slabRoundingMb = physicalDramUsedMb * 0.055;
  const metadataOverheadMb = slotTableMb + slabRoundingMb;
  const totalPhysicalFootprintMb = Math.min(clampedTargetMb, physicalDramUsedMb + metadataOverheadMb);
  const dramSavedMb = Math.max(0, clampedTargetMb - totalPhysicalFootprintMb);
  const dramSavedPct = (dramSavedMb / clampedTargetMb) * 100;
  const effectiveRatio =
    totalPhysicalFootprintMb > 0 ? clampedTargetMb / totalPhysicalFootprintMb : 1.0;

  return {
    targetLogicalMb: clampedTargetMb,
    compressionTier: tier,
    physicalDramUsedMb,
    metadataOverheadMb,
    totalPhysicalFootprintMb,
    dramSavedMb,
    dramSavedPct,
    effectiveRatio,
    slices,
  };
}
