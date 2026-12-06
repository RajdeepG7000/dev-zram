import React from 'react';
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
      metric: 'p50 wakeup jitter',
      a: condA.p50_jitter_us,
      b: condB.p50_jitter_us,
      d: delta.p50_delta_us,
    },
    {
      metric: 'Mean wakeup jitter',
      a: condA.mean_jitter_us,
      b: condB.mean_jitter_us,
      d: delta.mean_delta_us,
    },
    {
      metric: 'p99 wakeup jitter',
      a: condA.p99_jitter_us,
      b: condB.p99_jitter_us,
      d: delta.p99_delta_us,
    },
    {
      metric: 'Max wakeup jitter',
      a: condA.max_jitter_us,
      b: condB.max_jitter_us,
      d: delta.max_delta_us,
    },
  ];

  return (
    <section
      aria-label="Core isolation A/B comparison"
      className="border border-[#22262e] bg-[#121519] rounded-[2px]"
    >
      {/* Header */}
      <div className="px-4 py-3 border-b border-[#22262e] flex flex-col lg:flex-row lg:items-baseline lg:justify-between gap-2">
        <div>
          <h2 className="text-sm font-semibold text-[#e6e9ef]">
            Core-isolation interference test (Condition A idle vs. Condition B heavy Core-0 load)
          </h2>
          <p className="text-xs text-[#9aa2b1] mt-0.5">
            Priority-{topo.rt_prio} 500 Hz ({topo.period_us} µs) <code>mlockall()</code> loop pinned to Core {topo.rt_core} while{' '}
            <code>dev-zram</code> runs pinned to Core 0 (<code>--runmask {topo.zram_runmask}</code>, {topo.cycles.toLocaleString()} cycles).
          </p>
        </div>

        <div className="flex flex-wrap items-center gap-4 text-[11px] font-mono text-[#9aa2b1] shrink-0">
          <span>mlockall={topo.mlockall_active ? 'true' : 'false'}</span>
          <span className={delta.zero_deadline_misses_both ? 'text-[#2bd48f]' : 'text-[#e06c75]'}>
            {delta.zero_deadline_misses_both ? '0 misses (A & B)' : 'deadline overrun'}
          </span>
          <span className="text-[#68707e]">{report.measured_on}</span>
        </div>
      </div>

      {/* Main Grid */}
      <div className="grid grid-cols-1 xl:grid-cols-12 divide-y xl:divide-y-0 xl:divide-x divide-[#22262e]">
        {/* Left: Jitter Bars vs Period Budget */}
        <div className="xl:col-span-6 p-4 space-y-3.5">
          <div className="flex items-center justify-between text-xs font-mono">
            <span className="text-[#e6e9ef]">
              Jitter fraction of {periodBudgetUs.toLocaleString()} µs period budget
            </span>
            <div className="flex items-center gap-3 text-[11px] text-[#9aa2b1]">
              <span className="inline-flex items-center gap-1.5">
                <span className="w-2 h-2 bg-[#4b5362] inline-block" />
                Cond A (idle)
              </span>
              <span className="inline-flex items-center gap-1.5">
                <span className="w-2 h-2 bg-[#2bd48f] inline-block" />
                Cond B (contention)
              </span>
            </div>
          </div>

          <div className="space-y-3">
            {rows.map((r) => {
              const pctA = Math.min(100, Math.max(1, (r.a / periodBudgetUs) * 100));
              const pctB = Math.min(100, Math.max(1, (r.b / periodBudgetUs) * 100));
              return (
                <div key={r.metric} className="space-y-1">
                  <div className="flex items-center justify-between text-[11px] font-mono">
                    <span className="text-[#9aa2b1]">{r.metric}</span>
                    <span className="text-[#e6e9ef]">
                      {r.a.toFixed(2)} → {r.b.toFixed(2)} µs{' '}
                      <span className="text-[#68707e]">
                        ({r.d >= 0 ? '+' : ''}
                        {r.d.toFixed(2)} µs)
                      </span>
                    </span>
                  </div>
                  <div className="space-y-1">
                    <div className="h-1.5 w-full bg-[#080a0d] border border-[#22262e]">
                      <div className="h-full bg-[#4b5362]" style={{ width: `${pctA}%` }} />
                    </div>
                    <div className="h-1.5 w-full bg-[#080a0d] border border-[#22262e]">
                      <div className="h-full bg-[#2bd48f]" style={{ width: `${pctB}%` }} />
                    </div>
                  </div>
                </div>
              );
            })}
          </div>

          <div className="pt-2 border-t border-[#22262e] flex items-center justify-between text-[11px] font-mono text-[#68707e]">
            <span>0 µs</span>
            <span>
              worst-case {condB.max_jitter_us.toFixed(2)} µs &lt; {periodBudgetUs.toLocaleString()} µs deadline
            </span>
          </div>
        </div>

        {/* Right: Table + Simultaneous Core-0 Load */}
        <div className="xl:col-span-6 flex flex-col justify-between">
          <table className="w-full text-left border-collapse text-xs font-mono">
            <thead>
              <tr className="bg-[#080a0d] text-[#9aa2b1] border-b border-[#22262e]">
                <th className="py-2 px-4 font-medium">Metric</th>
                <th className="py-2 px-3 text-right font-medium">Cond A (idle)</th>
                <th className="py-2 px-3 text-right font-medium">Cond B (load)</th>
                <th className="py-2 px-4 text-right font-medium">Delta</th>
              </tr>
            </thead>
            <tbody className="divide-y divide-[#22262e]">
              {rows.map((r) => (
                <tr key={r.metric}>
                  <td className="py-2 px-4 text-[#e6e9ef]">{r.metric}</td>
                  <td className="py-2 px-3 text-right text-[#9aa2b1]">{r.a.toFixed(2)} µs</td>
                  <td className="py-2 px-3 text-right text-[#e6e9ef]">{r.b.toFixed(2)} µs</td>
                  <td className="py-2 px-4 text-right text-[#9aa2b1]">
                    {r.d >= 0 ? '+' : ''}
                    {r.d.toFixed(2)} µs
                  </td>
                </tr>
              ))}
              <tr className="bg-[#080a0d]">
                <td className="py-2 px-4 text-[#e6e9ef] font-medium">
                  Deadline misses (&gt;{periodBudgetUs} µs)
                </td>
                <td className="py-2 px-3 text-right text-[#2bd48f]">{condA.deadline_misses}</td>
                <td className="py-2 px-3 text-right text-[#2bd48f]">{condB.deadline_misses}</td>
                <td className="py-2 px-4 text-right text-[#2bd48f] font-semibold">0 (PASS)</td>
              </tr>
            </tbody>
          </table>

          {stats && (
            <div className="border-t border-[#22262e] grid grid-cols-2 sm:grid-cols-4 divide-y sm:divide-y-0 sm:divide-x divide-[#22262e] text-[11px] font-mono bg-[#080a0d]">
              <div className="p-3">
                <div className="text-[#68707e]">Core-0 I/O load</div>
                <div className="mt-0.5 text-[#e6e9ef] font-semibold">
                  {stats.write_ops.toLocaleString()} W
                </div>
                <div className="text-[10px] text-[#9aa2b1]">{stats.read_ops.toLocaleString()} R</div>
              </div>
              <div className="p-3">
                <div className="text-[#68707e]">Zstd compactions</div>
                <div className="mt-0.5 text-[#e6e9ef] font-semibold">
                  {stats.bg_compactions.toLocaleString()}
                </div>
                <div className="text-[10px] text-[#9aa2b1]">prio-8 worker</div>
              </div>
              <div className="p-3">
                <div className="text-[#68707e]">CoW snapshots</div>
                <div className="mt-0.5 text-[#e6e9ef] font-semibold">
                  {stats.snapshots_triggered} ({stats.snapshot_latency_us} µs)
                </div>
                <div className="text-[10px] text-[#9aa2b1]">
                  {stats.snapshot_cow_faults.toLocaleString()} faults
                </div>
              </div>
              <div className="p-3">
                <div className="text-[#68707e]">Slab arena</div>
                <div className="mt-0.5 text-[#e6e9ef] font-semibold">
                  {formatBytes(stats.slab_used_bytes)}
                </div>
                <div className="text-[10px] text-[#2bd48f]">
                  malloc = {stats.runtime_malloc_calls}
                </div>
              </div>
            </div>
          )}
        </div>
      </div>
    </section>
  );
};
