import React, { useRef, useState } from 'react';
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
      aria-label="Import or export telemetry capture"
      className="border border-[#22262e] bg-[#121519] rounded-[2px] p-4 space-y-3.5"
    >
      <div className="flex flex-col lg:flex-row lg:items-center lg:justify-between gap-3">
        <div>
          <h2 className="text-sm font-semibold text-[#e6e9ef]">
            Import or export capture JSON / <code>/dev/zram0.stats</code>
          </h2>
          <p className="text-xs text-[#9aa2b1] mt-0.5">
            Drop any <code>*_report.json</code>, <code>zramctl status --json</code>, or raw <code>cat /dev/zram0.stats</code> text to inspect locally in the browser.
          </p>
        </div>

        <div className="flex flex-wrap items-center gap-2 text-xs font-mono shrink-0">
          <button
            type="button"
            onClick={handleLoadSampleStats}
            className="px-2.5 py-1 border border-[#22262e] bg-[#080a0d] text-[#e6e9ef] hover:border-[#343a46] cursor-pointer"
          >
            Load /dev/zram0.stats sample
          </button>

          <button
            type="button"
            onClick={() => setShowPasteBox((v) => !v)}
            className="px-2.5 py-1 border border-[#22262e] bg-[#080a0d] text-[#9aa2b1] hover:border-[#343a46] hover:text-[#e6e9ef] cursor-pointer"
          >
            {showPasteBox ? 'Close paste input' : 'Paste raw text'}
          </button>

          <button
            type="button"
            onClick={handleDownloadActiveJson}
            className="px-2.5 py-1 border border-[#22262e] bg-[#080a0d] text-[#9aa2b1] hover:border-[#343a46] hover:text-[#e6e9ef] cursor-pointer"
          >
            Export JSON
          </button>

          {isCustomLoaded && (
            <button
              type="button"
              onClick={() => {
                setErrorMsg(null);
                onResetToBundled();
              }}
              className="px-2.5 py-1 border border-[#e0a458] text-[#e0a458] hover:bg-[#181c22] cursor-pointer"
            >
              Restore default capture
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
        className={`border border-dashed p-5 text-center cursor-pointer transition-colors ${
          isDragging
            ? 'border-[#2bd48f] bg-[#181c22]'
            : 'border-[#343a46] bg-[#080a0d] hover:border-[#9aa2b1]'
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
        <div className="text-xs font-mono text-[#e6e9ef]">
          Drop report JSON or <code>.stats</code> file here, or{' '}
          <span className="underline text-[#2bd48f]">select file</span>
        </div>
        <div className="mt-1 text-[11px] font-mono text-[#68707e]">
          Active source: {activeDataset.sourceName} ({activeDataset.sourceKind})
        </div>
      </div>

      {showPasteBox && (
        <div className="border border-[#22262e] bg-[#080a0d] p-3.5 space-y-2.5">
          <textarea
            rows={6}
            value={pasteBuffer}
            onChange={(e) => setPasteBuffer(e.target.value)}
            placeholder="Paste JSON report or output of `cat /dev/zram0.stats`..."
            className="w-full bg-[#121519] border border-[#22262e] p-2.5 text-xs font-mono text-[#e6e9ef]"
          />
          <div className="flex justify-end gap-2">
            <button
              type="button"
              onClick={() => setPasteBuffer(SAMPLE_ZRAM_STATS_TEXT)}
              className="px-2.5 py-1 border border-[#22262e] bg-[#121519] text-xs font-mono text-[#9aa2b1] hover:text-[#e6e9ef] cursor-pointer"
            >
              Insert sample .stats
            </button>
            <button
              type="button"
              onClick={handlePasteSubmit}
              className="px-3 py-1 bg-[#2bd48f] text-[#0c0e11] text-xs font-mono font-semibold hover:brightness-105 cursor-pointer"
            >
              Load pasted text
            </button>
          </div>
        </div>
      )}

      {errorMsg && (
        <div className="border border-[#e06c75]/60 bg-[#080a0d] px-3 py-2 text-xs font-mono text-[#e06c75]">
          Parse error: {errorMsg}
        </div>
      )}

      {activeDataset.warnings.length > 0 && (
        <div className="border border-[#22262e] bg-[#080a0d] px-3 py-2 text-xs font-mono text-[#9aa2b1] space-y-1">
          {activeDataset.warnings.map((w, idx) => (
            <div key={idx}>Note: {w}</div>
          ))}
        </div>
      )}
    </section>
  );
};
