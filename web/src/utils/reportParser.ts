export { isBaselineVsDevbRamReportJson, isCrashIsolationReportJson, isRealDataReportJson, isRtIsolationReportJson, parseBaselineVsDevbRamReport, parseCrashIsolationReport, parseRealDataReport, parseRtIsolationReport } from './realDataParser.ts';
import type {
  PageState,
  ParsedPhysicalAiDataset,
  ParsedZramDataset,
  PhysicalAiEpisodeReport,
  PhysicalAiReplayPoint,
  PhysicalAiTrajectoryPoint,
  ZramBenchReport,
  ZramPageSample,
  ZramSummary,
  ZramTargetInfo,
  ZramWorkloadProfile,
} from '../types/zram.ts';
import { ZRAM_PAGE_SIZE } from './formatters.ts';

export class ZramParseError extends Error {
  constructor(message: string) {
    super(message);
    this.name = 'ZramParseError';
  }
}

type UnknownRecord = Record<string, unknown>;

function isRecord(val: unknown): val is UnknownRecord {
  return typeof val === 'object' && val !== null && !Array.isArray(val);
}

function parseNumericToken(raw: unknown): number | undefined {
  if (typeof raw === 'number') return Number.isFinite(raw) ? raw : undefined;
  if (typeof raw === 'boolean') return raw ? 1 : 0;
  if (typeof raw !== 'string') return undefined;

  const trimmed = raw.trim();
  if (!trimmed) return undefined;

  const parenBytes = trimmed.match(/\(\s*([0-9]+)\s*(?:bytes?|B)\s*\)/i);
  if (parenBytes) return Number(parenBytes[1]);

  const unitMatch = trimmed.match(
    /^([+-]?[0-9]+(?:\.[0-9]+)?)\s*(GiB|GB|G|MiB|MB|M|KiB|KB|K|bytes?|B|us|µs)$/i
  );
  if (unitMatch) {
    const base = Number(unitMatch[1]);
    const unit = unitMatch[2].toUpperCase();
    if (!Number.isFinite(base)) return undefined;
    if (unit === 'GIB' || unit === 'GB' || unit === 'G') return Math.round(base * 1024 * 1024 * 1024);
    if (unit === 'MIB' || unit === 'MB' || unit === 'M') return Math.round(base * 1024 * 1024);
    if (unit === 'KIB' || unit === 'KB' || unit === 'K') return Math.round(base * 1024);
    if (unit === 'US' || unit === 'µS') return base;
    return Math.round(base);
  }

  const suffixMatch = trimmed.match(/^([+-]?[0-9]+(?:\.[0-9]+)?)\s*[xX%]$/);
  if (suffixMatch) {
    const val = Number(suffixMatch[1]);
    return Number.isFinite(val) ? val : undefined;
  }

  const decomma = trimmed.replace(/,/g, '');
  if (/^[+-]?[0-9]+(?:\.[0-9]+)?$/.test(decomma)) {
    const val = Number(decomma);
    return Number.isFinite(val) ? val : undefined;
  }

  const leading = decomma.match(/^([+-]?[0-9]+(?:\.[0-9]+)?)(?:[xX%]|\b)/);
  if (leading) {
    const val = Number(leading[1]);
    return Number.isFinite(val) ? val : undefined;
  }

  return undefined;
}

function pickNumber(obj: UnknownRecord, keys: string[]): number | undefined {
  for (const key of keys) {
    if (key in obj) {
      const parsed = parseNumericToken(obj[key]);
      if (parsed !== undefined) {
        if (parsed < 0) {
          throw new ZramParseError(`Negative metric value (${parsed}) for field "${key}" is invalid.`);
        }
        return parsed;
      }
    }
  }
  return undefined;
}

function pickOptionalBoolean(obj: UnknownRecord, keys: string[]): boolean | undefined {
  for (const key of keys) {
    if (key in obj) {
      const val = obj[key];
      if (typeof val === 'boolean') return val;
      if (typeof val === 'number') return val > 0;
      if (typeof val === 'string') {
        const lower = val.trim().toLowerCase();
        if (['true', 'yes', 'ok', 'pass', 'passed', '1', 'verified', 'active'].includes(lower))
          return true;
        if (['false', 'no', 'fail', 'failed', '0', 'inactive'].includes(lower)) return false;
      }
    }
  }
  return undefined;
}

function pickBoolean(obj: UnknownRecord, keys: string[], fallback: boolean): boolean {
  return pickOptionalBoolean(obj, keys) ?? fallback;
}

function pickString(obj: UnknownRecord, keys: string[], fallback: string): string {
  for (const key of keys) {
    const val = obj[key];
    if (typeof val === 'string' && val.trim().length > 0) return val.trim();
  }
  return fallback;
}

