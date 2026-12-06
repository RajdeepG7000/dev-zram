import { useEffect, useMemo, useRef, useState } from 'react';
import baselineRaw from './data/real_qnx8_baseline_vs_devbram_report.json?raw';
import crashRaw from './data/real_qnx8_crash_isolation_report.json?raw';
import realCorpusRaw from './data/real_qnx8_real_data_report.json?raw';
import {
  parseBaselineVsDevbRamReport,
  parseCrashIsolationReport,
  parseRealDataReport,
} from './utils/reportParser.ts';

const PAGE_BYTES = 4096;
const GRID_PAGES = 48;
const SLAB_CLASSES = [128, 192, 256, 384, 512, 768, 1024, 1536, 2048, 2560, 3072, 4096] as const;
const MEASURED_PIDS = [1228822, 1658904, 2121752, 2580491];

type PayloadKind = 'empty' | 'zero' | 'slog2' | 'trace' | 'elf' | 'jpeg';

interface SimPage {
  index: number;
  kind: PayloadKind;
  liveSlabBytes: number;
  liveGen: number;
  /** Non-null when `/dev/zram0.snap` holds a reference to this page */
  snapSlabBytes: number | null;
  snapGen: number | null;
}

function snapToSlabClass(rawCompressed: number): number {
  if (rawCompressed <= 0) return 0;
  for (const cls of SLAB_CLASSES) {
    if (rawCompressed <= cls) return cls;
  }
  return PAGE_BYTES;
}

const PAYLOAD_PROFILES: Array<{ kind: Exclude<PayloadKind, 'empty'>; label: string; rawBytes: number }> = [
  { kind: 'slog2', label: 'QNX slog2 log page', rawBytes: 740 },
  { kind: 'slog2', label: 'QNX slog2 log page', rawBytes: 910 },
  { kind: 'trace', label: 'tracelogger .kev page', rawBytes: 1420 },
  { kind: 'zero', label: 'Zero-filled page (tag only)', rawBytes: 0 },
  { kind: 'elf', label: 'procnto ELF / core page', rawBytes: 2280 },
  { kind: 'slog2', label: '500 Hz arm telemetry frame', rawBytes: 860 },
  { kind: 'trace', label: 'CAN / LeRobot telemetry page', rawBytes: 1890 },
  { kind: 'jpeg', label: 'Camera JPEG control (raw bypass)', rawBytes: 4096 },
];

function kindLabel(kind: PayloadKind): string {
  switch (kind) {
    case 'empty':
      return 'Unallocated 4 KiB slot';
    case 'zero':
      return 'Zero-filled page (0 B slab tag)';
    case 'slog2':
      return 'Live QNX slog2 / telemetry (LZ4)';
    case 'trace':
      return 'Kernel trace / CAN bus frame (LZ4)';
    case 'elf':
      return 'QNX ELF binary / core page (LZ4)';
    case 'jpeg':
      return 'Camera JPEG media (raw 1:1 bypass)';
  }
}

function buildInitialPages(): SimPage[] {
  const pages: SimPage[] = Array.from({ length: GRID_PAGES }, (_, index) => ({
    index,
    kind: 'empty',
    liveSlabBytes: 0,
    liveGen: 0,
    snapSlabBytes: null,
    snapGen: null,
  }));

  // Seed 24 active pages: 15 live-only, 5 shared snapshot (ref=2), 4 CoW-forked (snap + new live)
  for (let i = 0; i < 24; i++) {
    const prof = PAYLOAD_PROFILES[i % PAYLOAD_PROFILES.length];
    const slab = prof.kind === 'zero' ? 0 : snapToSlabClass(prof.rawBytes);
    if (i < 4) {
      // CoW forked: snapshot keeps Gen 1, live moved to Gen 2
      const nextProf = PAYLOAD_PROFILES[(i + 2) % (PAYLOAD_PROFILES.length - 1)];
      const liveSlab = nextProf.kind === 'zero' ? 512 : snapToSlabClass(nextProf.rawBytes);
      pages[i] = {
        index: i,
        kind: nextProf.kind === 'zero' ? 'slog2' : nextProf.kind,
        liveSlabBytes: liveSlab,
        liveGen: 2,
        snapSlabBytes: slab === 0 ? 768 : slab,
        snapGen: 1,
      };
    } else if (i < 10) {
      // Frozen in snapshot (ref=2, zero extra bytes!)
      pages[i] = {
        index: i,
        kind: prof.kind,
        liveSlabBytes: slab,
        liveGen: 1,
        snapSlabBytes: slab,
        snapGen: 1,
      };
    } else {
      // Live compressed page
      pages[i] = {
        index: i,
        kind: prof.kind,
        liveSlabBytes: slab,
        liveGen: 1,
        snapSlabBytes: null,
        snapGen: null,
      };
    }
  }

  return pages;
}

function buildBlankPages(): SimPage[] {
  return Array.from({ length: GRID_PAGES }, (_, index) => ({
    index,
    kind: 'empty',
    liveSlabBytes: 0,
    liveGen: 0,
    snapSlabBytes: null,
    snapGen: null,
  }));
}

type WorkloadKey = 'slog2' | 'mixed' | 'corpus_lz4' | 'corpus_zstd' | 'camera_ctrl';

