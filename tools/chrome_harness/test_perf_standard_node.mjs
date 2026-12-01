import assert from 'node:assert/strict';
import test from 'node:test';

import {
  analyzeTraceThread, calibrateHost, scaleTimeoutBudget, summarizeJavaJitCache, summarizeWorkerBalance,
} from './perf_standard.mjs';

test('calibrateHost measures preemption ratio and scales timeouts monotonically', () => {
  const idle = calibrateHost({ rounds: 2_000_000, dexLoadMs: 1400 });
  assert(idle.wallMs > 0 && idle.cpuMs > 0);
  assert(idle.hostScale >= 1 && idle.hostScale <= 3);
  const contended = calibrateHost({ rounds: 2_000_000, dexLoadMs: 3600 });
  assert(contended.dexScale > 2.3);
  assert(contended.hostScale >= 2.4);
  assert.equal(scaleTimeoutBudget(45_000, 1.0), 45_000);
  assert.equal(scaleTimeoutBudget(45_000, 2.0), 90_000);
  assert.equal(scaleTimeoutBudget(45_000, 5.0), 135_000);
});

test('analyzeTraceThread preserves per-task tdur even when one zero-duration event omits tdur', () => {
  const worker = { pid: 10, tid: 20 };
  const events = [
    { pid: 10, tid: 20, cat: 'toplevel', ph: 'X', name: 'ThreadControllerImpl::RunTask', ts: 1000, dur: 10_000, tdur: 4_000 },
    { pid: 10, tid: 20, cat: 'toplevel', ph: 'X', name: 'ThreadControllerImpl::RunTask', ts: 20_000, dur: 0 },
    { pid: 10, tid: 20, cat: 'toplevel', ph: 'X', name: 'ThreadControllerImpl::RunTask', ts: 30_000, dur: 20_000, tdur: 8_000 },
    { pid: 10, tid: 20, cat: 'toplevel', ph: 'X', name: 'ThreadControllerImpl::RunTask', ts: 60_000, dur: 10_000, tdur: 4_000 },
    { pid: 10, tid: 20, cat: 'toplevel', ph: 'X', name: 'ThreadControllerImpl::RunTask', ts: 80_000, dur: 10_000, tdur: 4_000 },
  ];
  const stats = analyzeTraceThread(events, worker, 0, 100_000);
  assert.equal(stats.taskCount, 5);
  assert.equal(stats.tdurCoverage, 0.8);
  assert.equal(stats.measurement, 'Chrome trace per-task thread duration');
  assert.equal(Math.round(stats.wallMsPerSecond), 500);
  assert.equal(Math.round(stats.activeMsPerSecond), 200);
  assert.equal(Number(stats.contentionRatio.toFixed(2)), 2.5);
  assert.equal(stats.taskCpuMaxMs, 8);
});

test('summarizeJavaJitCache and summarizeWorkerBalance report deterministic invariants', () => {
  const jit = summarizeJavaJitCache(
    { javaTier1Compiles: 1550, javaTier1CompileMs: 54 },
    { javaTier1CacheLoaded: 11000, javaTier1CacheHits: 1577, javaTier1CacheMisses: 61, javaTier1Compiles: 61, javaTier1CompileMs: 36 },
  );
  assert(jit.warmHitRate > 0.96);
  assert(jit.freshCompileReduction > 0.95);
  assert(jit.warmToColdCompileMsRatio < 0.7);
  const balance = summarizeWorkerBalance([
    { instructions: 1000 }, { instructions: 900 }, { instructions: 950 }, { instructions: 850 },
  ]);
  assert.equal(balance.activeWorkers, 4);
  assert.equal(balance.totalInstructions, 3700);
  assert.equal(balance.minToMaxBalance, 0.85);
});
