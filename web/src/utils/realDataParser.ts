import type {
  ParsedRealDataDataset,
  RealDataBenchReport,
  RealDataCategoryEntry,
  RealDataFileEntry,
  RealDataOverall,
  BaselineVsDevbRamReport,
  CrashIsolationReport,
  ParsedBaselineDataset,
  ParsedCrashIsolationDataset,
  ParsedRtIsolationDataset,
  RtIsolationAbReport,
  RtIsolationCondition,
  ZramTargetInfo,
} from '../types/zram.ts';

type UnknownRecord = Record<string, unknown>;

function isRecord(val: unknown): val is UnknownRecord {
  return typeof val === 'object' && val !== null && !Array.isArray(val);
}

function num(obj: UnknownRecord, keys: string[], fallback = 0): number {
  for (const k of keys) {
    const v = obj[k];
    if (typeof v === 'number' && Number.isFinite(v)) return v;
    if (typeof v === 'string' && v.trim() !== '') {
      const parsed = Number(v);
      if (Number.isFinite(parsed)) return parsed;
    }
  }
  return fallback;
}

function nullableNum(obj: UnknownRecord, keys: string[]): number | null {
  for (const k of keys) {
    if (!(k in obj)) continue;
    const v = obj[k];
    if (v === null || v === undefined) return null;
    if (typeof v === 'number' && Number.isFinite(v)) return v;
    if (typeof v === 'string' && v.trim() !== '') {
      const parsed = Number(v);
      if (Number.isFinite(parsed)) return parsed;
    }
  }
  return null;
}

function str(obj: UnknownRecord, keys: string[], fallback = ''): string {
  for (const k of keys) {
    const v = obj[k];
    if (typeof v === 'string' && v.trim().length > 0) return v.trim();
  }
  return fallback;
}

function bool(obj: UnknownRecord, keys: string[], fallback = true): boolean {
  for (const k of keys) {
    const v = obj[k];
    if (typeof v === 'boolean') return v;
    if (typeof v === 'number') return v > 0;
  }
  return fallback;
}

function safeRatio(origBytes: number, storedBytes: number): number {
  if (origBytes <= 0) return 1.0;
  if (storedBytes <= 0) return Number(origBytes.toFixed(2));
  return Number((origBytes / storedBytes).toFixed(2));
}

export function isRealDataReportJson(rawContent: string): boolean {
  const trimmed = rawContent.trim();
  if (!trimmed.startsWith('{')) return false;
  try {
    const obj: unknown = JSON.parse(trimmed);
    if (!isRecord(obj)) return false;
    return isRecord(obj.overall) && Array.isArray(obj.files);
  } catch {
    return false;
  }
}

