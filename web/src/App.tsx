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
/** Exact 12 slab size classes matching src/zram_store.c:k_size_classes */
const SLAB_CLASSES = [128, 256, 384, 512, 768, 1024, 1536, 2048, 2560, 3072, 3584, 4096] as const;
const FALLBACK_MEASURED_PIDS = [1228822, 1658904, 2121752] as const;

type PayloadKind = 'empty' | 'zero' | 'slog2' | 'trace' | 'elf' | 'jpeg';

interface SimPage {
  index: number;
  kind: PayloadKind;
  liveSlabBytes: number;
  /** Non-null when `/dev/zram0.snap` holds a reference to this page */
  snapSlabBytes: number | null;
  /** True when live & snapshot share the exact same physical slab slot (ref=2, 0 B copy) */
  snapShared: boolean;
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

function PlayIcon() {
  return (
    <svg viewBox="0 0 12 12" className="h-3 w-3 shrink-0 fill-current" aria-hidden="true">
      <path d="M2.5 1.75v8.5L10 6 2.5 1.75z" />
    </svg>
  );
}

function PauseIcon() {
  return (
    <svg viewBox="0 0 12 12" className="h-3 w-3 shrink-0 fill-current" aria-hidden="true">
      <rect x="2.2" y="1.8" width="2.7" height="8.4" rx="0.6" />
      <rect x="7.1" y="1.8" width="2.7" height="8.4" rx="0.6" />
    </svg>
  );
}

function buildInitialPages(): SimPage[] {
  const pages: SimPage[] = Array.from({ length: GRID_PAGES }, (_, index) => ({
    index,
    kind: 'empty',
    liveSlabBytes: 0,
    snapSlabBytes: null,
    snapShared: false,
  }));

  // Seed 24 active pages: 4 CoW-forked (snap + new live), 6 shared snapshot (ref=2), 14 live-only
  for (let i = 0; i < 24; i++) {
    const prof = PAYLOAD_PROFILES[i % PAYLOAD_PROFILES.length];
    const slab = prof.kind === 'zero' ? 0 : snapToSlabClass(prof.rawBytes);
    if (i < 4) {
      const nextProf = PAYLOAD_PROFILES[(i + 2) % (PAYLOAD_PROFILES.length - 1)];
      const liveSlab = nextProf.kind === 'zero' ? 512 : snapToSlabClass(nextProf.rawBytes);
      pages[i] = {
        index: i,
        kind: nextProf.kind === 'zero' ? 'slog2' : nextProf.kind,
        liveSlabBytes: liveSlab,
        snapSlabBytes: slab === 0 ? 768 : slab,
        snapShared: false,
      };
    } else if (i < 10) {
      pages[i] = {
        index: i,
        kind: prof.kind,
        liveSlabBytes: slab,
        snapSlabBytes: slab,
        snapShared: true,
      };
    } else {
      pages[i] = {
        index: i,
        kind: prof.kind,
        liveSlabBytes: slab,
        snapSlabBytes: null,
        snapShared: false,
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
    snapSlabBytes: null,
    snapShared: false,
  }));
}

type WorkloadKey = 'slog2' | 'mixed' | 'corpus_lz4' | 'corpus_zstd' | 'camera_ctrl';

const WORKLOAD_KEYS: readonly WorkloadKey[] = [
  'slog2',
  'mixed',
  'corpus_lz4',
  'corpus_zstd',
  'camera_ctrl',
] as const;

const DEMO_PHASE_DELAYS_MS = [300, 1900, 4300, 6300, 6400, 2100] as const;

export function App() {
  const baseline = useMemo(() => parseBaselineVsDevbRamReport(baselineRaw).report, []);
  const crash = useMemo(() => parseCrashIsolationReport(crashRaw).report, []);
  const corpus = useMemo(() => parseRealDataReport(realCorpusRaw).report, []);

  const measuredPids = useMemo(
    () =>
      crash.fault_injection.daemon_pids.length > 0
        ? crash.fault_injection.daemon_pids
        : [...FALLBACK_MEASURED_PIDS],
    [crash]
  );

  const [pages, setPages] = useState<SimPage[]>(() => buildInitialPages());
  const [selectedIdx, setSelectedIdx] = useState<number>(0);
  const [pidIndex, setPidIndex] = useState<number>(0);
  const [driverRestarting, setDriverRestarting] = useState<boolean>(false);
  const [killedPid, setKilledPid] = useState<number>(() => measuredPids[0]);
  const [statusLine, setStatusLine] = useState<string>(
    'Ready — click any 4 KiB page below to inspect its slab slot, or press Play Guided Demo to step through collision & SIGKILL recovery.'
  );
  const [isAutoPlaying, setIsAutoPlaying] = useState<boolean>(false);
  const [isDemoPaused, setIsDemoPaused] = useState<boolean>(false);
  const [activeDemoStep, setActiveDemoStep] = useState<number>(0);
  const [workloadKey, setWorkloadKey] = useState<WorkloadKey>('slog2');

  const pagesRef = useRef<SimPage[]>(pages);
  const writeCursorRef = useRef<number>(24);
  const snapGenRef = useRef<number>(1);
  const pidIndexRef = useRef<number>(0);
  const restartingRef = useRef<boolean>(false);
  const timersRef = useRef<number[]>([]);
  const demoPhaseIdxRef = useRef<number>(0);
  const phaseDeadlineRef = useRef<number>(0);
  const phaseRemainingMsRef = useRef<number>(0);
  const statusBeforePauseRef = useRef<string>('');

  const commitPages = (next: SimPage[]) => {
    pagesRef.current = next;
    setPages(next);
  };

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

  // Write pages at the rolling cursor with stride 1 across all 8 profiles (all 5 active payload kinds)
  const writeBurst = (count = 8, customNote?: string) => {
    const start = writeCursorRef.current % GRID_PAGES;
    const genSeed = snapGenRef.current;
    writeCursorRef.current = (start + count) % GRID_PAGES;

    const next = [...pagesRef.current];
    for (let k = 0; k < count; k++) {
      const idx = (start + k) % GRID_PAGES;
      const prof = PAYLOAD_PROFILES[(idx + genSeed) % PAYLOAD_PROFILES.length];
      const newSlab = prof.kind === 'zero' ? 0 : snapToSlabClass(prof.rawBytes);
      const cur = next[idx];
      next[idx] = {
        index: idx,
        kind: prof.kind,
        liveSlabBytes: newSlab,
        // If this page was in `/dev/zram0.snap`, Copy-on-Write keeps snapSlabBytes intact & unshares it!
        snapSlabBytes: cur.snapSlabBytes,
        snapShared: false,
      };
    }
    commitPages(next);

    setStatusLine(
      customNote ??
        `Wrote ${count} × 4 KiB pages into /dev/zram0 via stack LZ4 — 0 runtime malloc() calls.`
    );
  };

  // O(N) refcount bump: freeze all live pages into /dev/zram0.snap (0 bytes copied!)
  const freezeSnapshot = (customNote?: string) => {
    snapGenRef.current += 1;
    const nextGen = snapGenRef.current;
    const next = pagesRef.current.map((p) =>
      p.kind === 'empty'
        ? { ...p, snapSlabBytes: null, snapShared: false }
        : {
            ...p,
            snapSlabBytes: p.liveSlabBytes,
            snapShared: true,
          }
    );
    commitPages(next);
    setStatusLine(
      customNote ??
        `DCMD_ZRAM_SNAPSHOT Gen #${nextGen} frozen in 15 µs — O(N) refcount bump, 0 bytes copied.`
    );
  };

  // Overwrite up to 6 currently-shared snapshot pages to trigger visible Copy-on-Write forks
  const triggerCowOverwrite = (customNote?: string) => {
    const next = [...pagesRef.current];
    let forked = 0;
    let firstForked = -1;

    const forkSharedSlot = (i: number) => {
      const p = next[i];
      const altProf = PAYLOAD_PROFILES[(i + 2) % (PAYLOAD_PROFILES.length - 1)];
      const altKind = altProf.kind === 'zero' ? 'slog2' : altProf.kind;
      const altSlab = altProf.kind === 'zero' ? 768 : snapToSlabClass(altProf.rawBytes);
      next[i] = {
        ...p,
        kind: altKind,
        liveSlabBytes: altSlab,
        snapShared: false,
      };
      if (firstForked === -1) firstForked = i;
      forked++;
    };

    // Prefer non-zero shared compressed slots first so split amber+emerald bars are bold & immediate
    for (let i = 0; i < next.length && forked < 6; i++) {
      const p = next[i];
      if (p.snapSlabBytes !== null && p.snapSlabBytes > 0 && p.snapShared) {
        forkSharedSlot(i);
      }
    }
    // If fewer than 6 non-zero shared slots exist, fork remaining zero-page shared slots too
    for (let i = 0; i < next.length && forked < 6; i++) {
      const p = next[i];
      if (p.snapSlabBytes !== null && p.snapShared) {
        forkSharedSlot(i);
      }
    }

    // If the user clicked Overwrite (CoW) before taking a snapshot, freeze & fork up to 6 active pages
    if (forked === 0) {
      for (let i = 0; i < next.length && forked < 6; i++) {
        if (next[i].kind !== 'empty') {
          const origSlab = next[i].liveSlabBytes === 0 ? 512 : next[i].liveSlabBytes;
          next[i] = {
            ...next[i],
            kind: 'trace',
            liveSlabBytes: 1536,
            snapSlabBytes: origSlab,
            snapShared: false,
          };
          if (firstForked === -1) firstForked = i;
          forked++;
        }
      }
    }

    commitPages(next);
    if (firstForked >= 0) {
      setSelectedIdx(firstForked);
    }
    setStatusLine(
      customNote ??
        'Copy-on-Write fault: /dev/zram0 allocated fresh slab slots (green) while /dev/zram0.snap kept pre-collision bytes (amber).'
    );
  };

  // Phase 1 of SIGKILL: tear down user-space process arena while Core-1 500 Hz stays green
  const startSigkillTeardown = (isGuidedStep: boolean) => {
    restartingRef.current = true;
    const oldPid = measuredPids[pidIndexRef.current % measuredPids.length];
    setKilledPid(oldPid);
    setDriverRestarting(true);
    commitPages(buildBlankPages());
    setSelectedIdx(0);
    setStatusLine(
      isGuidedStep
        ? `Step 4/4 · SIGKILL terminated dev-zram (PID ${oldPid}) — Core-1 500 Hz RT loop keeps running with 0 missed deadlines…`
        : `SIGKILL terminated dev-zram (PID ${oldPid}) — procnto respawning driver while Core-1 500 Hz loop runs uninterrupted…`
    );
  };

  // Phase 2 of SIGKILL: respawn fresh dev-zram PID with 12 newly compressed pages
  const completeSigkillRespawn = (isGuidedStep: boolean) => {
    restartingRef.current = false;
    setDriverRestarting(false);
    pidIndexRef.current += 1;
    setPidIndex(pidIndexRef.current);
    const newPid = measuredPids[pidIndexRef.current % measuredPids.length];

    writeCursorRef.current = 12;
    const fresh = buildBlankPages();
    for (let i = 0; i < 12; i++) {
      const prof = PAYLOAD_PROFILES[i % PAYLOAD_PROFILES.length];
      fresh[i] = {
        index: i,
        kind: prof.kind,
        liveSlabBytes: prof.kind === 'zero' ? 0 : snapToSlabClass(prof.rawBytes),
        snapSlabBytes: null,
        snapShared: false,
      };
    }
    commitPages(fresh);
    setSelectedIdx(0);
    setStatusLine(
      isGuidedStep
        ? `Step 4/4 · Survived SIGKILL: new PID ${newPid} respawned in ${crash.fault_injection.mean_restart_recovery_ms} ms and resumed fresh writes — Core-1 500 Hz missed 0 deadlines.`
        : `Survived SIGKILL: new dev-zram PID ${newPid} respawned in ${crash.fault_injection.mean_restart_recovery_ms} ms (measured on QNX 8.0) and resumed writes — Core-1 missed 0 deadlines.`
    );
  };

  // Manual `kill -9 <dev-zram>` injection with strict in-flight restart guard
  const injectSigkill = (flashDurationMs = 1700) => {
    if (restartingRef.current) return;
    startSigkillTeardown(false);
    const t = window.setTimeout(() => {
      completeSigkillRespawn(false);
    }, flashDurationMs);
    timersRef.current.push(t);
  };

  const cancelDemoAndRestartState = () => {
    clearTimers();
    setIsAutoPlaying(false);
    setIsDemoPaused(false);
    setActiveDemoStep(0);
    demoPhaseIdxRef.current = 0;
    phaseRemainingMsRef.current = 0;
    restartingRef.current = false;
    setDriverRestarting(false);
  };

  const resetSim = () => {
    cancelDemoAndRestartState();
    pidIndexRef.current = 0;
    setPidIndex(0);
    setKilledPid(measuredPids[0]);
    writeCursorRef.current = 24;
    snapGenRef.current = 1;
    commitPages(buildInitialPages());
    setSelectedIdx(0);
    setStatusLine('Reset to initial 24-page mixed QNX telemetry + CoW snapshot state.');
  };

  const scheduleDemoPhase = (phaseIdx: number, delayMs: number) => {
    demoPhaseIdxRef.current = phaseIdx;
    phaseDeadlineRef.current = Date.now() + delayMs;
    const t = window.setTimeout(() => {
      if (phaseIdx === 0) {
        writeBurst(
          12,
          'Step 1/4 · Core-1 500 Hz loop streams 4 KiB slog2, trace, ELF & zero pages into /dev/zram0 — 12 static slab classes.'
        );
        scheduleDemoPhase(1, DEMO_PHASE_DELAYS_MS[1]);
      } else if (phaseIdx === 1) {
        writeBurst(
          10,
          'Step 1/4 · 22 × 4 KiB pages buffered in RAM (0 B flash wear, 0 runtime malloc() calls).'
        );
        scheduleDemoPhase(2, DEMO_PHASE_DELAYS_MS[2]);
      } else if (phaseIdx === 2) {
        setActiveDemoStep(2);
        freezeSnapshot(
          'Step 2/4 · Collision at t=3.99s! DCMD_ZRAM_SNAPSHOT freezes /dev/zram0.snap in 15 µs — O(N) refcount bump, 0 bytes copied.'
        );
        scheduleDemoPhase(3, DEMO_PHASE_DELAYS_MS[3]);
      } else if (phaseIdx === 3) {
        setActiveDemoStep(3);
        triggerCowOverwrite(
          'Step 3/4 · Post-collision writes fork Copy-on-Write slots (green) while /dev/zram0.snap preserves pre-collision bytes (amber).'
        );
        scheduleDemoPhase(4, DEMO_PHASE_DELAYS_MS[4]);
      } else if (phaseIdx === 4) {
        setActiveDemoStep(4);
        startSigkillTeardown(true);
        scheduleDemoPhase(5, DEMO_PHASE_DELAYS_MS[5]);
      } else if (phaseIdx === 5) {
        completeSigkillRespawn(true);
        setIsAutoPlaying(false);
        setIsDemoPaused(false);
        demoPhaseIdxRef.current = 0;
        phaseRemainingMsRef.current = 0;
      }
    }, delayMs);
    timersRef.current.push(t);
  };

  const runCollisionScenario = () => {
    // 1. Pause cleanly in-place (preserving SIGKILL teardown overlay if paused mid-Step 4)
    if (isAutoPlaying) {
      const remaining = Math.max(250, phaseDeadlineRef.current - Date.now());
      clearTimers();
      phaseRemainingMsRef.current = remaining;
      setIsAutoPlaying(false);
      setIsDemoPaused(true);
      setStatusLine((prev) => {
        statusBeforePauseRef.current = prev;
        return `${prev} (Paused — click Resume Demo to continue.)`;
      });
      return;
    }

    // 2. Resume exact pending phase from where the user paused
    if (isDemoPaused) {
      clearTimers();
      setIsDemoPaused(false);
      setIsAutoPlaying(true);
      if (statusBeforePauseRef.current) {
        setStatusLine(statusBeforePauseRef.current);
      }
      const nextPhase = demoPhaseIdxRef.current;
      const delay = Math.max(250, phaseRemainingMsRef.current || DEMO_PHASE_DELAYS_MS[nextPhase] || 500);
      scheduleDemoPhase(nextPhase, delay);
      return;
    }

    // 3. Start fresh Guided Demo from Step 1
    clearTimers();
    setIsDemoPaused(false);
    setIsAutoPlaying(true);
    setActiveDemoStep(1);
    restartingRef.current = false;
    setDriverRestarting(false);
    commitPages(buildBlankPages());
    writeCursorRef.current = 0;
    setSelectedIdx(0);
    setStatusLine(
      'Step 1/4 · Core-1 500 Hz control loop streams 4 KiB telemetry & slog2 pages into /dev/zram0 (stack LZ4, 0 malloc calls)…'
    );
    scheduleDemoPhase(0, DEMO_PHASE_DELAYS_MS[0]);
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
        if (hasLive && p.snapShared) {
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
    const liveRatio =
      physicalSlabBytes > 0 && logicalLiveBytes > 0 ? logicalLiveBytes / physicalSlabBytes : 0;

    return {
      activePages,
      sharedSnapPages,
      cowForkedPages,
      logicalLiveBytes,
      physicalSlabBytes,
      liveRatio,
    };
  }, [pages]);

  const selectedPage = pages[selectedIdx] ?? pages[0];
  const currentPid = measuredPids[pidIndex % measuredPids.length];

  // Real QNX 8.0 QEMU 16 MiB comparison presets (single source of truth for pills + bars)
  const comparisonPresets = useMemo(() => {
    const slog = baseline.workloads.qnx_slog2;
    const mixed = baseline.workloads.qnx_mixed_telemetry_elf;
    const lz4Ratio = corpus.overall.lz4_ratio_with_zeros;
    const zstdRatio = corpus.overall.zstd_ratio_with_zeros;

    const presets: Record<
      WorkloadKey,
      {
        title: string;
        pill: string;
        basisBadge: string;
        unitLabel: string;
        devbMib: number;
        zramMib: number;
        multiplier: number;
        detail: string;
        sourceFile: string;
      }
    > = {
      slog2: {
        title: 'Live QNX 8.0 slog2info structured system logs',
        pill: `Live QNX slog2 · ${slog.capacity_in_16mib_ram.capacity_multiplier.toFixed(2)}×`,
        basisBadge: 'ENOSPC-measured in 16.0 MiB RAM',
        unitLabel: 'stored',
        devbMib: slog.capacity_in_16mib_ram.devb_ram_logical_mib,
        zramMib: slog.capacity_in_16mib_ram.dev_zram_logical_mib,
        multiplier: slog.capacity_in_16mib_ram.capacity_multiplier,
        detail: `ENOSPC-measured · Write: ${slog.throughput_8mib.dev_zram.write_mb_s} vs ${slog.throughput_8mib.devb_ram.write_mb_s} MB/s (+${slog.throughput_8mib.write_throughput_delta_pct}%) · Read: ${slog.throughput_8mib.dev_zram.read_mb_s} MB/s (${slog.throughput_8mib.read_throughput_delta_pct}%) · CRC32 verified`,
        sourceFile: 'baseline_vs_devbram_report.json',
      },
      mixed: {
        title: 'Mixed live QNX slog2 + decoded kernel trace + procnto-smp-instr ELF',
        pill: `Mixed Logs + ELF · ${mixed.capacity_in_16mib_ram.capacity_multiplier.toFixed(2)}×`,
        basisBadge: 'ENOSPC-measured in 16.0 MiB RAM',
        unitLabel: 'stored',
        devbMib: mixed.capacity_in_16mib_ram.devb_ram_logical_mib,
        zramMib: mixed.capacity_in_16mib_ram.dev_zram_logical_mib,
        multiplier: mixed.capacity_in_16mib_ram.capacity_multiplier,
        detail: `ENOSPC-measured · Write: ${mixed.throughput_8mib.dev_zram.write_mb_s} vs ${mixed.throughput_8mib.devb_ram.write_mb_s} MB/s (${mixed.throughput_8mib.write_throughput_delta_pct}%) · Read: ${mixed.throughput_8mib.dev_zram.read_mb_s} MB/s (${mixed.throughput_8mib.read_throughput_delta_pct}%) · CRC32 verified`,
        sourceFile: 'baseline_vs_devbram_report.json',
      },
      corpus_lz4: {
        title: '13-file real-data corpus (QNX logs, .kev traces, dumper core, CAN, LeRobot)',
        pill: `13-File Corpus (LZ4) · ${lz4Ratio.toFixed(2)}×`,
        basisBadge: 'Projected from 13-file corpus ratio',
        unitLabel: 'projected',
        devbMib: 16.0,
        zramMib: Number((16.0 * lz4Ratio).toFixed(2)),
        multiplier: lz4Ratio,
        detail: `Projected from 11.32 MB 13-file corpus (${corpus.overall.lz4_ratio_without_zeros}× excl. zero pages; matches 1.80× 4 KB lz4 CLI) · 13/13 CRC32 PASS`,
        sourceFile: 'real_data_report.json',
      },
      corpus_zstd: {
        title: '13-file real-data corpus with idle background Zstd compaction (--bg-zstd)',
        pill: `13-File Corpus (Zstd) · ${zstdRatio.toFixed(2)}×`,
        basisBadge: 'Projected from 13-file corpus ratio',
        unitLabel: 'projected',
        devbMib: 16.0,
        zramMib: Number((16.0 * zstdRatio).toFixed(2)),
        multiplier: zstdRatio,
        detail: `Projected from 13-file corpus · Idle Prio-8 worker recompresses cold LZ4 slots via pre-warmed ZSTD_CCtx (${corpus.overall.zstd_ratio_without_zeros}× excl. zero pages), skipping CoW-shared slots`,
        sourceFile: 'real_data_report.json',
      },
      camera_ctrl: {
        title: 'Already-compressed camera PNG/JPEG control frames (incompressible media)',
        pill: 'Camera JPEG · 1.00× Control',
        basisBadge: 'Projected from 13-file corpus control',
        unitLabel: 'parity',
        devbMib: 16.0,
        zramMib: 16.0,
        multiplier: 1.0,
        detail: 'Incompressible 4 KiB pages fall back directly to raw 4,096 B slots — 0% header expansion and honest 1.00× parity',
        sourceFile: 'real_data_report.json',
      },
    };

    return presets;
  }, [baseline, corpus]);

  const benchmarkComparison = comparisonPresets[workloadKey];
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
                  href="https://www.nhtsa.gov/recalls?nhtsaId=21V035"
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
          <div className="flex flex-wrap items-center gap-1.5 border-b border-[#222832] bg-[#161a21] px-4 py-3 sm:gap-2 sm:px-5">
            <button
              type="button"
              onClick={runCollisionScenario}
              className={`inline-flex cursor-pointer items-center gap-1.5 rounded-md px-2.5 py-1.5 font-mono text-xs font-semibold transition sm:px-3 ${
                isAutoPlaying
                  ? 'border border-[#10b981] bg-[#0f2f24] text-[#6ee7b7] hover:bg-[#143d2f]'
                  : 'bg-[#10b981] text-[#06281b] hover:bg-[#34d399]'
              }`}
            >
              {isAutoPlaying ? (
                <>
                  <PauseIcon />
                  <span>Pause Demo</span>
                </>
              ) : (
                <>
                  <PlayIcon />
                  <span>{isDemoPaused ? 'Resume Demo' : 'Play Guided Demo'}</span>
                </>
              )}
            </button>
            <button
              type="button"
              onClick={() => {
                cancelDemoAndRestartState();
                writeBurst(8);
              }}
              className="cursor-pointer rounded-md border border-[#2f3744] bg-[#1d222b] px-2 py-1.5 font-mono text-xs text-[#e7eaf0] transition hover:border-[#495568] hover:bg-[#252c37] sm:px-2.5"
            >
              + Write 8 Pages
            </button>
            <button
              type="button"
              onClick={() => {
                cancelDemoAndRestartState();
                freezeSnapshot();
              }}
              className="cursor-pointer rounded-md border border-[#785316] bg-[#2a2012] px-2 py-1.5 font-mono text-xs text-[#fbbf24] transition hover:border-[#b47b1c] hover:bg-[#362815] sm:px-2.5"
            >
              Freeze Snapshot
            </button>
            <button
              type="button"
              onClick={() => {
                cancelDemoAndRestartState();
                triggerCowOverwrite();
              }}
              className="cursor-pointer rounded-md border border-[#2f3744] bg-[#1d222b] px-2 py-1.5 font-mono text-xs text-[#e7eaf0] transition hover:border-[#495568] hover:bg-[#252c37] sm:px-2.5"
            >
              Overwrite (CoW)
            </button>
            <button
              type="button"
              disabled={driverRestarting}
              onClick={() => {
                if (restartingRef.current) return;
                clearTimers();
                setIsAutoPlaying(false);
                setIsDemoPaused(false);
                setActiveDemoStep(0);
                demoPhaseIdxRef.current = 0;
                phaseRemainingMsRef.current = 0;
                injectSigkill();
              }}
              className="cursor-pointer rounded-md border border-[#6e2727] bg-[#291517] px-2 py-1.5 font-mono text-xs text-[#fca5a5] transition hover:border-[#9e3838] hover:bg-[#361a1d] disabled:cursor-not-allowed disabled:opacity-50 sm:px-2.5"
            >
              kill -9 Driver
            </button>
            <button
              type="button"
              onClick={resetSim}
              className="ml-auto cursor-pointer px-1 py-1 font-mono text-xs text-[#8b94a5] underline decoration-[#3c4554] underline-offset-4 hover:text-[#e7eaf0]"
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
                  ? isDemoPaused
                    ? `SIGKILL paused (PID ${killedPid} torn down)`
                    : `SIGKILL → respawning (${crash.fault_injection.mean_restart_recovery_ms} ms)…`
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
                  <span className="inline-block h-2.5 w-2.5 rounded-[2px] bg-[#647084]" />
                  Raw 4 KiB (JPEG)
                </span>
                <span className="inline-flex items-center gap-1.5">
                  <span className="inline-block h-2.5 w-2.5 rounded-[2px] border border-dashed border-[#5c6678]" />
                  0 B zero tag
                </span>
              </div>
            </div>

            <div className="relative">
              {driverRestarting && (
                <div className="pointer-events-none absolute inset-0 z-20 flex items-center justify-center rounded-md border border-[#991b1b]/80 bg-[#111419]/85 p-3 text-center backdrop-blur-[1px]">
                  <div className="font-mono text-xs text-[#fecaca]">
                    <div className="font-semibold text-[#f87171]">
                      PID {killedPid} terminated (SIGKILL) — user-space arena torn down
                    </div>
                    <div className="mt-1 text-[11px] text-[#cbd5e1]">
                      {isDemoPaused ? (
                        <>
                          Paused mid-recovery — click <span className="text-[#6ee7b7]">Resume Demo</span> to complete respawn · Core-1 500 Hz loop:{' '}
                          <span className="text-[#34d399]">0 misses</span>
                        </>
                      ) : (
                        <>
                          Respawning fresh <code className="font-mono">dev-zram</code> process ({crash.fault_injection.mean_restart_recovery_ms} ms on QNX 8.0) · Core-1 500 Hz loop:{' '}
                          <span className="text-[#34d399]">0 misses</span>
                        </>
                      )}
                    </div>
                  </div>
                </div>
              )}

              <div className="grid grid-cols-6 gap-1.5 sm:grid-cols-8 md:grid-cols-12">
                {pages.map((p) => {
                  const isSelected = p.index === selectedIdx;
                  const isEmpty = p.kind === 'empty';
                  const isZero = p.kind === 'zero';
                  const hasSnap = p.snapSlabBytes !== null;
                  const isSharedSnap = hasSnap && !isEmpty && p.snapShared;
                  const isCowForked = hasSnap && !p.snapShared;

                  const livePct =
                    isEmpty || isZero
                      ? 0
                      : Math.max(12, Math.round((p.liveSlabBytes / PAGE_BYTES) * 100));
                  const snapPct =
                    p.snapSlabBytes && p.snapSlabBytes > 0
                      ? Math.max(12, Math.round((p.snapSlabBytes / PAGE_BYTES) * 100))
                      : 0;
                  const pageTag = `#${p.index.toString().padStart(2, '0')}`;
                  const cellAria = isCowForked
                    ? `Page ${pageTag}: ${kindLabel(p.kind)}, CoW forked, snapshot ${p.snapSlabBytes ?? 0} B, live ${p.liveSlabBytes} B`
                    : isSharedSnap
                      ? `Page ${pageTag}: ${kindLabel(p.kind)}, snapshot shared ${p.liveSlabBytes} B`
                      : `Page ${pageTag}: ${kindLabel(p.kind)}, ${p.liveSlabBytes} B slab`;

                  return (
                    <button
                      key={p.index}
                      type="button"
                      onClick={() => setSelectedIdx(p.index)}
                      onMouseEnter={() => setSelectedIdx(p.index)}
                      title={`Page ${pageTag} (${kindLabel(p.kind)})`}
                      aria-label={cellAria}
                      aria-pressed={isSelected}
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
                      } ${
                        isSelected && !driverRestarting
                          ? 'ring-2 ring-[#e7eaf0] ring-offset-1 ring-offset-[#111419]'
                          : ''
                      }`}
                    >
                      {/* Unified decimal page label with dark contrast badge over tall 82% bars */}
                      <span
                        className={`pointer-events-none absolute top-1 left-1 z-10 rounded-[3px] px-1 py-[1px] font-mono text-[9px] leading-none ${
                          isEmpty && !hasSnap
                            ? 'text-[#6c7587]'
                            : 'bg-[#111419]/85 text-[#dbe2ee]'
                        }`}
                      >
                        {pageTag}
                      </span>

                      {/* Shared snapshot pin dot */}
                      {isSharedSnap && (
                        <span
                          className="pointer-events-none absolute top-1 right-1 z-10 h-1.5 w-1.5 rounded-full bg-[#f59e0b]"
                          aria-hidden="true"
                        />
                      )}

                      {/* Zero-page tag */}
                      {isZero && !isCowForked && (
                        <span className="pointer-events-none mb-1.5 self-center font-mono text-[9.5px] font-medium text-[#8e98ab]">
                          0B
                        </span>
                      )}

                      {/* Bar fill: split amber+emerald/gray when CoW-forked (with visible dashed 0B markers), single bar otherwise */}
                      {isCowForked ? (
                        <div className="flex h-full w-full items-end gap-[2px] px-[3px] pb-[3px]">
                          {snapPct > 0 ? (
                            <div
                              style={{ height: `${Math.min(82, snapPct)}%` }}
                              className="w-1/2 rounded-[2px] bg-[#f59e0b] transition-all duration-300"
                            />
                          ) : (
                            <div
                              style={{ height: '24%' }}
                              className="flex w-1/2 items-center justify-center rounded-[2px] border border-dashed border-[#f59e0b]/90 bg-[#f59e0b]/15 font-mono text-[7px] leading-none text-[#fbbf24]"
                            >
                              0
                            </div>
                          )}
                          {livePct > 0 ? (
                            <div
                              style={{ height: `${Math.min(82, livePct)}%` }}
                              className={`w-1/2 rounded-[2px] transition-all duration-300 ${
                                p.kind === 'jpeg' ? 'bg-[#647084]' : 'bg-[#10b981]'
                              }`}
                            />
                          ) : (
                            <div
                              style={{ height: '24%' }}
                              className="flex w-1/2 items-center justify-center rounded-[2px] border border-dashed border-[#10b981]/90 bg-[#10b981]/15 font-mono text-[7px] leading-none text-[#34d399]"
                            >
                              0
                            </div>
                          )}
                        </div>
                      ) : (
                        livePct > 0 && (
                          <div className="flex h-full w-full items-end px-[3px] pb-[3px]">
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
                  ) : selectedPage.snapSlabBytes !== null && !selectedPage.snapShared ? (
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
            <h2 className="text-base font-bold tracking-tight text-[#111419] sm:text-lg">
              Same 16 MiB Reserved RAM: Stock <code className="font-mono">devb-ram</code> vs{' '}
              <code className="font-mono">dev-zram</code>
            </h2>
            <span className="font-mono text-[11px] text-[#636a78]">
              QNX 8.0 QEMU + KVM · {benchmarkComparison.basisBadge}
            </span>
          </div>
          <p className="mt-1 text-[13px] text-[#525866]">
            Both drivers reserve and prefault 16.0 MiB upfront. Toggle real QNX 8.0 workloads to compare direct <code className="font-mono">ENOSPC</code> capacity runs and 13-file corpus ratios:
          </p>

          {/* Workload Toggle Pills (driven directly from parsed JSON presets) */}
          <div className="mt-3.5 flex flex-wrap gap-2">
            {WORKLOAD_KEYS.map((key) => {
              const active = workloadKey === key;
              return (
                <button
                  key={key}
                  type="button"
                  aria-pressed={active}
                  onClick={() => setWorkloadKey(key)}
                  className={`cursor-pointer rounded-md px-3 py-1.5 font-mono text-xs font-medium transition ${
                    active
                      ? 'bg-[#111419] text-white'
                      : 'border border-[#dedbd2] bg-[#f8f7f3] text-[#454b57] hover:bg-[#efede6]'
                  }`}
                >
                  {comparisonPresets[key].pill}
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
                  {benchmarkComparison.zramMib.toFixed(2)} MiB {benchmarkComparison.unitLabel} ({benchmarkComparison.multiplier.toFixed(2)}×)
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
