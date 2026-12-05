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

describe('Authentic Real-Data Corpus Benchmark Report (#117 commit 3fbb04a)', () => {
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
    assert.equal(parsed.report.overall.lz4_ratio_with_zeros, 1.81);
    assert.equal(parsed.report.overall.lz4_ratio_without_zeros, 1.72);
    assert.equal(parsed.report.overall.lz4_cli_4k_ratio, 1.8);
    assert.equal(parsed.report.overall.zstd_ratio_with_zeros, 2.33);
    assert.equal(parsed.report.overall.zstd_ratio_without_zeros, 2.21);
    assert.equal(parsed.report.overall.slab_arena_bytes, 33554432);
    assert.equal(parsed.report.overall.runtime_malloc_calls, 0);
  });
});

describe('Freedom-From-Interference A/B RT Isolation Jitter Report (#117)', () => {
  it('matches live QEMU rt_isolation_ab_report.json byte-for-byte (+8.90 us p99 delta, 0 misses)', () => {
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
    assert.equal(report.condition_a.p50_jitter_us, 48.53);
    assert.equal(report.condition_a.p99_jitter_us, 246.9);
    assert.equal(report.condition_a.max_jitter_us, 1003.29);
    assert.equal(report.condition_a.deadline_misses, 0);
    assert.equal(report.condition_b.p50_jitter_us, 32.58);
    assert.equal(report.condition_b.p99_jitter_us, 255.8);
    assert.equal(report.condition_b.max_jitter_us, 998.2);
    assert.equal(report.condition_b.deadline_misses, 0);
    assert.ok(report.condition_b.contention_stats);
    assert.equal(report.condition_b.contention_stats.write_ops, 162816);
    assert.equal(report.condition_b.contention_stats.read_ops, 20096);
    assert.equal(report.condition_b.contention_stats.snapshots_triggered, 27);
    assert.equal(report.condition_b.contention_stats.snapshot_latency_us, 46);
    assert.equal(report.condition_b.contention_stats.runtime_malloc_calls, 0);
    assert.equal(report.delta.zero_deadline_misses_both, true);
  });
});

describe('Authentic QNX OS 8.0 Synthetic Stress & 3-Thread Physical AI Captures (#117)', () => {
  it('matches live QEMU zram_bench_report.json byte-for-byte (4.51x payload / 69.05% net slab, 5 us snap)', () => {
    const raw = fs.readFileSync(path.join(dataDir, 'real_qnx8_zram_report.json'), 'utf8');
    const originPath = path.join(originDir, 'zram_bench_report.json');
    if (fs.existsSync(originPath)) {
      assert.equal(raw, fs.readFileSync(originPath, 'utf8'));
    }

    const parsed = parseZramInput(raw, 'real_qnx8_zram_report.json');
    assert.equal(parsed.isPlaceholder, false);
    assert.equal(parsed.report.summary.compression_ratio, 4.51);
    assert.equal(parsed.report.summary.ram_saved_pct, 69.05);
    assert.equal(parsed.report.summary.pages_zstd, 896);
    assert.equal(parsed.report.summary.snapshot_latency_us, 5);
    assert.equal(parsed.report.summary.slab_arena_bytes, 16777216);
    assert.equal(parsed.report.summary.slab_used_bytes, 1592399);
    assert.equal(parsed.report.summary.runtime_malloc_calls, 0);
    assert.equal(parsed.report.summary.qnx6_mount_verified, true);
    assert.equal(parsed.report.summary.integrity_checks_passed, true);
    assert.equal(parsed.report.page_map_sample.length, 256);
  });

  it('matches live QEMU physical_ai_episode_report.json byte-for-byte (53.47 us p50, 0.37 us halt, 13 us snap)', () => {
    const raw = fs.readFileSync(path.join(dataDir, 'real_qnx8_physical_ai_report.json'), 'utf8');
    const originPath = path.join(originDir, 'physical_ai_episode_report.json');
    if (fs.existsSync(originPath)) {
      assert.equal(raw, fs.readFileSync(originPath, 'utf8'));
    }

    assert.equal(isPhysicalAiReportJson(raw), true);
    const parsed = parsePhysicalAiReport(raw, 'real_qnx8_physical_ai_report.json');
    assert.equal(parsed.isPlaceholder, false);
    assert.equal(parsed.report.data_source, 'simulated_episode');
    assert.equal(parsed.report.summary.p50_jitter_us, 53.47);
    assert.equal(parsed.report.summary.max_jitter_us, 1034.33);
    assert.ok(parsed.report.summary.max_jitter_us < 2000);
    assert.equal(parsed.report.summary.deadline_misses, 0);
    assert.equal(parsed.report.summary.spsc_ring_drops, 0);
    assert.equal(parsed.report.summary.collision_time_s, 3.99);
    assert.equal(parsed.report.summary.collision_halt_latency_us, 0.37);
    assert.equal(parsed.report.summary.snapshot_latency_us, 13.0);
    assert.equal(parsed.report.summary.rt_fastpath_writes, 2995);
    assert.equal(parsed.report.summary.compression_ratio, 4.21);
    assert.equal(parsed.report.summary.flash_writes_bytes, 0);
    assert.equal(parsed.report.summary.replay_frames_verified, 1500);
    assert.equal(parsed.report.summary.replay_crc32_match, true);
  });
});

