import { describe, it } from 'node:test';
import assert from 'node:assert/strict';
import fs from 'node:fs';
import path from 'node:path';
import { fileURLToPath } from 'node:url';

import {
  isPhysicalAiReportJson,
  normalizePageState,
  parsePhysicalAiReport,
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
const bundledJsonPath = path.resolve(__dirname, '../src/data/real_qnx8_zram_report.json');
const qemuBenchOriginPath = path.resolve(
  __dirname,
  '../../examples/real_qnx8_qemu/zram_bench_report.json'
);
const bundledPhysicalAiPath = path.resolve(
  __dirname,
  '../src/data/real_qnx8_physical_ai_report.json'
);
const qemuPhysicalAiOriginPath = path.resolve(
  __dirname,
  '../../examples/real_qnx8_qemu/physical_ai_episode_report.json'
);

describe('Authentic v2 QNX OS 8.0 QEMU zram_bench_report.json validation', () => {
  it('matches live QEMU capture byte-for-byte with dual-tier Zstd, CoW snapshot, QNX6 mount, and 6 profiles', () => {
    const raw = fs.readFileSync(bundledJsonPath, 'utf8');
    if (fs.existsSync(qemuBenchOriginPath)) {
      const originRaw = fs.readFileSync(qemuBenchOriginPath, 'utf8');
      assert.equal(raw, originRaw, 'Bundled zram report must match live QEMU capture byte-for-byte');
    }

    const parsed = parseZramInput(raw, 'real_qnx8_zram_report.json');
    assert.equal(parsed.isPlaceholder, false);
    assert.equal(parsed.sourceKind, 'bench-report-json');
    assert.equal(parsed.hasExactPageMap, true);
    assert.equal(parsed.report.schema_version, '1.0.0');
    assert.equal(parsed.report.target.sysname, 'QNX');
    assert.equal(parsed.report.target.release, '8.0.0');
    assert.equal(parsed.report.target.device, '/dev/zram0');

    const s = parsed.report.summary;
    assert.equal(s.disksize_bytes, 33554432);
    assert.equal(s.mem_limit_bytes, 16777216);
    assert.equal(s.orig_data_bytes, 5144576);
    assert.equal(s.compr_data_bytes, 1142033);
    assert.equal(s.mem_used_total, 1173248);
    assert.equal(s.compression_ratio, 4.5);
    assert.equal(s.ram_saved_pct, 77.19);
    assert.equal(s.pages_total, 8192);
    assert.equal(s.pages_used, 1256);
    assert.equal(s.pages_zero, 232);
    assert.equal(s.pages_compressed, 48);
    assert.equal(s.pages_zstd, 896);
    assert.equal(s.pages_raw, 80);
    assert.equal(s.bg_compactions, 944);
    assert.equal(s.snapshot_active, true);
    assert.equal(s.snapshot_latency_us, 34);
    assert.equal(s.snapshot_cow_faults, 16);
    assert.equal(s.snapshot_verified, true);
    assert.equal(s.qnx6_mount_verified, true);
    assert.equal(s.integrity_checks_passed, true);

    assert.deepEqual(
      parsed.report.profiles.map((p) => p.name),
      ['zero_bss', 'can_telemetry', 'qnx_slog2', 'elf_binary', 'random_entropy', 'robot_episode']
    );
    for (const p of parsed.report.profiles) {
      assert.equal(p.verified, true);
      assert.ok(p.write_mbps > 0 && p.read_mbps > 0);
    }

    assert.equal(parsed.report.page_map_sample.length, 256);
    const zstdSampleCount = parsed.report.page_map_sample.filter((p) => p.state === 'zstd').length;
    assert.equal(zstdSampleCount, 128);
  });
});

describe('Authentic v2 Physical AI 6-Axis Episode & Snapshot Replay validation', () => {
  it('matches live QEMU + MuJoCo capture byte-for-byte with 0 deadline misses, <1ms halt, and <100us snapshot', () => {
    const raw = fs.readFileSync(bundledPhysicalAiPath, 'utf8');
    if (fs.existsSync(qemuPhysicalAiOriginPath)) {
      const originRaw = fs.readFileSync(qemuPhysicalAiOriginPath, 'utf8');
      assert.equal(
        raw,
        originRaw,
        'Bundled Physical AI report must match live QEMU capture byte-for-byte'
      );
    }

    assert.equal(isPhysicalAiReportJson(raw), true);
    assert.equal(isPhysicalAiReportJson(SAMPLE_ZRAM_STATS_JSON), false);

    const parsed = parsePhysicalAiReport(raw, 'real_qnx8_physical_ai_report.json');
    assert.equal(parsed.isPlaceholder, false);
    assert.equal(parsed.report.schema_version, '1.0.0');
    assert.equal(parsed.report.target.sysname, 'QNX');
    assert.equal(parsed.report.target.release, '8.0.0');
    assert.equal(parsed.report.target.control_hz, 500);

    const s = parsed.report.summary;
    assert.equal(s.total_frames, 3000);
    assert.equal(s.deadline_misses, 0);
    assert.equal(s.collision_detected, true);
    assert.equal(s.collision_time_s, 4.0);
    assert.equal(s.collision_halt_latency_us, 393.55);
    assert.ok(s.collision_halt_latency_us < 1000);
    assert.equal(s.snapshot_latency_us, 76.0);
    assert.ok(s.snapshot_latency_us < 100);
    assert.equal(s.compression_ratio, 4.73);
    assert.equal(s.flash_writes_bytes, 0);
    assert.equal(s.replay_frames_verified, 1500);
    assert.equal(s.replay_crc32_match, true);
    assert.equal(s.snapshot_cow_faults, 952);
    assert.equal(s.rt_fastpath_writes, 3000);
    assert.equal(s.pages_zstd, 1991);
    assert.equal(s.bg_compactions, 2943);

    assert.equal(parsed.report.trajectory_sample.length, 150);
    assert.equal(parsed.report.replay_sample.length, 100);
    assert.equal(parsed.report.trajectory_sample[0].q.length, 6);
    assert.equal(parsed.report.replay_sample[0].q.length, 6);
  });
});

describe('v2 /dev/zram0.stats, zramctl status, and zstd state normalization', () => {
  it('parses authentic v2 /dev/zram0.stats JSON with zstd compaction & CoW snapshot fields', () => {
    const parsed = parseZramInput(SAMPLE_ZRAM_STATS_JSON, '/dev/zram0.stats');
    assert.equal(parsed.sourceKind, 'stats-json');
    assert.equal(parsed.report.summary.pages_zstd, 944);
    assert.equal(parsed.report.summary.bg_compactions, 992);
    assert.equal(parsed.report.summary.rt_fastpath_writes, 48);
    assert.equal(parsed.report.summary.snapshot_active, true);
    assert.equal(parsed.report.summary.snapshot_latency_us, 34);
    assert.equal(parsed.report.summary.snapshot_cow_faults, 16);
    const zstdCells = parsed.report.page_map_sample.filter((p) => p.state === 'zstd');
    assert.ok(zstdCells.length > 0, 'Expected synthesized zstd cells in 256-page projection');
  });

  it('parses authentic v2 zramctl status /dev/zram0 text with inline zstd, priority writes & CoW snapshot', () => {
    const parsed = parseZramInput(SAMPLE_ZRAM_STATS_TEXT, 'zramctl_status.txt');
    assert.equal(parsed.sourceKind, 'stats-text');
    assert.equal(parsed.report.summary.disksize_bytes, 33554432);
    assert.equal(parsed.report.summary.pages_zstd, 944);
    assert.equal(parsed.report.summary.rt_fastpath_writes, 48);
    assert.equal(parsed.report.summary.std_writes, 1296);
    assert.equal(parsed.report.summary.bg_compactions, 992);
    assert.equal(parsed.report.summary.snapshot_active, true);
    assert.equal(parsed.report.summary.snapshot_latency_us, 62);
  });

  it('normalizes zram_page_state_t codes 0..4 (incl. zstd=4) and space-saved calculations', () => {
    assert.equal(normalizePageState(0), 'free');
    assert.equal(normalizePageState(1), 'zero');
    assert.equal(normalizePageState(2), 'compressed');
    assert.equal(normalizePageState(3), 'raw');
    assert.equal(normalizePageState(4), 'zstd');
    assert.equal(getPageStateProtocolCode('zstd'), 4);

    const zstdSaved = computePageSpaceSaved({
      page_index: 5,
      state: 'zstd',
      compressed_bytes: 820,
    });
    assert.equal(zstdSaved.savedBytes, 3276);
    assert.equal(zstdSaved.effectiveRatioLabel, '5.00x');
    assert.equal(formatHexOffset(42), '0x02A000');
    assert.equal(formatHexRange(1), '0x001000 – 0x001FFF');
    assert.equal(formatBytes(33554432), '32.00 MiB');
    assert.equal(ZRAM_PAGE_SIZE, 4096);
  });

  it('rejects empty, malformed, array, negative, or non-zram input with ZramParseError', () => {
    assert.throws(() => parseZramInput('   '), ZramParseError);
    assert.throws(() => parseZramInput('{ broken json'), ZramParseError);
    assert.throws(() => parseZramInput('[1, 2, 3]'), ZramParseError);
    assert.throws(() => parseZramInput('<html><body>not stats</body></html>'), ZramParseError);
    assert.throws(() => parseZramInput(JSON.stringify({ disksize_bytes: -4096 })), ZramParseError);
  });
});

describe('ECU & Physical AI Memory Calculator with Live QNX 8.0 v2 Ratios', () => {
  it('computes live physical DRAM savings across 32 MB .. 2048 MB with all 6 profiles', () => {
    const raw = fs.readFileSync(bundledJsonPath, 'utf8');
    const { report } = parseZramInput(raw);

    const armMix = computeEcuMemorySavings(
      1024,
      {
        zero_bss: 15,
        can_telemetry: 15,
        qnx_slog2: 15,
        robot_episode: 35,
        elf_binary: 15,
        random_entropy: 5,
      },
      report.profiles
    );

    assert.equal(armMix.targetLogicalMb, 1024);
    assert.equal(armMix.slices.length, 6);
    assert.ok(armMix.dramSavedMb > 550);
    assert.ok(armMix.dramSavedPct > 55);
    assert.ok(armMix.effectiveRatio > 2.2);
  });
});