export function normalizePageState(raw: unknown): PageState {
  if (typeof raw === 'number') {
    if (raw === 0) return 'free';
    if (raw === 1) return 'zero';
    if (raw === 2) return 'compressed';
    if (raw === 3) return 'raw';
    if (raw === 4) return 'zstd';
    throw new ZramParseError(`Unknown numeric page state code: ${raw}`);
  }
  if (typeof raw === 'string') {
    const lower = raw.trim().toLowerCase();
    if (lower === 'free' || lower === '0' || lower === 'unallocated') return 'free';
    if (lower === 'zero' || lower === '1' || lower === 'same') return 'zero';
    if (lower === 'compressed' || lower === '2' || lower === 'lz4') return 'compressed';
    if (lower === 'raw' || lower === '3' || lower === 'uncompressed' || lower === 'huge') return 'raw';
    if (lower === 'zstd' || lower === '4' || lower === 'zstd_compressed') return 'zstd';
  }
  throw new ZramParseError(`Invalid page_map_sample state: ${String(raw)}`);
}

function buildSummaryFromRecord(rec: UnknownRecord, topLevel?: UnknownRecord): ZramSummary {
  const disksize_bytes = pickNumber(rec, [
    'disksize_bytes',
    'disksize',
    'disk_size_bytes',
    'disk_size',
    'logical_size_bytes',
    'logical_disk_size',
  ]);
  const pages_total_raw = pickNumber(rec, ['pages_total', 'total_pages', 'num_pages']);

  if (disksize_bytes === undefined && pages_total_raw === undefined) {
    throw new ZramParseError(
      'Missing required zram capacity fields (expected "disksize_bytes" or "pages_total").'
    );
  }

  const resolvedDiskSize =
    disksize_bytes !== undefined ? disksize_bytes : (pages_total_raw ?? 0) * ZRAM_PAGE_SIZE;
  const pages_total =
    pages_total_raw !== undefined
      ? Math.round(pages_total_raw)
      : Math.floor(resolvedDiskSize / ZRAM_PAGE_SIZE);

  const mem_limit_bytes =
    pickNumber(rec, [
      'mem_limit_bytes',
      'mem_limit',
      'memory_limit_bytes',
      'memory_limit',
      'physical_mem_limit',
    ]) ?? 0;

  const pages_zero = Math.round(pickNumber(rec, ['pages_zero', 'zero_pages', 'same_pages']) ?? 0);
  const pages_compressed = Math.round(
    pickNumber(rec, ['pages_compressed', 'compressed_pages', 'compr_pages', 'lz4_pages']) ?? 0
  );
  const pages_zstd = Math.round(
    pickNumber(rec, ['pages_zstd', 'zstd_pages', 'compacted_pages']) ?? 0
  );
  const pages_raw = Math.round(
    pickNumber(rec, ['pages_raw', 'raw_pages', 'uncompressed_pages', 'huge_pages']) ?? 0
  );
  const pages_used = Math.round(
    pickNumber(rec, ['pages_used', 'used_pages']) ??
      pages_zero + pages_compressed + pages_zstd + pages_raw
  );

  const orig_data_bytes =
    pickNumber(rec, [
      'orig_data_bytes',
      'orig_data_size',
      'orig_bytes',
      'original_data_bytes',
      'original_bytes',
      'original_data',
      'orig_data',
    ]) ?? pages_used * ZRAM_PAGE_SIZE;

  const compr_data_bytes =
    pickNumber(rec, [
      'compr_data_bytes',
      'compr_data_size',
      'compr_bytes',
      'compressed_data_bytes',
      'compressed_bytes',
      'compressed_data',
      'compr_data',
    ]) ?? 0;

  const mem_used_total =
    pickNumber(rec, [
      'mem_used_total',
      'mem_used_bytes',
      'mem_used',
      'total_ram_used',
      'memory_used_bytes',
    ]) ?? compr_data_bytes;

  const explicitRatio = pickNumber(rec, ['compression_ratio', 'ratio']);
  const denom = mem_used_total > 0 ? mem_used_total : compr_data_bytes;
  const compression_ratio =
    explicitRatio !== undefined && explicitRatio > 0
      ? explicitRatio
      : orig_data_bytes > 0 && denom > 0
        ? Number((orig_data_bytes / denom).toFixed(2))
        : orig_data_bytes > 0 && denom === 0
          ? Number(pages_used.toFixed(2))
          : 1.0;

  const explicitSavedPct = pickNumber(rec, ['ram_saved_pct', 'saved_pct', 'memory_saved_pct']);
  const ram_saved_pct =
    explicitSavedPct !== undefined
      ? explicitSavedPct
      : orig_data_bytes > 0
        ? Number((Math.max(0, (1 - denom / orig_data_bytes) * 100)).toFixed(2))
        : 0;

  const read_ops = Math.round(pickNumber(rec, ['read_ops', 'num_reads', 'reads', 'read_count']) ?? 0);
  const write_ops = Math.round(
    pickNumber(rec, ['write_ops', 'num_writes', 'writes', 'write_count']) ?? 0
  );
  const failed_writes = pickNumber(rec, ['failed_writes', 'write_errors', 'enospc_writes']);
  const discard_ops = pickNumber(rec, ['discard_ops', 'num_discards', 'discards']);
  const peak_mem_used = pickNumber(rec, ['peak_mem_used', 'mem_used_max', 'peak_mem_bytes']);

  const bg_compactions =
    pickNumber(rec, ['bg_compactions', 'zstd_compactions', 'compactions']) ??
    (topLevel ? pickNumber(topLevel, ['bg_compactions']) : undefined);
  const snapshot_active =
    pickOptionalBoolean(rec, ['snapshot_active', 'snap_active']) ??
    (topLevel ? pickOptionalBoolean(topLevel, ['snapshot_active']) : undefined);
  const snapshot_latency_us =
    pickNumber(rec, ['snapshot_latency_us', 'snap_latency_us', 'snapshot_us']) ??
    (topLevel ? pickNumber(topLevel, ['snapshot_latency_us', 'snap_latency_us']) : undefined);
  const snapshot_cow_faults =
    pickNumber(rec, ['snapshot_cow_faults', 'cow_faults', 'snap_cow_faults']) ??
    (topLevel ? pickNumber(topLevel, ['snapshot_cow_faults', 'cow_faults']) : undefined);
  const snapshot_verified =
    pickOptionalBoolean(rec, ['snapshot_verified', 'snap_verified', 'cow_verified']) ??
    (topLevel ? pickOptionalBoolean(topLevel, ['snapshot_verified']) : undefined);
  const rt_fastpath_writes = pickNumber(rec, ['rt_fastpath_writes', 'rt_writes']);
  const std_writes = pickNumber(rec, ['std_writes', 'normal_writes']);
  const slab_arena_bytes = pickNumber(rec, ['slab_arena_bytes', 'arena_bytes']);
  const slab_used_bytes = pickNumber(rec, ['slab_used_bytes']);
  const runtime_malloc_calls = pickNumber(rec, ['runtime_malloc_calls', 'malloc_calls']);

  const qnx6_mount_verified =
    pickOptionalBoolean(rec, [
      'qnx6_mount_verified',
      'fs_qnx6_verified',
      'mnt_zram_verified',
      'mount_verified',
    ]) ??
    (topLevel
      ? pickOptionalBoolean(topLevel, ['qnx6_mount_verified', 'fs_qnx6_verified', 'mnt_zram_verified'])
      : undefined);

  const integrity_checks_passed = pickBoolean(
    rec,
    ['integrity_checks_passed', 'integrity_passed', 'verified'],
    true
  );

  return {
    disksize_bytes: resolvedDiskSize,
    mem_limit_bytes,
    orig_data_bytes,
    compr_data_bytes,
    mem_used_total,
    compression_ratio,
    ram_saved_pct,
    pages_total,
    pages_used,
    pages_zero,
    pages_compressed,
    pages_zstd,
    pages_raw,
    read_ops,
    write_ops,
    integrity_checks_passed,
    ...(failed_writes !== undefined ? { failed_writes: Math.round(failed_writes) } : {}),
    ...(discard_ops !== undefined ? { discard_ops: Math.round(discard_ops) } : {}),
    ...(peak_mem_used !== undefined ? { peak_mem_used: Math.round(peak_mem_used) } : {}),
    ...(bg_compactions !== undefined ? { bg_compactions: Math.round(bg_compactions) } : {}),
    ...(snapshot_active !== undefined ? { snapshot_active } : {}),
    ...(snapshot_latency_us !== undefined ? { snapshot_latency_us } : {}),
    ...(snapshot_cow_faults !== undefined
      ? { snapshot_cow_faults: Math.round(snapshot_cow_faults) }
      : {}),
    ...(snapshot_verified !== undefined ? { snapshot_verified } : {}),
    ...(rt_fastpath_writes !== undefined
      ? { rt_fastpath_writes: Math.round(rt_fastpath_writes) }
      : {}),
    ...(std_writes !== undefined ? { std_writes: Math.round(std_writes) } : {}),
    ...(qnx6_mount_verified !== undefined ? { qnx6_mount_verified } : {}),
    ...(slab_arena_bytes !== undefined ? { slab_arena_bytes: Math.round(slab_arena_bytes) } : {}),
    ...(slab_used_bytes !== undefined ? { slab_used_bytes: Math.round(slab_used_bytes) } : {}),
    ...(runtime_malloc_calls !== undefined
      ? { runtime_malloc_calls: Math.round(runtime_malloc_calls) }
      : {}),
  };
}

