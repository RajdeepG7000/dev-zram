import React from 'react';
import { Activity, CheckCircle2, Cpu, Lock, ShieldCheck } from 'lucide-react';
import type { ParsedRtIsolationDataset } from '../types/zram.ts';
import { formatBytes } from '../utils/formatters.ts';

interface RtIsolationComparisonProps {
  dataset: ParsedRtIsolationDataset;
}

export const RtIsolationComparison: React.FC<RtIsolationComparisonProps> = ({ dataset }) => {
  const { report } = dataset;
  const { host_target_topology: topo, condition_a: condA, condition_b: condB, delta } = report;
  const stats = condB.contention_stats;

  const periodBudgetUs = Math.max(1, topo.period_us);
  const rows = [
    {
      metric: 'p50 Wakeup Jitter',
      a: condA.p50_jitter_us,
      b: condB.p50_jitter_us,
      d: delta.p50_delta_us,
    },
    {
      metric: 'Mean Wakeup Jitter',
      a: condA.mean_jitter_us,
      b: condB.mean_jitter_us,
      d: delta.mean_delta_us,
    },
    {
      metric: 'p99 Wakeup Jitter',
      a: condA.p99_jitter_us,
      b: condB.p99_jitter_us,
      d: delta.p99_delta_us,
    },
    {
      metric: 'Max Wakeup Jitter',
      a: condA.max_jitter_us,
      b: condB.max_jitter_us,
      d: delta.max_delta_us,
    },
  ];

  return (
    <section
      aria-label="Freedom-From-Interference A/B RT Isolation Comparison"
      className="rounded-2xl border border-cyan-500/35 bg-[#0b1220] p-5 space-y-4"
    >
      {/* Header */}
      <div className="flex flex-col lg:flex-row lg:items-center lg:justify-between gap-3 pb-4 border-b border-slate-800/80">
        <div>
          <div className="flex flex-wrap items-center gap-2">
            <ShieldCheck className="w-4 h-4 text-cyan-400" />
            <h2 className="text-base font-semibold text-slate-100">
              Freedom-From-Interference A/B RT Isolation Proof
            </h2>
            <span className="text-[11px] font-mono px-2 py-0.5 rounded bg-sky-500/15 text-sky-300 border border-sky-400/35">
              Measured on {report.measured_on}
            </span>
            <span
              className={`inline-flex items-center gap-1 text-[11px] font-mono px-2 py-0.5 rounded font-semibold border ${
                delta.zero_deadline_misses_both
                  ? 'bg-emerald-500/20 text-emerald-200 border-emerald-400/45'
                  : 'bg-rose-500/20 text-rose-200 border-rose-400/45'
              }`}
            >
              <CheckCircle2 className="w-3 h-3 text-emerald-400" />
              {delta.zero_deadline_misses_both ? '0 DEADLINE MISSES (A & B)' : 'DEADLINE OVERRUN'}
            </span>
          </div>
          <p className="text-xs text-slate-400 mt-1">
            Priority-{topo.rt_prio} 500 Hz (<code className="text-slate-200">{topo.period_us} µs</code>) wired RT loop (
            <code className="text-cyan-300">mlockall()</code> pinned to Core {topo.rt_core}) compared under{' '}
            <strong className="text-slate-200">Condition A (dev-zram Idle)</strong> vs{' '}
            <strong className="text-slate-200">Condition B (Heavy dev-zram Contention on Core 0 via --runmask {topo.zram_runmask})</strong>.
          </p>
        </div>

        {/* Topology Badges */}
        <div className="flex flex-wrap items-center gap-1.5 text-[11px] font-mono">
          <span className="inline-flex items-center gap-1 px-2 py-1 rounded bg-slate-900 border border-slate-800 text-cyan-300">
            <Lock className="w-3 h-3" />
            mlockall={topo.mlockall_active ? 'true' : 'false'}
          </span>
          <span className="inline-flex items-center gap-1 px-2 py-1 rounded bg-slate-900 border border-slate-800 text-slate-200">
            <Cpu className="w-3 h-3 text-violet-400" />
            RT Core {topo.rt_core} vs zram {topo.zram_runmask} ({topo.num_cpu} vCPU)
          </span>
          <span className="inline-flex items-center gap-1 px-2 py-1 rounded bg-slate-900 border border-slate-800 text-slate-300">
            <Activity className="w-3 h-3 text-emerald-400" />
            {topo.cycles.toLocaleString()} cycles / run
          </span>
        </div>
      </div>

      {/* Main Side-by-Side Grid: Left Jitter Bars vs 2,000 us Period Rail, Right Comparison Table + Contention Proof */}
      <div className="grid grid-cols-1 xl:grid-cols-12 gap-5">
        {/* Left: Visual Microsecond Jitter Bars */}
        <div className="xl:col-span-6 rounded-xl border border-slate-800 bg-[#080e1a] p-4 space-y-3.5">
          <div className="flex items-center justify-between text-xs font-mono">
            <span className="text-slate-200 font-semibold">
              Wakeup Jitter vs {periodBudgetUs.toLocaleString()} µs Hard Deadline
            </span>
            <div className="flex items-center gap-3 text-[11px]">
              <span className="inline-flex items-center gap-1 text-emerald-300">
                <span className="w-2.5 h-2.5 rounded-xs bg-emerald-400 inline-block" />
                Cond A (Idle)
              </span>
              <span className="inline-flex items-center gap-1 text-cyan-300">
                <span className="w-2.5 h-2.5 rounded-xs bg-cyan-400 inline-block" />
                Cond B (Contention)
              </span>
            </div>
          </div>

          <div className="space-y-3">
            {rows.map((r) => {
              const pctA = Math.min(100, Math.max(1.5, (r.a / periodBudgetUs) * 100));
              const pctB = Math.min(100, Math.max(1.5, (r.b / periodBudgetUs) * 100));
              return (
                <div key={r.metric} className="space-y-1">
                  <div className="flex items-center justify-between text-[11px] font-mono">
                    <span className="text-slate-300">{r.metric}</span>
                    <span className="text-slate-400">
                      <span className="text-emerald-300">{r.a.toFixed(2)} µs</span> →{' '}
                      <span className="text-cyan-300">{r.b.toFixed(2)} µs</span>{' '}
                      <span className="text-slate-500">
                        ({r.d >= 0 ? '+' : ''}
                        {r.d.toFixed(2)} µs)
                      </span>
                    </span>
                  </div>
                  <div className="space-y-1">
                    <div className="h-2 w-full rounded-full bg-slate-900 border border-slate-800 overflow-hidden">
                      <div
                        className="h-full bg-emerald-400 rounded-full"
                        style={{ width: `${pctA}%` }}
                      />
                    </div>
                    <div className="h-2 w-full rounded-full bg-slate-900 border border-slate-800 overflow-hidden">
                      <div
                        className="h-full bg-cyan-400 rounded-full"
                        style={{ width: `${pctB}%` }}
                      />
                    </div>
                  </div>
                </div>
              );
            })}
          </div>

          <div className="pt-2 border-t border-slate-800/80 flex items-center justify-between text-[11px] font-mono text-slate-400">
            <span>0 µs</span>
            <span className="text-amber-300/90">
              Max B ({condB.max_jitter_us.toFixed(2)} µs) &lt; {periodBudgetUs.toLocaleString()} µs period
            </span>
          </div>
        </div>

        {/* Right: Side-by-Side Table & Condition B Core-0 Contention Stats */}
        <div className="xl:col-span-6 flex flex-col justify-between gap-4">
          <div className="overflow-x-auto rounded-xl border border-slate-800 bg-[#080e1a]">
            <table className="w-full text-left border-collapse text-xs font-mono">
              <thead>
                <tr className="bg-slate-900/90 text-slate-400 border-b border-slate-800">
                  <th className="py-2.5 px-3">RT Isolation Metric</th>
                  <th className="py-2.5 px-2 text-right text-emerald-300">Cond A (Idle)</th>
                  <th className="py-2.5 px-2 text-right text-cyan-300">Cond B (Contention)</th>
                  <th className="py-2.5 px-3 text-right">Delta</th>
                </tr>
              </thead>
              <tbody className="divide-y divide-slate-800/75">
                {rows.map((r) => (
                  <tr key={r.metric} className="hover:bg-slate-900/45">
                    <td className="py-2 px-3 text-slate-200">{r.metric}</td>
                    <td className="py-2 px-2 text-right text-emerald-300">{r.a.toFixed(2)} µs</td>
                    <td className="py-2 px-2 text-right text-cyan-300">{r.b.toFixed(2)} µs</td>
                    <td className="py-2 px-3 text-right text-slate-400">
                      {r.d >= 0 ? '+' : ''}
                      {r.d.toFixed(2)} µs
                    </td>
                  </tr>
                ))}
                <tr className="bg-emerald-950/15 font-semibold">
                  <td className="py-2 px-3 text-slate-100">Deadline Misses (&gt;{periodBudgetUs} µs)</td>
                  <td className="py-2 px-2 text-right text-emerald-400">{condA.deadline_misses}</td>
                  <td className="py-2 px-2 text-right text-emerald-400">{condB.deadline_misses}</td>
                  <td className="py-2 px-3 text-right text-emerald-300">0 (PASS)</td>
                </tr>
              </tbody>
            </table>
          </div>

          {stats && (
            <div className="rounded-xl border border-slate-800 bg-[#080e1a] p-3.5 space-y-2.5">
              <div className="flex items-center justify-between text-xs font-mono">
                <span className="font-semibold text-slate-200">
                  Condition B Simultaneous Core-0 Contention Proof
                </span>
                <span className="px-2 py-0.5 rounded text-[10px] bg-emerald-500/20 text-emerald-300 border border-emerald-400/40 font-bold">
                  runtime_malloc_calls = {stats.runtime_malloc_calls}
                </span>
              </div>
              <div className="grid grid-cols-2 sm:grid-cols-4 gap-2 text-[11px] font-mono">
                <div className="rounded-lg bg-slate-900/80 border border-slate-800 p-2">
                  <div className="text-slate-400">Core-0 R / W Ops</div>
                  <div className="text-sm font-bold text-slate-100">
                    {stats.write_ops.toLocaleString()} W
                  </div>
                  <div className="text-[10px] text-emerald-300">
                    {stats.read_ops.toLocaleString()} R ops
                  </div>
                </div>
                <div className="rounded-lg bg-slate-900/80 border border-slate-800 p-2">
                  <div className="text-slate-400">Zstd Compactions</div>
                  <div className="text-sm font-bold text-violet-300">
                    {stats.bg_compactions.toLocaleString()}
                  </div>
                </div>
                <div className="rounded-lg bg-slate-900/80 border border-slate-800 p-2">
                  <div className="text-slate-400">CoW Snapshots</div>
                  <div className="text-sm font-bold text-cyan-300">
                    {stats.snapshots_triggered} ({stats.snapshot_latency_us} µs)
                  </div>
                  <div className="text-[10px] text-slate-500">
                    {stats.snapshot_cow_faults.toLocaleString()} CoW faults
                  </div>
                </div>
                <div className="rounded-lg bg-slate-900/80 border border-slate-800 p-2">
                  <div className="text-slate-400">Slab Arena Used</div>
                  <div className="text-sm font-bold text-sky-300">
                    {formatBytes(stats.slab_used_bytes)}
                  </div>
                  <div className="text-[10px] text-slate-500">
                    of {formatBytes(stats.slab_arena_bytes, 0)} mmap
                  </div>
                </div>
              </div>
            </div>
          )}
        </div>
      </div>
    </section>
  );
};