export function parseRealDataReport(
  rawContent: string,
  sourceName = 'real_qnx8_real_data_report.json'
): ParsedRealDataDataset {
  const trimmed = rawContent.trim();
  if (!trimmed) {
    throw new Error('Real-data benchmark report input is empty.');
  }

  const parsedJson: unknown = JSON.parse(trimmed);
  if (!isRecord(parsedJson) || !isRecord(parsedJson.overall) || !Array.isArray(parsedJson.files)) {
    throw new Error(
      'Invalid real_data_report.json: expected "overall" object and "files" array.'
    );
  }

  const targetRec = isRecord(parsedJson.target) ? parsedJson.target : {};
  const target: ZramTargetInfo = {
    sysname: str(targetRec, ['sysname'], 'QNX'),
    release: str(targetRec, ['release'], '8.0.0'),
    version: str(targetRec, ['version'], 'QNX SDP 8.0'),
    machine: str(targetRec, ['machine'], 'x86pc'),
    device: str(targetRec, ['device'], '/dev/zram0'),
    ...(targetRec.snapshot_device ? { snapshot_device: String(targetRec.snapshot_device) } : {}),
  };

  const files: RealDataFileEntry[] = parsedJson.files.map((item, idx) => {
    if (!isRecord(item)) {
      throw new Error(`real_data_report.files[${idx}] must be an object.`);
    }
    const orig_bytes = Math.round(num(item, ['orig_bytes', 'input_bytes', 'size_bytes'], 0));
    const zero_pages = Math.round(num(item, ['zero_pages', 'pages_zero'], 0));
    const non_zero_pages = Math.round(
      num(item, ['non_zero_pages', 'pages_non_zero'], Math.max(0, Math.ceil(orig_bytes / 4096) - zero_pages))
    );
    const non_zero_bytes = Math.round(
      num(item, ['non_zero_bytes'], Math.max(0, orig_bytes - zero_pages * 4096))
    );
    const lz4_stored_bytes = Math.round(
      num(item, ['lz4_stored_bytes', 'lz4_bytes', 'stored_bytes'], orig_bytes)
    );
    const zstd_stored_bytes = Math.round(
      num(item, ['zstd_stored_bytes', 'zstd_bytes'], lz4_stored_bytes)
    );

    const ratio_with_zeros = num(
      item,
      ['ratio_with_zeros', 'lz4_ratio_with_zeros'],
      safeRatio(orig_bytes, lz4_stored_bytes)
    );
    const ratio_without_zeros = num(
      item,
      ['ratio_without_zeros', 'lz4_ratio_without_zeros'],
      safeRatio(non_zero_bytes, lz4_stored_bytes)
    );
    const zstd_ratio_with_zeros = num(
      item,
      ['zstd_ratio_with_zeros'],
      safeRatio(orig_bytes, zstd_stored_bytes)
    );
    const zstd_ratio_without_zeros = num(
      item,
      ['zstd_ratio_without_zeros'],
      safeRatio(non_zero_bytes, zstd_stored_bytes)
    );

    return {
      relpath: str(item, ['relpath', 'path', 'file', 'name'], `file_${idx}`),
      category: str(item, ['category'], 'uncategorized'),
      data_source: str(item, ['data_source', 'source'], 'Real QNX 8.0 VM'),
      license: str(item, ['license'], 'Captured on QNX 8.0 QEMU'),
      description: str(item, ['description', 'label'], ''),
      orig_bytes,
      non_zero_bytes,
      zero_pages,
      non_zero_pages,
      lz4_stored_bytes,
      zstd_stored_bytes,
      pages_zstd: Math.round(num(item, ['pages_zstd'], 0)),
      ratio_with_zeros,
      ratio_without_zeros,
      zstd_ratio_with_zeros,
      zstd_ratio_without_zeros,
      lz4_cli_4k_ratio: nullableNum(item, ['lz4_cli_4k_ratio', 'lz4_cli_ratio']),
      write_mbps: num(item, ['write_mbps'], 0),
      read_mbps: num(item, ['read_mbps'], 0),
      p50_write_us: num(item, ['p50_write_us'], 0),
      p99_write_us: num(item, ['p99_write_us'], 0),
      p50_read_us: num(item, ['p50_read_us'], 0),
      p99_read_us: num(item, ['p99_read_us'], 0),
      verified: bool(item, ['verified', 'crc32_verified'], true),
    };
  });

  const rawCategories = Array.isArray(parsedJson.categories) ? parsedJson.categories : [];
  const categories: RealDataCategoryEntry[] = rawCategories.map((item, idx) => {
    if (!isRecord(item)) {
      throw new Error(`real_data_report.categories[${idx}] must be an object.`);
    }
    const category = str(item, ['category', 'name'], `cat_${idx}`);
    const matchingFiles = files.filter((f) => f.category === category);
    const orig_bytes = Math.round(num(item, ['orig_bytes', 'total_orig_bytes'], 0));
    const zero_pages = Math.round(num(item, ['zero_pages', 'total_zero_pages'], 0));
    const non_zero_pages = Math.round(num(item, ['non_zero_pages', 'total_non_zero_pages'], 0));
    const non_zero_bytes = Math.round(
      num(item, ['non_zero_bytes', 'total_non_zero_bytes'], Math.max(0, orig_bytes - zero_pages * 4096))
    );
    const lz4_bytes = Math.round(
      num(item, ['lz4_bytes', 'total_lz4_bytes', 'lz4_stored_bytes'], orig_bytes)
    );
    const zstd_bytes = Math.round(
      num(item, ['zstd_bytes', 'total_zstd_bytes', 'zstd_stored_bytes'], lz4_bytes)
    );

    const cliRatios = matchingFiles
      .map((f) => f.lz4_cli_4k_ratio)
      .filter((v): v is number => v !== null && v > 0);
    const avgCli =
      cliRatios.length > 0
        ? Number((cliRatios.reduce((a, b) => a + b, 0) / cliRatios.length).toFixed(2))
        : null;

    return {
      category,
      data_source: str(
        item,
        ['data_source', 'source'],
        matchingFiles[0]?.data_source ?? 'Real QNX 8.0 VM'
      ),
      license: str(item, ['license'], matchingFiles[0]?.license ?? 'Verified'),
      files_count: Math.round(num(item, ['files_count', 'count'], matchingFiles.length)),
      orig_bytes,
      non_zero_bytes,
      zero_pages,
      non_zero_pages,
      lz4_bytes,
      zstd_bytes,
      lz4_ratio_with_zeros: num(
        item,
        ['lz4_ratio_with_zeros', 'ratio_with_zeros'],
        safeRatio(orig_bytes, lz4_bytes)
      ),
      lz4_ratio_without_zeros: num(
        item,
        ['lz4_ratio_without_zeros', 'ratio_without_zeros'],
        safeRatio(non_zero_bytes, lz4_bytes)
      ),
      zstd_ratio_with_zeros: num(item, ['zstd_ratio_with_zeros'], safeRatio(orig_bytes, zstd_bytes)),
      zstd_ratio_without_zeros: num(
        item,
        ['zstd_ratio_without_zeros'],
        safeRatio(non_zero_bytes, zstd_bytes)
      ),
      lz4_cli_4k_ratio: nullableNum(item, ['lz4_cli_4k_ratio']) ?? avgCli,
    };
  });

  const ov = parsedJson.overall;
  const total_orig_bytes = Math.round(num(ov, ['total_orig_bytes', 'orig_bytes'], 0));
  const total_zero_pages = Math.round(num(ov, ['total_zero_pages', 'zero_pages'], 0));
  const total_non_zero_pages = Math.round(num(ov, ['total_non_zero_pages', 'non_zero_pages'], 0));
  const total_non_zero_bytes = Math.round(
    num(ov, ['total_non_zero_bytes', 'non_zero_bytes'], Math.max(0, total_orig_bytes - total_zero_pages * 4096))
  );
  const total_lz4_bytes = Math.round(num(ov, ['total_lz4_bytes', 'lz4_bytes'], total_orig_bytes));
  const total_zstd_bytes = Math.round(num(ov, ['total_zstd_bytes', 'zstd_bytes'], total_lz4_bytes));

  const overall: RealDataOverall = {
    files_count: Math.round(num(ov, ['files_count'], files.length)),
    total_orig_bytes,
    total_non_zero_bytes,
    total_zero_pages,
    total_non_zero_pages,
    total_lz4_bytes,
    total_zstd_bytes,
    lz4_ratio_with_zeros: num(
      ov,
      ['lz4_ratio_with_zeros'],
      safeRatio(total_orig_bytes, total_lz4_bytes)
    ),
    lz4_ratio_without_zeros: num(
      ov,
      ['lz4_ratio_without_zeros'],
      safeRatio(total_non_zero_bytes, total_lz4_bytes)
    ),
    zstd_ratio_with_zeros: num(
      ov,
      ['zstd_ratio_with_zeros'],
      safeRatio(total_orig_bytes, total_zstd_bytes)
    ),
    zstd_ratio_without_zeros: num(
      ov,
      ['zstd_ratio_without_zeros'],
      safeRatio(total_non_zero_bytes, total_zstd_bytes)
    ),
    all_crc32_verified: bool(ov, ['all_crc32_verified', 'all_verified'], true),
    lz4_cli_4k_ratio: nullableNum(ov, ['lz4_cli_4k_ratio']),
    ...(ov.slab_arena_bytes !== undefined ? { slab_arena_bytes: Math.round(num(ov, ['slab_arena_bytes'])) } : {}),
    ...(ov.slab_used_bytes !== undefined ? { slab_used_bytes: Math.round(num(ov, ['slab_used_bytes'])) } : {}),
    ...(ov.runtime_malloc_calls !== undefined ? { runtime_malloc_calls: Math.round(num(ov, ['runtime_malloc_calls'])) } : {}),
  };

  const environment_label = str(
    parsedJson,
    ['environment_label'],
    'Measured on QNX 8.0 QEMU + KVM'
  );

  const combinedMeta = `${target.sysname} ${target.version} ${environment_label}`.toUpperCase();
  const isPlaceholder =
    parsedJson.is_placeholder === true ||
    combinedMeta.includes('PLACEHOLDER') ||
    combinedMeta.includes('SYNTHETIC_PREVIEW');

  const report: RealDataBenchReport = {
    schema_version: str(parsedJson, ['schema_version'], '1.0.0'),
    environment_label,
    target,
    overall,
    categories,
    files,
  };

  return {
    report,
    sourceName,
    isPlaceholder,
  };
}