function synthesizePageMapFromSummary(summary: ZramSummary, count = 256): ZramPageSample[] {
  const total = Math.max(1, summary.pages_total);
  const scale = count / total;

  let zeroSlots = Math.round(summary.pages_zero * scale);
  let comprSlots = Math.round(summary.pages_compressed * scale);
  let zstdSlots = Math.round(summary.pages_zstd * scale);
  let rawSlots = Math.round(summary.pages_raw * scale);

  if (summary.pages_zero > 0 && zeroSlots === 0) zeroSlots = 1;
  if (summary.pages_compressed > 0 && comprSlots === 0) comprSlots = 1;
  if (summary.pages_zstd > 0 && zstdSlots === 0) zstdSlots = 1;
  if (summary.pages_raw > 0 && rawSlots === 0) rawSlots = 1;

  while (zeroSlots + comprSlots + zstdSlots + rawSlots > count) {
    if (comprSlots >= zeroSlots && comprSlots >= zstdSlots && comprSlots >= rawSlots && comprSlots > 1)
      comprSlots--;
    else if (zstdSlots >= zeroSlots && zstdSlots >= rawSlots && zstdSlots > 1) zstdSlots--;
    else if (zeroSlots >= rawSlots && zeroSlots > 1) zeroSlots--;
    else if (rawSlots > 1) rawSlots--;
    else break;
  }

  const totalCompressedPages = Math.max(1, summary.pages_compressed + summary.pages_zstd);
  const avgComprBytes = Math.max(
    64,
    Math.min(
      4031,
      Math.round(
        Math.max(0, summary.compr_data_bytes - summary.pages_raw * ZRAM_PAGE_SIZE) /
          totalCompressedPages
      )
    )
  );

  const samples: ZramPageSample[] = [];
  for (let i = 0; i < count; i++) {
    if (i < zeroSlots) {
      samples.push({ page_index: i, state: 'zero', compressed_bytes: 0 });
    } else if (i < zeroSlots + comprSlots) {
      const wave = ((i * 37) % 11) - 5;
      const bytes = Math.max(64, Math.min(4031, Math.round(avgComprBytes + wave * 68)));
      samples.push({ page_index: i, state: 'compressed', compressed_bytes: bytes });
    } else if (i < zeroSlots + comprSlots + zstdSlots) {
      const wave = ((i * 29) % 9) - 4;
      const zstdAvg = Math.max(64, Math.round(avgComprBytes * 0.72));
      const bytes = Math.max(64, Math.min(3960, Math.round(zstdAvg + wave * 48)));
      samples.push({ page_index: i, state: 'zstd', compressed_bytes: bytes });
    } else if (i < zeroSlots + comprSlots + zstdSlots + rawSlots) {
      samples.push({ page_index: i, state: 'raw', compressed_bytes: ZRAM_PAGE_SIZE });
    } else {
      samples.push({ page_index: i, state: 'free', compressed_bytes: 0 });
    }
  }
  return samples;
}