describe('Unified Snapshot #1 /dev/zram0.stats & zramctl status parity', () => {
  it('parses identical-generation /dev/zram0.stats JSON and zramctl status text', () => {
    const parsedJson = parseZramInput(SAMPLE_ZRAM_STATS_JSON, '/dev/zram0.stats');
    assert.equal(parsedJson.sourceKind, 'stats-json');
    assert.equal(parsedJson.report.summary.mem_used_total, 1592399);
    assert.equal(parsedJson.report.summary.slab_used_bytes, 1592399);
    assert.equal(parsedJson.report.summary.ram_saved_pct, 69.05);
    assert.equal(parsedJson.report.summary.snapshot_latency_us, 5);
    assert.equal(parsedJson.report.summary.snapshot_cow_faults, 16);
    assert.equal(parsedJson.report.summary.runtime_malloc_calls, 0);

    const parsedText = parseZramInput(SAMPLE_ZRAM_STATS_TEXT, 'zramctl_status.txt');
    assert.equal(parsedText.sourceKind, 'stats-text');
    assert.equal(parsedText.report.summary.mem_used_total, 1592399);
    assert.equal(parsedText.report.summary.snapshot_latency_us, 5);
    assert.equal(parsedText.report.summary.snapshot_cow_faults, 16);
  });

  it('normalizes zram_page_state_t codes 0..4 and rejects malformed input', () => {
    assert.equal(normalizePageState(4), 'zstd');
    assert.equal(getPageStateProtocolCode('zstd'), 4);
    assert.equal(
      computePageSpaceSaved({ page_index: 5, state: 'zstd', compressed_bytes: 820 }).savedBytes,
      3276
    );
    assert.equal(formatHexOffset(42), '0x02A000');
    assert.equal(formatHexRange(1), '0x001000 – 0x001FFF');
    assert.equal(formatBytes(33554432), '32.00 MiB');
    assert.equal(ZRAM_PAGE_SIZE, 4096);
    assert.throws(() => parseZramInput('   '), ZramParseError);
    assert.throws(() => parseZramInput('{ broken'), ZramParseError);
    assert.throws(() => parseZramInput(JSON.stringify({ disksize_bytes: -1 })), ZramParseError);
  });
});

describe('ECU Calculator Exact Category Matching Regression Guard', () => {
  it('never blends control_media (comma2k19 JPEG) into public_can_bus or simulated_episode into robotics_telemetry', () => {
    const raw = fs.readFileSync(path.join(dataDir, 'real_qnx8_real_data_report.json'), 'utf8');
    const { report } = parseRealDataReport(raw);
    const mix = {
      qnx_slog2: 20,
      qnx_traces: 20,
      qnx_binaries_cores: 15,
      public_can_bus: 20,
      robotics_telemetry: 15,
      control_media: 10,
    };

    const lz4Res = computeEcuMemorySavings(512, mix, report, 'lz4', false);
    const zstdRes = computeEcuMemorySavings(512, mix, report, 'zstd', false);

    // Exact regression assertions preventing cross-category leakage
    assert.equal(lz4Res.slices.find((s) => s.name === 'public_can_bus')?.measuredRatio, 1.88);
    assert.equal(zstdRes.slices.find((s) => s.name === 'public_can_bus')?.measuredRatio, 2.54);
    assert.equal(lz4Res.slices.find((s) => s.name === 'robotics_telemetry')?.measuredRatio, 1.87);
    assert.equal(zstdRes.slices.find((s) => s.name === 'robotics_telemetry')?.measuredRatio, 2.62);
    assert.equal(lz4Res.slices.find((s) => s.name === 'control_media')?.measuredRatio, 1.0);
    assert.equal(zstdRes.slices.find((s) => s.name === 'control_media')?.measuredRatio, 1.0);
    assert.equal(lz4Res.slices.find((s) => s.name === 'qnx_slog2')?.measuredRatio, 4.34);
    assert.equal(zstdRes.slices.find((s) => s.name === 'qnx_slog2')?.measuredRatio, 6.45);
    assert.ok(zstdRes.effectiveRatio > lz4Res.effectiveRatio);
  });
});
