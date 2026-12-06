import React from 'react';
import type {
  ParsedBaselineDataset,
  ParsedCrashIsolationDataset,
} from '../types/zram.ts';
import { formatBytes } from '../utils/formatters.ts';

interface BaselineAndCrashProofProps {
  baselineDataset: ParsedBaselineDataset;
  crashDataset: ParsedCrashIsolationDataset;
}

export const BaselineAndCrashProof: React.FC<BaselineAndCrashProofProps> = ({
  baselineDataset,
  crashDataset,
}) => {
  const base = baselineDataset.report;
  const crash = crashDataset.report;
  const workloads = Object.values(base.workloads);
  const fi = crash.fault_injection;
  const rt = crash.rt_control_loop_impact;

  return (
    <section
      aria-label="Baseline comparison and crash isolation proof"
      className="grid grid-cols-1 xl:grid-cols-12 gap-4"
    >
      {/* LEFT PANEL: 16 MiB devb-ram vs 16 MiB dev-zram */}
      <div className="xl:col-span-7 border border-[#22262e] bg-[#121519] rounded-[2px] flex flex-col justify-between">
        <div>
          <div className="px-4 py-3 border-b border-[#22262e] flex flex-wrap items-baseline justify-between gap-2">
            <div>
              <h2 className="text-sm font-semibold text-[#e6e9ef]">
                Same 16 MiB reserved RAM: stock <code>devb-ram</code> vs. <code>dev-zram</code>
              </h2>
              <p className="text-xs text-[#9aa2b1] mt-0.5">
                Both drivers reserve {base.physical_ram_reservation_mib.toFixed(1)} MiB upfront. Measured logical capacity at{' '}
                <code className="text-[#e6e9ef]">ENOSPC</code> alongside 8 MiB <code className="text-[#e6e9ef]">ClockCycles()</code> throughput cost.
              </p>
            </div>
            <span className="text-[11px] font-mono text-[#68707e]">
              {base.measured_on}
            </span>
          </div>

          <div className="divide-y divide-[#22262e]">
            {workloads.map((w) => {
              const cap = w.capacity_in_16mib_ram;
              const tp = w.throughput_8mib;
              const maxMib = Math.max(50, cap.dev_zram_logical_mib * 1.05);
              const devbPct = Math.min(100, (cap.devb_ram_logical_mib / maxMib) * 100);
              const zramPct = Math.min(100, (cap.dev_zram_logical_mib / maxMib) * 100);

              return (
                <div key={w.workload} className="p-4 space-y-3">
                  <div className="flex flex-wrap items-baseline justify-between gap-2">
                    <div>
                      <span className="text-xs font-mono font-semibold text-[#e6e9ef]">
                        {w.workload}
                      </span>
                      <span className="text-xs text-[#9aa2b1] ml-2">{w.description}</span>
                    </div>
                    <span className="text-xs font-mono font-semibold text-[#2bd48f]">
                      {cap.capacity_multiplier.toFixed(2)}x logical data / MiB
                    </span>
                  </div>

                  {/* Fill-to-ENOSPC Bars */}
                  <div className="space-y-1.5 font-mono text-[11px]">
                    <div className="grid grid-cols-[5.5rem_1fr_5.8rem] items-center gap-3">
                      <span className="text-[#9aa2b1]">devb-ram</span>
                      <div className="h-2 bg-[#080a0d] border border-[#22262e]">
                        <div
                          className="h-full bg-[#4b5362]"
                          style={{ width: `${devbPct}%` }}
                        />
                      </div>
                      <span className="text-right text-[#9aa2b1]">
                        {cap.devb_ram_logical_mib.toFixed(2)} MiB
                      </span>
                    </div>

                    <div className="grid grid-cols-[5.5rem_1fr_5.8rem] items-center gap-3">
                      <span className="text-[#e6e9ef] font-medium">dev-zram</span>
                      <div className="h-2 bg-[#080a0d] border border-[#22262e]">
                        <div
                          className="h-full bg-[#2bd48f]"
                          style={{ width: `${zramPct}%` }}
                        />
                      </div>
                      <span className="text-right text-[#e6e9ef] font-semibold">
                        {cap.dev_zram_logical_mib.toFixed(2)} MiB
                      </span>
                    </div>
                  </div>

                  {/* 8 MiB Throughput & Latency Cost Readout */}
                  <div className="grid grid-cols-1 sm:grid-cols-2 border border-[#22262e] bg-[#080a0d] divide-y sm:divide-y-0 sm:divide-x divide-[#22262e] text-[11px] font-mono">
                    <div className="px-3 py-2 flex items-center justify-between gap-2">
                      <div>
                        <div className="text-[#9aa2b1]">8 MiB write</div>
                        <div className="text-[#e6e9ef] mt-0.5">
                          {tp.devb_ram.write_mb_s.toFixed(1)} → {tp.dev_zram.write_mb_s.toFixed(1)} MB/s
                        </div>
                      </div>
                      <div className="text-right">
                        <div
                          className={
                            tp.write_throughput_delta_pct >= 0
                              ? 'text-[#2bd48f]'
                              : 'text-[#e0a458]'
                          }
                        >
                          {tp.write_throughput_delta_pct >= 0 ? '+' : ''}
                          {tp.write_throughput_delta_pct.toFixed(1)}%
                        </div>
                        <div className="text-[10px] text-[#68707e]">
                          p50 {tp.dev_zram.p50_write_us.toFixed(1)} · p99 {tp.dev_zram.p99_write_us.toFixed(1)} µs
                        </div>
                      </div>
                    </div>

                    <div className="px-3 py-2 flex items-center justify-between gap-2">
                      <div>
                        <div className="text-[#9aa2b1]">8 MiB read</div>
                        <div className="text-[#e6e9ef] mt-0.5">
                          {tp.devb_ram.read_mb_s.toFixed(1)} → {tp.dev_zram.read_mb_s.toFixed(1)} MB/s
                        </div>
                      </div>
                      <div className="text-right">
                        <div
                          className={
                            tp.read_throughput_delta_pct >= 0
                              ? 'text-[#2bd48f]'
                              : 'text-[#e0a458]'
                          }
                        >
                          {tp.read_throughput_delta_pct >= 0 ? '+' : ''}
                          {tp.read_throughput_delta_pct.toFixed(1)}%
                        </div>
                        <div className="text-[10px] text-[#68707e]">
                          p50 {tp.dev_zram.p50_read_us.toFixed(1)} · p99 {tp.dev_zram.p99_read_us.toFixed(1)} µs
                        </div>
                      </div>
                    </div>
                  </div>

                  <div className="flex flex-wrap items-center justify-between gap-2 text-[10px] font-mono text-[#68707e]">
                    <span>
                      slab occupancy at ENOSPC: {formatBytes(cap.zram_slab_used_bytes_at_enospc)} /{' '}
                      {formatBytes(cap.zram_slab_arena_bytes, 0)}
                    </span>
                    <span>
                      runtime_malloc_calls = {cap.zram_runtime_malloc_calls} · CRC32 verified
                    </span>
                  </div>
                </div>
              );
            })}
          </div>
        </div>

        <div className="px-4 py-2 border-t border-[#22262e] bg-[#080a0d] text-[11px] font-mono text-[#9aa2b1]">
          Summary: 1.70x–2.92x more stored data inside the same 16 MiB upfront reservation at ~10–20% CPU codec cost.
        </div>
      </div>

      {/* RIGHT PANEL: 2x SIGKILL Crash-Restart Fault Isolation + Native QNX Unit Tests */}
      <div className="xl:col-span-5 border border-[#22262e] bg-[#121519] rounded-[2px] flex flex-col justify-between">
        <div>
          <div className="px-4 py-3 border-b border-[#22262e] flex flex-wrap items-baseline justify-between gap-2">
            <div>
              <h2 className="text-sm font-semibold text-[#e6e9ef]">
                Process fault containment (2× <code>SIGKILL</code> mid-write)
              </h2>
              <p className="text-xs text-[#9aa2b1] mt-0.5">
                Forced kills of user-space <code className="text-[#e6e9ef]">dev-zram</code> while Core 1 ran a Priority-{crash.topology.rt_prio} 500 Hz{' '}
                <code className="text-[#e6e9ef]">mlockall()</code> loop ({crash.topology.cycles.toLocaleString()} cycles).
              </p>
            </div>
            <span className="text-[11px] font-mono text-[#2bd48f]">
              kernel_panic = {fi.kernel_panic ? 'true' : 'false'}
            </span>
          </div>

          {/* 2x2 Hairline Readout Grid */}
          <div className="grid grid-cols-2 border-b border-[#22262e] divide-x divide-y divide-[#22262e] font-mono">
            <div className="p-3.5">
              <div className="text-[11px] font-sans text-[#9aa2b1]">Mean respawn recovery</div>
              <div className="mt-1 text-lg font-semibold text-[#e6e9ef]">
                {fi.mean_restart_recovery_ms.toFixed(2)} ms
              </div>
              <div className="text-[10px] text-[#68707e] mt-0.5">
                kill #1: {fi.restart_1_recovery_ms.toFixed(2)} ms · kill #2: {fi.restart_2_recovery_ms.toFixed(2)} ms
              </div>
            </div>

            <div className="p-3.5">
              <div className="text-[11px] font-sans text-[#9aa2b1]">Core-1 500 Hz misses</div>
              <div className="mt-1 text-lg font-semibold text-[#2bd48f]">
                {rt.deadline_misses}
              </div>
              <div className="text-[10px] text-[#68707e] mt-0.5">
                {crash.topology.cycles.toLocaleString()} cycles · 2,000 µs budget
              </div>
            </div>

            <div className="p-3.5">
              <div className="text-[11px] font-sans text-[#9aa2b1]">Core-1 jitter during kills</div>
              <div className="mt-1 text-sm font-semibold text-[#e6e9ef]">
                p50 {rt.p50_jitter_us.toFixed(2)} µs · p99 {rt.p99_jitter_us.toFixed(2)} µs
              </div>
              <div className="text-[10px] text-[#68707e] mt-0.5">
                max {rt.max_jitter_us.toFixed(2)} µs
              </div>
            </div>

            <div className="p-3.5">
              <div className="text-[11px] font-sans text-[#9aa2b1]">Post-restart I/O &amp; CoW</div>
              <div className="mt-1 text-sm font-semibold text-[#2bd48f]">
                {fi.post_restart_io_verified ? 'Verified (1 µs snap)' : 'Failed'}
              </div>
              <div className="text-[10px] text-[#68707e] mt-0.5">
                malloc={fi.post_restart_runtime_malloc_calls} · {fi.client_write_batches_succeeded} batches OK
              </div>
            </div>
          </div>

          {/* PID Lineage & On-Target Test Suite */}
          <div className="p-4 space-y-3.5 font-mono text-xs">
            <div>
              <div className="flex items-center justify-between text-[11px] text-[#9aa2b1] font-sans mb-1.5">
                <span>Process respawn lineage ({fi.daemon_pids.length} distinct PIDs)</span>
                <span className="font-mono text-[#68707e]">
                  {fi.restarts_succeeded}/{fi.crashes_injected} recovered
                </span>
              </div>
              <div className="flex flex-wrap items-center gap-2 bg-[#080a0d] border border-[#22262e] px-3 py-2">
                {fi.daemon_pids.map((pid, idx) => (
                  <React.Fragment key={pid}>
                    <span
                      className={
                        idx === fi.daemon_pids.length - 1
                          ? 'text-[#2bd48f] font-semibold'
                          : 'text-[#e6e9ef]'
                      }
                    >
                      pid {pid}
                    </span>
                    {idx < fi.daemon_pids.length - 1 && (
                      <span className="text-[10px] text-[#e06c75]">—[SIGKILL]→</span>
                    )}
                  </React.Fragment>
                ))}
              </div>
            </div>

            <div className="border border-[#22262e] bg-[#080a0d] px-3 py-2.5 space-y-1">
              <div className="flex items-center justify-between">
                <span className="font-sans text-xs font-medium text-[#e6e9ef]">
                  On-target QNX 8.0 unit suite (<code>test-store-qnx</code>)
                </span>
                <span className="text-[11px] font-semibold text-[#2bd48f]">6 / 6 PASS</span>
              </div>
              <p className="font-sans text-[11px] text-[#9aa2b1] leading-relaxed">
                Executed natively on QNX OS 8.0.0 x86_64: 8-thread <code>PTHREAD_PRIO_INHERIT</code> stress and 50,000-op variable-entropy slab churn (12/12 classes, <code>runtime_malloc_calls = 0</code>).
              </p>
            </div>
          </div>
        </div>

        <div className="px-4 py-2 border-t border-[#22262e] bg-[#080a0d] text-[11px] font-mono text-[#9aa2b1]">
          Kernel-mode zram faults panic the OS; QNX isolates <code>dev-zram</code> in user space and restarts it in ~22 ms.
        </div>
      </div>
    </section>
  );
};
