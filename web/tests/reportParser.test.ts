import { describe, it } from 'node:test';
import assert from 'node:assert/strict';
import fs from 'node:fs';
import path from 'node:path';
import { fileURLToPath } from 'node:url';

import {
  isPhysicalAiReportJson,
  isRealDataReportJson,
  normalizePageState,
  parsePhysicalAiReport,
  parseRealDataReport,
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
const bundledRealDataPath = path.resolve(__dirname, '../src/data/real_qnx8_real_data_report.json');
const originRealDataPath = path.resolve(
  __dirname,
  '../../examples/real_qnx8_qemu/real_data_report.json'
);
const bundledBenchPath = path.resolve(__dirname, '../src/data/real_qnx8_zram_report.json');
const originBenchPath = path.resolve(
  __dirname,
  '../../examples/real_qnx8_qemu/zram_bench_report.json'
);
const bundledPhysicalAiPath = path.resolve(
  __dirname,
  '../src/data/real_qnx8_physical_ai_report.json'
);
const originPhysicalAiPath = path.resolve(
  __dirname,
  '../../examples/real_qnx8_qemu/physical_ai_episode_report.json'
);

describe('Authentic Real-Data Corpus Benchmark Report (13 files + 4 KB lz4 CLI parity)', () => {
  it('matches live QEMU real_data_report.json byte-for-byte with zero placeholders', () => {
    const raw = fs.readFileSync(bundledRealDataPath, 'utf8');
    if (fs.existsSync(originRealDataPath)) {
      assert.equal(
        raw,
        fs.readFileSync(originRealDataPath, 'utf8'),
        'Bundled real_data_report.json must match live QEMU capture byte-for-byte'
      );
    }

    assert.equal(isRealDataReportJson(raw), true);
    const parsed = parseRealDataReport(raw, 'real_qnx8_real_data_report.json');
    assert.equal(parsed.isPlaceholder, false);
    assert.equal(parsed.report.environment_label, 'Measured on QNX 8.0 QEMU + KVM');
    assert.equal(parsed.report.overall.files_count, 13);
    assert.equal(parsed.report.overall.all_crc32_verified, true);
    assert.equal(parsed.report.overall.lz4_ratio_with_zeros, 1.82);
    assert.equal(parsed.report.overall.lz4_ratio_without_zeros, 1.72);
    assert.equal(parsed.report.overall.lz4_cli_4k_ratio, 1.81);
    assert.equal(parsed.report.overall.zstd_ratio_with_zeros, 2.34);
    assert.equal(parsed.report.overall.zstd_ratio_without_zeros, 2.22);
    assert.equal(parsed.report.files.length, 13);
    assert.equal(parsed.report.categories.length, 7);

    const mediaCat = parsed.report.categories.find((c) => c.category === 'control_media');
    assert.ok(mediaCat);
    assert.equal(mediaCat.lz4_ratio_without_zeros, 1.0);
  });
});

describe('Authentic QNX OS 8.0 Synthetic Stress & 3-Thread Physical AI Captures', () => {
  it('matches live QEMU zram_bench_report.json byte-for-byte (8 us CoW snapshot, 944 Zstd pages)', () => {
    const raw = fs.readFileSync(bundledBenchPath, 'utf8');
    if (fs.existsSync(originBenchPath)) {
      assert.equal(
        raw,
        fs.readFileSync(originBenchPath, 'utf8'),
        'Bundled zram_bench_report.json must match live QEMU capture byte-for-byte'
      );
    }

    const parsed = parseZramInput(raw, 'real_qnx8_zram_report.json');
    assert.equal(parsed.isPlaceholder, false);
    assert.equal(parsed.report.summary.compression_ratio, 4.6);
    assert.equal(parsed.report.summary.ram_saved_pct, 76.68);
    assert.equal(parsed.report.summary.pages_zstd, 944);
    assert.equal(parsed.report.summary.snapshot_latency_us, 8);
    assert.equal(parsed.report.summary.snapshot_verified, true);
    assert.equal(parsed.report.summary.qnx6_mount_verified, true);
    assert.equal(parsed.report.summary.integrity_checks_passed, true);
    assert.equal(parsed.report.page_map_sample.length, 256);
  });

  it('matches live QEMU physical_ai_episode_report.json byte-for-byte (0.23 us halt, 7 us snap, 0 misses/drops)', () => {
    const raw = fs.readFileSync(bundledPhysicalAiPath, 'utf8');
    if (fs.existsSync(originPhysicalAiPath)) {
      assert.equal(
        raw,
        fs.readFileSync(originPhysicalAiPath, 'utf8'),
        'Bundled physical_ai_episode_report.json must match live QEMU capture byte-for-byte'
      );
    }

    assert.equal(isPhysicalAiReportJson(raw), true);
    const parsed = parsePhysicalAiReport(raw, 'real_qnx8_physical_ai_report.json');
    assert.equal(parsed.isPlaceholder, false);
    assert.equal(parsed.report.data_source, 'simulated_episode');
    assert.equal(parsed.report.environment_label, 'Measured on QNX 8.0 QEMU + KVM');
    assert.equal(parsed.report.target.qnx_rt_control_hz, 500);
    assert.equal(parsed.report.target.plant_exchange_hz, 100);
    assert.equal(parsed.report.summary.deadline_misses, 0);
    assert.equal(parsed.report.summary.spsc_ring_drops, 0);
    assert.equal(parsed.report.summary.collision_halt_latency_us, 0.23);
    assert.equal(parsed.report.summary.snapshot_latency_us, 7.0);
    assert.equal(parsed.report.summary.flash_writes_bytes, 0);
    assert.equal(parsed.report.summary.replay_frames_verified, 1500);
    assert.equal(parsed.report.summary.replay_crc32_match, true);
  });
});

describe('v2 /dev/zram0.stats, zramctl status, and zstd state normalization', () => {
  it('parses authentic /dev/zram0.stats JSON and zramctl status text', () => {
    const parsedJson = parseZramInput(SAMPLE_ZRAM_STATS_JSON, '/dev/zram0.stats');
    assert.equal(parsedJson.sourceKind, 'stats-json');
    assert.equal(parsedJson.report.summary.disksize_bytes, 33554432);
    assert.ok(parsedJson.report.summary.pages_zstd > 0);
    assert.ok((parsedJson.report.summary.snapshot_latency_us ?? 999) < 100);

    const parsedText = parseZramInput(SAMPLE_ZRAM_STATS_TEXT, 'zramctl_status.txt');
    assert.equal(parsedText.sourceKind, 'stats-text');
    assert.equal(parsedText.report.summary.disksize_bytes, 33554432);
    assert.ok(parsedText.report.summary.pages_zstd > 0);
  });

  it('normalizes zram_page_state_t codes 0..4 (incl. zstd=4) and space-saved helpers', () => {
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

describe('Real-Data Driven ECU & Robotics Memory Calculator (Live Corpus Ratios)', () => {
  it('computes conservative non-zero DRAM savings from authentic 13-file corpus ratios', () => {
    const raw = fs.readFileSync(bundledRealDataPath, 'utf8');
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

    assert.equal(zstdRes.targetLogicalMb, 512);
    assert.equal(zstdRes.slices.length, 6);
    assert.ok(zstdRes.effectiveRatio > lz4Res.effectiveRatio);
    assert.ok(lz4Res.dramSavedPct > 40);
    assert.ok(zstdRes.dramSavedPct > 55);

    const slogSlice = zstdRes.slices.find((s) => s.name === 'qnx_slog2');
    assert.ok(slogSlice);
    assert.equal(slogSlice.measuredRatio, 7.39);

    const mediaSlice = zstdRes.slices.find((s) => s.name === 'control_media');
    assert.ok(mediaSlice);
    assert.equal(mediaSlice.measuredRatio, 1.0);
  });
});
