export type PageState = 'free' | 'zero' | 'compressed' | 'raw' | 'zstd';

export interface ZramTargetInfo {
  sysname: string;
  release: string;
  version: string;
  machine: string;
  device: string;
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

// Upgrade 3: Physical AI 6-Axis Robot Arm Flight Recorder & Snapshot Replay Schema
export interface PhysicalAiTargetInfo {
  sysname: string;
  release: string;
  controller: string;
  device: string;
  snapshot_device: string;
  control_hz: number;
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