function parseProfiles(rawProfiles: unknown): ZramWorkloadProfile[] {
  if (!Array.isArray(rawProfiles)) return [];
  return rawProfiles.map((item, idx) => {
    if (!isRecord(item)) throw new ZramParseError(`Profile at index ${idx} must be an object.`);
    const name = pickString(item, ['name', 'id', 'profile'], `profile_${idx}`);
    const label = pickString(item, ['label', 'title', 'description'], name);
    const input_bytes = pickNumber(item, ['input_bytes', 'orig_bytes', 'bytes']) ?? 0;
    const stored_bytes = pickNumber(item, ['stored_bytes', 'compr_bytes', 'compressed_bytes']) ?? 0;
    const ratio =
      pickNumber(item, ['ratio', 'compression_ratio']) ??
      (stored_bytes > 0 ? Number((input_bytes / stored_bytes).toFixed(2)) : 0);
    const write_mbps = pickNumber(item, ['write_mbps', 'write_throughput_mbps']) ?? 0;
    const read_mbps = pickNumber(item, ['read_mbps', 'read_throughput_mbps']) ?? 0;
    const p50_write_us = pickNumber(item, ['p50_write_us', 'write_p50_us']) ?? 0;
    const p99_write_us = pickNumber(item, ['p99_write_us', 'write_p99_us']) ?? 0;
    const p50_read_us = pickNumber(item, ['p50_read_us', 'read_p50_us']) ?? 0;
    const p99_read_us = pickNumber(item, ['p99_read_us', 'read_p99_us']) ?? 0;
    const verified = pickBoolean(item, ['verified', 'passed', 'crc_ok'], true);

    return {
      name,
      label,
      input_bytes,
      stored_bytes,
      ratio,
      write_mbps,
      read_mbps,
      p50_write_us,
      p99_write_us,
      p50_read_us,
      p99_read_us,
      verified,
    };
  });
}

