import React, { useMemo, useState } from 'react';
import {
  AlertTriangle,
  CheckCircle2,
  Cpu,
  HardDrive,
  Server,
  ShieldCheck,
  TerminalSquare,
} from 'lucide-react';
import bundledRealDataJson from './data/real_qnx8_real_data_report.json';
import bundledReportJson from './data/real_qnx8_zram_report.json';
import bundledPhysicalAiJson from './data/real_qnx8_physical_ai_report.json';
import bundledRtIsolationJson from './data/real_qnx8_rt_isolation_ab_report.json';
import {
  isPhysicalAiReportJson,
  isRealDataReportJson,
  isRtIsolationReportJson,
  parsePhysicalAiReport,
  parseRealDataReport,
  parseRtIsolationReport,
  parseZramInput,
} from './utils/reportParser.ts';
import type {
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
import { WorkloadProfileComparison } from './components/WorkloadProfileComparison.tsx';
import { EcuMemoryCalculator } from './components/EcuMemoryCalculator.tsx';
import { ReportDropLoader } from './components/ReportDropLoader.tsx';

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

  const [customRealData, setCustomRealData] = useState<ParsedRealDataDataset | null>(null);
  const [customDataset, setCustomDataset] = useState<ParsedZramDataset | null>(null);
  const defaultRtIsolation = useMemo<ParsedRtIsolationDataset>(() => {
    return parseRtIsolationReport(
      JSON.stringify(bundledRtIsolationJson),
      'real_qnx8_rt_isolation_ab_report.json'
    );
  }, []);

  const [customPhysicalAi, setCustomPhysicalAi] = useState<ParsedPhysicalAiDataset | null>(null);
  const [customRtIsolation, setCustomRtIsolation] = useState<ParsedRtIsolationDataset | null>(null);

  const activeRealData = customRealData ?? defaultRealData;
  const activeDataset = customDataset ?? defaultDataset;
  const activePhysicalAi = customPhysicalAi ?? defaultPhysicalAi;
  const activeRtIsolation = customRtIsolation ?? defaultRtIsolation;
  const { report } = activeDataset;

  const anyPlaceholder =
    activeRealData.isPlaceholder || activeDataset.isPlaceholder || activePhysicalAi.isPlaceholder;

  const handleLoadRawText = (rawText: string, sourceName: string) => {
    if (isRealDataReportJson(rawText)) {
      setCustomRealData(parseRealDataReport(rawText, sourceName));
      return;
    }
    if (isRtIsolationReportJson(rawText)) {
      setCustomRtIsolation(parseRtIsolationReport(rawText, sourceName));
      return;
    }
    if (isPhysicalAiReportJson(rawText)) {
      setCustomPhysicalAi(parsePhysicalAiReport(rawText, sourceName));
      return;
    }
    setCustomDataset(parseZramInput(rawText, sourceName));
  };

  const handleResetAll = () => {
    setCustomRealData(null);
    setCustomDataset(null);
    setCustomPhysicalAi(null);
    setCustomRtIsolation(null);
  };

  return (
    <div className="min-h-screen bg-[#060a12] text-slate-100 flex flex-col">
      {/* Top Systems Engineering Header */}
      <header className="border-b border-slate-800/90 bg-[#090f1d]/95 backdrop-blur sticky top-0 z-30">
        <div className="max-w-[1440px] mx-auto px-4 sm:px-6 py-3.5 flex flex-col lg:flex-row lg:items-center lg:justify-between gap-3">
          <div className="flex items-center gap-3">
            <div className="w-9 h-9 rounded-lg bg-emerald-500/15 border border-emerald-400/40 flex items-center justify-center shrink-0">
              <HardDrive className="w-5 h-5 text-emerald-400" />
            </div>
            <div>
              <div className="flex flex-wrap items-center gap-2">
                <h1 className="text-lg font-bold tracking-tight text-white">
                  dev-zram Studio · QNX SDP 8.0
                </h1>
                <span className="text-[11px] font-mono px-2 py-0.5 rounded bg-sky-500/15 text-sky-300 border border-sky-400/35">
                  Measured on QNX 8.0 QEMU + KVM
                </span>
              </div>
              <p className="text-xs text-slate-400">
                User-space compressed RAM block Resource Manager (
                <code className="text-slate-200">{report.target.device}</code> ·{' '}
                <code className="text-emerald-300">/mnt/zram</code> ·{' '}
                <code className="text-violet-300">/dev/zram0.snap</code>) keeping compression off the kernel page-fault path
              </p>
            </div>
          </div>

          {/* Target Hardware & OS Provenance Pills */}
          <div className="flex flex-wrap items-center gap-2 text-xs font-mono">
            <span className="inline-flex items-center gap-1.5 px-2.5 py-1 rounded-md bg-slate-900 border border-slate-800 text-slate-200">
              <Server className="w-3.5 h-3.5 text-sky-400" />
              {report.target.sysname} {report.target.release}
            </span>
            <span className="inline-flex items-center gap-1.5 px-2.5 py-1 rounded-md bg-slate-900 border border-slate-800 text-slate-200">
              <Cpu className="w-3.5 h-3.5 text-violet-400" />
              {report.target.machine}
            </span>
            <span className="inline-flex items-center gap-1.5 px-2.5 py-1 rounded-md bg-slate-900 border border-slate-800 text-emerald-300">
              <TerminalSquare className="w-3.5 h-3.5 text-emerald-400" />
              {report.target.device}
            </span>

            {anyPlaceholder ? (
              <span className="inline-flex items-center gap-1.5 px-2.5 py-1 rounded-md bg-amber-500/20 border border-amber-400/50 text-amber-200 font-semibold">
                <AlertTriangle className="w-3.5 h-3.5 text-amber-400" />
                AWAITING REAL-DATA CAPTURE
              </span>
            ) : (
              <span className="inline-flex items-center gap-1.5 px-2.5 py-1 rounded-md bg-emerald-500/20 border border-emerald-400/50 text-emerald-200 font-semibold">
                <ShieldCheck className="w-3.5 h-3.5 text-emerald-400" />
                VERIFIED QNX 8.0 CAPTURE
              </span>
            )}
          </div>
        </div>
      </header>

      {/* Main Engineering Console */}
      <main className="flex-1 max-w-[1440px] w-full mx-auto px-4 sm:px-6 py-5 space-y-5">
        {anyPlaceholder ? (
          <div className="rounded-xl border border-amber-500/45 bg-amber-950/25 px-4 py-3 flex flex-wrap items-center justify-between gap-2 text-xs font-mono text-amber-200">
            <div className="flex items-center gap-2">
              <AlertTriangle className="w-4 h-4 text-amber-400 shrink-0" />
              <span>
                <strong>Preview Telemetry Active:</strong> Awaiting final live QNX 8.0 QEMU + KVM real-data corpus capture (`real_data_report.json`).
              </span>
            </div>
            <span className="text-amber-300/80">{activeRealData.report.environment_label}</span>
          </div>
        ) : (
          <div className="rounded-xl border border-emerald-500/30 bg-emerald-950/15 px-4 py-2.5 flex flex-wrap items-center justify-between gap-2 text-xs font-mono text-emerald-200">
            <div className="flex items-center gap-2">
              <CheckCircle2 className="w-4 h-4 text-emerald-400 shrink-0" />
              <span>
                <strong>Measured on QNX 8.0 QEMU + KVM:</strong> {report.target.sysname}{' '}
                {report.target.release} · {report.target.version} ({report.target.machine}) on{' '}
                <code className="text-emerald-300">{report.target.device}</code>
              </span>
            </div>
            <span className="text-slate-400">
              Bundles: {activeRealData.sourceName} · {activeDataset.sourceName} · {activePhysicalAi.sourceName}
            </span>
          </div>
        )}

        {/* 1. Real-Data Benchmarks Primary View */}
        <RealDataBenchmarks dataset={activeRealData} />

        {/* 2. KPI Summary Strip (Direct /dev/zram0 Clients, CoW Snapshot, QNX6 Mount) */}
        <KpiSummaryStrip summary={report.summary} />

        {/* 2B. Freedom-From-Interference A/B RT Isolation Jitter Comparison */}
        <RtIsolationComparison dataset={activeRtIsolation} />

        {/* 3. Interactive 4 KiB Page-Table Heatmap Grid (Zero / LZ4 / Zstd / Raw / Free) */}
        <PageTableHeatmap
          pages={report.page_map_sample}
          hasExactPageMap={activeDataset.hasExactPageMap}
        />

        {/* 4. Physical AI 6-Axis Robot Arm Simulated Episode & Snapshot Replay */}
        <PhysicalAiReplayPanel dataset={activePhysicalAi} />

        {/* 5. Automotive & Robotics ECU Memory Calculator (Driven by Real-Data Ratios) */}
        <EcuMemoryCalculator realData={activeRealData.report} />

        {/* 6. Synthetic Unit & Stress Test Profiles */}
        <WorkloadProfileComparison
          profiles={report.profiles}
          onRestoreBundledReport={customDataset ? handleResetAll : undefined}
        />

        {/* 7. Drag-and-Drop JSON / .stats Loader */}
        <ReportDropLoader
          activeDataset={activeDataset}
          isCustomLoaded={
            customRealData !== null || customDataset !== null || customPhysicalAi !== null || customRtIsolation !== null
          }
          onLoadRawText={handleLoadRawText}
          onResetToBundled={handleResetAll}
        />
      </main>

      {/* Footer */}
      <footer className="border-t border-slate-800/80 bg-[#080d19] py-4 px-4 sm:px-6 text-xs font-mono text-slate-500">
        <div className="max-w-[1440px] mx-auto flex flex-col sm:flex-row items-center justify-between gap-2">
          <span>
            dev-zram Studio · QNX SDP 8.0 · All timings measured on QNX 8.0 QEMU + KVM
          </span>
          <span>QNX Global Hackathon 2026</span>
        </div>
      </footer>
    </div>
  );
};

export default App;
