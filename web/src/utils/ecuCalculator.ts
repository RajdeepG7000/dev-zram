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
  label: string;
  defaultSource: string;
  categoryMatchers: string[];
  fallbackLz4: number;
  fallbackZstd: number;
}[] = [
  {
    key: 'qnx_slog2',
    label: 'QNX 8.0 slog2 System Logs',
    defaultSource: 'Real QNX 8.0 VM',
    categoryMatchers: ['slog2', 'log'],
    fallbackLz4: 3.1,
    fallbackZstd: 4.5,
  },
  {
    key: 'qnx_traces',
    label: 'QNX 8.0 Kernel Traces (.kev / text)',
    defaultSource: 'Real QNX 8.0 VM',
    categoryMatchers: ['trace', 'kev'],
    fallbackLz4: 2.3,
    fallbackZstd: 3.4,
  },
  {
    key: 'qnx_binaries_cores',
    label: 'QNX 8.0 ELF Binaries & Core Dumps',
    defaultSource: 'Real QNX 8.0 VM',
    categoryMatchers: ['binar', 'elf', 'core', 'dump'],
    fallbackLz4: 1.75,
    fallbackZstd: 2.35,
  },
  {
    key: 'public_can_bus',
    label: 'Automotive CAN Bus Logs (Public)',
    defaultSource: 'Public Dataset',
    categoryMatchers: ['can', 'comma', 'dbc', 'auto'],
    fallbackLz4: 2.4,
    fallbackZstd: 3.2,
  },
  {
    key: 'robotics_telemetry',
    label: 'Robot Arm Telemetry (LeRobot / MuJoCo)',
    defaultSource: 'Public / Simulated',
    categoryMatchers: ['robot', 'lerobot', 'episode', 'mujoco'],
    fallbackLz4: 2.1,
    fallbackZstd: 2.9,
  },
  {
    key: 'control_media',
    label: 'Compressed Camera Media (Control ~1x)',
    defaultSource: 'Media Control ~1x',
    categoryMatchers: ['media', 'control', 'jpeg', 'png', 'video'],
    fallbackLz4: 1.0,
    fallbackZstd: 1.0,
  },
];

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

  // Match real-data categories first, then individual files if categories are coarse
  const matchedCats = realData.categories.filter((c) => {
    const hay = `${c.category} ${c.data_source}`.toLowerCase();
    return def.categoryMatchers.some((m) => hay.includes(m));
  });

  if (matchedCats.length > 0) {
    const totalOrig = matchedCats.reduce(
      (acc, c) => acc + (includeZeros ? c.orig_bytes : c.non_zero_bytes),
      0
    );
    const totalStored = matchedCats.reduce(
      (acc, c) => acc + (tier === 'zstd' ? c.zstd_bytes : c.lz4_bytes),
      0
    );
    const ratio =
      totalOrig > 0 && totalStored > 0
        ? Number((totalOrig / totalStored).toFixed(2))
        : tier === 'zstd'
          ? matchedCats[0].zstd_ratio_without_zeros
          : matchedCats[0].lz4_ratio_without_zeros;
    return {
      ratio: Math.max(1.0, ratio),
      sourceBadge: matchedCats[0].data_source || def.defaultSource,
    };
  }

  const matchedFiles = realData.files.filter((f) => {
    const hay = `${f.category} ${f.relpath} ${f.description} ${f.data_source}`.toLowerCase();
    return def.categoryMatchers.some((m) => hay.includes(m));
  });

  if (matchedFiles.length > 0) {
    const totalOrig = matchedFiles.reduce(
      (acc, f) => acc + (includeZeros ? f.orig_bytes : f.non_zero_bytes),
      0
    );
    const totalStored = matchedFiles.reduce(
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
      sourceBadge: matchedFiles[0].data_source || def.defaultSource,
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
      totalWeight <= 0 ? 100 / SLICE_DEFS.length : (Math.max(0, weights[def.key] ?? 0) / totalWeight) * 100;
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

  const pagesCount = (clampedTargetMb * 1024 * 1024) / 4096;
  const metadataOverheadMb = (pagesCount * 16) / (1024 * 1024);
  const totalPhysicalFootprintMb = physicalDramUsedMb + metadataOverheadMb;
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
