import type { BreakInjector, ChaosConfig, SimulatorTimings } from './types.js';

function envInt(name: string, fallback: number): number {
  const raw = process.env[name];
  if (!raw) return fallback;
  const parsed = Number(raw);
  return Number.isFinite(parsed) && parsed >= 0 ? parsed : fallback;
}

export function createMulberry32(seed: number): () => number {
  let state = seed >>> 0;
  return () => {
    state = (state + 0x6d2b79f5) | 0;
    let t = Math.imul(state ^ (state >>> 15), 1 | state);
    t = (t + Math.imul(t ^ (t >>> 7), 61 | t)) ^ t;
    return ((t ^ (t >>> 14)) >>> 0) / 4294967296;
  };
}

export class ChaosManager {
  private config: ChaosConfig;
  private readonly defaultTimings: Required<SimulatorTimings>;
  private flakyAttemptCounter = 0;
  private flaky30AttemptCounter = 0;
  private flakyRng: (() => number) | null = null;
  private chaosRng: () => number = createMulberry32(20261204);

  constructor(timings?: SimulatorTimings) {
    this.defaultTimings = {
      slow2000Ms: timings?.slow2000Ms ?? envInt('SIM_SLOW_2000_MS', 2000),
      slow8000Ms: timings?.slow8000Ms ?? envInt('SIM_SLOW_8000_MS', 8000),
      timeoutBeforeMs: timings?.timeoutBeforeMs ?? envInt('SIM_TIMEOUT_BEFORE_MS', 15000),
      timeoutAfterMs: timings?.timeoutAfterMs ?? envInt('SIM_TIMEOUT_AFTER_MS', 30000),
    };
    this.config = this.buildDefaultConfig();
  }

  private buildDefaultConfig(): ChaosConfig {
    return {
      extraLatencyMs: 0,
      error5xxRate: 0,
      dropResponseRate: 0,
      flakySeed: undefined,
      timeoutBeforeMs: this.defaultTimings.timeoutBeforeMs,
      timeoutAfterMs: this.defaultTimings.timeoutAfterMs,
      slow2000Ms: this.defaultTimings.slow2000Ms,
      slow8000Ms: this.defaultTimings.slow8000Ms,
      breakInjectors: [],
    };
  }

  getConfig(): ChaosConfig {
    return {
      ...this.config,
      breakInjectors: [...this.config.breakInjectors],
    };
  }

  reset(): ChaosConfig {
    this.config = this.buildDefaultConfig();
    this.flakyAttemptCounter = 0;
    this.flaky30AttemptCounter = 0;
    this.flakyRng = null;
    this.chaosRng = createMulberry32(20261204);
    return this.getConfig();
  }