export function isRtIsolationReportJson(rawContent: string): boolean {
  const trimmed = rawContent.trim();
  if (!trimmed.startsWith('{')) return false;
  try {
    const obj: unknown = JSON.parse(trimmed);
    if (!isRecord(obj)) return false;
    return isRecord(obj.condition_a) && isRecord(obj.condition_b) && isRecord(obj.delta);
  } catch {
    return false;
  }
}

export function parseRtIsolationReport(
  rawContent: string,
  sourceName = 'real_qnx8_rt_isolation_ab_report.json'
): ParsedRtIsolationDataset {
  const parsed: unknown = JSON.parse(rawContent.trim());
  if (
    !isRecord(parsed) ||
    !isRecord(parsed.host_target_topology) ||
    !isRecord(parsed.condition_a) ||
    !isRecord(parsed.condition_b) ||
    !isRecord(parsed.delta)
  ) {
    throw new Error('Invalid rt_isolation_ab_report.json structure.');
  }

  const parseCond = (c: UnknownRecord): RtIsolationCondition => {
    const cs = isRecord(c.contention_stats) ? c.contention_stats : undefined;
    return {
      label: str(c, ['label'], 'condition'),
      p50_jitter_us: num(c, ['p50_jitter_us']),
      p99_jitter_us: num(c, ['p99_jitter_us']),
      max_jitter_us: num(c, ['max_jitter_us']),
      mean_jitter_us: num(c, ['mean_jitter_us']),
      deadline_misses: Math.round(num(c, ['deadline_misses'])),
      cycles: Math.round(num(c, ['cycles'], 2000)),
      rt_core: Math.round(num(c, ['rt_core'], 1)),
      mlockall_active: bool(c, ['mlockall_active'], true),
      ...(cs
        ? {
            contention_stats: {
              write_ops: Math.round(num(cs, ['write_ops'])),
              read_ops: Math.round(num(cs, ['read_ops'])),
              bg_compactions: Math.round(num(cs, ['bg_compactions'])),
              snapshots_triggered: Math.round(num(cs, ['snapshots_triggered'])),
              snapshot_latency_us: num(cs, ['snapshot_latency_us']),
              snapshot_cow_faults: Math.round(num(cs, ['snapshot_cow_faults'])),
              slab_arena_bytes: Math.round(num(cs, ['slab_arena_bytes'])),
              slab_used_bytes: Math.round(num(cs, ['slab_used_bytes'])),
              runtime_malloc_calls: Math.round(num(cs, ['runtime_malloc_calls'])),
            },
          }
        : {}),
    };
  };

  const topo = parsed.host_target_topology;
  const d = parsed.delta;

  const report: RtIsolationAbReport = {
    measured_on: str(parsed, ['measured_on'], 'QNX 8.0 QEMU + KVM'),
    host_target_topology: {
      num_cpu: Math.round(num(topo, ['num_cpu'], 2)),
      rt_core: Math.round(num(topo, ['rt_core'], 1)),
      zram_runmask: str(topo, ['zram_runmask'], '0x1'),
      mlockall_active: bool(topo, ['mlockall_active'], true),
      period_us: Math.round(num(topo, ['period_us'], 2000)),
      cycles: Math.round(num(topo, ['cycles'], 2000)),
      rt_prio: Math.round(num(topo, ['rt_prio'], 25)),
    },
    condition_a: parseCond(parsed.condition_a),
    condition_b: parseCond(parsed.condition_b),
    delta: {
      p50_delta_us: num(d, ['p50_delta_us']),
      p99_delta_us: num(d, ['p99_delta_us']),
      max_delta_us: num(d, ['max_delta_us']),
      mean_delta_us: num(d, ['mean_delta_us']),
      zero_deadline_misses_both: bool(d, ['zero_deadline_misses_both'], true),
    },
  };

  return { report, sourceName };
}

