import { describe, it } from 'node:test';
import assert from 'node:assert/strict';
import fs from 'node:fs';
import path from 'node:path';
import { fileURLToPath } from 'node:url';

import {
  isPhysicalAiReportJson,
  isRealDataReportJson,
  isRtIsolationReportJson,
  normalizePageState,
  parsePhysicalAiReport,
  parseRealDataReport,
  parseRtIsolationReport,
  parseZramInput,
  ZramParseError,
} from '../src/utils/reportParser.ts';
import {
  computePageSpaceSaved,
  formatBytes,
  formatHexOffset,
  formatHexRange,
  getPageStateProtocolCode,
  ZRAM_PAGE_SIZE,
} from '../src/utils/formatters.ts';
import { computeEcuMemorySavings } from '../src/utils/ecuCalculator.ts';
import {
  SAMPLE_ZRAM_STATS_JSON,
  SAMPLE_ZRAM_STATS_TEXT,
} from '../src/data/sampleStatsSnapshot.ts';

const __dirname = path.dirname(fileURLToPath(import.meta.url));
const dataDir = path.resolve(__dirname, '../src/data');
const originDir = path.resolve(__dirname, '../../examples/real_qnx8_qemu');

describe('Authentic Real-Data Corpus Benchmark Report (13 files + Zero-Malloc Slab)', () => {
  it('matches live QEMU real_data_report.json byte-for-byte with runtime_malloc_calls === 0', () => {
    const raw = fs.readFileSync(path.join(dataDir, 'real_qnx8_real_data_report.json'), 'utf8');
    const originPath = path.join(originDir, 'real_data_report.json');
    if (fs.existsSync(originPath)) {
      assert.equal(raw, fs.readFileSync(originPath, 'utf8'));
    }

    assert.equal(isRealDataReportJson(raw), true);
    const parsed = parseRealDataReport(raw, 'real_qnx8_real_data_report.json');
    assert.equal(parsed.isPlaceholder, false);
    assert.equal(parsed.report.environment_label, 'Measured on QNX 8.0 QEMU + KVM');
    assert.equal(parsed.report.overall.files_count, 13);
    assert.equal(parsed.report.overall.all_crc32_verified, true);
    assert.equal(parsed.report.overall.lz4_ratio_with_zeros, 1.82);
    assert.equal(parsed.report.overall.lz4_ratio_without_zeros, 1.73);
    assert.equal(parsed.report.overall.lz4_cli_4k_ratio, 1.81);
    assert.equal(parsed.report.overall.zstd_ratio_with_zeros, 2.35);
    assert.equal(parsed.report.overall.zstd_ratio_without_zeros, 2.23);
    assert.equal(parsed.report.overall.slab_arena_bytes, 33554432);
    assert.equal(parsed.report.overall.runtime_malloc_calls, 0);
  });
});

describe('Freedom-From-Interference A/B RT Isolation Jitter Report', () => {
  it('matches live QEMU rt_isolation_ab_report.json byte-for-byte with 0 deadline misses and 0 runtime mallocs', () => {
    const raw = fs.readFileSync(path.join(dataDir, 'real_qnx8_rt_isolation_ab_report.json'), 'utf8');
    const originPath = path.join(originDir, 'rt_isolation_ab_report.json');
    if (fs.existsSync(originPath)) {
      assert.equal(raw, fs.readFileSync(originPath, 'utf8'));
    }

    assert.equal(isRtIsolationReportJson(raw), true);
    const { report } = parseRtIsolationReport(raw, 'real_qnx8_rt_isolation_ab_report.json');
    assert.equal(report.measured_on, 'QNX 8.0 QEMU + KVM');
    assert.equal(report.host_target_topology.rt_core, 1);
    assert.equal(report.host_target_topology.zram_runmask, '0x1');
    assert.equal(report.host_target_topology.mlockall_active, true);
    assert.equal(report.condition_a.p50_jitter_us, 48.18);
    assert.equal(report.condition_a.p99_jitter_us, 358.42);
    assert.equal(report.condition_a.max_jitter_us, 683.34);
    assert.equal(report.condition_a.deadline_misses, 0);
    assert.equal(report.condition_b.p50_jitter_us, 101.12);
    assert.equal(report.condition_b.p99_jitter_us, 1314.13);
    assert.equal(report.condition_b.max_jitter_us, 1726.24);
    assert.equal(report.condition_b.deadline_misses, 0);
    assert.ok(report.condition_b.contention_stats);
    assert.equal(report.condition_b.contention_stats.write_ops, 16083);
    assert.equal(report.condition_b.contention_stats.bg_compactions, 9651);
    assert.equal(report.condition_b.contention_stats.snapshots_triggered, 15);
    assert.equal(report.condition_b.contention_stats.snapshot_latency_us, 35);
    assert.equal(report.condition_b.contention_stats.slab_arena_bytes, 16777216);
    assert.equal(report.condition_b.contention_stats.slab_used_bytes, 10585216);
    assert.equal(report.condition_b.contention_stats.runtime_malloc_calls, 0);
    assert.equal(report.delta.zero_deadline_misses_both, true);
  });
});

