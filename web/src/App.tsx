import React, { useEffect, useMemo, useState } from 'react';
import bundledRealDataJson from './data/real_qnx8_real_data_report.json';
import bundledReportJson from './data/real_qnx8_zram_report.json';
import bundledPhysicalAiJson from './data/real_qnx8_physical_ai_report.json';
import bundledRtIsolationJson from './data/real_qnx8_rt_isolation_ab_report.json';
import bundledBaselineJson from './data/real_qnx8_baseline_vs_devbram_report.json';
import bundledCrashJson from './data/real_qnx8_crash_isolation_report.json';
import {
  isBaselineVsDevbRamReportJson,
  isCrashIsolationReportJson,
  isPhysicalAiReportJson,
  isRealDataReportJson,
  isRtIsolationReportJson,
  parseBaselineVsDevbRamReport,
  parseCrashIsolationReport,
  parsePhysicalAiReport,
  parseRealDataReport,
  parseRtIsolationReport,
  parseZramInput,
} from './utils/reportParser.ts';
import type {
  ParsedBaselineDataset,
  ParsedCrashIsolationDataset,
  ParsedPhysicalAiDataset,
  ParsedRealDataDataset,
  ParsedRtIsolationDataset,
  ParsedZramDataset,
} from './types/zram.ts';
import { KpiSummaryStrip } from './components/KpiSummaryStrip.tsx';
import { RealDataBenchmarks } from './components/RealDataBenchmarks.tsx';
import { PageTableHeatmap } from './components/PageTableHeatmap.tsx';
import { PhysicalAiReplayPanel } from './components/PhysicalAiReplayPanel.tsx';
import { RtIsolationComparison } from './components/RtIsolationComparison.tsx';
import { BaselineAndCrashProof } from './components/BaselineAndCrashProof.tsx';
import { WorkloadProfileComparison } from './components/WorkloadProfileComparison.tsx';
import { EcuMemoryCalculator } from './components/EcuMemoryCalculator.tsx';
import { ReportDropLoader } from './components/ReportDropLoader.tsx';

type StudioView =
  | 'overview'
  | 'real-data'
  | 'rt-isolation'
  | 'heatmap'
  | 'physical-ai'
  | 'ecu-calc'
  | 'synthetic'
  | 'load'
  | 'all';

const STUDIO_TABS: { id: StudioView; label: string; keyHint: string }[] = [
  { id: 'overview', label: 'Baseline & Crash Proof', keyHint: '1' },
  { id: 'real-data', label: 'Real-Data Corpus', keyHint: '2' },
  { id: 'rt-isolation', label: 'RT Core Isolation', keyHint: '3' },
  { id: 'heatmap', label: '4 KiB Page Map', keyHint: '4' },
  { id: 'physical-ai', label: 'Arm Flight Recorder', keyHint: '5' },
  { id: 'ecu-calc', label: 'DRAM Sizing', keyHint: '6' },
  { id: 'synthetic', label: 'Stress Suite', keyHint: '7' },
  { id: 'load', label: 'Import / Export', keyHint: '8' },
  { id: 'all', label: 'Full Report', keyHint: '9' },
];