  update(patch: Record<string, unknown>): ChaosConfig {
    const latencyRaw = patch.extraLatencyMs ?? patch.latency_ms ?? patch.latencyMs;
    if (latencyRaw !== undefined) {
      const val = Number(latencyRaw);
      if (!Number.isFinite(val) || val < 0) {
        throw new Error('extraLatencyMs/latency_ms must be a non-negative number');
      }
      this.config.extraLatencyMs = val;
    }

    const errRateRaw = patch.error5xxRate ?? patch.error_rate ?? patch.errorRate;
    if (errRateRaw !== undefined) {
      const val = Number(errRateRaw);
      if (!Number.isFinite(val) || val < 0 || val > 1) {
        throw new Error('error5xxRate/error_rate must be between 0 and 1');
      }
      this.config.error5xxRate = val;
    }

    const dropRateRaw =
      patch.dropResponseRate ?? patch.timeout_after_rate ?? patch.timeoutAfterRate;
    if (dropRateRaw !== undefined) {
      const val = Number(dropRateRaw);
      if (!Number.isFinite(val) || val < 0 || val > 1) {
        throw new Error('dropResponseRate/timeout_after_rate must be between 0 and 1');
      }
      this.config.dropResponseRate = val;
    }

    const seedRaw = patch.flakySeed ?? patch.seed;
    if (seedRaw !== undefined) {
      if (seedRaw === null) {
        this.config.flakySeed = undefined;
        this.flakyRng = null;
      } else {
        const val = Number(seedRaw);
        if (!Number.isInteger(val)) {
          throw new Error('flakySeed/seed must be an integer');
        }
        this.config.flakySeed = val;
        this.flakyRng = createMulberry32(val);
        this.chaosRng = createMulberry32(val);
      }
    }

    const timeoutBeforeRaw = patch.timeoutBeforeMs ?? patch.timeout_before_ms;
    if (timeoutBeforeRaw !== undefined) {
      const val = Number(timeoutBeforeRaw);
      if (!Number.isFinite(val) || val < 0) {
        throw new Error('timeoutBeforeMs must be a non-negative number');
      }
      this.config.timeoutBeforeMs = val;
    }

    const timeoutAfterRaw = patch.timeoutAfterMs ?? patch.timeout_after_ms;
    if (timeoutAfterRaw !== undefined) {
      const val = Number(timeoutAfterRaw);
      if (!Number.isFinite(val) || val < 0) {
        throw new Error('timeoutAfterMs must be a non-negative number');
      }
      this.config.timeoutAfterMs = val;
    }

    const slow2000Raw = patch.slow2000Ms ?? patch.slow_2000_ms;
    if (slow2000Raw !== undefined) {
      const val = Number(slow2000Raw);
      if (!Number.isFinite(val) || val < 0) {
        throw new Error('slow2000Ms must be a non-negative number');
      }
      this.config.slow2000Ms = val;
    }

    const slow8000Raw = patch.slow8000Ms ?? patch.slow_8000_ms;
    if (slow8000Raw !== undefined) {
      const val = Number(slow8000Raw);
      if (!Number.isFinite(val) || val < 0) {
        throw new Error('slow8000Ms must be a non-negative number');
      }
      this.config.slow8000Ms = val;
    }

    const breaksRaw = patch.breakInjectors ?? patch.break_injectors;
    if (breaksRaw !== undefined) {
      if (!Array.isArray(breaksRaw)) {
        throw new Error('breakInjectors/break_injectors must be an array');
      }
      this.config.breakInjectors = breaksRaw as BreakInjector[];
    }

    return this.getConfig();
  }

  addBreakInjectors(injectors: BreakInjector[], replace = false): void {
    if (replace) {
      this.config.breakInjectors = [...injectors];
    } else {
      this.config.breakInjectors.push(...injectors);
    }
  }

  nextFlakyShouldFail(): boolean {
    this.flakyAttemptCounter += 1;
    if (this.flakyRng) {
      return this.flakyRng() < 0.5;
    }
    // Deterministic 50% alternating without seed: 1st = 503, 2nd = APPROVED, 3rd = 503, ...
    return this.flakyAttemptCounter % 2 === 1;
  }

  nextFlaky30ShouldFail(): boolean {
    this.flaky30AttemptCounter += 1;
    if (this.flakyRng) {
      return this.flakyRng() < 0.3;
    }
    // Deterministic 30% failure pattern (3 out of every 10 calls fail with 500)
    const slot = (this.flaky30AttemptCounter - 1) % 10;
    return slot === 0 || slot === 3 || slot === 6;
  }

  shouldInjectError500(): boolean {
    const rate = this.config.error5xxRate;
    if (rate <= 0) return false;
    if (rate >= 1) return true;
    return this.chaosRng() < rate;
  }

  shouldInjectTimeoutAfter(): boolean {
    const rate = this.config.dropResponseRate;
    if (rate <= 0) return false;
    if (rate >= 1) return true;
    return this.chaosRng() < rate;
  }

  getFlakyAttempts(): number {
    return this.flakyAttemptCounter;
  }
}
