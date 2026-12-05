export type PageState = 'free' | 'zero' | 'compressed' | 'raw' | 'zstd';

export interface ZramTargetInfo {
  sysname: string;
  release: string;
  version: string;
  machine: string;
  device: string;
  snapshot_device?: string;
}

export interface ZramSummary {
  disksize_bytes: number;
  mem_limit_bytes: number;
  orig_data_bytes: number;
  compr_data_bytes: number;
  mem_used_total: number;
  compression_ratio: number;
  ram_saved_pct: number;
  pages_total: number;
  pages_used: number;
  pages_zero: number;
  pages_compressed: number;
  pages_zstd: number;
  pages_raw: number;
  read_ops: number;
  write_ops: number;
  integrity_checks_passed: boolean;
  failed_writes?: number;
  discard_ops?: number;
  peak_mem_used?: number;
  bg_compactions?: number;
  snapshot_active?: boolean;
  snapshot_latency_us?: number;
  snapshot_cow_faults?: number;
  snapshot_verified?: boolean;
  rt_fastpath_writes?: number;
  std_writes?: number;
  qnx6_mount_verified?: boolean;
  slab_arena_bytes?: number;
  slab_used_bytes?: number;
  runtime_malloc_calls?: number;
}

export interface ZramWorkloadProfile {
  name: string;
  label: string;
  input_bytes: number;
  stored_bytes: number;
  ratio: number;
  write_mbps: number;
  read_mbps: number;
  p50_write_us: number;
  p99_write_us: number;
  p50_read_us: number;
  p99_read_us: number;
  verified: boolean;
}

export interface ZramPageSample {
  page_index: number;
  state: PageState;
  compressed_bytes: number;
}

export interface ZramBenchReport {
  schema_version: string;
  environment_label?: string;
  target: ZramTargetInfo;
  summary: ZramSummary;
  profiles: ZramWorkloadProfile[];
  page_map_sample: ZramPageSample[];
}

export type ParsedSourceKind = 'bench-report-json' | 'stats-json' | 'stats-text';

export interface ParsedZramDataset {
  report: ZramBenchReport;
  sourceKind: ParsedSourceKind;
  sourceName: string;
  hasExactPageMap: boolean;
  isPlaceholder: boolean;
  warnings: string[];
}

// Plan-Review Primary View: Real-Data Benchmarks (--files mode + 4 KB lz4 CLI sanity check)
export interface RealDataOverall {
  files_count: number;
  total_orig_bytes: number;
  total_non_zero_bytes: number;
  total_zero_pages: number;
  total_non_zero_pages: number;
  total_lz4_bytes: number;
  total_zstd_bytes: number;
  lz4_ratio_with_zeros: number;
  lz4_ratio_without_zeros: number;
  zstd_ratio_with_zeros: number;
  zstd_ratio_without_zeros: number;
  all_crc32_verified: boolean;
  lz4_cli_4k_ratio?: number | null;
  slab_arena_bytes?: number;
  slab_used_bytes?: number;
  runtime_malloc_calls?: number;
}

export interface RealDataCategoryEntry {
  category: string;
  data_source: string;
  license: string;
  files_count: number;
  orig_bytes: number;
  non_zero_bytes: number;
  zero_pages: number;
  non_zero_pages: number;
  lz4_bytes: number;
  zstd_bytes: number;
  lz4_ratio_with_zeros: number;
  lz4_ratio_without_zeros: number;
  zstd_ratio_with_zeros: number;
  zstd_ratio_without_zeros: number;
  lz4_cli_4k_ratio: number | null;
}

export interface RealDataFileEntry {
  relpath: string;
  category: string;
  data_source: string;
  license: string;
  description: string;
  orig_bytes: number;
  non_zero_bytes: number;
  zero_pages: number;
  non_zero_pages: number;
  lz4_stored_bytes: number;
  zstd_stored_bytes: number;
  pages_zstd: number;
  ratio_with_zeros: number;
  ratio_without_zeros: number;
  zstd_ratio_with_zeros: number;
  zstd_ratio_without_zeros: number;
  lz4_cli_4k_ratio: number | null;
  write_mbps: number;
  read_mbps: number;
  p50_write_us: number;
  p99_write_us: number;
  p50_read_us: number;
  p99_read_us: number;
  verified: boolean;
}

export interface RealDataBenchReport {
  schema_version: string;
  environment_label: string;
  target: ZramTargetInfo;
  overall: RealDataOverall;
  categories: RealDataCategoryEntry[];
  files: RealDataFileEntry[];
}

export interface ParsedRealDataDataset {
  report: RealDataBenchReport;
  sourceName: string;
  isPlaceholder: boolean;
}

// Upgrade 3: Physical AI 6-Axis Robot Arm Flight Recorder & Snapshot Replay Schema
export interface PhysicalAiTargetInfo {
  sysname: string;
  release: string;
  controller: string;
  device: string;
  snapshot_device: string;
  control_hz: number;
  qnx_rt_control_hz?: number;
  plant_exchange_hz?: number;
  data_source?: string;
  environment_label?: string;
  collision_halt_scope?: string;
}

export interface PhysicalAiSummary {
  duration_s: number;
  total_frames: number;
  p50_jitter_us: number;
  p99_jitter_us: number;
  max_jitter_us: number;
  deadline_misses: number;
  collision_detected: boolean;
  collision_time_s: number;
  collision_halt_latency_us: number;
  snapshot_latency_us: number;
  orig_episode_bytes: number;
  compr_episode_bytes: number;
  compression_ratio: number;
  flash_writes_bytes: number;
  replay_frames_verified: number;
  replay_crc32_match: boolean;
  snapshot_cow_faults?: number;
  rt_fastpath_writes?: number;
  pages_zstd?: number;
  bg_compactions?: number;
  spsc_ring_drops?: number;
  sensor_noise_enabled?: boolean;
}