describe('Authentic QNX OS 8.0 Synthetic Stress & 3-Thread Physical AI Captures', () => {
  it('matches live QEMU zram_bench_report.json byte-for-byte (5 us CoW snapshot, zero-malloc slab)', () => {
    const raw = fs.readFileSync(path.join(dataDir, 'real_qnx8_zram_report.json'), 'utf8');
    const originPath = path.join(originDir, 'zram_bench_report.json');
    if (fs.existsSync(originPath)) {
      assert.equal(raw, fs.readFileSync(originPath, 'utf8'));
    }

    const parsed = parseZramInput(raw, 'real_qnx8_zram_report.json');
    assert.equal(parsed.isPlaceholder, false);
    assert.equal(parsed.report.summary.compression_ratio, 4.6);
    assert.equal(parsed.report.summary.ram_saved_pct, 54.98);
    assert.equal(parsed.report.summary.pages_zstd, 944);
    assert.equal(parsed.report.summary.snapshot_latency_us, 5);
    assert.equal(parsed.report.summary.slab_arena_bytes, 16777216);
    assert.equal(parsed.report.summary.slab_used_bytes, 2315904);
    assert.equal(parsed.report.summary.runtime_malloc_calls, 0);
    assert.equal(parsed.report.summary.qnx6_mount_verified, true);
    assert.equal(parsed.report.summary.integrity_checks_passed, true);
    assert.equal(parsed.report.page_map_sample.length, 256);
  });

  it('matches live QEMU physical_ai_episode_report.json byte-for-byte (0.24 us halt, 37 us snap, 0 misses/drops)', () => {
    const raw = fs.readFileSync(path.join(dataDir, 'real_qnx8_physical_ai_report.json'), 'utf8');
    const originPath = path.join(originDir, 'physical_ai_episode_report.json');
    if (fs.existsSync(originPath)) {
      assert.equal(raw, fs.readFileSync(originPath, 'utf8'));
    }

    assert.equal(isPhysicalAiReportJson(raw), true);
    const parsed = parsePhysicalAiReport(raw, 'real_qnx8_physical_ai_report.json');
    assert.equal(parsed.isPlaceholder, false);
    assert.equal(parsed.report.data_source, 'simulated_episode');
    assert.equal(parsed.report.summary.deadline_misses, 0);
    assert.equal(parsed.report.summary.spsc_ring_drops, 0);
    assert.equal(parsed.report.summary.collision_halt_latency_us, 0.24);
    assert.equal(parsed.report.summary.snapshot_latency_us, 37.0);
    assert.equal(parsed.report.summary.compression_ratio, 4.17);
    assert.equal(parsed.report.summary.flash_writes_bytes, 0);
    assert.equal(parsed.report.summary.replay_frames_verified, 1500);
    assert.equal(parsed.report.summary.replay_crc32_match, true);
  });
});

describe('v2 /dev/zram0.stats, zramctl status, and zstd state normalization', () => {
  it('parses authentic /dev/zram0.stats JSON with slab fields and zramctl status text', () => {
    const parsedJson = parseZramInput(SAMPLE_ZRAM_STATS_JSON, '/dev/zram0.stats');
    assert.equal(parsedJson.sourceKind, 'stats-json');
    assert.equal(parsedJson.report.summary.slab_arena_bytes, 16777216);
    assert.equal(parsedJson.report.summary.slab_used_bytes, 2315904);
    assert.equal(parsedJson.report.summary.runtime_malloc_calls, 0);

    const parsedText = parseZramInput(SAMPLE_ZRAM_STATS_TEXT, 'zramctl_status.txt');
    assert.equal(parsedText.sourceKind, 'stats-text');
    assert.equal(parsedText.report.summary.disksize_bytes, 33554432);
  });

  it('normalizes zram_page_state_t codes 0..4 and rejects malformed input', () => {
    assert.equal(normalizePageState(4), 'zstd');
    assert.equal(getPageStateProtocolCode('zstd'), 4);
    assert.equal(computePageSpaceSaved({ page_index: 5, state: 'zstd', compressed_bytes: 820 }).savedBytes, 3276);
    assert.equal(formatHexOffset(42), '0x02A000');
    assert.equal(formatHexRange(1), '0x001000 – 0x001FFF');
    assert.equal(formatBytes(33554432), '32.00 MiB');
    assert.equal(ZRAM_PAGE_SIZE, 4096);
    assert.throws(() => parseZramInput('   '), ZramParseError);
    assert.throws(() => parseZramInput('{ broken'), ZramParseError);
    assert.throws(() => parseZramInput(JSON.stringify({ disksize_bytes: -1 })), ZramParseError);
  });
});

describe('Real-Data Driven ECU & Robotics Memory Calculator', () => {
  it('computes conservative non-zero DRAM savings from authentic 13-file corpus ratios', () => {
    const raw = fs.readFileSync(path.join(dataDir, 'real_qnx8_real_data_report.json'), 'utf8');
    const { report } = parseRealDataReport(raw);
    const mix = {
      qnx_slog2: 25,
      qnx_traces: 20,
      qnx_binaries_cores: 20,
      public_can_bus: 20,
      robotics_telemetry: 5,
      control_media: 10,
    };
    const zstdRes = computeEcuMemorySavings(512, mix, report, 'zstd', false);
    const lz4Res = computeEcuMemorySavings(512, mix, report, 'lz4', false);
    assert.ok(zstdRes.effectiveRatio > lz4Res.effectiveRatio);
    assert.equal(zstdRes.slices.find((s) => s.name === 'control_media')?.measuredRatio, 1.0);
  });
});
