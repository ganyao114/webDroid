# Load-Invariant Performance Evaluation Standard

Development hosts routinely run concurrent builds, containers, and IDE workloads, causing wall-clock timers (`performance.now()`, `Date.now()`, and Chrome Trace `dur`) to measure OS runqueue contention rather than engine regressions. All browser and runtime performance gates in `webDroid` follow a four-layer load-invariant standard implemented in `tools/chrome_harness/perf_standard.mjs`.

## Layer 1: Deterministic Work & Structural Invariants (Zero Host-Load Sensitivity)

These hard gates count deterministic engine work per logical milestone and must pass unchanged regardless of host load:

- **Java Tier-1 Wasm JIT Cache**: Warm cache hit rate `hits / (hits + misses) >= 85%`, `javaTier1CacheLoaded > 0`, and substantial reduction in fresh warm compiles relative to cold boot.
- **GC Hygiene**: Zero major collections (`gcMajorCount === 0`) and bounded pause overhead (`gcPauseMaxMs < 15 ms`) during sustained warm media playback; zero JIT evictions (`jitEvictions === 0`).
- **Multi-Core & Compositor Offload**: All 4 background native workers executing (`peakExecuting === 4`, every worker `instructions > 0`, balanced instruction share, `offloadedInstructionShare > 25%`, zero foreground relay handoffs in 12-thread stress); dedicated compositor worker active (`compositorWorker === true`) with zero leaked workers after shutdown (`workersAfterClose === 0`).
- **Hardware Media & Network Integrity**: Exclusive VideoToolbox hardware decode (`videoToolbox > 0`, `ffmpeg === 0`, `softwareDecoderCreations === 0`), zero warm TLS open failures, and verified visual frame progression.

## Layer 2: OS Thread CPU Time (`tdur`) & Unit-Work Efficiency

Instead of wall-clock durations that include OS scheduler preemption:

- **Per-Task `tdur` Accounting**: `analyzeTraceThread()` computes on-CPU time per `RunTask` event (`min(tdur, dur)`) rather than discarding all thread timings if a single zero-duration event omits `tdur`.
- **Host Contention Ratio**: Every performance report records `contentionRatio = wallMs / cpuMs` (`~1.00–1.05x` on idle hosts; `>1.3x` under heavy CPU preemption).
- **Primary Latency & Efficiency Gates**:
  - `foregroundCpuPercent` (true per-task on-CPU thread utilization `< 55%`).
  - `foregroundTaskCpuP95Ms` (on-CPU p95 task duration `< 10 ms`) and contention-normalized `tickP95Ms`.
  - Unit-work cost: `foregroundCpuMsPerVideoFrame = foregroundCpuMs / videoUploads`.

## Layer 3: Zero-Baseline Host Self-Calibration & Contention-Aware Wait Budgets

`calibrateHost()` runs a short synchronous integer loop and compares `performance.now()` wall time against `process.cpuUsage()` on-CPU time (`preemptionRatio = wallMs / cpuMs`), combined with `os.loadavg() / cpuCount` and cold `dexLoadMs` scaling, to derive `hostScale` (`1.0x..3.0x`):

- Functional, correctness, hardware-decode, 0-GC, and cache-hit gates are **never relaxed**.
- Only asynchronous **wait timeout budgets** (e.g., cold Keva remote config write and playback startup waits) scale by `hostScale` so heavy external builds do not cause premature false timeouts, while reports log both raw and `hostScale`-normalized durations.

## Layer 4: Paired A/B Differential Benchmarking

For cross-revision or cold-vs-warm comparisons, evaluate self-relative ratios within the same run (such as `warmToColdCompileMsRatio` and 4-worker vs 1-worker compute speedup) or back-to-back interleaved A-B-A-B runs using median ratios rather than separated absolute wall-clock timestamps.
