import os from 'node:os';

const clamp = (value, min, max) => Math.min(max, Math.max(min, value));

export function calibrateHost({ rounds = 40_000_000, dexLoadMs, dexBaselineMs = 1500 } = {}) {
  const cpuBefore = process.cpuUsage();
  const wallStart = performance.now();
  let state = 0x9e3779b9;
  for (let i = 0; i < rounds; ++i) {
    state = Math.imul(state ^ (state >>> 15), 0x85ebca6b) + i | 0;
  }
  const wallMs = performance.now() - wallStart;
  const cpuDelta = process.cpuUsage(cpuBefore);
  const cpuMs = (cpuDelta.user + cpuDelta.system) / 1000;
  const preemptionRatio = cpuMs > 0 ? wallMs / cpuMs : 1;
  const [load1m, load5m] = os.loadavg();
  const cpus = Math.max(1, os.cpus().length);
  const loadPerCore = load1m / cpus;
  const loadScale = loadPerCore > 1 ? 1 + (loadPerCore - 1) * 0.35 : 1;
  const dexScale = typeof dexLoadMs === 'number' && dexLoadMs > 0 ? dexLoadMs / dexBaselineMs : 1;
  const hostScale = clamp(Math.max(1, preemptionRatio, loadScale, dexScale), 1, 3);
  return {
    checksum: state >>> 0,
    wallMs,
    cpuMs,
    preemptionRatio,
    load1m,
    load5m,
    cpus,
    loadPerCore,
    dexLoadMs: dexLoadMs ?? null,
    dexScale,
    hostScale,
  };
}

export function scaleTimeoutBudget(baseMs, hostScale = 1, maxMultiplier = 3) {
  return Math.round(baseMs * clamp(hostScale, 1, maxMultiplier));
}

export function quantile(sorted, q) {
  if (!sorted.length) return undefined;
  return sorted[Math.max(0, Math.ceil(q * sorted.length) - 1)];
}

export function analyzeTraceThread(traceEvents, worker, start, end) {
  if (!worker || !(start < end)) return {};
  const tasks = traceEvents.filter(event => event.pid === worker.pid && event.tid === worker.tid &&
    event.cat === 'toplevel' && event.ph === 'X' && event.name.endsWith('RunTask') &&
    event.ts < end && event.ts + event.dur > start).sort((a, b) => a.ts - b.ts || b.dur - a.dur);
  let wallUsed = 0;
  let cpuUsed = 0;
  let cursor = start;
  let tdurTasks = 0;
  const taskCpuSamplesMs = [];
  const taskWallSamplesMs = [];
  for (const task of tasks) {
    const hasTdur = typeof task.tdur === 'number';
    if (hasTdur) ++tdurTasks;
    const taskCpuMs = (hasTdur ? Math.min(task.tdur, task.dur) : task.dur) / 1000;
    taskCpuSamplesMs.push(taskCpuMs);
    taskWallSamplesMs.push(task.dur / 1000);
    const left = Math.max(cursor, task.ts);
    const right = Math.min(end, task.ts + task.dur);
    if (right <= left) continue;
    const overlap = right - left;
    wallUsed += overlap;
    const cpuFraction = hasTdur && task.dur > 0 ? clamp(task.tdur / task.dur, 0, 1) : 1;
    cpuUsed += overlap * cpuFraction;
    cursor = right;
  }
  taskCpuSamplesMs.sort((a, b) => a - b);
  taskWallSamplesMs.sort((a, b) => a - b);
  const span = end - start;
  const tdurCoverage = tasks.length ? tdurTasks / tasks.length : 0;
  const contentionRatio = cpuUsed > 0 ? wallUsed / cpuUsed : 1;
  return {
    processId: worker.pid,
    threadId: worker.tid,
    taskCount: tasks.length,
    tdurCoverage,
    activeMsPerSecond: cpuUsed * 1000 / span,
    wallMsPerSecond: wallUsed * 1000 / span,
    contentionRatio,
    taskCpuP50Ms: quantile(taskCpuSamplesMs, 0.5) ?? 0,
    taskCpuP95Ms: quantile(taskCpuSamplesMs, 0.95) ?? 0,
    taskCpuMaxMs: taskCpuSamplesMs.at(-1) ?? 0,
    taskWallP95Ms: quantile(taskWallSamplesMs, 0.95) ?? 0,
    measurement: tdurCoverage >= 0.8 && tasks.length
      ? 'Chrome trace per-task thread duration'
      : 'Chrome trace task wall duration',
  };
}

export function summarizeJavaJitCache(cold, warm) {
  if (!cold || !warm) return null;
  const hits = warm.javaTier1CacheHits ?? 0;
  const misses = warm.javaTier1CacheMisses ?? 0;
  const total = hits + misses;
  const coldCompiles = cold.javaTier1Compiles ?? 0;
  const warmCompiles = warm.javaTier1Compiles ?? 0;
  const coldMs = cold.javaTier1CompileMs ?? 0;
  const warmMs = warm.javaTier1CompileMs ?? 0;
  return {
    warmLoaded: warm.javaTier1CacheLoaded ?? 0,
    warmHits: hits,
    warmMisses: misses,
    warmHitRate: total > 0 ? hits / total : 0,
    coldCompiles,
    warmCompiles,
    freshCompileReduction: coldCompiles > 0 ? 1 - warmCompiles / coldCompiles : 0,
    warmToColdCompileMsRatio: coldMs > 0 ? warmMs / coldMs : null,
  };
}

export function summarizeWorkerBalance(workers = []) {
  const counts = workers.map(worker => worker.instructions ?? 0);
  const activeWorkers = counts.filter(count => count > 0).length;
  const totalInstructions = counts.reduce((sum, count) => sum + count, 0);
  const maxInstructions = counts.length ? Math.max(...counts) : 0;
  const minInstructions = counts.length ? Math.min(...counts) : 0;
  return {
    workerCount: workers.length,
    activeWorkers,
    totalInstructions,
    minToMaxBalance: maxInstructions > 0 ? minInstructions / maxInstructions : 0,
  };
}