export interface PhysicalAiTrajectoryPoint {
  t_s: number;
  q: number[];
  tau?: number[];
  ext_torque_norm: number;
  jitter_us?: number;
  halted: boolean;
  snapshot_triggered?: boolean;
}

export interface PhysicalAiReplayPoint {
  t_s: number;
  q: number[];
  ext_torque_norm: number;
  halted: boolean;
}

export interface PhysicalAiEpisodeReport {
  schema_version: string;
  environment_label?: string;
  data_source?: string;
  qnx_rt_control_hz?: number;
  plant_exchange_hz?: number;
  collision_halt_scope?: string;
  target: PhysicalAiTargetInfo;
  summary: PhysicalAiSummary;
  trajectory_sample: PhysicalAiTrajectoryPoint[];
  replay_sample: PhysicalAiReplayPoint[];
}

export interface ParsedPhysicalAiDataset {
  report: PhysicalAiEpisodeReport;
  sourceName: string;
  isPlaceholder: boolean;
}

// Phase 2/3A: Freedom-From-Interference A/B RT Isolation Jitter Report
export interface RtIsolationTopology {
  num_cpu: number;
  rt_core: number;
  zram_runmask: string;
  mlockall_active: boolean;
  period_us: number;
  cycles: number;
  rt_prio: number;
}

export interface RtIsolationContentionStats {
  write_ops: number;
  read_ops: number;
  bg_compactions: number;
  snapshots_triggered: number;
  snapshot_latency_us: number;
  snapshot_cow_faults: number;
  slab_arena_bytes: number;
  slab_used_bytes: number;
  runtime_malloc_calls: number;
}

export interface RtIsolationCondition {
  label: string;
  p50_jitter_us: number;
  p99_jitter_us: number;
  max_jitter_us: number;
  mean_jitter_us: number;
  deadline_misses: number;
  cycles: number;
  rt_core: number;
  mlockall_active: boolean;
  contention_stats?: RtIsolationContentionStats;
}

export interface RtIsolationDelta {
  p50_delta_us: number;
  p99_delta_us: number;
  max_delta_us: number;
  mean_delta_us: number;
  zero_deadline_misses_both: boolean;
}

export interface RtIsolationAbReport {
  measured_on: string;
  host_target_topology: RtIsolationTopology;
  condition_a: RtIsolationCondition;
  condition_b: RtIsolationCondition;
  delta: RtIsolationDelta;
}

export interface ParsedRtIsolationDataset {
  report: RtIsolationAbReport;
  sourceName: string;
}

// Phase 3A (#150): Apples-to-Apples devb-ram vs dev-zram & 2x SIGKILL Crash-Restart Proof
export interface BaselineDeviceBench {
  device: string;
  write_mb_s: number;
  read_mb_s: number;
  p50_write_us: number;
  p99_write_us: number;
  p50_read_us: number;
  p99_read_us: number;
  crc32_ok: boolean;
}

export interface BaselineWorkloadComparison {
  workload: string;
  description: string;
  throughput_8mib: {
    devb_ram: BaselineDeviceBench;
    dev_zram: BaselineDeviceBench;
    write_throughput_delta_pct: number;
    read_throughput_delta_pct: number;
  };
  capacity_in_16mib_ram: {
    reserved_physical_ram_mib: number;
    devb_ram_logical_bytes: number;
    devb_ram_logical_mib: number;
    devb_ram_stop_errno: number;
    dev_zram_logical_bytes: number;
    dev_zram_logical_mib: number;
    dev_zram_enospc_hit: boolean;
    dev_zram_stop_errno: number;
    capacity_multiplier: number;
    zram_slab_arena_bytes: number;
    zram_slab_used_bytes_at_enospc: number;
    zram_runtime_malloc_calls: number;
  };
}

export interface BaselineVsDevbRamReport {
  measured_on: string;
  comparison: string;
  physical_ram_reservation_bytes: number;
  physical_ram_reservation_mib: number;
  drivers: {
    devb_ram: string;
    dev_zram: string;
  };
  workloads: Record<string, BaselineWorkloadComparison>;
}

export interface ParsedBaselineDataset {
  report: BaselineVsDevbRamReport;
  sourceName: string;
}

export interface CrashIsolationReport {
  measured_on: string;
  test_name: string;
  topology: {
    num_cpu: number;
    rt_core: number;
    rt_prio: number;
    period_us: number;
    cycles: number;
    mlockall_active: boolean;
    zram_runmask: string;
  };
  fault_injection: {
    signal: string;
    crashes_injected: number;
    restarts_succeeded: number;
    kernel_panic: boolean;
    daemon_pids: number[];
    restart_1_recovery_ms: number;
    restart_2_recovery_ms: number;
    mean_restart_recovery_ms: number;
    client_write_batches_succeeded: number;
    client_clean_errors_observed: number;
    post_restart_io_verified: boolean;
    post_restart_verify_output: string;
    post_restart_runtime_malloc_calls: number;
  };
  rt_control_loop_impact: {
    p50_jitter_us: number;
    p99_jitter_us: number;
    max_jitter_us: number;
    mean_jitter_us: number;
    deadline_misses: number;
  };
}

export interface ParsedCrashIsolationDataset {
  report: CrashIsolationReport;
  sourceName: string;
}
