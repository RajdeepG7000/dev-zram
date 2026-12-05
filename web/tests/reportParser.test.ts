import { describe, it } from 'node:test';
import assert from 'node:assert/strict';
import fs from 'node:fs';
import path from 'node:path';
import { fileURLToPath } from 'node:url';

import {
  isBaselineVsDevbRamReportJson,
  isCrashIsolationReportJson,
  isPhysicalAiReportJson,
  isRealDataReportJson,
  isRtIsolationReportJson,
  normalizePageState,
  parseBaselineVsDevbRamReport,
  parseCrashIsolationReport,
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

describe('Authentic 6-JSON Live QNX 8.0 QEMU Parity (#149 commit 1e89134)', () => {
  it('matches live QEMU real_data_report.json byte-for-byte with runtime_malloc_calls === 0', () => {
    const raw = fs.readFileSync(path.join(dataDir, 'real_qnx8_real_data_report.json'), 'utf8');
    const originPath = path.join(originDir, 'real_data_report.json');
    if (fs.existsSync(originPath)) {
      assert.equal(raw, fs.readFileSync(originPath, 'utf8'));
    }

    assert.equal(isRealDataReportJson(raw), true);
    const parsed = parseRealDataReport(raw, 'real_qnx8_real_data_report.json');
    assert.equal(parsed.isPlaceholder, false);
    assert.equal(parsed.report.overall.files_count, 13);
    assert.equal(parsed.report.overall.lz4_ratio_with_zeros, 1.81);
    assert.equal(parsed.report.overall.lz4_ratio_without_zeros, 1.72);
    assert.equal(parsed.report.overall.lz4_cli_4k_ratio, 1.8);
    assert.equal(parsed.report.overall.zstd_ratio_with_zeros, 2.33);
    assert.equal(parsed.report.overall.zstd_ratio_without_zeros, 2.21);
    assert.equal(parsed.report.overall.runtime_malloc_calls, 0);
  });

  it('matches live QEMU baseline_vs_devbram_report.json byte-for-byte (2.92x slog2, 1.70x mixed)', () => {
    const raw = fs.readFileSync(
      path.join(dataDir, 'real_qnx8_baseline_vs_devbram_report.json'),
      'utf8'
    );
    const originPath = path.join(originDir, 'baseline_vs_devbram_report.json');
    if (fs.existsSync(originPath)) {
      assert.equal(raw, fs.readFileSync(originPath, 'utf8'));
    }

    assert.equal(isBaselineVsDevbRamReportJson(raw), true);
    const { report } = parseBaselineVsDevbRamReport(raw);
    assert.equal(report.physical_ram_reservation_mib, 16.0);
    assert.equal(report.workloads.qnx_slog2.capacity_in_16mib_ram.capacity_multiplier, 2.92);
    assert.equal(report.workloads.qnx_slog2.capacity_in_16mib_ram.dev_zram_logical_mib, 46.64);
    assert.equal(report.workloads.qnx_slog2.throughput_8mib.write_throughput_delta_pct, 6.39);
    assert.equal(report.workloads.qnx_slog2.throughput_8mib.read_throughput_delta_pct, -12.77);
    assert.equal(
      report.workloads.qnx_mixed_telemetry_elf.capacity_in_16mib_ram.capacity_multiplier,
      1.7
    );
    assert.equal(
      report.workloads.qnx_mixed_telemetry_elf.capacity_in_16mib_ram.dev_zram_logical_mib,
      27.12
    );
    assert.equal(
      report.workloads.qnx_mixed_telemetry_elf.throughput_8mib.write_throughput_delta_pct,
      -20.14
    );
    assert.equal(
      report.workloads.qnx_mixed_telemetry_elf.throughput_8mib.read_throughput_delta_pct,
      -10.48
    );
    assert.equal(
      report.workloads.qnx_slog2.capacity_in_16mib_ram.zram_runtime_malloc_calls,
      0
    );
  });

  it('matches live QEMU crash_isolation_report.json byte-for-byte (2x SIGKILL, 22.26 ms, 0 misses)', () => {
    const raw = fs.readFileSync(
      path.join(dataDir, 'real_qnx8_crash_isolation_report.json'),
      'utf8'
    );
    const originPath = path.join(originDir, 'crash_isolation_report.json');
    if (fs.existsSync(originPath)) {
      assert.equal(raw, fs.readFileSync(originPath, 'utf8'));
    }

    assert.equal(isCrashIsolationReportJson(raw), true);
    const { report } = parseCrashIsolationReport(raw);
    assert.equal(report.fault_injection.crashes_injected, 2);
    assert.equal(report.fault_injection.restarts_succeeded, 2);
    assert.equal(report.fault_injection.kernel_panic, false);
    assert.deepEqual(report.fault_injection.daemon_pids, [1228822, 1658904, 2121752]);
    assert.equal(report.fault_injection.mean_restart_recovery_ms, 22.26);
    assert.equal(report.fault_injection.post_restart_io_verified, true);
    assert.equal(report.fault_injection.post_restart_runtime_malloc_calls, 0);
    assert.equal(report.rt_control_loop_impact.p50_jitter_us, 43.46);
    assert.equal(report.rt_control_loop_impact.p99_jitter_us, 212.79);
    assert.equal(report.rt_control_loop_impact.max_jitter_us, 1068.85);
    assert.equal(report.rt_control_loop_impact.deadline_misses, 0);
  });

  it('matches live QEMU rt_isolation_ab_report.json byte-for-byte (+8.90 us p99 delta, 0 misses)', () => {
    const raw = fs.readFileSync(path.join(dataDir, 'real_qnx8_rt_isolation_ab_report.json'), 'utf8');
    const originPath = path.join(originDir, 'rt_isolation_ab_report.json');
    if (fs.existsSync(originPath)) {
      assert.equal(raw, fs.readFileSync(originPath, 'utf8'));
    }

    assert.equal(isRtIsolationReportJson(raw), true);
    const { report } = parseRtIsolationReport(raw);
    assert.equal(report.condition_a.deadline_misses, 0);
    assert.equal(report.condition_b.deadline_misses, 0);
    assert.equal(report.condition_b.contention_stats?.write_ops, 162816);
    assert.equal(report.condition_b.contention_stats?.read_ops, 20096);
    assert.equal(report.condition_b.contention_stats?.runtime_malloc_calls, 0);
    assert.equal(report.delta.zero_deadline_misses_both, true);
  });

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
    assert.equal(parsed.report.summary.snapshot_latency_us, 5);
    assert.equal(parsed.report.summary.runtime_malloc_calls, 0);
    assert.equal(parsed.report.page_map_sample.length, 256);
  });

  it('matches refreshed #149 physical_ai_episode_report.json byte-for-byte (45.8 us p50, 0.17 us halt, 15 us snap)', () => {
    const raw = fs.readFileSync(path.join(dataDir, 'real_qnx8_physical_ai_report.json'), 'utf8');
    const originPath = path.join(originDir, 'physical_ai_episode_report.json');
    if (fs.existsSync(originPath)) {
      assert.equal(raw, fs.readFileSync(originPath, 'utf8'));
    }

    assert.equal(isPhysicalAiReportJson(raw), true);
    const parsed = parsePhysicalAiReport(raw, 'real_qnx8_physical_ai_report.json');
    assert.equal(parsed.isPlaceholder, false);
    assert.equal(parsed.report.summary.p50_jitter_us, 45.8);
    assert.equal(parsed.report.summary.p99_jitter_us, 188.69);
    assert.equal(parsed.report.summary.max_jitter_us, 1073.56);
    assert.equal(parsed.report.summary.deadline_misses, 0);
    assert.equal(parsed.report.summary.spsc_ring_drops, 0);
    assert.equal(parsed.report.summary.collision_time_s, 3.99);
    assert.equal(parsed.report.summary.collision_halt_latency_us, 0.17);
    assert.equal(parsed.report.summary.snapshot_latency_us, 15.0);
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
    assert.equal(parsedJson.report.summary.runtime_malloc_calls, 0);

    const parsedText = parseZramInput(SAMPLE_ZRAM_STATS_TEXT, 'zramctl_status.txt');
    assert.equal(parsedText.sourceKind, 'stats-text');
    assert.equal(parsedText.report.summary.mem_used_total, 1592399);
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
  it('never blends control_media into public_can_bus or simulated_episode into robotics_telemetry', () => {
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

    assert.equal(lz4Res.slices.find((s) => s.name === 'public_can_bus')?.measuredRatio, 1.88);
    assert.equal(zstdRes.slices.find((s) => s.name === 'public_can_bus')?.measuredRatio, 2.54);
    assert.equal(lz4Res.slices.find((s) => s.name === 'robotics_telemetry')?.measuredRatio, 1.87);
    assert.equal(zstdRes.slices.find((s) => s.name === 'robotics_telemetry')?.measuredRatio, 2.62);
    assert.equal(lz4Res.slices.find((s) => s.name === 'control_media')?.measuredRatio, 1.0);
    assert.equal(zstdRes.slices.find((s) => s.name === 'control_media')?.measuredRatio, 1.0);
  });
});
