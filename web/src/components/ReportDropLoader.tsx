import React, { useRef, useState } from 'react';
import {
  AlertTriangle,
  Download,
  FileCode2,
  FileUp,
  RotateCcw,
  Terminal,
} from 'lucide-react';
import type { ParsedZramDataset } from '../types/zram.ts';
import { SAMPLE_ZRAM_STATS_JSON, SAMPLE_ZRAM_STATS_TEXT } from '../data/sampleStatsSnapshot.ts';

interface ReportDropLoaderProps {
  activeDataset: ParsedZramDataset;
  isCustomLoaded: boolean;
  onLoadRawText: (rawText: string, sourceName: string) => void;
  onResetToBundled: () => void;
}

export const ReportDropLoader: React.FC<ReportDropLoaderProps> = ({
  activeDataset,
  isCustomLoaded,
  onLoadRawText,
  onResetToBundled,
}) => {
  const fileInputRef = useRef<HTMLInputElement | null>(null);
  const [isDragging, setIsDragging] = useState(false);
  const [showPasteBox, setShowPasteBox] = useState(false);
  const [pasteBuffer, setPasteBuffer] = useState('');
  const [errorMsg, setErrorMsg] = useState<string | null>(null);

  const handleFileObject = async (file: File) => {
    setErrorMsg(null);
    try {
      const text = await file.text();
      onLoadRawText(text, file.name);
    } catch (err) {
      setErrorMsg(err instanceof Error ? err.message : String(err));
    }
  };

  const handleDrop = (e: React.DragEvent<HTMLDivElement>) => {
    e.preventDefault();
    setIsDragging(false);
    const file = e.dataTransfer.files?.[0];
    if (file) {
      void handleFileObject(file);
    }
  };

  const handlePasteSubmit = () => {
    setErrorMsg(null);
    try {
      onLoadRawText(pasteBuffer, 'pasted_snapshot.stats');
      setShowPasteBox(false);
    } catch (err) {
      setErrorMsg(err instanceof Error ? err.message : String(err));
    }
  };

  const handleLoadSampleStats = () => {
    setErrorMsg(null);
    try {
      onLoadRawText(SAMPLE_ZRAM_STATS_JSON, '/dev/zram0.stats');
    } catch (err) {
      setErrorMsg(err instanceof Error ? err.message : String(err));
    }
  };

  const handleDownloadActiveJson = () => {
    const blob = new Blob([JSON.stringify(activeDataset.report, null, 2)], {
      type: 'application/json',
    });
    const url = URL.createObjectURL(blob);
    const a = document.createElement('a');
    a.href = url;
    a.download = 'zram_bench_report_export.json';
    a.click();
    URL.revokeObjectURL(url);
  };

  return (
    <section
      aria-label="Drag-and-Drop JSON and .stats Loader"
      className="rounded-2xl border border-slate-800/90 bg-[#0b1220] p-5 space-y-4"
    >
      <div className="flex flex-col lg:flex-row lg:items-center lg:justify-between gap-3">
        <div>
          <div className="flex items-center gap-2">
            <FileUp className="w-4 h-4 text-emerald-400" />
            <h2 className="text-base font-semibold text-slate-100">
              Client-Side Telemetry &amp; <code className="text-emerald-300">/dev/zram0.stats</code> Loader
            </h2>
          </div>
          <p className="text-xs text-slate-400 mt-1">
            Drag and drop any <code className="text-slate-300">real_data_report.json</code>, <code className="text-slate-300">zram_bench_report.json</code>, <code className="text-slate-300">physical_ai_episode_report.json</code>, <code className="text-slate-300">rt_isolation_ab_report.json</code>,{' '}
            <code className="text-slate-300">zramctl status --json</code>, or raw{' '}
            <code className="text-slate-300">cat /dev/zram0.stats</code> capture to inspect runs 100% in-browser.
          </p>
        </div>

        <div className="flex flex-wrap items-center gap-2 text-xs font-mono">
          <button
            type="button"
            onClick={handleLoadSampleStats}
            className="inline-flex items-center gap-1.5 px-3 py-1.5 rounded-lg bg-slate-900 border border-slate-700 text-cyan-300 hover:border-cyan-400/60 transition cursor-pointer"
          >
            <Terminal className="w-3.5 h-3.5" />
            Inspect /dev/zram0.stats Snapshot
          </button>

          <button
            type="button"
            onClick={() => setShowPasteBox((v) => !v)}
            className="inline-flex items-center gap-1.5 px-3 py-1.5 rounded-lg bg-slate-900 border border-slate-700 text-slate-200 hover:border-slate-500 transition cursor-pointer"
          >
            <FileCode2 className="w-3.5 h-3.5" />
            {showPasteBox ? 'Hide Paste Buffer' : 'Paste Raw Output'}
          </button>

          <button
            type="button"
            onClick={handleDownloadActiveJson}
            className="inline-flex items-center gap-1.5 px-3 py-1.5 rounded-lg bg-slate-900 border border-slate-700 text-slate-300 hover:border-slate-500 transition cursor-pointer"
          >
            <Download className="w-3.5 h-3.5" />
            Export JSON
          </button>

          {isCustomLoaded && (
            <button
              type="button"
              onClick={() => {
                setErrorMsg(null);
                onResetToBundled();
              }}
              className="inline-flex items-center gap-1.5 px-3 py-1.5 rounded-lg bg-emerald-500/20 border border-emerald-400/50 text-emerald-200 hover:bg-emerald-500/30 transition cursor-pointer"
            >
              <RotateCcw className="w-3.5 h-3.5" />
              Restore Default QNX 8.0 Report
            </button>
          )}
        </div>
      </div>

      {/* Dropzone */}
      <div
        onDragOver={(e) => {
          e.preventDefault();
          setIsDragging(true);
        }}
        onDragLeave={() => setIsDragging(false)}
        onDrop={handleDrop}
        onClick={() => fileInputRef.current?.click()}
        role="button"
        tabIndex={0}
        onKeyDown={(e) => {
          if (e.key === 'Enter' || e.key === ' ') {
            e.preventDefault();
            fileInputRef.current?.click();
          }
        }}
        className={`rounded-xl border-2 border-dashed p-5 text-center transition cursor-pointer ${
          isDragging
            ? 'border-emerald-400 bg-emerald-950/25'
            : 'border-slate-700/80 bg-[#080e1a] hover:border-slate-500'
        }`}
      >
        <input
          ref={fileInputRef}
          type="file"
          accept=".json,.stats,.txt,.log,application/json,text/plain"
          className="hidden"
          onChange={(e) => {
            const f = e.target.files?.[0];
            if (f) void handleFileObject(f);
            e.target.value = '';
          }}
        />
        <div className="flex flex-col sm:flex-row items-center justify-center gap-2 text-xs font-mono text-slate-300">
          <FileUp className="w-4 h-4 text-emerald-400" />
          <span>
            Drop <strong className="text-white">real_data_report.json</strong>, <strong className="text-white">zram_bench_report.json</strong>, <strong className="text-violet-300">physical_ai_episode_report.json</strong>, <strong className="text-sky-300">rt_isolation_ab_report.json</strong>, or{' '}
            <strong className="text-cyan-300">zram0.stats</strong> here, or{' '}
            <span className="underline text-emerald-300">browse local filesystem</span>
          </span>
        </div>
        <div className="mt-1 text-[11px] font-mono text-slate-500">
          Active source: <span className="text-slate-300">{activeDataset.sourceName}</span> (
          {activeDataset.sourceKind})
        </div>
      </div>

      {/* Optional Paste Textarea */}
      {showPasteBox && (
        <div className="rounded-xl border border-slate-800 bg-[#080e1a] p-4 space-y-3">
          <textarea
            rows={6}
            value={pasteBuffer}
            onChange={(e) => setPasteBuffer(e.target.value)}
            placeholder="Paste zram_bench_report.json or output of `cat /dev/zram0.stats`..."
            className="w-full rounded-lg bg-slate-950 border border-slate-800 p-3 text-xs font-mono text-slate-200 focus:outline-none focus:border-cyan-400"
          />
          <div className="flex justify-end gap-2">
            <button
              type="button"
              onClick={() => setPasteBuffer(SAMPLE_ZRAM_STATS_TEXT)}
              className="px-3 py-1.5 rounded-lg text-xs font-mono bg-slate-900 border border-slate-700 text-slate-300 hover:border-slate-500 cursor-pointer"
            >
              Fill Example .stats
            </button>
            <button
              type="button"
              onClick={handlePasteSubmit}
              className="px-3.5 py-1.5 rounded-lg text-xs font-mono font-semibold bg-emerald-500 text-slate-950 hover:bg-emerald-400 cursor-pointer"
            >
              Parse Telemetry Buffer
            </button>
          </div>
        </div>
      )}

      {/* Parser Error Banner */}
      {errorMsg && (
        <div className="rounded-xl border border-rose-500/45 bg-rose-950/30 p-3 flex items-start gap-2.5 text-xs text-rose-200 font-mono">
          <AlertTriangle className="w-4 h-4 text-rose-400 shrink-0 mt-0.5" />
          <div>
            <strong className="font-semibold">Telemetry Parse Error: </strong>
            {errorMsg}
          </div>
        </div>
      )}

      {/* Parser Warnings */}
      {activeDataset.warnings.length > 0 && (
        <div className="rounded-xl border border-sky-500/30 bg-sky-950/20 p-3 text-xs font-mono text-sky-200/90 space-y-1">
          {activeDataset.warnings.map((w, idx) => (
            <div key={idx}>• {w}</div>
          ))}
        </div>
      )}
    </section>
  );
};