function parsePageMapSample(rawSample: unknown): ZramPageSample[] {
  if (!Array.isArray(rawSample)) return [];
  return rawSample.map((entry, idx) => {
    if (!isRecord(entry)) throw new ZramParseError(`page_map_sample[${idx}] must be an object.`);
    const page_index = Math.round(pickNumber(entry, ['page_index', 'index', 'page']) ?? idx);
    const state = normalizePageState(entry.state);
    const rawBytes = pickNumber(entry, ['compressed_bytes', 'bytes', 'size']) ?? 0;
    const compressed_bytes =
      state === 'free' || state === 'zero'
        ? 0
        : state === 'raw'
          ? ZRAM_PAGE_SIZE
          : Math.round(rawBytes);

    return { page_index, state, compressed_bytes };
  });
}

function detectPlaceholder(
  target: { sysname: string; release: string; version?: string; controller?: string },
  rawObj?: UnknownRecord
): boolean {
  if (rawObj && rawObj.is_placeholder === true) return true;
  const combined = `${target.sysname} ${target.version ?? ''} ${target.controller ?? ''} ${target.release}`.toUpperCase();
  return combined.includes('PLACEHOLDER') || combined.includes('SYNTHETIC_PREVIEW');
}

function canonicalizeTextKey(rawKey: string): string {
  return rawKey
    .trim()
    .toLowerCase()
    .replace(/[^a-z0-9]+/g, '_')
    .replace(/^_+|_+$/g, '');
}