export function isBaselineVsDevbRamReportJson(rawContent: string): boolean {
  const trimmed = rawContent.trim();
  if (!trimmed.startsWith('{')) return false;
  try {
    const obj: unknown = JSON.parse(trimmed);
    if (!isRecord(obj)) return false;
    return isRecord(obj.workloads) && isRecord(obj.drivers);
  } catch {
    return false;
  }
}

export function parseBaselineVsDevbRamReport(
  rawContent: string,
  sourceName = 'real_qnx8_baseline_vs_devbram_report.json'
): ParsedBaselineDataset {
  const parsed: unknown = JSON.parse(rawContent.trim());
  if (!isRecord(parsed) || !isRecord(parsed.workloads) || !isRecord(parsed.drivers)) {
    throw new Error('Invalid baseline_vs_devbram_report.json structure.');
  }
  return {
    report: parsed as unknown as BaselineVsDevbRamReport,
    sourceName,
  };
}

export function isCrashIsolationReportJson(rawContent: string): boolean {
  const trimmed = rawContent.trim();
  if (!trimmed.startsWith('{')) return false;
  try {
    const obj: unknown = JSON.parse(trimmed);
    if (!isRecord(obj)) return false;
    return isRecord(obj.fault_injection) && isRecord(obj.rt_control_loop_impact);
  } catch {
    return false;
  }
}

export function parseCrashIsolationReport(
  rawContent: string,
  sourceName = 'real_qnx8_crash_isolation_report.json'
): ParsedCrashIsolationDataset {
  const parsed: unknown = JSON.parse(rawContent.trim());
  if (!isRecord(parsed) || !isRecord(parsed.fault_injection) || !isRecord(parsed.rt_control_loop_impact)) {
    throw new Error('Invalid crash_isolation_report.json structure.');
  }
  return {
    report: parsed as unknown as CrashIsolationReport,
    sourceName,
  };
}