export const App: React.FC = () => {
  const defaultRealData = useMemo<ParsedRealDataDataset>(() => {
    return parseRealDataReport(
      JSON.stringify(bundledRealDataJson),
      'real_qnx8_real_data_report.json'
    );
  }, []);

  const defaultDataset = useMemo<ParsedZramDataset>(() => {
    return parseZramInput(JSON.stringify(bundledReportJson), 'real_qnx8_zram_report.json');
  }, []);

  const defaultPhysicalAi = useMemo<ParsedPhysicalAiDataset>(() => {
    return parsePhysicalAiReport(
      JSON.stringify(bundledPhysicalAiJson),
      'real_qnx8_physical_ai_report.json'
    );
  }, []);

  const defaultRtIsolation = useMemo<ParsedRtIsolationDataset>(() => {
    return parseRtIsolationReport(
      JSON.stringify(bundledRtIsolationJson),
      'real_qnx8_rt_isolation_ab_report.json'
    );
  }, []);

  const defaultBaseline = useMemo<ParsedBaselineDataset>(() => {
    return parseBaselineVsDevbRamReport(
      JSON.stringify(bundledBaselineJson),
      'real_qnx8_baseline_vs_devbram_report.json'
    );
  }, []);

  const defaultCrash = useMemo<ParsedCrashIsolationDataset>(() => {
    return parseCrashIsolationReport(
      JSON.stringify(bundledCrashJson),
      'real_qnx8_crash_isolation_report.json'
    );
  }, []);

  const [activeView, setActiveView] = useState<StudioView>('overview');
  const [customRealData, setCustomRealData] = useState<ParsedRealDataDataset | null>(null);
  const [customDataset, setCustomDataset] = useState<ParsedZramDataset | null>(null);
  const [customPhysicalAi, setCustomPhysicalAi] = useState<ParsedPhysicalAiDataset | null>(null);
  const [customRtIsolation, setCustomRtIsolation] = useState<ParsedRtIsolationDataset | null>(null);
  const [customBaseline, setCustomBaseline] = useState<ParsedBaselineDataset | null>(null);
  const [customCrash, setCustomCrash] = useState<ParsedCrashIsolationDataset | null>(null);

  useEffect(() => {
    const onKeyDown = (e: KeyboardEvent) => {
      if (e.metaKey || e.ctrlKey || e.altKey) return;
      const tag = (e.target as HTMLElement | null)?.tagName;
      if (tag === 'INPUT' || tag === 'TEXTAREA' || tag === 'SELECT') return;
      const found = STUDIO_TABS.find((t) => t.keyHint === e.key);
      if (found) {
        setActiveView(found.id);
      }
    };
    window.addEventListener('keydown', onKeyDown);
    return () => window.removeEventListener('keydown', onKeyDown);
  }, []);

  const activeRealData = customRealData ?? defaultRealData;
  const activeDataset = customDataset ?? defaultDataset;
  const activePhysicalAi = customPhysicalAi ?? defaultPhysicalAi;
  const activeRtIsolation = customRtIsolation ?? defaultRtIsolation;
  const activeBaseline = customBaseline ?? defaultBaseline;
  const activeCrash = customCrash ?? defaultCrash;
  const { report } = activeDataset;

  const anyPlaceholder =
    activeRealData.isPlaceholder || activeDataset.isPlaceholder || activePhysicalAi.isPlaceholder;

  const isCustomLoaded =
    customRealData !== null ||
    customDataset !== null ||
    customPhysicalAi !== null ||
    customRtIsolation !== null ||
    customBaseline !== null ||
    customCrash !== null;

  const handleLoadRawText = (rawText: string, sourceName: string) => {
    if (isRealDataReportJson(rawText)) {
      setCustomRealData(parseRealDataReport(rawText, sourceName));
      setActiveView('real-data');
      return;
    }
    if (isBaselineVsDevbRamReportJson(rawText)) {
      setCustomBaseline(parseBaselineVsDevbRamReport(rawText, sourceName));
      setActiveView('overview');
      return;
    }
    if (isCrashIsolationReportJson(rawText)) {
      setCustomCrash(parseCrashIsolationReport(rawText, sourceName));
      setActiveView('overview');
      return;
    }
    if (isRtIsolationReportJson(rawText)) {
      setCustomRtIsolation(parseRtIsolationReport(rawText, sourceName));
      setActiveView('rt-isolation');
      return;
    }
    if (isPhysicalAiReportJson(rawText)) {
      setCustomPhysicalAi(parsePhysicalAiReport(rawText, sourceName));
      setActiveView('physical-ai');
      return;
    }
    setCustomDataset(parseZramInput(rawText, sourceName));
    setActiveView('heatmap');
  };

  const handleResetAll = () => {
    setCustomRealData(null);
    setCustomDataset(null);
    setCustomPhysicalAi(null);
    setCustomRtIsolation(null);
    setCustomBaseline(null);
    setCustomCrash(null);
  };

  const show = (view: Exclude<StudioView, 'all'>) => activeView === 'all' || activeView === view;

  return (
    <div className="min-h-screen bg-[#0c0e11] text-[#e6e9ef] flex flex-col">
      {/* Top Instrument Header */}
      <header className="border-b border-[#22262e] bg-[#121519] sticky top-0 z-30">
        <div className="max-w-[1440px] mx-auto px-4 sm:px-6">
          <div className="py-2.5 flex flex-col lg:flex-row lg:items-center lg:justify-between gap-2 border-b border-[#22262e]">
            <div className="flex flex-wrap items-baseline gap-x-3 gap-y-1">
              <span className="font-mono text-sm font-semibold tracking-tight text-[#e6e9ef]">
                dev-zram
              </span>
              <span className="text-xs text-[#9aa2b1]">
                User-space compressed RAM disk &amp; CoW snapshot inspector
              </span>
              <span className="text-[11px] font-mono text-[#68707e]">
                [{report.target.sysname} {report.target.release} {report.target.machine} · QEMU + KVM]
              </span>
            </div>

            <div className="flex flex-wrap items-center gap-x-4 gap-y-1 text-[11px] font-mono text-[#9aa2b1]">
              <span>
                node <strong className="text-[#e6e9ef] font-medium">{report.target.device}</strong>
              </span>
              <span>
                fs <strong className="text-[#e6e9ef] font-medium">/mnt/zram (qnx6)</strong>
              </span>
              <span>
                snap <strong className="text-[#e6e9ef] font-medium">/dev/zram0.snap</strong>
              </span>
              <span className="inline-flex items-center gap-1.5 text-[#e6e9ef]">
                <span
                  className={`w-1.5 h-1.5 inline-block ${
                    anyPlaceholder ? 'bg-[#e0a458]' : 'bg-[#2bd48f]'
                  }`}
                />
                {anyPlaceholder ? 'preview fixture' : 'live capture verified'}
              </span>
            </div>
          </div>

          {/* Flush Underline Navigation Tabs */}
          <nav
            aria-label="Inspector views"
            className="flex items-center justify-between gap-3 overflow-x-auto"
          >
            <div className="flex items-center gap-0.5 text-xs">
              {STUDIO_TABS.map((tab) => {
                const isActive = activeView === tab.id;
                return (
                  <button
                    key={tab.id}
                    type="button"
                    onClick={() => setActiveView(tab.id)}
                    className={`px-3 py-2 border-b-2 whitespace-nowrap transition-colors cursor-pointer flex items-center gap-1.5 ${
                      isActive
                        ? 'border-[#2bd48f] text-[#e6e9ef] font-medium bg-[#181c22]/60'
                        : 'border-transparent text-[#9aa2b1] hover:text-[#e6e9ef] hover:bg-[#181c22]/30'
                    }`}
                  >
                    <span>{tab.label}</span>
                    <span className="text-[10px] font-mono text-[#68707e] hidden sm:inline">
                      {tab.keyHint}
                    </span>
                  </button>
                );
              })}
            </div>

            {isCustomLoaded && (
              <button
                type="button"
                onClick={handleResetAll}
                className="text-[11px] font-mono text-[#e0a458] hover:underline shrink-0 cursor-pointer py-1"
              >
                Reset custom data
              </button>
            )}
          </nav>
        </div>
      </header>

      {/* Main Workbench */}
      <main className="flex-1 max-w-[1440px] w-full mx-auto px-4 sm:px-6 py-4 space-y-4">
        {anyPlaceholder && (
          <div className="border border-[#e0a458]/50 bg-[#121519] px-3.5 py-2 flex flex-wrap items-center justify-between gap-2 text-xs font-mono text-[#e0a458]">
            <span>Preview fixture loaded: awaiting QNX 8.0 QEMU + KVM capture.</span>
            <span>{activeRealData.report.environment_label}</span>
          </div>
        )}

        {/* Dense Hardware Readout Strip */}
        <KpiSummaryStrip summary={report.summary} />

        {/* 1. Primary Proof: Apples-to-Apples devb-ram Baseline & SIGKILL Crash Isolation */}
        {show('overview') && (
          <BaselineAndCrashProof
            baselineDataset={activeBaseline}
            crashDataset={activeCrash}
          />
        )}

        {/* 2. Real-Data Corpus Benchmarks */}
        {(show('real-data') || activeView === 'overview') && (
          <RealDataBenchmarks dataset={activeRealData} />
        )}

        {/* 3. Freedom-From-Interference A/B RT Isolation */}
        {show('rt-isolation') && <RtIsolationComparison dataset={activeRtIsolation} />}

        {/* 4. 4 KiB Page-Table Heatmap */}
        {show('heatmap') && (
          <PageTableHeatmap
            pages={report.page_map_sample}
            hasExactPageMap={activeDataset.hasExactPageMap}
          />
        )}

        {/* 5. 6-Axis Robot Arm Flight Recorder & Snapshot Replay */}
        {show('physical-ai') && <PhysicalAiReplayPanel dataset={activePhysicalAi} />}

        {/* 6. ECU DRAM Sizing Calculator */}
        {show('ecu-calc') && <EcuMemoryCalculator realData={activeRealData.report} />}

        {/* 7. Synthetic Stress Suite */}
        {show('synthetic') && (
          <WorkloadProfileComparison
            profiles={report.profiles}
            onRestoreBundledReport={customDataset ? handleResetAll : undefined}
          />
        )}

        {/* 8. Client-Side JSON / .stats Loader */}
        {show('load') && (
          <ReportDropLoader
            activeDataset={activeDataset}
            isCustomLoaded={isCustomLoaded}
            onLoadRawText={handleLoadRawText}
            onResetToBundled={handleResetAll}
          />
        )}
      </main>

      {/* Footer */}
      <footer className="border-t border-[#22262e] bg-[#121519] py-2.5 px-4 sm:px-6 text-[11px] font-mono text-[#68707e]">
        <div className="max-w-[1440px] mx-auto flex flex-col sm:flex-row items-center justify-between gap-2">
          <span>
            dev-zram · QNX SDP 8.0 (qcc 12.2.0) · 12-class static mmap slab · procmgr_ability() locked · Measured on QNX 8.0 QEMU + KVM
          </span>
          <div className="flex items-center gap-4">
            <a
              href="../codelab/"
              className="text-[#9aa2b1] hover:text-[#e6e9ef] underline-offset-2 hover:underline"
            >
              Codelab
            </a>
            <a
              href="https://github.com/RajdeepG7000/dev-zram"
              target="_blank"
              rel="noreferrer"
              className="text-[#9aa2b1] hover:text-[#e6e9ef] underline-offset-2 hover:underline"
            >
              GitHub
            </a>
          </div>
        </div>
      </footer>
    </div>
  );
};

export default App;
