import type { ZramWorkloadProfile } from '../types/zram.ts';

export interface WorkloadWeights {
  zero_bss: number;
  can_telemetry: number;
  qnx_slog2: number;
  robot_episode: number;
  elf_binary: number;
  random_entropy: number;
}

export interface EcuSliceBreakdown {
  name: keyof WorkloadWeights;
  label: string;
  weightPct: number;
  logicalMb: number;
  physicalMb: number;
  savedMb: number;
  measuredRatio: number;
}

export interface EcuSavingsResult {
  targetLogicalMb: number;
  physicalDramUsedMb: number;
  metadataOverheadMb: number;
  totalPhysicalFootprintMb: number;
  dramSavedMb: number;
  dramSavedPct: number;
  effectiveRatio: number;
  slices: EcuSliceBreakdown[];
}

const DEFAULT_FALLBACK_RATIOS: Record<keyof WorkloadWeights, { ratio: number; label: string }> = {
  zero_bss: { ratio: 4096.0, label: 'Zero-Initialized BSS & Shared Memory' },
  can_telemetry: { ratio: 2.73, label: 'Automotive CAN-FD Sensor Telemetry' },
  qnx_slog2: { ratio: 5.05, label: 'QNX slog2 Structured System Logs' },
  robot_episode: { ratio: 4.15, label: 'Physical AI 500Hz Episode' },
  elf_binary: { ratio: 2.09, label: 'QNX ELF64 Binaries & Shared Objects' },
  random_entropy: { ratio: 1.0, label: 'Encrypted / High-Entropy Buffers' },
};

const PROFILE_KEYS: (keyof WorkloadWeights)[] = [
  'zero_bss',
  'can_telemetry',
  'qnx_slog2',
  'robot_episode',
  'elf_binary',
  'random_entropy',
];

export function computeEcuMemorySavings(
  targetLogicalMb: number,
  weights: Partial<WorkloadWeights>,
  profiles: ZramWorkloadProfile[]
): EcuSavingsResult {
  const clampedTargetMb = Math.min(2048, Math.max(32, targetLogicalMb));

  const profileMap = new Map<string, ZramWorkloadProfile>();
  for (const p of profiles) {
    profileMap.set(p.name, p);
  }

  let totalWeight = 0;
  for (const key of PROFILE_KEYS) {
    totalWeight += Math.max(0, weights[key] ?? 0);
  }

  const normalizedWeights: Record<keyof WorkloadWeights, number> = {
    zero_bss: 0,
    can_telemetry: 0,
    qnx_slog2: 0,
    robot_episode: 0,
    elf_binary: 0,
    random_entropy: 0,
  };

  if (totalWeight <= 0) {
    const even = 100 / PROFILE_KEYS.length;
    for (const key of PROFILE_KEYS) {
      normalizedWeights[key] = even;
    }
  } else {
    for (const key of PROFILE_KEYS) {
      normalizedWeights[key] = (Math.max(0, weights[key] ?? 0) / totalWeight) * 100;
    }
  }

  let physicalDramUsedMb = 0;
  const slices: EcuSliceBreakdown[] = [];

  for (const key of PROFILE_KEYS) {
    const weightPct = normalizedWeights[key];
    const logicalMb = (clampedTargetMb * weightPct) / 100;
    const matched = profileMap.get(key);
    const fallback = DEFAULT_FALLBACK_RATIOS[key];

    let measuredRatio = fallback.ratio;
    if (matched) {
      if (key === 'zero_bss' && matched.stored_bytes === 0 && matched.input_bytes > 0) {
        measuredRatio = Infinity;
      } else if (Number.isFinite(matched.ratio) && matched.ratio > 0) {
        measuredRatio = matched.ratio;
      } else if (matched.stored_bytes > 0 && matched.input_bytes > 0) {
        measuredRatio = matched.input_bytes / matched.stored_bytes;
      }
    }

    const physicalMb =
      !Number.isFinite(measuredRatio) || measuredRatio > 10000
        ? 0
        : logicalMb / Math.max(0.98, measuredRatio);
    const savedMb = Math.max(0, logicalMb - physicalMb);

    physicalDramUsedMb += physicalMb;
    slices.push({
      name: key,
      label: matched?.label || fallback.label,
      weightPct,
      logicalMb,
      physicalMb,
      savedMb,
      measuredRatio,
    });
  }

  const pagesCount = (clampedTargetMb * 1024 * 1024) / 4096;
  const metadataOverheadMb = (pagesCount * 16) / (1024 * 1024);
  const totalPhysicalFootprintMb = physicalDramUsedMb + metadataOverheadMb;
  const dramSavedMb = Math.max(0, clampedTargetMb - totalPhysicalFootprintMb);
  const dramSavedPct = (dramSavedMb / clampedTargetMb) * 100;
  const effectiveRatio =
    totalPhysicalFootprintMb > 0 ? clampedTargetMb / totalPhysicalFootprintMb : clampedTargetMb;

  return {
    targetLogicalMb: clampedTargetMb,
    physicalDramUsedMb,
    metadataOverheadMb,
    totalPhysicalFootprintMb,
    dramSavedMb,
    dramSavedPct,
    effectiveRatio,
    slices,
  };
}