export function App() {
  const baseline = useMemo(() => parseBaselineVsDevbRamReport(baselineRaw).report, []);
  const crash = useMemo(() => parseCrashIsolationReport(crashRaw).report, []);
  const corpus = useMemo(() => parseRealDataReport(realCorpusRaw).report, []);

  const [pages, setPages] = useState<SimPage[]>(() => buildInitialPages());
  const [selectedIdx, setSelectedIdx] = useState<number>(0);
  const [snapGeneration, setSnapGeneration] = useState<number>(1);
  const [pidIndex, setPidIndex] = useState<number>(0);
  const [driverRestarting, setDriverRestarting] = useState<boolean>(false);
  const [statusLine, setStatusLine] = useState<string>(
    'Ready — click any 4 KiB page below to inspect its slab slot, or press Play Guided Demo to step through collision & SIGKILL recovery.'
  );
  const [isAutoPlaying, setIsAutoPlaying] = useState<boolean>(false);
  const [activeDemoStep, setActiveDemoStep] = useState<number>(0);
  const [workloadKey, setWorkloadKey] = useState<WorkloadKey>('slog2');

  const writeCursorRef = useRef<number>(24);
  const timersRef = useRef<number[]>([]);

  const clearTimers = () => {
    for (const id of timersRef.current) {
      window.clearTimeout(id);
    }
    timersRef.current = [];
  };

  useEffect(() => () => clearTimers(), []);

  const codelabHref = useMemo(() => {
    if (typeof window === 'undefined') return './codelab/';
    return /\/studio(\/|$)/.test(window.location.pathname) ? '../codelab/' : './codelab/';
  }, []);

  // Write 8 pages at the rolling cursor
  const writeBurst = (count = 8, customNote?: string) => {
    setPages((prev) => {
      const next = [...prev];
      let start = writeCursorRef.current % GRID_PAGES;
      for (let k = 0; k < count; k++) {
        const idx = (start + k) % GRID_PAGES;
        const prof = PAYLOAD_PROFILES[(idx + k + snapGeneration) % PAYLOAD_PROFILES.length];
        const newSlab = prof.kind === 'zero' ? 0 : snapToSlabClass(prof.rawBytes);
        const cur = next[idx];
        next[idx] = {
          index: idx,
          kind: prof.kind,
          liveSlabBytes: newSlab,
          liveGen: cur.liveGen + 1,
          // If this page was snapshotted, Copy-on-Write preserves snapSlabBytes untouched!
          snapSlabBytes: cur.snapSlabBytes,
          snapGen: cur.snapGen,
        };
      }
      writeCursorRef.current = (start + count) % GRID_PAGES;
      return next;
    });
    if (customNote) {
      setStatusLine(customNote);
    } else {
      setStatusLine(
        `Wrote ${count} × 4 KiB pages into /dev/zram0 via stack LZ4 — 0 runtime malloc() calls.`
      );
    }
  };

  // O(N) refcount bump: freeze all live pages into /dev/zram0.snap
  const freezeSnapshot = (customNote?: string) => {
    const nextGen = snapGeneration + 1;
    setSnapGeneration(nextGen);
    setPages((prev) =>
      prev.map((p) =>
        p.kind === 'empty'
          ? { ...p, snapSlabBytes: null, snapGen: null }
          : {
              ...p,
              snapSlabBytes: p.liveSlabBytes,
              snapGen: nextGen,
            }
      )
    );
    setStatusLine(
      customNote ??
        `DCMD_ZRAM_SNAPSHOT Gen #${nextGen} frozen in 15 µs — O(N) refcount bump, 0 bytes copied.`
    );
  };

  // Overwrite 6 currently-snapshotted pages to trigger visible CoW forks
  const triggerCowOverwrite = (customNote?: string) => {
    let firstForked = -1;
    setPages((prev) => {
      const next = [...prev];
      let forked = 0;
      for (let i = 0; i < next.length && forked < 6; i++) {
        const p = next[i];
        if (p.snapSlabBytes !== null && p.snapGen === p.liveGen) {
          const altProf = PAYLOAD_PROFILES[(i + 1) % (PAYLOAD_PROFILES.length - 1)];
          const altKind = altProf.kind === 'zero' ? 'slog2' : altProf.kind;
          const altSlab = altProf.kind === 'zero' ? 768 : snapToSlabClass(altProf.rawBytes);
          next[i] = {
            ...p,
            kind: altKind,
            liveSlabBytes: altSlab,
            liveGen: p.liveGen + 1,
          };
          if (firstForked === -1) firstForked = i;
          forked++;
        }
      }
      // If none were shared yet, snapshot active pages first and fork up to 4
      if (forked === 0) {
        for (let i = 0; i < next.length && forked < 4; i++) {
          if (next[i].kind !== 'empty') {
            const origSlab = next[i].liveSlabBytes;
            next[i] = {
              ...next[i],
              kind: 'trace',
              liveSlabBytes: 1536,
              liveGen: next[i].liveGen + 1,
              snapSlabBytes: origSlab,
              snapGen: Math.max(1, snapGeneration),
            };
            if (firstForked === -1) firstForked = i;
            forked++;
          }
        }
      }
      return next;
    });
    if (firstForked >= 0) setSelectedIdx(firstForked);
    setStatusLine(
      customNote ??
        'Copy-on-Write fault: /dev/zram0 allocated fresh slab slots for live writes while /dev/zram0.snap kept original pre-collision bytes.'
    );
  };

  // Simulate `kill -9 <dev-zram>` user-space driver restart while Core-1 500 Hz stays green
  const injectSigkill = (customNote?: string, flashDurationMs = 1500) => {
    if (driverRestarting) return;
    setDriverRestarting(true);
    setStatusLine(
      customNote
        ? 'Step 4/4 · Sending SIGKILL (kill -9) to Core-0 dev-zram process — watch Core-1 500 Hz stay green with 0 misses…'
        : 'SIGKILL sent to Core-0 dev-zram process — Core-1 500 Hz RT loop continues uninterrupted…'
    );
    const t = window.setTimeout(() => {
      setDriverRestarting(false);
      setPidIndex((i) => i + 1);
      writeCursorRef.current = 8;
      setPages(() => {
        const fresh = buildBlankPages();
        for (let i = 0; i < 8; i++) {
          const prof = PAYLOAD_PROFILES[i % PAYLOAD_PROFILES.length];
          fresh[i] = {
            index: i,
            kind: prof.kind,
            liveSlabBytes: prof.kind === 'zero' ? 0 : snapToSlabClass(prof.rawBytes),
            liveGen: 1,
            snapSlabBytes: null,
            snapGen: null,
          };
        }
        return fresh;
      });
      setSelectedIdx(0);
      setStatusLine(
        customNote ??
          `dev-zram respawned on new PID in ${crash.fault_injection.mean_restart_recovery_ms} ms (measured on QNX 8.0) — post-restart I/O verified, Core-1 missed 0 deadlines.`
      );
    }, flashDurationMs);
    timersRef.current.push(t);
  };

  const resetSim = () => {
    clearTimers();
    setIsAutoPlaying(false);
    setActiveDemoStep(0);
    setDriverRestarting(false);
    writeCursorRef.current = 24;
    setSnapGeneration(1);
    setPages(buildInitialPages());
    setSelectedIdx(0);
    setStatusLine('Reset to initial 24-page mixed QNX telemetry + CoW snapshot state.');
  };

  const runCollisionScenario = () => {
    if (isAutoPlaying) {
      clearTimers();
      setIsAutoPlaying(false);
      setDriverRestarting(false);
      setStatusLine((prev) => `${prev} (Paused — click Play Guided Demo to restart or use manual buttons above.)`);
      return;
    }

    clearTimers();
    setIsAutoPlaying(true);
    setActiveDemoStep(1);
    setDriverRestarting(false);
    setPages(buildBlankPages());
    writeCursorRef.current = 0;
    setSelectedIdx(0);
    setStatusLine(
      'Step 1/4 · Core-1 500 Hz control loop streams 4 KiB telemetry & slog2 pages into /dev/zram0 (stack LZ4, 0 malloc calls)…'
    );

    timersRef.current.push(
      window.setTimeout(() => {
        writeBurst(
          12,
          'Step 1/4 · Core-1 500 Hz loop streams 4 KiB telemetry & slog2 pages into /dev/zram0 — compressed into 12 static slab classes.'
        );
      }, 300),
      window.setTimeout(() => {
        writeBurst(
          10,
          'Step 1/4 · 22 × 4 KiB pages buffered in RAM (0 B flash wear, 0 runtime malloc() calls).'
        );
      }, 2200),
      window.setTimeout(() => {
        setActiveDemoStep(2);
        freezeSnapshot(
          'Step 2/4 · Collision at t=3.99s! DCMD_ZRAM_SNAPSHOT freezes /dev/zram0.snap in 15 µs — O(N) refcount bump, 0 bytes copied.'
        );
      }, 6500),
      window.setTimeout(() => {
        setActiveDemoStep(3);
        triggerCowOverwrite(
          'Step 3/4 · Post-collision writes fork Copy-on-Write slots (green) while /dev/zram0.snap preserves pre-collision bytes (amber).'
        );
      }, 12800),
      window.setTimeout(() => {
        setActiveDemoStep(4);
        injectSigkill(
          `Step 4/4 · Survived SIGKILL: dev-zram respawned on a new PID in ${crash.fault_injection.mean_restart_recovery_ms} ms while Core-1 500 Hz missed 0 deadlines.`,
          2200
        );
      }, 19200),
      window.setTimeout(() => {
        setIsAutoPlaying(false);
      }, 21600)
    );
  };

  // Aggregate live + CoW slab accounting across the 48-page arena
  const stats = useMemo(() => {
    let activePages = 0;
    let sharedSnapPages = 0;
    let cowForkedPages = 0;
    let physicalSlabBytes = 0;

    for (const p of pages) {
      const hasLive = p.kind !== 'empty';
      const hasSnap = p.snapSlabBytes !== null;
      if (hasLive) {
        activePages++;
        physicalSlabBytes += p.liveSlabBytes;
      }
      if (hasSnap) {
        if (hasLive && p.snapGen === p.liveGen) {
          // Shared ref=2: snapshot points to the exact same physical slot (0 extra bytes!)
          sharedSnapPages++;
        } else {
          // CoW forked: snapshot retains its own frozen pre-overwrite slot
          cowForkedPages++;
          physicalSlabBytes += p.snapSlabBytes ?? 0;
        }
      }
    }

    const logicalLiveBytes = activePages * PAGE_BYTES;
    const logicalTotalProtectedBytes = (activePages + sharedSnapPages + cowForkedPages) * PAGE_BYTES;
    const liveRatio =
      physicalSlabBytes > 0 && logicalLiveBytes > 0 ? logicalLiveBytes / physicalSlabBytes : 0;

    return {
      activePages,
      sharedSnapPages,
      cowForkedPages,
      logicalLiveBytes,
      logicalTotalProtectedBytes,
      physicalSlabBytes,
      liveRatio,
    };
  }, [pages]);

  const selectedPage = pages[selectedIdx] ?? pages[0];
  const currentPid = MEASURED_PIDS[pidIndex % MEASURED_PIDS.length];

  // Real QNX 8.0 QEMU 16 MiB comparison presets
  const benchmarkComparison = useMemo(() => {
    const slog = baseline.workloads.qnx_slog2;
    const mixed = baseline.workloads.qnx_mixed_telemetry_elf;
    const lz4Ratio = corpus.overall.lz4_ratio_with_zeros;
    const zstdRatio = corpus.overall.zstd_ratio_with_zeros;

    const presets: Record<
      WorkloadKey,
      {
        title: string;
        pill: string;
        devbMib: number;
        zramMib: number;
        multiplier: number;
        detail: string;
        sourceFile: string;
      }
    > = {
      slog2: {
        title: 'Live QNX 8.0 slog2info structured system logs',
        pill: `Live slog2 (${slog.capacity_in_16mib_ram.capacity_multiplier.toFixed(2)}×)`,
        devbMib: slog.capacity_in_16mib_ram.devb_ram_logical_mib,
        zramMib: slog.capacity_in_16mib_ram.dev_zram_logical_mib,
        multiplier: slog.capacity_in_16mib_ram.capacity_multiplier,
        detail: `Write throughput: ${slog.throughput_8mib.dev_zram.write_mb_s} MB/s vs ${slog.throughput_8mib.devb_ram.write_mb_s} MB/s (+${slog.throughput_8mib.write_throughput_delta_pct}%) · Read: ${slog.throughput_8mib.dev_zram.read_mb_s} MB/s (${slog.throughput_8mib.read_throughput_delta_pct}%) · CRC32 verified`,
        sourceFile: 'baseline_vs_devbram_report.json',
      },
      mixed: {
        title: 'Mixed live QNX slog2 + decoded kernel trace + procnto-smp-instr ELF',
        pill: `Mixed Logs + ELF (${mixed.capacity_in_16mib_ram.capacity_multiplier.toFixed(2)}×)`,
        devbMib: mixed.capacity_in_16mib_ram.devb_ram_logical_mib,
        zramMib: mixed.capacity_in_16mib_ram.dev_zram_logical_mib,
        multiplier: mixed.capacity_in_16mib_ram.capacity_multiplier,
        detail: `Write throughput: ${mixed.throughput_8mib.dev_zram.write_mb_s} MB/s vs ${mixed.throughput_8mib.devb_ram.write_mb_s} MB/s (${mixed.throughput_8mib.write_throughput_delta_pct}%) · Read: ${mixed.throughput_8mib.dev_zram.read_mb_s} MB/s (${mixed.throughput_8mib.read_throughput_delta_pct}%) · CRC32 verified`,
        sourceFile: 'baseline_vs_devbram_report.json',
      },
      corpus_lz4: {
        title: '13-file real-data corpus (QNX logs, .kev traces, dumper core, CAN, LeRobot)',
        pill: `13-File Corpus · LZ4 (${lz4Ratio.toFixed(2)}×)`,
        devbMib: 16.0,
        zramMib: Number((16.0 * lz4Ratio).toFixed(2)),
        multiplier: lz4Ratio,
        detail: `11.32 MB real corpus across 13 files (${corpus.overall.lz4_ratio_without_zeros}× excluding zero pages; matches 1.80× 4 KB lz4 CLI) · 13/13 CRC32 PASS`,
        sourceFile: 'real_data_report.json',
      },
      corpus_zstd: {
        title: '13-file real-data corpus with idle background Zstd-L3 compaction (--bg-zstd)',
        pill: `13-File Corpus · Zstd (${zstdRatio.toFixed(2)}×)`,
        devbMib: 16.0,
        zramMib: Number((16.0 * zstdRatio).toFixed(2)),
        multiplier: zstdRatio,
        detail: `Idle worker recompresses cold LZ4 slots via pre-warmed ZSTD_CCtx (${corpus.overall.zstd_ratio_without_zeros}× excluding zero pages) while skipping CoW-shared slots`,
        sourceFile: 'real_data_report.json',
      },
      camera_ctrl: {
        title: 'Already-compressed camera PNG/JPEG control frames (incompressible media)',
        pill: 'Camera JPEG Control (1.00×)',
        devbMib: 16.0,
        zramMib: 16.0,
        multiplier: 1.0,
        detail: 'Incompressible 4 KiB pages fall back directly to raw 4,096 B slots — 0% header expansion and honest 1.00× parity',
        sourceFile: 'real_data_report.json',
      },
    };

    return presets[workloadKey];
  }, [baseline, corpus, workloadKey]);

  const maxBarMib = 50;

  return (
    <div className="min-h-screen bg-[#f6f5f0] text-[#16181d]">
      {/* Top minimal navigation bar */}
      <header className="border-b border-[#dedbd2] bg-[#faf9f5]">
        <div className="mx-auto flex max-w-[940px] flex-wrap items-center justify-between gap-3 px-5 py-3.5">
          <div className="flex items-center gap-2.5">
            <span className="font-mono text-sm font-semibold tracking-tight text-[#111419]">
              dev-zram
            </span>
            <span className="text-[#c5c1b6]">/</span>
            <span className="text-xs text-[#575d68]">
              QNX OS 8.0 Compressed RAM Resource Manager
            </span>
          </div>
          <nav className="flex items-center gap-4 font-mono text-xs">
            <a
              href={codelabHref}
              className="font-medium text-[#16181d] underline decoration-[#b8b3a6] underline-offset-4 hover:decoration-[#16181d]"
            >
              14-Step QNX Codelab ↗
            </a>
            <a
              href="https://github.com/RajdeepG7000/dev-zram"
              target="_blank"
              rel="noreferrer"
              className="font-medium text-[#16181d] underline decoration-[#b8b3a6] underline-offset-4 hover:decoration-[#16181d]"
            >
              GitHub ↗
            </a>
          </nav>
        </div>
      </header>

      <main className="mx-auto max-w-[940px] px-5 py-8 sm:py-10">
        {/* Plain-language intro & what it is useful for */}
        <section className="mb-7">
          <h1 className="text-2xl font-bold tracking-tight text-[#111419] sm:text-[28px] sm:leading-[1.2]">
            Pack <span className="text-[#047857]">2.92×</span> more QNX logs &amp; telemetry into fixed RAM—with zero flash wear.
          </h1>
          <p className="mt-2.5 max-w-[75ch] text-[15px] leading-relaxed text-[#434954]">
            Cars, robots, and medical devices running QNX constantly record system logs, sensor
            data, and crash traces. Writing that stream nonstop to flash storage wears out the chip,
            while a normal RAM disk fills up quickly because embedded boards have small, fixed RAM
            budgets (and QNX 8.0 has no swap or demand paging).{' '}
            <strong className="font-semibold text-[#111419]">
              <code className="font-mono text-[14px]">dev-zram</code> gives QNX a compressed RAM
              drive
            </strong>{' '}
            (<code className="font-mono text-[13.5px] text-[#111419]">/dev/zram0</code> or mounted
            at <code className="font-mono text-[13.5px] text-[#111419]">/mnt/zram</code>) so
            devices can keep 2–3× more live data in memory and save flash for what matters.
          </p>

          <div className="mt-4 grid grid-cols-1 gap-3 sm:grid-cols-3">
            <div className="rounded-lg border border-[#dedbd2] bg-white p-3.5">
              <div className="text-[13px] font-semibold text-[#111419]">
                1. Stop wearing out flash
              </div>
              <p className="mt-1 text-xs leading-relaxed text-[#525866]">
                Keep continuous <code className="font-mono">slog2</code> logs and diagnostics in
                compressed RAM instead of burning through soldered eMMC chips (like the Linux MCUv1
                flash wearout in{' '}
                <a
                  href="https://api.nhtsa.gov/recalls/campaignNumber?campaignNumber=21V035"
                  target="_blank"
                  rel="noreferrer"
                  className="underline decoration-[#b8b3a6] underline-offset-2 hover:text-[#111419]"
                >
                  NHTSA Recall 21V-035
                </a>
                ).
              </p>
            </div>

            <div className="rounded-lg border border-[#dedbd2] bg-white p-3.5">
              <div className="text-[13px] font-semibold text-[#111419]">
                2. Black-box crash recorder
              </div>
              <p className="mt-1 text-xs leading-relaxed text-[#525866]">
                Record high-rate robot or vehicle telemetry in a RAM loop; the instant a collision
                or bug happens, freeze a snapshot (<code className="font-mono">/dev/zram0.snap</code>)
                in <strong>&lt; 50 µs</strong> while live recording keeps running.
              </p>
            </div>

            <div className="rounded-lg border border-[#dedbd2] bg-white p-3.5">
              <div className="text-[13px] font-semibold text-[#111419]">
                3. Isolated from the kernel
              </div>
              <p className="mt-1 text-xs leading-relaxed text-[#525866]">
                Runs as a normal QNX user-space process with <strong>0</strong> runtime{' '}
                <code className="font-mono">malloc()</code> calls. Even if force-killed (
                <code className="font-mono">SIGKILL</code>), it restarts in <strong>~22 ms</strong>{' '}
                without crashing the OS or real-time control loops.
              </p>
            </div>
          </div>
        </section>

        {/* CENTERPIECE 1: Interactive 4 KiB Slab & Copy-on-Write Simulator */}
        <section
          aria-label="Interactive 4 KiB Slab and Copy-on-Write Simulator"
          className="mb-9 overflow-hidden rounded-xl border border-[#232933] bg-[#111419] text-[#e7eaf0] shadow-[0_8px_28px_rgba(17,20,25,0.12)]"
        >
          {/* Simulator Controls Bar */}
          <div className="flex flex-wrap items-center justify-between gap-2.5 border-b border-[#222832] bg-[#161a21] px-4 py-3 sm:px-5">
            <div className="flex flex-wrap items-center gap-2">
              <button
                type="button"
                onClick={runCollisionScenario}
                className={`cursor-pointer rounded-md px-3 py-1.5 font-mono text-xs font-semibold transition ${
                  isAutoPlaying
                    ? 'border border-[#10b981] bg-[#0f2f24] text-[#6ee7b7] hover:bg-[#143d2f]'
                    : 'bg-[#10b981] text-[#06281b] hover:bg-[#34d399]'
                }`}
              >
                {isAutoPlaying ? '⏸ Pause Demo' : '▶ Play Guided Demo'}
              </button>
              <button
                type="button"
                onClick={() => {
                  clearTimers();
                  setIsAutoPlaying(false);
                  setActiveDemoStep(0);
                  writeBurst(8);
                }}
                className="cursor-pointer rounded-md border border-[#2f3744] bg-[#1d222b] px-2.5 py-1.5 font-mono text-xs text-[#e7eaf0] transition hover:border-[#495568] hover:bg-[#252c37]"
              >
                + Write 8 Pages
              </button>
              <button
                type="button"
                onClick={() => {
                  clearTimers();
                  setIsAutoPlaying(false);
                  setActiveDemoStep(0);
                  freezeSnapshot();
                }}
                className="cursor-pointer rounded-md border border-[#785316] bg-[#2a2012] px-2.5 py-1.5 font-mono text-xs text-[#fbbf24] transition hover:border-[#b47b1c] hover:bg-[#362815]"
              >
                Freeze Snapshot
              </button>
              <button
                type="button"
                onClick={() => {
                  clearTimers();
                  setIsAutoPlaying(false);
                  setActiveDemoStep(0);
                  triggerCowOverwrite();
                }}
                className="cursor-pointer rounded-md border border-[#2f3744] bg-[#1d222b] px-2.5 py-1.5 font-mono text-xs text-[#e7eaf0] transition hover:border-[#495568] hover:bg-[#252c37]"
              >
                Overwrite (CoW)
              </button>
              <button
                type="button"
                onClick={() => {
                  clearTimers();
                  setIsAutoPlaying(false);
                  setActiveDemoStep(0);
                  injectSigkill();
                }}
                className="cursor-pointer rounded-md border border-[#6e2727] bg-[#291517] px-2.5 py-1.5 font-mono text-xs text-[#fca5a5] transition hover:border-[#9e3838] hover:bg-[#361a1d]"
              >
                kill -9 Driver
              </button>
            </div>
            <button
              type="button"
              onClick={resetSim}
              className="cursor-pointer font-mono text-xs text-[#8b94a5] underline decoration-[#3c4554] underline-offset-4 hover:text-[#e7eaf0]"
            >
              Reset
            </button>
          </div>

          {/* 2-Core QNX Microkernel Live Isolation Strip */}
          <div className="grid grid-cols-1 gap-px border-b border-[#222832] bg-[#222832] sm:grid-cols-2">
            <div className="flex items-center justify-between bg-[#13171d] px-4 py-2.5 sm:px-5">
              <div className="flex items-center gap-2.5">
                <span className="rt-heartbeat inline-block h-2.5 w-2.5 rounded-full bg-[#10b981]" />
                <span className="font-mono text-xs font-medium text-[#e7eaf0]">
                  Core 1 · 500 Hz RT Control Loop
                </span>
              </div>
              <span className="font-mono text-[11px] text-[#10b981]">
                0 missed deadlines (mlockall)
              </span>
            </div>

            <div
              className={`flex items-center justify-between px-4 py-2.5 transition-colors sm:px-5 ${
                driverRestarting ? 'bg-[#311518]' : 'bg-[#13171d]'
              }`}
            >
              <div className="flex items-center gap-2.5">
                <span
                  className={`inline-block h-2.5 w-2.5 rounded-full ${
                    driverRestarting ? 'bg-[#ef4444]' : 'bg-[#10b981]'
                  }`}
                />
                <span className="font-mono text-xs font-medium text-[#e7eaf0]">
                  Core 0 · dev-zram Process
                </span>
              </div>
              <span
                className={`font-mono text-[11px] ${
                  driverRestarting ? 'font-semibold text-[#fca5a5]' : 'text-[#9aa3b2]'
                }`}
              >
                {driverRestarting
                  ? `SIGKILL → respawning (${crash.fault_injection.mean_restart_recovery_ms} ms)…`
                  : `PID ${currentPid} · malloc: 0`}
              </span>
            </div>
          </div>

          {/* Live Step Narration */}
          <div className="flex flex-wrap items-center justify-between gap-2 border-b border-[#1e242d] bg-[#0e1116] px-4 py-2.5 sm:px-5">
            <span className="font-mono text-[12.5px] leading-relaxed text-[#e7eaf0]">
              {statusLine}
            </span>
            {activeDemoStep > 0 && (
              <div className="flex items-center gap-1.5" aria-label={`Step ${activeDemoStep} of 4`}>
                {[1, 2, 3, 4].map((step) => (
                  <span
                    key={step}
                    className={`h-1.5 w-4 rounded-full transition-colors ${
                      step === activeDemoStep
                        ? 'bg-[#10b981]'
                        : step < activeDemoStep
                          ? 'bg-[#10b981]/45'
                          : 'bg-[#252c38]'
                    }`}
                  />
                ))}
              </div>
            )}
          </div>

          {/* 48-Page Visual 4 KiB Slab Matrix */}
          <div className="p-4 sm:p-5">
            <div className="mb-3 flex flex-wrap items-center justify-between gap-2 text-xs text-[#9aa3b2]">
              <span className="font-mono text-[11.5px] text-[#c7cfdc]">
                48 × 4 KiB Logical Pages (bar height = actual compressed bytes inside 4,096 B page)
              </span>
              <div className="flex flex-wrap items-center gap-3 font-mono text-[11px]">
                <span className="inline-flex items-center gap-1.5">
                  <span className="inline-block h-2.5 w-2.5 rounded-[2px] bg-[#10b981]" />
                  Live LZ4
                </span>
                <span className="inline-flex items-center gap-1.5">
                  <span className="inline-block h-2.5 w-2.5 rounded-[2px] border border-[#f59e0b] bg-[#10b981]/60" />
                  Snap shared (0 B copy)
                </span>
                <span className="inline-flex items-center gap-1.5">
                  <span className="inline-flex h-2.5 w-2.5 overflow-hidden rounded-[2px]">
                    <span className="w-1/2 bg-[#f59e0b]" />
                    <span className="w-1/2 bg-[#10b981]" />
                  </span>
                  CoW forked
                </span>
                <span className="inline-flex items-center gap-1.5">
                  <span className="inline-block h-2.5 w-2.5 rounded-[2px] border border-dashed border-[#5c6678]" />
                  0 B zero tag
                </span>
              </div>
            </div>

            <div className="grid grid-cols-6 gap-1.5 sm:grid-cols-8 md:grid-cols-12">
              {pages.map((p) => {
                const isSelected = p.index === selectedIdx;
                const isEmpty = p.kind === 'empty';
                const isZero = p.kind === 'zero';
                const hasSnap = p.snapSlabBytes !== null;
                const isSharedSnap = hasSnap && !isEmpty && p.snapGen === p.liveGen;
                const isCowForked = hasSnap && (isEmpty || p.snapGen !== p.liveGen);

                const livePct = isEmpty || isZero ? 0 : Math.max(12, Math.round((p.liveSlabBytes / PAGE_BYTES) * 100));
                const snapPct =
                  p.snapSlabBytes && p.snapSlabBytes > 0
                    ? Math.max(12, Math.round((p.snapSlabBytes / PAGE_BYTES) * 100))
                    : 0;

                return (
                  <button
                    key={p.index}
                    type="button"
                    onClick={() => setSelectedIdx(p.index)}
                    onMouseEnter={() => setSelectedIdx(p.index)}
                    title={`Page #${p.index} (${kindLabel(p.kind)})`}
                    className={`group relative flex h-12 cursor-pointer flex-col justify-end overflow-hidden rounded-[5px] transition ${
                      isEmpty && !hasSnap
                        ? 'border border-[#202631] bg-[#151920]'
                        : isZero && !isCowForked
                          ? 'border border-dashed border-[#495366] bg-[#151920]'
                          : isSharedSnap
                            ? 'border border-[#f59e0b]/85 bg-[#171c24]'
                            : isCowForked
                              ? 'border border-[#f59e0b]/70 bg-[#171c24]'
                              : 'border border-[#2b3442] bg-[#171c24]'
                    } ${isSelected ? 'ring-2 ring-[#e7eaf0] ring-offset-1 ring-offset-[#111419]' : ''}`}
                  >
                    {/* Page hex label */}
                    <span className="pointer-events-none absolute top-1 left-1.5 z-10 font-mono text-[9.5px] leading-none text-[#7b8496]">
                      {p.index.toString(16).toUpperCase().padStart(2, '0')}
                    </span>

                    {/* Shared snapshot pin dot */}
                    {isSharedSnap && (
                      <span
                        className="pointer-events-none absolute top-1 right-1.5 z-10 h-1.5 w-1.5 rounded-full bg-[#f59e0b]"
                        aria-hidden="true"
                      />
                    )}

                    {/* Zero-page tag */}
                    {isZero && !isCowForked && (
                      <span className="pointer-events-none mb-1.5 self-center font-mono text-[9.5px] font-medium text-[#8e98ab]">
                        0B
                      </span>
                    )}

                    {/* Bar fill: split amber+emerald when CoW-forked, single proportional bar otherwise */}
                    {isCowForked ? (
                      <div className="flex h-full w-full items-end gap-[2px] px-[3px] pb-[3px]">
                        <div
                          style={{ height: `${Math.min(82, snapPct)}%` }}
                          className="w-1/2 rounded-[2px] bg-[#f59e0b] transition-all duration-300"
                        />
                        <div
                          style={{ height: `${Math.min(82, livePct)}%` }}
                          className="w-1/2 rounded-[2px] bg-[#10b981] transition-all duration-300"
                        />
                      </div>
                    ) : (
                      livePct > 0 && (
                        <div className=" flex h-full w-full items-end px-[3px] pb-[3px]">
                          <div
                            style={{ height: `${Math.min(82, livePct)}%` }}
                            className={`w-full rounded-[2px] transition-all duration-300 ${
                              p.kind === 'jpeg' ? 'bg-[#647084]' : 'bg-[#10b981]'
                            }`}
                          />
                        </div>
                      )
                    )}
                  </button>
                );
              })}
            </div>

            {/* Selected Cell 1-Line Inspector + Live Slab Density Meter */}
            <div className="mt-4 grid grid-cols-1 gap-3 rounded-lg border border-[#222832] bg-[#151921] p-3.5 sm:grid-cols-12 sm:items-center">
              <div className="sm:col-span-7">
                <div className="font-mono text-[11px] text-[#8b94a5]">
                  Selected Page #{selectedPage.index.toString().padStart(2, '0')} (offset 0x
                  {(selectedPage.index * PAGE_BYTES).toString(16).toUpperCase().padStart(5, '0')})
                </div>
                <div className="mt-0.5 text-xs text-[#e7eaf0]">
                  {selectedPage.kind === 'empty' && selectedPage.snapSlabBytes === null ? (
                    <span>Unallocated 4,096 B page — 0 slab bytes used.</span>
                  ) : selectedPage.snapSlabBytes !== null &&
                    selectedPage.snapGen !== selectedPage.liveGen ? (
                    <span>
                      <strong className="text-[#fbbf24]">CoW Forked:</strong>{' '}
                      <code>/dev/zram0.snap</code> preserves pre-overwrite slot (
                      <span className="font-mono text-[#fbbf24]">
                        {selectedPage.snapSlabBytes} B
                      </span>
                      ) while <code>/dev/zram0</code> holds new live slot (
                      <span className="font-mono text-[#34d399]">
                        {selectedPage.liveSlabBytes} B
                      </span>
                      ).
                    </span>
                  ) : selectedPage.snapSlabBytes !== null ? (
                    <span>
                      <strong className="text-[#fbbf24]">Snapshot Shared (ref=2):</strong>{' '}
                      {kindLabel(selectedPage.kind)} —{' '}
                      <span className="font-mono">4,096 B → {selectedPage.liveSlabBytes} B</span>{' '}
                      shared by live &amp; <code>.snap</code> (0 B copied).
                    </span>
                  ) : (
                    <span>
                      <strong>{kindLabel(selectedPage.kind)}</strong> —{' '}
                      <span className="font-mono text-[#34d399]">
                        4,096 B → {selectedPage.liveSlabBytes} B
                      </span>{' '}
                      slab slot (saves{' '}
                      <span className="font-mono">
                        {(PAGE_BYTES - selectedPage.liveSlabBytes).toLocaleString()} B
                      </span>
                      ).
                    </span>
                  )}
                </div>
              </div>

              <div className="border-t border-[#232a35] pt-2.5 sm:col-span-5 sm:border-t-0 sm:border-l sm:pl-4 sm:pt-0">
                <div className="flex items-baseline justify-between font-mono text-xs">
                  <span className="text-[#9aa3b2]">Slab RAM vs Logical</span>
                  <span className="font-semibold text-[#34d399]">
                    {(stats.physicalSlabBytes / 1024).toFixed(1)} KiB /{' '}
                    {(stats.logicalLiveBytes / 1024).toFixed(0)} KiB
                    {stats.liveRatio > 0 ? ` (${stats.liveRatio.toFixed(2)}×)` : ''}
                  </span>
                </div>
                <div className="mt-1.5 h-2 w-full overflow-hidden rounded-full bg-[#232a35]">
                  <div
                    style={{
                      width: `${
                        stats.logicalLiveBytes > 0
                          ? Math.min(
                              100,
                              Math.max(4, (stats.physicalSlabBytes / stats.logicalLiveBytes) * 100)
                            )
                          : 0
                      }%`,
                    }}
                    className="h-full rounded-full bg-[#10b981] transition-all duration-300"
                  />
                </div>
                <div className="mt-1 flex justify-between font-mono text-[10.5px] text-[#7b8496]">
                  <span>{stats.sharedSnapPages} shared · {stats.cowForkedPages} CoW forked</span>
                  <span>0 malloc()</span>
                </div>
              </div>
            </div>
          </div>
        </section>

        {/* CENTERPIECE 2: Same 16 MiB Reserved RAM — Stock devb-ram vs dev-zram */}
        <section
          aria-label="16 MiB Reserved RAM Comparison"
          className="mb-8 rounded-xl border border-[#dedbd2] bg-white p-5 shadow-[0_1px_3px_rgba(0,0,0,0.03)] sm:p-6"
        >
          <div className="flex flex-wrap items-baseline justify-between gap-2">
            <h2 className="text-lg font-bold tracking-tight text-[#111419]">
              Same 16 MiB Reserved RAM: Stock <code className="font-mono text-[16px]">devb-ram</code> vs{' '}
              <code className="font-mono text-[16px]">dev-zram</code>
            </h2>
            <span className="font-mono text-xs text-[#636a78]">
              Measured on QNX 8.0 QEMU + KVM
            </span>
          </div>

          <p className="mt-1 text-sm text-[#525866]">
            Both drivers reserve and prefault 16.0 MiB upfront. Toggle real workloads measured on QNX
            OS 8.0 to compare how much data fits before <code className="font-mono">ENOSPC</code>:
          </p>

          {/* Workload switcher pills */}
          <div className="mt-4 flex flex-wrap gap-1.5">
            {(
              [
                'slog2',
                'mixed',
                'corpus_lz4',
                'corpus_zstd',
                'camera_ctrl',
              ] as const
            ).map((key) => {
              const labels: Record<WorkloadKey, string> = {
                slog2: 'Live QNX slog2 · 2.92×',
                mixed: 'Mixed Logs + ELF · 1.70×',
                corpus_lz4: '13-File Corpus (LZ4) · 1.81×',
                corpus_zstd: '13-File Corpus (Zstd) · 2.33×',
                camera_ctrl: 'Camera JPEG · 1.00× Control',
              };
              const active = workloadKey === key;
              return (
                <button
                  key={key}
                  type="button"
                  onClick={() => setWorkloadKey(key)}
                  className={`cursor-pointer rounded-md px-3 py-1.5 font-mono text-xs font-medium transition ${
                    active
                      ? 'bg-[#111419] text-white'
                      : 'border border-[#dedbd2] bg-[#f8f7f3] text-[#454b57] hover:bg-[#efede6]'
                  }`}
                >
                  {labels[key]}
                </button>
              );
            })}
          </div>

          {/* Animated proportional bar chart */}
          <div className="mt-5 space-y-4">
            <div>
              <div className="mb-1.5 flex items-baseline justify-between text-xs">
                <span className="font-mono font-medium text-[#4a505b]">
                  Stock QNX devb-ram (/dev/hd1, uncompressed)
                </span>
                <span className="font-mono font-semibold text-[#4a505b]">
                  {benchmarkComparison.devbMib.toFixed(2)} MiB stored
                </span>
              </div>
              <div className="h-7 w-full overflow-hidden rounded-md bg-[#efede6]">
                <div
                  style={{ width: `${(benchmarkComparison.devbMib / maxBarMib) * 100}%` }}
                  className="flex h-full items-center justify-end rounded-md bg-[#9ca3af] pr-2.5 font-mono text-[11px] font-semibold text-[#111419] transition-all duration-300"
                >
                  1.00×
                </div>
              </div>
            </div>

            <div>
              <div className="mb-1.5 flex items-baseline justify-between text-xs">
                <span className="font-mono font-semibold text-[#111419]">
                  dev-zram (/dev/zram0, zero-malloc slab arena)
                </span>
                <span className="font-mono font-bold text-[#047857]">
                  {benchmarkComparison.zramMib.toFixed(2)} MiB stored ({benchmarkComparison.multiplier.toFixed(2)}×)
                </span>
              </div>
              <div className="h-7 w-full overflow-hidden rounded-md bg-[#efede6]">
                <div
                  style={{ width: `${(benchmarkComparison.zramMib / maxBarMib) * 100}%` }}
                  className={`flex h-full items-center justify-end rounded-md pr-2.5 font-mono text-[11px] font-semibold text-white transition-all duration-300 ${
                    benchmarkComparison.multiplier > 1.05 ? 'bg-[#059669]' : 'bg-[#6b7280]'
                  }`}
                >
                  {benchmarkComparison.multiplier.toFixed(2)}×
                </div>
              </div>
            </div>
          </div>

          <div className="mt-4 flex flex-wrap items-center justify-between gap-2 border-t border-[#ece9e0] pt-3 text-xs text-[#575d68]">
            <span>{benchmarkComparison.detail}</span>
            <a
              href={`https://github.com/RajdeepG7000/dev-zram/blob/main/examples/real_qnx8_qemu/${benchmarkComparison.sourceFile}`}
              target="_blank"
              rel="noreferrer"
              className="font-mono text-[#111419] underline decoration-[#b8b3a6] underline-offset-4 hover:decoration-[#111419]"
            >
              {benchmarkComparison.sourceFile} ↗
            </a>
          </div>
        </section>

        {/* Compact 4-Metric Measured Proof Footer */}
        <section className="grid grid-cols-2 gap-3 sm:grid-cols-4">
          <div className="rounded-lg border border-[#dedbd2] bg-[#faf9f5] p-3.5">
            <div className="font-mono text-xl font-bold text-[#111419]">22.26 ms</div>
            <div className="mt-0.5 text-xs text-[#525866]">
              Mean recovery across 2× <code className="font-mono">SIGKILL</code> (3 PIDs, 0 kernel panics)
            </div>
          </div>
          <div className="rounded-lg border border-[#dedbd2] bg-[#faf9f5] p-3.5">
            <div className="font-mono text-xl font-bold text-[#111419]">&lt; 50 µs</div>
            <div className="mt-0.5 text-xs text-[#525866]">
              Worst-case CoW snapshot latency (1–46 µs under 162k-write load)
            </div>
          </div>
          <div className="rounded-lg border border-[#dedbd2] bg-[#faf9f5] p-3.5">
            <div className="font-mono text-xl font-bold text-[#111419]">+8.90 µs</div>
            <div className="mt-0.5 text-xs text-[#525866]">
              Core-1 500 Hz <code className="font-mono">p99</code> jitter delta under heavy Core-0 I/O
            </div>
          </div>
          <div className="rounded-lg border border-[#dedbd2] bg-[#faf9f5] p-3.5">
            <div className="font-mono text-xl font-bold text-[#111419]">0 calls</div>
            <div className="mt-0.5 text-xs text-[#525866]">
              Runtime <code className="font-mono">malloc()</code>/<code className="font-mono">free()</code> across 50,000-op churn
            </div>
          </div>
        </section>

        <footer className="mt-8 flex flex-wrap items-center justify-between gap-3 border-t border-[#dedbd2] pt-4 font-mono text-xs text-[#636a78]">
          <span>Rajdeep Gadgil · QNX OS 8.0 (qcc 12.2.0 · x86_64 &amp; aarch64le) · MIT License</span>
          <div className="flex items-center gap-4">
            <a
              href={codelabHref}
              className="text-[#16181d] underline decoration-[#b8b3a6] underline-offset-4"
            >
              Codelab
            </a>
            <a
              href="https://github.com/RajdeepG7000/dev-zram/tree/main/examples/real_qnx8_qemu"
              target="_blank"
              rel="noreferrer"
              className="text-[#16181d] underline decoration-[#b8b3a6] underline-offset-4"
            >
              Raw QEMU Proofs
            </a>
          </div>
        </footer>
      </main>
    </div>
  );
}

export default App;