function parseKeyValueStatsText(text: string): UnknownRecord {
  const lines = text.split(/\r?\n/);
  const extracted: UnknownRecord = {};
  let matchedLines = 0;

  for (const rawLine of lines) {
    const line = rawLine.trim();
    if (
      !line ||
      line.startsWith('#') ||
      line.startsWith('$') ||
      line.startsWith('//') ||
      line.startsWith('---') ||
      line.startsWith('===')
    ) {
      continue;
    }

    let match = line.match(/^([A-Za-z][A-Za-z0-9_ ./()-]{1,48}?)\s*[:=]\s*(.+)$/);
    if (!match) match = line.match(/^([a-z][a-z0-9_]{2,40})\s+([^\s].*)$/);
    if (!match) continue;

    const normKey = canonicalizeTextKey(match[1]);
    const rawVal = match[2].trim();
    if (!normKey || !rawVal) continue;

    extracted[normKey] = rawVal;
    matchedLines++;

    const ramSavedInline = rawVal.match(/RAM\s+saved:\s*([0-9]+(?:\.[0-9]+)?)%/i);
    if (ramSavedInline) extracted.ram_saved_pct = ramSavedInline[1];

    const usedTotalMatch = rawVal.match(/([0-9]+)\s+used\s*\/\s*([0-9]+)\s+total/i);
    if (usedTotalMatch) {
      extracted.pages_used = usedTotalMatch[1];
      extracted.pages_total = usedTotalMatch[2];
    }

    const peakBytesMatch = rawVal.match(/peak:[^(]*\(\s*([0-9]+)\s*(?:bytes?|B)\s*\)/i);
    if (peakBytesMatch) extracted.peak_mem_used = peakBytesMatch[1];

    const snapLatencyInline = rawVal.match(/\blatency=([0-9]+(?:\.[0-9]+)?)\s*(?:us|µs)?/i);
    if (snapLatencyInline) extracted.snapshot_latency_us = snapLatencyInline[1];
    if (normKey === 'cow_snapshot') {
      extracted.snapshot_active = rawVal.toLowerCase().startsWith('active');
    }

    const kvPairs = rawVal.matchAll(
      /\b(free|zero|lz4|compressed|zstd|raw|read|write|discard|failed_reads|failed_writes|bg_compactions|bg_zstd_compactions|rt_fastpath|std|cow_faults)=([0-9]+)\b/gi
    );
    for (const m of kvPairs) {
      const subKey = m[1].toLowerCase();
      const subVal = m[2];
      if (subKey === 'zero') extracted.pages_zero = subVal;
      else if (subKey === 'lz4' || subKey === 'compressed') extracted.pages_compressed = subVal;
      else if (subKey === 'zstd') extracted.pages_zstd = subVal;
      else if (subKey === 'raw') extracted.pages_raw = subVal;
      else if (subKey === 'read') extracted.read_ops = subVal;
      else if (subKey === 'write') extracted.write_ops = subVal;
      else if (subKey === 'discard') extracted.discard_ops = subVal;
      else if (subKey === 'failed_writes') extracted.failed_writes = subVal;
      else if (subKey === 'bg_compactions' || subKey === 'bg_zstd_compactions') extracted.bg_compactions = subVal;
      else if (subKey === 'rt_fastpath') extracted.rt_fastpath_writes = subVal;
      else if (subKey === 'std') extracted.std_writes = subVal;
      else if (subKey === 'cow_faults') extracted.snapshot_cow_faults = subVal;
    }
  }

  if (matchedLines === 0) {
    throw new ZramParseError(
      'Unrecognized input format: expected zram_bench_report.json, physical_ai_episode_report.json, or /dev/zram0.stats output.'
    );
  }

  return extracted;
}

export function isPhysicalAiReportJson(rawContent: string): boolean {
  const trimmed = rawContent.trim();
  if (!trimmed.startsWith('{')) return false;
  try {
    const obj: unknown = JSON.parse(trimmed);
    if (!isRecord(obj)) return false;
    return Array.isArray(obj.trajectory_sample) && Array.isArray(obj.replay_sample);
  } catch {
    return false;
  }
}

export function parsePhysicalAiReport(
  rawContent: string,
  sourceName = 'physical_ai_episode_report.json'
): ParsedPhysicalAiDataset {
  const trimmed = rawContent.trim();
  if (!trimmed) throw new ZramParseError('Physical AI report input is empty.');

  let parsedJson: unknown;
  try {
    parsedJson = JSON.parse(trimmed);
  } catch (err) {
    const detail = err instanceof Error ? err.message : String(err);
    throw new ZramParseError(`Malformed Physical AI JSON: ${detail}`);
  }

  if (!isRecord(parsedJson) || !isRecord(parsedJson.summary)) {
    throw new ZramParseError('Physical AI report must contain a "summary" object.');
  }

  const targetRec = isRecord(parsedJson.target) ? parsedJson.target : {};
  const sumRec = parsedJson.summary;

  const target = {
    sysname: pickString(targetRec, ['sysname'], 'QNX'),
    release: pickString(targetRec, ['release'], '8.0.0'),
    controller: pickString(targetRec, ['controller'], 'qnx-arm-rt-ctrl'),
    device: pickString(targetRec, ['device'], '/dev/zram0'),
    snapshot_device: pickString(targetRec, ['snapshot_device', 'snap_device'], '/dev/zram0.snap'),
    control_hz: pickNumber(targetRec, ['control_hz', 'qnx_rt_control_hz', 'rate_hz']) ?? 500,
    ...(pickNumber(targetRec, ['qnx_rt_control_hz']) !== undefined
      ? { qnx_rt_control_hz: Math.round(pickNumber(targetRec, ['qnx_rt_control_hz'])!) }
      : {}),
    ...(pickNumber(targetRec, ['plant_exchange_hz']) !== undefined
      ? { plant_exchange_hz: Math.round(pickNumber(targetRec, ['plant_exchange_hz'])!) }
      : {}),
    ...(targetRec.data_source ? { data_source: String(targetRec.data_source) } : {}),
    ...(targetRec.environment_label ? { environment_label: String(targetRec.environment_label) } : {}),
    ...(targetRec.collision_halt_scope
      ? { collision_halt_scope: String(targetRec.collision_halt_scope) }
      : {}),
  };

  const summary = {
    duration_s: pickNumber(sumRec, ['duration_s']) ?? 6.0,
    total_frames: Math.round(pickNumber(sumRec, ['total_frames', 'frames']) ?? 0),
    p50_jitter_us: pickNumber(sumRec, ['p50_jitter_us']) ?? 0,
    p99_jitter_us: pickNumber(sumRec, ['p99_jitter_us']) ?? 0,
    max_jitter_us: pickNumber(sumRec, ['max_jitter_us']) ?? 0,
    deadline_misses: Math.round(pickNumber(sumRec, ['deadline_misses']) ?? 0),
    collision_detected: pickBoolean(sumRec, ['collision_detected'], true),
    collision_time_s: pickNumber(sumRec, ['collision_time_s']) ?? 4.0,
    collision_halt_latency_us: pickNumber(sumRec, ['collision_halt_latency_us']) ?? 0,
    snapshot_latency_us: pickNumber(sumRec, ['snapshot_latency_us']) ?? 0,
    orig_episode_bytes: Math.round(pickNumber(sumRec, ['orig_episode_bytes', 'orig_bytes']) ?? 0),
    compr_episode_bytes: Math.round(
      pickNumber(sumRec, ['compr_episode_bytes', 'compr_bytes']) ?? 0
    ),
    compression_ratio: pickNumber(sumRec, ['compression_ratio', 'ratio']) ?? 1.0,
    flash_writes_bytes: Math.round(pickNumber(sumRec, ['flash_writes_bytes']) ?? 0),
    replay_frames_verified: Math.round(pickNumber(sumRec, ['replay_frames_verified']) ?? 0),
    replay_crc32_match: pickBoolean(sumRec, ['replay_crc32_match'], true),
    ...(pickNumber(sumRec, ['snapshot_cow_faults']) !== undefined
      ? { snapshot_cow_faults: Math.round(pickNumber(sumRec, ['snapshot_cow_faults'])!) }
      : {}),
    ...(pickNumber(sumRec, ['rt_fastpath_writes']) !== undefined
      ? { rt_fastpath_writes: Math.round(pickNumber(sumRec, ['rt_fastpath_writes'])!) }
      : {}),
    ...(pickNumber(sumRec, ['pages_zstd']) !== undefined
      ? { pages_zstd: Math.round(pickNumber(sumRec, ['pages_zstd'])!) }
      : {}),
    ...(pickNumber(sumRec, ['bg_compactions']) !== undefined
      ? { bg_compactions: Math.round(pickNumber(sumRec, ['bg_compactions'])!) }
      : {}),
    ...(pickNumber(sumRec, ['spsc_ring_drops']) !== undefined
      ? { spsc_ring_drops: Math.round(pickNumber(sumRec, ['spsc_ring_drops'])!) }
      : {}),
    ...(pickOptionalBoolean(sumRec, ['sensor_noise_enabled']) !== undefined
      ? { sensor_noise_enabled: pickOptionalBoolean(sumRec, ['sensor_noise_enabled']) }
      : {}),
  };

  if (!Array.isArray(parsedJson.trajectory_sample) || !Array.isArray(parsedJson.replay_sample)) {
    throw new ZramParseError(
      'Physical AI report requires "trajectory_sample" and "replay_sample" arrays.'
    );
  }

  const parseAngleArray = (rawArr: unknown, fallbackLen = 6): number[] => {
    if (!Array.isArray(rawArr)) return new Array<number>(fallbackLen).fill(0);
    return rawArr
      .slice(0, fallbackLen)
      .map((v) => (typeof v === 'number' && Number.isFinite(v) ? v : 0));
  };

  const trajectory_sample: PhysicalAiTrajectoryPoint[] = parsedJson.trajectory_sample.map(
    (pt, idx) => {
      if (!isRecord(pt)) throw new ZramParseError(`trajectory_sample[${idx}] must be an object.`);
      return {
        t_s: pickNumber(pt, ['t_s', 'time_s', 't']) ?? idx * 0.04,
        q: parseAngleArray(pt.q, 6),
        ...(Array.isArray(pt.tau) ? { tau: parseAngleArray(pt.tau, 6) } : {}),
        ext_torque_norm: pickNumber(pt, ['ext_torque_norm', 'torque_norm']) ?? 0,
        ...(pt.jitter_us !== undefined ? { jitter_us: pickNumber(pt, ['jitter_us']) ?? 0 } : {}),
        halted: pickBoolean(pt, ['halted'], false),
        ...(pt.snapshot_triggered !== undefined
          ? { snapshot_triggered: pickBoolean(pt, ['snapshot_triggered'], false) }
          : {}),
      };
    }
  );

  const replay_sample: PhysicalAiReplayPoint[] = parsedJson.replay_sample.map((pt, idx) => {
    if (!isRecord(pt)) throw new ZramParseError(`replay_sample[${idx}] must be an object.`);
    return {
      t_s: pickNumber(pt, ['t_s', 'time_s', 't']) ?? idx * 0.03,
      q: parseAngleArray(pt.q, 6),
      ext_torque_norm: pickNumber(pt, ['ext_torque_norm', 'torque_norm']) ?? 0,
      halted: pickBoolean(pt, ['halted'], false),
    };
  });

  const report: PhysicalAiEpisodeReport = {
    schema_version: pickString(parsedJson, ['schema_version'], '1.0.0'),
    ...(parsedJson.environment_label
      ? { environment_label: String(parsedJson.environment_label) }
      : {}),
    ...(parsedJson.data_source ? { data_source: String(parsedJson.data_source) } : {}),
    ...(pickNumber(parsedJson, ['qnx_rt_control_hz']) !== undefined
      ? { qnx_rt_control_hz: Math.round(pickNumber(parsedJson, ['qnx_rt_control_hz'])!) }
      : {}),
    ...(pickNumber(parsedJson, ['plant_exchange_hz']) !== undefined
      ? { plant_exchange_hz: Math.round(pickNumber(parsedJson, ['plant_exchange_hz'])!) }
      : {}),
    ...(parsedJson.collision_halt_scope
      ? { collision_halt_scope: String(parsedJson.collision_halt_scope) }
      : {}),
    target,
    summary,
    trajectory_sample,
    replay_sample,
  };

  return {
    report,
    sourceName,
    isPlaceholder: detectPlaceholder(target, parsedJson),
  };
}

export function parseZramInput(
  rawContent: string,
  sourceName = 'zram_bench_report.json'
): ParsedZramDataset {
  const trimmed = rawContent.trim();
  if (!trimmed) throw new ZramParseError('Uploaded file or input buffer is empty.');

  const warnings: string[] = [];

  if (trimmed.startsWith('{')) {
    let parsedJson: unknown;
    try {
      parsedJson = JSON.parse(trimmed);
    } catch (err) {
      const detail = err instanceof Error ? err.message : String(err);
      throw new ZramParseError(`Malformed JSON syntax: ${detail}`);
    }

    if (!isRecord(parsedJson)) throw new ZramParseError('Top-level JSON value must be an object.');

    if (isRecord(parsedJson.summary)) {
      const targetRec = isRecord(parsedJson.target) ? parsedJson.target : {};
      const target: ZramTargetInfo = {
        sysname: pickString(targetRec, ['sysname', 'os'], 'QNX'),
        release: pickString(targetRec, ['release'], '8.0.0'),
        version: pickString(targetRec, ['version'], 'QNX SDP 8.0'),
        machine: pickString(targetRec, ['machine', 'arch'], 'x86_64'),
        device: pickString(targetRec, ['device', 'path'], '/dev/zram0'),
      };

      const summary = buildSummaryFromRecord(parsedJson.summary, parsedJson);
      const profiles = parseProfiles(parsedJson.profiles);
      const explicitPageMap = parsePageMapSample(parsedJson.page_map_sample);
      const hasExactPageMap = explicitPageMap.length > 0;
      const page_map_sample = hasExactPageMap
        ? explicitPageMap
        : synthesizePageMapFromSummary(summary, 256);

      if (!hasExactPageMap) {
        warnings.push(
          'No page_map_sample array found; displaying proportional 256-page projection from summary counters.'
        );
      }

      const report: ZramBenchReport = {
        schema_version: pickString(parsedJson, ['schema_version'], '1.0.0'),
        target,
        summary,
        profiles,
        page_map_sample,
      };

      return {
        report,
        sourceKind: 'bench-report-json',
        sourceName,
        hasExactPageMap,
        isPlaceholder: detectPlaceholder(target, parsedJson),
        warnings,
      };
    }

    const statsRecord = isRecord(parsedJson.stats) ? parsedJson.stats : parsedJson;
    const summary = buildSummaryFromRecord(statsRecord, parsedJson);
    const targetRec = isRecord(parsedJson.target) ? parsedJson.target : statsRecord;
    const target: ZramTargetInfo = {
      sysname: pickString(targetRec, ['sysname', 'os'], 'QNX'),
      release: pickString(targetRec, ['release'], '8.0.0'),
      version: pickString(targetRec, ['version'], 'Live /dev/zram0.stats snapshot'),
      machine: pickString(targetRec, ['machine', 'arch'], 'x86pc'),
      device: pickString(targetRec, ['device', 'path'], '/dev/zram0'),
    };
    const explicitPageMap = parsePageMapSample(parsedJson.page_map_sample);
    const hasExactPageMap = explicitPageMap.length > 0;
    const page_map_sample = hasExactPageMap
      ? explicitPageMap
      : synthesizePageMapFromSummary(summary, 256);

    warnings.push(
      'Loaded snapshot from /dev/zram0.stats JSON: per-profile zram-bench latency curves are omitted in device stats snapshots.'
    );

    return {
      report: {
        schema_version: pickString(parsedJson, ['schema_version'], '1.0.0'),
        target,
        summary,
        profiles: parseProfiles(parsedJson.profiles),
        page_map_sample,
      },
      sourceKind: 'stats-json',
      sourceName,
      hasExactPageMap,
      isPlaceholder: detectPlaceholder(target, parsedJson),
      warnings,
    };
  }

  if (trimmed.startsWith('[')) {
    throw new ZramParseError('Expected a JSON object or /dev/zram0.stats text, not a JSON array.');
  }

  const kvRecord = parseKeyValueStatsText(trimmed);
  const summary = buildSummaryFromRecord(kvRecord);
  const target: ZramTargetInfo = {
    sysname: pickString(kvRecord, ['sysname', 'os'], 'QNX'),
    release: pickString(kvRecord, ['release'], '8.0.0'),
    version: pickString(kvRecord, ['version'], 'Parsed zramctl / .stats snapshot'),
    machine: pickString(kvRecord, ['machine', 'arch'], 'x86pc'),
    device: pickString(kvRecord, ['device', 'device_path', 'path'], '/dev/zram0'),
  };

  warnings.push(
    'Parsed text stats counters; 256-page heatmap displays proportional state distribution.'
  );

  return {
    report: {
      schema_version: '1.0.0',
      target,
      summary,
      profiles: [],
      page_map_sample: synthesizePageMapFromSummary(summary, 256),
    },
    sourceKind: 'stats-text',
    sourceName,
    hasExactPageMap: false,
    isPlaceholder: false,
    warnings,
  };
}
